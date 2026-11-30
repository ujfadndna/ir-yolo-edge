#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ONNX Runtime 评估（FP32 与 INT8-QDQ 通用）。
用法: python scripts/eval_ort.py --onnx X.onnx --imgsz 640 --tag int8-640-ort [--subset 300]
"""
import argparse
import json
import random
import sys
from pathlib import Path

import cv2
import numpy as np
import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))
from decode_ncnn import decode  # noqa: E402
from map_eval import evaluate_mAP50  # noqa: E402


def letterbox(im, new):
    h, w = im.shape[:2]
    r = min(new / h, new / w)
    nh, nw = round(h * r), round(w * r)
    if nh != h or nw != w:
        im = cv2.resize(im, (nw, nh), interpolation=cv2.INTER_LINEAR)
    top = (new - nh) // 2
    bot = new - nh - top
    lef = (new - nw) // 2
    rig = new - nw - lef
    return cv2.copyMakeBorder(im, top, bot, lef, rig, cv2.BORDER_CONSTANT, value=(114, 114, 114))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", required=True)
    ap.add_argument("--imgsz", type=int, default=640)
    ap.add_argument("--data", default="data/ir.yaml")
    ap.add_argument("--subset", type=int, default=300)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--conf", type=float, default=0.25)
    ap.add_argument("--tag", default="")
    args = ap.parse_args()

    import onnxruntime as ort

    cfg = yaml.safe_load(Path(args.data).read_text(encoding="utf-8"))
    root = Path(cfg["path"])
    img_dir = root / cfg["test"]
    lbl_dir = Path(str(img_dir).replace("images", "labels"))
    imgs = sorted(p for p in img_dir.rglob("*") if p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp"})
    rnd = random.Random(args.seed)
    rnd.shuffle(imgs)
    subset = imgs[: args.subset] if args.subset else imgs
    nc = len(cfg["names"])

    so = ort.SessionOptions()
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    ses = ort.InferenceSession(args.onnx, so, providers=["CPUExecutionProvider"])
    iname = ses.get_inputs()[0].name

    predicts, gts, sizes = {}, {}, {}
    for idx, p in enumerate(subset):
        im0 = cv2.imread(str(p))
        H, W = im0.shape[:2]
        stem = p.stem
        lb = letterbox(cv2.cvtColor(im0, cv2.COLOR_BGR2RGB), args.imgsz)
        x = (lb.transpose(2, 0, 1)[None] / 255.0).astype(np.float32)
        out = ses.run(None, {iname: x})[0]
        if out.ndim == 2:
            out = out[None]
        dets = decode(out, imgsz=args.imgsz, orig_w=W, orig_h=H, conf=args.conf)
        predicts[stem] = dets
        lp = lbl_dir / (stem + ".txt")
        lines = []
        if lp.exists():
            for ln in lp.read_text().splitlines():
                if ln.strip():
                    lines.append([float(v) for v in ln.split()])
        gts[stem] = lines
        sizes[stem] = (W, H)
        if (idx + 1) % 100 == 0:
            print(f"  {idx+1}/{len(subset)}", flush=True)

    mAP50, per_class = evaluate_mAP50(predicts, gts, sizes, nc)
    res = {"tag": args.tag, "onnx": args.onnx, "imgsz": args.imgsz, "subset": len(subset),
           "seed": args.seed, "mAP50": round(mAP50, 4), "per_class_ap": per_class}
    print("RESULT " + json.dumps(res, ensure_ascii=False))
    if args.tag:
        outp = Path("docs/metrics") / ("metrics_" + args.tag + ".json")
        outp.parent.mkdir(parents=True, exist_ok=True)
        outp.write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
        print("WROTE", outp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
