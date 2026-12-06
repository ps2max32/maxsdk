#!/usr/bin/env python3
"""The wall of displace.c from a colour picture and a height map.

    mkwall.py <colour.jpg> <displacement.jpg> <out.png>

Writes one 8-bit grey PNG, 512 wide (displace.c decodes it with <mx/pic.h>
and takes the grey value of each pixel as a byte):
  rows 0-511      the colour texture, 512 x 512: indices into the colour palette
  rows 512-1023   the detail normal map, 512 x 512: indices into the slope palette
  rows 1024-1026  bytes 0-767: the colour palette (256 x R, G, B);
                  768-1279: the slope palette (256 x du, dv, each 128 + 127 x
                  slope / max); 1280-1281: max x 100000 (16 bits, low first)
  rows 1027-1058  the heights, 128 x 128 (0 the joints, 255 the stones'
                  faces), row after row

The palettes are 256 clusters (k-means) of the picture's colours and of the
detail's slopes. The heights are the displacement map averaged over 8 x 8
pixels (the wall's grid has 128 points per repeat of the texture) and
stretched to 0-255: the stones' shape, which VU1 makes geometry. The detail
is what that leaves out: the displacement map (stretched alike) less the
heights interpolated between the grid's points; its slopes are in heights
(0-1) per texel of the 512 x 512 texture, so that displace.c scales them
with the stones' height of the frame.

The material is ambientCG's (CC0, https://ambientcg.com): Bricks113A,
1K-JPG, Color and Displacement.
"""
import sys

import numpy as np
from PIL import Image


def kmeans(x, k, iters=12, seed=1):
    rng = np.random.default_rng(seed)
    c = x[rng.choice(len(x), k, replace=False)].copy()
    for _ in range(iters):
        lab = np.empty(len(x), np.int64)
        for s in range(0, len(x), 32768):
            d = ((x[s:s + 32768, None, :] - c[None, :, :]) ** 2).sum(-1)
            lab[s:s + 32768] = d.argmin(1)
        for j in range(k):
            m = lab == j
            c[j] = x[m].mean(0) if m.any() else x[rng.integers(len(x))]
    return c, lab


def main():
    src_c, src_h, out = sys.argv[1:4]
    col = np.asarray(Image.open(src_c).convert('RGB').resize((512, 512), Image.LANCZOS), np.float64)
    cc, cl = kmeans(col.reshape(-1, 3), 256)
    order = np.argsort(cc @ np.array([0.3, 0.59, 0.11]))
    rank = np.empty(256, np.int64)
    rank[order] = np.arange(256)
    cpal, cidx = cc[order], rank[cl]

    full = np.asarray(Image.open(src_h).convert('L').resize((1024, 1024), Image.LANCZOS), np.float64)
    h = full.reshape(128, 8, 128, 8).mean((1, 3))
    lo, hi = np.percentile(h, 1), np.percentile(h, 99.5)
    h = np.clip((h - lo) / (hi - lo), 0, 1)
    full = (full - lo) / (hi - lo)

    # the detail at 512 x 512: the full map less the grid's heights,
    # interpolated (bilinear, repeating) between its points
    f512 = full.reshape(512, 2, 512, 2).mean((1, 3))
    x = (np.arange(512) + 0.5) / 4.0 - 0.5  # texel centres in grid points
    i0 = np.floor(x).astype(int)
    fx = x - i0
    a, b = i0 % 128, (i0 + 1) % 128
    rows = h[a] * (1 - fx)[:, None] + h[b] * fx[:, None]
    low = rows[:, a] * (1 - fx)[None, :] + rows[:, b] * fx[None, :]
    det = f512 - low
    du = (np.roll(det, -1, 1) - np.roll(det, 1, 1)) / 2
    dv = (np.roll(det, -1, 0) - np.roll(det, 1, 0)) / 2
    g = np.stack([du.reshape(-1), dv.reshape(-1)], 1)
    gc, gl = kmeans(g, 256)
    gmax = np.abs(gc).max()

    tail = np.zeros(3 * 512, np.uint8)
    tail[:768] = np.clip(np.round(cpal), 0, 255).astype(np.uint8).reshape(-1)
    tail[768:1280] = np.clip(np.round(128 + 127 * gc / gmax), 0, 255).astype(np.uint8).reshape(-1)
    m = int(round(gmax * 100000))
    tail[1280], tail[1281] = m & 0xFF, m >> 8
    img = np.concatenate([cidx.reshape(512, 512).astype(np.uint8), gl.reshape(512, 512).astype(np.uint8),
                          tail.reshape(3, 512), np.round(h * 255).astype(np.uint8).reshape(32, 512)])
    Image.fromarray(img, 'L').save(out, optimize=True)
    print(f'{out}: {img.shape[1]} x {img.shape[0]}, slopes up to {gmax:.4f} a texel')


if __name__ == '__main__':
    main()
