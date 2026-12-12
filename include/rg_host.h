/* REDGraph - the render-host API (docs/internals.md). What a CLIENT of the host may do - patch the engine's
 * shaders, hand them data through the engine's own descriptor tables, add RT raygen variants, wrap / remove / add nodes
 * of the engine's render graph, record work on the engine's command lists. The host is its own RED4ext plugin
 * (REDGraph.dll). The SDK's README.md is the guide; `docs/...` below are the internals notes in REDGraph's source
 * repository.
 *
 * Kept as if it were public: plain C, fixed-width fields, function pointers, no STL / RED4ext / D3D12 types.
 * Versioning: rg_host_get(RG_HOST_API_VERSION) returns the table, or NULL when the host is OLDER than the header the
 * client was built with (an older client gets the table: fields are only ever APPENDED, and struct_size tells a client
 * which ones exist).
 *
 * A client plugin (another RED4ext plugin) calls rg_host_when_ready(init, user) in its own Load - in ANY load order:
 * if the host has loaded, init runs at once; if not, init waits in a process-wide rendezvous and the host runs it in
 * ITS Load. A client may also find the host directly: module RG_HOST_MODULE, export RG_HOST_EXPORT_NAME
 * (rg_host_find). rg_host_get returns NULL until the host's own Load has run.
 *
 * Lifetime: every *_register call is accepted only while registration is open - from the host's RED4ext Load until
 * the engine's GpuApi::InitDevice (every plugin's Load runs before it; no PSO or RT state object exists yet), so
 * register inside init. At the window's end the core attaches only the engine hooks the registrations need. Handles
 * are > 0; a negative return is a RG_E_* code. Every call is thread-safe; the ones marked [hot] are cheap enough per
 * draw.
 *
 * Ownership: a handle works only in the module (DLL) that made it - passed by another client it gets RG_E_FOREIGN
 * (the *_stats calls are read-only and take any handle). Clients share a RESOURCE only through the engine's render
 * graph, by name: a transient one client publishes (node_alloc, "<mod>/<name>") another reads with flow_register(name,
 * 0) + node_use - the engine then owns its lifetime, barriers and order. Patches, variants and nodes are not shared:
 * one target, one winner (priority). */
#pragma once

#include <stddef.h>
#include <stdint.h>
#if defined(_WIN32)
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define RG_HOST_API_VERSION 1u
#define RG_HOST_MODULE L"REDGraph.dll"
#define RG_HOST_EXPORT_NAME "rg_host_get"

#if defined(RG_HOST_BUILD)
#define RG_HOST_EXPORT __declspec(dllexport)
#else
#define RG_HOST_EXPORT
#endif

typedef int32_t rg_handle;

enum rg_error {
  RG_E_ARG = -1,          /* bad descriptor */
  RG_E_TAKEN = -2,        /* another client owns this shader / register with a higher or equal priority */
  RG_E_FULL = -3,         /* a host table is full */
  RG_E_UNSUPPORTED = -4,  /* not implemented by this host version */
  RG_E_LATE = -5,         /* registration is closed (after Load) */
  RG_E_BLOB = -6,         /* a blob is not a DXBC container, or does not read what it is registered for */
  RG_E_FOREIGN = -7,      /* a handle another client made (handles work only in the module that made them) */
  RG_E_UNAVAILABLE = -8,  /* a host service is not there on this install (compile_hlsl: no dxcompiler.dll) */
  RG_E_COMPILE = -9       /* compile_hlsl: the compiler said no - the error text says why */
};

/* = the engine's own stage numbering in its descriptor tables (0 VS, 1 PS, 2 CS; RT uses CS).
 * RG_STAGE_GS (patches only, no leases): the blob is a geometry shader ADDED to every engine PSO whose PS has the
 * patch's hash - nothing is replaced. Its input must match the PSO's VS output and its output the PS input, or the
 * clone fails to build and the engine PSO stays (logged). */
enum rg_stage { RG_STAGE_VS = 0, RG_STAGE_PS = 1, RG_STAGE_CS = 2, RG_STAGE_GS = 3 };
enum rg_kind { RG_KIND_CBV = 0, RG_KIND_SRV = 1, RG_KIND_UAV = 2 };
/* RG_LOG_DEBUG: written only with [Diagnostics] VerboseLog (per-object detail: inventories, every clone / bake). */
enum rg_log_level { RG_LOG_INFO = 0, RG_LOG_WARN = 1, RG_LOG_ERROR = 2, RG_LOG_DEBUG = 3 };
/* The engine's own constant blocks the host captures (GpuApi::UpdateBuffer / SetComputeShaderConstsRaw at known call
 * sites) - a cbuffer can be fed from one (rg_host::cbuffer_feed). */
/* The first four entries of the host's catalog of engine constant blocks (engine_block_find, by the engine's name of
 * the writing function) - kept for clients of API v1, always captured. Prefer engine_block_find. */
enum rg_engine_block {
  RG_ENGINE_FOG_B6 = 0,          /* CRenderVolumetricFogManager::Update - the fog CS b6 (SVolFogConstants) */
  RG_ENGINE_CLOUD_BAKE_B6 = 1,   /* the cloud self-shadow bake 53c455b6's b6 */
  RG_ENGINE_CLOUD_WORLD_B6 = 2,  /* the world clouds 3dd31a42's b6 (VolumetricCludsState, 192 B) */
  RG_ENGINE_CB12 = 3             /* cb12, CRenderInterface::CalculateSharedConstants (2512 B; 1584 before 2.5) */
};
/* A state of a patch / lease, as stats report it. */
enum rg_state { RG_STATE_PENDING = 0, RG_STATE_OK = 1, RG_STATE_REFUSED = 2 };

typedef struct rg_blob {
  const void* bytes;
  size_t size;
} rg_blob;

/* compile_hlsl's input. `source` = the HLSL text (`path` then names it in errors and gives the include folder), or
 * NULL = read the file at `path` (UTF-8). defines: "NAME" or "NAME=VALUE". include_dir NULL = the file's folder. */
typedef struct rg_hlsl_desc {
  uint32_t struct_size; /* sizeof(rg_hlsl_desc) - fields are only ever appended */
  const char* source;
  const char* path;
  const char* entry;   /* e.g. "main" */
  const char* profile; /* e.g. "cs_6_0" */
  const char* const* defines;
  uint32_t define_count;
  const char* include_dir;
} rg_hlsl_desc;

/* ---- M1: a shader patch - our bytecode in place of one engine shader, live-switchable between variants ---- */
#define RG_MAX_VARIANTS 4u
typedef struct rg_patch_desc {
  const char* name;           /* for the log */
  uint32_t stage;             /* rg_stage: the stage whose bytecode is replaced */
  uint8_t hash[16];           /* the engine shader's DXIL HASH chunk */
  const rg_blob* variants;   /* 1..RG_MAX_VARIANTS blobs; a clone per variant is built when the engine makes a PSO.
                                 VS / PS: {NULL, 0} = the ENGINE's bytecode stays - a variant that only changes the
                                 pipeline state (rg_host::patch_state); such a variant can hold no lease */
  uint32_t variant_count;
  int32_t initial_variant;    /* -1 = vanilla until rg_host::patch_select */
  int32_t priority;           /* two clients on one shader: the higher one wins, ties go to the first registered */
} rg_patch_desc;

/* ---- M1 (2026-10-10): a variant's PIPELINE STATE beyond the bytecode (rg_host::patch_state), graphics only ----
 * A copy of the engine's own desc is edited at clone time, group by group: only the groups named in `set` change,
 * the rest stays the engine's. Composed patches (one VS + one PS + one GS on a PSO) apply theirs in stage order VS,
 * PS, GS - a later one that sets a group an earlier one set wins (logged). The engine still binds ITS render targets
 * and depth buffer: a format edit must match what it binds, or the draw is invalid - yours to know. */
#define RG_PSO_CULL 1u        /* cull_mode */
#define RG_PSO_FILL 2u        /* fill_mode */
#define RG_PSO_DEPTH_BIAS 4u  /* depth_bias, depth_bias_clamp, slope_scaled_depth_bias */
#define RG_PSO_DEPTH 8u       /* depth_enable, depth_write, depth_func */
#define RG_PSO_BLEND 16u      /* blend, for each render target in rt_mask (write masks untouched) */
#define RG_PSO_WRITE_MASK 32u /* write_mask[i], for each render target i in rt_mask */
#define RG_PSO_FORMATS 64u    /* num_render_targets, rtv_formats, dsv_format */
typedef struct rg_pso_blend {
  uint32_t enable;                    /* 0 / 1 */
  uint32_t src, dst, op;              /* D3D12_BLEND, D3D12_BLEND, D3D12_BLEND_OP */
  uint32_t src_alpha, dst_alpha, op_alpha;
} rg_pso_blend;
typedef struct rg_pso_state {
  uint32_t struct_size;               /* sizeof(rg_pso_state) - fields are only ever appended */
  uint32_t set;                       /* RG_PSO_* */
  uint32_t cull_mode;                 /* D3D12_CULL_MODE: 1 none, 2 front, 3 back */
  uint32_t fill_mode;                 /* D3D12_FILL_MODE: 2 wireframe, 3 solid */
  int32_t depth_bias;
  float depth_bias_clamp, slope_scaled_depth_bias;
  uint32_t depth_enable, depth_write; /* 0 / 1 */
  uint32_t depth_func;                /* D3D12_COMPARISON_FUNC (1..8) */
  uint32_t rt_mask;                   /* bit i = render target i, for RG_PSO_BLEND / RG_PSO_WRITE_MASK */
  rg_pso_blend blend;
  uint8_t write_mask[8];              /* D3D12_COLOR_WRITE_ENABLE bits per render target */
  uint32_t num_render_targets;        /* 0..8 */
  uint32_t rtv_formats[8];            /* DXGI_FORMAT */
  uint32_t dsv_format;
} rg_pso_state;

typedef struct rg_patch_stats {
  uint32_t state;         /* rg_state */
  int32_t variant;        /* the selected one, -1 = vanilla */
  uint32_t engine_psos;   /* engine PSOs created with this shader */
  uint32_t clones;        /* clones built (variants x engine PSOs) */
  uint32_t clone_failed;
  uint32_t last_hr;
  uint64_t engine_hits;   /* binds of an engine PSO carrying this shader */
  uint64_t swaps;         /* ... where a clone went in instead (a companion: its dispatches) */
  uint64_t out_of_scope;  /* M11: binds OUTSIDE the patch's node (patch_scope) - the engine's shader stayed */
} rg_patch_stats;

