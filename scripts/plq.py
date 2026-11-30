#!/usr/bin/env python3
"""PL int8 引擎的定点数学（gemmlowp/TFLite 口径）。

导出器与模拟器共用这一份实现——两边必须逐位一致，否则"逐位精确对拍"是空话。
硬件侧（accel/conv_engine.cpp）按同样的整数运算实现，不允许出现浮点。

约定：激活逐张量非对称（scale, zp），权重逐通道对称（zp=0）。
zp 修正全部离线折进 bias_eff 与 zp_out，所以引擎内部的整数数学与 zp=0 时完全相同。
"""
import numpy as np

I32_MIN, I32_MAX = -(1 << 31), (1 << 31) - 1


def quantize_multiplier(m: float):
    """把正实数 m 拆成 Q31 乘子 + 2 的幂移位：m ≈ q * 2^-31 * 2^shift。"""
    if m <= 0:
        return 0, 0
    shift = 0
    while m < 0.5:
        m *= 2.0
        shift -= 1
    while m >= 1.0:
        m /= 2.0
        shift += 1
    q = int(round(m * (1 << 31)))
    if q == (1 << 31):
        q >>= 1
        shift += 1
    return q, shift


def srdhmul(a: np.ndarray, b: np.ndarray) -> np.ndarray:
    """SaturatingRoundingDoublingHighMul: round(a*b / 2^31)，半值远离零，int32 饱和。

    注意除法必须**向零截断**（C/C++ 整数除法语义），不是 Python 的 floor。
    ab+nudge 落在 (-2^31, 0) 时 floor 给 -1、截断给 0，差一个码——会破坏与硬件的逐位一致。
    """
    ab = a.astype(np.int64) * b.astype(np.int64)
    nudge = np.where(ab >= 0, 1 << 30, 1 - (1 << 30))
    num = ab + nudge
    mag = np.abs(num) // (1 << 31)
    r = np.where(num >= 0, mag, -mag)
    return np.clip(r, I32_MIN, I32_MAX).astype(np.int32)


def rounding_divide_by_pot(x: np.ndarray, exponent: np.ndarray) -> np.ndarray:
    """TFLite RoundingDivideByPOT：除以 2^exponent，余数过半进位（负数阈值 +1）。"""
    exponent = np.asarray(exponent, dtype=np.int64)
    mask = (np.int64(1) << exponent) - 1
    rem = x.astype(np.int64) & mask
    thr = (mask >> 1) + np.where(x < 0, 1, 0)
    return ((x.astype(np.int64) >> exponent) + np.where(rem > thr, 1, 0)).astype(np.int32)


def multiply_by_qm(x: np.ndarray, q: np.ndarray, shift: np.ndarray) -> np.ndarray:
    """x * (q * 2^-31 * 2^shift)，全整数路径。shift>0 先左移（int32 饱和）。"""
    q = np.asarray(q, dtype=np.int32)
    shift = np.asarray(shift, dtype=np.int64)
    left = np.maximum(shift, 0)
    right = np.maximum(-shift, 0)
    xs = np.clip(x.astype(np.int64) << left, I32_MIN, I32_MAX).astype(np.int32)
    hi = srdhmul(xs, q)
    return np.where(right > 0, rounding_divide_by_pot(hi, right), hi).astype(np.int32)


def requantize(acc: np.ndarray, bias: np.ndarray, q: np.ndarray, shift: np.ndarray,
               zp_out: int) -> np.ndarray:
    """int32 累加值 → int8 码。acc/bias 形状 (..., C)，q/shift 形状 (C,) 或标量。"""
    v = acc.astype(np.int64) + np.asarray(bias, dtype=np.int64)
    v = np.clip(v, I32_MIN, I32_MAX).astype(np.int32)
    out = multiply_by_qm(v, q, shift).astype(np.int64) + np.asarray(zp_out, dtype=np.int64)
    return np.clip(out, -128, 127).astype(np.int8)


def act_domain(lo: float, hi: float):
    """非对称逐张量：把 [lo,hi] 映到 int8 全量程 [-128,127]。"""
    span = max(hi - lo, 1e-8)
    scale = span / 255.0
    zp = int(np.clip(round(-lo / scale) - 128, -128, 127))
    return float(scale), zp


def silu_lut(s_in: float, zp_in: int, s_out: float, zp_out: int) -> np.ndarray:
    """256 项 int8→int8 查找表，把 SiLU 折进卷积的 requant 排出阶段。

    输入码 q 属于卷积输出中间域，输出码属于 SiLU 输出域（下游消费方需要的域）。
    """
    q = np.arange(-128, 128, dtype=np.float64)
    x = (q - zp_in) * s_in
    y = x / (1.0 + np.exp(-x))
    return np.clip(np.round(y / s_out) + zp_out, -128, 127).astype(np.int8)