#!/usr/bin/env python3
"""Bakes the Film Sims 3D recipes (bionz-x-research mods/film_sims/film_recipes_3d.py)
into 33^3 float32 RGBA tables for Core Image's CIColorCubeWithColorSpace (sRGB,
red fastest, then green, then blue) plus looks.json.
usage: gen_looks.py <bionz-x-research> <out-dir>"""
import json, sys
from pathlib import Path
import numpy as np
repo, out = Path(sys.argv[1]), Path(sys.argv[2])
sys.path[:0] = [str(repo / "mods/film_sims"), str(repo / "apps/lut-converter")]
import film_recipes_3d as f

N = 33
ax = np.linspace(0.0, 1.0, N)
b, g, r = np.meshgrid(ax, ax, ax, indexing="ij")          # r varies fastest
grid = np.stack([r, g, b], axis=-1)
looks = []
for name in f.list_recipes_3d():
    if name.startswith("Stock"):
        continue
    rgb = f.evaluate_recipe_3d(grid, f.RECIPES_3D[name])
    rgba = np.concatenate([rgb, np.ones(rgb.shape[:-1] + (1,))], axis=-1).astype("<f4")
    lid = name.lower().replace(" ", "-")
    (out / f"{lid}.cube33").write_bytes(rgba.tobytes())
    looks.append({"id": lid, "name": name, "size": N, "mono": bool(f.RECIPES_3D[name].monochrome)})
(out / "looks.json").write_text(json.dumps(looks, indent=1, ensure_ascii=False))
print(len(looks), "looks")
