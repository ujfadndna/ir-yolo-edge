#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""LCD 帧存参考实现（单一规格：与 deploy/zynq/ir_infer.cpp 的 lcd_write_gray 打包约定逐位一致）。

帧存约定（应用侧权威）：
  256×192 源图，32 位字存储，每字 2 像素；偶数源列 → 低半字，奇数源列 → 高半字；
  字地址 = 源行×128 + 源列/2，共 24576 字。半字内 RGB565：R5=[15:11] G6=[10:5] B5=[4:0]。
显示约定（PL lcd_frame.v 须一致）：
  ×2 放大 512×384 窗口居中（偏移 144,48）；窗口像素 (wx,wy) → 源 (wx>>1, wy>>1)；
  半字选择 = 源列奇偶 = sxw[1]；RGB565→RGB888 位复制 {v, v[4:2]} / {v, v[5:4]}。
双线性模式（P2）：按 RTL 整数算术镜像——565 三通道分别 (3a+b)>>2，
  out(2i)=(3·p[i]+p[i-1])>>2，out(2i+1)=(3·p[i]+p[i+1])>>2，边界钳位。

用法：
  python lcd_ref.py bin2memh  IN.bin OUT_frame.memh            # 帧存 bin → $readmemh
  python lcd_ref.py expect    IN.bin OUT_expect.memh [--mode nearest|bilinear]
                                                               # 期望面板帧 512×384 RGB888 → $readmemh
  python lcd_ref.py render    IN.bin OUT.png [--mode nearest|bilinear]  # 渲染成 800×480 PNG（人看）
"""
import argparse
import struct
import sys
import numpy as np

WIN_W, WIN_H = 512, 384
PANEL_W, PANEL_H = 800, 480
WIN_X0, WIN_Y0 = 144, 48


def load_words(path):
    return np.fromfile(path, dtype="<u4")


def words_to_rgb888(words):
    """24576 字 → (192,256,3) uint8，按应用打包约定解码 + 位复制。"""
    w = np.asarray(words, dtype=np.uint32).reshape(192, 128)
    lo = (w & 0xFFFF).astype(np.uint16)
    hi = ((w >> 16) & 0xFFFF).astype(np.uint16)
    rgb = np.zeros((192, 256, 3), dtype=np.uint8)
    for dst, half in ((0, lo), (1, hi)):
        r5 = ((half >> 11) & 31).astype(np.uint8)
        g6 = ((half >> 5) & 63).astype(np.uint8)
        b5 = (half & 31).astype(np.uint8)
        rgb[:, dst::2, 0] = (r5 << 3) | (r5 >> 2)
        rgb[:, dst::2, 1] = (g6 << 2) | (g6 >> 4)
        rgb[:, dst::2, 2] = (b5 << 3) | (b5 >> 2)
    return rgb


def words_to_565(words):
    """24576 字 → (192,256,3) uint8 的 5/6/5 原始分量（不位复制），供双线性按 RTL 算术镜像。"""
    w = np.asarray(words, dtype=np.uint32).reshape(192, 128)
    lo = (w & 0xFFFF).astype(np.uint16)
    hi = ((w >> 16) & 0xFFFF).astype(np.uint16)
    out = np.zeros((192, 256, 3), dtype=np.uint8)
    for dst, half in ((0, lo), (1, hi)):
        out[:, dst::2, 0] = (half >> 11) & 31
        out[:, dst::2, 1] = (half >> 5) & 63
        out[:, dst::2, 2] = half & 31
    return out


def expected_frame(words, mode):
    """24576 字 → (384,512,3) uint8 期望面板窗口帧。"""
    if mode == "nearest":
        rgb = words_to_rgb888(words)
        return np.repeat(np.repeat(rgb, 2, axis=0), 2, axis=1)
    if mode == "bilinear":
        c = words_to_565(words).astype(np.int32)
        # 水平：(3·cur+nbr)>>2，偶列取左邻、奇列取右邻
        left = np.concatenate([c[:, :1], c[:, :-1]], axis=1)
        right = np.concatenate([c[:, 1:], c[:, -1:]], axis=1)
        cur2 = np.repeat(c, 2, axis=1)
        nbr = np.stack([np.repeat(left, 2, axis=1), np.repeat(right, 2, axis=1)], axis=0)
        pick = (np.arange(WIN_W) % 2 == 0)[None, :, None]
        h = (3 * cur2 + np.where(pick, nbr[0], nbr[1])) >> 2
        # 垂直：同样规则（行轴）
        up = np.concatenate([h[:1], h[:-1]], axis=0)
        down = np.concatenate([h[1:], h[-1:]], axis=0)
        cur2v = np.repeat(h, 2, axis=0)
        nbrv = np.stack([np.repeat(up, 2, axis=0), np.repeat(down, 2, axis=0)], axis=0)
        pickv = (np.arange(WIN_H) % 2 == 0)[:, None, None]
        v = ((3 * cur2v + np.where(pickv, nbrv[0], nbrv[1])) >> 2).astype(np.uint8)
        # 565 → 888 位复制
        out = np.empty_like(v)
        out[..., 0] = (v[..., 0] << 3) | (v[..., 0] >> 2)
        out[..., 1] = (v[..., 1] << 2) | (v[..., 1] >> 4)
        out[..., 2] = (v[..., 2] << 3) | (v[..., 2] >> 2)
        return out
    raise ValueError(f"unknown mode {mode}")


def render_panel(frame, path):
    """窗口帧 → 800×480 PNG（窗口外黑）。"""
    from PIL import Image
    panel = np.zeros((PANEL_H, PANEL_W, 3), dtype=np.uint8)
    panel[WIN_Y0:WIN_Y0 + WIN_H, WIN_X0:WIN_X0 + WIN_W] = frame
    Image.frombytes("RGB", (PANEL_W, PANEL_H), panel.tobytes()).save(path)


def write_memh(arr, path, width):
    with open(path, "w") as f:
        flat = arr.reshape(-1)
        for i in range(0, flat.size, 8):
            chunk = flat[i:i + 8]
            f.write(" ".join(f"{int(v):0{width}X}" for v in chunk) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["bin2memh", "expect", "render"])
    ap.add_argument("src")
    ap.add_argument("dst")
    ap.add_argument("--mode", default="nearest", choices=["nearest", "bilinear"])
    a = ap.parse_args()
    words = load_words(a.src)
    if words.size != 24576:
        print(f"FAIL expect 24576 words, got {words.size}")
        return 1
    if a.cmd == "bin2memh":
        write_memh(words, a.dst, 8)
    elif a.cmd == "expect":
        frame = expected_frame(words, a.mode).astype(np.uint32)
        packed = (frame[..., 0] << 16) | (frame[..., 1] << 8) | frame[..., 2]
        write_memh(packed, a.dst, 6)
    elif a.cmd == "render":
        render_panel(expected_frame(words, a.mode), a.dst)
    print("OK lcd_ref", a.cmd, a.mode, a.dst)
    return 0


if __name__ == "__main__":
    sys.exit(main())
