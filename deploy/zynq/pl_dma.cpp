#include "pl_dma.h"

namespace iryl {

static bool halted(DmaRegs& r, unsigned sr) { return (r.rd(sr) & SR_HALTED) != 0; }

bool dma_soft_reset(DmaRegs& r) {
    r.wr(DMA_MM2S_CR, CR_RESET);
    r.wr(DMA_S2MM_CR, CR_RESET);
    for (int i = 0; i < 10000 && !(halted(r, DMA_MM2S_SR) && halted(r, DMA_S2MM_SR)); ++i) {}
    if (!(halted(r, DMA_MM2S_SR) && halted(r, DMA_S2MM_SR))) return false;
    r.wr(DMA_MM2S_CR, 0);
    r.wr(DMA_S2MM_CR, 0);
    return true;
}

void dma_arm(DmaRegs& r, const DmaXfer& x, bool irq_en) {
    r.wr(DMA_S2MM_CR, CR_RS | (irq_en ? CR_IOC_IRQEN : 0));
    r.wr(DMA_S2MM_DA, x.out_pa);
    r.wr(DMA_S2MM_LEN, x.out_len);
    r.wr(DMA_MM2S_CR, CR_RS);
    r.wr(DMA_MM2S_SA, x.in_pa);
    r.wr(DMA_MM2S_LEN, x.in_len);  // 写长度即启动
}

bool dma_irq_done(DmaRegs& r) {
    const unsigned s = r.rd(DMA_S2MM_SR);
    const unsigned err = s & (SR_DMAINTERR | SR_DMASLVERR | SR_DMADECERR);
    if (s & SR_IOC_IRQ) r.wr(DMA_S2MM_SR, SR_IOC_IRQ);  // 写 1 清除
    return (s & SR_IOC_IRQ) && !err;
}

} // namespace iryl
