// pl_dma.h — AXI DMA（寄存器直连模式）的最小用户态驱动：与 UIO 无关的纯寄存器逻辑，可在 PC 上原生单测。
// 板端的 UIO 绑定（按名打开、mmap、等中断）在 pl_path.cpp，Linux 专用。
// 寄存器偏移以 Xilinx 官方裸机驱动 xaxidma_hw.h 为准（非分散聚集模式，相对各通道基址）：
//   MM2S（基址 0x00）：控制 0x00、状态 0x04、源地址 XAXIDMA_SRCADDR_OFFSET 0x18、长度 XAXIDMA_BUFFLEN_OFFSET 0x28
//   S2MM（基址 0x30）：控制 0x30、状态 0x34、目的地址 0x48、长度 0x58
// 注意 0x08 是 CDESC（分散聚集模式的当前描述符指针），简单模式下不用。
// 2026-11-26 板上实测：把源地址写到 0x08 时 DMA 从地址 0 读，MM2S 立即报 DecErr。
#pragma once

#include <stdint.h>

namespace iryl {

// AXI DMA 寄存器块抽象：板端实现映射到 UIO 的 mmap 区，测试用假寄存器块
struct DmaRegs {
    virtual ~DmaRegs() {}
    virtual unsigned rd(unsigned off) = 0;  // 绝对偏移，见上方地址表
    virtual void wr(unsigned off, unsigned v) = 0;
};

enum { DMA_MM2S_CR = 0x00, DMA_MM2S_SR = 0x04, DMA_MM2S_SA = 0x18, DMA_MM2S_LEN = 0x28,
       DMA_S2MM_CR = 0x30, DMA_S2MM_SR = 0x34, DMA_S2MM_DA = 0x48, DMA_S2MM_LEN = 0x58 };
// DMACR 位
enum { CR_RS = 1u << 0, CR_RESET = 1u << 2, CR_IOC_IRQEN = 1u << 12 };
// DMASR 位
enum { SR_HALTED = 1u << 0, SR_IDLE = 1u << 1, SR_DMAINTERR = 1u << 4, SR_DMASLVERR = 1u << 5,
       SR_DMADECERR = 1u << 6, SR_IOC_IRQ = 1u << 12 };

struct DmaXfer {
    uint32_t in_pa, in_len;    // MM2S：从 DDR 读出送入流
    uint32_t out_pa, out_len;  // S2MM：把流写入 DDR
};

// 两通道各做一次软复位并等 Halted。JTAG 热载位流后 aresetn 没见过脉冲，靠它把 DMA 拉回已知状态。
bool dma_soft_reset(DmaRegs& r);

// 配置并启动：先 S2MM 后 MM2S，保证流的第一拍有人接。
// irq_en：S2MM 的完成中断（一次搬运只有一个中断源）；板上排查时置 false，只轮询状态寄存器。
void dma_arm(DmaRegs& r, const DmaXfer& x, bool irq_en = true);

// 中断到来后调用：S2MM 的 IOC 置位且无错误位 → 清 IOC 并返回 true；否则 false（含残留的无效中断）。
bool dma_irq_done(DmaRegs& r);

} // namespace iryl
