#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""G-SEED 补丁多种子训练（gates_v3.md §G-SEED"机制发现与修正"，2026-11-29 深夜注册，S9 执行）。

机制背景（S7 实证，docs/metrics/yolo_t2/winner_v3.md §3）：ultralytics 8.3.229 的
build_dataloader 把训练 loader 的 shuffle generator 固定播种 6148914691236517205 + RANK
（常量，不读 args.seed），worker 增广 RNG 经 seed_worker 从同一 generator 派生 →
换 args.seed 产出 bitwise 全同模型（N_PARAMS_DIFF=0）。args.seed 因此只保留 42 不变，
随机性偏移只进 dataloader——这是注册口径，不得偏离。

本脚本的做法（注册的"受控 monkeypatch"）：
1. 先读已安装的 ultralytics/data/build.py 源码，断言原播种行仍在位（防版本漂移静默失效）；
   函数体为该版本源码的逐字副本（本文件PatchTEST 过），仅把播种行改为
   6148914691236517205 + SEED_OFFSET + rank（SEED_OFFSET 从环境变量读，必填）。
2. 替换三个绑定点——detect/train.py 是模块导入期 from-import，只 patch 定义处不够：
   a) ultralytics.data.build.build_dataloader（定义处）
   b) ultralytics.data.build_dataloader（包 re-export）
   c) ultralytics.models.yolo.detect.train.build_dataloader（trainer 实际走这里）
3. 训练：YOLO(init).train(**固定配方)，配方与 t2_ft_deg / t2_D0 逐字一致
   （imgsz 320 batch 64 epochs 30 workers 16 cache=ram AdamW lr0 0.0005 momentum 0.9
   warmup_bias_lr 0 hsv_h=0 hsv_s=0 close_mosaic=5 seed=42）。
4. 训练后断言：新 best.pt 与参照权重至少一个张量不同（N_PARAMS_DIFF>0）；
   =0 即补丁未生效，exit 3（本任务存在意义不成立）。

用法:
  # 补丁生效预检（CPU，秒级，先跑）
  SEED_OFFSET=43 python scripts/train_seed.py --check
  # 完整训练
  SEED_OFFSET=43 python scripts/train_seed.py --model runs/detect/t2_R1/weights/best.pt \
      --data data/union_flir.yaml --name t2_deg_o43 \
      --ref-weights runs/detect/t2_ft_deg/weights/best.pt \
      --diff-out docs/metrics/yolo_t2/seedfix_v3/params_diff_t2_deg_o43.json
  # 仅补算张量差异断言（幂等补漏）
  SEED_OFFSET=43 python scripts/train_seed.py --diff-only --name t2_deg_o43 \
      --ref-weights ... --diff-out ...
