#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""板端 FPGA 预处理输出对拍（门 P2）：把板上取回的 320×320 RGB 与整数参考实现逐字节比较。

期望值按「稳态窗口」现算：lo / gain 取自该向量自身的整帧统计（板上第一帧用全量程窗口，
从第二帧起才用统计出的窗口，所以板上要连跑两遍、取第二遍的输出）。
用法: python deploy/pl/ref/compare_board.py <板上取回的 .rgb> [向量名，默认 real]
      向量名省略时取文件名去掉 _pl 后缀。
末行: PL_PREPROC_BOARD_PASS maxdiff=0 ... 或 PL_PREPROC_BOARD_FAIL ...（exit 1）
"""
import sys
from pathlib import Path

import numpy as np

VEC = Path(__file__).resolve().parent / "test_vectors"
sys.path.insert(0, str(VEC.parent))
import preproc_ref as ref  # noqa: E402


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    got_path = Path(sys.argv[1])
    name = sys.argv[2] if len(sys.argv) > 2 else got_path.stem[:-3] if got_path.stem.endswith("_pl") else got_path.stem
    if not (VEC / f"{name}.yuy2").exists():
        print(f"PL_PREPROC_BOARD_FAIL unknown vector {name}")
        return 1
    got = np.fromfile(got_path, dtype=np.uint8)
    raw = (VEC / f"{name}.yuy2").read_bytes()
    lo, gain = ref.window_from_stats(*ref.frame_stats(ref.y14_from_yuy2(raw)))
    want = ref.preproc(raw, lo, gain).rgb.reshape(-1)
    if got.size != want.size:
        print(f"PL_PREPROC_BOARD_FAIL size got={got.size} want={want.size} vector={name}")
        return 1
    diff = np.abs(got.astype(np.int32) - want.astype(np.int32))
    maxdiff = int(diff.max())
    if maxdiff:
        first = int(np.flatnonzero(diff)[0])
        print(f"PL_PREPROC_BOARD_FAIL maxdiff={maxdiff} diff_bytes={int((diff > 0).sum())} "
              f"first_byte={first} (x={first // 3 % 320}, y={first // 960}) vector={name}")
        return 1
    print(f"PL_PREPROC_BOARD_PASS maxdiff=0 vector={name} lo={lo} gain={gain} bytes={got.size}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
