#!/usr/bin/env python3
"""Repaint map 76 at 4× from the original MAP/GOP silhouettes and material boundaries."""

import argparse
import struct
from pathlib import Path

import numpy as np
from PIL import Image
from scipy import ndimage

from palfmt import read_palettes, rle_decode, rle_key, sprite_frames

SCALE = 4
TILE = 128
SIZE = 17 * TILE
LIQUID = frozenset(range(16, 26))
ROAD = frozenset({*range(0, 4), 5, 12, 13, 20, 23, *range(27, 32), 39, 40, 41,
                  46, 47, 50, 51, 52, 61, *range(65, 74), *range(81, 86), 87,
                  90, 91, 93, 94, 95, 133, 134, 135, 140, 181, 182, 252,
                  279, 281, *range(284, 295)})
STRUCTURES = frozenset({74, 75, 76, 77, 78, 79, 80, 88, 89, *range(96, 100),
                        101, 102, 107, 108, *range(110, 119), *range(120, 133),
                        *range(136, 140), 141, 142, 144, 145})
RIPPLES = frozenset({157, 158, 160, 173, 175, 176, 177, 178, 187, 188, 190, 195,
                     205, 206, 215, 216, 222, 223, 228, 229, 230, 231, 235, 236,
                     245, 246, 249, 254, 255, 256, 260, 261, 262, 263, 264, 265,
                     266, 267, 268, 269, 270, 271, 272, 275})


def mkf_chunk(path, index):
    data = path.read_bytes()
    start, end = struct.unpack_from('<2I', data, 4 * index)
    return data[start:end]


def geometry(tiles, frames):
    palette = np.full((SIZE, SIZE), -1, dtype=np.int16)
    owner = palette.copy()
    for layer in range(2):
        for y in range(128):
            for h in range(2):
                for x in range(64):
                    raw = int(tiles[y, x, h]) >> (16 * layer)
                    number = ((raw & 0xff) | ((raw >> 4) & 0x100)) - layer
                    if number < 0:
                        continue
                    tile = frames[number]
                    px, py = x * 32 + h * 16 - 16, y * 16 + h * 8 - 8
                    left, top = max(0, px), max(0, py)
                    sh, sw = tile.shape
                    sub = tile[top - py:sh, left - px:sw]
                    right, bottom = left + sub.shape[1], top + sub.shape[0]
                    valid = sub >= 0
                    palette[top:bottom, left:right][valid] = sub[valid]
                    owner[top:bottom, left:right][valid] = number
    return palette, owner


def field_hash(x, y, seed):
    a = (x.astype(np.uint32) * np.uint32(0x1f1f1f1f)) ^ (y.astype(np.uint32) * np.uint32(0x45d9f3b)) ^ np.uint32(seed)
    a = (a ^ (a >> 16)) * np.uint32(0x7feb352d)
    a = (a ^ (a >> 15)) * np.uint32(0x846ca68b)
    return ((a ^ (a >> 16)) & 0xffff).astype(np.float32) / 65535


def smooth(lo, hi, a):
    q = np.clip((a - lo) / (hi - lo), 0, 1)
    return q * q * (3 - 2 * q)


def noise(x, y, seed):
    cx, cy = np.floor(x), np.floor(y)
    fx, fy = smooth(0, 1, x - cx), smooth(0, 1, y - cy)
    a = field_hash(cx, cy, seed) * (1 - fx) + field_hash(cx + 1, cy, seed) * fx
    b = field_hash(cx, cy + 1, seed) * (1 - fx) + field_hash(cx + 1, cy + 1, seed) * fx
    return a * (1 - fy) + b * fy


def rock_fractures(x, y, warp):
    u = (x + 1.3 * y) / 17 + (warp - 0.5) * 1.15
    v = (x - 1.9 * y) / 25
    fault = noise(u, v, 481) + (noise(x / 4.7, y / 2.9, 792) - 0.5) * 0.18 - 0.54
    broken = smooth(0.24, 0.62, noise(x / 24, y / 15, 117))
    crack = (1 - smooth(0.012, 0.059, np.abs(fault))) * broken
    lip = smooth(0.018, 0.075, fault) * (1 - smooth(0.085, 0.22, fault)) * broken
    return crack, lip


def mix(low, high, value):
    lo, hi = np.asarray(low, dtype=np.float32), np.asarray(high, dtype=np.float32)
    return lo + value[..., None] * (hi - lo)


