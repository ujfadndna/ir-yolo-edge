#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Phase 1 解析模型：零拟合预测 conv 各层周期。参数全部来自实测（100MHz NNLS 分解 rms 0.44ms）：
    macs  1.01 拍/MAC（csynth II=1 + 板测确认）
    drain 拍/像素 = LANES/RQ + 12（II=1 流水，迭代延迟 13）
    glue  27.8 拍/像素（像素环入口/出口 FSM）
    wdw    9.3 拍/权重字（12-02 F1 tile-major 长突发后重标；旧两层环 36.3）
    lfw   12.8 拍/行装填字（12-02 F4 扁平化后重标；旧 30.4）
    inw   10.6 拍/预载字（12-02 F5 扁平化后重标；旧 14.7）
  校准：位流 A 板测 361.2 vs 模型 359.8（−0.4%）；位流 B 重标后逐层 rms 0.26ms（build/instrument/PROOF.md）
几何来自 export/pl_int8_layer_table.json（含 oc_tiles），LANES/RQ 可覆盖以评估候选。
用法: python scripts/EngineModel.py [--lanes 64 --rq 4 --wdw 36.3 --lfw 30.4] [--csv 板测CSV 对比]
"""
import argparse, json, math
ap = argparse.ArgumentParser()
ap.add_argument("--table", default="export/pl_int8_layer_table.json")
ap.add_argument("--lanes", type=int, default=None); ap.add_argument("--rq", type=int, default=None)
ap.add_argument("--macs", type=float, default=1.01); ap.add_argument("--drain-overhead", type=float, default=12)
ap.add_argument("--glue", type=float, default=27.8); ap.add_argument("--wdw", type=float, default=9.3)
ap.add_argument("--lfw", type=float, default=12.8); ap.add_argument("--inw", type=float, default=10.6)
ap.add_argument("--csv", default=None)
a = ap.parse_args()
t = json.load(open(a.table)); conv = t["convs"]
LANES = a.lanes or t["lanes"]; RQ = a.rq or 4
IN_MAX, PB_MAX = 57344, 192
drain = LANES / RQ + a.drain_overhead
rows = []
for i, c in enumerate(conv):
    P = c["hout"] * c["wout"]; K = c["cin"] * c["k"] ** 2
    t_ = math.ceil(c["cout"] / LANES) if a.lanes else c["oc_tiles"]
    RSi = (c["win"] + 31) & ~31; bytes_ = c["cin"] * c["hin"] * RSi; res = bytes_ <= IN_MAX
    inw = (bytes_ // 32) if res else (c["cin"] * c["hout"] * (RSi // 32) * t_ if c["k"] == 1 else 0)
    lfw = 0 if (res or c["k"] == 1) else c["cin"] * c["hin"] * (RSi // 32) * t_
    parts = dict(mac=a.macs * P * t_ * K, px=(drain + a.glue) * P * t_, wdw=a.wdw * 2 * K * t_, lfw=a.lfw * lfw, inw=a.inw * inw)
    rows.append(dict(i=i, ms=sum(parts.values()) / 1e5, parts={k: v / 1e5 for k, v in parts.items()}, P=P, t=t_, K=K, res=res))
tot = sum(r["ms"] for r in rows)
agg = {k: sum(r["parts"][k] for r in rows) for k in rows[0]["parts"]}
print("EngineModel: LANES=%d RQ=%d tiles=%d px-visits=%d  → conv predicted %.1f ms" % (
    LANES, RQ, sum(r["t"] for r in rows), sum(r["P"] * r["t"] for r in rows), tot))
print("  buckets: " + "  ".join("%s=%.1f" % (k, v) for k, v in agg.items()))
if a.csv:
    raw = open(a.csv, "rb").read().replace(b"\x00", b"").decode("utf-8", "replace"); meas = {}
    for l in raw.splitlines():
        q = [x.strip() for x in l.strip().split(",")]
        if len(q) == 11 and q[0].isdigit(): meas[int(q[0])] = float(q[8])
    if meas:
        errs = [(r["i"], meas[r["i"]], r["ms"]) for r in rows if r["i"] in meas]
        totm = sum(m for _, m, _ in errs)
        rel = [abs(m - p) / m for _, m, p in errs]
        print("  vs board %s: measured %.1f ms, model %.1f ms (Δ %+.1f%%); per-layer |err| mean %.1f%% max %.1f%% (L%d)" % (
            a.csv, totm, sum(p for _, _, p in errs), 100 * (sum(p for _, _, p in errs) - totm) / totm,
            100 * sum(rel) / len(rel), 100 * max(rel), max(range(len(rel)), key=lambda k: rel[k]) if rel else -1))
print("  top-8 predicted layers:")
for r in sorted(rows, key=lambda r: -r["ms"])[:8]:
    print("    L%-2d k%d t=%d %5dx%-3d res=%d  %6.2f ms  [%s]" % (r["i"], conv[r["i"]]["k"], r["t"], conv[r["i"]]["hout"], conv[r["i"]]["wout"], r["res"], r["ms"],
          " ".join("%s=%.1f" % (k, v) for k, v in r["parts"].items())))
