#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""零/一输入对照: 判断输入是否真的接进图。用法: python probe_zero.py <param> <bin> <imgsz>"""
import sys
import numpy as np
import ncnn


def run(net, tag, arr):
    with net.create_extractor() as ex:
        ex.input("in0", ncnn.Mat(np.ascontiguousarray(arr)).clone())
        ret, out = ex.extract("out0")
    if ret != 0:
        print(tag, "RET", ret)
        return
    a = np.array(out)
    box = a[:4] if a.ndim == 2 else a[0, :4]
    print(tag, "shape", a.shape, "boxmax %.2f" % float(box.max()), "clsmax %.3g" % float((a[4:] if a.ndim == 2 else a[0, 4:]).max()))


def main():
    param, binf, imgsz = sys.argv[1], sys.argv[2], int(sys.argv[3])
    net = ncnn.Net()
    net.opt.use_vulkan_compute = False
    assert net.load_param(param) == 0 and net.load_model(binf) == 0
    run(net, "ZEROS", np.zeros((3, imgsz, imgsz), np.float32))
    run(net, "ONES", np.ones((3, imgsz, imgsz), np.float32))
    run(net, "HALF", np.full((3, imgsz, imgsz), 0.5, np.float32))
    print("ZERO_PROBE_OK")


if __name__ == "__main__":
    main()
