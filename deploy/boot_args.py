#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""reset_boot.py 的命令行解析（单独成模块，便于单测；导入无副作用）。

位置参数沿用旧语义: [等待提示符秒=100] [debug] [引导后监控秒=0]
可选开关（可出现在任意位置）:
  --dtb <文件名>  TFTP 下载的 dtb 文件名（默认 ir-yolo-edge.dtb）
  --mem <大小>    追加到 bootargs 的 mem= 值。默认不用：本板实测 mem=1008M 会让内核在打印第一行日志前无声卡死
  --pl            只把设备树换成 ir-yolo-edge-pl.dtb（DMA 与保留内存节点都在设备树里，bootargs 不变）
"""

DEFAULT_DTB = "ir-yolo-edge.dtb"
PL_DTB = "ir-yolo-edge-pl.dtb"


class Args(object):
    def __init__(self):
        self.wait_s = 100
        self.debug = False
        self.monitor_s = 0
        self.dtb = DEFAULT_DTB
        self.mem = ""

    def __repr__(self):
        return "Args(wait_s=%r, debug=%r, monitor_s=%r, dtb=%r, mem=%r)" % (
            self.wait_s, self.debug, self.monitor_s, self.dtb, self.mem)


def parse(argv):
    a = Args()
    pos = []
    i = 0
    while i < len(argv):
        t = argv[i]
        if t == "--pl":
            a.dtb = PL_DTB
        elif t in ("--dtb", "--mem"):
            if i + 1 >= len(argv):
                raise ValueError("%s 需要一个参数" % t)
            i += 1
            if t == "--dtb":
                a.dtb = argv[i]
            else:
                a.mem = argv[i]
        elif t.startswith("--"):
            raise ValueError("未知选项: %s" % t)
        else:
            pos.append(t)
        i += 1
    if len(pos) > 0:
        a.wait_s = int(pos[0])
    if len(pos) > 1:
        a.debug = pos[1] == "debug"
    if len(pos) > 2:
        a.monitor_s = int(pos[2])
    return a
