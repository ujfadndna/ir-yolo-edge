#!/bin/bash
# 编译板端 dtb（在 WSL 内运行）。变体：
#   base（默认）ir-yolo-edge.dts     → ir-yolo-edge.dtb      PS 外设 + 2 个 UIO 节点
#   pl            ir-yolo-edge-pl.dts → ir-yolo-edge-pl.dtb  另加 AXI DMA（带中断）与保留内存节点
# 基底是 WSL 内核树里的厂家 atk-navigator-7020.dts（只读引用，内核树不落任何改动）；共性部分在 ir-yolo-edge.dtsi。
# 用法（Windows Git Bash）: wsl -d Ubuntu -u root -- bash /mnt/d/Yolo-Redlight/scripts/build_board_dtb.sh [base|pl]
set -e
KS=${KS:-/root/kernel-src/atk-zynq-linux-xlnx}
VARIANT=${1:-base}
ROOT=$(cd "$(dirname "$0")/.." && pwd -P)
DDIR=$KS/arch/arm/boot/dts
case $VARIANT in
    base) SRC=$ROOT/deploy/zynq/ir-yolo-edge.dts;    OUT=$ROOT/deploy/zynq/ir-yolo-edge.dtb;    NUIO=3 ;;
    pl)   SRC=$ROOT/deploy/zynq/ir-yolo-edge-pl.dts; OUT=$ROOT/deploy/zynq/ir-yolo-edge-pl.dtb; NUIO=5 ;;
    *) echo "unknown variant: $VARIANT (base|pl)"; exit 1 ;;
esac
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

[ -f "$DDIR/atk-navigator-7020.dts" ] || { echo "kernel dts base missing: $DDIR"; exit 1; }
[ -f "$SRC" ] || { echo "dts source missing: $SRC"; exit 1; }
cpp -nostdinc -I "$KS/include" -I "$DDIR" -I "$DDIR/include" -I "$ROOT/deploy/zynq" -undef -D__DTS__ \
    -x assembler-with-cpp "$SRC" > "$TMP/ir.dts"
dtc -I dts -O dtb -b 0 -o "$OUT" "$TMP/ir.dts"

FLATTENED=$(dtc -I dtb -O dts "$OUT" 2>/dev/null)
if echo "$FLATTENED" | grep -q "amba_pl"; then echo "FAIL: amba_pl still present"; exit 1; fi
UIO=$(echo "$FLATTENED" | grep -c "generic-uio")
[ "$UIO" -eq "$NUIO" ] || { echo "FAIL: generic-uio nodes = $UIO (expect $NUIO)"; exit 1; }
if [ "$VARIANT" = pl ]; then
    echo "$FLATTENED" | grep -Eq "interrupts = <0x0+ 0x1d 0x0*4>;" || { echo "FAIL: dma interrupt property missing"; exit 1; }
    echo "$FLATTENED" | grep -q "no-map" || { echo "FAIL: reserved-memory no-map node missing"; exit 1; }
fi
echo "variant=$VARIANT generic-uio nodes: $UIO; regs outside the PS space:"
echo "$FLATTENED" | grep -o 'reg = <0x[34][0-9a-f]\{7\}[^>]*>'
cp "$OUT" /mnt/d/tftp_root/ 2>/dev/null && echo "copied to D:/tftp_root/$(basename "$OUT")"
ls -la "$OUT"
echo "BOARD_DTB_OK"
