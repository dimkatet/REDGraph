// M5: the engine's render graph from the inside (docs/internals.md). One hook, CRenderNodeBase::Process: the node and
// its SRenderNodeImplContext on the recording thread, nested for group members. On it:
//   * current_node() - for graph_probe's census, M11, the debug skip;
//   * JOBS -> node (2026-10-08, render-graph.md "Next" 3): a node that hands work to a job WAITS for it (job::RunJob ->
//     Builder::Sync - e.g. AccelerationStructureUpdateDynamic's skinned-BVH job, our db18e315). Every job submitted
//     while a node (or a job carrying one) runs on the thread is WRAPPED at Dispatcher::RunJob: its descriptor goes
//     to the queue as {our thunk, a record {fn, data, node}}; the thunk sets the node for the job's run. Jobs a job
//     submits inherit it. Work no node submitted (CRenderInterface::FrameTick: surface cache, texture compression)
//     stays "(no node)". (Run 25 tried "the node owning the bound command list" instead: the job binds a flow-table
//     slot no node holds, and a context can be bound on two threads - FrameTick got a stale node. Dropped.)
//   * flow_texture() - an engine RenderFlow resource BY NAME: the name hash a node's code declares (t64 = 583c0f7f),
//     resolved the way the engine's own nodes do it - SRenderFlowInternalData::GetResource<TextureRef>(data, out,
//     hash ^ view << 24, ctx[0x38]) -> GpuApi texture id -> the texture container's ID3D12Resource*. It answers for the
//     node recording on this thread NOW (a dispatch subscription, an after-dispatch pass), at this point of the
//     frame's resource timeline: a transient (t64) is a different resource every frame and may be aliased after its
//     last consumer, so the pointer is good for this recording only.

#include <Windows.h>
#include <d3d12.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

#include <RED4ext/CName.hpp>

#include "core/ab.hpp"
#include "core/clients.hpp"
#include "core/engine_rva.hpp"
#include "core/fg_rebind.hpp"
#include "core/internal.hpp"
#include "core/prof.hpp"
#ifdef RG_FSR_TRACE
#include "core/fsr_trace.hpp"
#endif

