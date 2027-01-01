#!/usr/bin/env python3
"""战斗八卦指令菜单（原版四向菱形）的高清图标素材。

原版图标是 DATA.MKF 第 9 块（SPRITEUI）精灵的第 40–43 帧（各 30x30，八边形八卦框 + 深棕圆底 + 符号）：
  40 攻击（剑）、41 仙术（太极）、42 合击（双人）、43 其他（小旗）。
引擎 VIDEO_HDUI_ImageRLE 按 RLE 内容指纹找 <美术包>/<指纹>.png，找不到就退回原版像素放大。
图标用 AI 重画（image-gen skill：gemini-3.1-flash-lite-image，品红底），本脚本只做抠品红底 → RGBA、
裁到内容框、缩放到 240x240（引擎画在 120x120 设计坐标，2 倍超采样）并按指纹写进美术包。

用法: make_battle_icons.py <生成图目录> <输出目录> [--size 240]
生成图命名: hd_40_attack.png / hd_41_magic.png / hd_42_coop.png / hd_43_misc.png
"""
import argparse
import os
import sys

import numpy as np
from PIL import Image

# 指纹 = fnv_key(rle_bytes(DATA.MKF chunk 9 frame i))，与引擎 VIDEO_GPU_HDHash 一致
ICONS = [
    (40, "attack", "71d6b161dc504f3f"),
    (41, "magic", "969b2d1ae014d695"),
    (42, "coop", "743195e720772841"),
    (43, "misc", "4fdc3cb2faf357d3"),
]
MAGENTA = np.array([255.0, 0.0, 255.0])


def cutout(rgb):
    """品红底抠成 RGBA：alpha = 1 - (min(r,b)-g)/255，边缘按 alpha 反解掉品红溢色。"""
    rgb = rgb.astype(np.float32)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    m = np.minimum(r, b) - g                     # 纯品红 255，前景 <= 0
    a = np.clip(1.0 - m / 255.0, 0.0, 1.0)
    a[a < 0.03] = 0.0                            # JPEG 噪点：底色里微弱的品红偏移当透明
    out = np.zeros(rgb.shape[:2] + (4,), dtype=np.float32)
    safe = np.maximum(a, 1e-3)
    out[..., 0] = np.clip((r - (1 - a) * 255.0) / safe, 0, 255)
    out[..., 1] = np.clip(g / safe, 0, 255)
    out[..., 2] = np.clip((b - (1 - a) * 255.0) / safe, 0, 255)
    out[..., 3] = a * 255.0
    out[a == 0] = 0
    return np.clip(out, 0, 255).astype(np.uint8)


def make_icon(src_path, size):
    im = Image.open(src_path).convert("RGB")
    rgba = Image.fromarray(cutout(np.asarray(im)), "RGBA")
    alpha = np.asarray(rgba)[..., 3]
    ys, xs = np.where(alpha > 64)
    if len(xs) == 0:
        raise SystemExit(f"{src_path}: 抠完是空图")
    box = (int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1)
    crop = rgba.crop(box)
    side = max(crop.width, crop.height)
    square = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    square.alpha_composite(crop, ((side - crop.width) // 2, (side - crop.height) // 2))
    return square.resize((size, size), Image.LANCZOS)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("gen_dir", help="AI 生成图目录（hd_<编号>_<名>.png）")
    ap.add_argument("out_dir", help="输出目录（美术包 hd2d 根目录）")
    ap.add_argument("--size", type=int, default=240, help="输出边长，默认 240（原版 30x30 的 8 倍，屏幕 120 的 2 倍）")
    ap.add_argument("--sheet", help="同时把 4 个图标拼成一张预览图（深色底）")
    args = ap.parse_args()
    os.makedirs(args.out_dir, exist_ok=True)
    tiles = []
    for num, name, key in ICONS:
        src = os.path.join(args.gen_dir, f"hd_{num}_{name}.png")
        if not os.path.exists(src):
            raise SystemExit(f"缺少生成图: {src}")
        icon = make_icon(src, args.size)
        dst = os.path.join(args.out_dir, f"{key}.png")
        icon.save(dst)
        tiles.append(icon)
        print(f"{num} {name}: {src} -> {dst}")
    if args.sheet:
        pad, cell = 12, args.size
        sheet = Image.new("RGBA", (cell * 4 + pad * 5, cell + pad * 2), (24, 26, 32, 255))
        for i, t in enumerate(tiles):
            sheet.alpha_composite(t, (pad + i * (cell + pad), pad))
        sheet.convert("RGB").save(args.sheet)
        print("预览:", args.sheet)


if __name__ == "__main__":
    sys.exit(main())
