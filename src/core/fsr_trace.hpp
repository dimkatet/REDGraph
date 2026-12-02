#pragma once

#include <cstdint>

struct ID3D12GraphicsCommandList;

namespace core::fsr_trace {

void prepare_event(const char* event, bool enabled);
void rebound(ID3D12GraphicsCommandList* list);
void txaa_enter(const void* node, const void* ctx);
void client_event(const char* event, ID3D12GraphicsCommandList* list, uint32_t detail = 0);
void client_restored(ID3D12GraphicsCommandList* list, uint32_t touched);
void descriptors(ID3D12GraphicsCommandList* list, bool fallback, uint32_t offset);
bool is_bind_fault_frame(uintptr_t ip);
void dump_on_crash();

}  // namespace core::fsr_trace
