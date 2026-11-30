// 全量引擎板端逐层对拍（S4）：读 gen_engine_vectors.py 的向量，逐层启动 PL、计时、逐位比对。
// 缓冲走 UIO 非缓存映射（HP 非一致，/dev/mem 是缓存的、msync 无效）；轮询 AP_CTRL bit1（本板中断不送达）。
// s_axilite 每个 m_axi 指针有 DATA0/DATA1/CTRL 三个寄存器，别按两个写。
// v2：向量头 16 整数（h[15]=acc_mode）；acc_mode=1 时 SCRATCH 区存 int32 部分和并比它。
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
#define BUF_SZ  0x1000000
#define IN_OFF    0x000000
#define WP_OFF    0x200000
#define OUT_OFF   0x600000
#define SCR_OFF   0xF00000   // int32 部分和暂存（最大 64 lane x 192 px x 4B = 48KB）

static double now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/root/conv/engine_vectors.bin";
    FILE* f = fopen(path, "rb");
    if (!f) { perror("open vectors"); return 1; }
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    int fdbuf = open("/dev/uio4", O_RDWR | O_SYNC);
    if (fd < 0 || fdbuf < 0) { perror("open dev"); return 1; }
    volatile uint32_t* c = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, CTRL_PA);
    uint8_t* buf = mmap(0, BUF_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fdbuf, 0);
    if (c == MAP_FAILED || buf == MAP_FAILED) { perror("mmap"); return 1; }
    uint32_t n = 0;
    if (fread(&n, 4, 1, f) != 1) { printf("READ_FAIL\n"); return 1; }
    int total_err = 0, total_elems = 0;
    double total_ms = 0.0, total_mac = 0.0;
    printf("LAYER,k,stride,cin,cout,hout,wout,tiles,ms,err,elems\n");
    for (uint32_t i = 0; i < n; i++) {
        int h[16], sz[3];
        if (fread(h, 4, 16, f) != 16 || fread(sz, 4, 3, f) != 3) { printf("TRUNC_HDR %u\n", i); return 1; }
        int cin = h[0], cout = h[1], hin = h[2], win = h[3], hout = h[4], wout = h[5];
        int k = h[6], stride = h[7], pad = h[8], tiles = h[9], silu = h[10];
        int zi = h[11], zm = h[12], zo = h[13], nw_in = h[14], acc_mode = h[15];
        int nw_wp = sz[0], nw_out = sz[1], p_off = sz[2];
        uint8_t* exp = (uint8_t*)malloc(nw_out * 32);
        if (!exp) { printf("OOM\n"); return 1; }
        if (fread(buf + IN_OFF, 32, nw_in, f) != (size_t)nw_in ||
            fread(buf + WP_OFF, 32, nw_wp, f) != (size_t)nw_wp ||
            fread(exp, 32, nw_out, f) != (size_t)nw_out) { printf("TRUNC_DATA %u\n", i); return 1; }
        memset(acc_mode == 1 ? buf + SCR_OFF : buf + OUT_OFF, 0, nw_out * 32);
        msync(buf, BUF_SZ, MS_SYNC);
        c[0x10 / 4] = BUF_PA + IN_OFF;  c[0x14 / 4] = 0;
        c[0x1c / 4] = BUF_PA + WP_OFF;  c[0x20 / 4] = 0;
        c[0x28 / 4] = BUF_PA + OUT_OFF; c[0x2c / 4] = 0;
        c[0x34 / 4] = BUF_PA + SCR_OFF; c[0x38 / 4] = 0;
        /* 寄存器映射按生成的 conv_engine_ctrl_s_axi.v ADDR_*：标量 8 字节一对（DATA+CTRL），
         * acc_mode@0x40, cin@0x48, cout@0x50, hin@0x58, win@0x60, hout@0x68, wout@0x70,
         * k@0x78, stride@0x80, pad@0x88, oc_tiles@0x90, has_silu@0x98, zp_in@0xa0,
         * zp_mid@0xa8, zp_out@0xb0, w_off@0xb8, p_off@0xc0 */
        c[0x40 / 4] = acc_mode;
        c[0x48 / 4] = cin;   c[0x50 / 4] = cout;  c[0x58 / 4] = hin;  c[0x60 / 4] = win;
        c[0x68 / 4] = hout;  c[0x70 / 4] = wout;  c[0x78 / 4] = k;    c[0x80 / 4] = stride;
        c[0x88 / 4] = pad;   c[0x90 / 4] = tiles; c[0x98 / 4] = silu; c[0xa0 / 4] = zi;
        c[0xa8 / 4] = zm;    c[0xb0 / 4] = zo;    c[0xb8 / 4] = 0;    c[0xc0 / 4] = p_off;
        double t0 = now_ms();
        c[0] = 1;
        while (!(c[0] & 2)) {}
        double t1 = now_ms();
        msync(buf, BUF_SZ, MS_SYNC | MS_INVALIDATE);
        int err = 0, elems;
        uint8_t* got = acc_mode == 1 ? buf + SCR_OFF : buf + OUT_OFF;
        if (acc_mode == 1) {
            for (int b = 0; b < nw_out * 32; b++)
                if (got[b] != exp[b]) err++;
            elems = nw_out * 8;
        } else {
            int rs = (wout + 31) & ~31;
            for (int oc = 0; oc < cout; oc++)
                for (int r = 0; r < hout; r++)
                    for (int q = 0; q < wout; q++) {
                        int idx = (oc * hout + r) * rs + q;
                        if (got[idx] != exp[idx]) err++;
                    }
            elems = cout * hout * wout;
        }
        int mac = (double)elems * cin * k * k;
        total_err += err; total_elems += elems; total_ms += t1 - t0; total_mac += mac;
        printf("%u,%d,%d,%d,%d,%d,%d,%d,%.3f,%d,%d\n",
               i, k, stride, cin, cout, hout, wout, tiles, t1 - t0, err, elems);
        free(exp);
    }
    fclose(f);
    printf("ENGINE_BOARD_ERR=%d / %d layers=%u\n", total_err, total_elems, n);
    printf("ENGINE_BOARD_TOTAL_MS=%.3f GMACPS=%.3f\n", total_ms, total_mac / (total_ms / 1000.0) / 1e9);
    printf(total_err ? "ENGINE_BOARD_FAIL\n" : "ENGINE_BOARD_PASS\n");
    munmap((void*)c, 0x10000); munmap(buf, BUF_SZ); close(fd); close(fdbuf);
    return total_err ? 1 : 0;
}