namespace core::render_flow {
namespace {

using namespace rva;

using Process_t = void (*)(const void* node, const void* ctx, void* builder);
using GetResource_t = uint32_t* (*)(const void* data, uint32_t* out, const uint32_t* tag, uint8_t thread, bool b);
using HandleRequest_t = bool (*)(void* data, const void* request, uint8_t thread);
using GetCtx_t = void* (*)();
using Transition_t = void (*)(void* cl_ctx, uint32_t texture, uint32_t state, uint32_t subresource);
using TransitionBuffer_t = void (*)(void* cl_ctx, uint32_t buffer, uint32_t state);
struct DescRange {
  ID3D12DescriptorHeap* heap;
  uint32_t offset, count;
};
using AllocateRange_t = DescRange* (*)(void* allocator, DescRange* out, uint32_t n);
using RestoreState_t = void (*)(ID3D12GraphicsCommandList* cl);

Process_t g_orig = nullptr;
GetResource_t g_get_resource = nullptr;
HandleRequest_t g_handle_request = nullptr;
HandleRequest_t g_declare_request = nullptr;
GetCtx_t g_get_ctx = nullptr;
Transition_t g_transition = nullptr;
TransitionBuffer_t g_transition_buffer = nullptr;
AllocateRange_t g_allocate_range = nullptr;
RestoreState_t g_restore_state = nullptr;
std::atomic<uint64_t> g_desc_allocs{0}, g_desc_fails{0};
std::atomic<bool> g_desc_logged{false};
std::atomic<uint64_t> g_desc_own_bind{0};
bool g_attached = false;
std::atomic<bool> g_want{false};
HandleRequest_t g_orig_request = nullptr;  // the detour's trampoline (g_handle_request = the hooked entry)
HandleRequest_t g_orig_declare_request = nullptr;
bool g_req_attached = false;
bool g_declare_req_attached = false;
std::atomic<bool> g_want_req{false};
thread_local FlowRecord* t_rec = nullptr;
thread_local const void* t_node = nullptr;
thread_local const uint8_t* t_ctx = nullptr;

// ---- jobs carry the node that submitted them ----
struct JobDesc {
  void (*fn)(void* data, void* run_ctx);
  void* data;
  void* name;
  void* extra;
};
static_assert(sizeof(JobDesc) == 32);
using RunJob_t = uint64_t (*)(void* dispatcher, const JobDesc* desc, uint8_t priority, void* waiting, void* counter);
RunJob_t g_orig_runjob = nullptr;
bool g_job_attached = false;
struct JobRec {
  void (*fn)(void* data, void* run_ctx);
  void* data;
  const void* node;
  std::atomic<uint32_t> busy{0};
};
constexpr uint32_t kJobRecs = 65536;  // run 26: 4096 overflowed in a heavy window (all freed - in flight at once)
JobRec g_jobs[kJobRecs];
std::atomic<uint32_t> g_job_next{0};
std::atomic<uint64_t> g_job_wrapped{0}, g_job_ran{0}, g_job_full{0};
thread_local const void* t_job_node = nullptr;

void job_thunk(void* data, void* run_ctx) {
  prof::Scope prof_scope(prof::kJob);  // kJob = the submit (d_runjob) + this run
  auto* r = static_cast<JobRec*>(data);
  const auto fn = r->fn;
  void* const orig = r->data;
  const void* const node = r->node;
  r->busy.store(0, std::memory_order_release);  // each job runs once; its fields are copied
  g_job_ran.fetch_add(1, std::memory_order_relaxed);
  const void* const prev = t_job_node;
  t_job_node = node;
  const int32_t cls = render_nodes::class_of(node);
  const int32_t prev_cls = render_nodes::enter_class(cls);  // our GPU work recorded in a job: its node's class
  {
    prof::Pause engine;
    if (cls >= 0 && ab::measuring()) {
      ab::Span span(cls, true);
      fn(orig, run_ctx);
    } else {
      fn(orig, run_ctx);
    }
  }
  render_nodes::leave_class(prev_cls);
  t_job_node = prev;
}

uint64_t d_runjob(void* dispatcher, const JobDesc* desc, uint8_t priority, void* waiting, void* counter) {
  prof::Scope prof_scope(prof::kJob);
  const void* node = t_node ? t_node : t_job_node;
  if (!node || !desc || !desc->fn) {
    prof::Pause engine;
    return g_orig_runjob(dispatcher, desc, priority, waiting, counter);
  }
  for (uint32_t tries = 0; tries < 64; ++tries) {
    JobRec& r = g_jobs[g_job_next.fetch_add(1, std::memory_order_relaxed) % kJobRecs];
    uint32_t free = 0;
    if (!r.busy.compare_exchange_strong(free, 1, std::memory_order_acquire)) continue;
    r.fn = desc->fn;
    r.data = desc->data;
    r.node = node;
    JobDesc d = *desc;
    d.fn = &job_thunk;
    d.data = &r;
    g_job_wrapped.fetch_add(1, std::memory_order_relaxed);
    prof::Pause engine;
    return g_orig_runjob(dispatcher, &d, priority, waiting, counter);
  }
  g_job_full.fetch_add(1, std::memory_order_relaxed);  // every record in flight: this job runs without its node
  prof::Pause engine;
  return g_orig_runjob(dispatcher, desc, priority, waiting, counter);
}

// origin: what the name is - one the engine's code declares (a 32-bit constant from a census), one a client PUBLISHES
// (node_alloc, "<mod>/<name>"), or one a client LOOKS UP by that published name (flow_register with hash 0).
enum Origin : uint8_t { kEngine, kPublished, kByName };
struct Res {
  const char* name;
  uint32_t hash;
  Origin origin;
  std::atomic<uint64_t> hits{0}, misses{0}, outside{0}, changes{0};
  std::atomic<uint32_t> last_id{0};
  std::atomic<bool> kind_logged{false};
};
// No fixed size: a handle is an index, and the table is walked only at attach, so its length costs nothing per frame.
// A deque, since an entry holds atomics and must not move. Entries are added only while registration is open
// (flow_register, node_alloc -> flow_publish), which ends before the first frame; res_of reads them after that - a
// deque, unlike an array, must not be indexed while another thread grows it, so nothing may add an entry once
// registration is closed (add_res's callers check registration_open()).
// The one ceiling left is the handle space: kMaxHandles (RG_MAX_HANDLES, limits.hpp), the size of clients.cpp's
// per-handle owner table - past it a handle would have no owner, so add_res answers RG_E_FULL there.
std::deque<Res> g_r;
static_assert(FlowRecord::kSize == kFlowRequestSize);
std::atomic<uint32_t> g_nr{0};

template <class T>
T rd(const uint8_t* p, uintptr_t off) {
  T v;
  std::memcpy(&v, p + off, sizeof v);
  return v;
}

const uint8_t* flow_data(const uint8_t* ctx) {
  const auto* flow = ctx ? rd<const uint8_t*>(ctx, kNodeCtxFlow) : nullptr;
  return flow ? rd<const uint8_t*>(flow, 0) : nullptr;
}

// As RTAlloc builds a tag: view = ctx+0x34 unless ctx+0x30 bit 0; a 32-bit shift (only its low byte survives).
uint32_t tag_of(const uint8_t* ctx, uint32_t name_hash) {
  const uint32_t view = (rd<uint8_t>(ctx, kNodeCtxFlags) & 1) ? 0u : rd<uint32_t>(ctx, kNodeCtxView);
  return name_hash ^ (view << 24);
}

// The engine's GetResource, guarded. Asked for a name whose entry exists but that is not alive at this node (a
// transient between its allocation and last use only), it faults inside the engine; the same checks run here first and
// the lookup is skipped (id 0) when it would. A name not in the table answers 0 in the engine too.
// `kind` (kFlowKind*) is what the caller takes the id for: a texture id and a buffer id index different containers, so
// a name of the other kind answers 0 too - its id would find an unrelated resource. *other (optional) = that happened.
uint32_t get_id(const uint8_t* data, uint32_t tag, uint8_t thread, uint8_t kind = kFlowKindTexture,
                bool* other = nullptr) {
  uint32_t id = 0;
  const uint32_t n_tab = rd<uint32_t>(data, kFlowTabCount), n_buckets = rd<uint32_t>(data, kFlowTabBucketCount);
  if (!n_tab || !n_buckets) return 0;
  const auto* buckets = rd<const uint8_t*>(data, kFlowTabBuckets);
  const auto* entries = rd<const uint8_t*>(data, kFlowTabEntries);
  const uint32_t stride = rd<uint32_t>(data, kFlowTabStride);
  if (!buckets || !entries) return 0;
  uint32_t i = rd<uint32_t>(buckets, size_t(tag % n_buckets) * 4);
  const uint8_t* e = nullptr;
  for (; i != 0xffffffffu; i = rd<uint32_t>(e, 0)) {
    e = entries + size_t(i) * stride;
    if (rd<uint32_t>(e, 4) == tag && rd<uint32_t>(e, 8) == tag) break;
  }
  if (i == 0xffffffffu) return 0;
  const uint8_t* alloc = rd<const uint8_t*>(e, kFlowEntryInstance);
  if (!alloc) {
    uint32_t count = rd<uint32_t>(data, size_t(thread) * kFlowThreadStride + kFlowThreadCount);
    if (count < 1) count = 1;
    const uint64_t key = (uint64_t(thread) << 16) | uint16_t(count - 1);
    const uint32_t n = rd<uint32_t>(e, kFlowEntryIntervalCount);
    const auto* iv = rd<const uint8_t*>(e, kFlowEntryIntervals);
    uint32_t k = 0;
    while (iv && k < n && rd<uint64_t>(iv, size_t(k) * 24 + 8) < key) ++k;
    if (!iv || k == n) return 0;  // the engine would fault here
    alloc = rd<const uint8_t*>(iv, size_t(k ? k - 1 : 0) * 24);  // the one the engine takes
  }
  const uint8_t* res = alloc ? rd<const uint8_t*>(alloc, kFlowRequestResource) : nullptr;
  if (!res) return 0;
  if (rd<uint8_t>(res, kFlowResourceKind) != kind) {
    if (other) *other = true;
    return 0;
  }
  g_get_resource(data, &id, &tag, thread, false);
  return id;
}

Res* res_of(rg_handle h) {
  return h > 0 && static_cast<uint32_t>(h) <= g_nr.load(std::memory_order_acquire) ? &g_r[h - 1] : nullptr;
}

bool d_declare_request(void* data, const void* request, uint8_t thread) {
  prof::Scope prof_scope(prof::kRequest);
  const auto* req = static_cast<const uint8_t*>(request);
  if (req && graph_probe::census()) graph_probe::on_request(data, req);
  if (FlowRecord* r = t_rec; r && req) {
    if (r->n < FlowRecord::kMax) {
      std::memcpy(r->req[r->n], req, FlowRecord::kSize);
      r->thread[r->n] = thread;
      ++r->n;
    } else {
      r->overflow = true;
    }
  }
  prof::Pause engine;
  return g_orig_declare_request(data, request, thread);
}

// The one funnel of every RenderFlow request: the census sees it, a removal records its node's declaration run.
bool d_request(void* data, const void* request, uint8_t thread) {
  prof::Scope prof_scope(prof::kRequest);
  const auto* req = static_cast<const uint8_t*>(request);
  if (req && graph_probe::census()) graph_probe::on_request(data, req);
  if (FlowRecord* r = t_rec; r && req) {
    if (r->n < FlowRecord::kMax) {
      std::memcpy(r->req[r->n], req, FlowRecord::kSize);
      r->thread[r->n] = thread;
      ++r->n;
    } else {
      r->overflow = true;
    }
  }
  prof::Pause engine;
  return g_orig_request(data, request, thread);
}

void d_process(const void* node, const void* ctx, void* builder) {
  prof::Scope prof_scope(prof::kProcess);
  const void* prev_node = t_node;
  const uint8_t* prev_ctx = t_ctx;
  t_node = node;
  t_ctx = static_cast<const uint8_t*>(ctx);
#ifdef RG_FSR_TRACE
  fsr_trace::txaa_enter(node, ctx);
#endif
  {
    prof::Pause engine;
    g_orig(node, ctx, builder);
  }
  t_node = prev_node;
  t_ctx = prev_ctx;
}

// GpuApi texture id -> ID3D12Resource*, from the texture container (docs/internals.md "Resources by name (M5)"): 32768 handles of 0xB0
// after a 0x10 header, refCount at +0 (< 0 = unused), the resource at +8.
void* texture_resource(uint32_t id) {
  if (id == 0 || id > kTexSlots) return nullptr;
  const auto* dev = *reinterpret_cast<const uint8_t* const*>(g_base + kDeviceData);
  if (!dev) return nullptr;
  const uint8_t* h = dev + kTexContainer + kTexHandles + size_t(id - 1) * kTexStride;
  if (rd<int32_t>(h, 0) < 0) return nullptr;
  return rd<void*>(h, kTexResource);
}

struct BufferTable {
  uintptr_t container;
  uint32_t slots;
};

// Detects whether the active GpuBufferTable is the vanilla one (SDeviceData + 0x5C0AE0, 32768 slots) or the expanded
// one installed by GpuBufferTableExpander (SDeviceData + 0x1AE3B40, 65534 slots). Both share SDeviceData::resourcesSpinLock
// at container +0x00 and store numUnused in [0, max_slots] at container +0x08. Cached once a valid header is observed.
BufferTable buffer_table(const uint8_t* dev) {
  static std::atomic<uint8_t> g_state{0};  // 0 = unknown, 1 = vanilla, 2 = expanded
  const uint8_t state = g_state.load(std::memory_order_acquire);
  if (state == 1) return {kBufContainer, kTexSlots};
  if (state == 2) return {kBufContainerExpanded, kBufSlotsExpanded};
  if (!dev) return {kBufContainer, kTexSlots};

  const uintptr_t expected_lock = rd<uintptr_t>(dev, kTexContainer);
  if (!expected_lock) return {kBufContainer, kTexSlots};

  auto check_header = [&](uintptr_t off, uint32_t max_slots) -> bool {
    const uint8_t* p = dev + off;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
      return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (reinterpret_cast<uintptr_t>(p) + kTexHandles > region_end) return false;
    const uintptr_t lock = rd<uintptr_t>(p, 0);
    const int32_t unused = rd<int32_t>(p, 8);
    return lock == expected_lock && unused >= 0 && static_cast<uint32_t>(unused) <= max_slots;
  };

  if (check_header(kBufContainerExpanded, kBufSlotsExpanded)) {
    g_state.store(2, std::memory_order_release);
    if (g_sdk && g_sdk->logger)
      g_sdk->logger->InfoF(g_handle, "render_flow: detected expanded GpuBufferTable at +0x%llx (%u slots)",
                           static_cast<unsigned long long>(kBufContainerExpanded), kBufSlotsExpanded);
    return {kBufContainerExpanded, kBufSlotsExpanded};
  }
  if (check_header(kBufContainer, kTexSlots)) {
    g_state.store(1, std::memory_order_release);
    return {kBufContainer, kTexSlots};
  }
  return {kBufContainer, kTexSlots};
}

}  // namespace

void* engine_buffer(uint32_t id, uint64_t* bytes) {
  if (bytes) *bytes = 0;
  const auto* dev = *reinterpret_cast<const uint8_t* const*>(g_base + kDeviceData);
  if (!dev) return nullptr;
  const BufferTable tab = buffer_table(dev);
  if (id == 0 || id > tab.slots) return nullptr;
  const uint8_t* h = dev + tab.container + kTexHandles + size_t(id - 1) * kTexStride;
  if (rd<int32_t>(h, 0) < 0) return nullptr;
  auto* res = rd<ID3D12Resource*>(h, kBufResource);
  if (res && bytes) *bytes = res->GetDesc().Width;
  return res;
}

bool engine_buffer_span(uint32_t id, ID3D12Resource** resource, uint64_t* offset, uint64_t* bytes) {
  uint64_t remaining = 0;
  const auto va = engine_buffer_va(id, &remaining);
  if (!va) return false;
  auto* res = static_cast<ID3D12Resource*>(engine_buffer(id, nullptr));
  const auto* dev = *reinterpret_cast<const uint8_t* const*>(g_base + kDeviceData);
  if (!res || !dev) return false;
  const BufferTable tab = buffer_table(dev);
  if (id == 0 || id > tab.slots) return false;
  const uint8_t* h = dev + tab.container + kTexHandles + size_t(id - 1) * kTexStride;
  const uint64_t size = rd<uint32_t>(h, kBufByteSize);
  const uint64_t base = res->GetGPUVirtualAddress();
  const auto desc = res->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !size || size > remaining || va < base ||
      va - base >= desc.Width || size > desc.Width - (va - base))
    return false;
  *resource = res;
  *offset = va - base;
  *bytes = size;
  return true;
}

