# Agility SDK 1.621 / Shader Model 6.10 — what it buys this renderer

Analysis date: 2026-12-04. SDK: `AGILITY_SDK_VERSION 1.621.0` (`external/AgilitySDK`,
`D3D12_SDK_VERSION 621`, d3d12.h:1474). Toolchain: DXC `1.10.2611.19` (`external/dxc`).
Local surface audited: `src/shaders/` (65 entries in `shaders.cfg`, all pinned `-m 6_9`),
`src/D3D12RHI.cpp`, `src/Renderer.*`, `src/ComputeRasterRenderer.cpp`,
`external/nvrhi` (submodule), `external/SHARC` (1.8.0).

Purpose: decide which of the 1.621 / SM 6.10 features this renderer should adopt, which
hacks they would let us delete, and which ones are traps. Everything marked *verified* was
compiled or read out of the shipped headers on this machine; everything else is from the
release notes and the DirectX-Specs / hlsl-specs proposals.

## 0. TL;DR

| Feature | Where it would land | Value here | Effort | Verdict |
|---|---|---|---|---|
| **UAV of depth** | `Renderer::DEPTH_FORMAT` → `D32S8`, `ClusterComputeRaster.hlsl` | Deletes the stamp-replay pass, its buffer and its indirect draw — the workaround exists *because* D24S8 cannot be a UAV (the code says so) | M: depth format change, nvrhi patch, compute-side depth test | **Do it**, behind the capability query |
| **Variable groupshared memory** | `PathTracer.hlsl` candidate pool | The 16×16×4 pool this pass would want is 40 KB — blocked by the 32 KB limit today | S: `[GroupSharedLimit]`, `-m 6_10`, one cap check | **Trial**, measure occupancy |
| **TriangleObjectPositions** | Path tracer hit shading / RayQuery | Saves two buffer loads per hit, but requires `ALLOW_DATA_ACCESS` on every BLAS we trace | M–L | **Skip** — we keep the vertex/index buffers anyway |
| **GetGroupWaveIndex/Count** | nothing today | No `SV_GroupIndex / WaveGetLaneCount()` hack exists to replace; our groups are 1–2 waves | XS | **Skip** |
| **Device-wide default PSDB** | startup PSO creation (~236 shaders, init 3.0 s measured) | Could cut shader-compilation time, but needs a PSDB toolchain + app identity; nvrhi has no PSDB path | L | **Later** |
| **LinAlg Matrix** | SHARC's MLP | The MLP is NVIDIA SDK code (`external/SHARC`), not ours; helps only on matrix-unit hardware | L | **Skip** |
| **Clusters / `ALLOW_CLUSTERS` / `ClusterID`** | cluster RT path | Preview-only; retail support expected ~2027 per the release blog | — | **Wait** |
| **DebugBreak (PSO/state-object flag)** | shader debugging | QoI, no runtime win | XS | Optional |
| **DXC 1.10.2611** | `build_shaders` | Already in tree and already accepts SM 6.10 (verified) | done | keep |

The single actionable item is §2. The rest of this document says why each other row is a
no, so the next person does not re-run the analysis.

## 1. What actually shipped, and the driver floor

SM 6.10 is **retail** in 1.621 (no preview opt-in, no experimental shader model list):

- LinAlg Matrix (GA), `DebugBreak`, `TriangleObjectPositions`, `ClusterID`,
  `ALLOW_CLUSTERS` ray flag, `GetGroupWaveIndex` / `GetGroupWaveCount`,
  variable groupshared memory, UAVs of depth, device-wide default explicit PSDB.
- Clustered geometry as a *ray tracing* feature is still preview and is called out in the
  blog as expected in release form "in 2027". `ClusterID` and the cluster ray flags are
  therefore inert for us (§8).
- WARP 1.0.23 is now redistributable — not used here.

Toolchain reality (verified on this machine, not assumed):

```
dxc -T cs_6_10  GetGroupWaveIndex() + GetGroupWaveCount() + [GroupSharedLimit(65536)]
                + groupshared uint[12288] (48 KB)      -> exit 0
dxc -T lib_6_10 TriangleObjectPositions() in closesthit,
                RayQuery::CommittedTriangleObjectPositions() -> exit 0
```

So the compiler is ready; the gating question is the *driver*.

**The floor.** Our build pins the shader model per entry in `src/shaders/shaders.cfg`
(65 entries, every one `-m 6_9`) and the cfg value overrides any global setting. A shader
compiled `*_6_10` will not create a pipeline on a device whose
`D3D12_FEATURE_SHADER_MODEL` reports 6.9, so raising the pin raises the minimum driver for
the whole app. The device already reports 6.10 on this machine through nvrhi
(`external/nvrhi/src/d3d12/d3d12-device.cpp:494` queries `D3D_SHADER_MODEL_6_10` for the
position-fetch path), but that is one machine.

