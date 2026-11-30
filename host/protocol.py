#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""TCP 协议单一来源（deploy/zynq/ir_infer.cpp 与本文件互指；计划 Global Constraints 第 24 条）。

请求 = "IRYL"(4B) + u32 LE len(4B) + JPEG
响应 = "IRYR"(4B) + u32 LE json_len(4B) + JSON
JSON = {"boxes":[[x1,y1,x2,y2,conf,cls],...], "ms":{"pre":f,"infer":f,"post":f}, "dev":str, "w":int, "h":int}
"""
import json
import struct

import cv2
import numpy as np

MAGIC_REQ = b"IRYL"
MAGIC_RESP = b"IRYR"
MAGIC_FRAME = b"IRYF"  # 板 → 上位机：320×320 RGB 原始帧（相机实时模式每帧跟在 IRYR 之后）
MAGIC_RAW = b"IRYS"    # 上位机 → 板：256×192 原始 YUY2 帧（PC 转发 / 评估回放）
MAGIC_ZONE = b"IRYZ"   # 上位机 → 板：警戒区 JSON {"points":[[x,y],...],"classes":[0,1]}，320×320 坐标
DEFAULT_PORT = 5000
MAX_PAYLOAD = 32 << 20  # 与 ir_infer.cpp 一致


class ProtocolError(Exception):
    pass


def pack_request(jpeg: bytes) -> bytes:
    if not jpeg:
        raise ProtocolError("empty jpeg")
    return MAGIC_REQ + struct.pack("<I", len(jpeg)) + jpeg


def unpack_request(data: bytes) -> bytes:
    """服务端侧解包（测试与未来板端调试用）。"""
    if len(data) < 8 or data[:4] != MAGIC_REQ:
        raise ProtocolError("bad magic")
    (n,) = struct.unpack("<I", data[4:8])
    if n > MAX_PAYLOAD or len(data) < 8 + n:
        raise ProtocolError("truncated request")
    return data[8 : 8 + n]


def encode_image_jpeg(path_or_img, quality: int = 90) -> bytes:
    """任意图片文件/BGR ndarray → JPEG 字节（协议只传 JPEG）。"""
    img = cv2.imread(str(path_or_img)) if isinstance(path_or_img, (str,)) else path_or_img
    if img is None:
        raise ProtocolError("image load fail")
    ok, buf = cv2.imencode(".jpg", img, [int(cv2.IMWRITE_JPEG_QUALITY), quality])
    if not ok:
        raise ProtocolError("jpeg encode fail")
    return buf.tobytes()


def parse_response(data: bytes) -> dict:
    if len(data) < 8 or data[:4] != MAGIC_RESP:
        raise ProtocolError("bad magic")
    (n,) = struct.unpack("<I", data[4:8])
    if n > MAX_PAYLOAD or len(data) < 8 + n:
        raise ProtocolError("truncated response")
    try:
        obj = json.loads(data[8 : 8 + n].decode("utf-8"))
    except Exception as e:  # noqa: BLE001
        raise ProtocolError(f"bad json: {e}") from e
    if not isinstance(obj.get("boxes"), list) or not isinstance(obj.get("ms"), dict):
        raise ProtocolError("missing fields")
    return obj


def send_request(sock, jpeg: bytes) -> None:
    sock.sendall(pack_request(jpeg))


def recv_exact(sock, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ProtocolError("connection closed")
        buf.extend(chunk)
    return bytes(buf)


def recv_response(sock) -> dict:
    header = recv_exact(sock, 8)
    (n,) = struct.unpack("<I", header[4:8])
    if n > MAX_PAYLOAD:
        raise ProtocolError("bad json_len")
    return parse_response(header + recv_exact(sock, n))


def _pack(magic: bytes, payload: bytes) -> bytes:
    if not payload:
        raise ProtocolError("empty payload")
    return magic + struct.pack("<I", len(payload)) + payload


def _unpack(data: bytes, magic: bytes) -> bytes:
    if len(data) < 8 or data[:4] != magic:
        raise ProtocolError("bad magic")
    (n,) = struct.unpack("<I", data[4:8])
    if n > MAX_PAYLOAD or len(data) < 8 + n:
        raise ProtocolError("truncated")
    return data[8 : 8 + n]


def pack_frame(rgb: bytes) -> bytes:
    return _pack(MAGIC_FRAME, bytes(rgb))


def unpack_frame(data: bytes) -> bytes:
    return _unpack(data, MAGIC_FRAME)


def pack_raw(yuy2: bytes) -> bytes:
    return _pack(MAGIC_RAW, bytes(yuy2))


def unpack_raw(data: bytes) -> bytes:
    return _unpack(data, MAGIC_RAW)


def pack_zone(points, classes) -> bytes:
    body = {"points": [list(p) for p in points], "classes": list(classes)}
    return _pack(MAGIC_ZONE, json.dumps(body).encode("utf-8"))


def unpack_zone(data: bytes) -> dict:
    try:
        obj = json.loads(_unpack(data, MAGIC_ZONE).decode("utf-8"))
    except ProtocolError:
        raise
    except Exception as e:  # noqa: BLE001
        raise ProtocolError(f"bad json: {e}") from e
    if not isinstance(obj.get("points"), list) or not isinstance(obj.get("classes"), list):
        raise ProtocolError("missing fields")
    return obj


def recv_frame(sock) -> bytes:
    header = recv_exact(sock, 8)
    if header[:4] != MAGIC_FRAME:
        raise ProtocolError("bad frame magic")
    (n,) = struct.unpack("<I", header[4:8])
    if n > MAX_PAYLOAD:
        raise ProtocolError("bad frame len")
    return recv_exact(sock, n)


def recv_raw(sock) -> bytes:
    header = recv_exact(sock, 8)
    if header[:4] != MAGIC_RAW:
        raise ProtocolError("bad raw magic")
    (n,) = struct.unpack("<I", header[4:8])
    if n > MAX_PAYLOAD:
        raise ProtocolError("bad raw len")
    return recv_exact(sock, n)


def draw_boxes(img_bgr: "np.ndarray", boxes: list, names=None) -> "np.ndarray":
    """原图像素坐标叠框（host 侧可视化用）。"""
    out = img_bgr.copy()
    for b in boxes:
        x1, y1, x2, y2, conf, cls = b
        p1 = (int(round(x1)), int(round(y1)))
        p2 = (int(round(x2)), int(round(y2)))
        cv2.rectangle(out, p1, p2, (0, 255, 0), 2)
        label = f"{names[cls] if names else cls}:{conf:.2f}"
        cv2.putText(out, label, (p1[0], max(12, p1[1] - 4)), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (0, 255, 0), 1)
    return out