/* ---- M2: a buffer or texture of ours bound into a register the ENGINE's descriptor tables cover (0 root DWORDs) ----
 * A lease = (stage, kind, register) in space0, scoped to a set of patches and / or companions. Granted only if every
 * variant of every patch (and every companion's blob) reads exactly that register (checked at register time), the
 * vanilla shader does NOT read it (checked when the engine creates its first PSO - a failure REFUSES the patch /
 * companion: it stays vanilla / is never dispatched), and the engine's root-signature definition covers it (checked
 * at the first bind - a failure leaves the patch vanilla and the companion undispatched).
 * What is bound: a CBV lease takes a cbuffer (rg_host::cbuffer_create) or a CBV view; an SRV / UAV lease takes a view -
 * of a buffer the client owns (rg_host::view_create), or of a texture the client owns or the engine's render graph
 * holds by name (rg_host::view_create_texture). The view must be what every owner DECLARES at that register (checked
 * at register time, from the blob's PSV0 / RDAT): a raw view for a ByteAddressBuffer, a structured one for a
 * StructuredBuffer, a texture view of the declared dimension.
 * For a COMPANION the descriptor is staged at every dispatch of the engine's shader it accompanies (the vanilla shader
 * does not read the register, so it is inert there), and the companion is dispatched only if the descriptor sat in
 * the engine's table for that dispatch. A DRAW companion (stage VS / PS, since 0.5.2): the same per draw - staged at
 * every draw of the engine's shader of its stage, drawn only if staged; it needs a shader of its own.
 * Two CLIENTS' leases on one register of one engine shader (stage + hash) are refused: the second one gets RG_E_TAKEN
 * (only one descriptor can be staged there per draw). One client's own leases are not checked against each other.
 * For RT LIBRARIES (stage CS - DispatchRays binds the CS tables): staged at EVERY DispatchRays, whichever state object
 * it uses - an engine RT dispatch carries no shader identity the host could match, and a baked library reads the
 * register at every dispatch. So: every library the ENGINE creates is checked (its RDAT) and must not declare the
 * register - one that does refuses the lease (and the libraries not baked yet stay vanilla); a source that is not ready
 * stages a NULL descriptor (reads 0) instead of leaving whatever the engine's last compute dispatch put there.
 * Hence ONE RT lease per register in the process: a second one (any client) gets RG_E_TAKEN. Leases of shaders share a
 * register freely (staged per draw / dispatch of their own shaders). */
typedef struct rg_lease_desc {
  const char* name;
  uint32_t stage;               /* rg_stage */
  uint32_t kind;                /* rg_kind */
  uint32_t reg;                 /* the register, space0, as the engine's tables cover it (2.31, logged at the first
                                   bind as "native table: XS covers"): b0-b13, u0-u18; SRV t0-t126 for VS / PS,
                                   t0-t92 for CS (and RT) - outside it the owner never runs */
  const rg_handle* patches;   /* a patch / companion may hold several leases (different registers) */
  uint32_t patch_count;
  rg_handle cbuffer;           /* CBV: what is bound there */
  const rg_handle* companions; /* stage CS: rg_host::companion_register handles; stage VS / PS (0.5.2):
                                  rg_host::draw_companion_register handles of that stage */
  uint32_t companion_count;
  rg_handle view;              /* SRV / UAV (or a CBV view): what is bound there */
  const rg_handle* rtlibs;     /* rg_host::rtlib_register handles (stage CS) - see above */
  uint32_t rtlib_count;
} rg_lease_desc;

typedef struct rg_lease_stats {
  uint32_t state;           /* rg_state */
  uint32_t ready;           /* the host's descriptor heap exists (and, for a view, a resource was set) */
  uint32_t heap_kind;       /* 1 UPLOAD, 2 GPU_UPLOAD */
  uint32_t shader_refs;     /* engine ShaderRef ids learned for the lease's patches / companions */
  int32_t staging_index;    /* the register's index in the engine's staging array, -1 = not resolved yet */
  uint32_t pad;
  uint64_t stages;          /* our descriptor written into a context's staging slot */
  uint64_t restores;        /* the engine's descriptor given back */
  uint64_t lost;            /* too many contexts at once - not staged */
  uint64_t not_staged;      /* companion dispatches dropped: our descriptor was not in the engine's table */
  uint64_t null_stages;     /* RT: a NULL descriptor staged (the source was not ready) */
  uint64_t static_skips;    /* SRV: not staged - the engine's table for that register was a STATIC one at the time */
  uint32_t rt_checked;      /* RT: engine libraries checked against the register (none may declare it) */
  uint32_t rt_baked;        /* RT: owner libraries baked so far */
} rg_lease_stats;

/* M3: where a library went. A library WITH raygen variants is ADDED next to the engine's (exports: its variants); one
 * without is SWAPPED in place of the engine's (the highest priority on that engine library) - at bake time, no live
 * switch. Both edit only the creating thread's subobject list; the engine's own blob is never written. */
typedef struct rg_rtlib_stats {
  uint32_t state;    /* rg_state: OK once in a state object, REFUSED (a lease, a name, a higher-priority swap) */
  uint32_t swapped;  /* state objects built with it in place of the engine's library */
  uint32_t added;    /* ... with it next to the engine's library */
  uint32_t failed;   /* creations that failed with it - rebuilt vanilla */
} rg_rtlib_stats;

/* ---- M4: work on the engine's command list ----
 * fn runs on the recording thread with the engine's ID3D12GraphicsCommandList*. Return RG_PASS_TOUCHED_STATE when it
 * changed the root signature / PSO / heaps - the host then restores the engine's state (GpuApi::Hacks::RestoreState). */
#define RG_PASS_TOUCHED_STATE 1u
typedef uint32_t (*rg_pass_fn)(void* user, void* cmdlist);

/* ---- M4c: dispatch subscriptions, the device ---- */
#define RG_DISPATCH_INDIRECT 1u /* rg_dispatch_info.flags: an ExecuteIndirect - the group counts are on the GPU (0 here) */
typedef struct rg_dispatch_info {
  uint32_t gx, gy, gz; /* the engine's group counts; 0 for an indirect dispatch */
  uint32_t flags;      /* RG_DISPATCH_* */
} rg_dispatch_info;
typedef void (*rg_dispatch_fn)(void* user, const rg_dispatch_info* info);

/* ---- M4, the graphics wing (2026-10-10): draw subscriptions, draw companions, passes after a draw ----
 * rg_draw_info.kind: which GpuApi draw recorded it - the D3D12 call it made. */
enum rg_draw_kind {
  RG_DRAW_INSTANCED = 0,         /* DrawInstanced(count, instances, start, start_instance) */
  RG_DRAW_INDEXED = 1,           /* DrawIndexedInstanced(count, instances, start, base_vertex, start_instance) */
  RG_DRAW_INDIRECT = 2,          /* ExecuteIndirect of one draw - the counts are on the GPU (0 here) */
  RG_DRAW_INDEXED_INDIRECT = 3   /* ... of one indexed draw */
};
#define RG_DRAW_SYSTEM 1u /* rg_draw_info.flags: vertices the engine uploaded for this draw (GpuApi::DrawSystem*: the
                             visible sky's bottom layer, UI, debug primitives); start / base_vertex are 0 */
typedef struct rg_draw_info {
  uint32_t kind;  /* rg_draw_kind */
  uint32_t flags; /* RG_DRAW_* */
  uint32_t count, instances, start;  /* vertices / indices per instance, instances, the first vertex / index */
  int32_t base_vertex;               /* indexed */
  uint32_t start_instance;
} rg_draw_info;
typedef void (*rg_draw_fn)(void* user, const rg_draw_info* info);
typedef void (*rg_device_fn)(void* user, void* d3d12_device);

/* ---- 2026-10-26: the A/B profile ([Diagnostics] ABProfile, Game.RG_AB) ---- */
/* A client's switch: the runner sets it OFF (A) and ON (B) from its own thread - apply live, do not persist. */
typedef void (*rg_ab_set_fn)(void* user, uint32_t on);
typedef uint32_t (*rg_ab_get_fn)(void* user);  /* 1 = on now (restored at the end of a run) */

/* ---- 2026-10-31: the engine's mesh render proxies (docs/plan-mesh-proxy.md) ----
 * A proxy = one mesh as one component (of one entity) puts it into the scene. Its chunks carry a render mask
 * (EMeshChunkFlags, the mesh's renderChunkInfos[].renderMask, a copy PER PROXY): a pass collects a chunk only when the
 * mask has the bit it asks for. */
#define RG_MCF_RENDER_IN_SCENE 1u   /* every scene pass (G-buffer, hair, forward, ...) */
#define RG_MCF_RENDER_IN_SHADOWS 2u /* the shadow passes */
/* Not an engine bit: the whole proxy (any chunk in chunk_bits) out of the RAY-TRACED scene - its TLAS instance mask is
 * 0 from the engine's next instance update (every frame), so no ray (RT / PT shadows, reflections, GI) hits it. Per
 * proxy, not per chunk: the instance holds every chunk of its LOD. */
#define RG_MCF_OUT_OF_BVH 0x80000000u
/* mesh_proxy_subscribe_flags (2026-11-03): what a subscription needs beyond the CREATED / DESTROYED events.
 * RG_MPF_NEEDS_BVH: the TLAS instance descs of its proxies (RG_MCF_OUT_OF_BVH, mesh_proxy_bvh_swap, mesh_proxy_bvh_desc,
 * and rg_hit_records.engine_high, which is measured there). The host edits every instance desc of the scene each frame
 * (~78k calls) to serve those, so a client that only hides chunks leaves the hook off with mesh_proxy_subscribe (the
 * older call = no flags): its RG_MCF_OUT_OF_BVH hides then apply to nothing and answer RG_E_UNAVAILABLE. */
#define RG_MPF_NEEDS_BVH 1u
/* Include morph-target mesh proxies. Such events carry the component's .morphtarget hash in mesh_hash and
 * match the subscription's hash filter using that same hash. Subscriptions without this flag get ordinary meshes. */
#define RG_MPF_INCLUDE_MORPH 2u
/* With INCLUDE_MORPH and a mesh filter, request a bounded CPU copy of the uploaded index data for stream updates. */
#define RG_MPF_MORPH_INDEX_DATA 4u
enum rg_mesh_proxy_event { RG_MESH_PROXY_CREATED = 0, RG_MESH_PROXY_DESTROYED = 1 };
typedef struct rg_mesh_proxy_info {
  uint32_t struct_size;  /* sizeof(rg_mesh_proxy_info) - fields are only ever appended */
  rg_handle proxy;       /* valid from CREATED until DESTROYED */
  uint64_t mesh_hash;    /* FNV-1a 64 of the component's .mesh path, or .morphtarget when morphed == 1 */
  const void* component; /* the entity component that set the proxy up */
  const void* entity;    /* that component's owner entity, NULL = none - whose proxy it is */
  uint32_t chunk_count;  /* entries of the proxy's chunk table (every LOD) - the size mesh_proxy_chunks wants */
  uint32_t skinned;      /* 1 = set up by a skinned mesh component (or a garment) */
  uint32_t morphed;      /* 1 = morph-target mesh proxy; only reported with RG_MPF_INCLUDE_MORPH */
} rg_mesh_proxy_info;
/* CREATED: on the thread that made the proxy (a job thread too), the proxy built, before its first frame.
 * DESTROYED: before the engine frees it - the handle is already dead (calls on it answer RG_E_ARG). */
