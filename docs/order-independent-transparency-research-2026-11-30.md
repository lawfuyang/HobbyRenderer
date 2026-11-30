# Order-Independent Transparency (OIT) — Research & Analysis

Status: research / design analysis only. No renderer code has been changed.

This document answers four questions:

1. What OIT techniques exist, with their pros, cons, viability and implementation details?
2. Which of the reference repositories implement OIT, and what can be learned from them?
3. Does OIT work on top of a **visibility buffer** — and if so, how does transparency "blend with
   the background" when the visibility buffer is only an intermediate opaque id buffer?
4. How does OIT coexist with **Cluster LOD** (the planned replacement for the instanced path)?

The target architecture assumed throughout is the one this repository is converging on: a
visibility-buffer id pass over Cluster LOD geometry, deferred lighting, and **no instanced geometry
path**.

---

## Table of Contents

1. [Summary and recommendation](#1-summary-and-recommendation)
2. [Scope, assumptions, and the questions asked](#2-scope-assumptions-and-the-questions-asked)
3. [How the renderer does transparency today (the constraints)](#3-how-the-renderer-does-transparency-today-the-constraints)
4. [Reference sample: `vk_order_independent_transparency`](#4-reference-sample-vk_order_independent_transparency)
5. [Additional techniques from the literature](#5-additional-techniques-from-the-literature)
6. [What the four candidate repositories do](#6-what-the-four-candidate-repositories-do)
7. [The visibility-buffer question, answered](#7-the-visibility-buffer-question-answered)
8. [Cluster LOD integration (removing instancing)](#8-cluster-lod-integration-removing-instancing)
9. [Design space for this renderer and recommendation](#9-design-space-for-this-renderer-and-recommendation)
10. [Implementation plan](#10-implementation-plan)
11. [Memory and performance model](#11-memory-and-performance-model)
12. [Risks and open questions](#12-risks-and-open-questions)
13. [Verification plan](#13-verification-plan)
14. [References](#14-references)

---

## 1. Summary and recommendation

**OIT is fully compatible with a visibility buffer, and with Cluster LOD.** Neither of the two
worries in the task statement is a blocker:

- The visibility buffer is *not* where transparent fragments blend. It stores only the front-most
  *opaque/masked* surface id. Transparent geometry is a **second geometry stream** that is composited
  in a pass *after* the opaque image has been shaded. It blends over the already-lit background HDR
  colour exactly like a forward transparent pass blends over a deferred frame today. "No G-buffer for
  transparency" is expected: transparency never used the G-buffer in this renderer either.
- The only reference in the four candidate repos that implements OIT is **The-Forge's
  `15a_VisibilityBufferOIT`**, and it does exactly this: transparent triangles are rasterised into a
  per-pixel linked list of *triangle ids* (no colour), and the visibility-buffer **shade pass** walks
  that list, shades each transparent fragment with the deferred material evaluator, sorts by depth and
  composites over the opaque result.

**Recommendation (two phases, both cluster-LOD and visibility-buffer native):**

1. **Phase 1 — Weighted, Blended OIT (WBOIT).** Smallest delta from today's forward transparent pass:
   keep forward-shading the transparent clusters in a mesh-shader bucket, but replace the
   order-dependent `SrcAlpha/InvSrcAlpha` blend against the HDR target with WBOIT's commutative
   accumulation (`accum` + `revealage`), then a full-screen composite blends that over the lit HDR.
   Constant memory, no atomics, no list, no per-fragment sort. Approximate but robust for the common
   "glass/particles/hair over an opaque world" case.
2. **Phase 2 — Deferred per-pixel linked-list OIT (The-Forge model), as the exact/quality mode.**
   The transparent cluster bucket writes a linked-list node holding the *id* `(jobIndex, triangleIndex)`
   this repository's visibility pass already produces — nothing else. A resolve pass reuses the
   existing visibility resolve machinery to reconstruct vertices, shade the transparent material
   (including refraction against the pow2 opaque colour), depth-cull against opaque depth, sort
   front-to-back, and composite. Exact for any overlap; enables per-fragment motion vectors; costs a
   node pool + atomic allocation.

Both phases are independent of the opaque path, so the instanced-geometry removal can proceed in
parallel; transparency only ever needs "shade the transparent clusters and composite them after the
opaque image is lit".

The rest of this document substantiates these claims, enumerates every alternative, and gives a
phased plan with the concrete passes/files this repository already has.

---

## 2. Scope, assumptions, and the questions asked

### 2.1 Scope

In scope:

- OIT algorithms and their exact/approximate properties, memory and pass structure.
- How OIT composes with a 32-bit visibility buffer and with Cluster LOD mesh-shader rendering.
- A recommended design and an implementation plan for *this* renderer.

Out of scope (documented as follow-ons):

- Alpha-*tested* / masked geometry (already handled inside the visibility pixel shader; not OIT).
- Hair/particle-specific order-independent shading beyond the generic techniques listed.
- MSAA and per-sample OIT (this renderer has no MSAA; it relies on TAA/FSR3).
- Order-dependent artistic sorting (e.g. authored hair-card layering) — OIT replaces it with
  per-pixel correct order, which is usually an improvement.

### 2.2 Assumptions

1. **The visibility buffer path is the only opaque producer** (per repository memory, the id path
   replaced the raster path on 2026-11-27). Transparent stays a *separate* geometry stream by
   necessity — see §7.
2. **Cluster LOD mesh shaders replace instancing for every bucket**, including transparent. The
   transparent bucket's per-cluster LOD comes from the cluster cut, not a per-instance LOD.
3. **D3D12 / SM 6.9, Agility SDK 1.620.1.** 32-bit UAV atomics are available; 64-bit atomics
   (`D3D12_OPTIONS1::Int64ShaderOps`) are available on the target GPU but are optional to the design;
   Rasterizer-Ordered Views (ROV) are available on the target hardware.
4. **Downstream consumers are fixed**: TAA/FSR3, NRD/REBLUR, RTXDI, SHARC, Bloom, HDR/exposure all
   consume the HDR colour and G-buffer after transparency. OIT must present a final HDR colour (and,
   where possible, motion vectors) in the same slot the current transparent pass occupies.

### 2.3 Questions for the maintainer

1. **Exact or approximate?** The recommendation is WBOIT first, exact list-OIT second. If dense
   overlapping glass (noisy multi-layer) is a target use case, the exact path should be prioritised.
2. **Refraction of *other transparents*.** Today refraction samples the pow2 opaque colour only.
   Exact list-OIT still cannot see transparent-into-transparent refraction without ping-ponging. Is
   single-layer glass over opaque acceptable? (Recommendation: yes.)
3. **Motion vectors for transparent.** Today the transparent pass writes colour only (no motion
   vectors), so TAA reprojects transparent pixels with the background motion. List-OIT can produce a
   correct per-fragment motion vector from the front-most transparent layer; is that wanted now, or
   later?
4. **Memory ceiling for the list.** Is a bounded node pool with overflow tail-blend acceptable
   (≈ tens of MB), or must worst-case depth complexity always fit (≈ 100+ MB at 1080p)?

---

## 3. How the renderer does transparency today (the constraints)

Facts verified in `src/BasePassRenderer.cpp` (class `TransparentPassRenderer`), `src/Scene.cpp`
(bucketisation) and `src/shaders/BasePass.hlsl` (`FORWARD_TRANSPARENT`):

- **Three buckets** are built by alpha mode: `ALPHA_MODE_OPAQUE`, `ALPHA_MODE_MASK`, and
  `ALPHA_MODE_BLEND` (`m_TransparentBucket`). Buckets are contiguous ranges in `m_InstanceData`.
- **Opaque and masked go through Cluster LOD**; the transparent bucket deliberately stays on the plain
  per-instance vertex-shader path:

  > "The cluster path serves the opaque and masked buckets only: the transparent bucket keeps the
  > plain vertex-shader path, which can still be sorted per surface." — `BasePassRenderer.cpp`

  The stated reason a mesh-shader cluster list is wrong for transparency is correct: cluster draw order
  is traversal order, which is unordered, so per-cluster blending is order-dependent. **OIT is exactly
  what removes that objection.**
- The transparent pass:
  1. Downsamples the HDR colour to the next-lower power of two (`g_RG_OpaqueColor`) and builds SPD mips
     — this is the **background sampled for refraction/transmission**.
  2. Runs occlusion culling against the HZB built from opaque depth.
  3. Draws transparent instances with `BlendTargetAlpha` (`SrcAlpha/InvSrcAlpha`), **`DepthRead`**
     (tests against opaque depth, no depth write), back-face cull, and `FORWARD_TRANSPARENT`
     pixel shader.
- The transparent pixel shader (`Forward_PSMain`) forward-lights the material and implements
  **refraction**: for `m_TransmissionFactor > 0` it traces a thickness ray, projects it to screen space,
  samples the pow2 opaque colour mip chain (LOD from roughness), applies Beer–Lambert attenuation and a
  Fresnel split. So transparency is *not* a trivial colour blend here — it depends on the finished
  opaque background.
- The transparent pass writes **colour only** into `g_RG_HDRColor` (no MRT, no motion vectors). Its
  output is composited before TAA.
- The class comment already anticipates this work:

  > "Phase 5's geometry streaming and **the OIT pass this bucket is slated for** will replace it." —
  > `BasePassRenderer.cpp`

The pipeline slot (from `docs/visibility_buffer_analysis.md`):

```
Clear → Opaque (vis raster) → [opaque revived] → Masked (vis raster) → Visibility Resolve (→ 6 G-buffers)
      → HZB2 → TLAS → SHARC → RTXDI → Deferred (lit HDR) → Sky (HDR) → Transparent (blend into HDR)
      → TAA/FSR3 → Bloom → HDR/exposure → ImGui
```

**Key constraint for OIT:** the transparent composite must run *after* `Sky` (so the background it
blends over includes sky where there is no opaque) and *after* `Deferred` (so refraction can sample the
lit opaque colour). That is exactly where `TransparentPassRenderer` runs today, so OIT drops into the
same slot.

---

## 4. Reference sample: `vk_order_independent_transparency`

`D:\Workspace\vk_order_independent_transparency` (NVIDIA DesignWorks) demonstrates **seven**
algorithms on a field of ~1000 overlapping transparent+opaque spheres. Six are A-buffer (exact up to a
configured layer count, tail-blending the remainder); one (WBOIT) is approximate but constant-memory.
This is the single best survey of the OIT design space and is the backbone of §4–§5.

### 4.1 Overview table (from the sample's own README)

| Name | Bound by | MSAA | Bytes / px (no AA) | Stable frame-to-frame | Sorts front | Transparency draws | Extra ext. |
|---|---|---|---|---|---|---|---|
| **Simple** | `OIT_LAYERS`, draw order | Yes | `8·L + 4` | No | No | 1 | No |
| **Linked List** | `OIT_LAYERS` + A-buffer size | Yes | `16`/elem + 4 | No | Yes | 1 | No |
| **Loop32** | `OIT_LAYERS` | No | `8·L + 4` | Yes | Yes | 2 | No |
| **Loop64** | `OIT_LAYERS` | No | `8·L + 4` | Without tail blend | Yes | 1 | `shader_atomic_int64` |
| **Spinlock** | `OIT_LAYERS` | Yes | `8·L + 12` | Without tail blend | Yes | 1 | No |
| **Interlock** | `OIT_LAYERS` | Yes | `16·L + 8` | With "ordered" ✓ | Yes | 1 | `fragment_shader_interlock` |
| **WBOIT** | approximation | Yes | ~`10–20` | Yes | Yes (weighted) | 1 | No |

`L` = `OIT_LAYERS` (per-pixel fragment slots). "Tail blend" = remaining fragments after the slots fill
are blended directly onto the colour buffer in primitive order.

### 4.2 Per-algorithm detail, viability and implementation notes

Each algorithm below is described in terms of (a) how it stores fragments, (b) how it resolves, (c)
pros, (d) cons, (e) viability in a D3D12 visibility-buffer + Cluster LOD renderer.

#### Simple (`oitSimple.frag.glsl`)

- **Store:** first `L` fragments (colour+depth) per pixel in a fixed A-buffer slice; everything later
  is tail-blended onto the colour buffer in arrival order.
- **Resolve:** full-screen pass sorts the stored `L` fragments by depth and blends them, back to front,
  onto the colour buffer.
- **Pros:** no atomics, one draw, trivial.
- **Cons:** the "first L in draw order" are not the front-most; the front-most fragment can be missed
  entirely and end up behind everything → visible popping. Requires pre-sorting the geometry to look
  good, which defeats the purpose.
- **Viability here:** poor as a general OIT; acceptable only for low-overlap particle bursts or when
  draw order is already sorted. Not recommended.

#### Linked List (`oitLinkedList.frag.glsl`)

- **Store:** one global backing buffer plus (i) a per-pixel head-index image and (ii) a 1×1 atomic
  "next free slot" counter. Each fragment atomically claims a slot index, writes `(colour, depth,
  prevHead)` and swings the pixel head to it.
- **Resolve:** per pixel, walk the list, gather up to `L` front-most (or all), sort, blend.
- **Pros:** tightly packed (no wasted per-pixel array); exact up to available memory; one draw; the
  canonical GPU A-buffer (Yang et al. 2010). **This is the layout The-Forge uses (with triangle ids
  instead of colours — §6.1).**
- **Cons:** atomic contention on the head pointer under heavy overlap; unbounded memory in principle
  (a worst-case pool is large); pointer chasing is cache-unfriendly; needs a bounded pool + tail-blend
  in practice.
- **Viability here:** **high.** Buffers + 32-bit atomics are native to D3D12/SM6.9; the design maps
  directly onto the visibility resolve (§7–§8).

#### Loop32 (`oitLoop.frag.glsl`)

- **Store:** three passes. Pass 1 ("depth") inserts each fragment's *depth* into a per-pixel sorted
  depth array (`L` slots) with 32-bit atomics and tail-blends overflow depths onto a colour target.
  Pass 2 ("colour") re-draws the geometry and matches each fragment's colour to a slot with the
  matching depth. Pass 3 ("composite") sorts and blends.
- **Pros:** **frame-to-frame stable** (the slot assignment is a deterministic function of depth, not
  arrival order) → no temporal popping, good for TAA. No 64-bit atomics.
- **Cons:** draws transparent geometry **twice**; needs a depth→colour match (tie-breaking on equal
  depths); more passes.
- **Viability here:** good if temporal stability matters more than the second geometry pass (this
  renderer has TAA and NRD, so determinism is valuable). Draw twice through the cluster mesh shader is
  feasible but costs a second full traversal + raster of transparent clusters.

#### Loop64 (`oitLoop64.frag.glsl`)

- **Store:** one pass. Packs `(colour, depth)` into a single 64-bit word and sorts the 64-bit words in
  a per-pixel slot array with 64-bit atomics (`VK_KHR_shader_atomic_int64` → D3D12
  `Int64ShaderOps`).
- **Pros:** one draw, stable, exact up to `L`.
- **Cons:** requires 64-bit atomic support and 64-bit packing of colour+depth (limited precision,
  format-dependent); unstable *with* tail blend.
- **Viability here:** available on the target GPU but precision-limited for HDR colour; the sample
  itself treats it as an optimisation of Loop32. Lower priority.

#### Spinlock (`oitSpinlock.frag.glsl`)

- **Store:** per-pixel spinlock (a small uint image) guarding insertion into a sorted `L`-slot array;
  on overflow the furthest slot is evicted and tail-blended.
- **Resolve:** sort + blend.
- **Pros:** exact front-most `L` per pixel; one draw; no special extension. The sample chooses this as
  its best-looking default (`OIT_SPINLOCK`, `L = 8`).
- **Cons:** busy-wait spinlocks waste lanes and can livelock/flicker (the sample notes a variant that
  "flickers"); tail-blend order is not stable frame-to-frame; per-pixel lock storage.
- **Viability here:** workable, but in D3D12 the cleaner mechanism is **ROV** (see Interlock) — D3D12
  has no fragment-interlock, it has Rasterizer-Ordered Views and per-pixel atomics. A spinlock is the
  portable fallback.

#### Interlock (`oitInterlock.frag.glsl`)

- **Store:** identical to Spinlock, but `beginInvocationInterlock`/`endInvocationInterlock` replaces the
  spinlock, so invocations enter the per-pixel critical section in primitive order.
- **Pros:** exact, thread-safe without spinning; **stable** when "Interlock Is Ordered" (the ordered
  critical section makes the eviction choice deterministic); one draw.
- **Cons:** requires the fragment-shader-interlock extension (Vulkan/GL). **D3D12 has no interlock**;
  its hardware analogue is **Rasterizer-Ordered Views** (`RasterizerOrderedStructuredBuffer` /
  `RasterizerOrderedTexture`), which serialise UAV access per pixel in primitive order.
- **Viability here:** the D3D12 ROV path is a real option: a `RasterizerOrderedStructuredBuffer` k-buffer
  with an ordered critical section gives exact front-most storage without a list. Downsides: ROV
  resources can be slower (no compression, ordered UAV traffic), and the result is ordered by
  *raster* order, not depth, so it still needs a sort unless you insert-by-depth under the ordered lock.

#### Weighted, Blended OIT — WBOIT (`oitWeighted.frag.glsl`)

- **Store:** two screen-size targets: `accum` = Σ `weight·premultipliedColor` (additive), `revealage`
  = Π `(1 − alpha)` (multiplicative, `ZERO/ONE_MINUS_SRC_ALPHA`). Uses ordinary blending, no atomics,
  no per-pixel array.
- **Resolve:** one full-screen pass: `color = accum.rgb / max(accum.a, ε)`, then blend onto the HDR
  with `revealage` as the coverage (`InvSrcAlpha/SrcAlpha` variant that consumes revealage directly).
- **Weight function:** the sample uses `alphaWeight · distWeight`, where `distWeight =
  clamp(0.03 / (1e-5 + (z/200)^4), 1e-2, 3e3)` — nearer fragments weigh more.
- **Pros:** **constant memory** (~10–20 B/px for `accum`+`revealage`), one transparency draw, no
  sorting, no atomics, stable, works on any blend-capable hardware; ideal for particles/hair/smoke
  where order-based popping is undesirable.
- **Cons:** **approximate.** Diverges from ground truth when opacity is high or many layers stack
  (the weighted average can't represent a hard front-to-back occlusion chain); colour can be polluted
  by distant bright fragments if the weight function is poorly tuned; "revealage" gives correct
  background coverage but not correct *colour* ordering.
- **Viability here:** **excellent as the Phase-1 default** — it is a tiny change to the existing
  forward transparent pass (keep forward shading, change blend targets, add one composite pass), and it
  is entirely orthogonal to the visibility buffer and to Cluster LOD.

### 4.3 How the sample composites onto the background

The sample's opaque spheres are drawn first into `m_colorImage`; the A-buffer algorithms then blend
their resolved transparent layers onto that colour image (front-to-back); WBOIT composites its
`accum`/`revealage` over the same image with `InvSrcAlpha/SrcAlpha`. In every case **transparency is
composited on top of an already-rendered opaque image** — precisely the model this document proposes
for the visibility-buffer renderer (§7).

---

## 5. Additional techniques from the literature

These were not in the reference sample but are relevant, especially MBOIT (a drop-in upgrade over
WBOIT) and stochastic transparency (which pairs well with this renderer's TAA/NRD).

### 5.1 Moment-Based OIT (MBOIT) — Münstermann et al. 2018

- **Idea:** instead of sorting, accumulate **power moments** of the depth-dependent transmittance
  function per pixel (working with `log` transmittance so accumulation is additive), then reconstruct
  the transmittance curve during composite (moment shadow mapping machinery) and composite.
- **Pros:** constant memory like WBOIT (2× RGBA16F for 4 moments ≈ 16 B/px, or 6–8 moments for better
  accuracy); handles **participating media and high opacity far better than WBOIT**; two additive passes
  (accumulate + composite); order-independent and stable.
- **Cons:** heavier composite (moment reconstruction); some ringing/overshoot on extreme distributions;
  needs its own clear + resolve passes; more shader code than WBOIT.
- **Viability here:** the natural "quality approximation" if WBOIT's high-opacity error is unacceptable
  but the cost/complexity of exact list-OIT is not wanted. ~16–33 MB at 1080p.

### 5.2 Multi-Layer Alpha Blending (MLAB) — Salvi & Vaidyanathan

- **Idea:** a fixed small number of layers per pixel (e.g. 4), stored pointerless in a compact array,
  with fragments distributed among layers by depth; no atomics, order-independent within the
  approximation.
- **Pros:** fixed memory, no list, no atomics, better than WBOIT for moderate opacity; cheap.
- **Cons:** approximate; a fixed layer count still overflows on dense stacks; more bookkeeping than
  WBOIT.
- **Viability here:** a middle ground; less compelling than MBOIT given MBOIT's better accuracy per
  byte.

### 5.3 Stochastic Transparency — Enderton et al.

- **Idea:** render transparency at higher sample density (or with MSAA-style stochastic coverage) and
  *discard* a fraction of fragments proportional to alpha; downsampling yields transparency.
- **Pros:** trivially order-independent, no list, works with MSAA and with **ray-traced transparency**
  (ray hits can be stochastically accepted); integrates with a TAA/denoiser.
- **Cons:** **noisy** — needs many samples or a strong denoiser; this renderer has no MSAA, so it would
  rely on temporal accumulation (TAA/NRD) to converge. Can fight the existing NRD signals.
- **Viability here:** an interesting alternative for hair/particles if TAA/NRD are already doing heavy
  lifting, but not a general replacement for one-pass glass. Keep as a later A/B.

### 5.4 Adaptive Transparency / pixel synchronization

- **Idea:** a first pass builds a compressed *transmittance visibility function* per pixel with pixel
  synchronization (Intel), then composites unordered fragments.
- **Pros:** bounded memory, order-independent, exact-ish for the compressed function.
- **Cons:** needs pixel synchronization (fragment interlock / ROV); complex; not widely portable.
- **Viability here:** overlaps with the ROV/interlock path; not recommended as a first step.

### 5.5 Exact hardware-ordered OIT via ROV / fragment interlock

Already covered in §4.2 (Interlock). On D3D12 the mechanism is **Rasterizer-Ordered Views**. It is the
only way to get exact, deterministic, *sort-free* per-pixel insertion without a linked list, but it
serialises per-pixel UAV access (a throughput cost) and orders by raster order (so still needs an
insert-by-depth under the ordered lock to be truly OIT).

---

## 6. What the four candidate repositories do

### 6.1 `D:\Workspace\The-Forge` — `15a_VisibilityBufferOIT` (the one that matters)

The-Forge ships a dedicated unit test that is **exactly the target scenario**: OIT inside a
visibility-buffer renderer. Its README:

> "This unit test shows how to handle per-triangle order-independent transparency intuitively in the
> Visibility Buffer context. The main idea is that a per-pixel linked list of triangle IDs holds layers
> of transparency. This occupies less memory and is more efficient than storing per-pixel information."

The implementation (read in full: `15a_VisibilityBufferOIT.cpp` and `Shaders/FSL/*`):

**Data (`Shaders/FSL/VisibilityBufferResources.h.fsl`):**

```hlsl
STRUCT(TransparentNodeOIT) { DATA(uint, triangleData, None); DATA(uint, next, None); };
```

`triangleData` = `PACK_VB_DATA(GEOMSET_ALPHA_BLEND, primitiveId)` — i.e. *the same geometry id the
opaque visibility buffer stores*, not a colour. `next` is the linked-list pointer (`OIT_HEAD_INVALID`
terminates). Eight bytes per node.

**Resources (`15a_VisibilityBufferOIT.cpp`):**

- `pHeadIndexBufferOIT` — one `uint` per pixel, the list head (`OIT_HEAD_INVALID` when empty).
- `pVisBufLinkedListBufferOIT` — the node pool, sized `OIT_MAX_FRAG_COUNT × width × height` (worst case).
- `pGeometryCountBufferOIT` — a single-`uint` atomic allocator ("next free node").
- `pDepthBufferOIT` — a **dummy** depth target so the transparent raster has a depth attachment to bind;
  depth state is **disabled** (all transparent fragments are recorded regardless of opaque depth).
- Memory usage: `TF_RESOURCE_MEMORY_USAGE_GPU_ONLY`; single-sample (`TF_SAMPLE_COUNT_1`) for the OIT
  pass even when the opaque visibility pass is MSAA.

**Clear pass (`Shaders/FSL/OitClear.frag.fsl`):**

- A full-screen pixel shader that resets the atomic counter (`gGeometryCountBuffer[0] = 0`) and writes
  `OIT_HEAD_INVALID` into every pixel's head slot. The sample's OIT clear is a cheap depth-disabled
  full-screen pass.

**Transparent gather (`Shaders/FSL/VisibilityBufferPassTransparentVoid.frag.fsl`):**

```hlsl
uint nodeIdx = 0;
AtomicAdd(gGeometryCountBuffer[0], 1, nodeIdx);                 // claim a node
const uint maxNodeCount = OIT_MAX_FRAG_COUNT * screenSize.x * screenSize.y;
if (nodeIdx < maxNodeCount) {
    uint prevHeadIdx = OIT_HEAD_INVALID;
    uint bufferIdx = screenPos.y * screenSize.x + screenPos.x;
    AtomicExchange(gHeadIndexBufferUAV[bufferIdx], nodeIdx, prevHeadIdx);  // push onto the pixel list
    gVBDepthLinkedListUAV[nodeIdx].triangleData = PACK_VB_DATA(GEOMSET_ALPHA_BLEND, primitiveId);
    gVBDepthLinkedListUAV[nodeIdx].next = prevHeadIdx;
}
clip(-1.0f);                                                    // no colour output
```

This pass has **zero render targets** (`mRenderTargetCount = 0`) and depth disabled. It is a pure
"record geometry ids" pass — the visibility-buffer equivalent of writing the id target, except multiple
ids per pixel are pushed onto a list instead of a single id overwriting. (`...Ret.frag` is the variant
that also returns a value; the geometry-shader variant emits per-primitive.)

**Resolve / shade (`Shaders/FSL/VisibilityBufferShade.frag.fsl`)** — this is the crux and answers the
"how does it blend with the background" question:

1. Decode the opaque visibility id, shade it with `tri_data_to_frag_color` → `OutColor`, record
   `VisDepth = shadedFragment.depth`, `opaqueShaded = 1`.
2. Load the per-pixel head. If the list is empty **and** there was no opaque fragment, output the
   **skybox** colour (this is the "background" where nothing opaque was drawn).
3. If the list is non-empty, walk it up to `OIT_MAX_FRAG_COUNT` nodes. For each node, re-shade that
   transparent triangle with `tri_data_to_frag_color(..., GEOMSET_ALPHA_BLEND)` — **deferred shading of
   the transparent material**, the same evaluator used for opaque.
4. **Manual visibility-buffer depth test:** keep the node only if `nodeColorData.depth > VisDepth`
   (reversed-Z: in front of the opaque surface). This is how transparency respects opaque occlusion
   without a depth buffer write.
5. **Insertion-sort** the kept fragments by depth.
6. **Blend front-to-back over `OutColor`:**
   `OutColor = lerp(OutColor, frag.color, frag.alpha)` and
   `transAlpha = saturate(transAlpha·(1 − frag.alpha) + frag.alpha)`.
7. Output `(OutColor, OutAlpha)`.

So the answer to "how does it blend with the background" is explicit in the code: the shade pass has
already produced the **shaded opaque (or sky) colour** for the pixel; transparency is `lerp`-ed over it
in front-to-back order. The visibility buffer is never asked to blend — it only supplies the opaque
surface, and the transparent layers are composited *on top of the finished opaque image* inside the
same full-screen pass.

**Other The-Forge notes relevant here:**

- `ShadowPassTransparent.frag.fsl` alpha-tests transparent shadow casters — OIT and shadow casting are
  independent; transparent geometry can still cast (alpha-tested) shadows while being OIT-composited.
- The sample also offers a software-VRS mode with a 4×MSAA stencil map and programmable sample
  locations; the OIT pass itself stays 1-sample. This is the "MSAA OIT" dimension this renderer does
  not need (it uses TAA).
- The README mentions an `EnableAOIT` capability flag gated on `RasterOrderViewSupport` — i.e. the
  repository itself recognises ROV as the hardware path for ordered transparency on D3D12.

**Summary for The-Forge:** it is a **deferred, id-based linked-list OIT** that lives inside the
visibility-buffer shade pass. It stores geometry ids (8 B/node), defers material shading to the resolve,
uses a manual depth test against the opaque surface, sorts, and blends over the shaded background.

### 6.2 `D:\Workspace\D3D12_Research` — no OIT

A deferred + mesh-shader + visibility-buffer research renderer (meshlet rasterisation in
`MeshletRasterize.hlsl`, deferred shading, `VisibilityBuffer.hlsli`). The keyword matches for
"order-independent / weighted-blend / A-buffer" were all false positives (generic "a buffer"
comments, `LoadStructure`). **It implements no transparency OIT.** Value to us: a clean reference for
the vis-buffer resolve shape, not for transparency.

### 6.3 `D:\Workspace\glTF-Sample-Renderer` — no OIT

The Khronos sample renderer. **No OIT** (conventional sorted alpha blending only). No value for this
study beyond confirming the baseline.

### 6.4 `D:\Workspace\vk_gltf_renderer` — no OIT

A Vulkan glTF path tracer / rasteriser. The keyword matches were all in the OptiX denoiser and CUDA
interop files (false positives: "a buffer", "denoiser"). **No transparency OIT.** It does contain a
Vulkan ray-tracing path, but that is a different transparency strategy (ray-traced attenuation).

---

## 7. The visibility-buffer question, answered

The task statement raises three concrete worries. Each is addressed directly.

### 7.1 "It's an intermediate opaque buffer — how does transparency blend with the background pixels?"

**It does not blend in the visibility buffer, and it never needed to.** The visibility buffer stores a
single 32-bit id per pixel for the *front-most opaque/masked* surface (`list | job | triangle`; 0 =
empty). Transparency is composited in a **later full-screen pass** against the **already-shaded** image:

- Where an opaque surface was drawn, the background for transparency is that surface's deferred-lit
  colour (plus its refraction-friendly pow2 copy).
- Where nothing opaque was drawn, the background is the sky.

This is the same contract a forward transparent pass has over a deferred frame: transparent geometry is
drawn after opaque lighting into the HDR target with blending. The visibility buffer simply *is* the
opaque producer; it is replaced in the blend chain by "the shaded HDR colour", which exists regardless
of how opaque was produced (deferred G-buffer or direct vis-buffer lighting).

### 7.2 "No G-buffer step — how will transparents work?"

Transparency does not consume the G-buffer today either. The transparent pixel shader forward-shades
its own material (albedo/normal/ORM/emissive samples + refraction against the pow2 opaque colour) and
blends the result. Whether the *opaque* image is produced through a 6-target G-buffer (current
architecture: vis → resolve → G-buffer → deferred) or directly lit from the vis buffer (a possible
future "no G-buffer" variant), the transparency stage is **identical**: shade the transparent clusters,
composite over the lit HDR. So removing the G-buffer step does not affect transparency at all.

The G-buffer is also irrelevant to OIT *storage*: OIT's per-pixel state is its own buffer (a linked
list, a WBOIT accum/reveal pair, or a k-buffer), never the opaque G-buffer.

### 7.3 "Can transparency be stored in the visibility buffer itself?"

**No.** The visibility buffer holds exactly one id per pixel — the front-most opaque fragment, written
by a depth-tested raster (later fragments lose the depth test). It structurally cannot represent the
*multiple* overlapping transparent layers a pixel can have. Transparency must therefore be a **separate
geometry stream** that writes to a separate per-pixel structure (list / accumulation / k-buffer). This
is not a limitation of the approach; it is how every visibility-buffer renderer handles transparency,
including The-Forge.

### 7.4 "If completely unfeasible, do we fall back to clustered + forward lighting?"

**It is feasible** — The-Forge proves it, and this renderer already has every ingredient (vis id
encode/decode, cluster mesh shaders, a full-screen resolve, UAV buffers, atomics, D3D12 ROV). No
fallback to a separate forward-lighting renderer is required. The realistic choice is *which OIT
technique* to run in the transparent stage, not whether transparency can exist at all:

- **Keep the transparent stage as a forward-shaded mesh-shader bucket** (shading happens at gather
  time), and make its blending order-independent — either WBOIT (Phase 1) or ROV-interlock.
- **Or make the transparent stage deferred/id-based** (shading happens in a resolve pass) — the
  linked-list OIT (Phase 2), which is the most faithful to The-Forge and to a fully deferred renderer.

Both keep the opaque path entirely unchanged. "Clustered + forward lighting for everything" is *not*
needed; the opaque path can stay visibility-buffer/deferred while transparency is OIT.

---

## 8. Cluster LOD integration (removing instancing)

The requirement "must work with Cluster LOD, not instanced rendering, since instancing is being removed
entirely" is satisfiable because OIT and Cluster LOD are orthogonal: OIT only needs *a stream of
transparent fragments with enough information to shade and order them*. Cluster LOD already provides
that stream through the same traversal/culling/mesh-shader path as the opaque buckets.

### 8.1 What the transparent cluster bucket needs

1. **Its own traversal bucket.** The base pass already runs per-bucket cluster traversal producing a
   job list (`ClusterJob{instance, globalCluster}`) and a `DispatchMesh` indirect. Add a **transparent**
   bucket (fourth bucket, after opaque/masked) whose job list is built by the same
   `ClusterTraversal`/`ClusterBuildArgs` path, with per-cluster LOD from the cut. This is exactly how
   the masked bucket is added today.
2. **A gather mesh-shader that writes per-pixel state instead of the id target.** The transparent PS
   runs the OIT store step — WBOIT accumulation (`accum`/`revealage` blend targets, no atomics) or a
   list push (`AtomicAdd` node + `AtomicExchange` head, §6.1). It does **not** write the visibility id
   buffer.
3. **Depth handling.** Bind the opaque depth (from the vis pass) with **`DepthRead`** (test against
   opaque, no write, reversed-Z `GREATER_EQUAL`) so fully-occluded transparent clusters are rejected by
   the hardware early. Do **not** depth-test transparent-vs-transparent (no transparent depth write),
   or you reintroduce order dependence / lose front layers. (The-Forge instead records all fragments
   and culls them manually in the resolve; the read-only depth test is cheaper and equivalent for the
   opaque-occlusion case.)
4. **Material identity in the id.** The list/id node must carry enough to reconstruct the fragment in
   the resolve: the same `(jobIndex, triangleIndex)` the opaque vis id uses (job → instance + cluster),
   plus the instance for the material lookup. This is the exact id layout the vis buffer already uses
   (`list:2 | (jobIndex+1):23 | triangleIndex:7`), so the resolve can reuse its reconstruction code.
5. **LOD.** Per-cluster LOD comes from the cut — no per-instance LOD needed. This *removes* the current
   constraint that transparency "stays per-instance because it can be sorted and LOD'd as a whole".

### 8.2 Why the current objection ("cluster order is unordered") disappears

The current code keeps transparency on the instanced path *because* cluster draw order is traversal
order and blending would be order-dependent. **OIT removes exactly this dependency**: with WBOIT the
blend is commutative; with list-OIT the order is reconstructed by depth in the resolve; with ROV the
order is hardware-serialised. So moving the transparent bucket onto the cluster mesh-shader path is
correct *precisely because* the blend becomes order-independent.

### 8.3 Geometry streaming

Transparent clusters are subject to the same residency rules as opaque ones (groups stream in/out by
budget and age). The traversal that requests groups must include the transparent bucket so its clusters
are resident when drawn — i.e. add the transparent bucket to the same `RequestGroup`/residency path.
Because transparency is usually a small fraction of geometry, this is a minor addition to the streaming
working set.

### 8.4 Refraction and streaming interaction

Refraction samples the pow2 opaque colour (a screen-space texture), which is independent of geometry
residency. Deferred list-OIT shades the transparent fragment in the resolve, where the pow2 opaque
colour is available — so refraction keeps working. The only limitation (unchanged from today) is that
transparent-through-transparent refraction is not captured (no ping-pong), which is acceptable for
single-layer glass.

---

## 9. Design space for this renderer and recommendation

### 9.1 Candidate designs scored for *this* renderer

| Design | Memory @1080p | Transparent draws | Exactness | Determinism | Cluster-friendly | Vis-buffer friendly | Refraction | Overall |
|---|---|---|---|---|---|---|---|---|
| **WBOIT** (forward shade + accumulate) | ~21 MB (accum RGBA16F + reveal R16F) | 1 | Approx (poor at high opacity) | Stable | Yes | Yes (orthogonal) | Yes (samples pow2 opaque) | **Phase-1 pick** |
| **Deferred linked-list of ids** (The-Forge) | pool (see §11), worst-case 8·L·W·H·8 B | 1 | Exact ≤ pool+L | Unstable w/ tail blend; stable if fully sorted | Yes | **Yes (id-based, reuses resolve)** | Yes (deferred shade) | **Phase-2 pick (exact)** |
| **MBOIT** (moments) | ~33 MB (4 moments) | 1–2 | Better approx | Stable | Yes | Yes | Yes | Quality approx |
| **ROV k-buffer / interlock** | L·8 B/px (e.g. 4 layers ≈ 66 MB) | 1 | Exact front-L | Stable (ordered) | Yes | Yes | needs careful ordering | Viable, D3D12-specific |
| **Loop32** (depth+colour passes) | `8L+4`/px | **2** | Exact front-L | **Stable** | Yes (2 traversals) | Yes | Yes | Good for TAA determinism |
| **Simple / Spinlock** | `8L+4` / `8L+12` | 1 | Poor / exact | No | Yes | Yes | Yes | Not recommended |

### 9.2 Recommendation

**Ship WBOIT first, then add deferred linked-list OIT as the exact mode, both behind a debug toggle.**

Rationale:

- **WBOIT is the smallest, safest delta and is orthogonal to every architectural change in flight.**
  The transparent clusters keep forward-shading (they already do), the only changes are: draw them with
  a mesh shader instead of the instanced VS (satisfying "remove instancing"), render into
  `accum`+`revealage` with additive/multiplicative blending, and add one full-screen composite that
  blends over the lit HDR. It needs no atomics, no node pool, no sort, no vis-buffer interaction. It is
  robust for the overwhelmingly common case (glass/particles/hair over an opaque world) and is the
  technique the industry ships for exactly those effects.
- **Deferred linked-list OIT is the faithful, exact, "final architecture" solution** and maps directly
  onto what this renderer already has: the vis id `(job, triangle)`, the resolve's vertex reconstruction,
  the cluster mesh-shader gather, and the pow2 opaque colour for refraction. It is the The-Forge design,
  adapted to store 8-byte ids instead of 16-byte colour+depth nodes. It enables per-fragment motion
  vectors (today's transparents have none) and is exact for any overlap.
- **ROV/interlock and Loop32 are alternatives to consider only if** (a) exactness without list memory is
  required (ROV), or (b) frame-to-frame determinism under TAA is paramount (Loop32). Neither is a good
  first step given the cluster double-traversal cost (Loop32) or ROV throughput (interlock).

If a single implementation must be chosen and the scene content is dominated by **single-layer glass /
particles over opaque**, WBOIT alone is sufficient and by far the cheapest. The exact path is worth it
only if dense multi-layer overlap or per-fragment refraction/motion is a real requirement.

### 9.3 Design diagram (recommended target)

```mermaid
flowchart TD
  C["Clear: depth, vis=0, OIT accum/reveal or head-index + node-pool"] --> O["Opaque cluster bucket: vis raster"]
  O --> M["Masked cluster bucket: vis raster + alpha test"]
  M --> R["Visibility Resolve: 6 G-buffers"]
  R --> D["Deferred lighting to HDR"]
  D --> S["Sky to HDR"]
  S --> G["Transparent cluster bucket: gather"]
  G -->|WBOIT| A["accum += w*premul ; reveal *= 1-alpha"]
  G -->|List OIT| L["AtomicAdd node; store id; push head"]
  A --> K["OIT composite: accum/reveal over HDR"]
  L --> K2["OIT resolve: shade ids, depth-cull, sort, blend over HDR"]
  K --> T["TAA/FSR3"]
  K2 --> T
```

The transparent gather can run *earlier* (it does not depend on the opaque image) but the **composite /
resolve must run after Sky and Deferred**, i.e. where `TransparentPassRenderer` runs today.

---

## 10. Implementation plan

Phased so each step is independently verifiable and the instancing removal is not blocked on OIT.

### Phase 0 — plumbing (no behaviour change)

1. Add `Config::m_TransparentTechnique { Forward, WBOIT, ListOit }` and a `--transparent <mode>` flag
   plus an ImGui combo, defaulting to `Forward` until a later gates a switch.
2. Add a transparent **cluster bucket** to the scene bucketisation (`Scene.cpp`) alongside
   opaque/masked: contiguous instance range + its own traversal buffers, so the transparent bucket can
   be traversed and culled by Cluster LOD. Keep the instanced forward draw selectable during the A/B.
3. Add the transparent bucket to geometry streaming's residency/request path (§8.3).

### Phase 1 — WBOIT

4. Declare `g_RG_WBOITAccum` (`RGBA16F`, additive blend) and `g_RG_WBOITReveal` (`R16F`, `ZERO /
   ONE_MINUS_SRC_ALPHA`) in the transparent renderer's `Setup`.
5. Transparent cluster gather: mesh shader reuses the opaque cluster vertex expansion; the PS computes
   `shading()` then WBOIT weight + premultiplied colour → `accum`, alpha → `reveal` (port
   `oitWeighted.frag.glsl`). Depth `DepthRead` against opaque depth, no depth write.
6. OIT composite: full-screen pass reads `accum`/`reveal`, `color = accum/ max(accum.a, ε)`, blends
   over `g_RG_HDRColor` with `InvSrcAlpha/SrcAlpha`.
7. Verify: transparent-only scenes match the forward path where order is unambiguous; WBOIT is stable
   with camera motion; frame time delta measured.

### Phase 2 — deferred linked-list OIT (exact)

8. Declare `g_RG_OITHead` (`R32_UINT` per pixel) and `g_RG_OITNodes` (bounded node pool of
   `TransparentNodeOIT { uint id; uint next; }`), plus a 1-element atomic counter. Clear pass resets
   head to an invalid sentinel and counter to 0.
9. Transparent cluster gather writes ids (The-Forge model): `AtomicAdd` a node, `AtomicExchange` head,
   store `PACK_VIS_ID(GEOMSET_ALPHA_BLEND, jobIndex, triangleIndex)`. No colour output. Depth `DepthRead`.
10. OIT resolve (full-screen, after Sky): re-shade the opaque id (or sky) → `OutColor`; walk the list;
    reconstruct each transparent fragment with the existing vis-resolve reconstruction; shade the
    transparent material (`Forward_PSMain` logic, including refraction against the pow2 opaque colour);
    manual depth test against the opaque surface; insertion-sort; blend front-to-back; write HDR. Option:
    write a motion vector for the front-most transparent fragment.
11. Overflow policy: bounded pool + tail-blend the excess (like the Vulkan sample), or fall back to
    WBOIT accumulation for overflowing pixels. Log the overflow counter.

### Phase 3 — remove the instanced transparent path

12. Once WBOIT (and optionally list-OIT) pass the gates, delete the instanced transparent VS draw and
    the per-instance LOD override (`Config::m_ForcedLOD`) for transparency; the transparent bucket is
    cluster-only. This completes "100% Cluster LOD, no instancing".

### Phase 4 (optional) — quality/alternative modes

13. MBOIT if WBOIT high-opacity error is unacceptable; ROV k-buffer if exact-without-list is wanted;
    Loop32 if TAA determinism matters more than the second traversal.

### Files likely touched

- `src/Scene.cpp` (transparent cluster bucket), `src/Config.{h,cpp}` (mode flag).
- `src/BasePassRenderer.cpp` (`TransparentPassRenderer::Setup/Render`, gather + composite wiring;
  a new resolve renderer or an extension of the existing one).
- `src/shaders/BasePass.hlsl` / a new `Oit*.hlsl` (gather + composite/resolve PS).
- `src/shaders/ClusterVis.hlsl` (transparent gather variant, or a new `OitGather.hlsl`).
- `src/shaders/*.sr` (srrhi bindings for head/node/accum/reveal), `shaders.cfg` (shader IDs).
- `src/Graphics/RHI` bindless/UAV plumbing as needed.
- `docs/` (this document; a follow-up implementation plan).

---

## 11. Memory and performance model

Per-pixel at 1920×1080 (2,073,600 px):

| Technique | Bytes / px | Total (ideal) | Worst-case pool / notes |
|---|---|---|---|
| WBOIT (`accum` RGBA16F + `reveal` R16F) | 10 | ~20.7 MB | fixed; +clear each frame |
| MBOIT (4 moments, 2× RGBA16F) | 16 | ~33.2 MB | fixed |
| ROV/Loop k-buffer, L = 4 (id+colour 8 B) | 32 | ~66 MB | fixed slot array |
| Linked list, node `{id,next}` = 8 B | 8 · depth-complexity | grows with overlap | worst-case `L·W·H·8 B`: L=8 → ~133 MB; use a bounded pool (e.g. 4–8 M nodes = 32–64 MB) + tail-blend |
| Head-index buffer (`uint`/px) | 4 | ~8.3 MB | always needed for list-OIT |
| Opaque vis id (`R32_UINT`) | 4 | ~8.3 MB | unchanged |

Cost notes:

- **WBOIT:** one transparent draw + one composite. The gather shades transparent fragments once, like
  today's forward pass, so the shader cost is comparable; the composite is a trivial full-screen pass.
- **List-OIT:** one transparent *id-only* draw (very cheap PS: a node write + two atomics) + a resolve
  that shades every recorded transparent fragment once. Compared with today's forward pass, shading
  moves from gather to resolve (same total shading work for the front layers, plus helper-lane-free
  shading). The atomic contention is the risk: bound the pool and tail-blend overflow. The resolve's
  insertion sort is tiny (`L` is small, e.g. 8).
- **The dominant new cost is memory traffic** for the list/accum targets and clears, not shading. WBOIT
  is the lightest on both counts.
- **Depth test:** `DepthRead` against opaque depth culls occluded transparents at the raster stage,
  keeping lists/accumulation small in typical scenes.

---

## 12. Risks and open questions

1. **WBOIT high-opacity error.** Dense stacks of near-opaque glass will look wrong (ordering lost).
   Mitigation: MBOIT or list-OIT for those cases; or a per-material choice.
2. **Linked-list atomic contention / overflow.** A per-pixel head atomic plus a global allocator atomic
   at high depth complexity. Mitigation: bounded pool + tail-blend; or per-pixel fixed slots (ROV),
   or per-sample back-off. Measure on worst-case content.
3. **Memory.** Worst-case list pool is large; decide the bounded-pool policy (§2.3 Q4). WBOIT is fixed
   and cheap.
4. **Refraction of transparents.** Not captured by any single-pass technique without ping-pong.
   Accept single-layer glass refraction.
5. **TAA stability.** Tail-blend order (list/simple/spinlock) can flicker frame-to-frame; WBOIT and
   Loop32 are stable; list-OIT is stable when the list is fully sorted (no tail blend). Watch NRD
   signals.
6. **Motion vectors.** Today's transparents write none; list-OIT can, WBOIT cannot (no per-fragment
   depth). Decide whether front-layer motion vectors are required (§2.3 Q3).
7. **Cluster streaming interaction.** The transparent bucket must be part of the residency path;
   otherwise transparent clusters can be non-resident while opaque ones are.
8. **Instancing removal sequencing.** WBOIT/list-OIT are orthogonal to the opaque instancing removal, so
   transparency can move to cluster LOD independently. Do not couple them.

---

## 13. Verification plan

- **Exactness gates (list-OIT, Loop32):** a scene of N overlapping transparent quads at known depths
  must match a CPU-sorted reference within rounding; a "front-most" test where the nearest layer must
  dominate.
- **WBOIT gates:** transparent-over-opaque images stable under camera motion (no popping), and
  background coverage exact (`reveal` = Π(1−α)); compare against the forward path where a single
  unambiguous layer exists (should be ~identical).
- **AB against the current forward transparent pass** at fixed camera (`--no-auto-exposure`,
  `--disable-sampler-feedback`, `--camera-spin` is not reproducible — use a saved pose) with pixel-diff
  counts, per the repository's existing A/B harnesses.
- **Cluster path:** `--cluster-no-culling` must still match the CPU cut for the transparent bucket;
  transparency must render with the instanced path deleted.
- **Performance:** engine GPU timers + PIX event list for the opaque/transparent/OIT/composite scopes;
  regression budget vs the current transparent pass.
- **Correctness under streaming:** a tight `--stream-budget` run must still draw the transparent cut.
- **Validation:** `--rhidebug` 0 D3D12 errors; RenderDoc `verify` hazard check on the new UAVs
  (the head/node buffers are read-by-resolve/written-by-gather, a known hazard call-site pattern).

---

## 14. References

**Reference code read for this study**

- `D:\Workspace\vk_order_independent_transparency` — NVIDIA DesignWorks; seven OIT algorithms (README,
  `oit.h`, `oitRender.cpp`, `Shaders/oit*.frag.glsl`, `oitCompositeDefines.glsl`). The primary survey.
- `D:\Workspace\The-Forge\Examples_3\Unit_Tests\src\15a_VisibilityBufferOIT` — the only candidate repo
  with OIT; a deferred, id-based per-pixel linked list resolved inside the visibility-buffer shade pass
  (`15a_VisibilityBufferOIT.cpp`, `Shaders/FSL/VisibilityBufferPassTransparent*.fsl`,
  `VisibilityBufferShade.frag.fsl`, `OitClear.frag.fsl`, `VisibilityBufferResources.h.fsl`).
- `D:\Workspace\D3D12_Research`, `D:\Workspace\glTF-Sample-Renderer`, `D:\Workspace\vk_gltf_renderer` —
  surveyed; **no OIT**.

**This repository**

- `docs/visibility_buffer_analysis.md` — vis-buffer design; the transparent bucket is explicitly kept
  forward because "it needs sorted blending and refraction reads `g_RG_OpaqueColor`".
- `docs/visibility_buffer_implementation_plan.md`, `docs/clustered-geometry-study.md` — pipeline shapes.
- `src/BasePassRenderer.cpp` (`TransparentPassRenderer`), `src/shaders/BasePass.hlsl`
  (`FORWARD_TRANSPARENT`, refraction), `src/Scene.cpp` (buckets).

**Literature**

- Morgan McGuire, Louis Bavoil. *Weighted Blended Order-Independent Transparency.* JCGT 2(2), 2013.
  <https://jcgt.org/published/0002/02/09/>
- Cedrick Münstermann, Stefan Krumpen, Reinhard Klein, Christoph Peters. *Moment-Based Order-Independent
  Transparency.* Proc. ACM CGIT (i3D) 1(1), 2018. <https://momentsingraphics.de/I3D2018.html>
- Christoph Kubisch. *Order Independent Transparency in OpenGL 4.x.* GTC 2014.
  <http://on-demand.gputechconf.com/gtc/2014/presentations/S4385-order-independent-transparency-opengl.pdf>
- Jason C. Yang, Justin Hensley, Holger Grün, Nicolas Thibieroz. *Real-time concurrent linked list
  construction on the GPU.* EGSR 2010.
- Pyarelal Knowles, Geoff Leach, Fabio Zambetta. *Efficient Layered Fragment Buffer Techniques.*
  OpenGL Insights, 2012.
- Marco Salvi, Karthik Vaidyanathan. *Multi-Layer Alpha Blending.* Intel, 2014.
- Eric Enderton, Erik Sintorn, Peter Shirley, David Luebke. *Stochastic Transparency.* IEEE TVCG 2011.
- Intel. *Adaptive Transparency* / *Order-Independent Transparency Approximation with Pixel
  Synchronization*, 2011–2013.
- Wikipedia. *Order-independent transparency.* (survey/history). <https://en.wikipedia.org/wiki/Order-independent_transparency>
- Microsoft. *Rasterizer-Ordered Views (ROV).* Direct3D 11.3 / 12.
  <https://learn.microsoft.com/en-us/windows/win32/direct3d11/rasterizer-order-views>