uint64_t engine_buffer_va(uint32_t id, uint64_t* bytes) {
  if (bytes) *bytes = 0;
  const auto* dev = *reinterpret_cast<const uint8_t* const*>(g_base + kDeviceData);
  if (!dev) return 0;
  const BufferTable tab = buffer_table(dev);
  if (id == 0 || id > tab.slots) return 0;
  const uint8_t* h = dev + tab.container + kTexHandles + size_t(id - 1) * kTexStride;
  if (rd<int32_t>(h, 0) < 0) return 0;
  auto* res = rd<ID3D12Resource*>(h, kBufResource);
  const uint64_t va = rd<uint64_t>(h, kBufEntryVa);
  if (!res || !va) return 0;
  const uint64_t base = res->GetGPUVirtualAddress(), end = base + res->GetDesc().Width;
  if (va < base || va >= end) return 0;  // not this resource's: refuse rather than guess
  if (bytes) *bytes = end - va;
  return va;
}

uint64_t buffer_va_raw(uint32_t id) {
  const auto* dev = *reinterpret_cast<const uint8_t* const*>(g_base + kDeviceData);
  if (!dev) return 0;
  const BufferTable tab = buffer_table(dev);
  if (id == 0 || id > tab.slots) return 0;
  const uint8_t* h = dev + tab.container + kTexHandles + size_t(id - 1) * kTexStride;
  return rd<uint64_t>(h, kBufEntryVa);
}

