#include "context251.hpp"
#include "core/fg_rebind.hpp"

#include <d3d12.h>
#include <intrin.h>

#include <cstring>

#include "core/engine_231.hpp"
#include "core/internal.hpp"
#ifdef RG_FSR_TRACE
#include "core/fsr_trace.hpp"
#endif

namespace core::fg_rebind {
namespace {

using namespace e231;

constexpr uintptr_t kApplyDlssVtable = 0x3219980;
constexpr uintptr_t kFgPrepare = 0x22883e0;
constexpr uintptr_t kFgPrepareEnabled = 0x2288250;
constexpr uintptr_t kFgPrepareEnabledRet = 0x2288409;
constexpr uintptr_t kFgPrepareRet = 0x2287883;
constexpr uintptr_t kFgDispatch = 0x22887ed;
constexpr uintptr_t kRestoreEnsureComputeRet = 0x2fa52af;
constexpr uintptr_t kRestoreBindHeapsRet = 0x2fa52da;

using PrepareFn = void (*)(void*, const void*, uint32_t, uint32_t, uint32_t);
PrepareFn g_prepare = nullptr;
bool g_attached = false;

struct Recording {
  uint8_t* ctx = nullptr;
  ID3D12GraphicsCommandList* list = nullptr;
  uint32_t frame = 0;
};

thread_local Recording t_client_restore;

uint32_t render_frame() {
  return *reinterpret_cast<const volatile uint32_t*>(g_base + kRenderFrame);
}

bool matches(const Recording& recording) {
  if (!recording.list || render_frame() != recording.frame) return false;
  auto* ctx = core::port251::context();
  return ctx == recording.ctx && *reinterpret_cast<ID3D12GraphicsCommandList**>(ctx + kCtxCmdList) == recording.list;
}

void prepare(void* fsr, const void* node_ctx, uint32_t depth, uint32_t motion, uint32_t flags) {
  const bool from_upscaler = reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_base + kFgPrepareRet;
#ifdef RG_FSR_TRACE
  const bool track = from_upscaler;
#else
  const bool track = from_upscaler && t_client_restore.list;
#endif
  if (!track) {
    g_prepare(fsr, node_ctx, depth, motion, flags);
    return;
  }
  const Recording recording = t_client_restore;
  t_client_restore = {};
  const bool enabled = reinterpret_cast<bool (*)(const void*)>(g_base + kFgPrepareEnabled)(fsr);
#ifdef RG_FSR_TRACE
  fsr_trace::prepare_event("FG helper enter (detail=prepare enabled)", enabled);
#endif
  const bool restore = enabled && matches(recording);
  g_prepare(fsr, node_ctx, depth, motion, flags);
#ifdef RG_FSR_TRACE
  fsr_trace::prepare_event("FG helper leave (detail=prepare enabled)", enabled);
#endif
  if (!restore || !matches(recording)) return;

  // FFX changes command-list state outside the engine cache. Restore it before the next
  // node can bind tables, including when the engine reuses its current descriptor heap.
  auto* ctx = recording.ctx;
  auto* list = recording.list;
  const auto* frame = *reinterpret_cast<const void* const*>(ctx + kCtxFrameRes);
  if (!frame) return;
  const auto type = list->GetType();
  if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
    reinterpret_cast<void (*)(ID3D12GraphicsCommandList*)>(g_base + kRestoreState)(list);
    ctx[kCtxGraphicsDirty] = 1;
  } else if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
    *reinterpret_cast<void**>(ctx + kCtxComputeRootSig) = nullptr;
    reinterpret_cast<void (*)(uint8_t*, bool)>(g_base + kEnsureComputeRootSig)(ctx, false);
    reinterpret_cast<void (*)(const void*, ID3D12GraphicsCommandList*, bool)>(g_base + kBindDescriptorHeaps)(
        frame, list, false);
  } else {
    return;
  }
  *reinterpret_cast<void**>(ctx + kCtxPso) = nullptr;
  ctx[kCtxComputeDirty] = 1;
#ifdef RG_FSR_TRACE
  fsr_trace::rebound(list);
#endif
}

}  // namespace

void attach() {
  if (!kEnsureComputeRootSig) return;
  constexpr uint8_t dispatch[] = {0xff, 0x15, 0xe5, 0xb7, 0xd6, 0x00};
  if (std::memcmp(reinterpret_cast<const void*>(g_base + kFgDispatch), dispatch, sizeof dispatch) != 0 ||
      !call_site_ok(g_base, kFgPrepareEnabledRet, kFgPrepareEnabled) ||
      !call_site_ok(g_base, kRestoreEnsureComputeRet, kEnsureComputeRootSig) ||
      !call_site_ok(g_base, kRestoreBindHeapsRet, kBindDescriptorHeaps)) {
    g_sdk->logger->Warn(g_handle, "render flow: FSR frame generation state restore unavailable on this executable");
    return;
  }
  g_attached = attach_hook(kFgPrepare, kFgPrepareRet, reinterpret_cast<void*>(&prepare),
                          reinterpret_cast<void**>(&g_prepare), "FSR frame generation state restore");
  if (g_attached)
    g_sdk->logger->Info(g_handle, "render flow: FSR frame generation state restore ATTACHED");
}

void detach() {
  if (g_attached) detach_hook(kFgPrepare);
  g_attached = false;
}

void client_restored(uint8_t* ctx, ID3D12GraphicsCommandList* list) {
  if (!g_attached) return;
  const auto* node = render_flow::current_node();
  if (node && *static_cast<const uintptr_t*>(node) == g_base + kApplyDlssVtable)
    t_client_restore = {ctx, list, render_frame()};
}

}  // namespace core::fg_rebind
