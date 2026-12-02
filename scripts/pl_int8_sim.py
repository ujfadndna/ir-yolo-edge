#!/usr/bin/env python3
"""PL int8 引擎的逐位精确模拟器 + 精度门 + golden 向量导出。

关键：模拟器不是"按张量名各存一份数组"，而是**在扁平 arena 上按地址开视图**，
Split/Concat 是真正的 no-op。这样别名偏移算错就会立刻出垃圾——顺带验证了 arena 布局，
而不只是验证数学。板端 pl_full.cpp 与 HLS 引擎都必须与这里逐位一致。

PL 区（63 卷积 + 6 残差加 + 3 池化 + 2 上采样）用定点数学跑；
ARM 尾部（DFL/softmax/dist2bbox）直接从 fp32 ONNX 抽子图交给 ORT，不重写、与参考同源。

用法:
  精度门: python scripts/pl_int8_sim.py --eval --subset 300 --tag pl-int8
  golden: python scripts/pl_int8_sim.py --golden <图路径> --out build/golden.npz
"""
import argparse
import json
import random
import sys
from pathlib import Path

import cv2
import numpy as np
import onnx
import onnxruntime as ort
import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))
from plq import requantize
from decode_ncnn import decode
from map_eval import evaluate_mAP50
from pl_quant_export import letterbox

SW = np.lib.stride_tricks.sliding_window_view


class PlSim:
    def __init__(self, table="export/pl_int8_layer_table.json",
                 params="export/pl_int8_params.npz"):
        self.t = json.loads(Path(table).read_text(encoding="utf-8"))
        z = np.load(params)
        self.w, self.bias, self.q31 = z["weights"], z["bias"], z["q31"]
        self.shift, self.lut = z["shift"], z["lut"]
        self.lanes = self.t["lanes"]
        self.arena = np.zeros(self.t["act_bytes"], dtype=np.int8)
        self.tm = self.t["tensors"]
        self.last_acc = {}
        self.partial = {}

    def view(self, name):
        m = self.tm[name]
        rs = m.get("rs", m["w"])
        st = m.get("pstride", m["h"] * rs)
        base = self.arena[m["addr"]:m["addr"] + m["nbytes"]]
        return np.lib.stride_tricks.as_strided(base, shape=(m["c"], m["h"], m["w"]),
                                               strides=(st, rs, 1))

    def run(self, x, keep_acc=False):
        m = self.tm[self.t["input"]]
        q = np.clip(np.round(x[0] / m["scale"]) + m["zp"], -128, 127).astype(np.int8)
        self.view(self.t["input"])[:] = q
        self.partial = {}
        for op in self.t["ops"]:
            getattr(self, "_" + op["op"])(op, keep_acc)
        return {h: self.view(h).copy() for h in self.t["head_outputs"]}

    def _conv(self, op, keep_acc):
        p = self.t["convs"][op["param"]]
        cin, cout, k, s, pad = p["cin"], p["cout"], p["k"], p["stride"], p["pad"]
        # 拆分调用的通道切片：[ch_off : ch_off+cin]（引擎侧由驱动把指针偏移到该处，
        # 引擎只读 cin 个通道；这里上界必须显式，ch_off=0 时不能把整层 256 通道都喂进来）
        ch0 = p.get("src_ch_off", 0)
        src = self.view(p["src"])[ch0:ch0 + cin].astype(np.int32)
        # 补边必须填 zp_in：ONNX 在 fp32 补 0.0，而 acc 里 zp 修正已折进 bias，
        # 填 0 码等于补了一个 -zp_in*s_in 的非零值，边界会系统性偏。
        xp = np.pad(src, ((0, 0), (pad, pad), (pad, pad)), constant_values=p["z_in"])
        win = SW(xp, (k, k), axis=(1, 2))[:, ::s, ::s, :, :]
        # float64 走 BLAS（int32 matmul 无 BLAS，实测慢 100 倍）。这里逐位精确：
        # 所有部分和都是 |·| ≤ K*127*128 < 2^53 的整数，float64 可精确表示，已对拍验证。
        cols = win.transpose(0, 3, 4, 1, 2).reshape(cin * k * k, -1).astype(np.float64)
        outv = self.view(p["out"])
        # 12-02 M3：k 组 32 位布局——tile 块 = [KG][LANES][4]，字 = 同一 lane 的 4 个连续 k（见导出器 kk_of）。
        K = p["K"]; KG = p["kg"]; lanes = self.lanes
        if p["k"] == 1:
            kg_of = np.arange(K) >> 2; j_of = np.arange(K) & 3
        else:
            ic, tap = np.divmod(np.arange(K), 9); kg_of = ic * 3 + tap // 3; j_of = tap % 3   # 每行一组（3 真 + 1 无效）
        for tile in range(p["oc_tiles"]):
            base = p["w_off"] + tile * p["wstride"]
            blk = self.w[base:base + p["wstride"]].reshape(KG, lanes, 4)
            wt = blk[kg_of[:, None], np.arange(lanes)[None, :], j_of[:, None]].T.astype(np.float64)   # [lanes, K]
            acc = (wt @ cols).astype(np.int32)
            if keep_acc:
                self.last_acc[(op["param"], tile)] = acc.copy()
            po = p["p_off"] + tile * self.lanes
            am = p.get("acc_mode", 0)
            if am == 1:
                # 拆分第一次调用：只存 int32 部分和（精确可结合），不 requant 不写输出
                self.partial[(p["acc_key"], tile)] = acc
                continue
            if am == 2:
                acc = acc + self.partial[(p["acc_key"], tile)]
            v = requantize(acc.T, self.bias[po:po + self.lanes], self.q31[po:po + self.lanes],
                           self.shift[po:po + self.lanes], p["z_mid"])
            if p["has_silu"]:
                lut = self.lut[op["param"] * 256:(op["param"] + 1) * 256]
                v = lut[v.astype(np.int32) + 128]
            oc0 = tile * self.lanes
            n = min(self.lanes, cout - oc0)
            outv[oc0:oc0 + n] = v[:, :n].T.reshape(n, p["hout"], p["wout"])

    def _add(self, op, keep_acc):
        # M4c：与引擎 mode=1 逐位一致的整数 add（见导出器 Add 分支注释）；精度 2^-31，优于 float32 路径
        a = self.view(op["a"]).astype(np.int64) - op["za"]
        b = self.view(op["b"]).astype(np.int64) - op["zb"]
        acc = (a * op["ma"] + b * op["mb"]) << op["ls"]
        # 与 pl_requant 同形：num = acc + nudge（≥0: +2^30；<0: +1−2^30），|num| >> 31 向零截移，按 num 符号取反
        num = acc + np.where(acc >= 0, 1 << 30, 1 - (1 << 30))
        neg = num < 0
        mag = np.where(neg, -num, num) >> 31
        r = np.where(neg, -mag, mag) + op["zo"]
        self.view(op["out"])[:] = np.clip(r, -128, 127).astype(np.int8)

    def _concat(self, op, keep_acc):
        out = self.view(op["out"])
        for p in op["parts"]:
            deq = (self.view(p["src"]).astype(np.float32) - p["zp"]) * p["scale"]
            out[p["off"]:p["off"] + p["c"]] = np.clip(np.round(deq / op["so"]) + op["zo"], -128, 127).astype(np.int8)

    def _maxpool(self, op, keep_acc):
        k, s, pad = op["k"], op["stride"], op["pad"]
        xp = np.pad(self.view(op["src"]), ((0, 0), (pad, pad), (pad, pad)), constant_values=-128)
        self.view(op["out"])[:] = SW(xp, (k, k), axis=(1, 2))[:, ::s, ::s].max(axis=(-2, -1))

    def _resize(self, op, keep_acc):
        self.view(op["out"])[:] = np.repeat(np.repeat(self.view(op["src"]), 2, axis=1), 2, axis=2)