void want() { g_want.store(true); }
bool attached() { return g_attached; }
bool declaring(const void* ctx) {
  const uint8_t* data = flow_data(static_cast<const uint8_t*>(ctx));
  return data && data[kFlowPhase] == kFlowPhaseDeclare;
}
const void* current_node() { return t_node ? t_node : t_job_node; }
bool current_is_job() { return !t_node && t_job_node; }
void job_stats(uint64_t* wrapped, uint64_t* ran, uint64_t* full) {
  *wrapped = g_job_wrapped.load();
  *ran = g_job_ran.load();
  *full = g_job_full.load();
}

uint64_t node_name_hash(const void* node) {
  const auto* vt = node ? *static_cast<const void* const* const*>(node) : nullptr;
  if (!vt) return 0;
  RED4ext::CName cn;
  reinterpret_cast<RED4ext::CName* (*)(const void*, RED4ext::CName*)>(vt[kNodeVtGetName])(node, &cn);
  return cn.hash;
}

bool attach() {
  if (!g_want.load()) return false;
  g_get_resource = reinterpret_cast<GetResource_t>(g_base + kFlowGetTexture);
  g_handle_request = reinterpret_cast<HandleRequest_t>(g_base + kFlowHandleRequest);
  g_declare_request = reinterpret_cast<HandleRequest_t>(g_base + kFlowDeclareRequest);
  g_get_ctx = reinterpret_cast<GetCtx_t>(&get_ctx);
  g_transition = reinterpret_cast<Transition_t>(g_base + kTransitionTexture);
  g_transition_buffer = reinterpret_cast<TransitionBuffer_t>(g_base + kTransitionBuffer);
  g_allocate_range = reinterpret_cast<AllocateRange_t>(g_base + kAllocateRange);
  g_restore_state = reinterpret_cast<RestoreState_t>(g_base + kRestoreState);
  g_attached = attach_hook(kNodeProcess, kGroupProcessRet, reinterpret_cast<void*>(&d_process),
                           reinterpret_cast<void**>(&g_orig), "CRenderNodeBase::Process");
  if (g_attached) fg_rebind::attach();
  if (g_attached)
    g_job_attached = attach_hook(kDispatcherRunJob, kJobRunJobRet, reinterpret_cast<void*>(&d_runjob),
                                 reinterpret_cast<void**>(&g_orig_runjob), "job::Dispatcher::RunJob");
  if (g_attached && (g_want_req.load() || graph_probe::census())) {
    g_req_attached = attach_hook(kFlowHandleRequest, kFlowAccessRet, reinterpret_cast<void*>(&d_request),
                                 reinterpret_cast<void**>(&g_orig_request), "SRenderFlowInternalData::HandleRequest");
    g_declare_req_attached = attach_hook(kFlowDeclareRequest, kFlowDeclareRet, reinterpret_cast<void*>(&d_declare_request),
                                         reinterpret_cast<void**>(&g_orig_declare_request),
                                         "SRenderFlowInternalData::DeclareRequest");
  }
  // A name looked up that nobody publishes: its flow_texture stays NULL and the engine ignores its node_use.
  for (uint32_t i = 0; i < g_nr.load(); ++i) {
    if (g_r[i].origin != kByName) continue;
    bool found = false;
    for (uint32_t j = 0; j < g_nr.load() && !found; ++j) found = g_r[j].origin == kPublished && g_r[j].hash == g_r[i].hash;
    if (!found)
      g_sdk->logger->WarnF(g_handle, "render flow: '%s' is looked up by name, but no client publishes it (node_alloc) - "
                           "it never resolves", g_r[i].name);
  }
  g_sdk->logger->InfoF(g_handle, "render flow: node context %s%s (%u resource(s) by name)",
                       g_attached ? "ATTACHED (CRenderNodeBase::Process)" : "NOT attached",
                       !g_attached ? "" : g_job_attached ? " + jobs carry their node (job::Dispatcher::RunJob)"
                                                         : " - jobs NOT attributed (Dispatcher::RunJob not attached)",
                       g_nr.load());
  return g_attached;
}

void detach() {
  fg_rebind::detach();
  if (g_declare_req_attached) detach_hook(kFlowDeclareRequest);
  g_declare_req_attached = false;
  if (g_req_attached) detach_hook(kFlowHandleRequest);
  g_req_attached = false;
  if (g_job_attached) detach_hook(kDispatcherRunJob);  // records still in flight finish through the thunk
  g_job_attached = false;
  if (g_attached) detach_hook(kNodeProcess);
  g_attached = false;
}

