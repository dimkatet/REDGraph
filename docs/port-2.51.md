# Cyberpunk 2077 2.51 Port — Status & Handoff

Date: 2026-12-11
Target game: `Cyberpunk2077.exe` **2.51** (`File version: 3.0.88.65183`, `C:\Program Files (x86)\Steam\steamapps\common\Cyberpunk 2077\bin\x64\Cyberpunk2077.exe`)

## 1. Environment & RED4ext
- **RED4ext**: CI artifact `red4ext-release-f4e4ea7` from `WopsS/RED4ext` (`master` @ `f4e4ea7`, run `48359835859`, no newer commits as of 2026-12-11). Installed to game root:
  - `bin\x64\winmm.dll`
  - `red4ext\RED4ext.dll`
  - Loads `913949` addresses from `bin\x64\cyberpunk2077_addresses.json`.
- **RED4ext.SDK**: `WopsS/RED4ext.SDK` (`1.1.0` / `73092ea`, no newer commits as of 2026-12-11) still defines `RED4EXT_V1_RUNTIME_VERSION_LATEST` as `2.50` (`3.0.88.46235`). Plugins specify `RED4EXT_V1_FILEVER(3, 0, 88, 65183)` in `Query()`.
- **Missing hashes in 2.51 `cyberpunk2077_addresses.json`**: 20 hashes from `RED4ext.SDK` `AddressHashes.hpp` are absent in 2.51 `cyberpunk2077_addresses.json`, notably `CGlobalFunction_ctor` (`4201325776`). Calling `RED4ext::CGlobalFunction::Create` or `UniversalRelocPtr` on it aborts/crashes at startup.
- **Launching cleanly**: Direct Steam launch (`steam://rungameid/1091500`) bypasses MO2 VFS/overwrite (`ArchiveXL.dll` 2.31 in MO2 overwrite crashes on 2.51).

## 2. Changes Made in `d:\modding\REDGraph`
- **`src/plugin.cpp` & `selftest/plugin.cpp`**:
  - Set `info->runtime = RED4EXT_V1_FILEVER(3, 0, 88, 65183)`.
  - Re-enabled `rg_ui::attach()` in `src/plugin.cpp`.
- **`src/ui.cpp`**:
  - Bypassed `RED4ext::CGlobalFunction::Create` / `UniversalRelocPtr(CGlobalFunction_ctor)` by constructing `RED4ext::CGlobalFunction` directly via `CBaseFunction::ctor` (`0x30be20`), `CGlobalFunction` vtable (`0x4416f90`), and the global native function table (`0x4f41bc4` / `0x4f41e30`).
- **`src/core/engine_rva.hpp`**:
  - Updated core 2.51 RVAs & heads (`kDeviceData`, `kRenderFrame`, `kGpuInitDevice`, `kGpuCrashReport`, PSO sub-cache/setup, `kUpdateRootParams`, `kCreateStateObject`, `kRestoreState`, `kTransitionTexture`, `kDispatchRays`/`Ret` `0x355b216`, `kRtSoTable`, `kBuildBlasBatch`, `kBuildTlas`, `kCreateAs`, mesh/morph proxies, `kEvaluatePositions` `0x35414e0` / `Ret` `0x34d4862`, `kEnsureComputeRootSig` `0x39217c0`, `kDrawSystemPrimitiveRet` `0x34dfd10`, `kDrawSystemIndexedRet` `0x38fd8f5`, `kFlowHandleRequest` `0x35a9f30`, `kFlowDeclareRequest` `0x35aa270` / `Ret` `0x3516155`, `kFlowGetTexture` `0x35ac4a0`, `kFlowTab*` `0x61d548..0x61d564`, `kNodeProcess`, `kFactoryRegister`, `kGroupExecute`, etc.).
  - Added `get_command_list_context()` reading TLS `[gs:0x58] + 0x198` (since `GetCommandListContext` was inlined in 2.51).
- **`src/core/pso_patch.cpp`**:
  - Hooked `SetupForDispatch` (`0x38fcc20`, ret `0x35b062d`) and `SetupForDraw` (`0x38fc920`, ret `0x38fd294`) since `ComputePSO::CreatePSO` and `GraphicsPSO::CreatePSO` were inlined in 2.51.
