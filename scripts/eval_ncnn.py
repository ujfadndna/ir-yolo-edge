#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ncnn 推理评估（FP32/INT8 通用，加载方式相同）。
用法: python scripts/eval_ncnn.py --param P --bin B --imgsz 640 [--subset 300] [--tag fp32-640]
预处理: letterbox 640/320 (pad=114) + RGB + /255（与 ncnn2table mean=[0,0,0] norm=[255,255,255] pixel=RGB 一致）
旧 6 类模型按 3 类标注评估: 加 --merge 6to3 --src-yaml data/ir.yaml（raw 输出先并类再解码，与 eval_model.py 同一映射）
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
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "scripts"))
from class_merge import load_names, merge_raw_6to3  # noqa: E402
from decode_ncnn import decode  # noqa: E402
from map_eval import evaluate_mAP50  # noqa: E402


def letterbox(im, new):
    h, w = im.shape[:2]
    r = min(new / h, new / w)
    nh, nw = round(h * r), round(w * r)
    if nh != h or nw != w:
        im = cv2.resize(im, (nw, nh), interpolation=cv2.INTER_LINEAR)
    top = (new - nh) // 2
    bottom = new - nh - top
    left = (new - nw) // 2
    right = new - nw - left
    out = cv2.copyMakeBorder(im, top, bottom, left, right, cv2.BORDER_CONSTANT, value=(114, 114, 114))
    return out


def parse_args(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--param", required=True)
    ap.add_argument("--bin", required=True)
    ap.add_argument("--data", default="data/ir.yaml")
    ap.add_argument("--imgsz", type=int, default=640)
    ap.add_argument("--subset", type=int, default=300)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--conf", type=float, default=0.25)
    ap.add_argument("--tag", default="")
    ap.add_argument("--out", default="")
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--merge", default="", help="6to3: 旧 6 类模型的输出先并成 3 类（person/vehicle/lamp）再解码")
    ap.add_argument("--src-yaml", default="data/ir.yaml", help="--merge 时旧类名的来源 yaml（按类名映射，不认 id）")
    args = ap.parse_args(argv)
    if args.merge not in ("", "6to3"):
        ap.error(f"--merge 只支持 6to3，收到 {args.merge}")
    return args


def decode_merged(raw, imgsz, orig_w, orig_h, conf, src_names=None):
    """src_names 非空时先把 (1,4+nc,N) raw 输出并成 3 类再解码；为 None 即原行为。"""
    if src_names:
        raw = merge_raw_6to3(raw, src_names)
    return decode(raw, imgsz=imgsz, orig_w=orig_w, orig_h=orig_h, conf=conf)


def main():
    args = parse_args()

    import ncnn

    src_names = None
    if args.merge:
        src_names = load_names(args.src_yaml)
        print(f"merge {args.merge}: {args.src_yaml} names={src_names} -> 3 类")

    cfg = yaml.safe_load(Path(args.data).read_text(encoding="utf-8"))
    root = Path(cfg["path"])
    tdir = Path(cfg["test"])
    img_dir = tdir if tdir.is_absolute() else root / tdir
    lbl_dir = Path(str(img_dir).replace("images", "labels"))
    imgs = sorted(p for p in img_dir.rglob("*") if p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp"})
    rnd = random.Random(args.seed)
    rnd.shuffle(imgs)
    subset = imgs[: args.subset] if args.subset else imgs
    nc = len(cfg["names"])

    net = ncnn.Net()
    net.opt.use_vulkan_compute = False
    net.opt.num_threads = int(args.threads)  # 大核机器默认线程数会自旋争抢（208 核实测 load 70+）
    if net.load_param(args.param) != 0:
        print("[FAIL] load_param", args.param)
        return 1
    if net.load_model(args.bin) != 0:
        print("[FAIL] load_model", args.bin)
        return 1
    predicts, gts, sizes = {}, {}, {}
    lat = []
    for idx, p in enumerate(subset):
        im0 = cv2.imread(str(p))
        H, W = im0.shape[:2]
        stem = p.stem
        lb = letterbox(cv2.cvtColor(im0, cv2.COLOR_BGR2RGB), args.imgsz)
        mat_in = ncnn.Mat.from_pixels(
            lb.tobytes(), ncnn.Mat.PixelType.PIXEL_RGB, lb.shape[1], lb.shape[0]
        )
        mat_in.substract_mean_normalize([], [1 / 255.0] * 3)  # /255，与 ncnn2table norm 一致
        with net.create_extractor() as ex:
            ex.input("in0", mat_in)
            _, out = ex.extract("out0")
        import numpy as _np
        raw = _np.array(out)[None, ...]
        t0 = cv2.getTickCount()
        dets = decode_merged(raw, imgsz=args.imgsz, orig_w=W, orig_h=H, conf=args.conf, src_names=src_names)
        lat.append((cv2.getTickCount() - t0) / cv2.getTickFrequency() * 1000)
        predicts[stem] = dets
        lp = lbl_dir / (stem + ".txt")
        lines = []
        if lp.exists():
            for ln in lp.read_text().splitlines():
                if ln.strip():
                    lines.append([float(v) for v in ln.split()])
        gts[stem] = lines
        sizes[stem] = (W, H)
        if (idx + 1) % 50 == 0:
            print(f"  {idx+1}/{len(subset)}", flush=True)

    mAP50, per_class = evaluate_mAP50(predicts, gts, sizes, nc)
    res = {"tag": args.tag, "param": args.param, "imgsz": args.imgsz, "subset": len(subset),
           "seed": args.seed, "mAP50": round(mAP50, 4), "per_class_ap": per_class,
           "merge": args.merge or None,
           "decode_ms_avg": round(float(np.mean(lat)), 2)}
    print("RESULT " + json.dumps(res, ensure_ascii=False))
    if args.out:
        Path(args.out).write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
