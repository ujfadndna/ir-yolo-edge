#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""导出 ONNX（static，raw 输出，图内不做 NMS）→ <out-dir>/ir_yolov8n_fp32<suffix>.onnx

opset 12（默认）：板端数值对拍（A2）与 ncnn 转换用的主导出。
opset 13（--opset 13 --suffix _os13）：给 ORT INT8 逐通道量化用。反量化节点的 axis 属性要求 opset ≥ 13，
    opset 12 导出的模型量化后 onnxruntime 会报 "Unrecognized attribute: axis for operator DequantizeLinear"。
用法: python export/export_onnx.py --weights <best.pt> --imgsz 320 --out-dir export320n [--opset 13 --suffix _os13]
"""
import argparse
import shutil
from pathlib import Path


def onnx_out_name(suffix=""):
    """输出文件名；后缀用于区分不同 opset 的导出（如 _os13）。"""
    return "ir_yolov8n_fp32%s.onnx" % suffix


def parse_args(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--weights", default="runs/detect/train/weights/best.pt")
    ap.add_argument("--imgsz", type=int, default=640)
    ap.add_argument("--out-dir", default="export")
    ap.add_argument("--no-simplify", action="store_true")
    ap.add_argument("--suffix", default="")
    ap.add_argument("--opset", type=int, default=12)
    args = ap.parse_args(argv)
    if args.opset < 12:
        ap.error("--opset 必须 ≥ 12")
    return args


def main():
    args = parse_args()
    Path(args.out_dir).mkdir(parents=True, exist_ok=True)
    from ultralytics import YOLO
    m = YOLO(args.weights)
    p = m.export(format="onnx", opset=args.opset, imgsz=args.imgsz, dynamic=False, simplify=not args.no_simplify)
    src = Path(p)
    dst = Path(args.out_dir) / onnx_out_name(args.suffix)
    if src.resolve() != dst.resolve():
        shutil.copy2(src, dst)
    print("EXPORTED", dst)
    return 0


if __name__ == "__main__":
    import sys
    sys.exit(main())
