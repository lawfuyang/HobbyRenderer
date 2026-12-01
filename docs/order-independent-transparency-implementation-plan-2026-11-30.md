# Order-Independent Transparency (OIT) — Implementation Plan

Status: Section 1 (Prerequisites) **and Phase 1 (WBOIT) are implemented and verified**. Prerequisites:
T0.1 (config switches), T0.2 (transparent cluster bucket), T0.3 (generated test scene); T0.2 gate passes
(`--cluster-no-culling` cut match, 192 instances / 576 clusters). Phase 1: the transparent bucket gathers
into weighted `accum` + `reveal` targets and a full-screen composite resolves them over HDR; verified with
`--rendergraph-strict-access --rhidebug [--rhidebug-gpu]` (clean), RenderDoc `verify` (0 problems), PIX
playback (exit 0) and per-pass timings (gather 0.44 ms, composite 0.05 ms). Note: the Phase-1 gather runs
on the existing forward instanced transparent draw rather than a cluster mesh shader, because the
full-interpolant cluster mesh shader (`ClusterBasePass.hlsl`) no longer exists; moving the gather onto the
cluster path rides with the instancing removal. Phase 2 (list-OIT) is **implemented and verified** too: the
transparent bucket gathers shaded fragments into a per-pixel linked list (per-pixel heads, a node pool and an
atomic allocator; the UAVs ride in the base-pass binding set with dummy fallbacks) via the forward instanced
draw, and a full-screen `OitResolve` sorts each pixel's list nearest-first and composites it over HDR with an
exact `(One, SrcAlpha)` blend. Verified with `--rendergraph-strict-access --rhidebug [--rhidebug-gpu]`
(0 errors), RenderDoc `verify` (0 problems; gather + `OIT Resolve`/`OitResolve_PSMain` present), PIX playback
(exit 0) and timings (gather 0.40 ms, resolve 0.08 ms). Like Phase 1, the gather stores shaded fragments on
the forward instanced path; the id-based deferred resolve that The-Forge uses awaits the cluster mesh-shader
gather. The rest of this document remains the plan; it is the follow-up to
`docs/order-independent-transparency-research-2026-11-30.md`.

References used throughout:

- `D:\Workspace\vk_order_independent_transparency` — the seven-algorithm OIT sample; the source of the
  per-technique shader logic (WBOIT weight/accumulate/combine, linked-list push, spinlock/interlock) and
  of the **test-scene layout** reproduced here.
- `D:\Workspace\The-Forge\Examples_3\Unit_Tests\src\15a_VisibilityBufferOIT` — the deferred, id-based
  per-pixel linked list resolved inside a visibility-buffer shade pass (the model for Phase 2).
- `D:\Workspace\rdc-tools` — offline `.rdc` analyser (`src\py\rdc_analysis.py`, `bin\replay_dump.exe`).
- `docs\pix-capture-debugging.md` — `pixtool.exe` recipes and the known issues on this machine.

---

## 0. Goal, scope, and the two phases in one picture

**Goal:** replace the current order-dependent, per-instance forward transparent blend with a
**Cluster-LOD-native, visibility-buffer-native** order-independent transparent stage, so the instanced
geometry path can be deleted entirely.

**Two phases, both shippable on their own:**

- **Phase 1 — Weighted, Blended OIT (WBOIT).** Keep forward-shading the transparent clusters (as today),
  but render into commutative `accum` + `revealage` targets and composite over the lit HDR. Constant
  memory, no atomics, no list. Approximate but robust. Ported from
  `vk_order_independent_transparency/shaders/oitWeighted.frag.glsl`.
- **Phase 2 — Deferred per-pixel linked-list OIT (exact).** The transparent cluster mesh-shader writes a
  per-pixel linked list of **geometry ids** (no colour); a resolve pass shades the ids, depth-culls,
  sorts and composites over the lit HDR. Modelled on The-Forge `15a` (its `TransparentNodeOIT`,
  gather shader, and `VisibilityBufferShade` resolve), adapted to store the id layout this renderer
  already uses.

Both phases are orthogonal to the opaque path and to the instancing removal, so the work can proceed
in parallel with that refactor.

