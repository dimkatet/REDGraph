// REDGraphSelfTest - the host's self-tests as a client plugin (selftest.hpp). Which tests run: REDGraphSelfTest.ini
// next to the DLL, [Tests] FlowProbe = true/false (needs REDGraph's [Diagnostics] RenderGraphDump for its census
// files), RtVariantTest = 0/1/2, RtSwapTest = 0/1, PatchScopeTest = 0/1/2, LeaseTexTest = true/false,
// ComposeTest = true/false, StateTest = true/false, WrapUseTest = true/false,
// FlowBufferTest = true/false, DrawTest = true/false, HlslTest = true/false. The tests write into REDGraph's log (host->log).

#include <RED4ext/Common.hpp>
#include <RED4ext/Api/ApiVersion.hpp>
#include <RED4ext/Api/v1/EMainReason.hpp>
#include <RED4ext/Api/v1/PluginHandle.hpp>
#include <RED4ext/Api/v1/PluginInfo.hpp>
#include <RED4ext/Api/v1/Runtime.hpp>
#include <RED4ext/Api/v1/Sdk.hpp>
#include <RED4ext/Api/v1/SemVer.hpp>
#include <RED4ext/Api/v1/Version.hpp>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

#include "hash_literal.hpp"
#include "ini_file.hpp"
#include "selftest.hpp"

