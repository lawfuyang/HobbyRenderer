# RT geometry (BLAS / TLAS) memory, performance and streaming for large worlds

**Date:** 2026-11-25
**Scope:** how shipped games and renderers keep ray-tracing acceleration structures inside a VRAM budget on
large / open-world / high-polygon scenes, and what is actionable for this renderer.
**Hard constraint:** we ship DXR **1.0/1.1** (`D3D12_RAYTRACING_TIER_1_1`), Agility SDK 1.620.1, SM 6.9.
**No** cluster acceleration structures (CLAS), **no** partitioned TLAS (PTLAS), **no** indirect AS builds.
Every technique below is therefore tagged with whether it survives on DXR 1.1 or needs DXR 1.2.

Companion documents in this repo: `docs/clustered-geometry-study.md` (CLAS/PTLAS API study and the
`ClustersAndPTLASSupported: NO` measurement), `docs/cluster-lod-upstream-review-2026-11-23.md` §20–§21
(our own measured 69.2 B/triangle and the automatic RT-off budget gate).

---

## 0. TL;DR

1. **The BLAS is the cost, not the TLAS.** TLAS is instances × 64 B plus a build pass; BLAS is
   19–137 bytes per *triangle* depending on vendor and driver. At our measured 69.2 B/tri, 100 M triangles
   is 6.9 GB. Nothing else in the RT budget is in that league.
2. **Bytes per triangle is vendor- and driver-specific and you cannot optimise it directly.** Measured
   post-compaction spread on the same 1.75 M-triangle scene: **18.8 B/tri (RTX 5070) → 137.4 B/tri
   (Mesa radv)** — a 7× range for identical input. What you *can* control: compaction, vertex precision,
   `LOW_MEMORY`/build flags, and how many triangles you ask for.
3. **Compaction is the single cheapest win and we do not use it.** Typical result is **45–55 % of the
   original size**; it must be paired with pooled allocation (256 B alignment) or the 64 KB
   placed-resource alignment eats the saving on small meshes.
4. **Nobody streams a BLAS.** The unit of streaming in every modern renderer is *smaller than a BLAS*:
   a CLAS (DXR 1.2), a static mini-BLAS reused across instances (AMD tetrahedral cages), or an
   LOD/HLOD proxy selected per region. What they stream is *which BLAS the TLAS points at*, plus a
   bounded set of BLASes rebuilt on demand.
5. **The DXR 1.1-safe pattern is: separate near/far TLASes, far field = coarse HLOD proxies, per-instance
   LOD swap in the TLAS, hard instance culling, and "always keep the coarsest LOD resident".** This is
   exactly what *The Matrix Awakens* shipped (1.5 M loaded instances → ~100 K in the TLAS, near 150 m /
   far 1 km).
6. **Budget by triangles, not by BLAS count.** GPU build cost is linear in triangles; a BLAS-count budget
   is unpredictable because a mesh can be 3 KB or 300 MB.
7. **Degrade detail, never disappear.** RTX Mega Geometry 2.0's stated design rule is that when the
   geometry budget is exceeded the scene settles at a lower LOD instead of thrashing geometry in and out.
8. **Culling is where the instance budget is won.** UE5 targets ≤100 K TLAS instances for 30 FPS on
   console; cull on distance *and* projected solid angle, and cull at *group* granularity (a modular
   building must not lose one wall).
9. **Animated geometry is the killer, not static geometry.** Per-instance animated BLASes reach hundreds
   of MB (UE5) and 80 GB in AMD's worst-case foliage scene. On DXR 1.1 the only structural answers are
   shared static BLAS + ray-space deformation (tetrahedral cages) or aggressive RT-only LOD.
10. **DXR 1.2 (CLAS + PTLAS) is a 27 % static / 96 % animated memory reduction and a 254× build-time
    reduction in Microsoft's own sample** — but it is a preview feature, and our GPU reports
    `ClustersAndPTLASSupported: NO`. Plan around it, do not plan on it.

---

## 1. Measured ground truth

### 1.1 Bytes per triangle (post-compaction)

Arseny Kapoulkine, *Measuring acceleration structures* (2025-03-31). Same scene
(Amazon Lumberyard Bistro, NVIDIA instanced variant, **1.754 M triangles**, fp16 positions,
one BLAS per mesh, `PREFER_FAST_TRACE`, **compacted**):

