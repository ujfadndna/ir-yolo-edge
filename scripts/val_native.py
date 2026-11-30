#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Ultralytics 原生 val 统一记录 wrapper（YOLO-T2 Task 3）。
设计: 本脚本不做任何解码/NMS/打分——只调用官方 `YOLO(...).val()`（torch/onnx/ort_int8/ncnn 同一
验证器、同一 letterbox、同一协议 conf=0.001/NMS IoU=0.7/max_det=300，官方 benchmark 的"同一把尺"），
把 DetMetrics 记成统一 JSON（docs/metrics/yolo_t2/<exp>/val_<backend>_<split>.json）。
关键约定:
- 所有后端显式 rect=False（torch 默认 rect=True、非 PT 后端被 validator 强制 False，不统一则互差无前提；
  M3FD 全集 1024×768 尺寸统一，rect 取值不改变 letterbox 结果）。
- 部署阈值口径单独一次 conf=0.25 的 val pass 只取 P/R；mAP 永远用完整 PR 曲线（官方口径）。
- --merge 6to3 只支持 torch 后端：经 model.val(validator=partial(MergeValidator, src_names=...)) 注入
  scripts/eval_model.py 的 MergeValidator（postprocess 前并类）。
- ncnn 原生 val 有已知绑定风险（pyncnn Mat(float32 numpy) 路径，docs/debug-case.md D1-1），
  mAP50<0.2 时打 NCNN_BINDING_SUSPECT 并在 JSON 置 suspect=true，不篡改数字；只在云端 Linux 跑。
用法:
  python scripts/val_native.py --exp R1 --backend torch --weights runs/detect/t2_R1/weights/best.pt --data data/ir_perimeter_block.yaml --split val --imgsz 320
  python scripts/val_native.py --exp W --backend onnx --onnx export/t2_W/ir_yolov8n_fp32.onnx --device cpu
  python scripts/val_native.py --exp R640 --backend torch --weights best.pt --imgsz 640 --merge 6to3 --src-yaml data/ir_block.yaml