namespace {

struct Wanted {
  bool flow = false, lease_tex = false, compose = false, state = false, wrap_use = false, draw = false, hlsl = false,
       reload = false, readback = false, flow_buffer = false, bvh_swap = false, hit_records = false, morph_proxy = false;
  bool morph_stream = false, inlined_draw = false;
  int rtv = 0, swap = 0, scope = 0;
} g_want;

const rg_host* g_morph_host = nullptr;
std::atomic<uint32_t> g_morph_created{0}, g_morph_destroyed{0};

void check_morph_proxy(void* opt_in, uint32_t event, const rg_mesh_proxy_info* info) {
  if (!info || info->struct_size < sizeof(*info) || !info->morphed) return;
  const bool created = event == RG_MESH_PROXY_CREATED;
  const int32_t chunks = g_morph_host->mesh_proxy_chunks(info->proxy, nullptr, 0);
  const bool pass = opt_in && info->skinned && info->mesh_hash && info->component &&
                    (created ? chunks > 0 && uint32_t(chunks) == info->chunk_count : chunks == RG_E_ARG);
  auto& count = created ? g_morph_created : g_morph_destroyed;
  if (pass && count.fetch_add(1, std::memory_order_relaxed) >= 4) return;
  char line[200];
  std::snprintf(line, sizeof line, "selftest: morph proxy %s %s (hash %016llx, handle %d, chunks %d)",
                created ? "CREATED" : "DESTROYED", pass ? "OK" : "FAIL",
                static_cast<unsigned long long>(info->mesh_hash), info->proxy, chunks);
  g_morph_host->log(pass ? RG_LOG_INFO : RG_LOG_ERROR, line);
}

void register_morph_proxy_test(const rg_host* host) {
  static bool opt_in = true;
  if (host->struct_size < offsetof(rg_host, mesh_proxy_subscribe_flags) + sizeof(host->mesh_proxy_subscribe_flags)) {
    host->log(RG_LOG_ERROR, "selftest: morph proxy test needs mesh_proxy_subscribe_flags");
    return;
  }
  g_morph_host = host;
  const rg_handle plain = host->mesh_proxy_subscribe("selftest: ordinary proxies", nullptr, 0, &check_morph_proxy, nullptr);
  const rg_handle morph = host->mesh_proxy_subscribe_flags("selftest: include morph proxies", nullptr, 0,
                                                          &check_morph_proxy, &opt_in, RG_MPF_INCLUDE_MORPH);
  host->log(plain > 0 && morph > 0 ? RG_LOG_INFO : RG_LOG_ERROR,
            plain > 0 && morph > 0 ? "selftest: morph proxy observers subscribed" : "selftest: morph proxy subscribe FAILED");
}

constexpr uint64_t kStreamMeshes[] = {
    0xc15f385337ca3011,  // female V head
    0x8a69dd57d824456f,  // big_beard
    0x76f86a1c502d7a56,  // big_beard_afro
    0x02773bdc5215c71d,  // default
    0x7b105cdf1d651f84,  // fu_manchu
    0xaaadb0f8800576fe,  // handlebar_stache
    0x62b9b8b41981d863,  // jesse_beard
    0x63b8401322e14869,  // logan
    0x2d4285cc06f1aff0,  // maelstrom_full
    0x9449259355d6d72c,  // maelstrom_goatie
    0xde65c29cc4b48799,  // patmc
    0x6096441dded441b5,  // short_afro
    0xdbfd1ba0cc48a687,  // thick_beard_afro
};
constexpr uint64_t kSampleBytes = 2 * 1024 * 1024;
std::mutex g_stream_mx;
std::atomic<uint32_t> g_pending_captures{0};
struct StreamCapture {
  rg_handle proxy = 0;
  uint32_t frame = 0;
  uint64_t size = 0;
  uint64_t host_frame = 0;
  Microsoft::WRL::ComPtr<ID3D12Resource> readback;
  std::vector<uint8_t> indices;
  float quantization[8]{};
};
StreamCapture g_captures[32];

void on_stream_proxy(void*, uint32_t event, const rg_mesh_proxy_info* info) {
  char line[160];
  std::snprintf(line, sizeof line, "morph stream test: %s proxy %d, hash %016llx, chunks %u",
                event == RG_MESH_PROXY_CREATED ? "created" : "destroyed", info->proxy,
                static_cast<unsigned long long>(info->mesh_hash), info->chunk_count);
  g_morph_host->log(RG_LOG_INFO, line);
}

void capture_stream(void*, const rg_mesh_stream_update* update) {
  std::lock_guard<std::mutex> lock(g_stream_mx);
  StreamCapture* free = nullptr;
  uint32_t count = 0;
  for (auto& capture : g_captures) {
    if (!capture.proxy && !free) free = &capture;
    if (capture.proxy != update->proxy) continue;
    if (capture.frame == update->frame) return;
    ++count;
  }
  if (!free || count >= 1) return;
  auto& capture = *free;
  auto* list = static_cast<ID3D12GraphicsCommandList*>(update->cmdlist);
  auto* source = static_cast<ID3D12Resource*>(update->buffer);
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = std::min(kSampleBytes, update->bytes);
  desc.Height = desc.SampleDesc.Count = 1;
  desc.DepthOrArraySize = desc.MipLevels = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&capture.readback)))) {
    g_morph_host->log(RG_LOG_ERROR, "morph stream test: readback allocation failed");
    return;
  }
  rg_vram_stats stats{};
  stats.struct_size = sizeof stats;
  if (g_morph_host->vram_stats(&stats)) {
    capture.readback.Reset();
    return;
  }
  list->CopyBufferRegion(capture.readback.Get(), 0, source, update->offset, desc.Width);
  capture.host_frame = stats.frame;
  capture.proxy = update->proxy;
  capture.frame = update->frame;
  capture.size = desc.Width;
  if (update->struct_size >= sizeof(*update) && update->index_data && update->index_bytes) {
    const auto* indices = static_cast<const uint8_t*>(update->index_data);
    capture.indices.assign(indices, indices + update->index_bytes);
    std::memcpy(capture.quantization, update->quantization, sizeof capture.quantization);
  }
  g_pending_captures.fetch_add(1, std::memory_order_relaxed);
  char line[200];
  std::snprintf(line, sizeof line, "morph stream test: recorded proxy %d, frame %u, offset %llu, stream %llu B, copy %llu B",
                capture.proxy, capture.frame, update->offset, update->bytes, capture.size);
  g_morph_host->log(RG_LOG_INFO, line);
}

