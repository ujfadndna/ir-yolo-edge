// C6 决策微基准：量 ARM 侧胶水的两个主因各占多少。
//  (1) UIO 非缓存 arena（pgprot_noncached）vs 普通 cacheable 内存：16B NEON VLD1/VST1 吞吐
//  (2) 逐 lane VDIV.F32 vs 倒数乘 VMUL：纯算术吞吐
// 用法(板端): ./arena_bench [uio_dev]   默认 /dev/uio4；打不开则只跑 (2)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <arm_neon.h>
#include <errno.h>

static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }

// 16B 粒度读+写：src→dst，n 字节。与 pl_full.cpp 的 plf_*x16 路径同访存形状
static void copy16(const void *src, void *dst, size_t n) {
    const uint8_t *s = (const uint8_t *)src; uint8_t *d = (uint8_t *)dst; size_t i;
    for (i = 0; i + 16 <= n; i += 16) vst1q_u8(d + i, vld1q_u8(s + i));
}
// 8B 粒度对照（看 NEON 16B 是否已经是最优）
static void copy8(const void *src, void *dst, size_t n) {
    const uint8_t *s = (const uint8_t *)src; uint8_t *d = (uint8_t *)dst; size_t i;
    for (i = 0; i + 8 <= n; i += 8) vst1_u8(d + i, vld1_u8(s + i));
}
// 逐 lane 标量 VDIV.F32（ARMv7 NEON 无向量除法，pl_full.cpp 正是这么做的） vs 倒数乘 VMUL
static float vdiv_path(const float *a, float so, float *o, size_t n) {
    float32x4_t acc = vdupq_n_f32(0);
    for (size_t i = 0; i + 4 <= n; i += 4) {
        float32x4_t v = vld1q_f32(a + i); float32x4_t r;
        r = vsetq_lane_f32(vgetq_lane_f32(v, 0) / so, r, 1);   // 逐 lane：编译器出 VDIV.F32
        r = vsetq_lane_f32(vgetq_lane_f32(v, 1) / so, r, 1);
        r = vsetq_lane_f32(vgetq_lane_f32(v, 2) / so, r, 2);
        r = vsetq_lane_f32(vgetq_lane_f32(v, 3) / so, r, 3);
        r = vsetq_lane_f32(vgetq_lane_f32(v, 0) / so, r, 0);
        vst1q_f32(o + i, r); acc = vaddq_f32(acc, r);
    }
    float t[4]; vst1q_f32(t, acc); return t[0] + t[1] + t[2] + t[3];
}
static float vmul_path(const float *a, float so, float *o, size_t n) {
    float32x4_t vs = vdupq_n_f32(1.0f / so); float32x4_t acc = vdupq_n_f32(0);
    for (size_t i = 0; i + 4 <= n; i += 4) { float32x4_t v = vmulq_f32(vld1q_f32(a + i), vs); vst1q_f32(o + i, v); acc = vaddq_f32(acc, v); }
    float t[4]; vst1q_f32(t, acc); return t[0] + t[1] + t[2] + t[3];
}

