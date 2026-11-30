#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""训练脚本（YOLO-T2 Task 5 参数化）。
默认行为与旧版完全一致（YOLOv8n @ 640, epochs=100, seed=42, device=0, optimizer=auto）；
新增 --model/--seed/--optimizer/--lr0/--momentum/--warmup-bias-lr/--workers/--set KEY=VALUE
用于 R 实验队列（R0/R640 保持 auto 复现旧配方；300ep 下 auto 会按迭代数翻成 SGD，
故 R1/R2/R3/R4 显式钉优化器，保证"相对 R0 只改一个变量"）。
用法: python train/train.py --data data/ir_perimeter_block.yaml --imgsz 320 --batch 64 --epochs 300 --optimizer AdamW --lr0 0.001429 --momentum 0.9 --warmup-bias-lr 0 --set hsv_h=0 --set hsv_s=0 --name t2_R1
      python train/train.py [--resume runs/detect/train/weights/last.pt]
"""
import argparse

OVERRIDE_KEYS = (
    "close_mosaic", "patience", "cos_lr", "mosaic", "mixup", "copy_paste", "cache",
    "hsv_h", "hsv_s", "hsv_v", "degrees", "translate", "scale", "shear", "perspective",
    "flipud", "fliplr", "bgr", "erasing", "multi_scale", "amp", "rect", "deterministic",
    "lrf", "box", "cls", "dfl", "label_smoothing", "warmup_epochs", "warmup_momentum",
)


def parse_value(s):
    """按 int → float → true/false → 字符串 解析 --set 的值。"""
    try:
        return int(s)
    except ValueError:
        pass
    try:
        return float(s)
    except ValueError:
        pass
    low = s.lower()
    if low == "true":
        return True
    if low == "false":
        return False
    return s


def parse_overrides(pairs, allowed=OVERRIDE_KEYS):
    out = {}
    for pair in pairs:
        if "=" not in pair:
            raise SystemExit(f"--set 需要 KEY=VALUE，收到 {pair!r}")
        k, v = pair.split("=", 1)
        if k not in allowed:
            raise SystemExit(f"--set 不支持键 {k!r}（白名单: {','.join(allowed)}）")
        out[k] = parse_value(v)
    return out


def parse_args(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default="data/ir.yaml")
    ap.add_argument("--epochs", type=int, default=100)
    ap.add_argument("--imgsz", type=int, default=640)
    ap.add_argument("--batch", type=int, default=16)
    ap.add_argument("--model", default="yolov8n.pt")
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--optimizer", default="auto")
    ap.add_argument("--lr0", type=float, default=None)
    ap.add_argument("--momentum", type=float, default=None)
    ap.add_argument("--warmup-bias-lr", type=float, default=None, dest="warmup_bias_lr")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--set", action="append", default=[], dest="set_pairs")
    ap.add_argument("--resume", default="")
    ap.add_argument("--name", default="train", help="runs/detect 下的实验目录名")
    args = ap.parse_args(argv)
    args.set = parse_overrides(args.set_pairs)
    return args


def build_train_kwargs(args):
    """默认时等于旧版 11 项 + optimizer:auto；显式超参与 --set 并入。"""
    kw = dict(
        data=args.data,
        imgsz=args.imgsz,
        epochs=args.epochs,
        batch=args.batch,
        device=0,
        seed=args.seed,
        workers=args.workers,
        cache=False,
        project="runs/detect",
        name=args.name,
        plots=True,
        optimizer=args.optimizer,
    )
    for key in ("lr0", "momentum", "warmup_bias_lr"):
        v = getattr(args, key)
        if v is not None:
            kw[key] = v
    kw.update(args.set)
    return kw


def main():
    args = parse_args()

    from ultralytics import YOLO

    if args.resume:
        model = YOLO(args.resume)
        model.train(resume=True)
        return 0
    model = YOLO(args.model)
    model.train(**build_train_kwargs(args))
    return 0


if __name__ == "__main__":
    import sys
    sys.exit(main())
