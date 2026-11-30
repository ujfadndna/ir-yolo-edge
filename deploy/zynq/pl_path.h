// pl_path.h — 板端 PL 数据通路的 UIO 绑定（Linux 专用）：按名打开 /dev/uioN、映射寄存器与保留内存、等中断。
// 节点名与地址见 deploy/zynq/ir-yolo-edge-pl.dts；像素时序与契约见 docs/preproc-contract.md。
#pragma once

#ifdef __linux__

#include <stdint.h>

#include "pl_dma.h"

namespace iryl {

// 一个 generic-uio 节点：maps/map0 映射到用户态；带 interrupts 属性的节点可 wait_irq()
struct Uio {
    int fd = -1;
    volatile unsigned* regs = 0;
    unsigned long size = 0;
    void* map = 0;  // mmap 返回的原指针；DMA 缓冲区的别名从它转出（不带 volatile）

    ~Uio();
    // 用 /sys/class/uio/uioX/name 找节点，不依赖编号（探测顺序没有保证）
    bool open_by_name(const char* name);
    void wr(unsigned off, unsigned v) { regs[off / 4] = v; }
    unsigned rd(unsigned off) { return regs[off / 4]; }
    // 等一次中断，超时返回 false。中断源处理完必须调 irq_enable()，否则不会再触发
    bool wait_irq(int timeout_ms);
    void irq_enable();
};

struct UioDmaRegs : DmaRegs {
    Uio& u;
    explicit UioDmaRegs(Uio& uio) : u(uio) {}
    unsigned rd(unsigned off) override { return u.rd(off); }
    void wr(unsigned off, unsigned v) override { u.wr(off, v); }
};

// DMA 缓冲区：DDR 顶部 1 MiB，由设备树里的 reserved-memory(no-map) 预留，不进内核的内存分配
const uint32_t BUF_PA = 0x3F000000u;
const uint32_t IN_PA = 0x3F000000u;
const uint32_t IN_LEN = 256 * 192 * 2;
const uint32_t OUT_PA = 0x3F020000u;
const uint32_t OUT_LEN = 320 * 320 * 3;

// 整条 PL 通路：AXI DMA + ctrl/status GPIO + 保留内存
struct PlPath {
    Uio dma, ctrl, st, buf;
    UioDmaRegs regs;
    volatile unsigned char* in = 0;  // 写方向：非缓存映射，DMA 直接读
    unsigned char* out = 0;          // 读方向：FPGA 写好的 320×320 RGB
    unsigned lo = 0, gain = 4;       // 首帧用全量程窗口
    unsigned min14 = 0, max14 = 0;
    bool ok = false;

    PlPath() : regs(dma) {}
    // 位流未载入或电平移位器未使能时拒绝初始化，绝不触碰 PL 寄存器（否则总线挂死，只能断电）
    bool init();
    // 一帧：拷入 → 下发窗口 → 帧复位 → 启动 DMA → 等中断 → 读回统计。失败返回 false，原因打到 stderr。
    bool run(const unsigned char* yuy2, unsigned len, int timeout_ms = 2000);

private:
    void frame_reset();
    void recover();
};

} // namespace iryl

#endif
