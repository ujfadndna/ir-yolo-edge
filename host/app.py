#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""上位机（Task 7）：图片列表 → TCP 发送 → 原图坐标叠框 + 延迟面板 + 结果导出。

用法: python host/app.py --host <板IP> --port 5000 --dir data/m3fd/images/test [--imgsz 320]
未接板时可用 --host 127.0.0.1 连 PC 侧 ir_infer（PORTING.md 回退场景）。
"""
import argparse
import json
import socket
import time
from pathlib import Path

import cv2
from PIL import Image, ImageTk

import tkinter as tk
from tkinter import filedialog, messagebox

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
import protocol  # noqa: E402

NAMES = ["Bus", "Car", "Lamp", "Motorcycle", "People", "Truck"]  # data/ir.yaml 同序


class App:
    def __init__(self, root: tk.Tk, args):
        self.args = args
        self.sock: socket.socket | None = None
        self.results: list = []
        self.imgs = sorted(
            p for p in Path(args.dir).rglob("*") if p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp"}
        )
        if not self.imgs:
            messagebox.showerror("ir-yolo-edge", f"no images under {args.dir}")
            root.destroy()
            return
        self.idx = 0

        root.title("ir-yolo-edge host — 红外检测上位机")
        root.geometry("1100x760")
        self.canvas = tk.Canvas(root, bg="black", width=1000, height=560)
        self.canvas.pack(padx=8, pady=8)
        bar = tk.Frame(root)
        bar.pack(fill="x", padx=8)
        self.info = tk.Label(bar, text="", anchor="w", font=("Consolas", 10))
        self.info.pack(side="left", fill="x", expand=True)
        tk.Button(bar, text="◀ 上一张", command=lambda: self.step(-1)).pack(side="left", padx=2)
        tk.Button(bar, text="检测 ▶", command=self.detect).pack(side="left", padx=2)
        tk.Button(bar, text="下一张 ▶", command=lambda: self.step(1)).pack(side="left", padx=2)
        tk.Button(bar, text="导出结果", command=self.export).pack(side="left", padx=2)
        self.status = tk.Label(root, text=f"{len(self.imgs)} 张图 | 目标 {args.host}:{args.port} imgsz={args.imgsz}",
                               anchor="w", fg="#555")
        self.status.pack(fill="x", padx=8, pady=2)
        self.step(0)

    # -- 连接 --
    def _sock(self):
        if self.sock is None:
            self.sock = socket.create_connection((self.args.host, self.args.port), timeout=30)
        return self.sock

    # -- 显示 --
    def show(self, img_bgr, note=""):
        rgb = cv2.cvtColor(img_bgr, cv2.COLOR_BGR2RGB)
        im = Image.fromarray(rgb)
        scale = min(1000 / im.width, 560 / im.height, 1.0)
        im = im.resize((int(im.width * scale), int(im.height * scale)))
        self._tkimg = ImageTk.PhotoImage(im)
        self.canvas.delete("all")
        self.canvas.create_image(0, 0, anchor="nw", image=self._tkimg)

    def step(self, d):
        self.idx = max(0, min(len(self.imgs) - 1, self.idx + d))
        self.cur_raw = cv2.imread(str(self.imgs[self.idx]))
        self.show(self.cur_raw, note="")
        self.info.config(text=f"[{self.idx + 1}/{len(self.imgs)}] {self.imgs[self.idx].name}")

    # -- 检测 --
    def detect(self):
        jpeg = protocol.encode_image_jpeg(self.cur_raw)
        t0 = time.perf_counter()
        try:
            resp = protocol.recv_response(self._sock()) if False else None
            s = self._sock()
            protocol.send_request(s, jpeg)
            resp = protocol.recv_response(s)
        except (OSError, protocol.ProtocolError) as e:
            messagebox.showerror("ir-yolo-edge", f"连接失败: {e}")
            self.sock = None
            return
        rtt = (time.perf_counter() - t0) * 1000
        out = protocol.draw_boxes(self.cur_raw, resp["boxes"], NAMES)
        self.show(out)
        ms = resp.get("ms", {})
        self.info.config(text=(
            f"[{self.idx + 1}/{len(self.imgs)}] {self.imgs[self.idx].name}  "
            f"框数 {len(resp['boxes'])}  pre/infer/post={ms.get('pre', -1):.0f}/{ms.get('infer', -1):.0f}/"
            f"{ms.get('post', -1):.0f} ms  RTT={rtt:.0f} ms  dev={resp.get('dev')}"
        ))
        self.results.append({"image": str(self.imgs[self.idx]), "resp": resp, "rtt_ms": round(rtt, 1)})

    def export(self):
        if not self.results:
            messagebox.showinfo("ir-yolo-edge", "尚无检测结果")
            return
        out = Path("docs/results") / f"host_results_{time.strftime('%H%M%S')}.json"
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(self.results, ensure_ascii=False, indent=1), encoding="utf-8")
        self.status.config(text=f"已导出 {out}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=protocol.DEFAULT_PORT)
    ap.add_argument("--dir", default="data/m3fd/images/test")
    ap.add_argument("--imgsz", type=int, default=320)
    args = ap.parse_args()
    root = tk.Tk()
    App(root, args)
    root.mainloop()


if __name__ == "__main__":
    main()