def material_fields(palette, owner, colors):
    opaque = palette >= 0
    liquid = np.isin(palette, tuple(LIQUID))
    structures = opaque & ~liquid & np.isin(owner, tuple(STRUCTURES))
    road = opaque & ~liquid & np.isin(owner, tuple(ROAD))
    cliff = opaque & ~(liquid | road | structures)
    top = road | structures
    assert np.all((liquid | top | cliff) == opaque) and liquid.sum() > top.sum() > 0

    # Low liquid occupies the exact original red mask; cliff shade follows the visible face between the two elevations.
    dist_top = ndimage.distance_transform_edt(~top, sampling=(1, 0.78)).astype(np.float32)
    dist_pool = ndimage.distance_transform_edt(~liquid, sampling=(1, 0.78)).astype(np.float32)
    dist_stone = ndimage.distance_transform_edt(liquid, sampling=(1, 0.78)).astype(np.float32)
    fraction = np.clip(dist_top / np.maximum(dist_top + dist_pool, 1) * 1.10, 0, 1)
    components, _ = ndimage.label(cliff, structure=np.ones((3, 3), dtype=bool))
    ledges = np.unique(components[cliff & ndimage.binary_dilation(top, iterations=2)])
    free_rock = cliff & ~np.isin(components, ledges)
    fraction[free_rock] = (1.0 - np.minimum(dist_pool / 6.5, 0.60))[free_rock]
    relief = np.where(top, 0.94, np.where(cliff, 0.80 - 0.57 * fraction, 0.16)).astype(np.float32)
    relief = ndimage.gaussian_filter(relief, 0.95)
    shade = np.clip((colors[np.maximum(palette, 0)].astype(np.float32).mean(axis=2) - 12) / 51, 0, 1)
    wave_glint = np.clip((palette.astype(np.float32) - 19) / 6, 0, 1) * np.isin(owner, tuple(RIPPLES)) * liquid
    # Blur weight maps only across sub-pixel boundaries; source silhouettes determine the visible material.
    labels = (liquid, road, cliff, structures)
    masks = [ndimage.gaussian_filter(m.astype(np.float32), 0.40) for m in labels]
    return opaque, masks, shade, fraction.astype(np.float32), dist_pool, dist_stone, wave_glint.astype(np.float32), relief