def build_tail(onnx_path, heads, out_path):
    """抽出 ARM 尾部子图（6 个检测头输出 → output0），DFL/dist2bbox 不重写。"""
    if not Path(out_path).exists():
        onnx.utils.extract_model(str(onnx_path), str(out_path), heads, ["output0"])
    so = ort.SessionOptions()
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    return ort.InferenceSession(str(out_path), so, providers=["CPUExecutionProvider"])


def tail_run(sess, sim, heads):
    feeds = {}
    for h in heads:
        m = sim.tm[h]
        feeds[h] = ((sim.view(h).astype(np.float32) - m["zp"]) * m["scale"])[None]
    return sess.run(["output0"], feeds)[0]


def load_subset(data, subset, seed):
    cfg = yaml.safe_load(Path(data).read_text(encoding="utf-8"))
    root = Path(cfg["path"])
    tdir = Path(cfg["test"])
    img_dir = tdir if tdir.is_absolute() else root / tdir
    lbl_dir = Path(str(img_dir).replace("images", "labels"))
    imgs = sorted(p for p in img_dir.rglob("*") if p.suffix.lower() in {".jpg", ".jpeg", ".png", ".bmp"})
    rnd = random.Random(seed)
    rnd.shuffle(imgs)
    return (imgs[:subset] if subset else imgs), lbl_dir, len(cfg["names"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--table", default="export/pl_int8_layer_table.json")
    ap.add_argument("--params", default="export/pl_int8_params.npz")
    ap.add_argument("--onnx", default="export320n/ir_yolov8n_fp32.onnx")
    ap.add_argument("--data", default="data/m3fd_person.yaml")
    ap.add_argument("--imgsz", type=int, default=320)
    ap.add_argument("--eval", action="store_true")
    ap.add_argument("--subset", type=int, default=300)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--conf", type=float, default=0.25)
    ap.add_argument("--tag", default="pl-int8")
    ap.add_argument("--out", default="")
    ap.add_argument("--golden", default="", help="单张图，导出每层 golden 供 HLS testbench")
    args = ap.parse_args()

    sim = PlSim(args.table, args.params)
    heads = sim.t["head_outputs"]
    tail = build_tail(args.onnx, heads, "build/pl_tail.onnx")
    print(f"SIM_READY conv={len(sim.t['convs'])} ops={len(sim.t['ops'])} "
          f"mac={sim.t['total_mac']} arena={sim.t['total_bytes']}")

    if args.golden:
        im0 = cv2.imread(args.golden)
        H, W = im0.shape[:2]
        lb = letterbox(cv2.cvtColor(im0, cv2.COLOR_BGR2RGB), args.imgsz)
        x = (lb.transpose(2, 0, 1)[None] / 255.0).astype(np.float32)
        sim.run(x, keep_acc=True)
        raw = tail_run(tail, sim, heads)
        dets = decode(raw, imgsz=args.imgsz, orig_w=W, orig_h=H, conf=args.conf, nc=1)
        dump = {"input": sim.view(sim.t["input"]).copy(), "out0": raw,
                "dets": np.array(dets, dtype=np.float64)}
        for h in heads:
            dump["head_" + h.replace("/", "_")] = sim.view(h).copy()
        for name, m in sim.tm.items():
            dump["t_" + name.replace("/", "_")] = sim.view(name).copy()
        for (ci, tile), acc in sim.last_acc.items():
            dump[f"acc_{ci}_{tile}"] = acc
        np.savez(args.out, **dump)
        print(f"GOLDEN_OK {args.out} tensors={len(sim.tm)} accs={len(sim.last_acc)} dets={len(dets)}")
        return 0

    if not args.eval:
        ap.error("需要 --eval 或 --golden")
    imgs, lbl_dir, nc = load_subset(args.data, args.subset, args.seed)
    so = ort.SessionOptions()
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    ref = ort.InferenceSession(args.onnx, so, providers=["CPUExecutionProvider"])
    in_name = ref.get_inputs()[0].name
    predicts, gts, sizes = {}, {}, {}
    predicts_ref = {}
    diffs, box_diffs = [], []
    for idx, p in enumerate(imgs):
        im0 = cv2.imread(str(p))
        H, W = im0.shape[:2]
        lb = letterbox(cv2.cvtColor(im0, cv2.COLOR_BGR2RGB), args.imgsz)
        x = (lb.transpose(2, 0, 1)[None] / 255.0).astype(np.float32)
        sim.run(x)
        raw = tail_run(tail, sim, heads)
        rref = ref.run(["output0"], {in_name: x})[0]
        diffs.append(float(np.abs(raw - rref).max()))
        box_diffs.append(float(np.abs(raw[0, :4] - rref[0, :4]).max() / args.imgsz))
        predicts[p.stem] = decode(raw, imgsz=args.imgsz, orig_w=W, orig_h=H, conf=args.conf, nc=nc)
        predicts_ref[p.stem] = decode(rref, imgsz=args.imgsz, orig_w=W, orig_h=H, conf=args.conf, nc=nc)
        lp = lbl_dir / (p.stem + ".txt")
        gts[p.stem] = [[float(v) for v in ln.split()] for ln in lp.read_text().splitlines() if ln.strip()] if lp.exists() else []
        sizes[p.stem] = (W, H)
        if (idx + 1) % 50 == 0:
            print(f"  {idx+1}/{len(imgs)}", flush=True)
    mAP50, per_class = evaluate_mAP50(predicts, gts, sizes, nc)
    # 参考必须在同一子集上现算：拿 300 张的 0.475 去比 20 张的结果会得出假 FAIL（已踩过）
    ref_map, _ = evaluate_mAP50(predicts_ref, gts, sizes, nc)
    drop = (ref_map - mAP50) * 100
    res = {"tag": args.tag, "subset": len(imgs), "seed": args.seed, "imgsz": args.imgsz,
           "mAP50": round(mAP50, 4), "per_class_ap": per_class,
           "fp32_ref_same_subset": round(ref_map, 4), "drop_pt": round(drop, 2),
           "out0_max_abs_diff": round(float(np.max(diffs)), 6),
           "box_norm_max_diff": round(float(np.max(box_diffs)), 8),
           "gate_drop_le_3pt": "PASS" if drop <= 3.0 else "FAIL",
           "gate_mAP50_ge_0.45": "PASS" if mAP50 >= 0.45 else "FAIL"}
    print("RESULT " + json.dumps(res, ensure_ascii=False))
    if args.out:
        Path(args.out).write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
    return 0 if (drop <= 3.0 and mAP50 >= 0.45) else 1


if __name__ == "__main__":
    sys.exit(main())