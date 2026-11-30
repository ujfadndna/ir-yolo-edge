// pl_dma 纯寄存器逻辑的原生单测（S3 Step 3，先于实现写）：用假寄存器块断言写入地址、写入顺序、中断判定与软复位。
// 运行: bash deploy/zynq/run_native_tests.sh   → 本文件输出 NATIVE_PL_DMA_PASS
#include "pl_dma.h"

#include <cstdio>
#include <utility>
#include <vector>

using namespace iryl;

namespace {

// 按绝对偏移存字的假寄存器块（偏移 ≤ 0x5C），带 CR→SR 的简化行为与 SR 写 1 清除
struct FakeDma : DmaRegs {
    unsigned w[32] = {};
    std::vector<std::pair<unsigned, unsigned> > log;

    unsigned rd(unsigned off) override { return w[off >> 2]; }

    void wr(unsigned off, unsigned v) override {
        const unsigned i = off >> 2;
        log.emplace_back(off, v);
        if (off == DMA_MM2S_SR || off == DMA_S2MM_SR) {
            w[i] &= ~v;  // 状态寄存器写 1 清除
            return;
        }
        w[i] = v;
        if (off == DMA_MM2S_CR || off == DMA_S2MM_CR) {
            const unsigned sr = off + DMA_MM2S_SR - DMA_MM2S_CR;
            w[sr >> 2] = (v & CR_RESET) ? SR_HALTED : ((v & CR_RS) ? 0 : (SR_HALTED | SR_IDLE));
        }
    }

    void fire_s2mm_irq() { w[DMA_S2MM_SR >> 2] |= SR_IOC_IRQ; }
};

} // namespace

int main() {
    // 1) 软复位：两通道都写入 Reset 位，返回前 Halted，且 Reset 位最终被清掉
    {
        FakeDma f;
        if (!dma_soft_reset(f)) { std::puts("FAIL soft_reset returned false"); return 1; }
        if (f.w[DMA_MM2S_CR >> 2] != 0 || f.w[DMA_S2MM_CR >> 2] != 0) { std::puts("FAIL reset bit left set"); return 1; }
        bool saw[2] = {false, false};
        for (size_t i = 0; i < f.log.size(); ++i) {
            if (!(f.log[i].second & CR_RESET)) continue;
            if (f.log[i].first == DMA_MM2S_CR) saw[0] = true;
            if (f.log[i].first == DMA_S2MM_CR) saw[1] = true;
        }
        if (!saw[0] || !saw[1]) { std::puts("FAIL reset not written to both channels"); return 1; }
    }

    // 2) 启动顺序与地址：先 S2MM 后 MM2S；只有 S2MM 开 IOC 中断；地址与长度写到各自的偏移
    {
        FakeDma f;
        const DmaXfer x = {0x3F000000u, 98304u, 0x3F020000u, 307200u};
        f.log.clear();
        dma_arm(f, x);
        const std::pair<unsigned, unsigned> want[] = {
            {DMA_S2MM_CR, CR_RS | CR_IOC_IRQEN}, {DMA_S2MM_DA, x.out_pa}, {DMA_S2MM_LEN, x.out_len},
            {DMA_MM2S_CR, CR_RS}, {DMA_MM2S_SA, x.in_pa}, {DMA_MM2S_LEN, x.in_len},
        };
        if (f.log.size() != 6) { std::printf("FAIL write count %u\n", (unsigned)f.log.size()); return 1; }
        for (int i = 0; i < 6; ++i) {
            if (f.log[i] != want[i]) {
                std::printf("FAIL write %d: got (%#x,%#x) want (%#x,%#x)\n", i, f.log[i].first, f.log[i].second,
                            want[i].first, want[i].second);
                return 1;
            }
        }
        // 回归：非分散聚集模式的偏移必须与 Xilinx 官方 xaxidma_hw.h 一致（板上实测：源地址写到 0x08 即 CDESC
        // 时 DMA 从地址 0 读并报 DecErr；按 0x48/0x58、0x78/0x88 那套写则通道空转）
        if (DMA_MM2S_SA != 0x18 || DMA_MM2S_LEN != 0x28 || DMA_S2MM_DA != 0x48 || DMA_S2MM_LEN != 0x58) {
            std::puts("FAIL register offsets are not the direct-mode map of xaxidma_hw.h");
            return 1;
        }
    }

    // 3) 中断判定：没来 → false；IOC 到 → true 且已清除；带错误位 → false
    {
        FakeDma f;
        const DmaXfer x = {1, 2, 3, 4};
        dma_arm(f, x);
        if (dma_irq_done(f)) { std::puts("FAIL irq reported before it fired"); return 1; }
        f.fire_s2mm_irq();
        if (!dma_irq_done(f)) { std::puts("FAIL irq not detected"); return 1; }
        if (f.w[DMA_S2MM_SR >> 2] & SR_IOC_IRQ) { std::puts("FAIL ioc bit not cleared"); return 1; }
        f.fire_s2mm_irq();
        f.w[DMA_S2MM_SR >> 2] |= SR_DMASLVERR;
        if (dma_irq_done(f)) { std::puts("FAIL error not reported"); return 1; }
    }

    // 4) 可关闭 S2MM 的完成中断（板上排查用：把「数据搬运」和「中断送达」分开看）
    {
        FakeDma f;
        const DmaXfer x = {1, 16, 2, 16};
        f.log.clear();
        dma_arm(f, x, false);
        if (f.log[0] != std::make_pair((unsigned)DMA_S2MM_CR, (unsigned)CR_RS)) {
            std::puts("FAIL irq disabled: S2MM CR should be RS only");
            return 1;
        }
    }

    std::puts("NATIVE_PL_DMA_PASS");
    return 0;
}