```mermaid
flowchart TD
  D["Deferred lighting + Sky -> HDR"] --> G["Transparent cluster gather (mesh shader)"]
  G -->|Phase 1 WBOIT| A["accum += w*premul ; reveal *= 1-alpha"]
  G -->|Phase 2 List OIT| L["AtomicAdd node; store id; push per-pixel head"]
  A --> C1["OIT composite: accum/reveal over HDR"]
  L --> C2["OIT resolve: shade ids, depth-cull vs opaque, sort, blend over HDR"]
  C1 --> T["TAA/FSR3 -> Bloom -> HDR"]
  C2 --> T
```

---

## 1. Prerequisites (do once, before either phase)

### T0.1 — Configuration switches

Files: `src/Config.h`, `src/Config.cpp`, `src/Renderer.h`, `src/ImGuiLayer.cpp`.

Add a transparent-technique enum and CLI flag, default **`Forward`** until a phase passes its gates:

- `Config::m_TransparentTechnique { Forward, Wboit, ListOit }`, `--transparent <forward|wboit|list>`,
  ImGui combo in the render panel. Mirror into `Renderer::m_TransparentTechnique` (read by the pass).
- Add `--oit-layers <n>` (per-pixel cap, default 8) and `--oit-pool-mb <n>` (bounded node-pool size for
  Phase 2) so memory can be tuned without a rebuild.
- Follow the existing `SetFlag` / `ReadInt` / `ReadString` patterns in `Config.cpp` (see `--rhidebug`,
  `--cluster-*`), and register help lines in the banner (~`Config.cpp:120-190`).

Acceptance: `HobbyRenderer.exe --help`-style banner lists the new flags; unknown value is rejected with a
log line; `--transparent forward` reproduces the current image bit-for-bit.

### T0.2 — A transparent **cluster bucket** (parallel to instancing removal)

Files: `src/Scene.cpp` (bucketisation), `src/BasePassRenderer.cpp` (`BasePassResources`,
`RenderInstances`, `TransparentPassRenderer`).

Today `ALPHA_MODE_BLEND` instances are drawn by the plain per-instance VS path
(`BasePassRenderer.cpp` → `bDrawClusters = !bUseAlphaBlend`). To make transparency Cluster-LOD-native:

- Add a fourth cluster bucket (after opaque pass 1, opaque revived pass 2, masked): a transparent bucket
  with its own traversal buffers, its own job list, and its own `DispatchMesh` indirect — exactly how the
  masked bucket is added (`MaskedPassRenderer`). The traversal/LOD cuts are the same `ClusterTraversal`
  code; only the pixel-shader output differs (OIT state instead of the vis id).
- Keep the instanced forward draw selectable during the A/B (`--transparent forward`); Phase 3 deletes it.
- Include the transparent bucket in geometry streaming's residency/request path so its clusters are
  resident when drawn (verify with `--cluster-stream-stats-frame`).

Acceptance: with `--transparent forward` still drawing, a debug counter shows the transparent cluster
bucket traverses the expected cluster count (`--cluster-stats-frame` reading, one line per bucket).

### T0.3 — Test scene (generated)

A glTF replica of the sample's procedural sphere field has been generated:

```
bin/Scenes/OitTest/spheres.gltf     (256 spheres: 192 BLEND + 64 OPAQUE, unit sphere, 256 tris each)
```

Regenerate with:

```
python tools\gen_oit_test_scene.py --objects 256 --subdiv 8 --percent-transparent 75 ^
       --out bin\Scenes\OitTest\spheres.gltf
```

It mirrors `vk_order_independent_transparency/main.cpp::initScene` (GLOBAL_SCALE 8, GRID_SIZE 16,
fixed seed, `radius = 8*0.9/16 * (u*0.9 + 0.1)`, colour `rgb^2`), places spheres in `[-4,4)^3`, makes
the first `percentTransparent`% BLEND (alpha in `[0.15,0.85]`) and the rest OPAQUE, and gives each
sphere its own `baseColorFactor` material (no COLOR_0 dependency). The shared unit-sphere geometry means
the Cluster LOD builder sees many small instances of one shape — the intended stress for cluster + OIT.

A taller variant for stress (more overlap) can be made without code changes:

```
python tools\gen_oit_test_scene.py --objects 512 --subdiv 10 --percent-transparent 90 ^
       --out bin\Scenes\OitTest\spheres_dense.gltf
```

Acceptance: the scene loads and renders; with `--transparent forward` it shows the current sorted-blend
result; the OPAQUE spheres go through the vis-buffer path (verify via `--debug 1` / DrawID view).