| GPU | BLAS size | Bytes/triangle |
|---|---|---|
| AMD RDNA2 iGPU (7950X) | 100 MB | 57.0 |
| AMD RX 7900 GRE (RDNA3) | 100 MB | 57.0 |
| AMD RX 9070 (RDNA4) | 84 MB | 47.9 |
| NVIDIA RTX 2080 | 46 MB | 26.5 |
| NVIDIA RTX 4090 | 45 MB | 25.7 |
| NVIDIA RTX 5070 | 33 MB | 18.8 |
| Intel Arc B580 | 79 MB | 45.0 |
| Apple M4 | 93 MB | 53.0 |
| AMD 7900 GRE, **Mesa radv** | 241 MB | **137.4** |

Same GPU, different driver: AMDVLK 2024.Q3 = 88.4 B/tri → 2025.Q1 = 57.0 B/tri. **A driver update moved
it 1.5×.** Reference points from the same article:

* flat fp16 triangle list for that scene = 18 B/tri; indexed = ~20–30 MB total;
* so a BLAS is **1.5×–7× the size of the geometry it indexes**;
* theoretical fp32 model (4-way BVH, 1/3 as many boxes as leaves) = ~81 B/tri; fp16 = ~47 B/tri.

**Our 69.2 B/tri is therefore an unremarkable, pre-compaction, fp32 figure** — right in the middle of the
range, and it is what `PREFER_FAST_TRACE` without `ALLOW_COMPACTION` produces on an RTX 3080.

Also from the same article: `LOW_MEMORY` lowers size further on some drivers at a traversal cost;
**fp16 vertex input enables fp16 box nodes** on RDNA2/3 (those cannot represent coordinates past ±64 K,
so fp32 input forces fp32 boxes). Vertex precision is a real memory lever, not just bandwidth.

### 1.2 Build cost

Tellusim, *Ray Tracing Performance Comparison* (2021-09-24). One 490 K-triangle model, ×81 instances,
BLAS built once for the shared mesh:

| GPU | BLAS (uncompacted → compacted) | BLAS build (fast flag → full) |
|---|---|---|
| RTX 3080 | 33 MB → 15 MB | 7 ms → 18 ms |
| RTX 2080 Ti | 33 MB → 15 MB | 7 ms → 18 ms |
| RX 6700 XT | 76 MB → 65 MB | 15 ms → **>500 ms** |
| Apple M1 | 82 MB | 100 ms |

Derived, and the number to internalise for streaming budgets:

* 490 K triangles in 7 ms (fast build) ≈ **70 K triangles/ms** ≈ 4.8 GB/s of BLAS output at 69 B/tri.
* 490 K triangles in 18 ms (full build) ≈ **27 K triangles/ms** ≈ 1.9 GB/s.
* AMD full build at >500 ms for the same mesh ≈ **<1 K triangles/ms** — i.e. on some drivers you must
  never full-build at runtime.

**Practical consequence:** a 2 ms per-frame build budget buys roughly **50–140 K triangles** on an NVIDIA
class GPU, and far less on AMD. Streaming a 60 M-triangle world in at that rate takes minutes. That is the
whole argument for proxies and reuse.

Other build-cost data points:

* CLAS/PTLAS sample: traditional per-frame animated BLAS rebuild **788 ms** → clustered **3.11 ms**
  (254×). Same scene, same GPU.
* UE5 *Matrix Awakens*: batching console BLAS builds (one barrier for many builds instead of one each)
  cut average acceleration-structure update time by **~1/3**.
* UE5 TLAS: **~2 ms** for 100 K instances, reduced to **~0.3 ms** of frame impact by starting early and
  overlapping with async compute.
* PTLAS domino sample: full TLAS rebuild 2.88 ms → localized-write PTLAS **0.79 ms** with 4,702 writes.

### 1.3 TLAS cost

* Instance record = 64 B; 100 K instances = 6.4 MB of instance data plus the built structure.
  **TLAS memory is noise next to BLAS memory** unless you have millions of instances.
* Cyberpunk 2077's main TLAS was reported at **~18 MB** for the Night City scene — and thousands of BLASes
  behind it.
* Intel's guidance (`Real-Time Ray Tracing in Games`): **do not make the TLAS updateable; budget a full
  rebuild every frame.** Drivers do "re-braiding" (hoisting BLAS portions into the TLAS), which conflicts
  with updates and silently wastes memory and performance. Use `PREFER_FAST_TRACE` for the TLAS.
  We already rebuild every frame — that is the recommended configuration, not a defect.

