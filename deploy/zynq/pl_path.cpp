#include "pl_path.h"

#ifdef __linux__

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "preproc_stats.h"

namespace iryl {

namespace {

// 位流已载入（DevCfg STATUS 0xF8007014 bit10 = PL_INIT，「PL 已初始化、可访问 I/O」）且电平移位器已使能
// （SLCR 0xF8000900 = 0xF）才允许访问 PL。板上实测：JTAG 载入位流后读回 0x40000F30（bit10 = 1，bit13 = 0）。
bool pl_ready() {
    const int fd = ::open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) {
        std::fprintf(stderr, "[pl] open /dev/mem failed: %s\n", std::strerror(errno));
        return false;
    }
    volatile unsigned* slcr = static_cast<volatile unsigned*>(::mmap(0, 0x1000, PROT_READ, MAP_SHARED, fd, 0xF8000000));
    volatile unsigned* devcfg = static_cast<volatile unsigned*>(::mmap(0, 0x1000, PROT_READ, MAP_SHARED, fd, 0xF8007000));
    ::close(fd);
    if (slcr == MAP_FAILED || devcfg == MAP_FAILED) {
        std::fprintf(stderr, "[pl] mmap PS registers failed: %s\n", std::strerror(errno));
        return false;
    }
    const unsigned lvl = slcr[0x900 / 4];
    const unsigned status = devcfg[0x014 / 4];
    ::munmap(const_cast<unsigned*>(slcr), 0x1000);
    ::munmap(const_cast<unsigned*>(devcfg), 0x1000);
    bool ok = true;
    if (!(status & (1u << 10))) {
        std::fprintf(stderr, "[pl] PL 未配置（DevCfg 0xF8007014=0x%08x，bit10=0）：先用 load_handshake.tcl 载入位流\n", status);
        ok = false;
    }
    // 低 4 位 PS→PL（GP 口必须有），第 4 位起 PL→PS（HP 口依赖；板上实测写 0xFA 读回 0x1A）
    const unsigned ps_to_pl = lvl & 0xFu;
    const unsigned pl_to_ps = (lvl >> 4) & 0xFu;
    std::fprintf(stderr, "[pl] LVL_SHFTR_EN=0x%x（PS→PL=0x%x，PL→PS=0x%x）\n", lvl, ps_to_pl, pl_to_ps);
    if (ps_to_pl == 0) {
        std::fprintf(stderr, "[pl] PS→PL 电平移位器未使能（LVL_SHFTR_EN=0x%x）：先执行 pspl_bridge.tcl\n", lvl);
        ok = false;
    }
    return ok;
}

} // namespace

Uio::~Uio() {
    if (fd >= 0) ::close(fd);
}

bool Uio::open_by_name(const char* name) {
    for (int i = 0; i < 16 && fd < 0; ++i) {
        char path[96], got[64] = {0};
        std::snprintf(path, sizeof path, "/sys/class/uio/uio%d/name", i);
        FILE* f = std::fopen(path, "r");
        if (!f) continue;
        const bool match = std::fgets(got, sizeof got, f) && std::strncmp(got, name, std::strlen(name)) == 0;
        std::fclose(f);
        if (!match) continue;

        unsigned long sz = 0x1000;
        std::snprintf(path, sizeof path, "/sys/class/uio/uio%d/maps/map0/size", i);
        FILE* fs = std::fopen(path, "r");
        if (fs) {
            if (std::fscanf(fs, "%lx", &sz) != 1 || sz == 0) sz = 0x1000;
            std::fclose(fs);
        }
        std::snprintf(path, sizeof path, "/dev/uio%d", i);
        const int fdv = ::open(path, O_RDWR | O_SYNC);
        if (fdv < 0) continue;
        void* m = ::mmap(0, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fdv, 0);
        if (m == MAP_FAILED) {
            std::fprintf(stderr, "[pl] mmap %s failed: %s\n", path, std::strerror(errno));
            ::close(fdv);
            continue;
        }
        fd = fdv;
        regs = static_cast<volatile unsigned*>(m);
        size = sz;
        map = m;
    }
    return fd >= 0;
}

