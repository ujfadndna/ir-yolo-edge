#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""预处理契约的整数参考实现（单一规格的第一处实现；RTL 与板端 C++ 须与此逐字节一致）。

契约（计划第 4 节）：
  输入 256×192，每样本 uint16 小端，Y14 = v >> 2
  统计 min/max = 整帧 Y14 的最小/最大值
  窗口 lo = min；gain = round(65280 / range)；range < 64 则 gain = 0；首帧 lo=0, gain=4
  映射 p = ((Y14 - lo，负数取 0) × gain) >> 8，钳位到 [0, 255]
  几何 源坐标 s = 0.8·i - 0.1 = (8i - 1) / 10；小数权重取 Q8；双线性分两步，各舍入一次
  输出 320×320×3，RGB 交错，三通道同值，上下各 40 行填 114
"""
from dataclasses import dataclass

import numpy as np

W_IN, H_IN = 256, 192
W_OUT, H_OUT = 320, 320
CONTENT_H = 240
PAD_ROWS = 40
PAD_VALUE = 114
FLAT_RANGE = 64
GAIN_FULL = 255 << 8

# Q8 小数权重 round(d × 25.6)，d 为 (8i - 1) mod 10
W_Q8 = [round(d * 256 / 10) for d in range(10)]


@dataclass
class PreprocResult:
    rgb: np.ndarray  # (320, 320, 3) uint8
    min14: int
    max14: int
    lo: int
    gain: int


def y14_from_yuy2(raw, width=W_IN):
    raw = bytes(raw)
    if len(raw) == 0 or len(raw) % (2 * width):
        raise ValueError(f"expect a multiple of {2 * width} bytes, got {len(raw)}")
    return np.frombuffer(raw, dtype="<u2").reshape(-1, width) >> 2


def pack_yuy2(y14):
    return (np.asarray(y14, dtype=np.uint16) << 2).astype("<u2").tobytes()


def frame_stats(y14):
    y14 = np.asarray(y14)
    return int(y14.min()), int(y14.max())


def window_from_stats(min14, max14):
    rng = int(max14) - int(min14)
    return int(min14), 0 if rng < FLAT_RANGE else round(GAIN_FULL / rng)


def map_window(y14, lo, gain):
    v = np.maximum(np.asarray(y14, dtype=np.int32) - int(lo), 0) * int(gain)
    return np.minimum(v >> 8, 255).astype(np.uint8)


def _axis(n_out, n_in):
    s = 8 * np.arange(n_out) - 1
    neg = s < 0
    i0 = np.where(neg, 0, s // 10)
    w = np.where(neg, 0, np.array(W_Q8)[np.where(neg, 0, s % 10)]).astype(np.int32)
    i1 = np.minimum(i0 + 1, n_in - 1)
    return i0, i1, w


def bilinear_contract(img8):
    img8 = np.asarray(img8, dtype=np.uint8)
    x0, x1, wx = _axis(W_OUT, W_IN)
    inter = ((img8[:, x0].astype(np.int32) * (256 - wx)
              + img8[:, x1].astype(np.int32) * wx + 128) >> 8).astype(np.uint8)
    y0, y1, wy = _axis(CONTENT_H, H_IN)
    wy = wy[:, None]
    return ((inter[y0].astype(np.int32) * (256 - wy)
             + inter[y1].astype(np.int32) * wy + 128) >> 8).astype(np.uint8)


def letterbox_rgb(content8):
    content8 = np.asarray(content8, dtype=np.uint8)
    out = np.full((H_OUT, W_OUT, 3), PAD_VALUE, dtype=np.uint8)
    out[PAD_ROWS:PAD_ROWS + CONTENT_H] = content8[:, :, None]
    return out


def preproc(raw_yuy2, lo=None, gain=None):
    y = y14_from_yuy2(raw_yuy2)
    min14, max14 = frame_stats(y)
    if lo is None:
        lo, gain = window_from_stats(0, 0x3FFF)
    rgb = letterbox_rgb(bilinear_contract(map_window(y, lo, gain)))
    return PreprocResult(rgb, min14, max14, int(lo), int(gain))