### 1.4 What DXR 1.2 changes (for context, not for us)

Microsoft, `[PREVIEW] Raytracing: Clustered Geometry, Partitioned TLAS, Indirect AS Builds`
(Agility SDK 1.722-preview, Oct 2026). Sample scene, AMD RX 9070, with Microsoft's own caveat that
"**DO NOT ASSUME GAMES WILL SEE THIS MAGNITUDE OF WINS**":

| Metric | Traditional BLAS rebuild | Clustered geometry | Change |
|---|---|---|---|
| Frame rate | 1.2 FPS | 79 FPS | 66× |
| Per-frame AS build | 788 ms | 3.11 ms | 254× less |
| Static AS memory | 723 MiB | 527 MiB | −27 % |
| Animated AS memory | 6,794 MiB | 244 MiB | −96.4 % |
| Total AS memory incl. TLAS | 7,519 MiB | 774 MiB | **−89.7 %** |
| Build scratch (static / animated) | 1.83 / 8.25 MiB | 526 / 179 MiB | *higher* |

Feature shape: CLAS ≤ **256 triangles / 256 vertices**, assembled into a cluster BLAS from a GPU array of
CLAS addresses; **cluster templates** replace refits for deforming meshes (topology precomputed, positions
supplied at instantiation); `COMPRESSED1` position encoding (shared anchor + power-of-two scale per
cluster). PTLAS is a functional superset of TLAS: persistent instance records assigned to spatially coherent
partitions, `WRITE_INSTANCE` / `UPDATE_INSTANCE` (BLAS address + hit group only) / `TRANSLATE_PARTITION`
(origin-relative large-world coordinates), a "global partition" for frequently moving instances, and
**unchanged partitions retain their built structure across frames**.

Gating: `D3D12_FEATURE_D3D12_OPTIONS_RAYTRACING2` via `CheckFeatureSupport1`, `ClustersAndPTLASSupported`,
**SM 6.10**, experimental feature enable + Windows Developer Mode, preview runtime only (cannot ship
retail). Advertised support: all NVIDIA RTX, AMD RX 9000 series, Intel Arc B / Core Ultra 200V+,
Snapdragon X2 planned 2027. **No new hardware capability is required** — it is driver work — but support on
older RT GPUs is "TBD" and our 3080 sample run reported `NO`.

Note also the theme: **the win is not the BVH format, it is the update granularity.** CLAS makes the
rebuild unit small and reusable; PTLAS makes the update unit small and sparse. Any DXR 1.1 design that
wants the same win has to manufacture the same property by hand.

---

## 2. Why "stream a BLAS" is not a thing on DXR 1.1

A D3D12 BLAS is one opaque, driver-formatted, monolithic resource:

* its internal layout is implementation-defined and non-portable;
* it cannot be partially resident, partially built, aliased, or filled in lazily;
* the only whole-structure operations are build, update/refit, compaction copy, and copy;
* any triangle range it references (vertex/index buffers) must stay resident for the structure's whole
  lifetime, because hit shaders read those buffers and the driver baked addresses into nodes.

Therefore the three legal operations for a geometry whose BLAS does not fit are:

1. **Rebuild it every time it becomes needed** (cost = §1.2 build throughput; not affordable at scale);
2. **Keep a smaller substitute resident** (LOD/HLOD/proxy/cage — a different BLAS, not a partial one);
3. **Do not have it** (cull it out of the TLAS, or turn RT off).

Everything in section 3 is a way of manufacturing options 2 and 3 cheaply. The DXR 1.2 features are
option 2 at cluster granularity with a persistent scene structure on top.

---

## 3. Technique catalogue, with DXR 1.1 feasibility

Legend: **✅ ships on DXR 1.1** · **⚠️ partial / emulate** · **❌ needs DXR 1.2**

### A. Reduce bytes per triangle

