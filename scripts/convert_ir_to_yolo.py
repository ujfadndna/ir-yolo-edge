#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""M3FD COCO → YOLO 转换 + 8:1:1 划分（seed 42）。
输入: data/raw/m3fd/{ir/<png>, instances_default.json}
输出: data/m3fd/{images,labels}/{train,val,test} + data/ir.yaml
类别: COCO id1..6 → YOLO 0..5（names 按 COCO id 排序 = [Bus, Car, Lamp, Motorcycle, People, Truck]）
"""
import argparse
import json
import random
import shutil
import sys
from pathlib import Path

import yaml


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--raw", default="data/raw/m3fd")
    ap.add_argument("--out", default="data/m3fd")
    ap.add_argument("--yaml", default="data/ir.yaml")
    ap.add_argument("--seed", type=int, default=42)
    args = ap.parse_args()
    raw, out = Path(args.raw), Path(args.out)
    coco = json.loads((raw / "instances_default.json").read_text(encoding="utf-8"))
    cats = sorted(coco["categories"], key=lambda c: c["id"])
    names = [c["name"] for c in cats]
    idmap = {c["id"]: i for i, c in enumerate(cats)}
    imgdir = raw / "ir"
    probe = imgdir / "00000.png"
    if not probe.exists():
        nested = list(imgdir.rglob("00000.png"))
        if not nested:
            print("[FAIL] 找不到 ir 图片（先运行 download_ir_dataset.py）")
            return 1
        imgdir = nested[0].parent
    anns = {}
    for a in coco["annotations"]:
        anns.setdefault(a["image_id"], []).append(a)
    id2file = {im["id"]: im for im in coco["images"]}
    ids = sorted(id2file.keys())
    rnd = random.Random(args.seed)
    rnd.shuffle(ids)
    n = len(ids)
    ntr, nva = round(n * 0.8), round(n * 0.1)
    splits = {"train": ids[:ntr], "val": ids[ntr:ntr + nva], "test": ids[ntr + nva:]}
    stats = {}
    for split, sids in splits.items():
        (out / "images" / split).mkdir(parents=True, exist_ok=True)
        (out / "labels" / split).mkdir(parents=True, exist_ok=True)
        boxes = 0
        for iid in sids:
            im = id2file[iid]
            fn = Path(im["file_name"]).name
            src = imgdir / fn
            if not src.exists():
                print(f"[WARN] missing image {fn}")
                continue
            shutil.copy2(src, out / "images" / split / fn)
            W, H = im["width"], im["height"]
            lines = []
            for a in anns.get(iid, []):
                x, y, w, h = a["bbox"]
                if w <= 0 or h <= 0:
                    continue
                cx = min(max((x + w / 2) / W, 0.0), 1.0)
                cy = min(max((y + h / 2) / H, 0.0), 1.0)
                nw = min(max(w / W, 0.0), 1.0)
                nh = min(max(h / H, 0.0), 1.0)
                lines.append(f"{idmap[a['category_id']]} {cx:.6f} {cy:.6f} {nw:.6f} {nh:.6f}")
                boxes += 1
            (out / "labels" / split / (Path(fn).stem + ".txt")).write_text("\n".join(lines) + ("\n" if lines else ""), encoding="utf-8")
        stats[split] = {"images": len(sids), "boxes": boxes}
    yml = {"path": str(out.resolve()), "train": "images/train", "val": "images/val", "test": "images/test", "names": names}
    Path(args.yaml).write_text(yaml.safe_dump(yml, allow_unicode=True, sort_keys=False), encoding="utf-8")
    print("STATS " + json.dumps(stats, ensure_ascii=False))
    print("names:", names)
    print("CONVERT_DONE")
    return 0


if __name__ == "__main__":
    sys.exit(main())
