#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""6 类 → 3 类并类（周界安防：person / vehicle / lamp）。merge_classes.py、eval_model.py、eval_ncnn.py 共用。
映射按类名查表（类名取自 yaml 的 names 或模型自带 names），不依赖旧 id；未知 id、未知类名一律报错。
lamp 不报警，只用于让模型学会不把热光源认成人。
"""
from pathlib import Path

import numpy as np
import yaml

NEW_NAMES = ["person", "vehicle", "lamp"]
# 旧类名（小写）→ 新类名。People→person；Bus/Car/Motorcycle/Truck→vehicle；Lamp→lamp
NAME_TO_NEW = {"people": "person", "bus": "vehicle", "car": "vehicle", "motorcycle": "vehicle",
               "truck": "vehicle", "lamp": "lamp"}


def merge_6to3(cls, names) -> int:
    """旧类 id → 新类 id（按 names[cls] 的类名查表）。"""
    try:
        c = int(cls)
    except (TypeError, ValueError):
        raise ValueError(f"非法类别 id {cls!r}") from None
    if not 0 <= c < len(names):
        raise ValueError(f"未知类别 id {c}（names 共 {len(names)} 类）")
    name = names[c]
    key = str(name).strip().lower()
    if key not in NAME_TO_NEW:
        raise ValueError(f"未知类名 {name!r}，无法并入 {NEW_NAMES}")
    return NEW_NAMES.index(NAME_TO_NEW[key])


def class_groups(names) -> dict:
    """{新id: [旧id, ...]}（旧 id 升序）。三个新类缺任何一个都报错，避免悄悄造出死类。"""
    groups = {i: [] for i in range(len(NEW_NAMES))}
    for old in range(len(names)):
        groups[merge_6to3(old, names)].append(old)
    missing = [NEW_NAMES[i] for i, ids in groups.items() if not ids]
    if missing:
        raise ValueError(f"names 中没有能并入 {missing} 的类: {list(names)}")
    return groups


def merge_raw_6to3(raw, names):
    """检测头 raw 输出并类：(1,4+nc,N) / (bs,4+nc,N) / (4+nc,N)（numpy 或 torch）→ 类别数变 3，形状其余不变。
    新类分数 = 成员类分数逐元素最大值（与 multi_label NMS 语义一致），框坐标原样保留。eval_model.py / eval_ncnn.py 共用。
    """
    box, scores = (raw[:, :4], raw[:, 4:]) if raw.ndim == 3 else (raw[:4], raw[4:])
    axis = 1 if raw.ndim == 3 else 0  # 类别所在维
    if scores.shape[axis] != len(names):
        raise ValueError(f"raw 类别数 {scores.shape[axis]} 与 names {len(names)} 不一致")
    parts = [scores[ids] if axis == 0 else scores[:, ids] for ids in class_groups(names).values()]
    if isinstance(scores, np.ndarray):
        out = np.concatenate([box] + [q.max(axis=axis, keepdims=True) for q in parts], axis=axis)
    else:
        import torch  # 仅 torch 张量路径需要

        out = torch.cat([box] + [q.amax(dim=axis, keepdim=True) for q in parts], dim=axis)
    return out


def load_names(yaml_path) -> list:
    """读 data yaml 的 names（list 或 {id: name} dict 都归一成按 id 排序的 list）。"""
    cfg = yaml.safe_load(Path(yaml_path).read_text(encoding="utf-8"))
    names = cfg.get("names")
    if isinstance(names, dict):
        names = [names[k] for k in sorted(names)]
    if not names:
        raise ValueError(f"{yaml_path}: names 为空")
    return [str(n) for n in names]