int main(int argc, char **argv) {
    const size_t SZ = 2u << 20;   // 2 MB（胶水一帧总读写约 9.6MB，取 1/5 便于多次平均）
    size_t i; double t0, t1; volatile float sink = 0;
    uint8_t *cached = (uint8_t *)malloc(SZ); uint8_t *cdst = (uint8_t *)malloc(SZ);
    if (!cached || !cdst) { puts("malloc fail"); return 1; }
    memset(cached, 1, SZ); memset(cdst, 0, SZ);
    const int R = 20;
    t0 = now_ms(); for (i = 0; i < R; i++) copy16(cached, cdst, SZ); t1 = now_ms();
    double cached_ms = (t1 - t0) / R;
    printf("cached   copy16 2MB: %7.3f ms  (%6.1f MB/s)  per16B=%5.1f cyc@667MHz\n", cached_ms, 2.0 * SZ / cached_ms / 1e3, cached_ms * 667e6 / (SZ / 16) / 1e3);
    t0 = now_ms(); for (i = 0; i < R; i++) copy8(cached, cdst, SZ); t1 = now_ms();
    double cached8_ms = (t1 - t0) / R;
    printf("cached   copy8  2MB: %7.3f ms  (%6.1f MB/s)\n", cached8_ms, 2.0 * SZ / cached8_ms / 1e3);
    // (2) 算术
    float *fa = (float *)malloc(SZ), *fo = (float *)malloc(SZ);
    for (i = 0; i < SZ / 4; i++) fa[i] = (float)(i % 251) * 0.37f - 40.f;
    t0 = now_ms(); for (i = 0; i < R; i++) sink += vdiv_path(fa, 0.207f, fo, SZ / 4); t1 = now_ms();
    double div_ms = (t1 - t0) / R;
    t0 = now_ms(); for (i = 0; i < R; i++) sink += vmul_path(fa, 0.207f, fo, SZ / 4); t1 = now_ms();
    double mul_ms = (t1 - t0) / R;
    printf("vdivq_f32 %zu lanes: %7.3f ms  (%5.1f cyc/lane)   vmulq: %7.3f ms (%5.1f cyc/lane)  ratio %.1fx\n",
           SZ / 4, div_ms, div_ms * 667e6 / (SZ / 4) / 1e3, mul_ms, mul_ms * 667e6 / (SZ / 4) / 1e3, div_ms / mul_ms);
    // (1) UIO arena
    const char *dev = argc > 1 ? argv[1] : "/dev/uio4";
    int fd = open(dev, O_RDWR | O_SYNC);
    if (fd < 0) { printf("UIO open %s fail (%s) — skip arena test\n", dev, strerror(fd)); return 0; }
    size_t usz = 16u << 20;
    uint8_t *arena = (uint8_t *)mmap(0, usz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (arena == MAP_FAILED) { puts("uio mmap fail"); return 0; }
    // 读 arena 偏移 0→写偏移 4MB（不碰引擎寄存器区；arena 是纯数据区）
    const int R2 = 5;
    t0 = now_ms(); for (i = 0; i < R2; i++) copy16(arena, arena + (4u << 20), SZ); t1 = now_ms();
    double u16 = (t1 - t0) / R2;
    printf("UIO uncached copy16 2MB: %7.3f ms (%6.1f MB/s) per16B=%5.1f cyc@667MHz  vs cached %.0fx\n", u16, 2.0 * SZ / u16 / 1e3, u16 * 667e6 / (SZ / 16) / 1e3, u16 / cached_ms);
    t0 = now_ms(); for (i = 0; i < R2; i++) copy8(arena, arena + (4u << 20), SZ); t1 = now_ms();
    double u8 = (t1 - t0) / R2;
    printf("UIO uncached copy8  2MB: %7.3f ms (%6.1f MB/s)\n", u8, 2.0 * SZ / u8 / 1e3);
    // 纯读、纯写（胶水读 PL 输出、写 PL 输入，两者的代价可能不对称）
    volatile uint8_t sink16[16] __attribute__((aligned(16)));
    t0 = now_ms(); for (i = 0; i < R2; i++) { uint8x16_t acc = vdupq_n_u8(0); for (size_t j = 0; j < SZ; j += 16) acc = veorq_u8(acc, vld1q_u8(arena + j)); vst1q_u8((uint8_t *)sink16, acc); } t1 = now_ms();
    double ur = (t1 - t0) / R2;
    t0 = now_ms(); for (i = 0; i < R2; i++) { uint8x16_t z = vdupq_n_u8(0); for (size_t j = 0; j < SZ; j += 16) vst1q_u8(arena + (8u << 20) + j, z); } t1 = now_ms();
    double uw = (t1 - t0) / R2;
    printf("UIO read-only 2MB: %7.3f ms (%5.1f cyc/16B)   write-only: %7.3f ms (%5.1f cyc/16B)\n", ur, ur * 667e6 / (SZ / 16) / 1e3, uw, uw * 667e6 / (SZ / 16) / 1e3);
    munmap(arena, usz); close(fd);
    // (3) /dev/mem + O_SYNC → 期望 pgprot_writecombine（pfn_valid 为真时 ARM32 的规则）：非缓存但可写合并、读可流水
    int fm = open("/dev/mem", O_RDWR | O_SYNC);
    if (fm < 0) { printf("/dev/mem open fail (%d) — skip WC test\n", errno); return 0; }
    uint8_t *wc = (uint8_t *)mmap(0, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fm, 0x3F000000u);
    if (wc == MAP_FAILED) { printf("/dev/mem mmap 0x3F000000 fail (%d) — STRICT_DEVMEM? skip\n", errno); close(fm); return 0; }
    t0 = now_ms(); for (i = 0; i < R2; i++) copy16(wc, wc + (SZ >> 1), SZ >> 1); t1 = now_ms();
    double w16 = (t1 - t0) / R2;
    printf("devmem O_SYNC copy16 1MB: %7.3f ms (%6.1f MB/s) per16B=%5.1f cyc  vs UIO %.2fx  vs cached %.2fx\n", w16, SZ / w16 / 1e3, w16 * 667e6 / (SZ / 32) / 1e3, u16 / (w16 * 2), cached_ms / w16);
    t0 = now_ms(); for (i = 0; i < R2; i++) { uint8x16_t acc = vdupq_n_u8(0); for (size_t j = 0; j < SZ; j += 16) acc = veorq_u8(acc, vld1q_u8(wc + j)); vst1q_u8((uint8_t *)sink16, acc); } t1 = now_ms();
    double wr = (t1 - t0) / R2;
    t0 = now_ms(); for (i = 0; i < R2; i++) { uint8x16_t z = vdupq_n_u8(0); for (size_t j = 0; j < SZ; j += 16) vst1q_u8(wc + (SZ >> 1) + j, z); } t1 = now_ms();
    double ww = (t1 - t0) / R2;
    printf("devmem O_SYNC read-only 2MB: %7.3f ms (%5.1f cyc/16B)   write-only: %7.3f ms (%5.1f cyc/16B)\n", wr, wr * 667e6 / (SZ / 16) / 1e3, ww, ww * 667e6 / (SZ / 16) / 1e3);
    munmap(wc, SZ); close(fm);
    (void)sink; return 0;
}
