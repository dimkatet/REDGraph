#pragma once

#include <d3d12.h>
#include <intrin.h>
#include "engine_231.hpp"

namespace core::port251 {
// All three Setup paths read the current list on its owning render thread. No cached context across jobs.
inline uint8_t* context() {
  auto** tls = reinterpret_cast<uint8_t**>(__readgsqword(0x58));
  if (!tls || !tls[0] || !tls[0][e231::kTlsReady]) return nullptr;
  auto* ctx = *reinterpret_cast<uint8_t**>(tls[0] + e231::kCommandListTls);
  // The engine can leave a low sentinel between lists (see render_nodes::current_ctx).
  return reinterpret_cast<uintptr_t>(ctx) < 0x100000000ull ? nullptr : ctx;
}

inline void flush(void* ptr) {
  auto* ctx = static_cast<uint8_t*>(ptr);
  auto& count = *reinterpret_cast<uint32_t*>(ctx + e231::kCtxPendingBarrierCount);
  if (!count) return;
  auto* list = *reinterpret_cast<ID3D12GraphicsCommandList**>(ctx + e231::kCtxCmdList);
  auto* pending = *reinterpret_cast<D3D12_RESOURCE_BARRIER**>(ctx + e231::kCtxPendingBarriers);
  list->ResourceBarrier(count, pending);
  count = 0;
}
}  // namespace core::port251