typedef void (*rg_mesh_proxy_fn)(void* user, uint32_t event, const rg_mesh_proxy_info* info);
/* A vertex stream written by the engine, on the direct list that recorded its production. The source is in
 * COPY_SOURCE during the callback. Record CopyBufferRegion from [offset, offset + bytes) into a client-owned
 * COPY_DEST resource on this list. The list and source are borrowed for this call. */
typedef struct rg_mesh_stream_update {
  uint32_t struct_size;
  rg_handle proxy;
  void* cmdlist;   /* ID3D12GraphicsCommandList* */
  void* buffer;    /* ID3D12Resource* */
  uint64_t offset;
  uint64_t bytes;
  uint32_t frame;  /* recording frame, not proof of GPU completion */
  /* Optional tail. Index data is the mesh's CPU upload, borrowed for this callback. Null when not requested or available. */
  const void* index_data;
  uint32_t index_bytes;
  uint32_t reserved;
  float quantization[8]; /* two float4s, valid when index_data is non-null */
} rg_mesh_stream_update;
typedef void (*rg_mesh_stream_fn)(void* user, const rg_mesh_stream_update* info);

typedef struct rg_mesh_chunk_info {
  uint32_t chunk;       /* the mesh chunk index (renderChunkInfos[], every LOD's own) - its bit in chunk_bits */
  uint32_t lod;
  uint32_t render_mask; /* EMeshChunkFlags as the ENGINE has it for this proxy (without any client's hide) */
  uint32_t pad;
  uint64_t material;    /* the chunk material's name - its template's short name as a CName: "hair",
                           "mesh_decal_gradientmap_recolor" (FNV-1a 64 of the name) */
} rg_mesh_chunk_info;
typedef struct rg_mesh_proxy_frame {
  uint32_t struct_size;       /* the caller sets sizeof(rg_mesh_proxy_frame) */
  uint32_t frame;             /* the engine's render frame counter now */
  uint32_t collected_frame;   /* the render frame of the proxy's last SCENE collection (0 = never) */
  uint32_t collected_views;   /* in that frame, a bit per collection it was in (the engine's collection index & 31) -
                                 a proxy whose scene chunks a client hid is still collected */
  uint32_t local_to_world[12]; /* the proxy's LocalToWorld as the engine copies it into the instance buffer:
                                  3 float4 columns, .w = the translation as int32, 2^-17 m */
} rg_mesh_proxy_frame;
/* struct_size of the 2026-10-31 layout (everything above without local_to_world): mesh_proxy_frame accepts it and
 * writes no transform - a caller built before the field was appended keeps working. */
#define RG_MESH_PROXY_FRAME_V1 16u

/* buffer_create flags */
#define RG_BUFFER_UAV 1u  /* D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS */
/* vram_stats (2026-10-31). The DXGI figures are the PROCESS's (IDXGIAdapter3::QueryVideoMemoryInfo of the engine's
 * adapter), 0 when DXGI did not answer; the buffer figures are buffer_create's. */
typedef struct rg_vram_stats {
  uint32_t struct_size;            /* the caller sets sizeof(rg_vram_stats) */
  uint32_t buffers;                /* buffer_create buffers alive, all clients */
  uint64_t local_budget, local_usage;        /* DXGI_MEMORY_SEGMENT_GROUP_LOCAL (VRAM) */
  uint64_t nonlocal_budget, nonlocal_usage;  /* ... NON_LOCAL (system memory the GPU reads) */
  uint64_t bytes;                  /* buffer_create buffers alive, all clients */
  uint64_t own_bytes;              /* ... of the calling client's module */
  uint32_t own_buffers;
  uint32_t uploads_pending;        /* copies not submitted yet (the next frames') */
  uint64_t upload_pending_bytes;
  uint32_t retire_pending;         /* resources waiting for their fence (retire + the copies' staging), a BLAS held for a
                                      live swap's mesh_proxy_bvh_retire included */
  uint32_t pad;
  uint64_t frame;                  /* the host's frame (one per graph execution) */
  uint64_t fence_completed;        /* the host's fence on the direct queue: the last frame the GPU finished */
} rg_vram_stats;

typedef struct rg_host_stats {
  uint32_t pso_hooks;          /* 1 = the PSO hooks are attached */
  uint32_t mapped;             /* engine PSOs mapped to clones / companions */
  uint64_t compute_creates, graphics_creates, creates_unhashed;
  uint64_t compute_binds, compute_bind_cycles;    /* our code inside ComputePSO::CreatePSO (rdtsc, per 256 calls) */
  uint64_t graphics_binds, graphics_bind_cycles;
} rg_host_stats;

/* ---- M5: engine RenderFlow resources by name (docs/internals.md) ---- */
typedef struct rg_flow_stats {
  uint32_t attached;     /* 1 = the node-context hook is live */
  uint32_t last_id;      /* the GpuApi texture id of the last hit */
  uint64_t hits;         /* resolved to a live texture */
  uint64_t misses;       /* asked inside a node, but the name did not resolve (not alive at this point) */
  uint64_t outside;      /* asked outside a node's Process, or in the declaration pass */
  uint64_t id_changes;   /* the resolved id differed from the previous hit (a transient: once per frame) */
} rg_flow_stats;

/* ---- M6: a node of ours in the engine's render graph (docs/internals.md) ---- */
typedef struct rg_node_info {
  uint32_t declare;  /* always 0: fn runs only in the real pass; the host declares the node's resources itself */
  uint32_t view;     /* the node context's view index */
  void* cmdlist;     /* ID3D12GraphicsCommandList* of the group the node records into */
} rg_node_info;
/* Return RG_PASS_TOUCHED_STATE when fn changed root signature / PSO / heaps - the host restores the engine's state. */
typedef uint32_t (*rg_node_fn)(void* user, const rg_node_info* info);
typedef struct rg_node_stats {
  uint32_t attached;          /* 1 = the graph-builder hook is live */
  uint32_t inserted;          /* times the node went into a built graph (once per graph build) */
  uint32_t skipped_toplevel;  /* the anchor was a top-level node - not inserted */
  uint32_t pad;
  uint64_t executes, declares, no_cmdlist, restores;
  uint64_t requests;          /* RenderFlow requests the host issued for the node, both passes */
} rg_node_stats;
/* node_use access bits (the engine's RTUseBegin mask) */
#define RG_FLOW_READ 1u
#define RG_FLOW_WRITE 2u
#define RG_FLOW_KEEP 4u /* the contents are kept: without it a transient's first use is discarded by the engine */
/* ---- M8: an ENGINE node's Execute, wrapped (docs/internals.md "Wrapping an engine node") ---- */
typedef struct rg_wrap_stats {
  uint32_t attached;  /* 1 = the graph-builder hook is live */
  uint32_t wrapped;   /* 1 = the target's class vtable carries the host's Execute */
  uint32_t shared;    /* 1 = that vtable is shared by several names (a command-list GROUP): matched by name per call */
  uint32_t pad;
  uint64_t executes;  /* real runs of the target (before / after called) */
  uint64_t declares;  /* declaration runs (the original only) */
  uint64_t no_cmdlist, restores;
  uint64_t jobs;      /* real runs where the node uses the job builder: its jobs record AFTER `after` */
  uint64_t rebinds;   /* `after` found no list bound (a group unbinds it) - the host bound the node's flow-thread list */
} rg_wrap_stats;

/* ---- M12: RT raygen variants ---- */
typedef struct rg_rt_variant_stats {
  uint64_t swapped;      /* DispatchRays that ran the variant */
  uint64_t out_of_scope; /* ... of the raygen, in a state object carrying the library, outside the node (vanilla ran) */
  uint64_t off;          /* ... while switched off (vanilla ran) */
  uint64_t missing;      /* the state object has no such export (not baked with the library?) - vanilla ran */
  uint32_t on;
  uint32_t pad;
} rg_rt_variant_stats;

/* ---- 2026-11-01: a client's HIT GROUP in the engine's hit-group COLLECTIONS ----
 * The engine keeps its closest-hit / any-hit shaders in a few COLLECTIONS (state objects every RT pipeline links), one
 * per ray payload format. A client's hit group goes into every collection whose payload has payload_bytes: its library
 * (only the named exports, renamed per collection) and a TRIANGLES hit group after the engine's; the collection's
 * shader config and global / local root signatures apply to it by default. So the client's shaders declare the ENGINE's
 * registers - the local ones (cb0 space200: 4 u32; t0 / t1 space200: raw buffers at the record's two addresses) and
 * any global ones the engine's hit shaders use (t3 HairProfilesGradients, t12 materialParamBuffer, cb6 ...) - and the
 * payload of that format. */
#define RG_HIT_GROUP_LSS 1u /* rg_rt_hit_group_desc.flags: the group's geometry is NVAPI linear swept spheres - the
                               host asks the driver for LSS support in every RT pipeline the engine creates - but
                               only when the GPU reports LSS (0.6.1; else the group is a plain triangle group)
                               (rg_rt_hit_group_stats.lss: whether it took) */
typedef struct rg_rt_hit_group_desc {
  uint32_t struct_size;    /* sizeof(rg_rt_hit_group_desc) */
  uint32_t payload_bytes;  /* the target: every engine collection whose ray payload is this many bytes */
  uint32_t flags;          /* RG_HIT_GROUP_* */
  uint32_t pad;
  const char* closest_hit; /* an export of `library` (the unmangled function name), NULL = none */
  const char* any_hit;     /* NULL = none */
  rg_blob library;         /* a DXIL library (lib_6_3 or later); only the two exports above are taken */
} rg_rt_hit_group_desc;
typedef struct rg_rt_hit_group_stats {
  uint32_t state;        /* rg_state: OK once in a collection, REFUSED */
  uint32_t collections;  /* collection creations with it */
  uint32_t failed;       /* collection creations that failed with it - rebuilt vanilla (without it) */
  uint32_t pipelines;    /* RT pipeline creations that link a collection with it (its identifier read there) */
  uint32_t identifiers;  /* engine hit-group identifiers mapped to one of ours (rt_hit_group_identifier) */
  uint32_t mismatches;   /* an engine identifier seen with two different identifiers of ours - should stay 0 */
  uint32_t lss;          /* 1 = the driver took LSS support for the engine's RT pipelines (any RG_HIT_GROUP_LSS) */
  uint32_t uncovered;    /* 2026-11-03: RT pipeline creations that link a collection with payload_bytes WITHOUT the
                            group (it was not added there, or was rebuilt out) - a ray of such a pipeline that hits a
                            record with the group's identifier runs no shader of it; should stay 0 */
} rg_rt_hit_group_stats;
/* rt_hit_group_pairs: one mapped pair - an ENGINE hit group's identifier and the client group's from the same
 * collection. */
