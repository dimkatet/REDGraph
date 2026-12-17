// flow_buffer / flow_buffer_transition ([Tests] FlowBufferTest): a wrap of CRenderNode_RenderLightBuffers (Lighting)
// asks for two engine resources by name, each as both kinds:
//   f88cec00, the clustered lights' list (CClusteredDeferred::CreateBuffers) - a BUFFER: flow_buffer answers a D3D12
//   buffer, flow_texture and flow_transition NULL / 0;
//   61f178d4, the scene depth - a TEXTURE: flow_texture answers, flow_buffer and flow_buffer_transition NULL / 0.
// Then the list is put in COPY_SOURCE through flow_buffer_transition and its first 256 bytes are copied to a readback
// ring. A slot is read and reused only after the host's direct-queue fence has passed its recording frame.
// The 2.51 m_clusteredInitCull and m_clusteredBinPack shaders allocate list entries at atomicAdd(counter, 1) + 1.
// Their consumers terminate on index 0 and never decode word 0. Each other entry's upper 20 bits carry its next index.
// Out-of-range entries log their source run and raw value. PASS still requires a readback with data and no errors.
// Nothing on screen.

#include <d3d12.h>

#include <cstddef>
#include <cstdio>

#include "selftest.hpp"

namespace selftest::flow_buffer_test {
namespace {

constexpr uint32_t kRing = 4, kCopyBytes = 256, kSummaryInterval = 300;
constexpr uint32_t kFirstListEntry = 1, kLightIndexMask = 0x7ff;

const rg_host* g_host = nullptr;
rg_handle g_list = 0, g_depth = 0;
ID3D12Resource* g_rb = nullptr;
struct ReadbackSlot {
  uint64_t fence = 0;  // 0 = free
  uint64_t bytes = 0;
  uint32_t run = 0, view = 0, id = 0;
};
ReadbackSlot g_slots[kRing];
// The wrap runs on one recording thread at a time.
uint32_t g_runs = 0;
uint64_t g_buffer_ok = 0, g_texture_ok = 0, g_wrong_kind = 0, g_miss = 0;
uint64_t g_read = 0, g_set = 0, g_reserved_all_ones = 0, g_outside = 0;
uint64_t g_transition_failed = 0, g_readback_failed = 0, g_busy = 0;

bool failed() {
  return g_wrong_kind || g_miss || g_outside || g_transition_failed || g_readback_failed;
}

void on_device(void*, void* device) {
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC rd{};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rd.Width = kRing * kCopyBytes;
  rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
  rd.SampleDesc.Count = 1;
  rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (FAILED(static_cast<ID3D12Device*>(device)->CreateCommittedResource(
          &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_rb))))
    g_host->log(RG_LOG_ERROR, "flow buffer test: readback buffer not created -> FAIL");
}

uint32_t on_lights(void*, const rg_node_info* info) {
  if (!g_rb) return 0;
  const bool was_bad = failed();
  const uint32_t run = ++g_runs;
  uint32_t id = 0;
  uint64_t bytes = 0;
  auto* list = static_cast<ID3D12Resource*>(g_host->flow_buffer(g_list, &id, &bytes));
  const bool buffer_ok = list && list->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && id && bytes;
  if (!list) ++g_miss;
  else if (buffer_ok) ++g_buffer_ok;
  else ++g_wrong_kind;
  if (g_host->flow_texture(g_list, nullptr) || g_host->flow_transition(g_list, D3D12_RESOURCE_STATE_COPY_SOURCE))
    ++g_wrong_kind;
  auto* depth = static_cast<ID3D12Resource*>(g_host->flow_texture(g_depth, nullptr));
  if (!depth) ++g_miss;
  else if (depth->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) ++g_texture_ok;
  else ++g_wrong_kind;
  if (g_host->flow_buffer(g_depth, nullptr, nullptr) ||
      g_host->flow_buffer_transition(g_depth, D3D12_RESOURCE_STATE_COPY_SOURCE))
    ++g_wrong_kind;

  const uint64_t va = buffer_ok ? g_host->engine_buffer_va(id, nullptr) : 0;
  const uint64_t base = buffer_ok ? list->GetGPUVirtualAddress() : 0;
  const uint64_t offset = va >= base ? va - base : 0;
  if (buffer_ok) {
    auto* cl = static_cast<ID3D12GraphicsCommandList*>(info->cmdlist);
    rg_vram_stats stats{};
    stats.struct_size = sizeof(stats);
    if ((va && va < base) || offset > bytes || bytes - offset < kCopyBytes || !cl ||
        cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || g_host->vram_stats(&stats) ||
        !stats.frame || stats.fence_completed == UINT64_MAX) {
      ++g_readback_failed;
    } else {
      for (uint32_t i = 0; i < kRing; ++i) {
        auto& slot = g_slots[i];
        if (!slot.fence || stats.fence_completed < slot.fence) continue;
        const D3D12_RANGE range{i * kCopyBytes, (i + 1) * kCopyBytes};
        void* map = nullptr;
        if (FAILED(g_rb->Map(0, &range, &map))) {
          ++g_readback_failed;
        } else {
          ++g_read;
          const auto* data = static_cast<const uint32_t*>(map) + range.Begin / sizeof(uint32_t);
          const uint64_t entries = slot.bytes / sizeof(uint32_t);
          if (data[0] == UINT32_MAX) ++g_reserved_all_ones;
          for (uint32_t j = kFirstListEntry; j < kCopyBytes / sizeof(uint32_t); ++j) {
            const uint32_t raw = data[j];
            if (raw) ++g_set;
            const uint32_t next = raw >> 12;
            if (next < entries) continue;
            ++g_outside;
            if (g_outside <= 32 || (g_outside & (g_outside - 1)) == 0) {
              char line[256];
              std::snprintf(line, sizeof line,
                            "flow buffer test: out-of-range next #%llu | source run %u frame %llu view %u buffer %u "
                            "entry %u raw 0x%08x next %u light %u, valid next < %llu | read at run %u",
                            static_cast<unsigned long long>(g_outside), slot.run,
                            static_cast<unsigned long long>(slot.fence - 1), slot.view, slot.id, j, raw, next,
                            raw & kLightIndexMask, static_cast<unsigned long long>(entries), run);
              g_host->log(RG_LOG_ERROR, line);
            }
          }
          const D3D12_RANGE no_writes{0, 0};
          g_rb->Unmap(0, &no_writes);
        }
        slot.fence = 0;
      }
      if (!g_host->flow_buffer_transition(g_list, D3D12_RESOURCE_STATE_COPY_SOURCE)) {
        ++g_transition_failed;
      } else {
        uint32_t slot = 0;
        while (slot < kRing && g_slots[slot].fence) ++slot;
        if (slot == kRing) {
          ++g_busy;
        } else {
          cl->CopyBufferRegion(g_rb, slot * kCopyBytes, list, offset, kCopyBytes);
          // The host signals before recording each graph. Wait for a later frame's signal on the direct queue.
          g_slots[slot] = {stats.frame + 1, bytes - offset, run, info->view, id};
        }
      }
    }
  }

  const bool bad = failed();
  if (run != 1 && run != 60 && run % kSummaryInterval && (was_bad || !bad)) return 0;
  const bool pass = !bad && g_buffer_ok && g_texture_ok && g_read && g_set;
  char line[512];
  std::snprintf(line, sizeof line,
                "flow buffer test #%u: f88cec00 as a buffer ok %llu (id %u, %llu B, data at +%llu), 61f178d4 as a texture "
                "ok %llu, wrong kind %llu, miss %llu | readbacks %llu: entries set %llu, outside the buffer %llu, "
                "reserved ffffffff %llu, ring busy %llu, transition failures %llu, readback failures %llu -> %s",
                run, static_cast<unsigned long long>(g_buffer_ok), id, static_cast<unsigned long long>(bytes),
                static_cast<unsigned long long>(offset), static_cast<unsigned long long>(g_texture_ok),
                static_cast<unsigned long long>(g_wrong_kind), static_cast<unsigned long long>(g_miss),
                static_cast<unsigned long long>(g_read), static_cast<unsigned long long>(g_set),
                static_cast<unsigned long long>(g_outside), static_cast<unsigned long long>(g_reserved_all_ones),
                static_cast<unsigned long long>(g_busy),
                static_cast<unsigned long long>(g_transition_failed), static_cast<unsigned long long>(g_readback_failed),
                bad ? "FAIL" : pass ? "PASS" : "WAIT");
  g_host->log(bad ? RG_LOG_ERROR : RG_LOG_INFO, line);
  return 0;  // a copy: no PSO, root signature or heaps touched
}

}  // namespace

void register_with(const rg_host* host, bool on) {
  if (!on) return;
  g_host = host;
  if (host->struct_size < offsetof(rg_host, flow_buffer_transition) + sizeof(void*)) {
    host->log(RG_LOG_ERROR, "flow buffer test: the host is older than flow_buffer - not run");
    return;
  }
  g_list = host->flow_register("clustered light list", 0xf88cec00u);
  g_depth = host->flow_register("scene depth", 0x61f178d4u);
  const rg_handle wrap = host->node_wrap("CRenderNode_RenderLightBuffers", &on_lights, nullptr, nullptr);
  const bool ok = g_list > 0 && g_depth > 0 && wrap > 0 && host->device_ready(&on_device, nullptr) >= 0;
  host->log(ok ? RG_LOG_INFO : RG_LOG_ERROR,
            ok ? "flow buffer test: registered" : "flow buffer test: NOT registered");
}

}  // namespace selftest::flow_buffer_test
