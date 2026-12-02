#pragma once

#include <cstdint>

struct ID3D12GraphicsCommandList;

namespace core::fg_rebind {

void attach();
void detach();
void client_restored(uint8_t* ctx, ID3D12GraphicsCommandList* list);

}  // namespace core::fg_rebind