| Technique | Notes | 1.1 |
|---|---|---|
| **Compaction** (`ALLOW_COMPACTION` + post-build compacted-size query + `COPY_MODE_COMPACT`) | 45–55 % typical. Query is a GPU-side write; destination must be a heap with readback *properties* (`GetCustomHeapProperties`) or validation rejects it; size arrives after a fence, so keep rendering with the uncompacted BLAS until the copy lands. | ✅ |
| **Pool allocators** | BLAS alignment is 256 B but placed resources need 64 KB; per-BLAS committed resources destroy compaction's benefit. Allocate 64 MB pages and suballocate (TLSF / `CreateVirtualBlock`). | ✅ (nvrhi `isVirtual` placed path exists) |
| **Narrow vertex precision** | fp16/quantized positions can enable fp16 box nodes (RDNA2/3 need ±64 K object-space range). NVIDIA gains less. Measure per vendor. | ✅ |
| **Split over-loose BLASes, merge over-overlapping ones** | NVIDIA: split when an instance's world AABB has lots of empty space; merge when instance AABBs overlap (a ray crossing that region pays every instance). Intel: prefer **multiple geometries in one large BLAS** — up to 2× on flattened DXR content, at a memory/rebuild cost. | ✅ |
| **Opaque instance/geometry flags** | `ForceOpaque` / no any-hit → uninterrupted hardware search. Split fully opaque parts out of alpha-tested geometry. Do **not** use `NO_DUPLICATE_ANYHIT_SHADER` (Intel: severe builder constraint, double-digit loss; it can disable spatial splits). | ✅ |
| **Index-buffer quality** | Indexed, vertex-cache-optimised, quad-friendly (keep UV/normal seams; do not weld by position only). Intel: quad formation only happens on indexed geometry, inside 16-triangle blocks. | ✅ |
| **`PREFER_FAST_BUILD` / `LOW_MEMORY`** | Smaller or faster at a traversal cost; vendor-specific. Correct answer requires per-scene measurement. | ✅ |

### B. Reduce the triangle count that needs a BLAS at all

| Technique | Notes | 1.1 |
|---|---|---|
| **RT-only LOD selection** | Match the raster LOD near the camera; use much coarser LODs for everything else. NVIDIA warns that mismatched raster/RT LODs cause self-intersection artifacts (surface shadowing itself) — fix with back-face culling, not with finer geometry. | ✅ |
| **Far field = HLOD/merged proxies** | *The Matrix Awakens*: 150 m near field at full LOD, ~1 km far field from merged HLOD proxy meshes. One HLOD instance replaces whole buildings. Result: ~1.5 M → ~150 K instances, near-indistinguishable up close. | ✅ |
| **Instance instead of duplicate** | One BLAS per unique mesh, transforms are TLAS instances. Exception: when AABBs overlap heavily, replicating and merging into one multi-geometry BLAS can beat instancing despite more memory. | ✅ |
| **Drop the skydome** | Never in the TLAS; its AABB overlaps everything. Use the miss shader. (Same for any "everything" geometry.) | ✅ |
| **OMM for alpha-tested foliage** | We already build OMMs when the tier allows; this is the correct substitute for "more triangles so the cutout is accurate". | ✅ (tier 1.2 / NVAPI) |
| **Procedural AABB proxies** | Intel: many tight non-overlapping AABBs beat few loose ones; never traverse a custom structure inside an intersection shader. | ✅ |
| **Shared static mini-BLAS + ray-space deformation** ("tetrahedral cages", AMD GPUOpen 2026-09-17) | Dense mesh + its BVH stay **static and shared across all instances**; only a coarse tetrahedral cage deforms; rays are inverse-warped into the static frame per cage cell. 25 K independently animated plants, ~2.8 G tris at max LOD, ~500 M traced tris/frame: **BVH 80 GB → 1.7 GB (47×), per-frame BVH update >300 ms → 3.3 ms (90×)**, 60+ FPS at 1080p on RX 9070 XT. Costs: you lose per-vertex animation control; ray-transform overhead; needs authoring/tooling. (The GPUOpen post frames it against DXR 1.2; the core idea — static shared BLAS + per-instance transform/ray warp — is expressible on 1.1 as instances or procedural AABBs.) | ⚠️ |
| **Cluster LOD as the RT cut** | Our cluster DAG already produces arbitrarily coarse cuts. Building coarse BLASes from the coarsest resident clusters is the DXR 1.1 substitute for "cluster BLAS assembled from CLAS". | ✅ |

### C. Reduce what is resident