---

## 2. Phase 1 — WBOIT (approximate, constant memory)

### T1.1 — Resources

Files: `src/BasePassRenderer.cpp` (`TransparentPassRenderer::Setup`), `src/RenderGraph.*`.

Declare in the transparent pass' `Setup` (so `--rendergraph-strict-access` sees the declarations):

- `g_RG_WBOITAccum` — `RGBA16F`, `isRenderTarget` + `isUAV` as needed; blend `ONE / ONE`.
- `g_RG_WBOITReveal` — `R16F`; blend `ZERO / ONE_MINUS_SRC_ALPHA`; cleared to `1.0`.

The gather writes both; the composite reads both and reads+writes `g_RG_HDRColor`. Declare exactly these
reads/writes or the strict-access assert will fire.

### T1.2 — Gather (cluster mesh shader)

Files: `src/shaders/` — reuse the cluster vertex expansion (`ClusterBasePass.hlsl` / `BasePassCommon.hlsli`)
and add the WBOIT PS, ported from `oitWeighted.frag.glsl`:

- `color = shading(IN); color.rgb *= color.a;` (premultiply).
- `distWeight = clamp(0.03 / (1e-5 + pow(z/200, 4)), 1e-2, 3e3)` (camera-space `z`); tune the constants for
  this renderer's unit scale.
- `alphaWeight = min(1, max(max(c.r,c.g),max(c.b,c.a))*40 + 0.01); alphaWeight *= alphaWeight;`
- `outAccum = color * (alphaWeight * distWeight);` (blend `ONE, ONE`)
- `outReveal = color.a;` (blend `ZERO, ONE_MINUS_SRC_ALPHA`)

Depth: `DepthRead` against the opaque depth (test occluded transparents, **no depth write**, reversed-Z).

### T1.3 — Composite

A full-screen pass (`Renderer::AddFullScreenPass` pattern) placed where `TransparentPassRenderer` runs
today (after Sky/Deferred): read `accum`/`reveal`, `c = accum.rgb / max(accum.a, 1e-5)`, blend over
`g_RG_HDRColor` with `SrcAlpha / InvSrcAlpha` consuming `reveal` (see `oitWeighted.frag.glsl` composite).

Keep the existing pow2 `g_RG_OpaqueColor` + SPD mips for refraction: the gather still forward-shades, so
refraction continues to sample the lit opaque colour exactly as `Forward_PSMain` does today.

### T1.4 — Gates

Correctness:

- Single-layer case matches the forward path (one transparent sphere over opaque): pixel diff ~0.
- Background coverage exact: `reveal == Π(1−α)`; a fully-transparent-only frame shows the HDR/sky behind.
- Temporal stability under camera motion (no popping), which is WBOIT's strength.

Validation:

```
.\build\Debug\HobbyRenderer.exe --scene bin\Scenes\OitTest\spheres.gltf --hide-ui ^
  --transparent wboit --rendergraph-strict-access --rhidebug --screenshot-frame 30
```
`--rhidebug` enables the D3D12 debug layer + nvrhi validation; a second run with `--rhidebug-gpu` adds
GPU-based validation (slow — use on a fixed pose only). Expect **0** D3D12 errors and **0** nvrhi
messages; strict-access must not assert.

Captures — see §5 for the full recipe; the WBOIT-specific checks are:

- RenderDoc: `deps` shows `g_RG_WBOITAccum`/`g_RG_WBOITReveal` written only by the gather and read only
  by the composite (no aliasing hazard); `draws` shows the gather as a `DispatchMesh` (not
  `DrawIndexedInstanced`); `markers` shows gather → composite in order.
- PIX: `save-resource …dds --marker=<composite>` for the composite input/output; `save-event-list
  --counters=gpu__*` to attribute cost to the gather vs composite markers.

### T1.5 — Remove the per-instance transparent draw for WBOIT

When T1.4 passes, make `--transparent wboit` stop issuing the instanced transparent `drawIndexedIndirect`.
(Phase 3 removes the code path entirely once Phase 2 is also proven.)

---

## 3. Phase 2 — Deferred linked-list OIT (exact)

### T2.1 — Resources and clear

Files: `src/BasePassRenderer.cpp` (transparent pass `Setup` + a new `OitClear`/resolve renderer),
`src/RenderGraph.*`.