typedef struct rg_rt_hit_group_pair {
  uint8_t engine[32];
  uint8_t ours[32];
} rg_rt_hit_group_pair;

/* ---- 2026-11-03: a client's own RECORDS in the engine's HIT TABLES (rt_hit_records) ----
 * The engine keeps the records its hit shaders read in three tables of 64-byte entries (the buffers bound at a hit
 * group's t0 / t1 space200), indexed by an instance's InstanceContributionToHitGroupIndex + the ray's own
 * RayContributionToHitGroupIndex (0..2). A client that shades its own geometry writes records of its own there and
 * points a swapped instance's contribution at them - and until 2026-11-03 every such client picked the indices ITSELF
 * (`199999 - 2i` in the first one), so two RT clients in one game overwrite each other with no word. This entry hands
 * the indices out: from the TOP of the tables downwards, one range per call, never twice, and remembers whose each range
 * is - `mesh_proxy_bvh_swap` refuses a contribution inside ANOTHER client's range (RG_E_TAKEN).
 * `capacity`: how many records the tables have (game 2.5: 200001), which the CALLER read off the engine (GetDimensions
 * of the table buffers it is bound to, in its own shader) - the host never reads the engine's tables and does not guess
 * them; a call naming another capacity than the first one is refused. */
typedef struct rg_hit_records {
  uint32_t struct_size;  /* the caller sets sizeof(rg_hit_records) */
  uint32_t base;         /* the range's FIRST record index; the last is base + count - 1 */
  uint32_t count;        /* records in the range, as asked */
  uint32_t engine_high;  /* the highest contribution the ENGINE's own instance descs carried (0 = not looked: the
                            instance desc hook is not attached) - a client's records belong above it */
  uint32_t frame;        /* the render frame engine_high was read in (0 = never) */
  uint32_t pad;
} rg_hit_records;

/* ---- 2026-11-01: a proxy's TLAS INSTANCE with the client's geometry (mesh_proxy_bvh_swap) ----
 * The engine writes every instance desc of the scene on the CPU, every frame (D3D12_RAYTRACING_INSTANCE_DESC). A swap
 * edits the proxy's desc after the engine wrote it: its BLAS, its hit-group contribution (the first record of the
 * hit tables a ray that hits it runs), its instance flags, optionally its InstanceMask. Transform and InstanceID stay
 * the engine's - so the client's BLAS is in the proxy's own object space (rg_bvh_desc.transform says which that is). */
typedef struct rg_bvh_swap {
  uint32_t struct_size;   /* sizeof(rg_bvh_swap) */
  uint32_t contribution;  /* InstanceContributionToHitGroupIndex (24 bits) */
  uint32_t flags_set;     /* D3D12_RAYTRACING_INSTANCE_FLAGS to set (8 bits; 4 = FORCE_OPAQUE) ... */
  uint32_t flags_clear;   /* ... and to clear (8 = FORCE_NON_OPAQUE) */
  uint64_t blas;          /* the BLAS GPU address (a client's, in its RAYTRACING_ACCELERATION_STRUCTURE state) */
  uint32_t mask;          /* 2026-11-01: 0 = the engine's InstanceMask; RG_BVH_MASK | m = InstanceMask m (0..0xff) */
  uint32_t reserved;
} rg_bvh_swap;
#define RG_BVH_MASK 0x100u
/* mesh_proxy_bvh_desc: the proxy's instance desc as the ENGINE last wrote it (before any swap or hide). */
typedef struct rg_bvh_desc {
  uint32_t struct_size;   /* the caller sets sizeof(rg_bvh_desc) */
  uint32_t frame;         /* the render frame it was written in (0 = never seen since asked) */
  uint32_t instance_id;   /* 24 bits */
  uint32_t mask;          /* InstanceMask */
  uint32_t contribution;  /* InstanceContributionToHitGroupIndex */
  uint32_t flags;         /* D3D12_RAYTRACING_INSTANCE_FLAGS */
  float transform[12];    /* 3x4, row-major, as the desc has it */
  uint64_t blas;
  uint64_t swapped;       /* descs written with a swap of this proxy so far */
  uint32_t applied_mask;  /* 2026-11-03: the InstanceMask the host WRITES into the running desc - `mask` above after a
                             swap's RG_BVH_MASK override, and 0 while the proxy is OUT OF THE BVH
                             (RG_MCF_OUT_OF_BVH, which a live swap's own mask overrides). `mask` stays the ENGINE's, as
                             it always was: a client that swaps needs the engine's to keep it. The OBSERVABLE of both
                             mechanisms without a GPU readback. */
  uint32_t applied_flags; /* 2026-11-03: the D3D12_RAYTRACING_INSTANCE_FLAGS the host WRITES into the running desc -
                             `flags` above with a live swap's flags_set / flags_clear applied (2.5's own 0x02 |
                             FORCE_OPAQUE, say), and the ENGINE's while no swap is on (out of the BVH the flags stay:
                             only the mask is zeroed). `flags` stays the ENGINE's, as `mask` does. It was `pad`, so the
                             layout is unchanged and no client's offsets move (BvhSwapTest reads it). */
} rg_bvh_desc;
/* struct_size of the 2026-11-01 layout (everything above without `swapped`): mesh_proxy_bvh_desc accepts it and writes
 * up to what the caller's size holds, so appending a field never breaks an older client. */
#define RG_BVH_DESC_V1 80u
/* ---- M9: an ENGINE node's work, removed (docs/internals.md "Removing an engine node") ---- */
typedef struct rg_remove_stats {
  uint32_t attached;  /* 1 = the graph-builder hook is live */
  uint32_t wrapped;   /* 1 = the target's class vtable carries the host's Execute */
  uint32_t on;        /* the switch as last set */
  uint32_t pad;
  uint64_t removed;   /* real runs replaced by the replay of the node's declared requests */
  uint64_t ran;       /* real runs of the original (switch off when the frame was declared) */
  uint64_t replayed;  /* RenderFlow requests replayed */
  uint64_t overflows; /* the declaration run issued more requests than the host records - the original ran */
  uint64_t refused;   /* calls on a group or a job-builder node - never removed, the original ran */
} rg_remove_stats;
/* node_alloc: our own transient. The engine's desc, as far as it is decoded (docs/internals.md "Requests"). */
typedef struct rg_flow_desc {
  uint32_t width, height;
  uint8_t engine_format; /* the engine's texture format, NOT DXGI: 5 = R8G8B8A8_UNORM (t64's) */
  uint8_t engine_flags;  /* t64's = 0x39 (render target + UAV) */
  uint8_t pad[2];
} rg_flow_desc;

/* ---- M2 (2026-10-10): a TEXTURE view as a lease's source (rg_host::view_create_texture) ----
 * The dimension = the DXIL ResourceKind the shader declares (Texture2D -> RG_TEX_2D, RWTexture3D -> RG_TEX_3D ...):
 * lease_register refuses an owner whose declaration of the register is another kind. UAV: 1D, 1D_ARRAY, 2D, 2D_ARRAY,
 * 3D only. */
enum rg_tex_dim {
  RG_TEX_1D = 1,
  RG_TEX_2D = 2,
  RG_TEX_2DMS = 3,
  RG_TEX_3D = 4,
  RG_TEX_CUBE = 5,
  RG_TEX_1D_ARRAY = 6,
  RG_TEX_2D_ARRAY = 7,
  RG_TEX_2DMS_ARRAY = 8,
  RG_TEX_CUBE_ARRAY = 9
};
typedef struct rg_texture_view_desc {
  uint32_t dimension;   /* rg_tex_dim */
  uint32_t format;      /* DXGI_FORMAT of the view; 0 = the resource's own (which then must not be TYPELESS) */
  uint32_t mip;         /* SRV: the most detailed mip; UAV: the mip slice */
  uint32_t mip_count;   /* SRV: 0 = every mip from `mip` on; UAV: unused */
  uint32_t first_slice; /* arrays: the first slice (a cube array: the first 2D face); 3D UAV: the first W slice */
  uint32_t slice_count; /* 0 = every slice from first_slice on (a cube array: whole cubes) */
  uint32_t plane;       /* 2D / 2D_ARRAY: the plane slice */
  rg_handle flow;       /* 0 = a texture the client owns (view_set_resource); > 0 = an ENGINE RenderFlow texture
                           (flow_register handle), resolved at every stage - see view_create_texture */
} rg_texture_view_desc;

/* ---- M10: shader-visible descriptors from the ENGINE's per-frame ring (docs/internals.md "Descriptors") ---- */
typedef struct rg_descriptors {
  uint64_t cpu;       /* D3D12_CPU_DESCRIPTOR_HANDLE.ptr of the first: write views here (CreateShaderResourceView ...) */
  uint64_t gpu;       /* D3D12_GPU_DESCRIPTOR_HANDLE.ptr of the first: SetGraphics/ComputeRootDescriptorTable */
  uint32_t increment; /* bytes between two descriptors */
  uint32_t count;
} rg_descriptors;