void check_stream_readbacks(void*, const rg_draw_info*) {
  if (!g_pending_captures.load(std::memory_order_relaxed)) return;
  rg_vram_stats stats{};
  stats.struct_size = sizeof stats;
  if (g_morph_host->vram_stats(&stats) || stats.fence_completed == UINT64_MAX) return;
  std::lock_guard<std::mutex> lock(g_stream_mx);
  for (auto& capture : g_captures) {
    if (!capture.readback || stats.fence_completed <= capture.host_frame + 2) continue;
    D3D12_RANGE read{0, size_t(capture.size)};
    void* data = nullptr;
    bool pass = false;
    uint64_t hash = 14695981039346656037ull;
    if (SUCCEEDED(capture.readback->Map(0, &read, &data))) {
      const auto* bytes = static_cast<const uint8_t*>(data);
      pass = std::any_of(bytes, bytes + capture.size, [](uint8_t b) { return b != 0; });
      for (uint64_t i = 0; i < capture.size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
      const auto stem = shared::IniFile::module_dir(&g_want) /
          ("morph_stream_" + std::to_string(GetCurrentProcessId()) + "_p" + std::to_string(capture.proxy) +
           "_f" + std::to_string(capture.frame));
      const auto save = [&stem](const char* extension, const void* bytes, size_t size) {
        auto path = stem;
        path += extension;
        std::ofstream out(path, std::ios::binary);
        out.write(static_cast<const char*>(bytes), static_cast<std::streamsize>(size));
        out.close();
        if (!out) g_morph_host->log(RG_LOG_ERROR, "morph stream test: snapshot file write failed");
      };
      save(".bin", data, capture.size);
      if (!capture.indices.empty()) {
        save(".indices.bin", capture.indices.data(), capture.indices.size());
        save(".quant.bin", capture.quantization, sizeof capture.quantization);
      }
      const D3D12_RANGE written{0, 0};
      capture.readback->Unmap(0, &written);
    }
    capture.readback.Reset();
    g_pending_captures.fetch_sub(1, std::memory_order_relaxed);
    char line[200];
    std::snprintf(line, sizeof line, "morph stream test: GPU readback %s, proxy %d, frame %u, fence %llu, hash %016llx, "
                  "index upload %zu B", pass ? "OK" : "FAIL", capture.proxy, capture.frame, stats.fence_completed,
                  hash, capture.indices.size());
    g_morph_host->log(pass ? RG_LOG_INFO : RG_LOG_ERROR, line);
  }
}

void register_morph_stream_test(const rg_host* host) {
  if (host->struct_size < offsetof(rg_host, mesh_proxy_stream_updates) + sizeof(host->mesh_proxy_stream_updates)) {
    host->log(RG_LOG_ERROR, "morph stream test: mesh_proxy_stream_updates unavailable");
    return;
  }
  g_morph_host = host;
  const uint32_t n_meshes = static_cast<uint32_t>(std::size(kStreamMeshes));
  rg_handle sub = host->mesh_proxy_subscribe_flags("selftest: morph vertex streams", kStreamMeshes, n_meshes,
      &on_stream_proxy, nullptr, RG_MPF_INCLUDE_MORPH | RG_MPF_MORPH_INDEX_DATA);
  if (sub == RG_E_ARG)
    sub = host->mesh_proxy_subscribe_flags("selftest: morph vertex streams", kStreamMeshes, n_meshes, &on_stream_proxy,
        nullptr, RG_MPF_INCLUDE_MORPH);
  const auto sky = hash_literal::hash_from_hex("b932ca8eb30728a8635f07647830cfd9");
  const rg_handle tick = host->draw_subscribe("morph stream test: sky PS", RG_STAGE_PS, sky.data(),
                                               &check_stream_readbacks, nullptr);
  const auto result = sub > 0 && tick > 0 ? host->mesh_proxy_stream_updates(sub, &capture_stream, nullptr) : RG_E_ARG;
  host->log(result == 0 ? RG_LOG_INFO : RG_LOG_ERROR,
            result == 0 ? "morph stream test: registered" : "morph stream test: registration FAILED");
}

void on_host(const rg_host* host, void*) {
  char line[360];
  std::snprintf(line, sizeof line,
                "selftest: REDGraph ready - FlowProbe %s, RtVariantTest %d, RtSwapTest %d, PatchScopeTest %d, "
                "LeaseTexTest %s, ComposeTest %s, StateTest %s, WrapUseTest %s, DrawTest %s, HlslTest %s, ReloadTest %s, "
                "ReadbackTest %s, BvhSwapTest %s, HitRecordsTest %s",
                g_want.flow ? "on" : "off", g_want.rtv, g_want.swap, g_want.scope, g_want.lease_tex ? "on" : "off",
                g_want.compose ? "on" : "off", g_want.state ? "on" : "off", g_want.wrap_use ? "on" : "off",
                g_want.draw ? "on" : "off", g_want.hlsl ? "on" : "off",
                g_want.reload ? "on" : "off", g_want.readback ? "on" : "off", g_want.bvh_swap ? "on" : "off",
                g_want.hit_records ? "on" : "off");
  host->log(RG_LOG_INFO, line);
  if (g_want.flow) selftest::flow_probe::register_with(host);
  selftest::rt_variant_test::register_with(host, g_want.rtv);
  selftest::rt_swap_test::register_with(host, g_want.swap);
  selftest::scope_test::register_with(host, g_want.scope);
  selftest::hlsl_test::register_with(host, g_want.hlsl);
  selftest::lease_tex_test::register_with(host, g_want.lease_tex, g_want.hlsl && selftest::hlsl_test::available(host));
  selftest::compose_test::register_with(host, g_want.compose);
  selftest::state_test::register_with(host, g_want.state);
  selftest::wrap_use_test::register_with(host, g_want.wrap_use);
  selftest::flow_buffer_test::register_with(host, g_want.flow_buffer);
  selftest::draw_test::register_with(host, g_want.draw);
  selftest::inlined_draw_test::register_with(host, g_want.inlined_draw);
  selftest::reload_test::register_with(host, g_want.reload);
  selftest::readback_test::register_with(host, g_want.readback);
  selftest::bvh_swap_test::register_with(host, g_want.bvh_swap);
  selftest::hit_records_test::register_with(host, g_want.hit_records);
  if (g_want.morph_proxy) register_morph_proxy_test(host);
  if (g_want.morph_stream) register_morph_stream_test(host);
}

}  // namespace