def render_patch(x0, y0, width, height, scale, fields):
    _, masks, shade, fraction, dist_pool, dist_stone, glint, _ = fields
    x = x0 + (np.arange(width, dtype=np.float32)[None, :] + 0.5) / scale - 0.5
    y = y0 + (np.arange(height, dtype=np.float32)[:, None] + 0.5) / scale - 0.5
    xx, yy = np.broadcast_arrays(x, y)

    def at(a):
        return ndimage.map_coordinates(a, (yy, xx), order=1, mode='constant', cval=0, prefilter=False)

    broad = noise(x / 74, y / 35, 1749)
    detail = noise(x / 4.1, y / 2.8, 421)
    grain = noise(x / 0.66, y / 0.49, 48) - 0.5
    source = at(shade)

    warp_x = noise(x / 32, y / 12, 667)
    warp_y = noise(x / 46, y / 17, 513)
    phase = y * 1.15 + warp_x * 12.0 + np.sin(x * 0.118 + y * 0.085) * 1.35
    flow = noise(x / 17 + warp_y * 1.7, y / 3.0 + warp_x * 5.2, 131)
    wave_mask = 0.22 + 0.37 * noise(x / 27, y / 10, 396)
    waves = (0.5 + 0.5 * np.sin(phase)) * wave_mask + flow * (1 - wave_mask)
    pool_dist = at(dist_stone)
    feather = 1 - smooth(0, 11, pool_dist)
    surface = 0.17 + broad * 0.23 + flow * 0.19 + waves * 0.28 + grain * 0.075 - feather * 0.16
    liquid = mix((25, 3, 8), (128, 18, 23), np.clip(surface, 0, 1))
    crest = smooth(0.71, 1.0, waves) * smooth(0.27, 0.74, flow)
    ripple = at(glint)
    liquid += (crest * 17 + ripple * (7 + crest * 13))[..., None] * np.asarray([1.0, 0.42, 0.31], np.float32)

    char = noise(x / 21 + (warp_x - 0.5) * 0.9, y / 12, 604)
    crust = noise(x / 2.1, y / 1.2, 905)
    grit = smooth(0.52, 0.89, crust * 0.62 + (grain + 0.5) * 0.38)
    burnt = smooth(0.25, 0.72, char * 0.76 + broad * 0.24)
    reflected = (1 - smooth(0, 14, at(dist_pool))) * (0.30 + 0.70 * flow)
    oxide = smooth(0.42, 0.77, char * 0.60 + warp_y * 0.28 + detail * 0.12)
    crack, lip = rock_fractures(x, y, warp_x)
    stone = 0.17 + 0.12 * broad + 0.17 * detail + 0.23 * grit + 0.25 * lip + 0.15 * source - 0.16 * crack - 0.16 * burnt
    road = mix((16, 13, 14), (102, 84, 70), np.clip(stone, 0, 1))
    road += (oxide * (0.46 + crust * 0.54) + reflected * 0.72)[..., None] * np.asarray([27, 3, -1], np.float32)
    hot_seams = crack * smooth(0.58, 0.84, noise(x / 31, y / 21, 811)) * (0.20 + 0.80 * reflected)
    road += hot_seams[..., None] * np.asarray([31, 6, 2], np.float32)

    # Shade the vertical faces separately so the pool reads below the walkable surface.
    bend = (noise(x / 14, y / 26, 751) - 0.5) * 5.5
    seam = noise((x + bend) / 2.2, y / 19, 876)
    stratum = noise((x + bend) / 5.7, y / 37, 671)
    level = at(fraction)
    falloff = 0.49 - 0.42 * level
    face = falloff + (seam - 0.52) * 0.36 + (stratum - 0.5) * 0.23 + (source - 0.34) * 0.24 + (crust - 0.5) * 0.16
    cliff = mix((15, 9, 12), (91, 70, 60), np.clip(face, 0, 1))
    underglow = smooth(0.43, 0.99, level) * (0.36 + 0.64 * reflected)
    cliff += (underglow * (0.44 + seam * 0.56) + oxide * reflected * 0.32)[..., None] * np.asarray([38, 4, 2], np.float32)

    structure_shade = 0.15 + 0.72 * source + (detail - 0.5) * 0.18 + grit * 0.12 - burnt * 0.13
    structure = mix((16, 12, 13), (111, 91, 69), np.clip(structure_shade, 0, 1))
    structure += (reflected * 0.56 + oxide * 0.30)[..., None] * np.asarray([30, 4, 1], np.float32)
    weights = [at(m) for m in masks]
    covered = sum(weights)
    rgb = sum(im * weight[..., None] for im, weight in zip((liquid, road, cliff, structure), weights))
    rgb /= np.maximum(covered[..., None], 0.0001)
    alpha = np.clip(covered, 0, 1)
    return np.dstack((rgb.clip(0, 255).astype(np.uint8), (alpha * 255 + 0.5).astype(np.uint8)))


def render_depth(cx, cy, fields):
    opaque, masks, _, _, _, _, _, relief = fields
    y, x = cy * TILE, cx * TILE
    sl = np.s_[y:y + TILE, x:x + TILE]
    gy, gx = np.gradient(relief[max(0, y-1):min(SIZE,y+TILE+1), max(0,x-1):min(SIZE,x+TILE+1)])
    offy, offx = int(y > 0), int(x > 0)
    gx, gy = (a[offy:offy + TILE, offx:offx + TILE] for a in (gx, gy))
    xf, yf = np.meshgrid(np.arange(x, x + TILE, dtype=np.float32), np.arange(y, y + TILE, dtype=np.float32))
    rip = masks[0][sl] * 0.035
    nx = -0.67 * gx + np.sin(yf * 0.7 + noise(xf / 24, yf / 12, 627) * 9) * rip
    ny = 0.82 * gy + np.cos(yf * 1.16 + noise(xf / 26, yf / 15, 514) * 8) * rip
    depth = np.where(opaque[sl], 0.32 + 0.36 * relief[sl] + 0.14 * yf / SIZE, 0)
    nz = np.sqrt(np.maximum(0, 1 - nx * nx - ny * ny))
    return (np.clip(np.dstack((nx * 0.5 + 0.5, ny * 0.5 + 0.5, nz * 0.5 + 0.5, depth)), 0, 1) * 255 + 0.5).astype(np.uint8)


