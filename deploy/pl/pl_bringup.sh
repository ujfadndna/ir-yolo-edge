#!/bin/sh
# PCAP 载位流 + PS-PL 桥使能（绕开 JTAG）。严格按序、每步读回。
# 前置：reset_boot --pl 引导（DMA dtb + mem=1008M）；preproc.bin 已在 /lib/firmware。
# 危险：0xF8000900 严禁写 0xFA（整板挂死需断电）；规范值 0xF。寄存器均 PS 侧（SLCR/DevCfg）。
DM=/sbin/devmem
echo "== 1 SLCR unlock =="
$DM 0xF8000008 32 0xDF0D
echo "== 2 FCLK0 100MHz =="
G=$($DM 0xF8000178 32)
$DM 0xF8000178 32 $(printf '0x%08X' $((G | 0x1)))
C=$($DM 0xF8000170 32)
# 12-01 实锤：DIVISOR1[25:20] 是二级级联分频，启动后残留为 2 → 旧掩码 0xFFFFC03F 保留它，
# 结果 FCLK0 = IO_PLL 1000MHz/10/2 = 50MHz。必须同时清 DIVISOR1 并置 1。
$DM 0xF8000170 32 $(printf '0x%08X' $(( (C & 0xFC0FC03F) | 0x00100000 | (${FCLK_DIV:-10} << 8) )))
G2=$($DM 0xF8000178 32)
$DM 0xF8000178 32 $(printf '0x%08X' $((G2 & 0xFFFFFFFE)))
echo "FCLK0_CTRL(0x170) rb: $($DM 0xF8000170 32)  gate(0x178) rb: $($DM 0xF8000178 32)"
echo "== 3 level shifters 0xF =="
$DM 0xF8000900 32 0xF
echo "LVL_SHFTR(0x900) rb: $($DM 0xF8000900 32)"
echo "== 4 PL reset clear =="
$DM 0xF8000240 32 0x0
echo "FPGA_RST_CTRL(0x240) rb: $($DM 0xF8000240 32)"
echo "== 5 PCAP load preproc_sw.bin =="
echo preproc_sw.bin > /sys/class/fpga_manager/fpga0/firmware
echo "DevCfg STATUS(0xF8007014): $($DM 0xF8007014 32)"
echo BRINGUP_DONE