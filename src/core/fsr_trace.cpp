#include "core/fsr_trace.hpp"

#include <Windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>

#include "core/engine_231.hpp"
#include "core/internal.hpp"

#include <RED4ext/CName.hpp>

namespace core::fsr_trace {
namespace {

using namespace e231;

constexpr uintptr_t kApplyDlssVtable = 0x3219980;
constexpr uintptr_t kApplyTxaaVtable = 0x36d0d30;
constexpr uintptr_t kFirstStaticComputeTableRet = 0xa99003;
constexpr size_t kHistory = 64;
constexpr uint32_t kInitialLines = 36;

struct Event {
  const char* name = nullptr;
  uint64_t sequence = 0;
  uint32_t frame = 0;
  DWORD thread = 0;
  const void* ctx = nullptr;
  const void* ctx_list = nullptr;
  const void* list = nullptr;
  const void* frame_res = nullptr;
  const void* heap = nullptr;
  const void* graphics_root = nullptr;
  const void* compute_root = nullptr;
  const void* pso = nullptr;
  const char* node_name = "-";
  uintptr_t node_vtable_rva = 0;
  uint32_t detail = 0;
  int list_type = -1;
  bool incomplete = false;
};

std::mutex g_mutex;
std::array<Event, kHistory> g_events{};
uint64_t g_sequence = 0;
uint32_t g_lines = 0;
bool g_armed = false;
std::atomic<bool> g_dumped{false};
std::atomic<bool> g_rebind_logged{false};

bool is_node(const void* node, uintptr_t vtable) {
  return node && *static_cast<const uintptr_t*>(node) == g_base + vtable;
}

const void* read_pointer(const void* base, uintptr_t offset) {
  const void* value;
  std::memcpy(&value, static_cast<const uint8_t*>(base) + offset, sizeof value);
  return value;
}

void capture(Event& e, ID3D12GraphicsCommandList* list, const void* node) {
  // Sample raw engine fields for diagnosis. They are the engine's cache, not D3D12 binding queries.
  __try {
    e.frame = *reinterpret_cast<const volatile uint32_t*>(g_base + kRenderFrame);
    e.ctx = reinterpret_cast<const void* (*)()>(g_base + kGetCommandListContext)();
    if (reinterpret_cast<uintptr_t>(e.ctx) >= 0x100000000ull) {
      e.ctx_list = read_pointer(e.ctx, kCtxCmdList);
      e.frame_res = read_pointer(e.ctx, kCtxFrameRes);
      e.graphics_root = read_pointer(e.ctx, kCtxGraphicsRootSig);
      e.compute_root = read_pointer(e.ctx, kCtxComputeRootSig);
      e.pso = read_pointer(e.ctx, kCtxPso);
    }
    e.list = list ? list : e.ctx_list;
    if (e.frame_res) e.heap = read_pointer(e.frame_res, 0);
    if (list) e.list_type = static_cast<int>(list->GetType());
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    e.incomplete = true;
  }
  if (node) {
    __try {
      const auto vtable = *static_cast<const uintptr_t*>(node);
      if (vtable >= g_base) e.node_vtable_rva = vtable - g_base;
      const RED4ext::CName name(render_flow::node_name_hash(node));
      const char* text = name.IsNone() ? nullptr : name.ToString();
      e.node_name = text && *text ? text : "?";
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      e.node_name = "?";
    }
  }
}

void log_event(const char* section, const Event& e) {
  g_sdk->logger->InfoF(g_handle,
      "[fsr trace] %s #%llu frame=%u tid=%lu %s node=%s vtableRva=0x%llx ctx=%p ctxCL=%p cl=%p type=%d fr=%p heap=%p "
      "gfxRS(cache)=%p csRS(cache)=%p pso(cache)=%p detail=%u%s",
      section, static_cast<unsigned long long>(e.sequence), e.frame, e.thread, e.name, e.node_name,
      static_cast<unsigned long long>(e.node_vtable_rva),
      e.ctx, e.ctx_list, e.list, e.list_type, e.frame_res, e.heap, e.graphics_root,
      e.compute_root, e.pso, e.detail, e.incomplete ? " incomplete" : "");
}

Event record(const char* name, ID3D12GraphicsCommandList* list = nullptr, uint32_t detail = 0, bool arm = false,
             const void* node = nullptr) {
  Event e{};
  e.name = name;
  e.thread = GetCurrentThreadId();
  e.detail = detail;
  capture(e, list, node);
  if (arm) {
    std::array<Event, 24> history;
    size_t count = 0;
    {
      std::lock_guard lock(g_mutex);
      if (!g_armed) {
        g_armed = true;
        count = static_cast<size_t>((std::min)(g_sequence, uint64_t{history.size()}));
        for (size_t i = 0; i < count; ++i)
          history[i] = g_events[(g_sequence - count + i) % kHistory];
        g_lines = kInitialLines;
      }
    }
    for (size_t i = 0; i < count; ++i) log_event("history", history[i]);
  }
  bool live;
  {
    std::lock_guard lock(g_mutex);
    e.sequence = ++g_sequence;
    g_events[(e.sequence - 1) % kHistory] = e;
    live = g_lines != 0;
    if (live) --g_lines;
  }
  if (live) log_event("live", e);
  return e;
}

}  // namespace

void prepare_event(const char* event, bool enabled) {
  record(event, nullptr, enabled);
}

void rebound(ID3D12GraphicsCommandList* list) {
  const auto restored = record("post-FG command-list state restored", list, 0, false, render_flow::current_node());
  if (!g_rebind_logged.exchange(true)) log_event("workaround", restored);
}

void txaa_enter(const void* node, const void* ctx) {
  if (is_node(node, kApplyTxaaVtable) && !render_flow::declaring(ctx)) record("TXAA enter");
}

void client_event(const char* event, ID3D12GraphicsCommandList* list, uint32_t detail) {
  if (is_node(render_flow::current_node(), kApplyDlssVtable)) record(event, list, detail);
}

void client_restored(ID3D12GraphicsCommandList* list, uint32_t touched) {
  if (!is_node(render_flow::current_node(), kApplyDlssVtable)) return;
  record("ApplyDLSS restore leave", list, touched);
}

void descriptors(ID3D12GraphicsCommandList* list, bool fallback, uint32_t offset) {
  if (is_node(render_flow::current_node(), kApplyDlssVtable))
    record(fallback ? "ApplyDLSS descriptors fallback" : "ApplyDLSS descriptors engine heap",
           list, offset, true);
}

bool is_bind_fault_frame(uintptr_t ip) {
  return ip == g_base + kFirstStaticComputeTableRet;
}

void dump_on_crash() {
  // A recorded command can fault on any thread. Never wait for the recorder in the exception handler.
  if (g_dumped.load()) return;
  std::array<Event, kHistory> copy;
  uint64_t end;
  {
    std::unique_lock lock(g_mutex, std::try_to_lock);
    if (!lock || !g_armed || g_dumped.exchange(true)) return;
    copy = g_events;
    end = g_sequence;
  }
  const auto start = end > kHistory ? end - kHistory : 0;
  for (auto i = start; i < end; ++i) log_event("crash history", copy[i % kHistory]);
}

}  // namespace core::fsr_trace