typedef struct rg_host {
  uint32_t version;
  uint32_t struct_size;

  void (*log)(uint32_t level, const char* message);

  /* M1 */
  rg_handle (*patch_register)(const rg_patch_desc* desc);
  void (*patch_select)(rg_handle patch, int32_t variant); /* [hot] -1 = vanilla; lands at the next state change */
  void (*patch_stats)(rg_handle patch, rg_patch_stats* out);

  /* M2 */
  /* bytes: multiple of 256. initial NULL = NOT READY until the first write / feed: a patch leasing it stays vanilla
   * until then (a shader never reads a cbuffer nobody filled). */
  rg_handle (*cbuffer_create)(uint32_t bytes, uint32_t ring, const void* initial);
  void (*cbuffer_write)(rg_handle cbuffer, uint32_t offset, const void* data, uint32_t size); /* new ring version */
  rg_handle (*lease_register)(const rg_lease_desc* desc);
  void (*lease_stats)(rg_handle lease, rg_lease_stats* out);

  /* M3: an RT library baked into the engine's state object at creation - swapped in, or added with its variants
   * (rg_rtlib_stats) */
  rg_handle (*rtlib_register)(const char* name, const uint8_t* hash16, rg_blob library, int32_t priority);

  /* M4a: a COMPANION - a second PSO built from the engine's desc with our CS, dispatched right after the engine's own
   * dispatch with every root argument still bound. companion_request: from inside that dispatch, on its recording
   * thread; 1 = accepted. */
  rg_handle (*companion_register)(const char* name, const uint8_t* hash16, rg_blob cs);
  uint32_t (*companion_request)(rg_handle companion, uint32_t gx, uint32_t gy, uint32_t gz);
  void (*companion_stats)(rg_handle companion, rg_patch_stats* out);

  /* M4b: after the compute dispatch now being recorded on this thread (after any companion), call fn. 1 = accepted. */
  rg_handle (*pass_register)(const char* name);
  uint32_t (*pass_after_dispatch)(rg_handle pass, rg_pass_fn fn, void* user);

  /* 1 = some client holds this shader / RT library and the host's hooks for it are live */
  uint32_t (*shader_claimed)(const uint8_t* hash16);
  void (*host_stats)(rg_host_stats* out);

  /* M2: every time the engine writes block `which` (rg_engine_block), its first `size` bytes are copied into the
   * cbuffer at `offset` as a new ring version - fresh per engine write, no polling. Register-time only. */
  int32_t (*cbuffer_feed)(rg_handle cbuffer, uint32_t which, uint32_t offset, uint32_t size);

  /* M2, SRV / UAV / CBV: a view of a client-owned D3D12 BUFFER (ID3D12Resource*, passed as void*) - structured when
   * stride > 0 (NumElements = bytes / stride), raw (R32_TYPELESS) when stride = 0; a CBV view (stride 0) covers the
   * first `bytes` rounded up to 256, at most 65536 and within the buffer. view_create at registration (kind
   * RG_KIND_SRV / UAV / CBV; ring = descriptor slots for resource changes, 1..8). NOT READY until view_set_resource - its
   * leases stage nothing until then. view_set_resource may be called at any time, from any thread; the host AddRefs
   * the resource and releases the previous one; NULL = not ready again. Its state transitions stay the client's.
   * A view_create_texture view of a client texture takes the texture here, bytes 0. */
  rg_handle (*view_create)(uint32_t kind, uint32_t stride, uint32_t ring);
  int32_t (*view_set_resource)(rg_handle view, void* d3d12_resource, uint64_t bytes);

  /* M4c (2026-10-06): a SUBSCRIPTION to an engine compute shader - the client decides per dispatch, no outside event.
   * fn runs right after every GpuApi::DispatchCompute - and, since 2026-10-08, every DispatchIndirectCompute
   * (info->flags RG_DISPATCH_INDIRECT, counts 0: a companion requested there names its own counts) - whose engine PSO
   * carries the shader (DXIL HASH), on the recording thread, inside the host's hook, the engine's Dispatch already
   * recorded. From inside fn the client may
   * call companion_request, pass_after_dispatch and cbuffer_write; a companion / pass requested there is recorded
   * right after fn returns (companion first). A cbuffer written there reaches the NEXT dispatch (this one's tables
   * were copied before it). Several subscriptions on one shader run in registration order. Register-time only. */
  rg_handle (*dispatch_subscribe)(const char* name, const uint8_t* hash16, rg_dispatch_fn fn, void* user);
  /* The engine's ID3D12Device* (as void*; ReShade's proxy when ReShade is loaded - what the engine itself calls), NULL
   * before it exists. Anything a client creates for the engine's command lists lives on THIS device. */
  void* (*device)(void);
  /* fn runs ONCE, on the thread of the engine's first PSO creation (startup, seconds before the first frame), with
   * device() valid - where a client creates its resources and pipelines. Register-time only. */
  int32_t (*device_ready)(rg_device_fn fn, void* user);
  /* The latest copy of an engine block (rg_engine_block): returns its write counter (0 = never written); copies
   * min(size, max_bytes) bytes into out and the engine's byte count into *size when they are non-NULL. [hot] */
  uint64_t (*engine_block)(uint32_t which, void* out, uint32_t max_bytes, uint32_t* size);
  /* 1 = RG_LOG_DEBUG lines are written from now on (most of them come at startup: set it before the first PSO). */
  void (*log_set_verbose)(uint32_t on);

  /* M5 (2026-10-07): an engine RenderFlow resource BY NAME - `name_hash` is the constant the engine's node code
   * declares it under (view 0; t64, the cloud shadow map, = 0x583c0f7f; a [Diagnostics] RenderGraphDump
   * census lists them: render-graph/graph-NNN-resources.txt). Register-time only. */
  rg_handle (*flow_register)(const char* name, uint32_t name_hash);
  /* name_hash 0: `name` is a transient another client PUBLISHES with node_alloc ("<mod>/<name>"); the host hashes it.
   * Load order does not matter; a name nobody publishes is logged at attach and never resolves. */
  /* The texture's ID3D12Resource* (no AddRef) as the node recording on THIS thread sees it now - call it from a
   * dispatch subscription or an after-dispatch pass; NULL outside a render-graph node, in the declaration pass, or
   * when the resource is not alive at this point of the frame, or is a BUFFER (flow_buffer). A transient is a
   * different resource every frame: never keep the pointer past this recording. *gpuapi_id (optional) = the engine's texture id, 0 on NULL. [hot] */
  void* (*flow_texture)(rg_handle res, uint32_t* gpuapi_id);
  void (*flow_stats)(rg_handle res, rg_flow_stats* out);

  /* M6 (2026-10-07): OUR NODE in the engine's render graph - inserted when the engine builds a graph, right after the
   * node whose class name is `after` (e.g. "CRenderNode_VolumetricFog"), in the same group, and run by the engine in
   * its turn: fn gets the group's command list on the recording thread; flow_texture works inside it. Only after a
   * group MEMBER (the SDK's reference/nodes.md lists the groups and their members). `name` becomes the node's class
   * name in the graph (GetName): unique among every client's nodes (RG_E_TAKEN). Register-time only. */
  rg_handle (*node_register)(const char* name, const char* after, rg_node_fn fn, void* user);
  void (*node_stats)(rg_handle node, rg_node_stats* out);

  /* M7 (2026-10-07): the node's RenderFlow DECLARATIONS - what the engine's own nodes ask in the graph's declaration
   * run, so the engine keeps a resource alive across the node and places the aliasing barrier / discard / retire of a
   * transient on it. Declared at registration, issued BY THE HOST, identically in both runs around fn (the engine
   * matches the real run's requests to the declaration's by their index on the thread - a request issued in one run
   * only would shift every later node of the group). Register-time only.
   * node_use: an engine resource (flow_register) with RG_FLOW_* access. 0 = ok. */
  int32_t (*node_use)(rg_handle node, rg_handle flow, uint32_t access);
  /* node_alloc: OUR transient, alive (and aliased by the engine) only inside the node; a flow handle for
   * flow_texture from inside fn. Written first by the node: its contents are undefined at each fn. `name` =
   * "<mod>/<name>" (your mod's tag, printable ASCII, no blanks) - the transient is PUBLISHED under it: other clients'
   * nodes read it with flow_register(name, 0) + node_use. One publisher per name (RG_E_TAKEN). */
  rg_handle (*node_alloc)(rg_handle node, const char* name, const rg_flow_desc* desc);
  /* A transient lives from its node_alloc node to the LAST node that node_use's it, in frame order (the engine's
   * group order: Lighting before Transparents before PostFX ...). A user that runs BEFORE the alloc node is ignored by
   * the engine (flow_texture there: NULL).
   * flow_transition: put a RenderFlow texture into a D3D12_RESOURCE_STATES through the ENGINE's state tracker (its
   * TransitionTexture + FlushPendingBarriers on this thread's command list), so raw D3D12 work on it stays coherent
   * with the engine's own later binds. Same context rules as flow_texture. 1 = recorded. [hot] */
  uint32_t (*flow_transition)(rg_handle res, uint32_t d3d12_state);

  /* M8 (2026-10-07): WRAP an engine node - `before` / `after` (either may be NULL, not both) run around the Execute of
   * every node named `target`: a class name ("CRenderNode_VolumetricFog") or a top-level command-list group's name
   * ("Lighting"), on the command list the engine bound for that node, real run only (never in the declaration run),
   * so flow_texture / flow_transition work inside them as in a node of ours. The host patches slot [1] of the class
   * vtable the first time the engine registers such a node. A group's Execute leaves no list bound - for `after` the
   * host binds the list its members record into (rg_wrap_stats.rebinds); it ends after its members' jobs, a plain
   * node's job-builder work records after `after` (rg_wrap_stats.jobs). A resource the wrapped node does not keep
   * alive: declare it with node_wrap_use. Register-time only. */
  rg_handle (*node_wrap)(const char* target, rg_node_fn before, rg_node_fn after, void* user);
  void (*node_wrap_stats)(rg_handle wrap, rg_wrap_stats* out);

  /* M9 (2026-10-07): REMOVE the work of every node of class `target` while the switch is on. The node stays in the
   * graph: in the declaration run its original runs (it records nothing, it declares) and the host records its
   * RenderFlow requests; in the real run the host replays exactly those requests instead of running it - every
   * resource keeps its allocation, lifetime, barriers and the engine's per-thread request indices; only the node's GPU
   * work is gone (what it would have written keeps old / undefined contents - whoever reads it gets that). Wraps on
   * the same class still run their before / after around it (= a replacement). ONE removal per node: a second
   * node_remove of the same class (any client) gets RG_E_TAKEN. The switch is latched per frame at
   * the declaration run. Not for a group or a job-builder node (rg_remove_stats.refused). Register-time;
   * node_remove_set any time [hot]. */
  rg_handle (*node_remove)(const char* target, uint32_t on);
  void (*node_remove_set)(rg_handle remove, uint32_t on);
  void (*node_remove_stats)(rg_handle remove, rg_remove_stats* out);

  /* M10 (2026-10-07): `count` CBV/SRV/UAV descriptors from the engine's own per-frame ring, in the shader-visible heap
   * the engine keeps bound on its command lists - the way the engine builds its own tables. Valid for what is
   * recorded THIS frame (the ring is reclaimed by the frame's fence): allocate per use, never keep. Call it on a
   * recording thread (a node / wrap fn, a dispatch subscription, an after-dispatch pass), BEFORE setting your own
   * root signature: it first binds the engine's heaps on the list (the engine's RestoreState - which also re-sets the
   * engine's root signatures and static tables); a list the engine has not drawn on yet has no heap bound. Return
   * RG_PASS_TOUCHED_STATE from your fn as usual. 1 = *out filled. [hot] */
  uint32_t (*gpu_descriptors)(uint32_t count, rg_descriptors* out);

  /* M11 (2026-10-08): "in node X, instead of shader Y run Z" - the patch swaps only where the engine binds its shader
   * INSIDE a node named `node` (GetName: a class, e.g. "CRenderNode_RenderSkyScattering", or a group, e.g. "Lighting";
   * the innermost node recording on the binding thread). A bind elsewhere keeps the engine's shader and counts in
   * rg_patch_stats.out_of_scope. Work a node hands to a JOB is the node's (every job it submits carries it,
   * docs/internals.md "Jobs carry their node"). Register-time; called again, it adds a node (up to 4: the patch
   * swaps inside ANY of them). */
  int32_t (*patch_scope)(rg_handle patch, const char* node);

  /* M12 (2026-10-08): an RT RAYGEN VARIANT - "in node X, instead of raygen Y run Z", switchable LIVE. `lib`
   * (rtlib_register) must carry the engine library's own code PLUS an extra raygen export `variant`
   * (sdk/tools/rt_raygen_variant.py): the engine adds a library with no export list, so the extra raygen is in the very
   * state object the library bakes into. Every DispatchRays whose state object carries `lib` and whose raygen group is
   * named `raygen` (unmangled export names, e.g. "rgs_shadow_main"), recorded inside node `node` (GetName, as for
   * patch_scope; NULL = everywhere), gets the variant's shader identifier in its raygen record - the miss / hit tables,
   * the root signature and every other export stay the engine's. Off = the engine's raygen. Register-time; returns
   * the variant handle. rt_variant_set at any time, from any thread.
   * Several clients may add variants to one engine library, but an export name is ONE function per state object: a
   * variant name another client's library already uses on the same engine library gets RG_E_TAKEN, and its library is
   * refused with it. Prefix your variant exports with your mod's tag ("mymod_rgs_shadow"). */
  rg_handle (*rt_variant)(rg_handle lib, const char* raygen, const char* variant, const char* node);
  int32_t (*rt_variant_set)(rg_handle variant, uint32_t on);
  void (*rt_variant_stats)(rg_handle variant, rg_rt_variant_stats* out);

  /* M11 for a COMPANION (2026-10-08): "in node X, after shader Y run Z" - companion_request is accepted only inside a
   * node named `node` (GetName, as for patch_scope); elsewhere it returns 0 and counts in rg_patch_stats.out_of_scope.
   * Register-time; up to 4 nodes, as patch_scope. */
  int32_t (*companion_scope)(rg_handle companion, const char* node);

  /* M3 (2026-10-10): where an RT library went (rg_rtlib_stats). [hot] */
  void (*rtlib_stats)(rg_handle lib, rg_rtlib_stats* out);

  /* M2 (2026-10-10): a TEXTURE view for a lease (kind RG_KIND_SRV / UAV; ring = descriptor slots, 1..8). Register-time.
   * desc->flow = 0: a texture the client owns, set with view_set_resource(view, resource, 0) as for a buffer view - its
   * D3D12 dimension must fit desc->dimension (a 2DMS / 2DMS_ARRAY one multisampled, the others not; a cube's array a
   * multiple of 6), its state transitions stay the client's.
   * desc->flow > 0: an ENGINE texture by name (flow_register; your handle). Nothing to set: at every draw / dispatch a
   * lease of it stages for, the host resolves it on the recording thread exactly as flow_texture would and writes a view
   * of what it finds (once per resource per frame). Where it does not resolve - outside a node, or not alive at that
   * point of the frame - the lease does not stage: the patch stays vanilla for that draw, the companion is not
   * dispatched, an RT lease stages a NULL descriptor of the view's dimension (reads 0). The engine knows nothing of the
   * read: scope the lease's owners (patch_scope / companion_scope) to nodes where the texture is alive - or make it
   * alive there: node_wrap + node_wrap_use on that node - and put it in a state your shader may read it in
   * (flow_transition in a node_wrap `before`) unless the engine already left it so.
   * view_set_resource on such a view is RG_E_ARG. */
  rg_handle (*view_create_texture)(uint32_t kind, const rg_texture_view_desc* desc, uint32_t ring);

  /* M1 (2026-10-10): variant `variant` of a VS / PS / GS patch also changes the engine PSO's pipeline state
   * (rg_pso_state). Register-time; once per variant (a second call replaces the first). 0 = ok. */
  int32_t (*patch_state)(rg_handle patch, uint32_t variant, const rg_pso_state* state);

  /* M8 (2026-10-10): node_use for a WRAP - the wrapped node also declares `flow` (flow_register; an engine name or a
   * name another client publishes) with RG_FLOW_* access, as a node of ours does: the host issues an RTUseBegin per
   * resource before the wraps' `before` and the node's own work, and an RTUseEnd after the `after`s, in BOTH runs of
   * the graph, identically. The engine then keeps the resource alive (and its memory un-aliased) through the node - a
   * transient reaches the node even when its last engine user ran earlier - so flow_texture / flow_transition in
   * before / after and a lease of it (view_create_texture) scoped to the node (patch_scope / companion_scope) see it
   * with no lifetime of their own to manage. A transient's ALLOC must run before the node in frame order (a use before
   * it is ignored by the engine). Up to 8 per wrap; declarations of several wraps on one node add up, in registration
   * order. Not for a GROUP target ("Lighting"): its Execute leaves no list bound - the declarations are not issued
   * there (logged when the target turns out to be a group). Register-time. 0 = ok. */
  int32_t (*node_wrap_use)(rg_handle wrap, rg_handle flow, uint32_t access);

  /* M4, the graphics wing (2026-10-10). A DRAW SUBSCRIPTION: fn runs right after every draw of an engine PSO whose
   * `stage` shader (RG_STAGE_VS or RG_STAGE_PS) has the DXIL HASH - every GpuApi draw entry: DrawIndexedPrimitive (the
   * world's meshes, decals, skinned), DrawPrimitive, DrawPrimitiveNoBuffers (full-screen passes), the three indirect
   * draws (terrain auto-spawn grass, the clouds, distant lights) and the system-primitive draws - on the recording thread,
   * the engine's draw already recorded, with what it drew (rg_draw_info). A draw the engine skipped (its PSO still
   * compiling, a debug shader skip) is not reported. Also when a patch swapped that PSO for a clone: the hash is the
   * ENGINE's shader. From inside fn: draw_companion_request, pass_after_draw, cbuffer_write (reaches the NEXT draw).
   * Several subscriptions on one shader run in registration order. Unsubscribed draws cost one thread-local load.
   * Register-time only. */
  rg_handle (*draw_subscribe)(const char* name, uint32_t stage, const uint8_t* hash16, rg_draw_fn fn, void* user);
  /* A DRAW COMPANION: a second graphics PSO built from the engine's desc of every PSO whose `stage` (VS / PS) shader
   * has the hash - `shader` in that stage ({NULL, 0} = the engine's bytecode stays) and `state` (rg_pso_state, NULL =
   * none) applied, as a patch variant would. Issued by draw_companion_request from inside a draw subscription of the same
   * engine PSO: the host records the SAME draw again (the same counts / indirect arguments) with the companion PSO, every
   * root argument, render target, viewport and vertex / index buffer still the engine's, then sets back the PSO the
   * engine drew with. It reads what the engine's draw has bound, plus its own leases (rg_lease_desc.companions with
   * stage VS / PS, since 0.5.2 - an older host answers RG_E_ARG): staged at every draw of the engine's shader, the
   * companion drawn only when they sat in that draw's table. A state-only companion cannot hold one. Up to 32 draw
   * companions in all, shared by every client (RG_E_FULL past that); one engine PSO carries at most 8 of them.
   * Register-time only. */
  rg_handle (*draw_companion_register)(const char* name, uint32_t stage, const uint8_t* hash16, rg_blob shader,
                                       const rg_pso_state* state);
  /* From inside a draw subscription: 1 = the companion is recorded right after the subscriptions return (before any
   * pass_after_draw). 0 = not this draw's PSO, out of scope, or its build failed. [hot] */
  uint32_t (*draw_companion_request)(rg_handle companion);
  /* M11 for a draw companion: requested only inside a node named `node` (as patch_scope; up to 4). Register-time. */
  int32_t (*draw_companion_scope)(rg_handle companion, const char* node);
  /* engine_psos, clones (built), clone_failed, swaps = companion draws recorded, out_of_scope. [hot] */
  void (*draw_companion_stats)(rg_handle companion, rg_patch_stats* out);
  /* From inside a draw subscription: fn(user, cmdlist) runs after the draw (and after a companion). Returning
   * RG_PASS_TOUCHED_STATE makes the host restore the engine's root signatures, heaps and PSO and re-set the topology
   * at the next draw. Render targets, viewports, scissors, vertex / index buffers, stencil ref and blend factor are NOT
   * restored - the engine's NEXT draw may be in the same batch and re-sets none of them: leave them as you found them.
   * 1 = accepted. [hot] */
  uint32_t (*pass_after_draw)(rg_handle pass, rg_pass_fn fn, void* user);

  /* HLSL compiled by the host (2026-10-11; dxcompiler.dll + dxil.dll from next to REDGraph.dll - an optional part of
   * the install). Synchronous, on the CPU, no device needed: call it in init and register the blob as any other. The
   * blob is the host's and lives for the process (the engine keeps pointers into bytecode). Profiles cs_6_x, vs_6_x,
   * ps_6_x (RG_E_UNSUPPORTED otherwise); -O3. The registers must be the engine's layout (free space0 registers - see
   * the SDK guide): its root signatures are global, the DXIL's own one is never read. 0 = ok; RG_E_UNAVAILABLE = the
   * compiler is not installed; RG_E_COMPILE = errors in `error` (NUL-terminated, cut to error_size; may be NULL).
   * Warnings of a successful compile are logged. Thread-safe (one compile at a time). */
  int32_t (*compile_hlsl)(const rg_hlsl_desc* desc, rg_blob* out, char* error, uint32_t error_size);

  /* M9: what a REMOVED node leaves in its outputs (2026-10-11). Without this they keep old / undefined contents (a
   * transient: aliased memory - flicker). With it, in the node's place in the frame, each texture the node DECLARED it
   * writes (RTUseBegin with write access - its own declarations, nothing guessed) that matches `name_hash` (the
   * engine's RenderFlow name hash, as flow_register) is cleared, mip 0 and every slice. name_hash 0 = only the textures
   * the node ALLOCATES itself (its own outputs, nobody else fills them); a SHARED target it only writes into (scene
   * colour, which e.g. the clouds composite onto) is cleared only when named - clearing it wipes the frame:
   * a render target to value[0..3] (RGBA), a depth target to depth value[0] and stencil value[1]. Which value is
   * neutral is the CLIENT's call (motion vectors 0, a mask 0 or 1, depth per the engine's Z convention). A member of
   * a command-list group (graph dump: an `m` line) declares nothing itself - its group does: name its texture, and a
   * named rule that met no write in the node's own declarations is cleared at the node's place if that texture is live
   * there (0.3.2); name_hash 0 finds nothing on a member (logged once). Not cleared
   * (logged once, counted): UAV-only textures, buffers, 1D. The first matching rule wins, in registration order; up to
   * 4 per removal. Register-time. 0 = ok. */
  int32_t (*node_remove_clear)(rg_handle remove, uint32_t name_hash, const float value[4]);

  /* 2026-10-17: the BLAS census's watch list ([Diagnostics] BlasCensus - is a mesh in the ray-traced BVH, does it
   * move there). stage RG_STAGE_VS: every indexed draw of that vertex shader is joined to the BLAS geometries the
   * engine built (STATIC / DYNAMIC / NONE in the host's log); RG_STAGE_CS: its dispatches are counted, and inside which
   * deform-pool writes (CRenderMesh::EvaluatePositions) - for the engine's BVH pool writers, m_computeSkinning_*. A
   * watch is a host subscription (it shares their tables with every client). Up to 32 per stage, all clients together.
   * 0 = watched; RG_E_UNAVAILABLE = the census is off this session (nothing done - call it unconditionally); RG_E_LATE
   * after registration. NVIDIA only (the census reads the NvAPI BLAS builds). Register-time. */
  int32_t (*census_watch)(uint32_t stage, const uint8_t* hash16, const char* name);

  /* 2026-10-17: an engine constant block from the host's CATALOG, by the engine's name of the function that writes it
   * (e.g. "CRenderInterface::CalculateSharedConstants" = cb12, "CRenderVolumetricFogManager::Update" = the fog CS b6;
   * the list: the SDK guide / docs/internals.md "Engine constant blocks"). Returns its id - the `which` of
   * engine_block / cbuffer_feed - and from then on the host captures it (a writer's hook goes on only when one of its
   * blocks is asked for). RG_E_ARG = no such entry (the catalog grows by appending; an id never changes); RG_E_LATE
   * after registration. Register-time. */
  int32_t (*engine_block_find)(const char* name);

  /* 2026-10-26: the A/B PROFILE ([Diagnostics] ABProfile at the start; Game.RG_AB in the CET console). A run switches
   * the named switches OFF / ON in interleaved blocks and reports what the frame, the GPU (per engine node, per item of
   * ours) and the CPU (per engine node, the host, every client callback by its registration name) cost in B against A.
   * ab_switch: one per feature, `name` unique among the clients ("<Mod>.<Feature>"); set / get as above. Any time;
   * a handle, RG_E_ARG (no name / fn, taken), RG_E_FULL. The string must live for the process. */
  rg_handle (*ab_switch)(const char* name, rg_ab_set_fn set, rg_ab_get_fn get, void* user);
  /* [hot] 1 = an A/B run measures now: time your own code (an engine hook of yours) and hand it to prof_add. */
  uint32_t (*prof_active)(void);
  /* [hot] `tsc_cycles` (__rdtsc) of YOUR code under `name` - a string that lives for the process, keyed by its
   * pointer. Leave out the engine's original your hook calls. Call it on the thread that ran the code: an engine
   * node's CPU time on that thread is reported without it. */
  void (*prof_add)(const char* name, uint64_t tsc_cycles);

  /* 2026-10-30: an ENGINE BUFFER by its GpuApi id (a BufferRef's u32 - the id a client read off an engine object of
   * its own knowledge) -> its ID3D12Resource, NULL = no such live buffer; *bytes (optional) = its size. Not AddRef'd:
   * use it within this frame's recording (bind its GPU address); the engine may release a buffer between frames. A
   * client checks struct_size before calling (older hosts end before it). [hot] */
  void* (*engine_buffer)(uint32_t gpuapi_id, uint64_t* bytes);
  /* 2026-10-30: the GPU VIRTUAL ADDRESS of a GpuApi buffer - where the engine binds it from. A GpuApi buffer may be a
   * sub-allocation of a larger ID3D12Resource (material constants share pools of 256 KB): engine_buffer's resource
   * starts elsewhere. *bytes (optional) = from the address to the end of its resource (an upper bound). 0 = no such
   * live buffer. Same lifetime rule as engine_buffer; check struct_size. [hot] */
  uint64_t (*engine_buffer_va)(uint32_t gpuapi_id, uint64_t* bytes);

  /* 2026-10-31: MESH PROXIES - the engine's mesh render proxies as components set them up (rg_mesh_proxy_info).
   * mesh_proxy_subscribe: fn gets CREATED / DESTROYED for every proxy of these meshes (path hashes, copied; count 0 =
   * every ordinary mesh - thousands at a save load). Morph-target meshes need mesh_proxy_subscribe_flags and
   * RG_MPF_INCLUDE_MORPH. Distant crowd, world meshes and foliage are not reported. A handle (the subscription), RG_E_ARG, RG_E_FULL (16 in all),
   * RG_E_LATE after registration. Register-time. Check struct_size before calling any of the three. */
  rg_handle (*mesh_proxy_subscribe)(const char* name, const uint64_t* mesh_hashes, uint32_t count, rg_mesh_proxy_fn fn,
                                    void* user);
  /* The proxy's chunk table, every LOD (rg_mesh_chunk_info): fills up to max, returns the count (call with max 0 for
   * it), RG_E_ARG = not a live proxy. Any thread, any time. */
  int32_t (*mesh_proxy_chunks)(rg_handle proxy, rg_mesh_chunk_info* out, uint32_t max);
  /* Takes `flags` (RG_MCF_*) out of the render masks of the chunks in chunk_bits (bit = rg_mesh_chunk_info.chunk) of a
   * proxy your subscription was told about; 0 bits or 0 flags = back to the engine's own. Per subscription: the
   * proxy's masks = the engine's minus every subscription's flags on its chunks. Lands at the proxy's next
   * collection (the next frame); kept until changed or the proxy dies. RG_MCF_OUT_OF_BVH: the whole proxy out of the
   * ray-traced scene while any subscription has it on any chunk (RG_E_UNAVAILABLE when that hook is not attached -
   * the render-mask flags still apply). Any thread. 0 = ok, RG_E_ARG (not a live proxy of yours), RG_E_FOREIGN. [hot] */
  int32_t (*mesh_proxy_hide)(rg_handle subscription, rg_handle proxy, uint64_t chunk_bits, uint32_t flags);
  /* The proxy NOW (rg_mesh_proxy_frame): its transform and whether / in which collections the engine took it into the
   * scene this frame - per frame, without drawing it. struct_size RG_MESH_PROXY_FRAME_V1 (or anything up to the current
   * size) is accepted: the fields it does not cover are left unwritten, so a client built before a field was appended
   * keeps working. 0 = ok, RG_E_ARG (not a live proxy, struct_size below RG_MESH_PROXY_FRAME_V1). Any thread. [hot] */
  int32_t (*mesh_proxy_frame)(rg_handle proxy, rg_mesh_proxy_frame* out);

  /* 2026-10-31: a client's own ASSETS in VRAM, and their lifetime by a GPU fence. The host keeps a fence on the
   * engine's direct queue, signalled at the start of every graph execution (the frame). Check struct_size before
   * calling any of these four.
   * buffer_create: a DEFAULT-heap buffer of `bytes` (flags RG_BUFFER_*), filled with `data` by a copy the host submits
   * on the direct queue at the start of a frame, before the graph - `data` is copied at the call (into an UPLOAD
   * staging buffer the host owns), the caller may free it at once; data NULL = no copy (contents undefined, ready at
   * once). Created in COMMON: no barriers are needed - the copy promotes it, the end of the host's list decays it, a
   * client's read promotes it again (the buffer rules). Copies are budgeted (64 MB a frame, at least one): a burst
   * spreads over frames. Any thread. Returns the ID3D12Resource* - the client's reference: give it back with retire,
   * never Release it; NULL = failed (logged).
   * buffer_ready: 1 = the data is on the GPU (the copy's fence passed) - bind it from now on, on any queue; 0 = not
   * yet; RG_E_ARG = not a live buffer_create buffer. Any thread. [hot]
   * retire: hands a resource (an ID3D12Pageable the client holds one reference to - a buffer_create buffer or one of
   * its own) to the host, which Releases it once the GPU finished the frame it was retired in and the next one (the
   * engine records a frame while the GPU runs the last). The reference is the host's from the call on. Any thread;
   * NULL is ignored.
   * vram_stats: the budget / usage and the host's buffers (rg_vram_stats; out->struct_size set by the caller). 0 = ok,
   * RG_E_ARG (struct_size too small). Any thread; DXGI is asked per call - not per draw. */
  void* (*buffer_create)(uint64_t bytes, uint32_t flags, const void* data);
  int32_t (*buffer_ready)(void* d3d12_resource);
  void (*retire)(void* d3d12_resource);
  int32_t (*vram_stats)(rg_vram_stats* out);

  /* 2026-10-31: a proxy chunk's MATERIAL as the proxy has it NOW - its chunk table entry's CRenderMaterial* (*material)
   * and CRenderMaterialParameters* (*params), either may be NULL. An appearance's material override swaps them in
   * place, so this follows what the engine draws, hidden chunks too. `chunk` / `lod` as rg_mesh_chunk_info has them.
   * Not AddRef'd: read them at once and guarded (the engine releases a swapped-out material between frames). 0 = ok,
   * RG_E_ARG (not a live proxy, no such chunk), RG_E_UNAVAILABLE. Any thread. Check struct_size. [hot] */
  int32_t (*mesh_proxy_material)(rg_handle proxy, uint32_t chunk, uint32_t lod, void** material, void** params);

  /* 2026-11-01: a client's HIT GROUP in the engine's collections (rg_rt_hit_group_desc). `name`: the group's export
   * name - "<mod>_<name>", ASCII letters, digits and '_', up to 40; the host appends the collection's tag. A handle,
   * RG_E_ARG, RG_E_FULL (8 in all), RG_E_TAKEN (the name), RG_E_LATE after registration. Register-time. Check
   * struct_size before calling any of the three.
   * rt_hit_group_identifier: the 32-byte shader identifier of the group, from the collection that holds the ENGINE
   * hit group whose identifier is `engine_identifier` (32 bytes - e.g. read off the engine's hit tables): what to write
   * into a record the engine filled with that identifier. Identifiers of a collection's exports are the same in every
   * pipeline that links it (the host counts a mismatch). 0 = *out written; RG_E_ARG; RG_E_UNAVAILABLE = no pipeline
   * linking such a collection was created yet (or the group is not in it). Any thread. [hot] */
  rg_handle (*rt_hit_group)(const char* name, const rg_rt_hit_group_desc* desc);
  int32_t (*rt_hit_group_identifier)(rg_handle group, const void* engine_identifier, void* out);
  void (*rt_hit_group_stats)(rg_handle group, rg_rt_hit_group_stats* out);

  /* 2026-11-01: every (engine identifier, ours) pair mapped for the group so far (rg_rt_hit_group_pair): fills up to
   * max, returns the count (max 0 = just the count); RG_E_ARG. Grows as the engine creates pipelines - a client that
   * hands the pairs to the GPU (to recognise the engine's records there) re-reads when the count changed. Any thread.
   * Check struct_size before calling any of the three below. */
  int32_t (*rt_hit_group_pairs)(rg_handle group, rg_rt_hit_group_pair* out, uint32_t max);
  /* The proxy's TLAS instance with the client's BLAS (rg_bvh_swap) from the engine's next instance update (every
   * frame), until called with NULL or the proxy dies; wins over RG_MCF_OUT_OF_BVH. BLAS, contribution, flags and mask
   * go into a desc together, never one call's BLAS with another's records. The client keeps the BLAS built, and the
   * records at the contribution valid, while the swap is on - a ray that hits the BLAS runs whatever is there - AND
   * after it: a swap ended (NULL, another BLAS, the proxy's death) is still in the TLAS of the frames already recorded,
   * so free a BLAS, and anything its records point at, only through mesh_proxy_bvh_retire. One swap per proxy: the
   * subscription that set it owns it until it ends it (its own calls replace it); another subscription's gets
   * RG_E_TAKEN. Any thread. 0 = ok, RG_E_ARG (not a live proxy of your subscription, struct_size too small),
   * RG_E_TAKEN, RG_E_UNAVAILABLE (the instance desc hook is not attached), RG_E_FOREIGN. [hot] */
  int32_t (*mesh_proxy_bvh_swap)(rg_handle subscription, rg_handle proxy, const rg_bvh_swap* swap);
  /* The proxy's instance desc as the engine last wrote it (rg_bvh_desc). The first call starts recording it (frame 0
   * until the next update). struct_size RG_BVH_DESC_V1 or larger is accepted and only the fields the caller's size holds
   * are written (an older client gets no `swapped`). 0 = ok, RG_E_ARG (not a live proxy, struct_size below
   * RG_BVH_DESC_V1), RG_E_UNAVAILABLE. Any thread. [hot] */
  int32_t (*mesh_proxy_bvh_desc)(rg_handle proxy, rg_bvh_desc* out);

  /* 2026-11-03: retire (as `retire` above: the reference is the host's from the call on) a resource a TLAS instance
   * may still carry - a BLAS whose mesh_proxy_bvh_swap ended, the buffers its hit records read. The engine rewrites
   * every instance desc each render frame; the host hands the resource to the fence retire once a full frame of descs
   * was written after the call (none of them carries a swap ended before it), so no TLAS built since or still on the
   * GPU references it. A buffer that is still some live swap's BLAS is held (and logged) until that swap ends - end the
   * swap first; the buffers a hit record reads the host cannot see, so their swap must end first too. While no desc is
   * written (ray tracing off) it waits. Any thread; NULL is ignored. Check struct_size. */
  void (*mesh_proxy_bvh_retire)(void* d3d12_resource);

  /* 2026-11-03: THIS client's own range of hit-table records (rg_hit_records) - the indices its records may live at,
   * handed out so two RT clients cannot pick the same ones (the region above the engine's own contributions is shared
   * by every client that shades its own geometry). One range per call, from the top of the tables downwards, kept for
   * the session; how a client lays its records out in it (one per geometry, a pair per pool slot, ...) is its own.
   * `capacity` the caller's own reading of the tables (see rg_hit_records). Any thread, any time (a call after the
   * device sees rg_hit_records.engine_high; a client asks once). 0 = ok, RG_E_ARG (count 0, bad out, a capacity other
   * than the first call's, a caller the host cannot name), RG_E_FULL (no room left). */
  int32_t (*rt_hit_records)(uint32_t count, uint32_t capacity, rg_hit_records* out);

  /* 2026-11-03: as mesh_proxy_subscribe, plus what the subscription NEEDS (RG_MPF_*) - the older call is this one with
   * flags 0. RG_MPF_NEEDS_BVH is what attaches the instance-desc hook: without it RG_MCF_OUT_OF_BVH hides apply to
   * nothing, mesh_proxy_bvh_swap / _desc answer RG_E_UNAVAILABLE and rg_hit_records.engine_high stays 0. Same returns
   * and rules as mesh_proxy_subscribe; an unknown flag bit is RG_E_ARG. Register-time. */
  rg_handle (*mesh_proxy_subscribe_flags)(const char* name, const uint64_t* mesh_hashes, uint32_t count,
                                          rg_mesh_proxy_fn fn, void* user, uint32_t flags);

  /* 2026-11-10: SCOPE an RT lease (lease_register with rtlibs) to its owners' raygen VARIANTS (rt_variant): it is
   * staged only at a DispatchRays that runs - hands out - a variant of one of its rtlibs, never at the engine's own
   * dispatches; and an engine RT library that DECLARES the register no longer refuses it (logged once a library). Why:
   * an unscoped RT lease is staged at every DispatchRays, so it needs a register no engine RT library declares - and in
   * 2.5 there is no such UAV register in space0 (u3 is a reflection hit collection's, u5 an RTXDI shadow library's).
   * The client asserts that no shader which can RUN inside its variants' dispatches reads that register (a hit group
   * of another payload in a collection the pipeline links never runs for the variant's rays, so it does not count).
   * Register-time: right after lease_register, before the engine creates its libraries. 0 = ok, RG_E_ARG (not an RT
   * lease, not the caller's), RG_E_LATE (registration closed). */
  int32_t (*lease_rt_scope)(rg_handle lease, uint32_t scoped);
  /* Register one callback on the caller's subscription with RG_MPF_INCLUDE_MORPH. Register-time.
   * Updates are opportunistic: no callback for a cached stream or a producer with an unverified copy scope.
   * The client owns its snapshot, including its lifetime and synchronization with subsequent GPU use. */
  int32_t (*mesh_proxy_stream_updates)(rg_handle sub, rg_mesh_stream_fn fn, void* user);

  /* flow_texture / flow_transition for a RenderFlow BUFFER (flow_register): the engine's named buffers - the clustered
   * lights' lists, culling results. The same context and lifetime rules. NULL / 0 also when the name is a texture, as
   * flow_texture is NULL for a buffer. *bytes (optional) = the resource's size; *gpuapi_id (optional) = the buffer's id:
   * its data starts at engine_buffer_va(id), or at the resource's own start where that answers 0 (an aliased buffer
   * is a placed resource of its own, with no address in the engine's table). The transition is the engine's TransitionBuffer +
   * FlushPendingBarriers. Check struct_size before calling either. [hot] */
  void* (*flow_buffer)(rg_handle res, uint32_t* gpuapi_id, uint64_t* bytes);
  uint32_t (*flow_buffer_transition)(rg_handle res, uint32_t d3d12_state);
} rg_host;

