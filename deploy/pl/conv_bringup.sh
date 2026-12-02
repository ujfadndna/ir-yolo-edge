#!/bin/sh
# conv1x1 加速器位流 PCAP 载入 + PS-PL 桥使能。寄存器序列同 pl_bringup（FCLK0 100MHz / LVL 0xF / 复位清 0）。
# 前置：conv.bin（字节交换）已在 /lib/firmware。0xF8000900 严禁 0xFA。
DM=/sbin/devmem
echo "== SLCR unlock =="; $DM 0xF8000008 32 0xDF0D
echo "== FCLK0 100MHz =="
G=$($DM 0xF8000178 32); $DM 0xF8000178 32 $(printf '0x%08X' $((G | 0x1)))
# 12-01 实锤：DIVISOR1[25:20] 是二级级联分频，启动后残留为 2 → 旧掩码 0xFFFFC03F 保留它，
# 结果 FCLK0 = IO_PLL 1000MHz/10/2 = 50MHz（全部拍数账被放大 2×）。必须同时清 DIVISOR1 并置 1。
C=$($DM 0xF8000170 32); $DM 0xF8000170 32 $(printf '0x%08X' $(( (C & 0xFC0FC03F) | 0x00100000 | (${FCLK_DIV:-10} << 8) )))
G2=$($DM 0xF8000178 32); $DM 0xF8000178 32 $(printf '0x%08X' $((G2 & 0xFFFFFFFE)))
echo "FCLK0 rb: $($DM 0xF8000170 32)"
echo "== LVL 0xF =="; $DM 0xF8000900 32 0xF; echo "LVL rb: $($DM 0xF8000900 32)"
echo "== PL reset clear =="; $DM 0xF8000240 32 0x0
echo "== PCAP load conv.bin =="; echo conv.bin > /sys/class/fpga_manager/fpga0/firmware
echo "DevCfg(0xF8007014): $($DM 0xF8007014 32)"
echo CONV_BRINGUP_DONE