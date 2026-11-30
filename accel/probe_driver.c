// 探针板测：① HP 持续带宽（bw_probe 独占 HP0/HP1）② 64 路 MAC 功能+延迟（mac64 走 HP2）。
// 带宽口径：读+写合计字节 / 时间。PoC 三口挤一个 HP0 时有效带宽仅 ~124MB/s，这里对照分离口。
// 缓冲走 UIO 非缓存映射（HP 非一致），轮询 AP_CTRL bit1（本板中断不送达）。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>

#define BW_CTRL_PA  0x43C00000
#define MAC_CTRL_PA 0x43C10000
#define BUF_PA      0x3F000000
#define BUF_SZ      0x1000000
#define SRC_OFF     0x000000
#define DST_OFF     0x400000
#define MAC_IN_OFF  0x800000
#define MAC_WT_OFF  0x840000
#define MAC_OUT_OFF 0x880000
#define OC 64
#define IC 32
#define P  6400

static double now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

int main(void) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    int fdbuf = open("/dev/uio4", O_RDWR | O_SYNC);
    if (fd < 0 || fdbuf < 0) { perror("open"); return 1; }
    volatile uint32_t* bw = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, BW_CTRL_PA);
    volatile uint32_t* mac = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, MAC_CTRL_PA);
    uint8_t* buf = mmap(0, BUF_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fdbuf, 0);
    if (bw == MAP_FAILED || mac == MAP_FAILED || buf == MAP_FAILED) { perror("mmap"); return 1; }
    uint32_t* src = (uint32_t*)(buf + SRC_OFF);
    uint32_t* dst = (uint32_t*)(buf + DST_OFF);

    printf("== HP 带宽探针（src->HP0, dst->HP1）==\n");
    int sizes[] = {16384, 65536, 131072};
    for (int s = 0; s < 3; s++) {
        int nw = sizes[s];
        for (int i = 0; i < nw * 8; i++) src[i] = (uint32_t)(i * 2654435761u);
        memset(dst, 0, nw * 32);
        msync(buf, BUF_SZ, MS_SYNC);
        bw[0x10 / 4] = BUF_PA + SRC_OFF; bw[0x14 / 4] = 0;
        bw[0x1c / 4] = BUF_PA + DST_OFF; bw[0x20 / 4] = 0;
        bw[0x28 / 4] = (uint32_t)nw;
        double t0 = now_ms();
        bw[0] = 1;
        while (!(bw[0] & 2)) {}
        double t1 = now_ms();
        msync(buf, BUF_SZ, MS_SYNC | MS_INVALIDATE);
        int err = 0;
        for (int i = 0; i < nw * 8; i++) if (dst[i] != src[i]) err++;
        double mb = 2.0 * nw * 32.0 / 1e6;
        printf("BW_WORDS=%d BYTES_MB=%.2f MS=%.3f MBPS=%.1f COPY_ERR=%d\n",
               nw, mb, t1 - t0, mb / ((t1 - t0) / 1000.0), err);
    }

    printf("== 64 路 MAC 骨架（对照 v8 的 32 路 8.25ms）==\n");
    uint8_t* in = buf + MAC_IN_OFF;
    uint8_t* wt = buf + MAC_WT_OFF;
    uint8_t* out = buf + MAC_OUT_OFF;
    srand(42);
    for (int i = 0; i < P * IC; i++) in[i] = (uint8_t)(rand() % 256);
    for (int i = 0; i < OC * IC; i++) wt[i] = (uint8_t)(rand() % 256);
    msync(buf, BUF_SZ, MS_SYNC);
    mac[0x10 / 4] = BUF_PA + MAC_IN_OFF;  mac[0x14 / 4] = 0;
    mac[0x1c / 4] = BUF_PA + MAC_WT_OFF;  mac[0x20 / 4] = 0;
    mac[0x28 / 4] = BUF_PA + MAC_OUT_OFF; mac[0x2c / 4] = 0;
    double t0 = now_ms();
    mac[0] = 1;
    while (!(mac[0] & 2)) {}
    double t1 = now_ms();
    msync(buf, BUF_SZ, MS_SYNC | MS_INVALIDATE);
    int err = 0;
    for (int p = 0; p < P; p++)
        for (int oc = 0; oc < OC; oc++) {
            int32_t acc = 0;
            for (int ic = 0; ic < IC; ic++) acc += (int8_t)wt[oc * IC + ic] * (int8_t)in[p * IC + ic];
            int32_t got; memcpy(&got, out + (p * OC + oc) * 4, 4);
            if (got != acc) err++;
        }
    printf("MAC64_MS=%.3f VERIFY_ERR=%d / %d GMACPS=%.3f\n",
           t1 - t0, err, P * OC, (double)P * OC * IC / ((t1 - t0) / 1000.0) / 1e9);
    munmap((void*)bw, 0x10000); munmap((void*)mac, 0x10000); munmap(buf, BUF_SZ);
    close(fd); close(fdbuf);
    return err ? 1 : 0;
}