RG_HOST_EXPORT const rg_host* rg_host_get(uint32_t version);
typedef const rg_host* (*rg_host_get_fn)(uint32_t version);

/* The rendezvous: a process-wide queue (a named file mapping + a named mutex, both per process id) where clients that
 * load BEFORE the host leave their init; the host drains it in its Load. Laid out as plain C - the host and every
 * client must agree on it, so RG_RENDEZVOUS_VERSION changes with any layout change. */
typedef void (*rg_client_init_fn)(const rg_host* host, void* user);
#define RG_RENDEZVOUS_VERSION 1u
#define RG_RENDEZVOUS_MAX 32u
typedef struct rg_rendezvous {
  uint32_t version;  /* 0 = fresh (zero-filled by the system), then RG_RENDEZVOUS_VERSION */
  uint32_t count;    /* entries waiting in pending[] */
  uint32_t drained;  /* 1 = the host ran its Load - nothing waits after that */
  uint32_t pad;
  struct {
    rg_client_init_fn fn;
    void* user;
    uint32_t api_version;  /* the client's RG_HOST_API_VERSION */
    uint32_t pad;
  } pending[RG_RENDEZVOUS_MAX];
} rg_rendezvous;

#if defined(_WIN32)
/* The view and the handles live for the process (never closed). */
static inline rg_rendezvous* rg_rendezvous_open(HANDLE* lock) {
  wchar_t name[96];
  const DWORD pid = GetCurrentProcessId();
  HANDLE m;
  rg_rendezvous* r;
  swprintf(name, 96, L"Local\\REDGraph.rendezvous.%lu", (unsigned long)pid);
  m = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)sizeof(rg_rendezvous), name);
  if (!m) return NULL;
  r = (rg_rendezvous*)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(rg_rendezvous));
  swprintf(name, 96, L"Local\\REDGraph.rendezvous.lock.%lu", (unsigned long)pid);
  *lock = CreateMutexW(NULL, FALSE, name);
  if (!r || !*lock) return NULL;
  WaitForSingleObject(*lock, INFINITE);
  if (r->version == 0) r->version = RG_RENDEZVOUS_VERSION;
  if (r->version != RG_RENDEZVOUS_VERSION) {
    ReleaseMutex(*lock);
    return NULL;
  }
  return r; /* LOCKED - the caller releases *lock */
}
#endif

