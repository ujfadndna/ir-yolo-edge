#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""实时上位机（相机实时模式）：连上板端 `ir_infer --live`，逐帧显示画面、检测框、警戒区与延迟面板。

协议见 host/protocol.py：板端每帧推 IRYR(JSON) + IRYF(320×320 RGB)；上位机用 IRYZ 下发警戒区（320×320 坐标）。
用法:
  python host/live_view.py --host 192.168.1.100 [--port 5000] [--record-gif docs/results/demo_live.gif --frames 120]
  python host/live_view.py --host 127.0.0.1 --headless-frames 30        # 不开窗口，无界面跑 N 帧（自检 / 录 GIF）
交互: 左键依次点出警戒区顶点，双击闭合并下发；右键清除警戒区。
"""
import argparse
import json
import queue
import socket
import sys
import threading
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import protocol  # noqa: E402

IMG = 320            # 板端出框与本程序所有坐标的画布尺寸
SCALE = 2            # 显示放大倍数
IMG_W = IMG_H = IMG * SCALE
PANEL_X, PANEL_W = IMG_W, 340      # 右侧信息面板
BANNER_X, BANNER_Y = IMG_W - 10, 20  # 横幅取样点（测试用），避开文字
ALARM_BG, IDLE_BG = (200, 30, 30), (40, 40, 40)
CLASS_NAMES = {0: "人", 1: "车", 2: "灯"}
CLASS_COLORS = {0: (255, 70, 70), 1: (255, 170, 40), 2: (180, 180, 180)}


def load_font(size):
    for name in ("msyh.ttc", "msyhbd.ttc", "simhei.ttf", "simsun.ttc"):
        try:
            return ImageFont.truetype(str(Path("C:/Windows/Fonts") / name), size)
        except OSError:
            continue
    return ImageFont.load_default()


def is_warmup(frame):
    """固件预热判据：热成像糊成一团（低梯度）且大片饱和（高饱和占比）。
    标定：预热帧 grad≈0.84/sat≈0.235；正常帧 grad≈2.3-3.5/sat≈0.001-0.011。"""
    if not frame or len(frame) != IMG * IMG * 3:
        return False
    g = np.frombuffer(frame, dtype=np.uint8).reshape(IMG, IMG, 3)[:, :, 0].astype(np.float32)
    grad = (np.abs(np.diff(g, axis=1)).mean() + np.abs(np.diff(g, axis=0)).mean()) / 2
    sat = ((g < 8) | (g > 247)).mean()
    return bool(sat > 0.10 and grad < 2.0)


def render(frame, obj, zone, font=None):
    """一帧画成整幅图：左侧 640×640 画面（框 + 警戒区 + 横幅），右侧信息面板。输入坐标一律是 320×320。"""
    font = font or load_font(18)
    canvas = Image.new("RGB", (PANEL_X + PANEL_W, IMG_H), (24, 24, 24))
    if frame and len(frame) == IMG * IMG * 3:
        img = Image.frombytes("RGB", (IMG, IMG), bytes(frame)).resize((IMG_W, IMG_H), Image.BILINEAR)
    else:
        img = Image.new("RGB", (IMG_W, IMG_H), (0, 0, 0))
    d = ImageDraw.Draw(img)
    for b in obj.get("boxes", []):
        x1, y1, x2, y2, conf, cls = b[:6]
        color = CLASS_COLORS.get(cls, (80, 200, 255))
        d.rectangle([x1 * SCALE, y1 * SCALE, x2 * SCALE, y2 * SCALE], outline=color, width=3)
        d.text((x1 * SCALE + 3, max(0, y1 * SCALE - 22)), f"{CLASS_NAMES.get(cls, str(cls))} {conf:.2f}",
               fill=color, font=font)
    if zone and len(zone) >= 2:
        pts = [(x * SCALE, y * SCALE) for x, y in zone]
        d.line(pts + [pts[0]], fill=(255, 230, 0), width=2)
    alarm = int(obj.get("alarm", 0)) == 1
    cam_ok = int(obj.get("cam_ok", 1)) == 1
    warmup = cam_ok and is_warmup(frame)
    if not cam_ok:
        status_text, status_color = "相机断开", (220, 60, 60)
        banner_text, banner_bg = "相机断开：无画面", (120, 30, 30)
    elif warmup:
        status_text, status_color = "预热中", (230, 170, 40)
        banner_text, banner_bg = "固件预热中（画面未稳定）", (120, 90, 20)
    elif alarm:
        status_text, status_color = "报警", ALARM_BG
        banner_text, banner_bg = "报警：目标进入警戒区", ALARM_BG
    else:
        status_text, status_color = "正常", (60, 200, 90)
        banner_text, banner_bg = "警戒中（未触发）", IDLE_BG
    d.rectangle([0, 0, IMG_W, 40], fill=banner_bg)
    d.text((12, 8), banner_text, fill=(255, 255, 255), font=font)
    canvas.paste(img, (0, 0))

    ms = obj.get("ms", {})
    pl = obj.get("pl", {})
    lines = [
        (status_text, status_color),
        ("", None),
        (f"来源 {obj.get('src', '')}   FPGA 预处理 {'开' if pl.get('on') else '关'}", None),
        (f"采集 {ms.get('cap', 0):.1f} ms   预处理 {ms.get('pre', 0):.1f} ms（DMA {ms.get('dma', 0):.1f}）", None),
        (f"推理 {ms.get('infer', 0):.1f} ms   后处理 {ms.get('post', 0):.1f} ms", None),
        (f"整帧约 {sum(ms.get(k, 0) for k in ('cap', 'pre', 'infer', 'post')):.0f} ms", None),
        ("", None),
        (f"窗口 lo={pl.get('lo', 0)}   gain={pl.get('gain', 0)}", None),
        (f"整帧统计 min={pl.get('min', 0)}   max={pl.get('max', 0)}", None),
        (f"检测框 {len(obj.get('boxes', []))} 个", None),
    ]
    pd = ImageDraw.Draw(canvas)
    y = 16
    for text, color in lines:
        if text:
            pd.text((PANEL_X + 16, y), text, fill=color or (220, 220, 220), font=font)
        y += 32
    return canvas


class LiveView:
    """连接板端、后台收帧、渲染与录制。zone 与所有坐标都是 320×320 输入坐标。"""

    def __init__(self, host, port=5000, zone=None, classes=(0,), record_gif="", record_frames=0, record_scale=0.5):
        self.host, self.port = host, port
        self.zone = [tuple(p) for p in zone] if zone else []
        self.classes = list(classes)
        self.record_gif, self.record_frames, self.record_scale = record_gif, record_frames, record_scale
        self.sock = None
        self.frames = 0
        self.alarms = 0
        self.font = load_font(18)
        self.records = []
        self.q = queue.Queue()
        self.last = None
        self.error = None

    def connect(self):
        self.sock = socket.create_connection((self.host, self.port), timeout=10)
        if self.zone:
            self.send_zone(self.zone, self.classes)

    def send_zone(self, points, classes):
        self.sock.sendall(protocol.pack_zone(points, classes))
        self.zone = [tuple(p) for p in points]

    def recv_one(self):
        obj = protocol.recv_response(self.sock)
        try:
            frame = protocol.recv_frame(self.sock)
        except protocol.ProtocolError:
            frame = None
        return obj, frame

    def _reader_loop(self):
        try:
            while True:
                self.q.put(self.recv_one())
        except (protocol.ProtocolError, OSError) as e:
            self.error = str(e)
            self.q.put(None)

    def start_reader(self):
        threading.Thread(target=self._reader_loop, daemon=True).start()

    def _record(self, img):
        if self.record_gif and len(self.records) < self.record_frames:
            self.records.append(img.resize((int(img.width * self.record_scale), int(img.height * self.record_scale)),
                                           Image.BILINEAR))
            if len(self.records) == self.record_frames:
                # 12-02：录满即落盘。原先只在关窗后 save_gif，Pillow 编码 120 帧要十几秒，进程若先被收掉就留下 0 字节文件。
                self.save_gif()
                print(f"GIF_SAVED {self.record_gif} frames={len(self.records)}", flush=True)
                self.record_gif = ""

    def step(self, timeout=10):
        """取下一帧并渲染；队列在 timeout 内为空则抛 queue.Empty。"""
        item = self.q.get(timeout=timeout)
        if item is None:
            raise RuntimeError(f"板端连接中断: {self.error}")
        obj, frame = item
        self.frames += 1
        if int(obj.get("alarm", 0)) == 1:
            self.alarms += 1
        self.last = (obj, frame)
        return render(frame, obj, self.zone, self.font)

    def save_gif(self):
        if self.record_gif and self.records:
            Path(self.record_gif).parent.mkdir(parents=True, exist_ok=True)
            self.records[0].save(self.record_gif, save_all=True, append_images=self.records[1:],
                                 duration=500, loop=0)

    def run_headless(self, frames):
        """不开窗口连跑 frames 帧（自检与录制用）。"""
        if self.sock is None:
            self.connect()
        self.start_reader()
        for _ in range(frames):
            self._record(self.step())
        self.save_gif()

    def run_tk(self):
        import tkinter as tk
        from PIL import ImageTk
        if self.sock is None:
            self.connect()
        self.start_reader()
        root = tk.Tk()
        root.title("红外机芯端侧检测 · 实时")
        canvas = tk.Canvas(root, width=IMG_W, height=IMG_H, highlightthickness=0, bg="black")
        canvas.grid(row=0, column=0)
        panel = tk.Label(root, bg="#181818")
        panel.grid(row=0, column=1, sticky="n")
        photo = [None, None]
        verts = []

        def show():
            try:
                img = self.step(timeout=0.02)
            except queue.Empty:
                pass
            else:
                self._record(img)
                photo[0] = ImageTk.PhotoImage(img.crop((0, 0, IMG_W, IMG_H)))
                canvas.create_image(0, 0, anchor="nw", image=photo[0])
                photo[1] = ImageTk.PhotoImage(img.crop((PANEL_X, 0, PANEL_X + PANEL_W, IMG_H)))
                panel.configure(image=photo[1])
            root.after(30, show)

        def add_vertex(e):
            p = (e.x / SCALE, e.y / SCALE)
            if not verts or abs(verts[-1][0] - p[0]) + abs(verts[-1][1] - p[1]) > 2:  # 双击会连带两次单击
                verts.append(p)
                canvas.create_oval(e.x - 4, e.y - 4, e.x + 4, e.y + 4, outline="#ffe600", width=2)

        def on_double(e):
            add_vertex(e)
            if len(verts) >= 3:
                self.send_zone(verts, self.classes)
            del verts[:]

        def on_right(e):  # noqa: ARG001
            del verts[:]
            self.send_zone([], [])

        canvas.bind("<Button-1>", add_vertex)
        canvas.bind("<Double-Button-1>", on_double)
        canvas.bind("<Button-3>", on_right)
        root.protocol("WM_DELETE_WINDOW", root.destroy)
        root.after(30, show)
        root.mainloop()
        self.save_gif()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, default=5000)
    ap.add_argument("--zone", nargs="*", default=[], help="警戒区顶点，320×320 坐标，如 10,20 300,20 300,300")
    ap.add_argument("--classes", nargs="*", type=int, default=[0], help="触发报警的类别（2026-11-30 业务收窄：仅行人）")
    ap.add_argument("--record-gif", default="")
    ap.add_argument("--frames", type=int, default=0, help="录进 GIF 的帧数")
    ap.add_argument("--headless-frames", type=int, default=0, help="不开窗口，无界面跑 N 帧")
    a = ap.parse_args()
    zone = [tuple(float(v) for v in p.split(",")) for p in a.zone]
    view = LiveView(a.host, a.port, zone=zone, classes=a.classes, record_gif=a.record_gif, record_frames=a.frames)
    if a.headless_frames:
        view.run_headless(a.headless_frames)
        obj, _ = view.last
        print(f"LIVE_HEADLESS_DONE frames={view.frames} alarms={view.alarms} ms={json.dumps(obj.get('ms'))}")
        return 0
    view.run_tk()
    return 0


if __name__ == "__main__":
    sys.exit(main())
