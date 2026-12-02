#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""独立裁判 1：ONNX Runtime MatMulInteger 逐位核对模拟器的 int32 累加（65 层 × 随机 int8 输入 × 3 次）。
模拟器: acc = Σ_k w·x（补边填 z_in，zp 修正折进 bias）
ORT:    acc' = Σ_k w·(x − z_in) = acc − z_in·Σ_k w   ⇒ acc = acc' + z_in·Σw   （精确整数恒等）
im2col 为独立实现（显式循环切片），不复用模拟器的 sliding_window。门：每层每像素 int32 逐位相等。
"""
import sys, numpy as np
sys.path.insert(0, "scripts")
import onnxruntime as ort
from onnx import helper, TensorProto, numpy_helper
from pl_int8_sim import PlSim

sim = PlSim()
convs = sim.t["convs"]
snap = {}
class Snap(PlSim):
    def _conv(self, op, keep_acc):
        p = convs[op["param"]]; c0 = p.get("src_ch_off", 0)
        snap[op["param"]] = np.ascontiguousarray(self.view(p["src"])[c0:c0 + p["cin"]]).astype(np.int8)
        super()._conv(op, keep_acc)
s = Snap()

def W_of(p):
    import numpy as np
    K = int(p["K"]); KG = int(p["kg"]); lanes = int(sim.lanes); ws = int(p["wstride"])
    kk = np.arange(K)
    if int(p["k"]) == 1: kg_of, j_of = kk >> 2, kk & 3
    else:
        ic, tap = np.divmod(kk, 9); kg_of = ic * 3 + tap // 3; j_of = tap % 3
    tiles = []
    for t in range(int(p["oc_tiles"])):
        n = min(lanes, int(p["cout"]) - t * lanes)
        blk = sim.w[int(p["w_off"]) + t * ws: int(p["w_off"]) + (t + 1) * ws].reshape(KG, lanes, 4)   # M3 布局
        wt = blk[kg_of[:, None], np.arange(n)[None, :], j_of[:, None]].T
        tiles.append(wt.reshape(n, int(p["cin"]), int(p["k"]), int(p["k"])))
    return np.concatenate(tiles, 0).astype(np.int8)

def ort_conv(x, W, k, s, pad, x_zp):
    k, s, pad, x_zp = int(k), int(s), int(pad), int(x_zp)
    C, H, Wd = (int(v) for v in x.shape)
    xp = np.ascontiguousarray(np.pad(x, ((0, 0), (pad, pad), (pad, pad)), constant_values=x_zp), dtype=np.int8)
    Ho, Wo = (H + 2 * pad - k) // s + 1, (Wd + 2 * pad - k) // s + 1
    cols = np.empty((Ho * Wo, C, k, k), dtype=np.int8); n = 0
    for iy in range(Ho):
        for ix in range(Wo):
            cols[n] = xp[:, iy * s:iy * s + k, ix * s:ix * s + k]; n += 1
    cols = np.ascontiguousarray(cols.reshape(Ho * Wo, C * k * k))
    Wt = np.ascontiguousarray(W.reshape(W.shape[0], C * k * k).T).astype(np.int8)
    g = helper.make_graph([helper.make_node("MatMulInteger", ["A", "B", "az", "bz"], ["Y"])], "mm",
                          [helper.make_tensor_value_info("A", TensorProto.INT8, list(cols.shape)),
                           helper.make_tensor_value_info("B", TensorProto.INT8, list(Wt.shape))],
                          [helper.make_tensor_value_info("Y", TensorProto.INT32, [int(cols.shape[0]), int(Wt.shape[1])])],
                          [numpy_helper.from_array(np.array(x_zp, dtype=np.int8), "az"),
                           numpy_helper.from_array(np.array(0, dtype=np.int8), "bz")])
    sess = None; err = None
    for ov in (13, 12, 11, 10, 9):
        try:
            m = helper.make_model(g, opset_imports=[helper.make_opsetid("", ov)]); m.ir_version = 8
            sess = ort.InferenceSession(m.SerializeToString(), providers=["CPUExecutionProvider"]); break
        except Exception as e:
            err = e
    if sess is None: raise RuntimeError("no MatMulInteger opset: %s" % err)
    return sess.run(["Y"], {"A": cols, "B": Wt})[0]           # [P, cout] int32

rng = np.random.default_rng(0)
fails = 0; n_layers = 0; n_elems = 0; n_ops = 0
minp = sim.tm[sim.t["input"]]
for trial in range(3):
    xin = rng.integers(-128, 128, size=(1, 3, 320, 320), dtype=np.int8)
    s.run(xin[0].astype(np.float32) * minp["scale"] - minp["zp"] * minp["scale"], keep_acc=True)
    for op in sim.t["ops"]:
        if op["op"] != "conv": continue
        p = convs[op["param"]]; i = op["param"]; n_ops += 1
        W = W_of(p); xi = snap[i]
        acc = ort_conv(xi, W, p["k"], p["stride"], p["pad"], p["z_in"]).T.astype(np.int64)      # [cout,P]
        acc = acc + int(p["z_in"]) * W.astype(np.int64).reshape(W.shape[0], -1).sum(1)[:, None]
        for t in range(int(p["oc_tiles"])):
            a_sim = s.last_acc[(i, t)]; n = min(int(sim.lanes), int(p["cout"]) - t * int(sim.lanes))
            a_ort = acc[t * int(sim.lanes):t * int(sim.lanes) + n]
            bad = int((a_sim[:n] != a_ort).sum()); n_elems += a_ort.size; fails += bad
            if bad:
                d = (a_sim[:n] != a_ort)
                print("MISMATCH L%d tile%d: %d/%d acc=%s sim=%s ort=%s" % (i, t, bad, a_ort.size, p["name"], a_sim[:n][d][:3], a_ort[d][:3]))
        if trial == 0: n_layers += 1
print("layers=%d conv_ops=%d trials=3 elems=%d mismatches=%d" % (n_layers, n_ops // 3, n_elems, fails))
print("ORT_CONV_PASS" if fails == 0 else "ORT_CONV_FAIL")
