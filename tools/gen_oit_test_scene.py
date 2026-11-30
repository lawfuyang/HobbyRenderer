#!/usr/bin/env python3
"""Generate a glTF test scene that mirrors the procedurally generated sphere field of
`D:\\Workspace\\vk_order_independent_transparency` (NVIDIA DesignWorks OIT sample).

The sample builds `numObjects` spheres inside an 8-unit cube (GLOBAL_SCALE = 8, GRID_SIZE = 16),
each with a random centre, radius, colour and alpha, then draws the first `percentTransparent`%
as transparent and the rest as opaque.  This writes the same arrangement as a standard glTF 2.0
asset so it can be loaded with `HobbyRenderer.exe --scene <file>` and used to A/B the OIT paths.

Differences from the C++ sample (deliberate, documented):
  * The RNG is Python's, so the layout is a faithful re-derivation, not bit-identical to the C++ one.
  * Per-sphere colour/alpha is expressed with one material per sphere (baseColorFactor) instead of
    baked vertex colours, so it does not depend on COLOR_0 import support.
  * The unit-sphere geometry is shared (one POSITION/NORMAL/indices accessor); each sphere is a
    node with a uniform-scale transform + its own single-primitive mesh, so the renderer's Cluster
    LOD builder sees many small instances of one sphere shape.

Usage:
  python tools/gen_oit_test_scene.py [--objects 256] [--subdiv 8] [--percent-transparent 75]
                                     [--seed 3625] [--out bin/Scenes/OitTest/spheres.gltf]
"""

import argparse
import base64
import json
import math
import random
import struct
from pathlib import Path

# Sample constants (main.cpp).
GLOBAL_SCALE = 8.0
GRID_SIZE = 16


def make_uv_sphere(subdiv):
    """Unit sphere, Y-up, CCS/CCW outward (glTF front-face convention). Mirrors
    nvutils::createSphereUv(1.0, subdiv*2, subdiv)."""
    stacks = max(2, subdiv)
    slices = max(3, subdiv * 2)
    positions = []
    normals = []
    for i in range(stacks + 1):
        theta = math.pi * i / stacks           # 0 (top) -> pi (bottom)
        sin_t, cos_t = math.sin(theta), math.cos(theta)
        for j in range(slices + 1):
            phi = 2.0 * math.pi * j / slices
            x = sin_t * math.cos(phi)
            y = cos_t
            z = sin_t * math.sin(phi)
            positions.append((x, y, z))
            normals.append((x, y, z))          # unit sphere: normal == position
    row = slices + 1
    tris = []
    for i in range(stacks):
        for j in range(slices):
            a = i * row + j
            b = a + 1
            c = a + row
            d = c + 1
            tris.append((a, c, b))
            tris.append((b, c, d))
    # Force outward (CCW) winding: geometric normal must point away from the origin.
    v0, v1, v2 = positions[tris[0][0]], positions[tris[0][1]], positions[tris[0][2]]
    e1 = (v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2])
    e2 = (v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2])
    nx = e1[1] * e2[2] - e1[2] * e2[1]
    ny = e1[2] * e2[0] - e1[0] * e2[2]
    nz = e1[0] * e2[1] - e1[1] * e2[0]
    cx = (v0[0] + v1[0] + v2[0]) / 3.0
    cy = (v0[1] + v1[1] + v2[1]) / 3.0
    cz = (v0[2] + v1[2] + v2[2]) / 3.0
    if nx * cx + ny * cy + nz * cz < 0.0:
        tris = [(t[0], t[2], t[1]) for t in tris]
    indices = [idx for t in tris for idx in t]
    return positions, normals, indices


