#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""数据集完整性校验（验收门）。
用法: python scripts/check_dataset.py --yaml data/ir.yaml
全部断言通过 exit 0；任何失败打印 [FAIL] 并 exit 1。
断言: 8:1:1(±5%) / 每图有 label / cls∈[0,len(names)-1] / bbox∈[0,1] / yaml 一致 / 各 split ≥2 类
Ruling(2026-11-23): 空标签(负样本图)允许 ≤2%，超限报错 —— M3FD 可能有零标注图。
类别数跟随 yaml 的 names（6 类 ir.yaml 与并类后的 3 类 ir_perimeter.yaml 通用）。
"""
import argparse
import sys
from pathlib import Path

import yaml

IMG_EXT = {".jpg", ".jpeg", ".png", ".bmp"}


def check_split(img_dir: Path, lbl_dir: Path, names, split: str, errors, stats, person=False):
    imgs = sorted(p for p in img_dir.rglob("*") if p.suffix.lower() in IMG_EXT) if img_dir.exists() else []
    lbls = {p.stem: p for p in lbl_dir.rglob("*.txt")} if lbl_dir.exists() else {}
    stats[split] = len(imgs)
    if not imgs:
        errors.append(f"{split}: 无图像 ({img_dir})")
        return
    missing = [p.stem for p in imgs if p.stem not in lbls]
    if missing:
        errors.append(f"{split}: {len(missing)} 图无 label (如 {missing[0]})")
    cls_seen = set()
    empty = 0
    for p in imgs:
        lp = lbls.get(p.stem)
        if lp is None:
            continue
        lines = [ln for ln in lp.read_text(encoding="utf-8").strip().splitlines() if ln.strip()]
        if not lines:
            empty += 1
            continue
        for ln in lines:
            parts = ln.split()
            if len(parts) != 5:
                errors.append(f"{split}/{p.stem}: 行格式错误 '{ln[:40]}'")
                continue
            c = int(float(parts[0]))
            vals = [float(x) for x in parts[1:]]
            if not (0 <= c < len(names)):
                errors.append(f"{split}/{p.stem}: cls={c} 超范围 (names={len(names)})")
            if not all(0.0 <= v <= 1.0 for v in vals):
                errors.append(f"{split}/{p.stem}: bbox 越界 {vals}")
            cls_seen.add(c)
    # person-only：背景帧（无行人）是合法负样本，放宽空标签上限；类别覆盖只需 ≥1
    empty_limit = 0.60 if person else 0.02
    if empty > empty_limit * len(imgs):
        errors.append(f"{split}: 空 label {empty}/{len(imgs)} 超过 {empty_limit:.0%}")
    min_cls = 1 if person else 2
    if len(cls_seen) < min_cls:
        errors.append(f"{split}: 类别覆盖不足 ({len(cls_seen)} 类)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--yaml", default="data/ir.yaml")
    ap.add_argument("--no-ratio", action="store_true",
                    help="跳过 8:1:1 比例断言（lamp 过采样等 split 比例不同的变体用），其余校验照跑")
    ap.add_argument("--person", action="store_true",
                    help="person-only 单类口径（nc=1 自动启用）：允许背景帧、类别覆盖 ≥1")
    args = ap.parse_args()
    yp = Path(args.yaml)
    if not yp.exists():
        print(f"[FAIL] 找不到 {yp}（数据尚未下载/转换）")
        return 1
    cfg = yaml.safe_load(yp.read_text(encoding="utf-8"))
    errors = []
    for k in ("path", "train", "val", "test", "names"):
        if k not in cfg:
            errors.append(f"yaml 缺少键 {k}")
    names = cfg.get("names") or []
    if isinstance(names, dict):
        names = [names[k] for k in sorted(names)]
    if not names:
        errors.append(f"names 为空: {cfg.get('names')}")
    if cfg.get("nc") is not None and cfg["nc"] != len(names):
        errors.append(f"nc={cfg['nc']} 与 names {len(names)} 类不一致")
    if errors:
        print("\n".join(f"[FAIL] {e}" for e in errors))
        return 1
    root = Path(cfg["path"])

    def sdir(v):
        p = Path(v)
        return p if p.is_absolute() else root / p

    def ldir(v):
        return Path(str(sdir(v)).replace("images", "labels"))

    stats = {}
    person = args.person or len(names) == 1
    for split in ("train", "val", "test"):
        check_split(sdir(cfg[split]), ldir(cfg[split]), names, split, errors, stats, person=person)
    total = sum(stats.values())
    if total and not args.no_ratio:
        for split, want in (("train", 0.80), ("val", 0.10), ("test", 0.10)):
            p = stats.get(split, 0) / total
            if abs(p - want) > 0.05:
                errors.append(f"{split} 占比 {p:.3f} 偏离 {want}±0.05 (stats={stats})")
    print(f"counts: {stats} total={total} names={names}")
    if errors:
        print("\n".join(f"[FAIL] {e}" for e in errors))
        return 1
    print("[PASS] dataset check ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
