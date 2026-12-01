#!/usr/bin/env python3
"""导出 conv_engine 的逐层 csim 对拍向量（按引擎实际看到的 DDR 布局：NCHW + 行对齐 stride）。

输入取自模拟器跑真实图片的中间张量，所以这是"整网级联下"的逐层对拍，不是随机数。
"""
import argparse
import struct
import sys
from pathlib import Path

import cv2
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pl_int8_sim import PlSim
from pl_quant_export import letterbox


def pack_rows(arr, c, h, w):
    rs = (w + 31) // 32 * 32
    out = np.zeros(c * h * rs, dtype=np.int8)
    for ch in range(c):
        for r in range(h):
            out[(ch * h + r) * rs:(ch * h + r) * rs + w] = arr[ch, r]
    return out


def pad32(b):
    n = (len(b) + 31) // 32 * 32
    return np.concatenate([b, np.zeros(n - len(b), dtype=np.int8)])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default="data/m3fd_person/images/test/00437.png")
    ap.add_argument("--table", default="export/pl_int8_layer_table.json")
    ap.add_argument("--params", default="export/pl_int8_params.npz")
    ap.add_argument("--out", default="build/engine_vectors.bin")
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--only-k", type=int, default=0)
    args = ap.parse_args()

    sim = PlSim(args.table, args.params)
    im = cv2.imread(args.image)
    lb = letterbox(cv2.cvtColor(im, cv2.COLOR_BGR2RGB), 320)
    x = (lb.transpose(2, 0, 1)[None] / 255.0).astype(np.float32)
    sim.run(x)
    z = np.load(args.params)
    blob = z["param_blob"]
    lanes = sim.lanes

    convs = sim.t["convs"]
    if args.only_k:
        convs = [c for c in convs if c["k"] == args.only_k]
    if args.limit:
        convs = convs[: args.limit]
    recs = []
    for p in convs:
        sm, dm = sim.tm[p["src"]], sim.tm[p["out"]]
        cin, cout = p["cin"], p["cout"]
        hin, win, h, w = p["hin"], p["win"], p["hout"], p["wout"]
        pad_c = p["oc_tiles"] * lanes
        ch_off = p.get("src_ch_off", 0)
        am = p.get("acc_mode", 0)
        inb = pad32(pack_rows(sim.view(p["src"])[ch_off:ch_off + cin], cin, hin, win))
        if am == 1:
            # out 槽存期望的 int32 部分和：引擎按 像素p→字g(8 lane×32b) 布局写 256 位字
            pb = np.concatenate([sim.partial[(p["acc_key"], t)].T.astype(np.int32) for t in range(p["oc_tiles"])])
            outb = pb.tobytes()
            pad_n = (len(outb) + 31) // 32 * 32
            outb = np.concatenate([np.frombuffer(outb, dtype=np.uint8),
                                   np.zeros(pad_n - len(outb), dtype=np.uint8)])
        else:
            outb = pad32(pack_rows(sim.view(p["out"]), cout, h, w))
        wt = pad32(sim.w[p["w_off"]:p["w_off"] + p["oc_tiles"] * p["wstride"] * p["K"]])
        psz = 3 * 4 * pad_c + 256
        prm = pad32(blob[p["param_off"]:p["param_off"] + psz])
        wp = np.concatenate([wt, prm])          # 引擎只有一个 wp 口：权重在前、参数在后
        hdr = struct.pack("<16i", cin, cout, hin, win, h, w, p["k"], p["stride"], p["pad"],
                          p["oc_tiles"], int(p["has_silu"]), p["z_in"], p["z_mid"], p["z_out"],
                          len(inb) // 32, am)
        recs.append((p["name"], hdr, inb, wp, outb, len(wp) // 32, len(outb) // 32, len(wt)))
    with open(args.out, "wb") as f:
        f.write(struct.pack("<I", len(recs)))
        for name, hdr, inb, wp, outb, nw, no, poff in recs:
            f.write(hdr)
            f.write(struct.pack("<3i", nw, no, poff))
            f.write(inb.tobytes()); f.write(wp.tobytes()); f.write(outb.tobytes())
    print(f"ENGINE_VECTORS={len(recs)} -> {args.out} ({Path(args.out).stat().st_size} bytes)")


if __name__ == "__main__":
    main()