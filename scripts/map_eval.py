#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""VOC 风格 mAP@50 评估器（共享，无第三方依赖）。
predicts: {img_stem: [[x1,y1,x2,y2,conf,cls], ...]}（原图像素坐标）
gts:      {img_stem: [[cls, cx, cy, w, h], ...]}（YOLO 归一化）
"""
import numpy as np


def yolo_to_xyxy(gt_line, W, H):
    c, cx, cy, w, h = gt_line
    x1 = (cx - w / 2) * W
    y1 = (cy - h / 2) * H
    x2 = (cx + w / 2) * W
    y2 = (cy + h / 2) * H
    return int(c), (x1, y1, x2, y2)


def iou(a, b):
    xx1, yy1 = max(a[0], b[0]), max(a[1], b[1])
    xx2, yy2 = min(a[2], b[2]), min(a[3], b[3])
    inter = max(0.0, xx2 - xx1) * max(0.0, yy2 - yy1)
    area_a = (a[2] - a[0]) * (a[3] - a[1])
    area_b = (b[2] - b[0]) * (b[3] - b[1])
    return inter / (area_a + area_b - inter + 1e-9)


def evaluate_mAP50(predicts, gts, img_sizes, nc):
    """返回 mAP50（各类 AP 的均值，VOC 连续插值）。img_sizes: {stem:(W,H)}"""
    # 打平所有预测/真值，标记
    recs = []  # (cls, conf, stem, box)
    npos = {c: 0 for c in range(nc)}
    matched = {stem: [False] * len(gts.get(stem, [])) for stem in gts}
    for stem, lines in gts.items():
        W, H = img_sizes[stem]
        for ln in lines:
            c, box = yolo_to_xyxy(ln, W, H)
            if 0 <= c < nc:
                npos[c] += 1
    for stem, dets in predicts.items():
        for d in dets:
            recs.append((d[5], d[4], stem, (d[0], d[1], d[2], d[3])))
    # 按 conf 降序
    recs.sort(key=lambda r: -r[1])
    tp = {c: [] for c in range(nc)}
    fp = {c: [] for c in range(nc)}
    for c, conf, stem, box in recs:
        gts_c = gts.get(stem, [])
        W, H = img_sizes[stem]
        best_iou, best_j = 0.0, -1
        for j, ln in enumerate(gts_c):
            gc, gbox = yolo_to_xyxy(ln, W, H)
            if gc != c:
                continue
            v = iou(box, gbox)
            if v > best_iou:
                best_iou, best_j = v, j
        if best_iou >= 0.5 and best_j >= 0 and not matched[stem][best_j]:
            matched[stem][best_j] = True
            tp[c].append((conf, 1))
            fp[c].append((conf, 0))
        else:
            tp[c].append((conf, 0))
            fp[c].append((conf, 1))
    aps = {}
    for c in range(nc):
        if npos[c] == 0:
            continue
        tpc = sorted(tp[c], key=lambda x: -x[0])
        fpc = sorted(fp[c], key=lambda x: -x[0])
        tps = np.cumsum([x[1] for x in tpc])
        fps = np.cumsum([x[1] for x in fpc])
        recalls = tps / max(npos[c], 1)
        precisions = tps / np.maximum(tps + fps, 1e-9)
        # 连续插值 AP
        mrec = np.concatenate(([0.0], recalls, [1.0]))
        mpre = np.concatenate(([0.0], precisions, [0.0]))
        for i in range(len(mpre) - 2, -1, -1):
            mpre[i] = max(mpre[i], mpre[i + 1])
        idx = np.where(mrec[1:] != mrec[:-1])[0]
        ap = float(np.sum((mrec[idx + 1] - mrec[idx]) * mpre[idx + 1]))
        aps[c] = ap
    mAP50 = float(np.mean(list(aps.values()))) if aps else 0.0
    return mAP50, {f"class_{c}": round(a, 4) for c, a in sorted(aps.items())}
