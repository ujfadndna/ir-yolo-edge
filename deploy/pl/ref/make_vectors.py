#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成预处理契约测试向量（S0 Step 3）：deploy/pl/ref/test_vectors/<name>.{yuy2,rgb,json}

期望输出由整数参考实现 preproc_ref 生成；RTL 仿真（S1）与板端对拍（S4）都以这些文件为准。
用法: python deploy/pl/ref/make_vectors.py
真实帧默认取 tiny1b/test/uvc_out/image_30f.yuyv 的第 10 帧（第 0 帧是快门帧，全帧恒定）；文件不存在则跳过。
"""
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import preproc_ref as ref  # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = Path(__file__).resolve().parent / "test_vectors"
REAL_CAPTURE = ROOT / "tiny1b" / "test" / "uvc_out" / "image_30f.yuyv"
REAL_FRAME = 10


def synthetic_cases():
    rng = np.random.default_rng(2026)
    yy, xx = np.mgrid[0:192, 0:256]
    grad = ((xx * 64 + yy * 32) % 16384).astype(np.uint16)
    hot = np.full((192, 256), 3000, np.uint16)
    hot[5, 7], hot[100, 200], hot[50, 50] = 12000, 9000, 10
    checker = np.where(((xx // 32 + yy // 32) % 2) == 0, 2000, 9000).astype(np.uint16)
    noise = rng.integers(0, 16384, (192, 256)).astype(np.uint16)
    return [
        ("grad", grad, 0, 4),
        ("hot", hot, 3000, 7),
        ("flat", np.full((192, 256), 5000, np.uint16), 5000, 0),
        ("checker", checker, 1000, 10),
        ("noise", noise, 800, 12),
    ]


def write_case(name, y14, lo=None, gain=None):
    raw = ref.pack_yuy2(y14)
    res = ref.preproc(raw, lo, gain)
    (OUT / f"{name}.yuy2").write_bytes(raw)
    (OUT / f"{name}.rgb").write_bytes(res.rgb.tobytes())
    meta = {"name": name, "min14": res.min14, "max14": res.max14, "lo": res.lo, "gain": res.gain}
    (OUT / f"{name}.json").write_text(json.dumps(meta), encoding="utf-8")
    print(f"{name}: min={res.min14} max={res.max14} lo={res.lo} gain={res.gain}")


def real_case():
    if not REAL_CAPTURE.exists():
        print(f"real: 跳过（未找到 {REAL_CAPTURE}）")
        return
    size = ref.W_IN * ref.H_IN * 2
    raw = REAL_CAPTURE.read_bytes()[REAL_FRAME * size:(REAL_FRAME + 1) * size]
    y14 = ref.y14_from_yuy2(raw)
    lo, gain = ref.window_from_stats(*ref.frame_stats(y14))  # 稳态：用本帧统计定窗口
    write_case("real", y14, lo, gain)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for name, y14, lo, gain in synthetic_cases():
        write_case(name, y14, lo, gain)
    real_case()
    print(f"VECTORS_OK {len(list(OUT.glob('*.yuy2')))} dir={OUT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
