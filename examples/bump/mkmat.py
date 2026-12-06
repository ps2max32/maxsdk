#!/usr/bin/env python3
"""A material for bump.c from a colour picture and an OpenGL normal map.

    mkmat.py <colour.jpg> <normal_gl.jpg> <out.png> [size] [depth]

Writes one 8-bit grey PNG of size x (2 size + 4) (bump.c decodes it with
<mx/pic.h> and takes the grey value of each pixel as a byte):
  rows 0 .. size-1           the colour texture: indices into the colour palette
  rows size .. 2 size-1      the normal map: indices into the normal palette
  the last 4 rows (4 size bytes, at least 2048):
    bytes 0-767              the colour palette: 256 x R, G, B
    bytes 768-1535           the normal palette: 256 x (x, y, z), each 0-255 for -1..1,
                             x along the texture's u (to the right), y along v (down)

Both palettes are 256 clusters (k-means) of the picture's own colours and
normals. depth (default 1) scales the normals' slopes before that: above 1
the relief looks deeper.

The materials of bump.c are ambientCG's (CC0, https://ambientcg.com):
Bricks113A, PavingStones138 and DiamondPlate008C, 1K-JPG, Color and NormalGL.
"""
import sys

import numpy as np
from PIL import Image


def kmeans(x, k, iters=12, seed=1):
    rng = np.random.default_rng(seed)
    c = x[rng.choice(len(x), k, replace=False)].copy()
    for _ in range(iters):
        # nearest centre, in chunks
        lab = np.empty(len(x), np.int64)
        for s in range(0, len(x), 32768):
            d = ((x[s:s + 32768, None, :] - c[None, :, :]) ** 2).sum(-1)
            lab[s:s + 32768] = d.argmin(1)
        for j in range(k):
            m = lab == j
            if m.any():
                c[j] = x[m].mean(0)
            else:
                c[j] = x[rng.integers(len(x))]
    return c, lab


def main():
    src_c, src_n, out = sys.argv[1:4]
    size = int(sys.argv[4]) if len(sys.argv) > 4 else 512
    depth = float(sys.argv[5]) if len(sys.argv) > 5 else 1.0

    col = np.asarray(Image.open(src_c).convert('RGB').resize((size, size), Image.LANCZOS), np.float64)
    nrm = np.asarray(Image.open(src_n).convert('RGB').resize((size, size), Image.LANCZOS), np.float64)

    # colours: clusters in RGB, the palette sorted by brightness (indices that
    # change little from texel to texel pack better)
    cc, cl = kmeans(col.reshape(-1, 3), 256)
    order = np.argsort(cc @ np.array([0.3, 0.59, 0.11]))
    rank = np.empty(256, np.int64)
    rank[order] = np.arange(256)
    cpal, cidx = cc[order], rank[cl]

    # normals: OpenGL's green is up the picture; here y is down it
    n = nrm.reshape(-1, 3) / 127.5 - 1.0
    n[:, 1] = -n[:, 1]
    n[:, :2] *= depth
    n /= np.linalg.norm(n, axis=1, keepdims=True)
    nc, nl = kmeans(n, 256)
    nc /= np.linalg.norm(nc, axis=1, keepdims=True)
    # sorted by direction round +z, then by tilt
    ang = np.round((np.arctan2(nc[:, 1], nc[:, 0]) + np.pi) / (2 * np.pi) * 16)
    order = np.lexsort((ang, np.round(np.arccos(np.clip(nc[:, 2], -1, 1)) * 8)))
    rank[order] = np.arange(256)
    npal, nidx = nc[order], rank[nl]

    tail = np.zeros(4 * size, np.uint8)
    tail[0:768] = np.clip(np.round(cpal), 0, 255).astype(np.uint8).reshape(-1)
    tail[768:1536] = np.clip(np.round((npal + 1) * 127.5), 0, 255).astype(np.uint8).reshape(-1)
    img = np.concatenate([cidx.reshape(size, size), nidx.reshape(size, size), tail.reshape(4, size)])
    Image.fromarray(img.astype(np.uint8), 'L').save(out, optimize=True)
    err = np.degrees(np.arccos(np.clip((n * nc[nl]).sum(1), -1, 1)))
    print(f'{out}: {size} x {size}, normals within {err.mean():.1f} degrees on average, '
          f'{np.percentile(err, 99):.1f} at most for 99 %')


if __name__ == '__main__':
    main()
