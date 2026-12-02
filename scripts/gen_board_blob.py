#!/usr/bin/env python3
"""生成板端编排器要的 blob：权重+参数块、张量表、算子表（C 可直接 fread 的定长记录）。

产出 build/pl_blob.bin（权重+参数，载入 arena 前段）与 build/pl_ops.bin（张量表+算子表）。
算子类型：0=conv(PL) 1=add(ARM) 2=concat(ARM) 3=maxpool(ARM) 4=resize(ARM)。
"""
import argparse
import json
import struct
import sys
from pathlib import Path

import numpy as np


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--table", default="export/pl_int8_layer_table.json")
    ap.add_argument("--params", default="export/pl_int8_params.npz")
    ap.add_argument("--out-blob", default="build/pl_blob.bin")
    ap.add_argument("--out-ops", default="build/pl_ops.bin")
    args = ap.parse_args()
    t = json.loads(Path(args.table).read_text(encoding="utf-8"))
    z = np.load(args.params)
    w = z["weights"]
    pb = z["param_blob"]
    blob = np.concatenate([w, np.zeros(t["param_blob_off"] - w.size, dtype=np.int8), pb])
    Path(args.out_blob).write_bytes(blob.tobytes())

    names = sorted(t["tensors"].keys())
    tid = {n: i for i, n in enumerate(names)}
    recs, nameblob = [], bytearray()
    for n in names:
        m = t["tensors"][n]
        noff = len(nameblob)
        nameblob += n.encode() + b"\0"
        recs.append(struct.pack("<6ifiI", m["addr"], m["c"], m["h"], m["w"], m["rs"],
                                m["pstride"], m["scale"], m["zp"], noff))
    ops = []
    for op in t["ops"]:
        k = op["op"]
        if k == "conv":
            p = t["convs"][op["param"]]
            ops.append(struct.pack("<iI", 0, op["param"]))
        elif k == "add":
            # M4c：尾部追加 engine/ma/mb/ls（整数 PL add 参数，引擎 mode=1）
            ops.append(struct.pack("<i3i6f", 1, tid[op["a"]], tid[op["b"]], tid[op["out"]],
                                   op["sa"], op["za"], op["sb"], op["zb"], op["so"], op["zo"])
                        + struct.pack("<4i", op.get("engine", 0), op.get("ma", 0), op.get("mb", 0), op.get("ls", 0)))
        elif k == "concat":
            body = struct.pack("<i4i", 2, tid[op["out"]], op["c"], op["h"], op["w"])
            body += struct.pack("<i", len(op["parts"]))
            for p in op["parts"]:
                body += struct.pack("<3ifi", tid[p["src"]], p["c"], p["off"], p["scale"], p["zp"])
            ops.append(body)
        elif k == "maxpool":
            ops.append(struct.pack("<i8i", 3, tid[op["src"]], tid[op["out"]], op["c"], op["h"],
                                   op["w"], op["k"], op["stride"], op["pad"]))
        elif k == "resize":
            ops.append(struct.pack("<i5i", 4, tid[op["src"]], tid[op["out"]], op["c"], op["h"], op["w"]))
        else:
            raise SystemExit("unknown op " + k)
    convs = []
    for p in t["convs"]:
        convs.append(struct.pack("<2i19i", tid[p["src"]], tid[p["out"]],
                                 p["w_off"], p["param_off"], p["cin"], p["cout"], p["hin"], p["win"],
                                 p["hout"], p["wout"], p["k"], p["stride"], p["pad"], p["oc_tiles"],
                                 int(p["has_silu"]), p["z_in"], p["z_mid"], p["z_out"],
                                 p.get("acc_mode", 0), p.get("src_ch_off", 0), p.get("acc_off", 0)))
    heads = [tid[h] for h in t["head_outputs"]]
    with open(args.out_ops, "wb") as f:
        f.write(struct.pack("<7i", t["arena_base"], t["act_base"], t["weight_bytes"],
                            t["param_blob_off"], len(names), len(ops), len(convs)))
        f.write(struct.pack("<i", t["lanes"]))
        f.write(struct.pack("<7i", *(heads + [tid[t["input"]]])))
        f.write(b"".join(recs))
        f.write(struct.pack("<i", len(nameblob)))
        f.write(bytes(nameblob))
        f.write(struct.pack("<i", len(ops)))
        for o in ops:
            f.write(struct.pack("<i", len(o)))
            f.write(o)
        f.write(b"".join(convs))
    print(f"BLOB_OK {args.out_blob} ({len(blob)} B)  OPS_OK {args.out_ops} "
          f"tensors={len(names)} ops={len(ops)} convs={len(convs)}")
    print(f"ARENA act_base={t['act_base']} total={t['total_bytes']}")


if __name__ == "__main__":
    main()