// The module an interface's vtable lives in - "dxgi.dll" there = ReShade's proxy wraps that object.
void module_of_vtable(const void* object, char* out, DWORD size) {
  out[0] = 0;
  HMODULE m = nullptr;
  const void* vt = object ? *static_cast<const void* const*>(object) : nullptr;
  if (vt && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(vt), &m)) {
    char path[MAX_PATH];
    const DWORD n = GetModuleFileNameA(m, path, MAX_PATH);
    const char* base = path;
    for (DWORD i = 0; i < n; ++i)
      if (path[i] == '\\' || path[i] == '/') base = path + i + 1;
    lstrcpynA(out, base, static_cast<int>(size));
  }
}

// M10: as GpuApi::ClearBufferUAV_Zero does - a range from the engine's ring, addressed in its heap with the frame
// resources' descriptor size. The heap must be BOUND on the list: a list the engine has not drawn on yet has none (run
// 18: the driver AV'd on SetGraphicsRootDescriptorTable in Transparents with the clouds - its first drawing node -
// removed). So first the engine's own Hacks::RestoreState: its root signatures (Ensure*RootSignature), then
// SFrameResources::BindDescriptorHeaps (SetDescriptorHeaps + the engine root signature's static tables) - hence the
// client sets ITS root signature only after this call.
uint32_t gpu_descriptors(uint32_t count, rg_descriptors* out) {
  if (out) *out = {};
  if (!out || !count || !g_allocate_range) return 0;
  const auto* lctx = static_cast<const uint8_t*>(g_get_ctx());
  const auto* frame = lctx ? rd<const uint8_t*>(lctx, kCtxFrameRes) : nullptr;
  auto* cl = lctx ? rd<ID3D12GraphicsCommandList*>(lctx, kCtxCmdList) : nullptr;
  auto* dev = *reinterpret_cast<uint8_t* const*>(g_base + kDeviceData);
  if (!frame || !cl || !dev) {
    g_desc_fails.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  DescRange r{};
  g_allocate_range(dev + kDescRangeAllocator, &r, count);
  // The heap must be the ring's (allocator+0x38), shader-visible, and BOUND on this list. SFrameResources[0] is the
  // heap the engine has bound for this context - NULL until the engine's first draw / dispatch on the list (run 20:
  // NULL in Transparents with the clouds removed; BindDescriptorHeaps then returns without binding anything - why
  // runs 18 / 19 AV'd in the driver on a table into nothing). Then we bind what BindDescriptorHeaps would: the ring
  // heap + the sampler heap (allocator+0x60), leaving SFrameResources[0] NULL - the engine still does its own full
  // bind (with its static tables) at its first draw. Otherwise RestoreState (the engine's root signatures + heaps).
  auto* bound = rd<ID3D12DescriptorHeap*>(frame, 0);
  auto* ring_heap = rd<ID3D12DescriptorHeap*>(dev + kDescRangeAllocator, kDescRingHeap);
  auto* sampler_heap = rd<ID3D12DescriptorHeap*>(dev + kDescRangeAllocator, kDescSamplerHeap);
  const D3D12_DESCRIPTOR_HEAP_DESC hd = r.heap ? r.heap->GetDesc() : D3D12_DESCRIPTOR_HEAP_DESC{};
  const bool ok = r.heap && r.heap == ring_heap && (!bound || bound == ring_heap) && sampler_heap &&
                  hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                  (hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && r.offset + count <= hd.NumDescriptors;
  if (!g_desc_logged.exchange(true)) {
    char heap_mod[64], cl_mod[64];
    module_of_vtable(r.heap, heap_mod, sizeof heap_mod);
    module_of_vtable(cl, cl_mod, sizeof cl_mod);
    g_sdk->logger->InfoF(
        g_handle,
        "render flow: engine descriptor range #1 - range heap %p (type %u, flags 0x%x, %u descriptors), offset %u, "
        "count %u | SFrameResources[0] %p, allocator+0x38 %p, allocator+0x60 (samplers) %p | range heap CPU start "
        "0x%llx GPU start 0x%llx, increment %u | vtables: heap in %s, command list in %s | %s",
        static_cast<void*>(r.heap), static_cast<unsigned>(hd.Type), static_cast<unsigned>(hd.Flags),
        hd.NumDescriptors, r.offset, r.count, static_cast<void*>(bound), static_cast<void*>(ring_heap),
        static_cast<void*>(sampler_heap),
        r.heap ? static_cast<unsigned long long>(r.heap->GetCPUDescriptorHandleForHeapStart().ptr) : 0ull,
        r.heap ? static_cast<unsigned long long>(r.heap->GetGPUDescriptorHandleForHeapStart().ptr) : 0ull,
        rd<uint32_t>(frame, kFrameResDescIncrement), heap_mod, cl_mod,
        ok ? (bound ? "HANDED OUT (heaps bound by the engine)" : "HANDED OUT (no heap bound yet - we bind ring + samplers)")
           : "REFUSED - not the ring's shader-visible heap");
  }
  if (!ok) {
    g_desc_fails.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
#ifdef RG_FSR_TRACE
  fsr_trace::descriptors(cl, !bound, r.offset);
#endif
  if (bound) {
    g_restore_state(cl);  // the engine's root signatures, heaps and static tables
  } else {
    ID3D12DescriptorHeap* heaps[2] = {ring_heap, sampler_heap};
    cl->SetDescriptorHeaps(2, heaps);
    g_desc_own_bind.fetch_add(1, std::memory_order_relaxed);
  }
  const uint32_t inc = rd<uint32_t>(frame, kFrameResDescIncrement);
  out->cpu = r.heap->GetCPUDescriptorHandleForHeapStart().ptr + uint64_t(r.offset) * inc;
  out->gpu = r.heap->GetGPUDescriptorHandleForHeapStart().ptr + uint64_t(r.offset) * inc;
  out->increment = inc;
  out->count = count;
  g_desc_allocs.fetch_add(1, std::memory_order_relaxed);
  return 1;
}

void want_requests() {
  g_want_req.store(true);
  g_want.store(true);
}
bool requests_attached() { return g_declare_req_attached && g_req_attached; }
void record_into(FlowRecord* r) { t_rec = r; }

namespace {
// ---- node_remove_clear: the removed node's written textures cleared in its place ----
// Our own CPU-only RTV / DSV heaps on the engine's device; a descriptor is read when the Clear is RECORDED, so a small
// ring reused at once is enough.
constexpr uint32_t kClearRing = 64;
ID3D12Device* g_cdev = nullptr;
ID3D12DescriptorHeap *g_rtv = nullptr, *g_dsv = nullptr;
uint32_t g_rtv_inc = 0, g_dsv_inc = 0;
std::atomic<uint32_t> g_rtv_next{0}, g_dsv_next{0};
std::once_flag g_clear_once;
std::atomic<uint64_t> g_cleared{0}, g_clear_skipped{0};
std::atomic<bool> g_skip_logged{false};
std::atomic<bool> g_member_logged{false}, g_named_logged{false};

void clear_setup() {
  const auto* data = *reinterpret_cast<const uint8_t* const*>(g_base + kDeviceData);
  auto* engine_dev = data ? *reinterpret_cast<IUnknown* const*>(data + kDeviceInData) : nullptr;
  if (!engine_dev || FAILED(engine_dev->QueryInterface(IID_PPV_ARGS(&g_cdev)))) return;
  g_cdev->Release();  // the engine holds it for the process
  D3D12_DESCRIPTOR_HEAP_DESC d{};
  d.NumDescriptors = kClearRing;
  d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  if (FAILED(g_cdev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&g_rtv)))) g_rtv = nullptr;
  d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  if (FAILED(g_cdev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&g_dsv)))) g_dsv = nullptr;
  g_rtv_inc = g_cdev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  g_dsv_inc = g_cdev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
}