def save_pool_effects(sprite, art):
    """Write map-scoped translucent sprite replacements from unpacked MGO sprite 272."""
    frames = sprite_frames(sprite.read_bytes())
    keys = {rle_key(frame) for frame in frames}
    if len(frames) != 24 or len(keys) != len(frames):
        raise ValueError('expected all 24 distinct frames of MGO sprite 272')
    art.mkdir(parents=True, exist_ok=True)
    salt = 0x504F4F4C00000000 + (76 << 32)
    paths = []
    for frame_no, frame in enumerate(frames):
        h, w = rle_decode(frame).shape
        if (w, h) != (29, 18):
            raise ValueError('unexpected MGO sprite 272 frame size')
        y, x = np.mgrid[:h * SCALE, :w * SCALE].astype(np.float32) / SCALE
        x += 0.5 / SCALE
        y += 0.5 / SCALE
        phase = frame_no / len(frames)
        alpha = np.zeros_like(x)
        highlight = np.zeros_like(x)
        for cx, cy, delay, strength in ((10.3, 10.1, 0.0, 1.0), (19.6, 7.8, 0.47, 0.66)):
            t = (phase + delay) % 1.0
            lifetime = smooth(0, 0.16, t) * (1 - smooth(0.41, 1, t))
            dx, dy = x - cx, (y - cy) * 2.45
            distance = np.hypot(dx, dy + np.sin(dx * 0.53 + 2 * np.pi * phase) * 0.42)
            ring = np.exp(-((distance - 1.15 - 5.3 * t) / (0.52 + 0.42 * t)) ** 2)
            angle = np.arctan2(dy, dx)
            reflection = 0.35 + 0.65 * smooth(-0.45, 0.83, np.cos(angle + 1.22))
            crest = ring * lifetime * strength * reflection
            bubble = np.exp(-((dx - t) ** 2 + (dy + 2.4 * t) ** 2) / (0.56 + t))
            cap = bubble * (1 - smooth(0.02, 0.37, t)) * smooth(0, 0.15, t) * strength
            alpha += crest * 0.23 + cap * 0.18
            highlight += crest * 0.56 + cap
        edge = smooth(0.25, 1.75, np.minimum(np.minimum(x, w - x), np.minimum(y, h - y)))
        rgb = mix((102, 13, 18), (201, 49, 51), np.clip(highlight, 0, 1))
        rgba = np.dstack((rgb, np.clip(alpha * edge, 0, 0.38) * 255)).round().astype(np.uint8)
        path = art / f'{rle_key(frame) ^ salt:016x}.png'
        with path.open('xb') as file:
            Image.fromarray(rgba).save(file, format='PNG')
        paths.append(path)
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', type=Path, help='Original game directory containing GOP.MKF and PAT.MKF')
    parser.add_argument('tiles', type=Path, help='Uncompressed map 76 chunk from MAP.MKF')
    parser.add_argument('output', type=Path, help='New map/0076 directory or isolated build target')
    parser.add_argument('--preview', type=Path, help='Write overview and read-slot detail before emitting chunks')
    parser.add_argument('--preview-only', action='store_true')
    args = parser.parse_args()
    if args.preview_only and args.preview is None:
        parser.error('--preview-only requires --preview')
    tiles = np.frombuffer(args.tiles.read_bytes(), '<u4').reshape(128, 64, 2)
    frames = [rle_decode(frame) for frame in sprite_frames(mkf_chunk(args.game / 'Gop.mkf', 76))]
    palette, _ = read_palettes(mkf_chunk(args.game / 'Pat.mkf', 0))
    index, owner = geometry(tiles, frames)
    fields = material_fields(index, owner, palette)
    if args.preview:
        args.preview.mkdir(parents=True, exist_ok=True)
        overview = Image.new('RGBA', (1024, 1024))
        for y in range(0, 16 * TILE, TILE):
            for x in range(0, 16 * TILE, TILE):
                im = Image.fromarray(render_patch(x, y, TILE, TILE, 1, fields)).resize((64, 64), Image.Resampling.LANCZOS)
                overview.paste(im, (x // 2, y // 2))
        overview.save(args.preview / 'rebuilt-map76-overview.png')
        Image.fromarray(render_patch(782, 1664, 1424, 800, SCALE, fields)).save(args.preview / 'rebuilt-map76-load-point.png')
    if args.preview_only:
        return
    args.output.mkdir(parents=True, exist_ok=False)
    (args.output / 'g').mkdir()
    for cy in range(17):
        for cx in range(17):
            im = Image.fromarray(render_patch(cx * TILE, cy * TILE, TILE * SCALE, TILE * SCALE, SCALE, fields))
            im.save(args.output / f'{cx}_{cy}.png', compress_level=3)
            Image.fromarray(render_depth(cx, cy, fields)).save(args.output / 'g' / f'{cx}_{cy}.png', compress_level=3)
    print('Map 76: 289 color chunks and 289 normal/depth chunks generated from the original map')


if __name__ == '__main__':
    main()