Recommendation: raise the pin **only for the entries that use a 6.10 feature** (§2, §3),
leave the rest at 6_9, and assert/gate the 6.10 ones on
`CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL)` with the 6_9 variant kept as the
fallback. A blanket re-pin is a one-line change with a much worse compatibility story.

nvrhi already contains the query (`external/nvrhi/src/d3d12/d3d12-device.cpp:494` checks for
`D3D_SHADER_MODEL_6_10`), but it runs only behind `NVRHI_D3D12_WITH_DXRCLUSTER`, so the
renderer's own device-init path still has to ask and log the answer before any 6.10
pipeline is created.

## 2. UAV of depth — the feature that deletes a workaround we wrote

### 2.1 What the code says today

`src/Renderer.h:191`:

```cpp
static constexpr nvrhi::Format DEPTH_FORMAT = nvrhi::Format::D24S8;
```

`src/shaders/ClusterComputeRaster.hlsl` (header comment):

> The stamps are replayed by `StampRaster.hlsl` as one-pixel points through the hardware
> depth test. That split is what keeps depth and stencil authoritative without a
> depth-format change: **D24S8 cannot be a UAV**, so a compute pass cannot write it, and
> the depth buffer also carries the base pass' stencil coverage mask.

`src/shaders/StampRaster.hlsl`:

> ... hands those samples to the hardware as one-pixel points, so the depth test, the
> depth write and the stencil replace stay the rasteriser's own.

So we have a three-part structure that exists only because of the format:

1. `ClusterComputeRaster.hlsl` — computes coverage and interpolated depth, appends
   `uint4(x, y, asfloat(z), id)` stamps (`InterlockedAdd` on a counter, 1 M-element buffer).
2. A host-side indirect argument write (`ComputeRasterRenderer.cpp:136-148`).
3. `StampRaster.hlsl` — draws one point per stamp through the hardware depth test, VS reads
   the stamp, PS returns the id.

1.621 supports UAVs on `D32_FLOAT`, `D16_UNORM` and `D32_FLOAT_S8X24_UINT` (depth and
stencil planes independently; `D24_UNORM_S8_UINT` is the one format that stays
UAV-ineligible, MSAA stays ineligible). The capability query is in the shipped header
(verified): `D3D12_FEATURE_UAV_OF_DEPTH_STENCIL = 81` and
`D3D12_FEATURE_DATA_UAV_OF_DEPTH_STENCIL { UAVOfDepthStencilSupported; D32S8Interleaved; }`
(d3d12.h:2787, :42930).

### 2.2 What would change

- `DEPTH_FORMAT` → `nvrhi::Format::D32S8` (nvrhi already has the enum, `nvrhi.h:219`).
  Resource created with `ALLOW_UNORDERED_ACCESS | ALLOW_DEPTH_STENCIL`.
- `ClusterComputeRaster.hlsl` writes `RWTexture2D<float>` (depth plane) and the stencil
  plane (`X32_TYPELESS_G8X24_UINT`) directly — the coverage mask the base pass writes is
  identical information, so parity is preserved rather than lost.
- **Delete**: `StampRaster.hlsl`, `StampRaster.sr`, the stamp buffer, the args buffer and
  its indirect draw, `ShaderID::STAMPRASTER_*`, and the replay stage in
  `ComputeRasterRenderer`.

### 2.3 What it does *not* give us (read this before estimating)

The replay exists for **two** reasons, and the second survives the format change:

1. the format barrier (removed by 1.621), and
2. the hardware depth test resolves competing stamps in any order — the shader comment
   says so explicitly ("Two stamps can name the same pixel ... the depth test resolves them
   in either order, which is why the compute pass needs no ordering of its own").

Write-through UAV has no depth test. The compute raster would need its own
read-compare-write per sample (`InterlockedMin` on the depth-as-uint, then the id write
ordered after the winning depth value — the classic Hi-Z / visibility-buffer ordering
problem), or the pass keeps its current append and only trades the replay for a resolve.
That is real code, not a format flip, and the win must be measured.

**Format cost.** D32S8 is 8 bytes/texel against D24S8's 4. At 1440p that is +3.7 MB for
the depth target and the same on every copy. There is already one consumer that copies it:
`RTXDIRenderer.cpp:1240` ("Previous-frame depth history (copy of depth buffer: same
format, D24S8)") — that buffer, and anything that linearises/reconstructs from depth, must
be re-checked. The spec keeps driver depth compression across UAV transitions, but that is
a should, not a guarantee; it belongs in the measurement, not the estimate.

**nvrhi blocks it today.** `external/nvrhi/src/d3d12/d3d12-texture.cpp:1088` asserts
`!formatInfo.hasDepth && !formatInfo.hasStencil` before creating a UAV, and nothing in
nvrhi plumbs a depth-format UAV view. So this is SDK change + nvrhi change + shader change
+ host change. That is why the effort is M and not S.

### 2.4 Is it even a win?

The pass' own measurement (`ClusterComputeRaster.hlsl` comment):

> Measured, and the reason it is off by default: routing 78 % of a scene's clusters here
> (animals, 8 px threshold) leaves the image one pixel short of identical but costs +15 %
> GPU time (+5.7 % at 2 px, a wash on Bistro).

15 % is compute raster + replay. The replay is a full-viewport-sized point raster with an
indirect draw and a barrier; removing it is the cheapest part of the 15 % to remove, but
the dispatch, the per-sample append and the barrier stay. Expect the feature to move from
"net negative" toward "neutral", not to "free". The reason to do it anyway is that the
split is currently load-bearing for the *design* (it is the only path that shades
sub-pixel geometry without helper lanes) and the workaround is the reason that path cannot
be taken seriously. Decide with the gate below, not with the estimate.

### 2.5 Verification gate

The repo already has the right gate: the phase is gated on the software path producing
bit-identical depth to the mesh path (`ClusterVis.hlsl` header, "the depth this path writes
is bit-identical to the raster path's — which is what the phase's gate checks"). Keep that
gate, and add:

- `--rhidebug --rhidebug-gpu`, 10 s on Bistro with the compute raster forced on: zero
  depth/stencil mismatch pixels, zero layer messages.
- `--compute-raster-pixels` sweep 1/2/8 on animals, GPU time captured with the existing
  hitch/GPU-timer path, comparing against today's stamps path.

## 3. Variable groupshared memory

The shipped API (verified in the header): `D3D12_FEATURE_VARIABLE_GROUPSHARED_LIMITS = 72`
with `D3D12_FEATURE_DATA_VARIABLE_GROUPSHARED_LIMITS { MaxGroupSharedMemoryPerGroupCS;
MaxGroupSharedMemoryPerGroupAS; MaxGroupSharedMemoryPerGroupMS; }` (d3d12.h:2780, :42923).
Shader side: `[GroupSharedLimit(bytes)]` on the entry point, which declares the ceiling the
shader is allowed to use; without it the 32 KB / 28 KB limits still apply.

Current static usage in this tree — nothing is near the limit:

| Shader | groupshared | Size |
|---|---|---|
| `PathTracer.hlsl` | `EmissiveCandidate[128]` | ≈5 120 B |
| `SPD.hlsl` | 4 × `float[16][16]` | 4 KB |
| `ExposureAdaptation.hlsl` | `float[256]` | 1 KB |
| `LuminanceHistogram.hlsl` | `uint[256]` | 1 KB |
| `ClusterVis.hlsl` / `ClusterOit.hlsl` | payload struct | 12 B / small |

The one pass where the limit is *imminent* is the path tracer's emissive candidate pool:
`8×8` tile × 2 candidates × ≈40 B = 5 KB. The pass' own comment complains about pool size
("76 248 candidates per bounce against 128 that one tile can look at"). A `16×16` tile × 4
candidates is 1 024 × 40 B = **40 960 B**, i.e. the first configuration that needs the new
attribute. A `16×16` × 2 pool (20 480 B) still fits today, so this is a two-step:
1. grow the tile with no SDK change and measure variance/time;
2. if the measurement still wants more candidates, add `-m 6_10` + `[GroupSharedLimit]`.

Caveat that belongs in front of the measurement: groupshared is per-CTA occupancy
budget. 40 KB per group on a 64 KB-per-SM budget halves the resident CTAs of an already
latency-bound path tracer. The attribute makes the larger pool *legal*, not *faster*.

Verified: the 48 KB + attribute probe above compiles with our DXC; the pipeline will only
be created on a device whose queried limit covers it.

## 4. TriangleObjectPositions — why we skip it

The intrinsic returns the three object-space vertices of the hit triangle from
any-hit/closest-hit, and `RayQuery::Candidate/CommittedTriangleObjectPositions()` from a ray
query (SM 6.10, tier requirements implied by the stage). It removes the "keep a copy of the
vertex data for the shader to look up" pattern.

Two reasons it is not a win here:

1. **It is not free at the BLAS.** The spec makes it legal only for BLAS built with
   `D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DATA_ACCESS`; otherwise the
   results are undefined. That flag is a build-time cost and a memory cost on *every* BLAS
   we trace — the opposite of the "remove a duplicate copy" motivation, because it moves
   the positions into the acceleration structure instead of removing them from memory.
   Nothing in `src/` sets the flag today (`grep ALLOW_DATA_ACCESS` → empty), and nvrhi's
   BLAS builder does not expose it.
2. **We need the buffers anyway.** The path tracer and the SHARC passes fetch vertex and
   index data for attributes, materials and shading; saving the two loads of the hit
   triangle leaves the buffers bound. `nvrhi::Feature::RayTracingPositionFetch` exists
   (nvrhi.h:3222) but is only set under `NVRHI_D3D12_WITH_DXRCLUSTER` and only consumed by
   the cluster path.

Revisit only if a future cluster-BLAS/PTLAS path drops the CPU-side vertex reads (see
`docs/nvrhi-dxr2-cluster-ptlas-gap-analysis.md`), where position fetch is required anyway.

## 5. GetGroupWaveIndex / GetGroupWaveCount — nothing to delete

The proposal's motivation is replacing the unsupported
`SV_GroupIndex / WaveGetLaneCount()` idiom. Grep says we never wrote it: the only
`WaveGetLaneCount` uses in the tree are inside FidelityFX's own headers. Our wave shapes:

- `ClusterVis` / `ClusterOit` AS: `kThreadsPerGroup = 32` → one wave, index 0 always.
- `ClusterComputeRaster`: 64 threads → 2 waves, but the loop is
  `triangleIndex += kThreadsPerCluster` — homogeneous work, nothing to specialise.
- `PathTracer`: `numthreads(8,8)` = 64 threads, and each thread walks the whole pool
  itself; splitting the walk across waves changes the estimator, it does not accelerate it.

Verdict: adopt the intrinsic the day a pass wants producer/consumer waves inside one
group (a bigger path-tracer tile with per-wave sub-pools is the plausible first one). Not
before.

## 6. Device-wide default PSDB — the startup win, and why it is not a quick one

Measured startup cost in this build: 236 shaders loaded from 95 DXIL files, init phase
3.022 s (`bin/output.txt`, Bistro run). PSO/state-object creation is the dominant part.

1.621 adds `ID3D12Device17::SetDefaultPrecompiledShaderCacheSession(session, flags)`
(verified: d3d12.h:43002, `D3D12_FEATURE_EXPLICIT_PSDBS = 79`). It sets one explicit PSDB
for the device instead of a PSDB subobject in every creation description; per-object
sessions still win; a miss does **not** fall back to another PSDB; `NONE` retains the
session for the object's lifetime, `CREATE_ONLY` releases it after creation.

Why this is not a small change for us:

- A PSDB is a database of **driver-compiled** objects produced by the Advanced Shader
  Delivery toolchain, keyed by application identity. We do not have that pipeline, and the
  repo has no application identity registration.
- nvrhi has no PSDB or shader-cache-session path at all (`grep PSDB|ShaderCacheSession`
  over `external/nvrhi/src/d3d12` → empty), so the API would have to be reached through a
  raw D3D12 device.
- The device-wide setter only saves repeating a subobject; it does not create the database.

Verdict: a legitimate project if startup time matters, but it is a shader-pipeline project,
not a 1.621 feature we can flip on.

## 7. LinAlg Matrix — the MLP is NVIDIA's, not ours

SM 6.10 LinAlg is now GA, with device-side support queries
(`D3D12_FEATURE_LINEAR_ALGEBRA_SUPPORT = 77`, matrix-operation support 78, operation
enumeration 80) and HLSL `linalg::` types.

Where a matrix API *could* matter here is SHARC's MLP. But the network lives in NVIDIA's
SDK (`external/SHARC/include/SharcCommon.h`, version 1.8.0) and its layout, precision and
training loops are theirs; rewriting them onto LinAlg means forking the vendor library and
re-validating convergence. NRD's networks are the same story from the other side — they are
inside the NRD SDK.

Verdict: skip. If SHARC ever shows up as a hotspot, the cheap experiment is to measure it
with the profiler (`bin/profiler_dump.html`) first.

## 8. Clustered geometry, `ALLOW_CLUSTERS`, `ClusterID` — preview only

The release blog is explicit: the preview clustered-geometry path needs the preview SM 6.10
compiler, and `ClusterID()` is "not currently useful on retail Agility SDKs" until
clustered geometry ships in release form, expected 2027.

Our own position is already documented (`docs/nvrhi-dxr2-cluster-ptlas-gap-analysis.md`,
`docs/cluster-lod-upstream-review-2026-11-23.md`: "Blocked (D3D12 SDK/SM) or out of
scope"). Nothing changes with 1.621: keep `NVRHI_D3D12_WITH_DXRCLUSTER` off and revisit
when the retail SDK carries CLAS/PTLAS.

## 9. DebugBreak — optional QoI

Shaders can carry `DebugBreak()` and the PSO/state-object decides whether it fires. Useful
with PIX/`DumpFile` capture for shader debugging; no runtime performance story. If we add
it, gate it behind a debug PSO variant so shipping pipelines never contain a live break.

## 10. Cleanups the upgrade exposes (not features)

- **`DEPRECATED_API` deny-list entry** (`src/D3D12RHI.cpp:160`). The Agility layer reports
  `[MISCELLANEOUS WARNING #989]` for `ID3D12Device::CheckFeatureSupport`; nvrhi has not
  moved to `ID3D12Device16::CheckFeatureSupport1` yet. The deny-list entry stays until it
  does — this is a nvrhi-upstream item, not something 1.621 fixes.
- **`DepthCopy.hlsl` looks orphaned.** The shader and `ShaderID::DEPTHCOPY_DEPTHCOPY_PSMAIN`
  exist, but no `.cpp` references the ID (grep over `src/*.cpp` → only `ShaderIDs.h` and
  `shaders.cfg`). Not part of this analysis; noted so it is not mistaken for a UAV-of-depth
  consumer.
- **`-m 6_9` in `shaders.cfg` wins over any global shader-model flag.** Any change here is
  per-entry, which is what we want (§1) but easy to get wrong.

## 11. Recommended order

| # | Step | Success criterion |
|---|---|---|
| 1 | Patch nvrhi to allow a UAV view on a `D32S8` texture (drop the `hasDepth` assert behind a capability check) | a debug-name'd `RWTexture2D<float>` on the new depth target survives `--rhidebug-gpu` |
| 2 | Switch `DEPTH_FORMAT` to `D32S8` with no behaviour change elsewhere | existing image is unchanged; the RTXDI history copy and any depth-linearisation consumer re-checked; GPU time within noise |
| 3 | Write depth + stencil from `ClusterComputeRaster` with an `InterlockedMin`-style test, drop the replay | bit-identical depth/stencil vs the mesh path on the existing gate; `StampRaster.*` and its buffers deleted |
| 4 | Measure the compute raster with the replay gone | animals at 8 px and 2 px: at or below today's timestamps-path GPU time |
| 5 | Path tracer: 16×16×2 pool (fits today), then `[GroupSharedLimit]` + 16×16×4 if variance still wants it | equal-sample noise at or below today, no occupancy regression in the profiler |

Steps 1–2 are useful on their own (the depth format is a prerequisite for anything compute
side). Step 5 is independent of 1–4 and can run in parallel.

## 12. Sources

- Release blog: <https://devblogs.microsoft.com/directx/agility-sdk-1-621-retail-and-shader-model-6-10/>
- UAVs of depth: `DirectX-Specs/d3d/D3D12UAVofDepthBuffer.md` (formats, interleaved layout,
  compression across UAV transitions, MSAA exclusion)
- Variable groupshared: `hlsl-specs/proposals/0049-variable-groupshared-memory.md`
- Group wave index: `hlsl-specs/proposals/0048-group-wave-index.md`
- Triangle object positions: `hlsl-specs/proposals/0041-triangle-object-positions.md`
  (`ALLOW_DATA_ACCESS` requirement, stage and tier rules)
- Device-wide default PSDB: `DirectX-Specs/d3d/DeviceDefaultPSDB.md` (selection order,
  lifetime flags, identity requirement)
- Local header: `external/AgilitySDK/build/native/include/d3d12.h` (feature enums 72/77/78/
  79/80/81, `D3D12_FEATURE_DATA_VARIABLE_GROUPSHARED_LIMITS`,
  `D3D12_FEATURE_DATA_UAV_OF_DEPTH_STENCIL`, `ID3D12Device17`)
- Local code: `src/Renderer.h`, `src/ComputeRasterRenderer.cpp`,
  `src/shaders/ClusterComputeRaster.hlsl`, `src/shaders/StampRaster.hlsl`,
  `src/shaders/PathTracer.hlsl`, `src/shaders/shaders.cfg`, `src/D3D12RHI.cpp`,
  `external/nvrhi/src/d3d12/d3d12-texture.cpp`, `external/SHARC/include/SharcCommon.h`