"""
import argparse
import json
import sys
import time
from functools import partial
from pathlib import Path

import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))

BACKENDS = ("torch", "onnx", "ort_int8", "ncnn")
PROTOCOL = {"conf": 0.001, "iou": 0.7, "max_det": 300, "rect": False}


def protocol_kwargs():
    """协议三值显式传给 model.val（rect 在 run_pass 单独显式传；不依赖 ultralytics 缺省——版本漂移时记录才不会说谎）。"""
    return {"conf": PROTOCOL["conf"], "iou": PROTOCOL["iou"], "max_det": PROTOCOL["max_det"]}
SUSPECT_MAP50 = 0.2


def val_json_path(out_dir, exp, backend, split):
    return Path(out_dir) / exp / f"val_{backend}_{split}.json"


def is_suspect(backend, mAP50):
    """ncnn 原生 val 的 D1-1 绑定缺陷嫌疑：mAP50 近 0 视为 suspect（只加注记，不改数字）。"""
    return backend == "ncnn" and mAP50 < SUSPECT_MAP50


def merge_validator_kw(src_names):
    """--merge 6to3 的注入参数：eval_model.MergeValidator 经 partial 传入 model.val(validator=...)。"""
    from eval_model import MergeValidator
    names = src_names
    if isinstance(names, dict):
        names = [names[k] for k in sorted(names)]
    return {"validator": partial(MergeValidator, src_names=list(names))}


def _ul_version():
    try:
        import ultralytics
        return ultralytics.__version__
    except Exception:
        return ""


def _split_n_images(data_yaml, split):
    """该 split 的图片数（nt_per_image 是按类计数不是按图，不能用来当 n_images）；yaml 缺失时 0。"""
    try:
        cfg = yaml.safe_load(Path(data_yaml).read_text(encoding="utf-8"))
        d = Path(cfg[split]) if Path(cfg[split]).is_absolute() else Path(cfg["path"]) / cfg[split]
        return len([p for p in d.rglob("*") if p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp"}])
    except (OSError, KeyError):
        return 0


def build_record(exp, backend, model, data, split, imgsz, results, seconds, pr, run_dir,
                 seed=42, suspect=None):
    rd = results.results_dict
    names = results.names
    if isinstance(names, dict):
        names = {int(k): v for k, v in names.items()}
    mAP50 = round(float(rd.get("metrics/mAP50(B)", 0.0)), 4)
    mAP50_95 = round(float(rd.get("metrics/mAP50-95(B)", 0.0)), 4)
    per = {}
    try:
        for i, m in zip(results.box.ap_class_index, results.box.ap50):
            per[str(names[int(i)])] = round(float(m), 4)
    except Exception as e:
        print(f"[WARN] per-class 提取失败: {e}")
    if suspect is None:
        suspect = is_suspect(backend, mAP50)
    return {
        "schema": "yolo_t2_native_val/1",
        "exp": exp, "backend": backend, "model": str(model),
        "data": str(data), "split": split, "imgsz": int(imgsz),
        "protocol": dict(PROTOCOL),
        "mAP50": mAP50, "mAP50_95": mAP50_95,
        "precision": round(float(rd.get("metrics/precision(B)", 0.0)), 4),
        "recall": round(float(rd.get("metrics/recall(B)", 0.0)), 4),
        "per_class_ap": per,
        "pr_at_conf_025": {"precision": pr.get("precision"), "recall": pr.get("recall")},
        "n_images": _split_n_images(data, split), "ultralytics": _ul_version(),
        "seed": int(seed), "seed_note": f"单种子(seed={seed})，存在种子间波动风险",
        "suspect": bool(suspect), "run_dir": str(run_dir), "seconds": round(float(seconds), 1),
    }


def load_model(args):
    from ultralytics import YOLO
    if args.backend == "torch":
        return YOLO(args.weights)
    if args.backend in ("onnx", "ort_int8"):
        return YOLO(args.onnx, task="detect")
    return YOLO(args.model_dir, task="detect")


def run_pass(model, args, conf=None, merge_names=None):
    kw = dict(data=args.data, split=args.split, imgsz=args.imgsz, rect=False,
              plots=not args.no_plots, device=(args.device or None),
              project="runs/val_t2", name=f"{args.exp}_{args.backend}_{args.split}", exist_ok=True)
    kw.update(protocol_kwargs())
    if conf is not None:
        kw["conf"] = conf
    if merge_names is not None:
        kw.update(merge_validator_kw(merge_names))
    return model.val(**kw)


def run_val(args):
    model = load_model(args)
    merge_names = None
    if args.merge:
        merge_names = model.names
    t0 = time.time()
    r = run_pass(model, args, merge_names=merge_names)
    pr_r = run_pass(model, args, conf=0.25, merge_names=merge_names)
    seconds = time.time() - t0
    prd = pr_r.results_dict
    model_ref = args.weights or args.onnx or args.model_dir
    rec = build_record(args.exp, args.backend, model_ref, args.data, args.split, args.imgsz,
                       r, seconds,
                       pr={"precision": round(float(prd.get("metrics/precision(B)", 0.0)), 4),
                           "recall": round(float(prd.get("metrics/recall(B)", 0.0)), 4)},
                       run_dir=f"runs/val_t2/{args.exp}_{args.backend}_{args.split}", seed=args.seed)
    out = val_json_path(args.out_dir, args.exp, args.backend, args.split)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(rec, ensure_ascii=False, sort_keys=True) + "\n", encoding="utf-8")
    pr25 = rec["pr_at_conf_025"]
    print(f"NATIVE_VAL exp={args.exp} backend={args.backend} split={args.split} "
          f"mAP50={rec['mAP50']} mAP50_95={rec['mAP50_95']} "
          f"P@0.25={pr25['precision']} R@0.25={pr25['recall']}")
    if rec["suspect"]:
        print("NCNN_BINDING_SUSPECT (pyncnn Mat(numpy) 绑定缺陷嫌疑，见 docs/debug-case.md D1-1)")
    return rec


def parse_args(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--exp", required=True)
    ap.add_argument("--backend", required=True, choices=list(BACKENDS))
    ap.add_argument("--weights", default="", help="torch 后端: best.pt")
    ap.add_argument("--onnx", default="", help="onnx / ort_int8 后端: onnx 文件")
    ap.add_argument("--model-dir", default="", help="ncnn 后端: <name>_ncnn_model 目录")
    ap.add_argument("--data", default="data/ir_perimeter_block.yaml")
    ap.add_argument("--split", default="val", choices=("val", "test"))
    ap.add_argument("--imgsz", type=int, default=320)
    ap.add_argument("--merge", default="", help="6to3: 仅 torch 后端（旧 6 类模型先并类再评估）")
    ap.add_argument("--src-yaml", default="", help="--merge 时旧类名来源 yaml（如 data/ir_block.yaml）")
    ap.add_argument("--device", default="", help="空 = ultralytics 自选")
    ap.add_argument("--no-plots", action="store_true")
    ap.add_argument("--out-dir", default="docs/metrics/yolo_t2")
    ap.add_argument("--seed", type=int, default=42)
    args = ap.parse_args(argv)
    if args.backend == "torch":
        if not args.weights:
            ap.error("torch 后端需要 --weights")
    elif args.backend in ("onnx", "ort_int8"):
        if args.weights or not args.onnx:
            ap.error("onnx/ort_int8 后端需要 --onnx 且不接受 --weights")
    elif args.backend == "ncnn":
        if args.weights or args.onnx or not args.model_dir:
            ap.error("ncnn 后端需要 --model-dir 且不接受 --weights/--onnx")
    if args.merge:
        if args.backend != "torch":
            ap.error("--merge 只支持 torch 后端")
        if args.merge != "6to3":
            ap.error(f"--merge 只支持 6to3，收到 {args.merge}")
        if not args.src_yaml:
            ap.error("--merge 需要 --src-yaml 提供旧类名")
    return args


def main():
    args = parse_args()
    run_val(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
