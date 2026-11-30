#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""YOLOv8 ncnn/ONNX raw 输出解码（单一来源后处理；deploy/zynq/decode.cpp 与本文件同逻辑，注释互指）。
raw: (1, 4+nc, N)：[cx,cy,w,h（letterbox 网格像素）, cls0..nc-1（已 sigmoid）]
输出: 原图像素坐标 [[x1,y1,x2,y2,conf,cls], ...]
"""
import numpy as np


def nms(boxes, scores, iou_thr):
    x1, y1, x2, y2 = boxes[:, 0], boxes[:, 1], boxes[:, 2], boxes[:, 3]
    areas = (x2 - x1) * (y2 - y1)
    order = scores.argsort()[::-1]
    keep = []
    while order.size > 0:
        i = order[0]
        keep.append(int(i))
        xx1 = np.maximum(x1[i], x1[order[1:]])
        yy1 = np.maximum(y1[i], y1[order[1:]])
        xx2 = np.minimum(x2[i], x2[order[1:]])
        yy2 = np.minimum(y2[i], y2[order[1:]])
        w = np.maximum(0.0, xx2 - xx1)
        h = np.maximum(0.0, yy2 - yy1)
        inter = w * h
        iou = inter / (areas[i] + areas[order[1:]] - inter + 1e-9)
        order = order[1:][iou <= iou_thr]
    return keep


def decode(raw, imgsz=640, orig_w=1024, orig_h=768, conf=0.25, iou=0.45, nc=6):
    p = raw[0] if raw.ndim == 3 else raw
    boxes_grid = p[:4].T
    scores = p[4:].max(axis=0)
    cls = p[4:].argmax(axis=0)
    m = scores > conf
    b = boxes_grid[m]
    s = scores[m]
    c = cls[m]
    x1 = b[:, 0] - b[:, 2] / 2
    y1 = b[:, 1] - b[:, 3] / 2
    x2 = b[:, 0] + b[:, 2] / 2
    y2 = b[:, 1] + b[:, 3] / 2
    bb = np.stack([x1, y1, x2, y2], axis=1)
    keep = nms(bb, s, iou)
    r = min(imgsz / orig_w, imgsz / orig_h)
    padw = (imgsz - orig_w * r) / 2
    padh = (imgsz - orig_h * r) / 2
    out = []
    for i in keep:
        out.append([
            (bb[i, 0] - padw) / r,
            (bb[i, 1] - padh) / r,
            (bb[i, 2] - padw) / r,
            (bb[i, 3] - padh) / r,
            float(s[i]),
            int(c[i]),
        ])
    return out