#if defined(_WIN32) && !defined(RG_HOST_BUILD)
/* The host's table, or NULL (not loaded, its Load not run yet, or older than this header). */
static inline const rg_host* rg_host_find(void) {
  HMODULE m = GetModuleHandleW(RG_HOST_MODULE);
  rg_host_get_fn get = m ? (rg_host_get_fn)(void*)GetProcAddress(m, RG_HOST_EXPORT_NAME) : NULL;
  return get ? get(RG_HOST_API_VERSION) : NULL;
}

/* For a client plugin, in its RED4ext Load: `init(host, user)` runs once the host is there - now (returns 1) or in
 * the host's Load (returns 0). Returns -1 when it cannot wait (no rendezvous, the queue full, or the host already
 * drained it and is not reachable - absent or older than this header): init never runs. */
static inline int rg_host_when_ready(rg_client_init_fn init, void* user) {
  HANDLE lock = NULL;
  rg_rendezvous* r = rg_rendezvous_open(&lock);
  const rg_host* h;
  int ret = -1;
  if (!r) {
    h = rg_host_find();
    if (!h) return -1;
    init(h, user);
    return 1;
  }
  h = rg_host_find();
  if (!h && !r->drained && r->count < RG_RENDEZVOUS_MAX) {
    r->pending[r->count].fn = init;
    r->pending[r->count].user = user;
    r->pending[r->count].api_version = RG_HOST_API_VERSION;
    r->count++;
    ret = 0;
  }
  ReleaseMutex(lock);
  if (h) {
    init(h, user);
    ret = 1;
  }
  return ret;
}
#endif

#ifdef __cplusplus
}
#endif