- **`src/core/bindings.cpp`**:
  - Replaced `SFrameResources::BindDescriptor` hook with an inline `bind_descriptor()` helper matching `BindConstantBuffer1` (`0x38e8d77..0x38e8e13`).
- **`src/core/passes.cpp`**:
  - Switched `kDispatchCompute` / `kDispatchIndirectCompute` to `attach_hook_head` on `CRenderShaderCompute::Dispatch` (`0x35b05d0`) and `DispatchIndirect` (`0x35b0660`) with updated signatures (`void (void* self, ...)`).
  - Replaced `kGetD3DBuffer` with inline `get_d3d_buffer()`.
- **`src/core/render_flow.cpp`**:
  - Split Phase 1 (`kFlowPhaseDeclare`, `kFlowDeclareRequest` `0x35aa270`) and Phase 2 (`kFlowHandleRequest` `0x35a9f30`) in `request()` and `attach()`.
  - Replaced `kFlushPendingBarriers` with inline `flush_pending_barriers()` (`+0x528` / `+0x534`).
- **`src/core/fg_rebind.cpp`**:
  - Updated `kApplyDlssVtable` (`0x49a2b78`), `kFgPrepare` (`0x346a830`, ret `0x346bb4f`), `kFgDispatch` (`0x346aec3`), `kRestoreEnsureComputeRet` (`0x38e338d`), `kRestoreBindHeapsRet` (`0x38e33ea`), and inlined `kFgPrepareEnabled` (`fsr[0x59] != 0 && fsr[0x5a] == 0`).
- **`src/core/rt_lib.cpp`**:
  - Replaced inlined `SubobjectAdd` with an `ID3D12Device5::CreateStateObject` (vslot 62) vtable hook (`d_dev_create_so`).
  - Replaced inlined `GetShaderGroupIdentifier` with an `ID3D12StateObjectProperties::GetShaderIdentifier` (vslot 3) vtable hook (`d_get_shader_id`) applied in `d_create` / `d_rays`.
  - Switched `kGetCommandListContext` calls to `get_command_list_context()`.
- **`src/core/engine_blocks.cpp`**:
  - Updated `kRawCS = 0x3901bb0` and `#0..#2` call sites (`0x33e4d07`, `0x3579795`, `0x357a198`).
  - Updated `#3` (`CRenderInterface::CalculateSharedConstants`, `cb12`): `cb12` grew from `2512` to `2576` bytes (`0xa10`) and `UpdateBuffer` was inlined into `MapBuffer` (`0x38e9320`, ret `0x34ea548`) + `memcpy` + `UnmapBuffer` (`0x38e94a0`, ret `0x34ea56b`).
- **`src/core/blas_census.cpp`, `src/core/fsr_trace.cpp`, `src/core/readback.cpp`, `src/core/render_nodes.cpp`, `src/core/mesh_proxy.cpp`**:
  - Switched all `kGetCommandListContext` calls to `get_command_list_context()`.
- **`scripts/make_selftest_blobs.py` & `selftest/*.cpp`**:
  - Updated `RT_HASH` (`fd8a46ba9f1c3732c16d758ae76eef5d` = `m_rayTracedGlobalShadow`), `SKY_HASH` (`ecab3c6a6e5206011695a8e521227864` = `m_shaderSkyColorCubemap`), and `LeaseTexTest` `kLutCs` (`2d0bdc73f568fb658b2719df4b8c90b7` = `m_LUTGenerateACES2019`); regenerated `build\selftest_blobs\patches`.
- **Cleanup**: Removed temporary debug log lines from `src/core/host.cpp` and `src/core/engine_blocks.cpp`.