RED4EXT_C_EXPORT bool RED4EXT_CALL Main(RED4ext::v1::PluginHandle handle, RED4ext::v1::EMainReason reason,
                                        const RED4ext::v1::Sdk* sdk) {
  if (reason != RED4ext::v1::EMainReason::Load) return true;
  shared::IniFile ini;
  const auto path = shared::IniFile::module_dir(&g_want) / "REDGraphSelfTest.ini";
  if (ini.read(path)) {
    if (const std::string* s = ini.find("Tests", "FlowProbe")) g_want.flow = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "RtVariantTest")) g_want.rtv = std::atoi(s->c_str());
    if (const std::string* s = ini.find("Tests", "RtSwapTest")) g_want.swap = std::atoi(s->c_str());
    if (const std::string* s = ini.find("Tests", "PatchScopeTest")) g_want.scope = std::atoi(s->c_str());
    if (const std::string* s = ini.find("Tests", "LeaseTexTest")) g_want.lease_tex = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "ComposeTest")) g_want.compose = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "StateTest")) g_want.state = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "WrapUseTest")) g_want.wrap_use = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "FlowBufferTest")) g_want.flow_buffer = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "DrawTest")) g_want.draw = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "InlinedDrawTest")) g_want.inlined_draw = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "HlslTest")) g_want.hlsl = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "ReloadTest")) g_want.reload = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "ReadbackTest")) g_want.readback = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "BvhSwapTest")) g_want.bvh_swap = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "HitRecordsTest")) g_want.hit_records = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "MorphProxyTest")) g_want.morph_proxy = *s == "true" || *s == "1";
    if (const std::string* s = ini.find("Tests", "MorphStreamTest")) g_want.morph_stream = *s == "true" || *s == "1";
  }
  const int r = rg_host_when_ready(&on_host, nullptr);
  sdk->logger->InfoF(handle, "REDGraphSelfTest: %s, host %s", path.string().c_str(),
                     r > 0 ? "ready" : (r == 0 ? "waited for" : "NOT FOUND"));
  return true;
}

RED4EXT_C_EXPORT void RED4EXT_CALL Query(RED4ext::v1::PluginInfo* info) {
  info->name = L"REDGraph Self-Test";
  info->author = L"REDGraph contributors";
  info->version = RED4EXT_V1_SEMVER(0, 1, 0);
  info->runtime = RED4EXT_V1_FILEVER(3, 0, 88, 65183);
  info->sdk = RED4EXT_V1_SDK_VERSION_CURRENT;
}

RED4EXT_C_EXPORT uint32_t RED4EXT_CALL Supports() { return RED4EXT_API_VERSION_1; }