| Technique | Notes | 1.1 |
|---|---|---|
| **Two-tier residency: near TLAS + far TLAS** | *Matrix Awakens* evaluated three options: (1) instance-mask bit in one TLAS — **rejected**, the builder interleaves both representations in the same nodes and masking only applies after instance fetch, so traversal cost rises; (2) large positional offset to force spatial separation — shipped under time pressure; (3) **independent TLASes per field — best**. Also lets the far TLAS rebuild at lower frequency or once at load. | ✅ |
| **Two-stage tracing between fields** | Trace near; on miss, spawn a far ray with a **negative origin offset** (pull back into the overlap region) to avoid starting inside geometry and to hide seams. | ✅ |
| **Coarsest-LOD always resident** | Upstream `vk_lod_clusters` keeps `m_clasLowDetailBuffer` per geometry and `getLowDetailBlasAddress()` — a ray always has something to hit. The RT analogue of our coarsest-level preload. | ✅ |
| **TLAS-reference-driven streaming** | UE5 Nanite fallback meshes stream LOD0 **only if the TLAS actually references the mesh** and the budget allows, not by camera distance — because the fallback exists only for RT. | ✅ |
| **Bounded pools + eviction** | Mega Geometry 2.0 defaults: **2 GB streamed geometry / 2 GB acceleration structures / 4 GB material textures**, all adjustable. Zorah: 1.6 G unique triangles, 31 GB of mesh data, **1.5 GB in VRAM** in the courtyard view. | ❌ (vendor API; the budgeting idea is portable) |
| **Drop detail, never thrash** | Mega Geometry 2.0's rule: exceeding the budget settles at a lower detail level rather than swapping geometry in and out. | ✅ design rule |
| **Automatic RT-off for impossible scenes** | Our existing gate (§21 of the cluster review). Correct fallback; keep it as the floor, not the design. | ✅ |

### D. Amortise build/update cost

| Technique | Notes | 1.1 |
|---|---|---|
| **Build once + compact** for static geometry; never rebuild | NVIDIA: compaction is only practical for one-time builds because of the readback round trip. | ✅ |
| **Budget by triangles, not by BLAS count** | UE5 PC path: budget requests by triangle count, sort by user priority, and **bump the priority of skipped requests each frame so nothing starves**. That aging rule is the part worth copying. | ✅ |
| **Batch builds, one barrier** | NVIDIA: consecutive deformation + build calls with **unique scratch per build** and **no barriers between them**, then a single global UAV barrier before the TLAS build. Intel: never interleave generation and build — it serialises. Consoles showed ~1/3 update-time reduction from batching. | ✅ |
| **Async compute** | Build BLASes concurrently with the G-buffer / shadow raster; UE5 takes 2 ms → 0.3 ms of frame impact this way. | ✅ |
| **Distribute rebuilds over frames** | Many rebuilds in one frame = stutter. Rebuild is much slower than update. | ✅ |
| **Update vs rebuild policy** | Update only what moved and is visible; skip by distance/screen size; rebuild after large deformation; periodic rebuild as a safety net; topology changes are illegal in updates (use inactive triangles / separate BLAS versions). | ✅ |
| **GPU-driven TLAS instance buffer** | UE5: compute shader writes the instance structured buffer directly (D3D12 and Vulkan layouts are effectively identical), reusing the GPU-driven rendering buffers; GPU-spawned objects need no readback. We already do this via `TLASPatch_CS`. | ✅ |
| **Indirect / GPU-generated build arguments** | `ExecuteIndirectRTASOperations`, argument arrays in GPU memory, compute-generated. | ❌ |

### E. Keep the TLAS cheap and correct

* **Full rebuild every frame, `PREFER_FAST_TRACE`, never updateable** (Intel, and what we do).
* **Culling**: UE5 defaults `r.RayTracing.Culling.Radius 10000` (100 m) and `Angle 1` (5° projected);
  City Sample tightens to `15000` / `0.5` (150 m, 2.5°). Method 1/2/3 = cull behind / front+behind /
  front+behind by distance **or** solid angle. Target **≤100 K instances** for 30 FPS on next-gen console.
* **Hierarchical culling with groups**: per-instance culling of 1.5 M is too expensive, and modular meshes
  get culled per module so a wall vanishes from reflections. UE5 assigns all modules of a building to a
  culling group and culls on the group box (`r.RayTracing.Culling.UserGroupIds`).
  *Matrix Awakens* result: 1.5 M → ~100 K survivors.
* **Instance count is the TLAS cost driver**, so the same LOD/HLOD discipline that shrinks BLAS memory also
  shrinks TLAS build time. They are the same optimisation.