## 3. Verified In-Game Results on 2.51
- **Core Host**: Loads cleanly, attaches at `GpuApi::InitDevice`, hooks `GpuCrashReport`, `gpu assets` fence & upload list work.
- **CET UI**: All 17 native functions (`RG_Ping`, `RG_Get`, `RG_Set`, `RG_Status`, `RG_Clients`, `RG_Profile*`, `RG_GpuTiming`, `RG_AB*`, `RG_Graph*`, `RG_Readback*`) register cleanly without crashing.
- **`engine_blocks`**: `#0` VolumetricFog, `#1` CloudsLighting, `#2` VolumetricClouds, and `#3` `CalculateSharedConstants` (`cb12`) all capture cleanly.
- **`fg_rebind`**: `FSR frame generation state restore ATTACHED`.
- **`WrapUseTest`**: **PASS** (`#1800` / `#3600`: `ok 1796/3596, stale 0, bad 0, miss 0`).
- **`RtVariantTest` (mode 1)**: **PASS** (`rt_variant_test_318cee44` added to state object `#78`, `swapped 600 / 1200 / 1800`, `out_of_scope 0`, `missing 0`).
- **`LeaseTexTest`**: `m_LUTGenerateACES2019` (`2d0bdc73...`) PSO matched, all 3 leases (`t64`, `u16`, `u17`) granted, companion PSO cloned, client texture uploaded on frame 60 (note: in-game dispatch may use `m_LUTGenerateACES2019_R11G11B10` `789a87353c2d68e0363376111812dede` depending on output format).
- **`ComposeTest`**: VS+PS composed (`5 of 5` combinations built); VS swaps `+679..+1315` (**PASS** in phases A/D), PS `ecab3c6a` (`m_shaderSkyColorCubemap`) stays `+0` during normal sky rendering.
- **`ReadbackTest`**: **PASS** (10 pass, 0 fail), with the graphics root signature's flags patched in its two 2.51 creators
  (`0x38de4b0`, `0x38de870`).
- **`DrawTest`**: **PASS** (6 phases, 0 fail). The sky draws it uses are system draws.

## RenderFlow buffers (PR #3)

- In the 2.51 executable, `GetResource` (`0x35ac4a0`) selects the allocation request through the live instance or the interval table. The request still points to the resource at `+0x50`, with the GpuApi ID at `+0x14` and the kind byte at `+0x3c` (0 texture, 1 buffer).
- `TransitionTexture` is `0x3902590` and `TransitionBuffer` is `0x3902660`. Both use the port's existing command context and pending-barrier flush.
- The DXIL in the 2.51 shader cache shows `m_clusteredInitCull` (`461ddb03`) and `m_clusteredBinPack` (`e53afb30`) writing list entries at `atomicAdd(counter, 1) + 1`. The lighting shader `471463bd` reads the next index from the upper 20 bits and stops on index 0 before reading another entry. The test skips the reserved word at index 0 and counts `0xFFFFFFFF` there separately. It still bounds-checks every sampled list entry from index 1 onward.
- The corrected `FlowBufferTest` passed in-game on 2026-12-12. At run 6,900 both resource lookups had succeeded 6,900 times. The test completed 6,898 GPU readbacks and observed `0xFFFFFFFF` in word 0 on 24 of them. Wrong-kind results, misses, out-of-range indices, transition failures, and readback failures were all zero.

## 4. Remaining Minor / Untested Items
- **Full-screen draws**. The 2.51 shared helper at `0x34e5f00` covers the rain mask and rain draws from `CRenderNode_ScreenSpaceRain::Execute`. REDGraph checks the mask call site at return RVA `0x358e769` before attaching a post-hook to the helper. The directly inlined draws, such as those at `0x33d35e0` and `0x35bfb91`, are covered separately (next item).
- **Other inlined draw paths** (done). `DrawPrimitive`, `DrawIndexedPrimitiveIndirect` and
  `DrawIndexedPrimitiveIndirectNoBuffers` are inlined at 11 places. They are reported from `SetupForDraw`'s hook
  (`kInlinedDraws`, docs/internals.md "The graphics wing (draws)"). `InlinedDrawTest` passes. It covers
  four of the places. The other seven use the same three stand-in calls but have not been run with a subscribed shader:
  `DrawSingle`'s other two draws, the distant lights' direct draw, `0x3491960`, `DrawUnitSphere`, `0x33d2e50` and
  `RenderBinkVideo::ShowFrame`.
- **`rt_lib.cpp` AS markers (`DestroyAs` / `AsHandle`)**: `DestroyAs` (inlined into `EvictQueuedDeletions` `0x38e1b94`) and `AsHandle` (inlined into `LightVolumeCollector`) still have 2.50 RVAs in `engine_rva.hpp` (only used when DRED AS markers are enabled).
- **`ui.cpp` fallback**: Currently uses 2.51 offsets directly; once `RED4ext` adds `CGlobalFunction_ctor` to `cyberpunk2077_addresses.json`, can optionally restore `UniversalRelocPtr` or keep the direct path behind a runtime check.