bool Uio::wait_irq(int timeout_ms) {
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    if (::poll(&p, 1, timeout_ms) <= 0) return false;
    uint32_t count = 0;
    return ::read(fd, &count, sizeof count) == static_cast<ssize_t>(sizeof count);
}

void Uio::irq_enable() {
    const uint32_t one = 1;  // uio_pdrv_genirq：写任意非零值重新使能中断线
    if (::write(fd, &one, sizeof one) < 0) std::fprintf(stderr, "[pl] irq_enable failed: %s\n", std::strerror(errno));
}

bool PlPath::init() {
    if (!pl_ready()) return false;
    struct Need {
        Uio* u;
        const char* name;
    } const needs[] = {
        {&dma, "ir-uio-dma"}, {&ctrl, "ir-uio-ctrl"}, {&st, "ir-uio-status"}, {&buf, "ir-dma-buf"},
    };
    for (const Need& n : needs) {
        if (!n.u->open_by_name(n.name)) {
            std::fprintf(stderr, "[pl] UIO 节点 %s 不存在：需要用 ir-yolo-edge-pl.dtb 引导（reset_boot.py --pl）\n", n.name);
            return false;
        }
    }
    if (buf.size < OUT_PA + OUT_LEN - BUF_PA) {
        std::fprintf(stderr, "[pl] 保留内存区域过小：0x%lx（设备树需含 reserved-memory 的 dma-buf 节点）\n", buf.size);
        return false;
    }
    in = static_cast<volatile unsigned char*>(buf.map) + (IN_PA - BUF_PA);
    out = static_cast<unsigned char*>(buf.map) + (OUT_PA - BUF_PA);
    if (!dma_soft_reset(regs)) {
        std::fprintf(stderr, "[pl] DMA 软复位失败：位流与设备树是否匹配\n");
        return false;
    }
    dma.irq_enable();
    ok = true;
    std::fprintf(stderr, "[pl] ready: dma/ctrl/status/buf 已映射, in=0x%08x out=0x%08x\n", IN_PA, OUT_PA);
    return true;
}

void PlPath::frame_reset() {
    ctrl.wr(0x08, 1);  // 通道 2 bit0：帧复位脉冲，IP 回到空闲后收到的第一拍即帧首
    ctrl.wr(0x08, 0);
}

void PlPath::recover() {
    dma_soft_reset(regs);
    frame_reset();
    dma.irq_enable();
}

bool PlPath::run(const unsigned char* yuy2, unsigned len, int timeout_ms) {
    if (!ok || len == 0 || len > IN_LEN) return false;
    for (unsigned i = 0; i < len; ++i) in[i] = yuy2[i];
    frame_reset();
    ctrl.wr(0x00, ctrl_word(lo, gain));  // 通道 1：[15:0] lo，[31:16] gain
    DmaXfer x;
    x.in_pa = IN_PA;
    x.in_len = len;
    x.out_pa = OUT_PA;
    x.out_len = OUT_LEN;
    dma_arm(regs, x);
    regs.wr(DMA_S2MM_SR, SR_IOC_IRQ);  // 清上一帧残留 IOC，确保轮询等到本次传输完成（否则两遍对拍拿到第一遍输出）
    // 板上 IRQ_F2P 中断未送达（DMA 数据通路已完成但 UIO 中断超时），改轮询 S2MM 状态寄存器（pl_dma.h 注明的排查回退）
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        if (dma_irq_done(regs)) break;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() > timeout_ms) {
            std::fprintf(stderr, "[pl] DMA 轮询超时\n");
            recover();
            return false;
        }
        ::usleep(500);
    }
    const unsigned s = st.rd(0x00);
    min14 = s & 0xFFFFu;
    max14 = s >> 16;
    window_from_stats(min14, max14, lo, gain);  // 下一帧的窗口
    return true;
}

} // namespace iryl

#endif