def build(args):
    positions, normals, indices = make_uv_sphere(args.subdiv)
    vcount = len(positions)
    icount = len(indices)

    # Pack binary: float32 positions, float32 normals, uint32 indices.
    pos_bytes = b"".join(struct.pack("<3f", *p) for p in positions)
    nrm_bytes = b"".join(struct.pack("<3f", *n) for n in normals)
    idx_bytes = b"".join(struct.pack("<I", i) for i in indices)

    blob = bytearray()
    bv = []

    def add_view(data, target):
        while len(blob) % 4:
            blob.append(0)
        off = len(blob)
        blob.extend(data)
        bv.append({"buffer": 0, "byteOffset": off, "byteLength": len(data), "target": target})
        return len(bv) - 1

    pv = add_view(pos_bytes, 34962)   # ARRAY_BUFFER
    nv = add_view(nrm_bytes, 34962)
    iv = add_view(idx_bytes, 34963)   # ELEMENT_ARRAY_BUFFER

    pmin = [min(p[k] for p in positions) for k in range(3)]
    pmax = [max(p[k] for p in positions) for k in range(3)]

    accessors = [
        {"bufferView": pv, "componentType": 5126, "count": vcount, "type": "VEC3",
         "min": pmin, "max": pmax},                                   # 0 POSITION
        {"bufferView": nv, "componentType": 5126, "count": vcount, "type": "VEC3"},  # 1 NORMAL
        {"bufferView": iv, "componentType": 5125, "count": icount, "type": "SCALAR"},  # 2 indices
    ]

    rnd = random.Random(args.seed)
    u = lambda: rnd.random()

    # radius base mirrors the sample: GLOBAL_SCALE*0.9/GRID_SIZE * (u*scaleWidth + scaleMin)
    scale_min, scale_width = 0.1, 0.9
    base_radius = GLOBAL_SCALE * 0.9 / GRID_SIZE

    n = args.objects
    n_trans = int(round(n * args.percent_transparent / 100.0))
    n_trans = max(0, min(n, n_trans))

    materials = []
    meshes = []
    nodes = []
    for obj in range(n):
        # Consume uniforms in the sample's order: centre xyz, radius, colour rgba.
        cx = (u() - 0.5) * GLOBAL_SCALE
        cy = (u() - 0.5) * GLOBAL_SCALE
        cz = (u() - 0.5) * GLOBAL_SCALE
        radius = base_radius * (u() * scale_width + scale_min)
        r = u(); g = u(); b = u(); a = u()
        # Perceptual colour, exactly as the sample (square .rgb).
        r, g, b = r * r, g * g, b * b

        transparent = obj < n_trans          # sample: first percent are transparent
        if transparent:
            alpha = 0.15 + 0.7 * a          # keep it visibly translucent (0.15..0.85)
        else:
            alpha = 1.0

        mat = {
            "name": f"m{obj}",
            "pbrMetallicRoughness": {
                "baseColorFactor": [round(r, 5), round(g, 5), round(b, 5), round(alpha, 5)],
                "metallicFactor": 0.0,
                "roughnessFactor": 0.35,
            },
            "doubleSided": False,
            "alphaMode": "BLEND" if transparent else "OPAQUE",
        }
        materials.append(mat)
        meshes.append({"name": f"sphere{obj}", "primitives": [
            {"attributes": {"POSITION": 0, "NORMAL": 1}, "indices": 2, "material": obj}]})
        nodes.append({"name": f"o{obj}", "mesh": obj,
                      "translation": [round(cx, 5), round(cy, 5), round(cz, 5)],
                      "scale": [round(radius, 6)] * 3})

    gltf = {
        "asset": {"version": "2.0", "generator": "gen_oit_test_scene.py"},
        "scene": 0,
        "scenes": [{"name": "OitSpheres", "nodes": list(range(n))}],
        "nodes": nodes,
        "meshes": meshes,
        "materials": materials,
        "accessors": accessors,
        "bufferViews": bv,
        "buffers": [{"byteLength": len(blob),
                     "uri": "data:application/octet-stream;base64," + base64.b64encode(bytes(blob)).decode("ascii")}],
    }

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(gltf, indent=1), encoding="utf-8")
    return out, n, n_trans, vcount, icount // 3, len(blob)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--objects", type=int, default=256)
    ap.add_argument("--subdiv", type=int, default=8)
    ap.add_argument("--percent-transparent", type=float, default=75.0)
    ap.add_argument("--seed", type=int, default=3625)
    ap.add_argument("--out", default="bin/Scenes/OitTest/spheres.gltf")
    args = ap.parse_args()
    out, n, n_trans, vcount, tris, blob = build(args)
    print(f"wrote {out}")
    print(f"  objects={n} (transparent={n_trans}, opaque={n - n_trans})")
    print(f"  sphere: {vcount} verts, {tris} tris; binary {blob} bytes")
    print(f"  extents: x/y/z in [-{GLOBAL_SCALE/2}, {GLOBAL_SCALE/2}) units")


if __name__ == "__main__":
    main()
