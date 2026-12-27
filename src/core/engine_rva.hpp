#pragma once

// Every 2.31 address and struct offset the host uses, in one place (docs/internals.md "Finding engine addresses";
// scripts/exe_re.py). RVAs relative to the exe base. The game version is fixed at 2.31 by design; the call-site checks
// below cost nothing and stay.

#include <cstdint>
#include <cstring>
#include <intrin.h>

namespace core::rva {

// ---- PSO creation and bind (M1) ----
// PSOSubCache<desc>::Create(self, ComPtr* out, base, u32, u32 key, const desc*) - every PSO of that kind the engine
// makes, with the FULL desc (all stages' bytecode). Only caller: PSOSubCache::Compile.
constexpr uintptr_t kComputeSubCacheCreate = 0x39202b0;
constexpr uintptr_t kGraphicsSubCacheCreate = 0x391f840;
constexpr uintptr_t kComputeCompileRet = 0x3920029;   // PSOSubCache<compute>::Compile -> Create
constexpr uintptr_t kGraphicsCompileRet = 0x391f5ad;  // PSOSubCache<graphics>::Compile -> Create
// SetupForDispatch / SetupForDraw (2.51 inlined ComputePSO::CreatePSO / GraphicsPSO::CreatePSO into them).
constexpr uintptr_t kComputeCreatePSO = 0x38fcc20;
constexpr uintptr_t kGraphicsCreatePSO = 0x38fc920;
constexpr uintptr_t kSetupForDispatchRet = 0x35b062d;  // CRenderShaderCompute::Dispatch -> SetupForDispatch
constexpr uintptr_t kSetupForDrawRet = 0x38fd294;      // GpuApi::DrawIndexedPrimitive -> SetupForDraw

// ---- descriptor tables (M2, feasibility 0.11) ----
constexpr uintptr_t kUpdateRootParams = 0x3921a70;  // SFrameResources::UpdateRootParams(fr, ctx, bool rays)
constexpr uintptr_t kBindDescriptor = 0x336d3c;    // SFrameResources::BindDescriptor (2.51: inlined)
constexpr uintptr_t kSetupForDrawUrpRet = 0x38fc9d9;  // GpuApi::SetupForDraw -> UpdateRootParams
constexpr uintptr_t kBindCbDescRet = 0x336c63;       // GpuApi::BindConstantBuffer -> BindDescriptor
// The GpuApi device data and, inside it, the ID3D12Device the engine calls CopyDescriptors on - ReShade's proxy when
// ReShade is loaded. Anything the ENGINE consumes (heaps, descriptors) must live on THAT device (docs/internals.md
// "Core rules").
constexpr uintptr_t kDeviceData = 0x4fd3db8;
constexpr uintptr_t kDeviceInData = 0x14104a8;
constexpr uintptr_t kDirectQueueInData = 0x14104d0;  // ComPtr<ID3D12CommandQueue> (RED4ext.SDK GpuApi/DeviceData.hpp)
// GpuApi::InitDevice(const DeviceParams&) - creates the device and the global root signatures; every RED4ext plugin's
// Load has run before it (feasibility 0.1), no PSO / state object exists yet. The host's registration window closes
// and its hooks attach at its entry (core::arm).
constexpr uintptr_t kGpuInitDevice = 0x38df3e0;
constexpr uintptr_t kGpuInitDeviceRet = 0x33caf55;  // CRenderInterface::Init -> it

// GpuApi::GpuCrashReport(bool) - the engine's own GPU-crash path (breadcrumbs, Aftermath, then its fatal error
// "Gpu Crash for unknown reasons!", gpuApiDX12Error.cpp:42), which ends the process before the crash log's 500 ms
// watchdog sees the removed device. Two callers: Present on DXGI_ERROR_DEVICE_REMOVED / _RESET, and CheckHR_Internal.
constexpr uintptr_t kGpuCrashReport = 0x390bc90;
constexpr uintptr_t kPresentCrashReportRet = 0x38fc456;  // GpuApi::Present -> it
constexpr uintptr_t kCheckHrCrashReportRet = 0x38dbc66;  // GpuApi::CheckHR -> it

// ---- RT state objects (M3, feasibility 0.7 / 0.7b) ----
constexpr uintptr_t kCreateStateObject = 0x39033b0;   // bool(StateObjectData* out, const u32* blob id)
constexpr uintptr_t kContainerCreateRet = 0x39039df;  // ResourceContainer<StateObject>::Create -> it (the only caller)
constexpr uintptr_t kBlobContainer = 0xbdcb00;       // in the device data: entries {ptr, u32 size} at +0x18 + (id-1)*32
constexpr uint32_t kCposMagic = 0x534f5043;          // "CPOS"
// The creator's subobject append: (u8* arr, const D3D12_STATE_SUBOBJECT*) - arr = 64 x 16 B, count u32 at +0x400, no
// bounds check. Called only from the creator; the DXIL library goes in at 0x140316143 (NumExports 0 = export all).
constexpr uintptr_t kSubobjectAdd = 0x782eec;
constexpr uintptr_t kSubobjectAddLibRet = 0x782c9c;  // the creator -> it, for the DXIL library
constexpr uint32_t kSubobjectMax = 64, kSubobjectCount = 0x400;
// The CPOS header (2.5, read off the creator): +5 collection (state-object type 0, else a pipeline), +6 export count,
// +7 hit-group count, +8 u64 bit per export = a hit group (three UTF-16 names: closest-hit, any-hit, the group; else
// one), +0x10 the names, +0x14 the DXIL, +0x18 max recursion, +0x19 max payload bytes, +0x1a max attribute bytes. The
// creator's subobjects: [0] pipeline config (0xc with ALLOW_OPACITY_MICROMAPS when OMM is on, else 0xa), [1] shader
// config, [2] the global and [3] the local root signature (device data +0x1410648 / +0x1410650, unassociated), [4] the
// DXIL library, then one TRIANGLES hit group per hit-group export, then (a pipeline) the collections it links - their
// ids in a u32 vector at `in + 8`.
constexpr uint32_t kCposCollection = 5, kCposExports = 6, kCposHitGroups = 7, kCposHitGroupMask = 8,
                   kCposNames = 0x10, kCposPayload = 0x19;
// NvAPI_D3D12_SetCreatePipelineStateOptions (statically linked; interface 0x5c607a27): GpuApi::InitDevice calls it
// once, {0x10008, flags 1 = ENABLE_OMM_SUPPORT}, only when OMM is on - and a non-zero return turns OMM off.
constexpr uintptr_t kNvSetCreatePsoOptions = 0x91c0;
constexpr uintptr_t kNvSetCreatePsoOptionsRet = 0x38e0435;  // GpuApi::InitDevice -> it

// ---- command lists (M4, phase 4) ----
// 2.51 inlined GpuApi::DispatchCompute and GpuApi::DispatchIndirectCompute into CRenderShaderCompute::Dispatch /
// DispatchIndirect.
constexpr uintptr_t kDispatchCompute = 0x35b05d0;  // CRenderShaderCompute::Dispatch(self, x, y, z)
constexpr uint8_t kDispatchComputeHead[16] = {0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74,
                                              0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B};
// CRenderShaderCompute::DispatchIndirect(self): the args buffer is ctx+0x6c/+0x70 (BindIndirectArgs); it calls
// SetupForDispatch itself, then ExecuteIndirect (list vslot 0x1d8).
constexpr uintptr_t kDispatchIndirectCompute = 0x35b0660;
constexpr uint8_t kDispatchIndirectComputeHead[16] = {0x48, 0x83, 0xEC, 0x48, 0x8B, 0x41, 0x20, 0xFF,
                                                      0xC8, 0x3D, 0xFE, 0xFF, 0xFF, 0x7F, 0x0F, 0x87};
constexpr uintptr_t kGetCommandListContext = 0x337230;   // inlined in 2.51; use get_ctx()
// The graphics wing: EVERY draw goes through SetupForDraw (2.51: 16 call sites). Five entries are functions of their own
// and are hooked; DrawPrimitive, DrawIndexedPrimitiveIndirect and DrawIndexedPrimitiveIndirectNoBuffers are inlined into
// their callers (kInlinedDraws). Each records ONE D3D12 draw at its end, skipped when the PSO came back NULL (still compiling): the graphics-dirty byte
// (kCtxGraphicsDirty) is then still 1. The bind is skipped too while that byte is 0 - a batch of draws resolves its PSO
// once - so "which PSO drew" is ctx+0x3d0, not the last bind.
//   DrawIndexedPrimitive(type, base_vertex, start_index, index_count, instances, start_instance) -> DrawIndexedInstanced
//   DrawPrimitive(type, ?, count, ?) -> DrawInstanced(count, 1, 0, 0)       (its 3rd arg; SetupForDraw gets type 3)
//   Full-screen helper (2.51): binds the shader set, then SetupForDraw(ctx, 2) and DrawInstanced(3, 1, 0, 0)
//   Draw[Indexed]Primitive[Indirect][NoBuffers](type, ?) -> ExecuteIndirect(device data + kCmdSig*, 1,
//     GetD3DBuffer(ctx + kCtxIndirectArgs), [ctx + kCtxIndirectOffset], NULL, 0)
//   DrawSystemPrimitive / DrawSystemIndexedPrimitive_Impl - vertices uploaded for the draw, then DrawInstanced /
//     DrawIndexedInstanced (UI / debug)
constexpr uintptr_t kDrawIndexedPrimitive = 0x38fd240;
constexpr uintptr_t kDrawIndexedPrimitiveRet = 0x34ec0e2;  // CRenderGeometryBatcher::DrawMeshInstances -> it
constexpr uintptr_t kDrawFullscreenTriangle = 0x34e5f00;  // (shader manager, shader set ID)
constexpr uintptr_t kDrawFullscreenTriangleRet = 0x358e769;  // CRenderNode_ScreenSpaceRain::Execute -> it (mask)
constexpr uintptr_t kDrawIndirectNoBuffers = 0x38fd2e0;  // DrawPrimitiveIndirectNoBuffers
constexpr uintptr_t kDrawIndirectNoBuffersRet = 0x357aa66;  // CRenderNode_RenderVolumetricClouds::Execute -> it
constexpr uintptr_t kDrawSystemPrimitive = 0x38fd3a0;
constexpr uintptr_t kDrawSystemPrimitiveRet = 0x34dfd10;
constexpr uintptr_t kDrawSystemIndexed = 0x38fd570;  // DrawSystemIndexedPrimitive_Impl
constexpr uintptr_t kDrawSystemIndexedRet = 0x38fd8f5;
// The draws inlined into their callers (2.51): when SetupForDraw answers true, the caller loads ctx + kCtxCmdList and makes
// one D3D12 call on it, with no other use of the list in between.
// {the return address of the SetupForDraw call, the return address of the draw, the draw's slot in the list's vtable}
constexpr uint32_t kListSlotDraw = 12, kListSlotDrawIndexed = 13, kListSlotExecuteIndirect = 59;
struct InlinedDraw {
  uintptr_t setup_ret, draw_ret;
  uint32_t slot;
  const char* where;
};
constexpr InlinedDraw kInlinedDraws[] = {
    {0x34ed8a0, 0x34ed8c5, kListSlotDrawIndexed, "DrawSingle (indexed, in its loop)"},
    {0x34ed9a3, 0x34ed9c3, kListSlotDraw, "DrawSingle (not indexed)"},
    {0x34eda76, 0x34eda9b, kListSlotDrawIndexed, "DrawSingle (indexed)"},
    {0x3605a3b, 0x3605a9e, kListSlotExecuteIndirect, "CRenderTerrainCellCollector::RenderAutoSpawnMeshes"},
    {0x34942fa, 0x349435c, kListSlotExecuteIndirect, "CRenderDistantLightBatcher (indirect)"},
    {0x34944ec, 0x349450c, kListSlotDrawIndexed, "CRenderDistantLightBatcher (indexed)"},
    {0x3491cb0, 0x3491cd6, kListSlotDrawIndexed, "function 0x3491960"},
    {0x3510ca5, 0x3510cc5, kListSlotDrawIndexed, "CRenderDrawer::DrawUnitSphere"},
    {0x33d35e5, 0x33d3606, kListSlotDraw, "function 0x33d2e50"},
    {0x33d4362, 0x33d437f, kListSlotDraw, "CMipmapGenerator::GenerateMipmaps_PS"},
    {0x35bfb96, 0x35bfbb7, kListSlotDraw, "RenderBinkVideo::ShowFrame"},
};
constexpr uint32_t kNumInlinedDraws = sizeof(kInlinedDraws) / sizeof(kInlinedDraws[0]);
// GpuApi::GetD3DBuffer(const BufferRef*) -> ID3D12Resource* (device data + (id-1) * 0xb0 + 0x5c0b08)
constexpr uintptr_t kGetD3DBuffer = 0x342b1c;  // inlined in 2.51; use get_d3d_buffer()
constexpr uintptr_t kCtxIndirectArgs = 0x6c;    // BufferRef of the indirect arguments (BindIndirectArgs)
constexpr uintptr_t kCtxIndirectOffset = 0x70;  // u32 byte offset into it
constexpr uintptr_t kCmdSigDrawIndexed = 0x1410678;  // in the device data: ID3D12CommandSignature*, one indexed draw
constexpr uintptr_t kCmdSigDraw = 0x1410670;         // ... one draw
constexpr uintptr_t kCtxTopology = 0x628;  // u32 D3D_PRIMITIVE_TOPOLOGY set on the list (re-set when it differs)
constexpr uintptr_t kRestoreState = 0x38e32f0;           // GpuApi::Hacks::RestoreState(cmdlist)
// What RestoreState does, in parts (2.5): ctx+0x3d8 / +0x3e0 = the graphics / compute root signature the context last
// set; EnsureComputeRootSignature(ctx, bool rt) - when +0x3e0 is not the engine's compute one (device data + 0x1410640):
// every root parameter dirty (SFrameResources), cache it, SetComputeRootSignature. RestoreState itself also sets the
// GRAPHICS root signature and BindDescriptorHeaps - not for a COMPUTE list (the BLAS builds run on one).
constexpr uintptr_t kCtxGraphicsRootSig = 0x3d8;
constexpr uintptr_t kCtxComputeRootSig = 0x3e0;
constexpr uintptr_t kComputeRootSigInData = 0x1410640;  // ID3D12RootSignature*
constexpr uintptr_t kFrameResRebind = 0x39217c0;        // SFrameResources::Rebind(fr)
// GpuApi::TransitionTexture(CommandListContext&, TextureRef, ResourceState, u32 subresource) - ResourceState IS a
// D3D12_RESOURCE_STATES (CopyTextureData passes 0x400 = COPY_DEST), subresource -1 = all; the engine's state tracker
// records it and queues the barrier. FlushPendingBarriers(CommandListContext&) records the queued barriers.
constexpr uintptr_t kTransitionTexture = 0x3902590;
// GpuApi::TransitionBuffer(CommandListContext&, BufferRef, ResourceState) - its buffer twin, the same tracker and queue.
constexpr uintptr_t kTransitionBuffer = 0x3902660;
// DispatchRays(eRayTracingStateObject so, u32 a2 .. a8, BufferRef) - the ONE path of every RT node's Execute to
// GpuApi::DispatchRays (its only caller): so -> a 24 B entry in the table at [kRtSoTable] + 0x4648 (+0 u32 the
// state-object id) -> SetPipelineState1(the ID3D12StateObject at device data + kRtStateObjects + (id-1) * 0x38);
// a5 * 64 = the raygen record's offset in the shader table, a2 / a3 the grid (DispatchRaysDesc +0x38 / +0x3c).
// The render-mode config vars (ConfigVar<bool>, the value at +0x30 - CRenderInterface::LoadConfig writes it):
// Config::cvPathTracing 0x1432f7e30, Config::cvRayTracingEnable 0x1432f7490.
constexpr uintptr_t kCvPathTracingValue = 0x4ce00f8;
constexpr uintptr_t kCvRayTracingEnableValue = 0x4cdf610;
constexpr uintptr_t kDispatchRays = 0x3559b40;
constexpr uintptr_t kDispatchRaysRet = 0x355b216;  // CRenderNode_RenderRayTracedGlobalShadow::Execute -> it
// GpuApi::GetShaderGroupIdentifier(u32 state-object id, u32 group) -> const void* (32 B): the entry's
// ID3D12StateObjectProperties (+0x8) ->GetShaderIdentifier(names[group]) - names = the entry's DynArray at +0x10,
// 16 B elements, the wchar_t* name at +8. GpuApi::DispatchRays calls it for the RAYGEN record of every dispatch
// (group = the global DispatchRays' a4); its other two callers fill the miss / hit tables.
constexpr uintptr_t kGetShaderGroupIdentifier = 0x7812dc;
constexpr uintptr_t kGpuDispatchRaysGsgiRet = 0x2fa6ee2;  // GpuApi::DispatchRays -> it
constexpr uintptr_t kRtEntryProps = 0x08;
constexpr uintptr_t kRtEntryNames = 0x10;
constexpr uintptr_t kRtEntryNameCount = 0x1c;  // DynArray size
constexpr uintptr_t kRtSoTable = 0x4fc2be0;       // a pointer; the entry array at +0x4648
constexpr uintptr_t kRtSoTableArray = 0x4648;
constexpr size_t kRtSoEntry = 24;
constexpr uintptr_t kRtStateObjects = 0x1406c58;  // in the device data: the state-object container's entries
constexpr size_t kRtStateObjectStride = 0x38;     // = the creator's `out`: +0 ComPtr<ID3D12StateObject>, +0x10 names
constexpr uintptr_t kFlushPendingBarriers = 0x3e3bb4;  // inlined in 2.51; use flush_pending_barriers()
// The global GRAPHICS root signature's flags (2.51). Two creators store it at device data + 0x1410638 (the compute one
// at +0x1410640, flags 0), InitDevice calls one of them: a 1.0 desc for D3D12SerializeRootSignature,
// `mov qword ptr [rbp+0x27], 1`, and a 1.1 desc for the versioned serializer, `mov qword ptr [rbp+0x2f], 1`. Flags 1 =
// ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT only: without ALLOW_STREAM_OUTPUT (0x40) no PSO on it may stream out ([Dev]
// Readback's vsout: CreateGraphicsPipelineState E_INVALIDARG) - the dev switch patches both immediates to 0x41 at Load,
// before InitDevice creates it. The bytes alone do not identify the place (a store of 1 to a stack slot is all over the
// exe: a buffer view's flags, a copy location's type), so the creator's call site is checked too.
// {the creator, the return address of InitDevice's call to it, the instruction, its bytes, offset of the immediate's
// low byte}.
struct CodePatchSite {
  uintptr_t fn, fn_ret;
  uintptr_t rva;
  uint8_t bytes[8];
  uint32_t size, imm;
};
constexpr CodePatchSite kGfxRootSigFlags[2] = {
    {0x38de4b0, 0x38e1107, 0x38de509, {0x48, 0xC7, 0x45, 0x27, 0x01, 0x00, 0x00, 0x00}, 8, 4},
    {0x38de870, 0x38e10fb, 0x38de8d1, {0x48, 0xC7, 0x45, 0x2F, 0x01, 0x00, 0x00, 0x00}, 8, 4},
};
// Acceleration-structure builds (markers, 0.3.2). The BLAS batch builder (the symbols call it
// BindAccelerationStructure+0x104 - a folded name) records per BLAS either the statically linked
// NvAPI_D3D12_BuildRaytracingAccelerationStructureEx(cl, params) or ID3D12GraphicsCommandList4 vtable +0x240; args
// (range {begin, end} of 32 B BLAS entries, geometry table, BufferRef). GpuApi::BuildTopLevelAccelerationStructure(
// u32 dest AS, u32 instance count, BufferRef instances, u32, BufferRef scratch, u32 scratch offset): InstanceDescs =
// the instance buffer's VA with NO offset, and 0 when the ref is invalid ((id - 1) > 0x7ffffffe) - the count is kept.
constexpr uintptr_t kBuildBlasBatch = 0x3905be0;
constexpr uintptr_t kBuildBlasBatchRet = 0x3490cb4;  // its thunk -> it
constexpr uintptr_t kNvBuildAsEx = 0x9430;
constexpr uintptr_t kNvBuildAsExRet = 0x3905f34;     // the BLAS batch builder -> it
// CRenderMesh::EvaluatePositions(this, const SRenderNodeImplContext&, const CRenderProxy_Mesh*, char lod, u32 chunk,
// BufferRef pool, u32 pool offset, UpdateContext&) - writes one chunk's deform pool slot with the m_computeSkinning_*
// CS its vertex factory / material picks (the BLAS census). Callers: AddProxies (x2, a BLAS's birth) and the update
// path of UpdateSkinnedInstances (ret below). The chunk's material = *(proxy[+0x118] + (proxy[+0x122 + 2*lod] + chunk)
// * 48 + 8), its [+0x58] = the RT material handler's index. UpdateSkinnedInstances reuses a built BLAS while
// proxy[+0x90] < blas[+0x1c] (a change-driven refit).
// The mesh proxies (docs/plan-mesh-proxy.md, the proxy census): ent::SkinnedMeshComponent::SetupRenderProxy(this,
// RenderProxyMeshComponentInitData&) - the garment component's calls it too; ent::MeshComponent::SetupRenderProxy(
// this, bool, RenderProxyMeshComponentInitData&) - the init data THIRD; CRenderProxy_Mesh::CRenderProxy_Mesh(const
// RenderProxyInitInfo&) (CreateProxy, and the morph target proxy's ctor).
constexpr uintptr_t kSkinnedSetupRenderProxy = 0x173a600;
constexpr uintptr_t kSkinnedSetupRenderProxyRet = 0x173ad78;  // SkinnedMeshComponent::CreateRenderingProxy -> it
constexpr uintptr_t kMorphSetupRenderProxy = 0x17dc710;
constexpr uintptr_t kMorphSetupRenderProxyRet = 0x17dc2f0;  // MorphTargetSkinnedMeshComponent::CreateRenderingProxy
constexpr uintptr_t kMorphProxyCtor = 0x3449650;
constexpr uintptr_t kMorphProxyCtorRet = 0x352e440;  // CRenderInterface::CreateProxy (morph branch)
constexpr uintptr_t kMorphFlushWeights = 0x35a73f0;
constexpr uintptr_t kMorphFlushWeightsRet = 0x35a73ef;  // CRenderProxy_MorphTargetMesh::CollectedTick
constexpr uintptr_t kMorphUavBarrier = 0x38fce20;  // GpuApi::BarrierBufferUAV(count, refs)
constexpr uintptr_t kMorphRestoreBarrierRet = 0x35f98f9;  // RestoreBase
constexpr uintptr_t kMorphAddBarrierRet = 0x35f96ed;     // AddMorphTarget_Vertices via its one-buffer wrapper
constexpr uint8_t kFlushPendingBarriersHead[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x8b, 0x91, 0x34, 0x05, 0, 0};
constexpr uintptr_t kCtxPendingBarriers = 0x528;
constexpr uintptr_t kCtxPendingBarrierCount = 0x534;
constexpr uintptr_t kCtxBufferStates = 0x568;  // current (as opposed to initial) states, keyed by BufferRef
constexpr uintptr_t kMeshSetupRenderProxy = 0x17e3b40;
constexpr uintptr_t kMeshSetupRenderProxyRet = 0x17e414c;     // MeshComponent::CreateRenderingProxy -> it
constexpr uintptr_t kMeshProxyCtor = 0x3449650;
constexpr uintptr_t kMeshProxyCtorRet = 0x352ddad;            // CRenderInterface::CreateProxy -> it
// CRenderProxy_Mesh::~CRenderProxy_Mesh() - also from the morph target proxy's dtor
constexpr uintptr_t kMeshProxyDtor = 0x344aa20;
constexpr uintptr_t kMeshProxyDtorRet = 0x344a584;            // its scalar deleting dtor ??_G -> it
// CRenderProxy_Mesh::CollectElements(this, IRenderProxyBase::SUpdateContext&) - virtual (no direct caller, checked by
// its first bytes): the proxy's SCENE collection, per view it is visible in; byte (*(ctx + 0x18) + 0xdf2c0) = the
// collection's index (the engine makes a bit of it). The proxy's +0x18..+0x47 = its LocalToWorld as the collection
// copies it into the instance buffer (3 float4 columns, .w = the translation in 2^-17 m fixed point).
constexpr uintptr_t kMeshProxyCollect = 0x344c6d0;
constexpr uint8_t kMeshProxyCollectHead[12] = {0x48, 0x8b, 0xc4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x48, 0x81, 0xec, 0xd0};
constexpr uint32_t kCollectorIndex = 0xdf2c0;
// CRenderAccelerationStructure::PrepareGpuGeometryAndMaterialProxyData(this, const InstanceData&, u32 hit-group
// contribution, GeometryObjectInstance& desc, ...) (2.31 0x142920608 by symbol; 2.5 by its tail `shl edi, 18h; or
// edi, esi; shl ebx, 18h`): the TLAS instance desc of one proxy, written on the CPU every frame by the per-instance
// job loop (3 call sites in it). desc = D3D12_RAYTRACING_INSTANCE_DESC: +0x30 InstanceID | InstanceMask << 24, +0x34
// contribution | flags << 24, +0x38 the BLAS. InstanceData + 8 = the CRenderProxy_Mesh*. 8 args (4 on the stack).
constexpr uintptr_t kPrepareInstanceDesc = 0x34d7760;
constexpr uint8_t kPrepareInstanceDescHead[15] = {0x48, 0x8b, 0xc4, 0x4c, 0x89, 0x48, 0x20, 0x44,
                                                  0x89, 0x40, 0x18, 0x56, 0x57, 0x41, 0x54};
// The engine's render frame counter (u32) - in the GpuApi device data (kDeviceData + 8).
constexpr uintptr_t kRenderFrame = 0x4fd3dc0;
constexpr uintptr_t kEvaluatePositions = 0x35414e0;
constexpr uintptr_t kEvaluatePositionsRet = 0x34d4862;  // CRenderAccelerationStructure::AddProxies -> it
constexpr uintptr_t kAddProxiesEvalRet1 = 0x2e8ee7f;    // CRenderAccelerationStructure::AddProxies -> it (x2)
constexpr uintptr_t kAddProxiesEvalRet2 = 0x2e8f08b;
constexpr uintptr_t kBuildTlas = 0x3905fe0;
constexpr uintptr_t kBuildTlasRet = 0x3490cfd;       // CRenderLightVolumeCollector::UpdateAccelerationStructures -> it
// GPU VA offset inside a buffer container handle (vanilla: 0x5c0ae0 + 0x10 + 0x10 = 0x5c0b00; expanded: 0x1ae3b60).
constexpr uintptr_t kBufEntryVa = 0x10;
constexpr size_t kBufferStride = 0xb0;
// AS lifetime (light-volume check, 0.3.2): an AS id is a 16-bit slot (free list of u16) of a 0x58 B entry at device
// data + 0xd1b6a0 (+0 refcount, +0x20 the pool resource, +0x40 its offset). Create(desc*) -> id in eax; Release drops
// the refcount and at 0 QUEUES the id; EvictQueuedDeletions later calls Destroy(const AccelerationStructureRef*), which
// frees the memory and returns the id to the free list. GetAccelerationStructureHandle(id) = resource VA + offset -
// never 0. The light-volume collector (CRenderLightVolumeCollector::UpdateAccelerationStructures) caches its BLAS ids
// by volume data hash and calls GetAccelerationStructureHandle once per instance it puts in its TLAS.
constexpr uintptr_t kCreateAs = 0x3905050;
constexpr uintptr_t kCreateAsRet = 0x349076a;        // the light-volume collector -> it
constexpr uintptr_t kDestroyAs = 0x80f284;
constexpr uintptr_t kDestroyAsRet = 0x34b86c;        // GpuApi::EvictQueuedDeletions -> it
constexpr uintptr_t kAsHandle = 0x2fa83a0;
constexpr uintptr_t kAsHandleLightVolumeRet = 0x2e7c09f;  // the light-volume collector -> it

// ---- CommandListContext layout ----
constexpr uintptr_t kCtxCmdList = 0x30;       // ID3D12GraphicsCommandList*
constexpr uintptr_t kCtxFrameRes = 0x60;      // SFrameResources*
constexpr uintptr_t kFrameResDescIncrement = 0x10;  // u32 in SFrameResources: the CBV/SRV/UAV descriptor size
// GpuDescriptorRangeAllocator: the engine's per-frame RING of shader-visible CBV/SRV/UAV descriptors, in the heap the
// engine keeps bound (every table of UpdateRootParams, GpuApi::ClearBufferUAV_Zero 0x140774384 - which uses a range
// with no SetDescriptorHeaps). Lock-free (RingBufferAllocator::Allocate: lock cmpxchg), released by frame fence.
// AllocateRange(alloc, Range* out, u32 n): Range = {ID3D12DescriptorHeap*, u32 offset, u32 count}.
constexpr uintptr_t kDescRangeAllocator = 0x14f1e40;  // in the device data
constexpr uintptr_t kAllocateRange = 0x391cdd0;
constexpr uintptr_t kDescRingHeap = 0x38;     // in the allocator: the ring's ID3D12DescriptorHeap* (1M, shader-visible)
constexpr uintptr_t kDescSamplerHeap = 0x60;  // in the allocator: the sampler heap BindDescriptorHeaps binds with it
constexpr uintptr_t kBindDescriptorHeaps = 0x39210b0;  // SFrameResources::BindDescriptorHeaps(frame, cl, direct): [frame+0]
                                                      // NULL (no heap yet on the context) = returns, binds nothing
constexpr uintptr_t kCtxComputeState = 0xb8;  // ComputePSO state (the arg of ComputePSO::CreatePSO)
constexpr uintptr_t kCtxComputeDirty = 0xc8;  // byte
constexpr uintptr_t kCtxCsRef = 0x10c;        // the bound CS ShaderRef id
constexpr uintptr_t kCtxGraphicsState = 0x110;  // GraphicsPSO state
constexpr uintptr_t kCtxGraphicsDirty = 0x120;  // byte
constexpr uintptr_t kCtxVsRef = 0x3c0;        // the bound VS ShaderRef id
constexpr uintptr_t kCtxPsRef = 0x3c4;        // the bound PS ShaderRef id
constexpr uintptr_t kCtxPso = 0x3d0;          // the PSO set on the list

// ---- SFrameResources / RootSignatureDefinition (0.11) ----
constexpr uintptr_t kFrStaging = 0x28;  // D3D12_CPU_DESCRIPTOR_HANDLE[] (one per covered register)
constexpr uintptr_t kFrDef = 0x68;      // RootSignatureDefinition* (buckets at +0x38, 16 B each)
constexpr uintptr_t kFrStatic = 0x78;   // u64: bit p = table p is a STATIC one (BindStaticTable sets it, BindDescriptor
                                        // clears it - and the table is then copied whole from the staging array)
// Per range kind: the byte map base and its stride per stage (type); byte at base + type*stride + slot*2 = bucket
// index, 0xff = not covered. CBV b0-b13, SRV t0-t127, UAV u0-u18.
// Checked against BindDescriptor's disassembly 2026-10-06 (range 0 -> 0x4c3 + type<<8, 1 -> 0x8c3 + type*0x26,
// 2 -> 0x453 + type*0x1c).
constexpr uintptr_t kDefCbvMap = 0x453;
constexpr uint32_t kDefCbvStride = 0x1c;
constexpr uintptr_t kDefSrvMap = 0x4c3;
constexpr uint32_t kDefSrvStride = 0x100;
constexpr uintptr_t kDefUavMap = 0x8c3;
constexpr uint32_t kDefUavStride = 0x26;
// D3D12_DESCRIPTOR_RANGE_TYPE_*, BindDescriptor's `range`
constexpr uint32_t kRangeSrv = 0;
constexpr uint32_t kRangeUav = 1;
constexpr uint32_t kRangeCbv = 2;

// ---- the render graph, read only (graph_probe.cpp; docs/internals.md) ----
constexpr uintptr_t kGraphExecuteParallel = 0x3515690;  // CRenderNodeGraph::ExecuteParallel(graph, ctx, job::Builder&)
constexpr uintptr_t kRenderFrameExecuteRet = 0x343fe7b;  // CRenderInterface::RenderFrame -> it (the only caller)
constexpr uintptr_t kNodeProcess = 0x33f1c30;     // CRenderNodeBase::Process(node, ctx, job::Builder*) -> Execute
constexpr uintptr_t kGroupProcessRet = 0x3516257;  // CRenderNodeCommandListGroup::Execute -> it (a member)
// RenderFlow: SRenderFlowInternalData::HandleRequest(data, const SRequest*, u8 thread) - phase 2; 2.51 split phase 1
// (kFlowPhaseDeclare) into DeclareRequest(data, const SRequest*, u8 thread) at 0x35aa270.
constexpr uintptr_t kFlowHandleRequest = 0x35a9f30;
constexpr uintptr_t kFlowAccessRet = 0x35602ff;  // CRenderNode_RenderRayTracedGlobalShadow::Execute -> it
constexpr uintptr_t kFlowDeclareRequest = 0x35aa270;
constexpr uintptr_t kFlowDeclareRet = 0x3516155;  // CRenderNodeCommandListGroup::Execute -> it
constexpr uintptr_t kFlowPhase = 2;  // u8 in SRenderFlowInternalData; the graph runs TWICE a frame:
constexpr uint8_t kFlowPhaseDeclare = 1;  // 1 = the declaration run (requests recorded, no command list), 2 = the real one
// SRequest, 0x30 B: +0 u8 type, +1 u8 the flow thread (= ctx+0x38), +4 u32 tag, +8 u32 param or (type 1) a 40 B
// SRenderFlowTargetDesc. Phase 2 matches a request to its declaration by its INDEX within the thread (docs/internals.md
// "Requests"): a node must issue the same sequence in both runs.
constexpr size_t kFlowRequestSize = 0x30;
constexpr uintptr_t kFlowRequestPayload = 0x08;
constexpr uint8_t kFlowReqAlloc = 1;     // RTAlloc: payload = the desc
constexpr uint8_t kFlowReqUseBegin = 4;  // RTUseBegin(tag, access): 1 read, 2 write, 4 keep the contents (no discard)
constexpr uint8_t kFlowReqUseEnd = 5;    // RTUseEnd(tag)
// SRenderFlowTargetDesc, 40 B (the ctor 0x1401edcd0 + the census' descs): +0x10/+0x12 u16 width/height, +0x14/+0x16
// the same again for an absolute size (t64), +0x18 u16 1, +0x1a u16 1, +0x1e u8 0x11, +0x20 u8 flags (ctor 0x09, t64
// 0x39), +0x25 u8 the engine's texture format (ctor 5 = t64's R8G8B8A8_UNORM).
constexpr size_t kFlowDescSize = 40;
constexpr uintptr_t kFlowDescWidth = 0x10;
constexpr uintptr_t kFlowDescHeight = 0x12;
constexpr uintptr_t kFlowDescWidth2 = 0x14;
constexpr uintptr_t kFlowDescHeight2 = 0x16;
constexpr uintptr_t kFlowDescOnes = 0x18;   // u32 0x10001
constexpr uintptr_t kFlowDescKind = 0x1c;   // u32 0x110000 (+0x1e = 0x11)
constexpr uintptr_t kFlowDescFlags = 0x20;
constexpr uintptr_t kFlowDescFormat = 0x25;
// SRenderFlowInternalData::GetResource<GpuApi::TextureRef>(data, TextureRef* out, const u32* tag, u8 thread, bool)
constexpr uintptr_t kFlowGetTexture = 0x35ac4a0;
// Its lookup, read from the 2.51 exe: shifted -0x30 vs 2.50.
constexpr uintptr_t kFlowTabCount = 0x61d550;
constexpr uintptr_t kFlowTabBuckets = 0x61d548;
constexpr uintptr_t kFlowTabBucketCount = 0x61d554;
constexpr uintptr_t kFlowTabEntries = 0x61d558;
constexpr uintptr_t kFlowTabStride = 0x61d564;
constexpr uintptr_t kFlowThreadStride = 0x70c0;
constexpr uintptr_t kFlowThreadCount = 0x40;
constexpr uintptr_t kFlowEntryInstance = 0x20;
constexpr uintptr_t kFlowEntryIntervals = 0x28;
constexpr uintptr_t kFlowEntryIntervalCount = 0x34;
// What the name resolves to: the entry's instance (+0x20) or the request its interval carries (+0) is an allocation
// request, whose +0x50 is the resource the engine placed for it: +0x14 u32 the GpuApi id, +0x18 the desc. The desc's
// +0x24 (so +0x3c) is the kind: 0 texture, 1 buffer (the 2.51 allocation path branches on it at 0x35aaaf7).
// GetResource<TextureRef> and <BufferRef> are ONE folded function - both read +0x14 - so the id
// alone does not say which container it indexes.
constexpr uintptr_t kFlowRequestResource = 0x50;
constexpr uintptr_t kFlowResourceKind = 0x3c;
constexpr uint8_t kFlowKindTexture = 0;
constexpr uint8_t kFlowKindBuffer = 1;
// SRenderNodeImplContext (the ctx of Execute / Process): +0x08 -> SRenderFlowInternalData* (one more deref), +0x30 u8
// flags (bit 0: Test() answers true and a tag takes view 0 - meaning open; NOT the declaration run, that is
// kFlowPhase), +0x34 u32 view (a tag is name_hash ^ view << 24, 32-bit), +0x38 u8 the flow thread
constexpr uintptr_t kNodeCtxFlow = 0x08;
constexpr uintptr_t kNodeCtxFlags = 0x30;
constexpr uintptr_t kNodeCtxView = 0x34;
constexpr uintptr_t kNodeCtxFlowThread = 0x38;
// GpuApi texture container (docs/internals.md "Resources by name (M5)"): SDeviceData + 0x2F1C0, a 0x10 header, then 32768 handles of
// 0xB0 {i32 refCount (< 0 = unused), ..., +8 ID3D12Resource*}; handle = id - 1
constexpr uintptr_t kTexContainer = 0x2f1c0;
constexpr uintptr_t kTexHandles = 0x10;
constexpr size_t kTexStride = 0xb0;
constexpr uintptr_t kTexResource = 0x08;
constexpr uint32_t kTexSlots = 32768;
// GpuApi buffer container, the same template (GpuApi::CreateBuffer -> ResourceContainer::Create at SDeviceData +
// 0x5C0AE0; GpuApi::GetD3DBuffer reads +0x5C0B08 + (id - 1) * 0xB0, GetBufferDesc +0x5C0AF8): 32768 handles of 0xB0
// {i32 refCount (< 0 = unused), +8 BufferDesc, +0x10 GPU VA, +0x18 ID3D12Resource*}.
// GpuBufferTableExpander appends an expanded 65534-slot table right after vanilla SDeviceData (+0x1AE3B40) and leaves
// the vanilla slot zeroed; render_flow::buffer_table() detects whichever one is active at runtime.
constexpr uintptr_t kBufContainer = 0x5c0ae0;
constexpr uintptr_t kBufContainerExpanded = 0x1ae3b40;
constexpr uint32_t kBufSlotsExpanded = 65534;
constexpr uintptr_t kBufResource = 0x18;
constexpr uintptr_t kBufByteSize = 0x8;  // low u32 of BufferDesc stored by GpuApi::CreateBuffer

// ---- our own render-graph node (M6, render_nodes.cpp) ----
// rend::NodeGraphFactory::Register(factory, NodeGroupID, const SRenderNodeParameters&) - every Create<T> -> it
constexpr uintptr_t kFactoryRegister = 0x3516b00;
constexpr uintptr_t kFactoryRegisterRet = 0x3440b66;  // Create<CRenderNode_VolumetricFog> -> it
constexpr uintptr_t kFactoryOpenGroup = 0xf0;        // the group being filled (CRenderNodeCommandListGroup*), 0 = none
constexpr uintptr_t kParamsNode = 0x08;              // SRenderNodeParameters {u32 type, u32 subtype, CRenderNodeBase*}
constexpr size_t kParamsSize = 0x10;
constexpr uintptr_t kGraphPoolAlloc = 0x33e0320;      // VPoolRenderGraph Allocate(u32 size) -> zeroed memory
constexpr uintptr_t kNodeTemplateVtable = 0x49a89f8;  // ??_7CRenderNode_VolumetricFog@@6B@ - slots 3..5 are copied
constexpr uint32_t kNodeVtSlots = 6;                 // every CRenderNode_* vtable (168 checked offline)
constexpr uint32_t kOurNodeSize = 0x20;              // CRenderNodeBase is 0x18; +0x18 = our node index
constexpr uintptr_t kOurNodeIndex = 0x18;
// CRenderNodeGraph: nodes = TRenderNodeGraphArray at +0x08, deps = one at +0x38 (count, data, size, live list)
constexpr uintptr_t kGraphNodeLive = 0x10;
constexpr uintptr_t kGraphNodeData = 0x18;
constexpr uintptr_t kGraphNodeSize = 0x24;
constexpr uintptr_t kGraphNodeList = 0x28;
constexpr uintptr_t kGraphDepLive = 0x40;
constexpr uintptr_t kGraphDepData = 0x48;
constexpr uintptr_t kGraphDepSize = 0x54;
constexpr uintptr_t kGraphDepList = 0x58;
constexpr size_t kNodeStride = 48;
constexpr uintptr_t kNodeType = 0x08;
constexpr uintptr_t kNodeSubtype = 0x0c;
constexpr uintptr_t kNodeObject = 0x10;  // CRenderNodeBase*
constexpr uintptr_t kNodeF18 = 0x18;
constexpr uintptr_t kNodeFlowGroup = 0x1c;  // u16
constexpr size_t kDepStride = 24;
constexpr uintptr_t kDepType = 0x04;
constexpr uintptr_t kDepFrom = 0x08;
constexpr uintptr_t kDepTo = 0x0c;
constexpr uint32_t kHandleIndexMask = 0x1fffffff;  // node handles carry 1<<29, dep handles 1<<30
constexpr uint32_t kNodeVtExecute = 1;
constexpr uint32_t kNodeVtGetName = 2;  // CName* GetName(CName* out)
// bool GetJobBuilderUsage(): true = CRenderNodeBase::Process runs a job with the node's job::Builder and Syncs it AFTER
// Execute returns (a group: any member does - its Execute Syncs the members' jobs itself)
constexpr uint32_t kNodeVtJobBuilderUsage = 4;
// GpuApi::BindCommandList(u32 id): a TLS binding only (id at tls+0x1b8, its context at tls+0x188); 0 = none.
// CRenderNodeBase::Process binds a member's list as [[kRtSoTable] + 0x4c50] + flow_thread * 4 + 4 (0x1401ec526) - the
// list its group created for that flow thread. A group's Execute starts with BindCommandList(0) in ctx+0x30 bit-1 mode
// and every member unbinds after itself: nothing is bound when a group's Execute returns.
constexpr uintptr_t kBindCommandList = 0x38efce0;
// job::Dispatcher::RunJob(dispatcher, const JobDesc*, u8 priority, waiting list, counter) - EVERY job submission
// (job::RunJob and ~10 direct callers). JobDesc = 32 B {fn(data, run ctx), data, name/profile, ?}, copied by value
// into the queue entry; both run paths (DispatcherThread::DoWorkLoop, Dispatcher::DoRunJobQueueEntry) call
// fn(data, &their context) once.
constexpr uintptr_t kDispatcherRunJob = 0x3810050;
constexpr uintptr_t kJobRunJobRet = 0x380c47f;  // job::RunJob -> Dispatcher::RunJob
constexpr uintptr_t kFlowCmdLists = 0x4c60;  // in *kRtSoTable: a pointer to u32 ids, [thread + 1]
// rend::CRenderNodeCommandListGroup: members {CRenderNodeBase*, u64} at +0x28, count +0x34, run in order by its Execute
// (one vtable for every group, ??_7CRenderNodeCommandListGroup@rend@@6B@ 0x142b3a008; GetName = its name at +0x18)
constexpr uintptr_t kGroupExecute = 0x35160b0;
constexpr uintptr_t kGroupItems = 0x28;
constexpr uintptr_t kGroupItemCount = 0x34;
constexpr size_t kGroupItemStride = 16;

inline uintptr_t stage_ref_offset(uint32_t stage) { return stage == 0 ? kCtxVsRef : stage == 1 ? kCtxPsRef : kCtxCsRef; }

// The exe is ours iff the call right before `ret_rva` is an E8 landing exactly on `target_rva` - or a tail jump E9
// (since 2.5 the only reference to DrawIndexedPrimitiveIndirectNoBuffers is one; `ret_rva` is then the byte after it).
inline bool call_site_ok(uintptr_t base, uintptr_t ret_rva, uintptr_t target_rva) {
  const auto* p = reinterpret_cast<const uint8_t*>(base + ret_rva - 5);
  if (p[0] != 0xE8 && p[0] != 0xE9) return false;
  int32_t rel;
  std::memcpy(&rel, p + 1, 4);
  return base + ret_rva + static_cast<intptr_t>(rel) == base + target_rva;
}

}  // namespace core::rva
