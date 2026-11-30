// conv1x1 PL 加速器板端驱动 + ARM 对比（C9）。
// mmap /dev/mem：ctrl@0x43C00000（s_axilite），缓冲@0x3F000000（保留 DDR）。
// HLS 寄存器：0x00 CTRL(bit0 start/bit1 done)，0x10/14 in，0x18/1c wt，0x20/24 out（64 位地址）。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>

#define CTRL_PA 0x43C00000
#define BUF_PA  0x3F000000
#define IN_OFF  0x000000
#define WT_OFF  0x032000
#define OUT_OFF 0x033000
#define OC 32
#define IC 32
#define P 6400

static double now_ms() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; }

int main() {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("open /dev/mem"); return 1; }
    int fdbuf = open("/dev/uio4", O_RDWR | O_SYNC);  // ir-dma-buf 保留区，UIO 非缓存映射（HP 口非一致）
    if (fdbuf < 0) { perror("open /dev/uio4"); return 1; }
    volatile uint32_t* ctrl = (volatile uint32_t*)mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, CTRL_PA);
    uint8_t* buf = (uint8_t*)mmap(0, 0x100000, PROT_READ | PROT_WRITE, MAP_SHARED, fdbuf, 0);
    if (ctrl == MAP_FAILED || buf == MAP_FAILED) { perror("mmap"); return 1; }
    uint8_t* in = buf + IN_OFF; uint8_t* wt = buf + WT_OFF; uint8_t* out = buf + OUT_OFF;
    srand(42);
    for (int i = 0; i < P * IC; i++) in[i] = (uint8_t)(rand() % 256);
    for (int i = 0; i < OC * IC; i++) wt[i] = (uint8_t)(rand() % 256);
    msync(buf, 0x100000, MS_SYNC);  // HP 口非一致：刷 input/wt 到 DDR 再让 PL 读
    ctrl[0x10 / 4] = BUF_PA + IN_OFF;  ctrl[0x14 / 4] = 0;
    ctrl[0x1c / 4] = BUF_PA + WT_OFF;  ctrl[0x20 / 4] = 0;
    ctrl[0x28 / 4] = BUF_PA + OUT_OFF; ctrl[0x2c / 4] = 0;
    double t0 = now_ms();
    ctrl[0] = 1;
    while (!(ctrl[0] & 2)) {}
    double t1 = now_ms();
    msync(buf, 0x100000, MS_SYNC | MS_INVALIDATE);  // 失效 cache 再读 PL 写回的 output
    printf("PL_CONV_MS=%.3f CTRL=0x%08x\n", t1 - t0, ctrl[0]);
    printf("DBG in0..3=%d %d %d %d wt0..3=%d %d %d %d\n",
           (int8_t)in[0], (int8_t)in[1], (int8_t)in[2], (int8_t)in[3],
           (int8_t)wt[0], (int8_t)wt[1], (int8_t)wt[2], (int8_t)wt[3]);
    int32_t o0, o1, o2, o3;
    memcpy(&o0, out + 0, 4); memcpy(&o1, out + 4, 4); memcpy(&o2, out + 8, 4); memcpy(&o3, out + 12, 4);
    printf("DBG out0..3=%d %d %d %d\n", o0, o1, o2, o3);
    int err = 0;
    for (int p = 0; p < P; p++)
        for (int oc = 0; oc < OC; oc++) {
            int32_t acc = 0;
            for (int ic = 0; ic < IC; ic++) acc += (int8_t)wt[oc * IC + ic] * (int8_t)in[p * IC + ic];
            int32_t got; memcpy(&got, out + (p * OC + oc) * 4, 4);
            if (got != acc) err++;
        }
    printf("VERIFY_ERR=%d / %d\n", err, P * OC);
    volatile int32_t sink = 0;
    double a0 = now_ms();
    for (int p = 0; p < P; p++)
        for (int oc = 0; oc < OC; oc++) {
            int32_t acc = 0;
            for (int ic = 0; ic < IC; ic++) acc += (int8_t)wt[oc * IC + ic] * (int8_t)in[p * IC + ic];
            sink += acc;
        }
    double a1 = now_ms();
    printf("ARM_NAIVE_CONV_MS=%.3f sink=%d\n", a1 - a0, (int)sink);
    munmap((void*)ctrl, 0x10000); munmap(buf, 0x100000); close(fd);
    return 0;
}