#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""M0 架构扫描器：给定 (LANES_MAX, KP_MAX, BUDGET=MAC 单元数, RQ, MHz, out_buf 形态) 预测 conv 与 BRAM。
可重构 LANES×KP（计划 D2/D3）：每层 tiles = ceil(cout/LANES_MAX)；每 tile 有效 lane = min(LANES_MAX, cout−t·LANES_MAX)；
  KP_tile = min(KP_MAX, BUDGET // lane_eff)（BUDGET = DSP×双乘）；每像素每 tile MAC 拍 = ceil(K/KP_tile)。
其余参数来自位流 B 重标（EngineModel 默认：wdw 9.3 / lfw 12.8 / inw 10.6 / glue 27.8 / drain overhead 12）。
BRAM（tile=36Kb）：w = ceil(LANES_MAX·KMAX_bytes / 2 / 2304) 按 K≤1024 两 lane 共享一块 BRAM18；lb 14.5 tile；AXI 39 tile；out_buf 0（寄存器）或 LANES/2 tile（BRAM）。
用法: python scripts/EngineSweep.py [--lanes 192 --kp 8 --dual 1 --dsp 220 --rq 8 --mhz 100]
"""
import argparse, json, math
ap = argparse.ArgumentParser()
ap.add_argument("--table", default="export/pl_int8_layer_table.json")
ap.add_argument("--lanes", type=int, default=192); ap.add_argument("--kp", type=int, default=8)
ap.add_argument("--dsp", type=int, default=220); ap.add_argument("--dual", type=int, default=1)
ap.add_argument("--rq", type=int, default=8); ap.add_argument("--mhz", type=float, default=100)
ap.add_argument("--kmax", type=int, default=1024); ap.add_argument("--outbuf-bram", action="store_true")
ap.add_argument("--macs", type=float, default=1.01); ap.add_argument("--wdw", type=float, default=9.3)
ap.add_argument("--lfw", type=float, default=12.8); ap.add_argument("--inw", type=float, default=10.6); ap.add_argument("--glue", type=float, default=27.8)
a = ap.parse_args()
t = json.load(open(a.table)); conv = t["convs"]
BUDGET = a.dsp * a.dual
IN_MAX = 57344
mac = px = wdw = lfw = inw = 0.0; lanes_hist = {}
for c in conv:
    P = c["hout"] * c["wout"]; K = c["cin"] * c["k"] ** 2; cout = c["cout"]
    RSi = (c["win"] + 31) & ~31; bytes_ = c["cin"] * c["hin"] * RSi; res = bytes_ <= IN_MAX
    tiles = math.ceil(cout / a.lanes)
    drain_cyc = 0
    for ti in range(tiles):
        lane_eff = min(a.lanes, cout - ti * a.lanes)
        kp = a.kp if c["k"] == 1 else 3          # 3x3 同 ic 平面 tap 落同一 bank（2 口）→ 每拍 3 tap（3×）
        cyc = math.ceil(K / kp)
        mac += P * cyc
        drain_cyc += a.lanes / a.rq + 12   # 排水按硬件 lane 数（空 lane 也排）
        wdw += (2 * K) if c["k"] == 1 else (2 * K * 4 // 3)   # 3x3 k 组 4 槽装 3 tap：字数 ×4/3
        lanes_hist[lane_eff] = lanes_hist.get(lane_eff, 0) + 1
    px += (drain_cyc / tiles + a.glue) * P * tiles
    inw += (bytes_ // 32) if res else (c["cin"] * c["hout"] * (RSi // 32) * tiles if c["k"] == 1 else 0)
    lfw += 0 if (res or c["k"] == 1) else c["cin"] * c["hin"] * (RSi // 32) * tiles
f = 100.0 / a.mhz
ms = dict(mac=mac * a.macs * f / 1e5, px=px * f / 1e5, wdw=wdw * a.wdw * f / 1e5, lfw=lfw * a.lfw * f / 1e5, inw=inw * a.inw * f / 1e5)
bram_w = a.lanes / 4.0                                     # 两 lane 共享一块 BRAM18（K≤1024）→ tile = lanes/4
bram_out = (a.lanes / 2) / 2 if a.outbuf_bram else 0       # 每 lane 1 BRAM18 → /2 tile
bram_total = bram_w + bram_out + 14.5 + 39
util = 1e9 / (sum(ms.values()) * 1e-3) / (a.dsp * 2 * a.mhz * 1e6) * 1e-3 if sum(ms.values()) else 0
print("FIXED GRID LANES=%d KP=%d (=%d MAC, dual=%d → %d DSP) RQ=%d @%.0f MHz" % (a.lanes, a.kp, a.lanes*a.kp, a.dual, a.lanes*a.kp//a.dual, a.rq, a.mhz))
print("  conv predicted %.1f ms  = mac %.1f + px %.1f + wdw %.1f + lfw %.1f + inw %.1f" % (sum(ms.values()), ms["mac"], ms["px"], ms["wdw"], ms["lfw"], ms["inw"]))
dsp_grid = a.lanes * a.kp / a.dual
util = (1.01e9 / (sum(ms.values()) * 1e-3)) / (a.dsp * 2 * a.mhz * 1e6) * 100
print("  BRAM %.1f/140 tiles (w %.1f + out_buf %.1f + lb 14.5 + AXI 39)   fixed grid = %d MAC = %.0f DSP (of %d)   DSP-roofline util %.1f%%" % (
    bram_total, bram_w, bram_out, a.lanes * a.kp, dsp_grid, a.dsp, util))
print("  lane_eff histogram:", dict(sorted(lanes_hist.items())))
