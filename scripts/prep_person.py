#!/usr/bin/env python3
"""M3FD person-only 数据准备（干净重建本地版）。

从 M3FD block 划分（3 类：person=0 / vehicle=1 / lamp=2）滤出 person 单类：
拷贝图像 + 过滤标签到 data/m3fd_person，生成 nc=1 yaml。原始数据不动，幂等。
本地用拷贝而非符号链接（Windows 符号链接需特权）。

用法: python scripts/prep_person.py [--src D:/Yolo-Redlight/data/m3fd_perimeter_block]
验收标记: PERSON_PREP_OK
"""
import argparse
import shutil
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


def is_person(ln):
    return ln.strip() == "0" or ln.startswith("0 ")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default="D:/Yolo-Redlight/data/m3fd_perimeter_block")
    ap.add_argument("--out", default=str(REPO / "data" / "m3fd_person"))
    args = ap.parse_args()
    src, out = Path(args.src), Path(args.out)
    if not src.exists():
        raise SystemExit(f"SRC_MISSING: {src}")

    total = 0
    for split in ("train", "val", "test"):
        idir, ldir = src / "images" / split, src / "labels" / split
        oi, ol = out / "images" / split, out / "labels" / split
        oi.mkdir(parents=True, exist_ok=True)
        ol.mkdir(parents=True, exist_ok=True)
        n = emp = 0
        for ip in sorted(idir.glob("*.png")):
            dst_i = oi / ip.name
            if not dst_i.exists():
                shutil.copy2(ip, dst_i)
            lp = ldir / (ip.stem + ".txt")
            lines = [l for l in lp.read_text().splitlines()
                     if l.strip() and is_person(l)] if lp.exists() else []
            (ol / (ip.stem + ".txt")).write_text(
                ("\n".join(lines) + "\n") if lines else "", encoding="utf-8")
            emp += int(not lines)
            n += 1
        print(f"{split}: {n} imgs, {emp} person-empty(背景)")
        total += n

    yml = out.parent / "m3fd_person.yaml"
    yml.write_text(
        f"path: {out.resolve().as_posix()}\n"
        "train: images/train\nval: images/val\ntest: images/test\n"
        "nc: 1\nnames:\n- person\n", encoding="utf-8")

    for split in ("train", "val", "test"):
        k = len(list((out / "images" / split).glob("*.png")))
        t = len(list((out / "labels" / split).glob("*.txt")))
        assert k == t, f"{split} imgs={k} labels={t}"
    print(f"TOTAL {total} imgs -> {yml}")
    print("PERSON_PREP_OK")


if __name__ == "__main__":
    main()