DXGI_FORMAT depth_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
    default: return f;
  }
}
DXGI_FORMAT color_format(DXGI_FORMAT f) {  // a typeless color resource: the plain typed view of it
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    default: return f;
  }
}

void skip(const char* why, uint32_t tag, const D3D12_RESOURCE_DESC& d) {
  g_clear_skipped.fetch_add(1, std::memory_order_relaxed);
  if (!g_skip_logged.exchange(true))
    g_sdk->logger->WarnF(g_handle, "node_remove_clear: tag %08x NOT cleared - %s (dimension %u, format %u, flags 0x%x; "
                         "logged once, counted)", tag, why, static_cast<unsigned>(d.Dimension),
                         static_cast<unsigned>(d.Format), static_cast<unsigned>(d.Flags));
}

// Mip 0, every slice: ClearRenderTargetView / ClearDepthStencilView after the engine's own transition (its state
// tracker then knows where the texture is). A texture only a UAV can write is not cleared (v1).
void clear_texture(uint32_t id, uint32_t tag, const float v[4]) {
  std::call_once(g_clear_once, clear_setup);
  auto* res = static_cast<ID3D12Resource*>(texture_resource(id));
  auto* cl_ctx = static_cast<uint8_t*>(g_get_ctx());
  if (!res || !cl_ctx || !g_cdev) return;
  auto* cl = *reinterpret_cast<ID3D12GraphicsCommandList**>(cl_ctx + kCtxCmdList);
  const D3D12_RESOURCE_DESC d = res->GetDesc();
  const bool ds = d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  const bool rt = d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return skip("a buffer", tag, d);
  if (!ds && !rt) return skip("neither a render target nor a depth target (a UAV-only texture)", tag, d);
  if (ds ? !g_dsv : !g_rtv) return skip("no descriptor heap", tag, d);
  const bool ms = d.SampleDesc.Count > 1;
  const bool arr = d.DepthOrArraySize > 1 && d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  if (ds) {
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return skip("a depth target that is not 2D", tag, d);
    D3D12_DEPTH_STENCIL_VIEW_DESC vd{};
    vd.Format = depth_format(d.Format);
    vd.ViewDimension = ms ? (arr ? D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D12_DSV_DIMENSION_TEXTURE2DMS)
                          : (arr ? D3D12_DSV_DIMENSION_TEXTURE2DARRAY : D3D12_DSV_DIMENSION_TEXTURE2D);
    if (ms && arr) vd.Texture2DMSArray.ArraySize = d.DepthOrArraySize;
    else if (arr) vd.Texture2DArray.ArraySize = d.DepthOrArraySize;
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_dsv->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(g_dsv_next.fetch_add(1, std::memory_order_relaxed) % kClearRing) * g_dsv_inc;
    g_cdev->CreateDepthStencilView(res, &vd, h);
    g_transition(cl_ctx, id, D3D12_RESOURCE_STATE_DEPTH_WRITE, 0xffffffffu);
    flush_pending_barriers(cl_ctx);
    const bool stencil = vd.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || vd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    cl->ClearDepthStencilView(h, stencil ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH,
                              v[0], static_cast<UINT8>(v[1]), 0, nullptr);
  } else {
    D3D12_RENDER_TARGET_VIEW_DESC vd{};
    vd.Format = color_format(d.Format);
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
      vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
      vd.Texture3D.WSize = UINT(-1);
    } else if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
      vd.ViewDimension = ms ? (arr ? D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D12_RTV_DIMENSION_TEXTURE2DMS)
                            : (arr ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D);
      if (ms && arr) vd.Texture2DMSArray.ArraySize = d.DepthOrArraySize;
      else if (arr) vd.Texture2DArray.ArraySize = d.DepthOrArraySize;
    } else {
      return skip("a 1D render target", tag, d);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtv->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(g_rtv_next.fetch_add(1, std::memory_order_relaxed) % kClearRing) * g_rtv_inc;
    g_cdev->CreateRenderTargetView(res, &vd, h);
    g_transition(cl_ctx, id, D3D12_RESOURCE_STATE_RENDER_TARGET, 0xffffffffu);
    flush_pending_barriers(cl_ctx);
    cl->ClearRenderTargetView(h, v, 0, nullptr);
  }
  if (g_cleared.fetch_add(1, std::memory_order_relaxed) == 0)
    g_sdk->logger->InfoF(g_handle, "node_remove_clear: first clear - tag %08x, %llux%u x%u, format %u, as a %s target "
                         "to (%g, %g, %g, %g)", tag, static_cast<unsigned long long>(d.Width), d.Height,
                         static_cast<unsigned>(d.DepthOrArraySize), static_cast<unsigned>(d.Format),
                         ds ? "depth" : "render", v[0], v[1], v[2], v[3]);
}
}  // namespace

