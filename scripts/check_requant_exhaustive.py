#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""独立裁判 2：按 accel/pl_requant.h 逐行转写 RTL 语义，对 scripts/plq.py 的 requantize 做核对。
覆盖：65 层全部真实 (bias, q31, shift, z_out) × acc 样本（随机 int32 范围 + 饱和边界 + 2 的幂边界）。
并量化与 gemmlowp floor 语义（RoundingDivideByPOT）的差异——RTL 注释明言用向零截断，负数近零差一码，这里把差异计数并验证全为 ±1。
"""
import sys, json, numpy as np
sys.path.insert(0, "scripts")
from plq import requantize
I32MAX, I32MIN = np.int64(2**31 - 1), np.int64(-2**31)
def sat32(v):
    return np.clip(v, I32MIN, I32MAX).astype(np.int64)
def rtl_requant(acc, bias, q31, shift, zp_out):
    acc, bias, q31, shift = (np.asarray(a, np.int64) for a in (acc, bias, q31, shift))
    x = sat32(acc.astype(np.int64) + bias)
    ls = np.maximum(shift, 0); rs = np.maximum(-shift, 0)
    xs = sat32(x << ls)
    ab = xs * q31
    nudge = np.where(ab >= 0, np.int64(1 << 30), np.int64(1) - np.int64(1 << 30))
    num = ab + nudge
    mag = np.abs(num) >> 31
    h = sat32(np.where(num >= 0, mag, -mag))
    r = h.copy()
    m = rs > 0
    if m.any():
        mask = (np.int64(1) << rs[m]) - np.int64(1)
        hm = h[m]; rem = hm & mask; thr = (mask >> 1) + np.where(hm < 0, 1, 0)
        r[m] = (hm >> rs[m]) + (rem > thr)
    o = r + zp_out
    return np.clip(o, -128, 127).astype(np.int8)
def gemmlowp_requant(acc, bias, q31, shift, zp_out):
    """gemmlowp: SaturatingRoundingDoublingHighMul(a,b) = sat32(RoundingDivideByPOT(a*b,31)); RoundingDivideByPOT(x,n) = (x + 2^(n-1) - (x<0)) >> n (floor)"""
    acc, bias, q31, shift = (np.asarray(a, np.int64) for a in (acc, bias, q31, shift))
    x = sat32(acc + bias); ls = np.maximum(shift, 0); rs = np.maximum(-shift, 0); xs = sat32(x << ls)
    ab = xs * q31
    nudge = np.where(ab >= 0, np.int64(1 << 30), np.int64(1) - np.int64(1 << 30))   # gemmlowp: (1 - (1 << 30)) for negative
    h = sat32((ab + nudge) >> 31)                                                   # C++ 算术右移 = floor
    r = np.where(rs > 0, (h + (np.int64(1) << (rs - 1)) - (h < 0)) >> rs, h)
    return np.clip(r + zp_out, -128, 127).astype(np.int8)

t = json.load(open("export/pl_int8_layer_table.json")); z = np.load("export/pl_int8_params.npz")
bias, q31, shift = z["bias"], z["q31"], z["shift"]
rng = np.random.default_rng(1)
edges = np.array([0, 1, -1, 2**30, -2**30, 2**31 - 1, -2**31, 2**30 - 1, -2**30 + 1, 1 << 20, -(1 << 20), 127, -128, 2**24, -2**24], np.int64)
mis_rtl = 0; mis_gml = 0; gml_diffs = set(); n = 0
for p in t["convs"]:
    po = p["p_off"]; c = p["cout"]; z_out = p["z_mid"] if not p["has_silu"] else -128  # silu 层输出经 LUT，这里只比 requant 本体（zp_out 参数）
    zp_out = p["z_mid"]
    acc = np.concatenate([rng.integers(-2**31, 2**31, size=20000, dtype=np.int64), edges])
    for oc in range(c):
        b, q, sh = bias[po + oc], q31[po + oc], shift[po + oc]
        a_ref = requantize(acc[None, :], np.array([b]), np.array([q]), np.array([sh]), zp_out)[0]
        a_rtl = rtl_requant(acc, b, q, sh, zp_out)
        a_gml = gemmlowp_requant(acc, b, q, sh, zp_out)
        bad = int((a_ref != a_rtl).sum()); mis_rtl += bad; n += acc.size
        if bad: print("RTL≠plq L%d oc%d q=%d sh=%d: %d mismatches e.g. acc=%s plq=%s rtl=%s" % (p["name"], oc, q, sh, bad, acc[a_ref != a_rtl][:3], a_ref[a_ref != a_rtl][:3], a_rtl[a_ref != a_rtl][:3]))
        d = (a_ref.astype(np.int16) - a_gml.astype(np.int16)); mis_gml += int((d != 0).sum()); gml_diffs |= set(np.abs(d[d != 0]).tolist())
print("channels checked=%d  samples=%d  plq≠RTL mismatches=%d  plq≠gemmlowp mismatches=%d  |diff| set=%s" % (
    sum(p["cout"] for p in t["convs"]), n, mis_rtl, mis_gml, sorted(gml_diffs)))
print("REQUANT_RTL_MATCH" if mis_rtl == 0 else "REQUANT_RTL_MISMATCH")
print("gemmlowp deviation: %.4f%% of samples, all |Δ|∈%s (RTL 用向零截断，gemmlowp 用 floor——设计上已知)" % (100.0 * mis_gml / n, sorted(gml_diffs)))
