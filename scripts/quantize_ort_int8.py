#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ORT static INT8 (QDQ) 量化：300 张校准（与 ncnn2table 同一校准集来源）。
用法: python scripts/quantize_ort_int8.py --onnx export/ir_yolov8n_fp32.onnx --imgsz 640 --out export/ir_yolov8n_int8_ort-640.onnx
"""
import argparse
import sys
from pathlib import Path

import cv2
import numpy as np
import yaml


def letterbox(im, new):
    h, w = im.shape[:2]
    r = min(new / h, new / w)
    nh, nw = round(h * r), round(w * r)
    if nh != h or nw != w:
        im = cv2.resize(im, (nw, nh), interpolation=cv2.INTER_LINEAR)
    top, bot = (new - nh) // 2, new - nh - (new - nh) // 2
    lef, rig = (new - nw) // 2, new - nw - (new - nw) // 2
    return cv2.copyMakeBorder(im, top, bot, lef, rig, cv2.BORDER_CONSTANT, value=(114, 114, 114))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", required=True)
    ap.add_argument("--imgsz", type=int, default=640)
    ap.add_argument("--data", default="data/ir.yaml")
    ap.add_argument("--n", type=int, default=300)
    ap.add_argument("--out", required=True)
    ap.add_argument("--method", default="minmax", choices=["minmax", "entropy", "percentile"])
    ap.add_argument("--act", default="qint8", choices=["qint8", "quint8"])
    ap.add_argument("--sym-act", action="store_true", help="ActivationSymmetric=True")
    args = ap.parse_args()

    from onnxruntime.quantization import (CalibrationDataReader, CalibrationMethod,
                                          QuantFormat, QuantType, quantize_static)
    cfg = yaml.safe_load(Path(args.data).read_text(encoding="utf-8"))
    root = Path(cfg["path"])
    img_dir = root / cfg["train"]
    imgs = sorted(p for p in img_dir.glob("*.png"))
    import random
    rnd = random.Random(args.seed if hasattr(args, "seed") else 42)
    rnd.shuffle(imgs)
    calib = imgs[: args.n]

    from onnxruntime import InferenceSession
    input_name = InferenceSession(args.onnx, providers=["CPUExecutionProvider"]).get_inputs()[0].name

    class Reader(CalibrationDataReader):
        def __init__(self):
            self.it = iter(calib)

        def get_next(self):
            try:
                p = next(self.it)
            except StopIteration:
                return None
            im0 = cv2.imread(str(p))
            lb = letterbox(cv2.cvtColor(im0, cv2.COLOR_BGR2RGB), args.imgsz)
            x = (lb.transpose(2, 0, 1)[None] / 255.0).astype(np.float32)
            return {input_name: x}

    method = {
        "minmax": CalibrationMethod.MinMax,
        "entropy": CalibrationMethod.Entropy,
        "percentile": CalibrationMethod.Percentile,
    }.get(getattr(args, "method", "minmax"), CalibrationMethod.MinMax)
    quantize_static(
        args.onnx,
        args.out,
        Reader(),
        quant_format=QuantFormat.QDQ,
        activation_type=QuantType.QUInt8 if args.act == "quint8" else QuantType.QInt8,
        weight_type=QuantType.QInt8,
        per_channel=True,
        op_types_to_quantize=["Conv", "MatMul", "Gemm"],
        calibrate_method=method,
        extra_options=({"ActivationSymmetric": True} if args.sym_act else None),
    )
    print("QUANTIZED", args.out, Path(args.out).stat().st_size)
    return 0


if __name__ == "__main__":
    sys.exit(main())