* Warn about degenerate geometry: stacked duplicates or objects transformed to the origin flatten the
  hierarchy into a primitive list; Intel notes this can TDR from a single ray and does not degrade
  gracefully like rasterization. A detached car part inflating a BLAS bounds was a real *Matrix Awakens*
  bug found by visualization.

---

## 4. Case studies at a glance

| Renderer | What they do | Numbers |
|---|---|---|
| **UE5 / *The Matrix Awakens*** (SIGGRAPH 2022, *Ray Tracing Open Worlds in Unreal Engine 5*) | 16 km² city, near (150 m) / far (1 km) fields with separate TLASes, HLOD proxies far, GPU-driven TLAS build, hierarchical group culling, BLAS built once per LOD, GPU readback-free instance buffers, inline ray tracing (RayQuery) with an iteration limit | 8.5 M total / 1.5 M loaded instanced → ~100 K after culling, ~150 K with near+far; TLAS 2 ms → 0.3 ms; dynamic RT buffers "hundreds of MB"; Nanite BLAS "hundreds of MB each" |
| **UE5 Nanite RT** | Fallback meshes (auto-simplified), dual LOD: LOD1 always resident, LOD0 streamed on TLAS-reference + budget | 3 concurrent copies of the geometry per mesh (compressed Nanite + BLAS + vertex/index for hit shading) |
| **UE5 PC vs console BLAS** | PC: runtime build only, budgeted by triangle count with priority aging. Console: **offline-built BLAS streamed like an asset** → no build time, better BVH quality at equal traversal cost, tunable split factor for minimum memory | batching ≈ −1/3 update time |
| **RTX Mega Geometry 1.0 → 2.0** | Cluster-based RT geometry; 2.0 adds **continuous-LOD cluster streaming** bounded by a memory budget, degrading to lower LOD on overflow | Zorah: 1.6 G tris, 70 GB download, 31 GB mesh data, **1.5 GB resident**; AW2 1.2.8: ~1 GB saved, +13 % perf; `Gears of War: E-Day` shipping |
| **AMD tetrahedral cages** (GPUOpen, 2026-09-17) | Static shared dense mini-BLAS + deformable tetrahedral cage + ray warp | 80 GB → 1.7 GB BVH (47×), 300 ms → 3.3 ms updates (90×) |
| **Cyberpunk 2077 RT Overdrive** | Two TLASes (main ~18 MB + a small shadow one), thousands of BLASes, RTXDI, SER | TLAS memory is trivial next to BLAS |
| **Metro Exodus Enhanced Edition** | RT is mandatory; fully ray-traced lighting for a corridor-scale world; no open-world distant coverage problem to solve | ~6.4 GB total at 1080p Ultra including BVH |
| **Intel Arc guide** | Flatten to few large BLASes (up to 2×), never updateable TLAS, always compact static RTAS, index-buffer quality, no skydome in AS, no `NO_DUPLICATE_ANYHIT_SHADER` | — |
| **NVIDIA RTX best practices** | Pool small BLASes (256 B alignment), compact one-time builds, split/merge on AABB, no sky, per-instance LOD, cull the TLAS, batch builds with unique scratch, async compute, worker threads for command generation | compaction up to ~50 % |
| **Vulkan `vk_lod_clusters`** (upstream reference) | Per-cluster RT residency with dedicated CLAS budget, **coarsest CLAS always resident per geometry**, BLAS built *from* CLAS with its own caching budget, PTLAS so re-insertion touches one partition | 1,024 cluster BLAS/frame on the same driver we have |

**The consistent shape across all of them:** small reusable unit + always-resident coarse fallback +
hard instance culling + a build budget measured in triangles + a scene structure whose update cost is
proportional to what changed. The DXR 1.2 features exist precisely to make that shape cheap; the shipped
DXR 1.1 workarounds manufacture it out of LOD selection.

---

## 5. What this means for this renderer

Current state (from `src/Scene.cpp`, `src/CommonRenderers.cpp`, and the cluster review):

* one BLAS **per primitive per LOD level**, all resident, built at load;
* `PreferFastTrace` only — **no compaction, no `LOW_MEMORY`, no build budget**;
* TLAS rebuilt every frame from a GPU-patched instance buffer (`TLASPatch_CS`), plus a second
  `m_TLASHistory`;
* measured **69.2 B/tri** (`threedscans_animals`, 18.66 M triangles → 1 291.69 MB);
* cluster streaming exists and works for raster, but streamed scenes have **no BLAS at all**
  (`m_bLegacyGeometryAbsent`), and RT auto-disables when the footprint exceeds the budget.

