#!/usr/bin/env python3
"""比对板端 PlFull 输出与模拟器 golden：逐位一致性 + 解码后 mAP。

板端 out0 与模拟器同口径（fp32 尾部），差异只应来自 ARM 侧 expf/rintf 与 numpy 的浮点尾数，
量级应在 1e-4 以下；若出现整数码级差异说明编排/布局有 bug。
"""
import argparse
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from decode_ncnn import decode
from map_eval import evaluate_mAP50


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--case", default="build/plfull_case")
    ap.add_argument("--board", default="build/plfull_board")
    ap.add_argument("--conf", type=float, default=0.25)
    ap.add_argument("--imgsz", type=int, default=320)
    ap.add_argument("--out", default="")
    args = ap.parse_args()
    case, board = Path(args.case), Path(args.board)
    man = (case / "manifest.txt").read_text(encoding="utf-8").splitlines()
    diffs, exact, missing = [], 0, 0
    pb, pg, sizes = {}, {}, {}
    import yaml
    cfg = yaml.safe_load(Path("data/m3fd_person.yaml").read_text(encoding="utf-8"))
    lbl = Path(cfg["path"]) / "images/test"
    lbl = Path(str(lbl).replace("images", "labels"))
    for line in man:
        if not line.strip():
            continue
        stem, W, H = line.split()
        W, H = int(W), int(H)
        gp = case / (stem + ".out0.npy")
        bp = board / (stem + ".out0.bin")
        if not bp.exists():
            missing += 1
            continue
        g = np.load(gp)
        b = np.fromfile(bp, dtype=np.float32).reshape(g.shape)
        d = float(np.abs(g - b).max())
        diffs.append(d)
        if np.array_equal(g, b):
            exact += 1
        pb[stem] = decode(b, imgsz=args.imgsz, orig_w=W, orig_h=H, conf=args.conf, nc=1)
        pg[stem] = decode(g, imgsz=args.imgsz, orig_w=W, orig_h=H, conf=args.conf, nc=1)
        lp = lbl / (stem + ".txt")
        sizes[stem] = (W, H)
    gts = {}
    for stem in pg:
        lp = lbl / (stem + ".txt")
        gts[stem] = [[float(v) for v in l.split()] for l in lp.read_text().splitlines() if l.strip()] if lp.exists() else []
    mb, _ = evaluate_mAP50(pb, gts, sizes, 1) if pg else (0.0, {})
    mg, _ = evaluate_mAP50(pg, gts, sizes, 1) if pg else (0.0, {})
    res = {"cases": len(diffs), "missing": missing, "bit_exact": exact,
           "out0_max_abs_diff": round(max(diffs), 8) if diffs else None,
           "board_mAP50": round(mb, 4), "sim_mAP50": round(mg, 4),
           "gate_bit_exact_or_lt_1e3": "PASS" if diffs and max(diffs) < 1e-3 else "FAIL"}
    import json
    print("RESULT " + json.dumps(res, ensure_ascii=False))
    if args.out:
        Path(args.out).write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
    return 0 if res["gate_bit_exact_or_lt_1e3"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())