- `g_RG_OITHead` — `R32_UINT`, one per pixel; sentinel = `0xFFFFFFFF`.
- `g_RG_OITNodes` — `StructuredBuffer<uint2>` (node = `{ id, next }`, 8 B), size = `--oit-pool-mb`.
- `g_RG_OITCounter` — 1×`uint` atomic allocator, cleared to 0.
- Clear pass (one cheap dispatch, like The-Forge `OitClear.frag.fsl`): write sentinel into every head,
  zero the counter. Declare all three as written by the clear, read/written by gather, read by resolve.

### T2.2 — Gather (cluster mesh shader writes ids)

Files: `src/shaders/` new `OitGather.hlsl` (or a `ClusterVis` variant), srrhi bindings in `BasePass.sr`.

Port of The-Forge `VisibilityBufferPassTransparentVoid.frag.fsl`, using this renderer's id layout:

```hlsl
uint nodeIdx;
g_OitCounter.InterlockedAdd(0, 1, nodeIdx);              // claim a node
if (nodeIdx < g_OitPoolCount) {
    uint prevHead;
    g_OitHead.InterlockedExchange(pixelIndex, nodeIdx, prevHead);   // push onto the pixel list
    g_OitNodes[nodeIdx] = uint2(PACK_VIS_ID(jobIndex, triangleIndex), prevHead);
}
// no colour output; depth reads the opaque depth (DepthRead), no depth write
```

The id is the same `(jobIndex, triangleIndex)` the visibility buffer already packs, so the resolve can
reuse the existing reconstruction (`VisibilityResolve.hlsl`). Additional requirements:

- **Overflow:** if `nodeIdx >= g_OitPoolCount`, tail-blend the excess (blend this fragment straight into
  HDR with the material's alpha) or write a WBOIT-style fallback sample for that pixel; bump an overflow
  counter to a readback so the gate can see it.
- **Depth:** `DepthRead` rejects transparent fragments behind the opaque surface at the raster stage
  (cheaper than The-Forge's manual test, same result for opaque occlusion).

### T2.3 — Resolve (shade ids, sort, blend over lit HDR)

Files: `src/VisibilityResolveRenderer.cpp` (extend) or a new `OitResolveRenderer`; `src/shaders/OitResolve.hlsl`.

Ported from The-Forge `VisibilityBufferShade.frag.fsl` (lines ~355-505), adapted:

1. Re-shade the opaque vis id (or sky if none) → `OutColor`, record opaque depth.
2. Walk `g_OitHead[pixel]` up to `--oit-layers`; for each node reconstruct the triangle (existing vis
   resolve reconstruction), shade the **transparent** material (port `Forward_PSMain` including refraction
   against `g_RG_OpaqueColor`), and keep it if in front of the opaque surface.
3. Insertion-sort the kept fragments by depth (`oitCompositeDefines.glsl::insertionSort`).
4. Blend front-to-back: `OutColor = lerp(OutColor, frag.color, frag.alpha)`;
   `transAlpha = saturate(transAlpha*(1-frag.alpha) + frag.alpha)`.
5. Write HDR. Optionally write a motion vector for the front-most transparent fragment (today's
   transparents write none).

Place the resolve after Sky/Deferred (same slot as the current transparent pass).

### T2.4 — Gates

Correctness (the exact path is now the reference):

- Exactness: a column of known-depth transparent quads must match a CPU back-to-front reference within
  rounding; the nearest layer must dominate.
- WBOIT error bound: A/B `--transparent wboit` vs `--transparent list` on `spheres.gltf`; report pixel
  diff (WBOIT should be close on low-opacity, diverge on dense high-opacity stacks).
- Order independence: list-OIT with a fully-sorted list equals the CPU order; tail-blend overflow is the
  only order-dependent residue (keep it small via a big-enough pool).
- Refraction: glass over opaque matches the forward path for a single layer.

Validation: same `--rendergraph-strict-access --rhidebug [--rhidebug-gpu]` runs, plus:

- `deps` on `g_RG_OITHead`/`g_RG_OITNodes`: exactly one writer (clear/gather) per phase, one reader
  (resolve); the atomic counter transition must be present (`verify` flags missing barriers).
- `verify` must report 0 problems; check for UAV→SRV transitions between gather and resolve.

---

## 4. Phase 3 — Delete the instanced transparent path

Files: `src/BasePassRenderer.cpp` (remove the `bDrawClusters == false` branch for `ALPHA_MODE_BLEND`,
`ShaderID::BASEPASS_FORWARD_PSMAIN_...`, the per-instance LOD override `Config::m_ForcedLOD` for
transparency), `src/Scene.cpp` (no per-instance transparent sort), `src/shaders/shaders.cfg` (drop the
`FORWARD_TRANSPARENT` entry if unused).

Gate: `--transparent list` (and `wboit`) render `spheres.gltf` with **no instanced draw** anywhere
(`draws` in RenderDoc shows zero `DrawIndexedInstanced` for transparency; the PIX event list shows the
transparent stages as `DispatchMesh`). This completes "100 % Cluster LOD, no instancing".

---

## 5. Capture & validation recipes (the correctness/performance loop)

Everything below assumes the repo root as cwd. Paths from `docs\pix-capture-debugging.md` and the
`rdc-tools` README.

### 5.0 Determinism for A/B and captures

Do **not** mix captures with `--screenshot-frame`, and do not measure frame time during a capture. Pin the
history for pixel diffs: `--no-taa --no-auto-exposure --disable-sampler-feedback`, and use a saved camera
pose (`--camera-spin` is not reproducible). Use `cmd /c "HobbyRenderer.exe ... > log 2>&1"` for headless
runs (a PowerShell `*>` redirect can return before the app renders).

### 5.1 D3D12 + Render Graph validation (in-process, no capture)

```
# debug layer + nvrhi validation
.\build\Debug\HobbyRenderer.exe --scene bin\Scenes\OitTest\spheres.gltf --hide-ui ^
  --transparent list --rendergraph-strict-access --rhidebug --screenshot-frame 30

# + GPU-assisted validation (slow; fixed pose only)
.\build\Debug\HobbyRenderer.exe --scene bin\Scenes\OitTest\spheres.gltf --hide-ui ^
  --transparent list --rendergraph-strict-access --rhidebug --rhidebug-gpu --screenshot-frame 30
```

Pass criteria: no `D3D12 ERROR`, no `NvrhiErrorCallback` message, no strict-access assert, no GBV hazard
report on the OIT UAVs/barriers. (Per the repo's history, validate in **Debug** — Release has known
driver-side crashes on this machine.)

### 5.2 RenderDoc (structure, hazards, draw types) via `rdc-tools`

Take a capture:

```
.\build\Debug\HobbyRenderer.exe --scene bin\Scenes\OitTest\spheres.gltf --hide-ui ^
  --transparent list --renderdoc-capture-frame 40
# -> bin\captures\spheres_frame40.rdc
```

Analyse with `rdc_analysis.py` (`$py` = your Python 3.8+ interpreter):

```
$py src\py\rdc_analysis.py verify   bin\captures\spheres_frame40.rdc      # 0 problems
$py src\py\rdc_analysis.py summary  bin\captures\spheres_frame40.rdc      # pass/draw shape
$py src\py\rdc_analysis.py markers  bin\captures\spheres_frame40.rdc      # gather -> resolve order
$py src\py\rdc_analysis.py draws    bin\captures\spheres_frame40.rdc      # DispatchMesh, not DrawIndexedInstanced
$py src\py\rdc_analysis.py deps     bin\captures\spheres_frame40.rdc      # who writes/reads head/node/accum
$py src\py\rdc_analysis.py resources bin\captures\spheres_frame40.rdc     # OIT buffer sizes/formats
$py src\py\rdc_analysis.py state    bin\captures\spheres_frame40.rdc <eid>  # depth/blend state at the gather
$py src\py\rdc_analysis.py cb       bin\captures\spheres_frame40.rdc <eid>  # per-frame constants
```

What each answers for OIT:

- `verify` + `deps` — the OIT buffers are transitioned UAV→SRV between gather and resolve; no
  read-before-write. This is the RenderDoc equivalent of the barrier check `--rhidebug` does live.
- `draws` — transparency is `DispatchMesh` (cluster), and (Phase 3) there is **no** `DrawIndexedInstanced`.
- `state` — the gather uses `DepthRead` (no write) and the expected blend state; the resolve writes HDR.
- `resources` — `g_RG_OITNodes` byte size matches `--oit-pool-mb`; head is `R32_UINT` at screen size.

### 5.3 PIX (counters, per-pass images, playback)

Take a capture:

```
.\build\Debug\HobbyRenderer.exe --scene bin\Scenes\OitTest\spheres.gltf --hide-ui ^
  --transparent list --pix-capture-frame 40
# -> bin\captures\spheres-frame40.wpix
```

`$PXT = 'C:\Program Files\Microsoft PIX\2611.19\pixtool.exe'` (newest install):

```
# 1. event list (expect: ... Deferred, Sky, Transparent gather, OIT resolve, TAA)
& $PXT --output=quiet open-capture bin\captures\spheres-frame40.wpix save-event-list bin\ev.csv

# 2. per-marker instruction/sector counters (A/B forward vs wboit vs list)
& $PXT --output=quiet open-capture bin\captures\spheres-frame40.wpix save-event-list bin\evc.csv ^
       --counters=gpu__* --counters=smsp__inst_executed.sum --counters=l1tex__t_sectors.sum

# 3. per-pass images (accum/reveal for WBOIT; head/node are buffers, not RTVs -> GUI only)
& $PXT --output=quiet open-capture bin\captures\spheres-frame40.wpix save-resource bin\oit_rt.dds --marker=OitResolve --rtv=0

# 4. replayability
& $PXT --output=verbose open-capture bin\captures\spheres-frame40.wpix perform-single-playback
```

Rules from `docs\pix-capture-debugging.md` that this plan relies on: never `--counters=*` (ask for
`gpu__*` + explicit `.sum`); textures as `.dds` (PNG only with `--depth`); `run-debug-layer` resets the
device here (validate with `--rhidebug` instead); markers with empty `Global ID` are selected by name;
PIX header names have a leading space (use `Import-Csv`, not Python's `csv`). Frame captures do not
include load-time work; use `--pix-capture-load` for BLAS/streaming questions.

### 5.4 Performance measurement

- Per-marker GPU time and instruction counts via the PIX counters bundle in §5.3; compare
  `--transparent forward` vs `wboit` vs `list` on the **same** pose and build.
- Engine-side: the ImGui GPU timers (`--hitch-log 0.001`, after warmup) for a quick median.
- Regression budget: the transparent stage's added cost should be attributable to the gather + resolve
  markers; if `smsp__inst_executed.sum` of the opaque markers moves, the change leaked into the base pass.

---

## 6. Task summary and acceptance matrix

| Task | Deliverable | Acceptance |
|---|---|---|
| T0.1 | `--transparent`, `--oit-layers`, `--oit-pool-mb` | `forward` bit-identical; flags in banner |
| T0.2 | transparent cluster bucket + streaming | bucket traverses expected clusters |
| T0.3 | `bin/Scenes/OitTest/spheres.gltf` | loads; opaque via vis path, blend via transparent |
| T1.1-3 | WBOIT resources/gather/composite | stable, background coverage exact |
| T1.4 | WBOIT gates | `--rhidebug`/`--rhidebug-gpu` clean; RenderDoc `deps`/`draws` clean |
| T2.1-3 | list clear/gather/resolve | exact vs CPU reference; sorted result |
| T2.4 | list gates | `verify` 0 problems; order-independent; WBOIT error bounded |
| T3 | instanced transparent path deleted | zero `DrawIndexedInstanced` for transparency |

Definition of done for the whole effort: `--transparent list` on `spheres.gltf` and on a real scene
(Bistro) with `--rendergraph-strict-access --rhidebug` reporting zero errors, RenderDoc `verify` zero
problems and `deps` clean on the OIT buffers, PIX playback exit 0, and frame time within an agreed budget
relative to the current forward transparent pass.

---

## 7. Risks carried into implementation

- **Atomic contention / overflow (Phase 2).** Bound the node pool + tail-blend; watch the overflow counter
  readback. Tune `--oit-layers` and `--oit-pool-mb` per scene.
- **WBOIT high-opacity error (Phase 1).** Accept for glass/hair/particles; escalate to Phase 2 or MBOIT if
  dense stacks are a target.
- **Refraction of transparents** stays single-layer (samples the pow2 opaque colour only) — unchanged from
  today; documented, not a regression.
- **TAA stability.** WBOIT is stable; list-OIT is stable when the list is fully sorted. Tail-blend can
  flicker — keep the pool large enough that overflow is rare, and gate with `--no-taa` first.
- **Strict-access asserts.** The OIT buffers must be declared with exactly their reads/writes; the first
  run under `--rendergraph-strict-access` will find any omission.