// The recorded requests, raw, through the engine's own entry (the census still sees them as phase 2). With clears:
// right after a request that begins a WRITE use (RTUseBegin, access bit 2) of a matching resource, it is cleared - the
// node's place in the frame, the resource live and declared.
void replay(const void* node_ctx, const FlowRecord& r, const RemoveClear* clears, uint32_t nclears) {
  const auto* ctx = static_cast<const uint8_t*>(node_ctx);
  auto* data = const_cast<uint8_t*>(flow_data(ctx));
  if (!data) return;
  alignas(8) uint8_t req[FlowRecord::kSize];
  // The node's OWN textures (RTAlloc in its record): what a name_hash 0 rule may clear. A target it only writes INTO
  // (scene colour: the clouds composite there) also gets a write RTUseBegin - clearing it wipes the frame (2026-10-11,
  // the whole screen magenta) - so a shared target is cleared only by its name.
  constexpr uint32_t kMaxOwn = 32;
  uint32_t own[kMaxOwn], nown = 0;
  bool fired[kMaxRemoveClears] = {};
  for (uint32_t i = 0; i < r.n; ++i) {
    std::memcpy(req, r.req[i], sizeof req);
    g_handle_request(data, req, r.thread[i]);
    if (!nclears) continue;
    if (r.req[i][0] == kFlowReqAlloc && nown < kMaxOwn) own[nown++] = rd<uint32_t>(r.req[i], 4);
    if (r.req[i][0] != kFlowReqUseBegin || !(rd<uint32_t>(r.req[i], kFlowRequestPayload) & 2)) continue;
    const uint32_t tag = rd<uint32_t>(r.req[i], 4);
    bool owned = false;
    for (uint32_t k = 0; k < nown && !owned; ++k) owned = own[k] == tag;
    for (uint32_t c = 0; c < nclears; ++c) {
      if (clears[c].name_hash ? tag_of(ctx, clears[c].name_hash) != tag : !owned) continue;
      const uint32_t id = get_id(data, tag, r.thread[i]);
      if (id) clear_texture(id, tag, clears[c].value);
      if (c < kMaxRemoveClears) fired[c] = true;
      break;  // the first matching rule, in registration order
    }
  }
  // A member of a command-list group declares nothing itself (its group declares for it, 2026-10-12: a client removing
  // CRenderNode_ScreenSpacePlanarReflections got no clear and no log). A NAMED rule that met no write in the node's own
  // record is cleared here, at the node's place, if that texture is live now - as flow_texture resolves one.
  for (uint32_t c = 0; c < nclears && c < kMaxRemoveClears; ++c) {
    if (fired[c]) continue;
    if (!clears[c].name_hash) {
      if (!nown && !g_member_logged.exchange(true))
        g_sdk->logger->WarnF(g_handle, "node_remove_clear: a rule with name_hash 0 found nothing - the node allocates "
                             "no texture of its own (a member of a command-list group declares nothing itself): name "
                             "the texture it writes (logged once)");
      continue;
    }
    const uint32_t tag = tag_of(ctx, clears[c].name_hash);
    const uint32_t id = get_id(data, tag, rd<uint8_t>(ctx, kNodeCtxFlowThread));
    if (texture_resource(id)) {
      clear_texture(id, tag, clears[c].value);
    } else if (!g_named_logged.exchange(true)) {
      g_clear_skipped.fetch_add(1, std::memory_order_relaxed);
      g_sdk->logger->WarnF(g_handle, "node_remove_clear: name %08x NOT cleared - the node declared no write of it and "
                           "it is not live at the node's place (logged once)", clears[c].name_hash);
    }
  }
}

void clear_stats(uint64_t* cleared, uint64_t* skipped) {
  *cleared = g_cleared.load();
  *skipped = g_clear_skipped.load();
}

namespace {
rg_handle add_res(const char* name, uint32_t hash, Origin origin) {
  const uint32_t n = g_nr.load();
  if (n >= kMaxHandles) return RG_E_FULL;
  g_r.emplace_back();
  g_r[n].name = name ? name : "?";
  g_r[n].hash = hash;
  g_r[n].origin = origin;
  g_nr.store(n + 1, std::memory_order_release);
  want();
  return static_cast<rg_handle>(n + 1);
}
}  // namespace

uint32_t client_name_hash(const char* name) {
  // "<mod>/<name>": both parts non-empty, printable ASCII, no blanks.
  const char* slash = name ? std::strchr(name, '/') : nullptr;
  if (!slash || slash == name || !slash[1]) return 0;
  uint32_t hash = 0x811c9dc5u;  // FNV-1a 32 (the engine's names are 32-bit constants)
  for (const char* c = name; *c; ++c) {
    if (*c <= ' ' || *c > '~') return 0;
    hash = (hash ^ static_cast<uint8_t>(*c)) * 0x01000193u;
  }
  return hash == 0xdd5f1d0au ? 0u : hash;  // 0xdd5f1d0a is the engine's "nameless" marker
}

rg_handle flow_register(const char* name, uint32_t name_hash) {
  if (!registration_open()) return RG_E_LATE;
  if (name_hash) return add_res(name, name_hash, kEngine);
  const uint32_t h = client_name_hash(name);
  if (!h) {
    clients::reason("a published name is \"<mod>/<name>\" (hash 0 = look it up by that name)");
    return RG_E_ARG;
  }
  return add_res(name, h, kByName);
}

rg_handle flow_publish(const char* name, uint32_t hash) {
  const uint32_t n = g_nr.load();
  for (uint32_t i = 0; i < n; ++i)
    if (g_r[i].origin == kPublished && g_r[i].hash == hash) {
      char why[160];
      std::snprintf(why, sizeof why, "the name '%s' is already published (by '%s' - one publisher per name)", name,
                    g_r[i].name);
      clients::reason(why);
      return RG_E_TAKEN;
    }
  return add_res(name, hash, kPublished);
}

