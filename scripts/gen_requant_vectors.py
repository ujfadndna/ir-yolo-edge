#!/usr/bin/env python3
"""生成 requant 定点排出的对拍向量（Python 参考 → C/HLS 实现必须逐位一致）。

覆盖：真实参数量级的随机组合 + 边界（int32 饱和、shift 正负、zp 端点），
以及判别案例 acc=-1/q31=2^30——它正好落在 floor 与向零截断给出不同结果的那一格。
"""
import struct
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from plq import requantize

rng = np.random.default_rng(20261130)
N = 200000
acc = rng.integers(-(1 << 31), 1 << 31, N, dtype=np.int64)
bias = rng.integers(-10_000_000, 10_000_000, N, dtype=np.int64)
q31 = rng.integers(1 << 30, 1 << 31, N, dtype=np.int64)
shift = rng.integers(-12, 7, N, dtype=np.int64)
zp = rng.integers(-128, 128, N, dtype=np.int64)

# 边界与判别案例
edge_acc = [0, 1, -1, 2, -2, 127, -128, 255, -256, (1 << 31) - 1, -(1 << 31),
            75_000_000, -75_000_000, 1 << 20, -(1 << 20)]
edge_q31 = [1 << 30, (1 << 31) - 1, 1 << 30, 1610612736, 1 << 30]
edge_shift = [0, 0, 0, -1, 1, -12, 6, -31, 30]
rows = []
for a in edge_acc:
    for q in edge_q31:
        for s in edge_shift:
            for z in (-128, 0, 127):
                rows.append((a, 0, q, s, z))
                rows.append((a, 10_000_000, q, s, z))
                rows.append((a, -10_000_000, q, s, z))
acc = np.concatenate([acc, np.array([r[0] for r in rows], dtype=np.int64)])
bias = np.concatenate([bias, np.array([r[1] for r in rows], dtype=np.int64)])
q31 = np.concatenate([q31, np.array([r[2] for r in rows], dtype=np.int64)])
shift = np.concatenate([shift, np.array([r[3] for r in rows], dtype=np.int64)])
zp = np.concatenate([zp, np.array([r[4] for r in rows], dtype=np.int64)])

exp = requantize(acc[:, None], bias[:, None], q31[:, None], shift[:, None], zp[:, None]).reshape(-1)
out = Path("build/requant_vectors.bin")
with out.open("wb") as f:
    f.write(struct.pack("<I", len(acc)))
    for i in range(len(acc)):
        f.write(struct.pack("<iiiiiB", int(acc[i]), int(bias[i]), int(q31[i]),
                            int(shift[i]), int(zp[i]), int(exp[i]) & 0xFF))
print(f"REQUANT_VECTORS={len(acc)} -> {out} ({out.stat().st_size} bytes)")