Recommended order, cheapest-first, each independently valuable:

**P0 — compaction + pooled BLAS allocation.** Expected 69 → ~31–38 B/tri. That alone moves the animals
scene from 1.29 GB to ~0.7 GB and roughly doubles the triangle count we can afford. Requires the
`ALLOW_COMPACTION` flag, a custom-readback-property buffer for the compacted-size query, a fence-delayed
readback, the compact copy, a UAV barrier before the TLAS build, and deferred release of the original.
Pair it with placement: one large heap + 256 B suballocation, or the 64 KB committed alignment wastes the
win. Also print both numbers (`pre` and `post`) in the existing `[Scene] Total BLAS memory` line.

**P1 — stop building BLASes nothing can select.** Audit which LOD levels are reachable by the LOD picker
and the RT budget for a given scene, and build only those. Keep the coarsest reachable LOD unconditionally
(the "always keep the low-detail BLAS resident" rule).

**P2 — near/far TLAS split, far field from the cluster DAG.** Add a second TLAS over far-field proxy
instances built from the coarsest cluster LOD cut, rebuilt only when the cut changes rather than every
frame. Trace near first, then far on miss with a negative origin offset. This is the DXR 1.1-safe way to
get *The Matrix Awakens*'s 10× instance reduction, and it reuses machinery we already have.

**P3 — instance culling with groups.** Extend the TLAS patch pass to drop instances by distance and
projected solid angle, with per-primitive group ids so modular assets cull as a unit. Target ≤100–150 K
instances; log the count next to the TLAS build.

**P4 — triangle-budgeted streaming build queue.** Replace "build everything at load or turn RT off" with a
priority queue measured in triangles: requests sorted by priority, per-frame triangle budget derived from a
target ms, **priority aged every frame so nothing starves**, rebuilds spread across frames, built on async
compute where possible, batched with unique scratch and a single barrier.

**P5 — animated/foliage path.** Only if foliage/animation becomes the dominant cost: shared static
mini-BLAS + ray-space deformation is the only structural answer available on 1.1 (candidates: instance
transform per cage cell, or procedural AABBs). Expensive to author; do not start here.

**Non-goals on 1.1, explicitly:** partial BLAS residency, sparse TLAS updates, GPU-generated build
arguments, cluster templates. Do not design around them.

**Revisit trigger for DXR 1.2:** a `D3D12_OPTIONS_RAYTRACING2` query returning
`ClustersAndPTLASSupported: YES` through `ID3D12Device16::CheckFeatureSupport1`, which needs an Agility SDK
≥ 1.722 **retail** (preview only as of this writing), SM 6.10 shaders, and a supported driver. Note our own
measurement: an RTX 3080 with driver 32.0.16.1692 and SM 6.10 reported **NO**, despite NVIDIA being listed
as "all RTX" — so gate on the query, never on the vendor name. When it flips, the cluster review §20 CLAS
budget model maps onto our arena/age-filter machinery almost one-to-one.

---

## 6. Budget worksheet

Use this instead of a single "RT is on/off" threshold.

```
BLAS_bytes        = Σ_tris_per_built_LOD × bytesPerTriangle     (measure, then compact, then re-measure)
referenced_bytes  = Σ unique vertex bytes + Σ per-LOD index bytes   (must stay resident with the BLAS)
TLAS_bytes        ≈ instances × 64 B × (built + instance buffer) × 2 for a history TLAS
scratch_peak      = Σ concurrent build scratch                    (grows with ALLOW_COMPACTION bookkeeping)
```

Notes that matter more than the arithmetic:

* `bytesPerTriangle` is **not a constant** — it moves with vendor, driver, vertex precision, build flags
  and compaction. Store the measurement, not the constant (our `69` is a pre-compaction fp32 number).
* Peak, not steady state, decides whether you fit: the uncompacted and compacted BLAS coexist during
  compaction, so cap the number of concurrent compactions.
* The scratch for a fragmented world is much larger than a single-build scratch (CLAS sample: static
  scratch actually *rose* 1.83 → 526 MiB when the build model changed). Budget scratch separately.
* Build time per frame ≈ `tris_in_budget / trisPerMs`. Use the measured throughput for the target GPU
  class; pick the budget from the *slowest* supported vendor, not the fastest.

Rough planning table (at a compacted 40 B/tri, 2 ms build budget):