uint32_t flow_hash(rg_handle h) {
  const Res* r = res_of(h);
  return r ? r->hash : 0u;
}

// The engine's RTAlloc / RTUseBegin / RTUseEnd in one: an SRequest on the stack, handed to HandleRequest with the
// node context's flow data and thread. In the declaration run it is recorded; in the real run it is matched to that
// record by its index within the thread and gets the aliasing barrier / discard / retire Resolve placed on it.
void request(const void* node_ctx, uint8_t type, uint32_t name_hash, const void* payload, uint32_t size) {
  const auto* ctx = static_cast<const uint8_t*>(node_ctx);
  auto* data = const_cast<uint8_t*>(flow_data(ctx));
  if (!data) return;
  alignas(8) uint8_t req[kFlowRequestSize] = {};
  req[0] = type;
  req[1] = rd<uint8_t>(ctx, kNodeCtxFlowThread);
  const uint32_t tag = tag_of(ctx, name_hash);
  std::memcpy(req + 4, &tag, 4);
  if (payload) std::memcpy(req + kFlowRequestPayload, payload, size < kFlowDescSize ? size : kFlowDescSize);
  if (data[kFlowPhase] == kFlowPhaseDeclare) {
    if (g_declare_request) g_declare_request(data, req, req[1]);
  } else if (g_handle_request) {
    g_handle_request(data, req, req[1]);
  }
}

namespace {
// The texture id the node recording on this thread sees for r now; 0 outside a node / in the declaration pass /
// not alive. Counts the outcome.
uint32_t resolve(Res* r, uint8_t kind = kFlowKindTexture) {
  const uint8_t* ctx = t_ctx;
  const uint8_t* data = flow_data(ctx);
  // Outside a node, or in the declaration pass (the graph's first run of the frame: nothing is recorded).
  if (!g_attached || !data || data[kFlowPhase] == kFlowPhaseDeclare) {
    r->outside.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  const uint32_t tag = tag_of(ctx, r->hash);
  bool other = false;
  const uint32_t id = get_id(data, tag, rd<uint8_t>(ctx, kNodeCtxFlowThread), kind, &other);
  if (other && !r->kind_logged.exchange(true, std::memory_order_relaxed)) {
    const bool want_buffer = kind == kFlowKindBuffer;
    g_sdk->logger->WarnF(g_handle, "render flow: '%s' (%08x) is a %s - asked for as a %s it answers NULL: use %s (logged "
                         "once)", r->name, r->hash, want_buffer ? "texture" : "buffer", want_buffer ? "buffer" : "texture",
                         want_buffer ? "flow_texture" : "flow_buffer");
  }
  if (!(kind == kFlowKindBuffer ? engine_buffer(id, nullptr) : texture_resource(id))) {
    r->misses.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  r->hits.fetch_add(1, std::memory_order_relaxed);
  if (r->last_id.exchange(id, std::memory_order_relaxed) != id) r->changes.fetch_add(1, std::memory_order_relaxed);
  return id;
}
}  // namespace

void* flow_texture(rg_handle h, uint32_t* gpuapi_id) {
  if (gpuapi_id) *gpuapi_id = 0;
  Res* r = res_of(h);
  const uint32_t id = r ? resolve(r) : 0;
  if (!id) return nullptr;
  if (gpuapi_id) *gpuapi_id = id;
  return texture_resource(id);
}

// Through the engine's own state tracker, so its next bind of the texture starts from the state we left: the
// transition is recorded on the thread's command list context, flushed at once.
uint32_t flow_transition(rg_handle h, uint32_t d3d12_state) {
  Res* r = res_of(h);
  const uint32_t id = r ? resolve(r) : 0;
  void* cl_ctx = id ? g_get_ctx() : nullptr;
  if (!cl_ctx) return 0;
  g_transition(cl_ctx, id, d3d12_state, 0xffffffffu);
  flush_pending_barriers(cl_ctx);
  return 1;
}

// The same for a RenderFlow BUFFER.
void* flow_buffer(rg_handle h, uint32_t* gpuapi_id, uint64_t* bytes) {
  if (gpuapi_id) *gpuapi_id = 0;
  if (bytes) *bytes = 0;
  Res* r = res_of(h);
  const uint32_t id = r ? resolve(r, kFlowKindBuffer) : 0;
  if (!id) return nullptr;
  if (gpuapi_id) *gpuapi_id = id;
  return engine_buffer(id, bytes);
}

uint32_t flow_buffer_transition(rg_handle h, uint32_t d3d12_state) {
  Res* r = res_of(h);
  const uint32_t id = r ? resolve(r, kFlowKindBuffer) : 0;
  void* cl_ctx = id ? g_get_ctx() : nullptr;
  if (!cl_ctx) return 0;
  g_transition_buffer(cl_ctx, id, d3d12_state);
  flush_pending_barriers(cl_ctx);
  return 1;
}

// [Dev] Readback: a name resolved for the node recording on this thread, outside the registered table.
uint32_t resolve_here(uint32_t name_hash, void** resource) {
  if (resource) *resource = nullptr;
  const uint8_t* ctx = t_ctx;
  const uint8_t* data = flow_data(ctx);
  if (!g_attached || !data || data[kFlowPhase] == kFlowPhaseDeclare) return 0;
  const uint32_t tag = tag_of(ctx, name_hash);
  const uint32_t id = get_id(data, tag, rd<uint8_t>(ctx, kNodeCtxFlowThread));
  void* res = texture_resource(id);
  if (!res) return 0;
  if (resource) *resource = res;
  return id;
}

bool transition_here(uint32_t id, uint32_t d3d12_state) {
  void* cl_ctx = id && g_transition ? g_get_ctx() : nullptr;
  if (!cl_ctx) return false;
  g_transition(cl_ctx, id, d3d12_state, 0xffffffffu);
  flush_pending_barriers(cl_ctx);
  return true;
}

void flow_stats(rg_handle h, rg_flow_stats* out) {
  if (!out) return;
  *out = {};
  Res* r = res_of(h);
  if (!r) return;
  out->attached = g_attached ? 1u : 0u;
  out->last_id = r->last_id.load();
  out->hits = r->hits.load();
  out->misses = r->misses.load();
  out->outside = r->outside.load();
  out->id_changes = r->changes.load();
}

}  // namespace core::render_flow