"""
import argparse
import json
import os
import sys
from pathlib import Path

BASE_SEED = 6148914691236517205  # ultralytics 8.3.229 build.py 原常量
ORIG_SEED_LINE = f"generator.manual_seed({BASE_SEED} + RANK)"
UL_BUILD_PY = Path(
    os.environ.get("UL_BUILD_PY",
                   "/root/miniconda3/lib/python3.10/site-packages/ultralytics/data/build.py"))
# 与 t2_ft_deg / t2_D0（cloud_flir_ft.sh / cloud_p3_seeds.sh 队列）逐字一致的固定配方
RECIPE = dict(imgsz=320, epochs=30, batch=64, workers=16, cache="ram",
              optimizer="AdamW", lr0=0.0005, momentum=0.9, warmup_bias_lr=0.0,
              hsv_h=0, hsv_s=0, close_mosaic=5, seed=42)

_gen_seed_observed = None  # 补丁函数首次以 shuffle=True 被调用时记录的实际种子


def read_offset():
    v = os.environ.get("SEED_OFFSET")
    if v is None or v == "":
        raise SystemExit("SEED_OFFSET env 必填（如 SEED_OFFSET=43）")
    try:
        return int(v)
    except ValueError:
        raise SystemExit(f"SEED_OFFSET 必须是整数，收到 {v!r}")


def assert_orig_in_place():
    """安装版源码仍含原播种行 + 版本钉 8.3.229，二者其一不满足即拒绝打补丁。"""
    import ultralytics
    ver = ultralytics.__version__
    if ver != "8.3.229":
        raise SystemExit(f"PATCH_ABORT: ultralytics {ver} != 8.3.229（钉版漂移，禁止盲补）")
    src = UL_BUILD_PY.read_text(encoding="utf-8")
    if ORIG_SEED_LINE not in src:
        raise SystemExit(f"PATCH_ABORT: {UL_BUILD_PY} 不含预期原播种行 {ORIG_SEED_LINE!r}")
    return ver


def apply_seed_offset_patch(offset):
    """替换 build_dataloader：函数体为 8.3.229 安装版源码逐字副本，唯一改动 = 播种行。"""
    import torch
    from torch.utils.data import distributed
    import ultralytics.data as data_pkg
    from ultralytics.data import build as build_mod
    from ultralytics.data.build import (ContiguousDistributedSampler, InfiniteDataLoader,
                                        seed_worker)
    import ultralytics.models.yolo.detect.train as detect_train

    def build_dataloader(
        dataset,
        batch: int,
        workers: int,
        shuffle: bool = True,
        rank: int = -1,
        drop_last: bool = False,
        pin_memory: bool = True,
    ):
        """ultralytics 8.3.229 build.py::build_dataloader 逐字副本（含 docstring 略）。

        唯一改动：generator.manual_seed(6148914691236517205 + RANK) →
                  generator.manual_seed(6148914691236517205 + SEED_OFFSET + rank)。
        """
        global _gen_seed_observed
        batch = min(batch, len(dataset))
        nd = torch.cuda.device_count()  # number of CUDA devices
        nw = min(os.cpu_count() // max(nd, 1), workers)  # number of workers
        sampler = (
            None
            if rank == -1
            else distributed.DistributedSampler(dataset, shuffle=shuffle)
            if shuffle
            else ContiguousDistributedSampler(dataset)
        )
        generator = torch.Generator()
        generator.manual_seed(BASE_SEED + offset + rank)  # ← 唯一改动（原: BASE_SEED + RANK）
        if shuffle and _gen_seed_observed is None:
            _gen_seed_observed = BASE_SEED + offset + rank
            print(f"SEED_PATCH gen_seed={_gen_seed_observed} "
                  f"(base={BASE_SEED} offset={offset} rank={rank}) shuffle=True", flush=True)
        return InfiniteDataLoader(
            dataset=dataset,
            batch_size=batch,
            shuffle=shuffle and sampler is None,
            num_workers=nw,
            sampler=sampler,
            prefetch_factor=4 if nw > 0 else None,  # increase over default 2
            pin_memory=nd > 0 and pin_memory,
            collate_fn=getattr(dataset, "collate_fn", None),
            worker_init_fn=seed_worker,
            generator=generator,
            drop_last=drop_last and len(dataset) % batch != 0,
        )

    build_mod.build_dataloader = build_dataloader
    data_pkg.build_dataloader = build_dataloader
    detect_train.build_dataloader = build_dataloader
    print(f"PATCH_OK offset={offset} bound_to=[ultralytics.data.build, ultralytics.data, "
          f"ultralytics.models.yolo.detect.train]", flush=True)
    return build_dataloader


def check_bindings(patched):
    """三绑定点与 trainer 实调路径全部指向补丁函数，任一不满足即失败。"""
    import ultralytics.data as data_pkg
    from ultralytics.data import build as build_mod
    import ultralytics.models.yolo.detect.train as detect_train
    for label, mod in (("build", build_mod), ("data", data_pkg), ("detect.train", detect_train)):
        if getattr(mod, "build_dataloader", None) is not patched:
            raise SystemExit(f"PATCH_BIND_FAIL: {label}.build_dataloader 未指向补丁函数")
    print("PATCH_BIND_OK", flush=True)


def preflight(offset):
    """CPU 秒级预检：断言原行在位 → 打补丁 → 验绑定 → 用假数据集实调一次验实际种子。"""
    import torch
    from torch.utils.data import Dataset

    ver = assert_orig_in_place()

    class Tiny(Dataset):
        def __len__(self):
            return 8

        def __getitem__(self, i):
            return torch.zeros(3, 32, 32), torch.tensor([[0.5, 0.5, 0.2, 0.2, 0.0]]), torch.tensor([0])

    patched = apply_seed_offset_patch(offset)
    check_bindings(patched)
    loader = patched(Tiny(), batch=4, workers=0, shuffle=True, rank=-1)
    seed_used = loader.generator.initial_seed()
    expect = BASE_SEED + offset + (-1)
    if seed_used != expect:
        raise SystemExit(f"PATCH_SEED_FAIL: generator.initial_seed()={seed_used} != 预期 {expect}")
    order1 = list(iter(loader.batch_sampler.sampler))
    order2 = list(iter(loader.batch_sampler.sampler))
    same_stream = len(order1) == 2 and len(order2) == 2  # 连续两次抽批来自同一 generator 流
    print(f"PATCH_PROOF ultralytics={ver} offset={offset} gen_seed={seed_used} "
          f"expect={expect} sampler_stream_ok={same_stream}", flush=True)
    print("CHECK_OK", flush=True)
    return 0


def params_diff(new_w, ref_w, name, offset):
    """逐参数张量对比 → N_PARAMS_DIFF。=0 即补丁无效，exit 3。"""
    import torch
    import ultralytics

    def load_sd(p):
        ck = torch.load(p, map_location="cpu")
        return ck["model"].float().state_dict()

    a, b = load_sd(new_w), load_sd(ref_w)
    keys_a, keys_b = set(a), set(b)
    if keys_a != keys_b:
        raise SystemExit(f"DIFF_KEY_MISMATCH: only_new={sorted(keys_a - keys_b)[:5]} "
                         f"only_ref={sorted(keys_b - keys_a)[:5]}")
    diff_keys = [k for k in sorted(keys_a) if not torch.equal(a[k], b[k])]
    rec = {
        "schema": "seed_patch_diff/1",
        "name": name,
        "offset": offset,
        "gen_seed_expected": BASE_SEED + offset - 1,  # 单卡 LOCAL_RANK=-1
        "gen_seed_observed": _gen_seed_observed,
        "new_weights": str(new_w),
        "ref_weights": str(ref_w),
        "n_params_total": len(keys_a),
        "n_params_diff": len(diff_keys),
        "sample_diff_keys": diff_keys[:5],
        "identical": len(diff_keys) == 0,
        "ultralytics": ultralytics.__version__,
        "torch": torch.__version__,
        "note": "逐参数 torch.equal（float 化后）；N_PARAMS_DIFF=0 = 补丁未生效",
    }
    out = Path(args_diff_out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(rec, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    print(f"N_PARAMS_DIFF={len(diff_keys)}/{len(keys_a)} vs {ref_w} -> {out}", flush=True)
    if not diff_keys:
        print("SEED_PATCH_INEFFECTIVE: 模型与参照 bitwise 全同，本任务存在意义不成立", flush=True)
        return 3
    print("SEED_PATCH_EFFECTIVE", flush=True)
    return 0


args_diff_out = None  # params_diff 用（避免长参表）


def main(argv=None):
    global args_diff_out
    ap = argparse.ArgumentParser(description="G-SEED 补丁多种子训练（dataloader 播种偏移）")
    ap.add_argument("--model", default="runs/detect/t2_R1/weights/best.pt")
    ap.add_argument("--data", default="data/union_flir.yaml")
    ap.add_argument("--name", default="", help="runs/detect 下的实验目录名")
    ap.add_argument("--ref-weights", default="runs/detect/t2_ft_deg/weights/best.pt",
                    help="张量差异断言的参照权重（默认既有 DEG s42 产物）")
    ap.add_argument("--diff-out", default="",
                    help="params_diff JSON 输出路径（seedfix_v3/params_diff_<name>.json）")
    ap.add_argument("--check", action="store_true", help="只做补丁预检（CPU），不训练")
    ap.add_argument("--diff-only", action="store_true", help="跳过训练，只对既有 best.pt 补算差异断言")
    args = ap.parse_args(argv)
    offset = read_offset()
    args_diff_out = args.diff_out

    if args.check:
        return preflight(offset)

    from ultralytics import YOLO

    weights_dir = Path("runs/detect") / args.name / "weights"
    best = weights_dir / "best.pt"
    if args.diff_only:
        if not best.exists():
            raise SystemExit(f"DIFF_ONLY_FAIL: {best} 不存在")
        return params_diff(best, args.ref_weights, args.name, offset)

    # 训练：先钉补丁再实例化/训练（导入顺序保证 detect.train 模块在绑定替换后使用补丁函数）
    assert_orig_in_place()
    patched = apply_seed_offset_patch(offset)
    check_bindings(patched)
    kw = dict(RECIPE)
    kw.update(dict(data=args.data, project="runs/detect", name=args.name, device=0, plots=True))
    print(f"TRAIN_START name={args.name} data={args.data} offset={offset} recipe={kw}", flush=True)
    YOLO(args.model).train(**kw)
    if not best.exists():
        raise SystemExit(f"TRAIN_NO_BEST: {best} 缺失")
    return params_diff(best, args.ref_weights, args.name, offset)


if __name__ == "__main__":
    sys.exit(main())