| Scene triangles in the RT cut | BLAS memory | Triangles rebuildable per frame @70 K/ms |
|---|---|---|
| 5 M | 0.2 GB | 140 K |
| 20 M | 0.8 GB | 140 K |
| 100 M | 4.0 GB | 140 K |
| 500 M | 20 GB | 140 K |

The right column is flat: **residency scales with the cut, and the build budget never does.** That is the
entire reason every renderer in this document ends up at "keep a small set resident and change as little
as possible".

---

## 7. What to measure, and with what

* BLAS bytes before and after compaction, per primitive, aggregated per LOD — extend the existing
  `[Scene] Total BLAS memory across all LODs` line rather than adding a new one.
* Build time per BLAS (GPU timestamps around the build, one per bucket, not per BLAS) →
  derive triangles/ms for the actual machine.
* TLAS instance count after culling, and TLAS build ms, per frame (already have the marker
  `TLAS Update` in `docs/pix-capture-debugging.md`).
* Per-scene `bytesPerTriangle` for a small, medium and large mesh — the spread tells you whether the
  constant is safe.
* PIX: `BuildRaytracingAccelerationStructure` events, AS memory via the existing dump path;
  Radeon Raytracing Analyzer and Nsight Graphics for the equivalent on AMD/NVIDIA when we test elsewhere.
* Traversal cost regression after each change (a smaller BLAS that is slower to trace is a loss) — use the
  existing heatmap/debug views, and watch for the degenerate-geometry failure mode (one BLAS whose bounds
  balloon and swallow the scene).

---

## 8. Sources

1. Arseny Kapoulkine, *Measuring acceleration structures* — https://zeux.io/2025/03/31/measuring-acceleration-structures/
2. Alex Tardif, *How to Compact Acceleration Structures in D3D12* — https://alextardif.com/Compaction.html
3. NVIDIA, *Best Practices for Using NVIDIA RTX Ray Tracing (Updated)* — https://developer.nvidia.com/blog/best-practices-for-using-nvidia-rtx-ray-tracing-updated/
4. Intel, *Arc Graphics Developer Guide for Real-Time Ray Tracing in Games* (Barczak, Gruen) — https://www.intel.com/content/www/us/en/developer/articles/guide/real-time-ray-tracing-in-games.html
5. Epic, SIGGRAPH 2022 *Ray Tracing Open Worlds in Unreal Engine 5* (video `youtu.be/Pv33__3XZPM`), summarized at https://nothingtosay0031.github.io/Engine/UE/RayTracingOpenWorlds_UE5
6. Epic, *Ray Tracing Performance Guide* (UE 5.3) — https://docs.unrealengine.com/5.3/en-US/ray-tracing-performance-guide-in-unreal-engine/
7. Microsoft, *[PREVIEW] Raytracing: Clustered Geometry, Partitioned TLAS, Indirect Acceleration Structure Builds* (Amar Patel) — https://devblogs.microsoft.com/directx/clas-ptlas-preview/
8. Microsoft, *Agility SDK 1.620 retail and 1.722-preview* — https://devblogs.microsoft.com/directx/agilitysdk-1-620-retail-and-1-722-preview ; spec https://microsoft.github.io/DirectX-Specs/d3d/Raytracing2.html
9. AMD GPUOpen, *How tetrahedral cages significantly reduce BVH memory usage* (Holger Gruen) — https://gpuopen.com/learn/how-tetrahedral-cages-significantly-reduce-bvh-memory-usage/
10. Tellusim, *Ray Tracing Performance Comparison* — https://tellusim.com/?p=569/
11. Tom's Hardware, *RTX Mega Geometry 2.0 streams ray-tracing geometry into VRAM on demand* — https://www.tomshardware.com/pc-components/gpus/nvidias-rtx-mega-geometry-2-0-streams-ray-tracing-geometry-into-vram-on-demand-nanite-inspired-design-drops-detail-instead-of-dropping-out
12. Benthin et al., *Real-Time Ray Tracing of Micro-Poly Geometry with Hierarchical Level of Detail* (HPG 2023) — https://momentsingraphics.de/Media/HPG2023/benthin2023-real_time_ray_tracing_of_micro_poly_geometry_with_hlod-paper.pdf
13. In-repo: `docs/clustered-geometry-study.md`, `docs/cluster-lod-upstream-review-2026-11-23.md` §20–§21, `docs/pix-capture-debugging.md`
