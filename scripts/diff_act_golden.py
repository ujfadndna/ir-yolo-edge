#!/usr/bin/env python3
"""原生 mock（或板端 dump）act 区 vs 模拟器 golden 的逐张量定位。

用法:
  python scripts/diff_act_golden.py --dump build/act_00820.bin --golden build/golden_00820.npz
按执行顺序（table.ops）列出首个输出不一致的算子——bug 就在它或它的直接上游。
"""
import argparse
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--table", default="export/pl_int8_layer_table.json")
    ap.add_argument("--dump", required=True, help="act 区原始 dump（act_base 起）")
    ap.add_argument("--golden", required=True, help="pl_int8_sim --golden 的 npz")
    args = ap.parse_args()
    t = json.loads(Path(args.table).read_text(encoding="utf-8"))
    g = np.load(args.golden)
    act_base = t["act_base"]
    dump = np.fromfile(args.dump, dtype=np.uint8)
    tm = t["tensors"]

    def view(name):
        m = tm[name]
        rs = m.get("rs", m["w"])
        st = m.get("pstride", m["h"] * rs)
        base = dump[m["addr"] - act_base: m["addr"] - act_base + m["nbytes"]]
        return np.lib.stride_tricks.as_strided(base, shape=(m["c"], m["h"], m["w"]),
                                               strides=(st, rs, 1))

    # tensor -> 产出它的算子（执行序）
    producer = {}
    for i, op in enumerate(t["ops"]):
        k = op["op"]
        if k == "conv":
            producer[t["convs"][op["param"]]["out"]] = i
        elif k in ("add",):
            producer[op["out"]] = i
        elif k in ("concat", "maxpool", "resize"):
            producer[op["out"]] = i

    bad = []
    for name in tm:
        key = "t_" + name.replace("/", "_")
        if key not in g:
            continue
        gv = g[key]
        mv = view(name)
        if gv.shape != mv.shape:
            print(f"SHAPE_MISMATCH {name}: golden {gv.shape} vs dump {mv.shape}")
            continue
        d = np.abs(gv.astype(np.int16) - mv.astype(np.int16))
        n_bad = int((d > 0).sum())
        if n_bad:
            bad.append((producer.get(name, -1), name, n_bad, int(d.max()),
                        tuple(int(x) for x in np.unravel_index(int(d.argmax()), d.shape))))
    bad.sort()
    if not bad:
        print("ACT_ALL_MATCH")
        return 0
    print(f"ACT_MISMATCH tensors={len(bad)}/{len(tm)}")
    print("exec_order tensor                      n_bad     max   first_idx(c,h,w)")
    for eo, name, n, mx, idx in bad[:12]:
        print(f"{eo:10d} {name:28s} {n:7d} {mx:6d}   {idx}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
