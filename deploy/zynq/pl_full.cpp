// 见 pl_full.h。整数数学与 scripts/plq.py / accel/pl_requant.h 同口径。
#include "pl_full.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <chrono>
#ifdef PLFULL_NATIVE_MOCK
#include <malloc.h>  // 原生测试：无 POSIX mmap，arena 用 malloc 顶替
unsigned int plfull_crc32(const unsigned char* p, size_t n);  // 实现在 test_pl_full_native.cpp
// 原生测试注入的逐算子 dump 参数（main 里赋值）
int plfull_dump_after_op = -1;
const char* plfull_dump_path = "";
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <time.h>

#define CTRL_PA 0x43C00000
#define ARENA_PA 0x3F000000u   // UIO4 reserved-memory 物理基址（ir-yolo-edge-pl.dts reg）
#define ARENA_SZ 0x1000000

static double now_ms() {
    // steady_clock 与 CLOCK_MONOTONIC 同语义，两端通用
    auto t = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration<double, std::milli>(t).count();
}

static bool read_file(const char* path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    out.resize(n);
    bool ok = fread(out.data(), 1, n, f) == (size_t)n;
    fclose(f);
    return ok;
}

template <class T> static T rd(const uint8_t*& p) {
    T v; memcpy(&v, p, sizeof(T)); p += sizeof(T); return v;
}

bool PlFull::init(const char* blob_path, const char* ops_path) {
    std::vector<uint8_t> blob, opsf;
    if (!read_file(blob_path, blob)) { err = "blob read fail"; return false; }
    if (!read_file(ops_path, opsf)) { err = "ops read fail"; return false; }
#ifdef PLFULL_NATIVE_MOCK
    // 原生测试：arena 用 malloc 顶替 /dev/mem+UIO 映射，ctrl 不需要
    fd_mem = fd_uio = -2;  // 标记 mock 模式，close() 据此跳过 munmap
    arena = (uint8_t*)malloc(ARENA_SZ);
    ctrl = nullptr;
    if (!arena) { err = "mock arena malloc fail"; return false; }
#else
    fd_mem = open("/dev/mem", O_RDWR | O_SYNC);
    fd_uio = open("/dev/uio4", O_RDWR | O_SYNC);
    if (fd_mem < 0 || fd_uio < 0) { err = "open dev fail (需 --pl 设备树引导)"; return false; }
    ctrl = (volatile uint32_t*)mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd_mem, CTRL_PA);
    arena = (uint8_t*)mmap(0, ARENA_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd_uio, 0);
    if (ctrl == MAP_FAILED || arena == MAP_FAILED) { err = "mmap fail"; return false; }
#endif
    if (blob.size() > ARENA_SZ) { err = "blob 超出 arena"; return false; }
    memcpy(arena, blob.data(), blob.size());

    const uint8_t* p = opsf.data();
    int hdr[7]; memcpy(hdr, p, 28); p += 28;
    act_base = (uint32_t)hdr[1];
    param_blob_off = (uint32_t)hdr[3];
    int nten = hdr[4], nop = hdr[5], nconv = hdr[6];
    lanes = rd<int>(p);
    heads.resize(6);
    for (int i = 0; i < 6; i++) heads[i] = rd<int>(p);
    input_tid = rd<int>(p);
    tens.resize(nten);
    for (int i = 0; i < nten; i++) {
        PlTensor& t = tens[i];
        t.addr = rd<uint32_t>(p); t.c = rd<int>(p); t.h = rd<int>(p); t.w = rd<int>(p);
        t.rs = rd<int>(p); t.pstride = rd<int>(p); t.scale = rd<float>(p); t.zp = rd<int>(p);
        rd<uint32_t>(p);
    }
    int nlen = rd<int>(p); p += nlen;
    int nop2 = rd<int>(p);
    if (nop2 != nop) { err = "ops 计数不符"; return false; }
    ops.resize(nop);
    for (int i = 0; i < nop; i++) {
        int len = rd<int>(p);
        ops[i].assign(p, p + len); p += len;
    }
    convs.resize(nconv);
    for (int i = 0; i < nconv; i++) {
        PlConv& c = convs[i];
        c.in_tid = rd<int>(p); c.out_tid = rd<int>(p); c.w_off = rd<int>(p); c.param_off = rd<int>(p);
        c.cin = rd<int>(p); c.cout = rd<int>(p); c.hin = rd<int>(p); c.win = rd<int>(p);
        c.hout = rd<int>(p); c.wout = rd<int>(p); c.k = rd<int>(p); c.stride = rd<int>(p);
        c.pad = rd<int>(p); c.oc_tiles = rd<int>(p); c.has_silu = rd<int>(p);
        c.z_in = rd<int>(p); c.z_mid = rd<int>(p); c.z_out = rd<int>(p);
        c.acc_mode = rd<int>(p); c.src_ch_off = rd<int>(p); c.acc_off = rd<int>(p);
    }
    return true;
}

void PlFull::conv(const PlConv& p) {
#ifdef PLFULL_NATIVE_MOCK
    plfull_mock_conv(*this, p);
    conv_calls++;
    return;
#endif
    // m_axi 指针寄存器 = 绝对物理地址（S4 驱动 engine_driver.c L56-59 写 BUF_PA+offset 可证）。
    // arena 经 /dev/uio4 映射在 0x3F000000；w_off/param_off 保持相对 wp 指针的语义（引擎内部
    // 用 wp[w_off/32+...] 索引），所以只需给四个指针加 ARENA_PA 基址。
    uint32_t in_a = ARENA_PA + act_base + (uint32_t)tens[p.in_tid].addr
                  + (uint32_t)p.src_ch_off * (uint32_t)tens[p.in_tid].pstride;
    uint32_t out_a = ARENA_PA + act_base + (uint32_t)tens[p.out_tid].addr;
    ctrl[0x10 / 4] = in_a;  ctrl[0x14 / 4] = 0;
    ctrl[0x1c / 4] = ARENA_PA; ctrl[0x20 / 4] = 0;   // wp = blob 基址（物理）
    ctrl[0x28 / 4] = out_a; ctrl[0x2c / 4] = 0;
    ctrl[0x34 / 4] = ARENA_PA + act_base + (uint32_t)p.acc_off; ctrl[0x38 / 4] = 0;   // acc_buf
    /* 映射同 conv_engine_ctrl_s_axi.v：标量 8 字节一对，见 engine_driver.c 注释 */
    ctrl[0x40 / 4] = (uint32_t)p.acc_mode;
    ctrl[0x48 / 4] = p.cin;      ctrl[0x50 / 4] = p.cout;
    ctrl[0x58 / 4] = p.hin;      ctrl[0x60 / 4] = p.win;
    ctrl[0x68 / 4] = p.hout;     ctrl[0x70 / 4] = p.wout;
    ctrl[0x78 / 4] = p.k;        ctrl[0x80 / 4] = p.stride;
    ctrl[0x88 / 4] = p.pad;      ctrl[0x90 / 4] = p.oc_tiles;
    ctrl[0x98 / 4] = p.has_silu; ctrl[0xa0 / 4] = p.z_in;
    ctrl[0xa8 / 4] = p.z_mid;    ctrl[0xb0 / 4] = p.z_out;
    ctrl[0xb8 / 4] = (uint32_t)p.w_off;
    ctrl[0xc0 / 4] = param_blob_off + (uint32_t)p.param_off;
    ctrl[0] = 1;
    while (!(ctrl[0] & 2)) {}
    conv_calls++;
}

void PlFull::glue(const uint8_t* op) {
    const uint8_t* p = op;
    int kind = rd<int>(p);
    if (kind == 1) {           // add：反量化相加再量化（与模拟器同口径，rintf 半偶）
        int a = rd<int>(p), b = rd<int>(p), o = rd<int>(p);
        float sa = rd<float>(p); int za = (int)rd<float>(p);
        float sb = rd<float>(p); int zb = (int)rd<float>(p);
        float so = rd<float>(p); int zo = (int)rd<float>(p);
        const PlTensor& A = tens[a]; const PlTensor& B = tens[b]; const PlTensor& O = tens[o];
        const uint8_t* pa = tp(a); const uint8_t* pb = tp(b); uint8_t* po = tp(o);
        for (int c = 0; c < O.c; c++)
            for (int r = 0; r < O.h; r++)
                for (int q = 0; q < O.w; q++) {
                    int ia = (c * A.h + r) * A.rs + q, ib = (c * B.h + r) * B.rs + q;
                    int io = (c * O.h + r) * O.rs + q;
                    float v = ((int8_t)pa[ia] - za) * sa + ((int8_t)pb[ib] - zb) * sb;
                    int code = (int)rintf(v / so) + zo;
                    po[io] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                }
    } else if (kind == 2) {    // concat：按通道偏移拷贝 + requant
        int o = rd<int>(p), c = rd<int>(p), h = rd<int>(p), w = rd<int>(p);
        int np = rd<int>(p);
        const PlTensor& O = tens[o]; uint8_t* po = tp(o);
        for (int i = 0; i < np; i++) {
            int s = rd<int>(p), sc = rd<int>(p), off = rd<int>(p);
            float ss = rd<float>(p); int sz = rd<int>(p);
            const PlTensor& S = tens[s]; const uint8_t* ps = tp(s);
            for (int ch = 0; ch < sc; ch++)
                for (int r = 0; r < h; r++)
                    for (int q = 0; q < w; q++) {
                        int is = (ch * S.h + r) * S.rs + q;
                        int io = ((off + ch) * h + r) * O.rs + q;
                        float v = ((int8_t)ps[is] - sz) * ss;
                        int code = (int)rintf(v / O.scale) + O.zp;
                        po[io] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                    }
        }
    } else if (kind == 3) {    // maxpool k5 s1 p2，补边用 -128（等价于 fp32 的 -inf）
        int s = rd<int>(p), o = rd<int>(p), c = rd<int>(p), h = rd<int>(p), w = rd<int>(p);
        int k = rd<int>(p), st = rd<int>(p), pd = rd<int>(p);
        const PlTensor& S = tens[s]; const PlTensor& O = tens[o];
        const uint8_t* ps = tp(s); uint8_t* po = tp(o);
        for (int ch = 0; ch < c; ch++)
            for (int r = 0; r < h; r++)
                for (int q = 0; q < w; q++) {
                    int best = -128;
                    for (int ky = 0; ky < k; ky++)
                        for (int kx = 0; kx < k; kx++) {
                            int iy = r * st + ky - pd, ix = q * st + kx - pd;
                            if (iy < 0 || iy >= S.h || ix < 0 || ix >= S.w) continue;
                            int v = (int8_t)ps[(ch * S.h + iy) * S.rs + ix];
                            if (v > best) best = v;
                        }
                    po[(ch * h + r) * O.rs + q] = (uint8_t)best;
                }
    } else if (kind == 4) {    // resize 最近邻 ×2
        int s = rd<int>(p), o = rd<int>(p), c = rd<int>(p), h = rd<int>(p), w = rd<int>(p);
        const PlTensor& S = tens[s]; const PlTensor& O = tens[o];
        const uint8_t* ps = tp(s); uint8_t* po = tp(o);
        for (int ch = 0; ch < c; ch++)
            for (int r = 0; r < h; r++)
                for (int q = 0; q < w; q++)
                    po[(ch * h + r) * O.rs + q] = ps[(ch * S.h + (r >> 1)) * S.rs + (q >> 1)];
    }
}

void PlFull::tail(float* out0) {
    // 6 个检测头 → 2100 锚点（P3 1600 + P4 400 + P5 100），DFL(16 bin) + dist2bbox + sigmoid
    const int strides[3] = {8, 16, 32};
    int anchor = 0;
    for (int s = 0; s < 3; s++) {
        const PlTensor& B = tens[heads[s * 2]];
        const PlTensor& C = tens[heads[s * 2 + 1]];
        const uint8_t* pb = tp(heads[s * 2]);
        const uint8_t* pc = tp(heads[s * 2 + 1]);
        int h = B.h, w = B.w;
        for (int r = 0; r < h; r++)
            for (int q = 0; q < w; q++) {
                int cell = r * w + q;
                float dist[4];
                for (int d = 0; d < 4; d++) {
                    float lg[16], mx = -1e30f;
                    for (int j = 0; j < 16; j++) {
                        int idx = ((d * 16 + j) * h + r) * B.rs + q;
                        lg[j] = ((int8_t)pb[idx] - B.zp) * B.scale;
                        if (lg[j] > mx) mx = lg[j];
                    }
                    float sum = 0.f, acc = 0.f;
                    for (int j = 0; j < 16; j++) { lg[j] = expf(lg[j] - mx); sum += lg[j]; }
                    for (int j = 0; j < 16; j++) acc += lg[j] / sum * (float)j;
                    dist[d] = acc;
                }
                float ax = (float)q + 0.5f, ay = (float)r + 0.5f;
                float x1 = ax - dist[0], y1 = ay - dist[1];
                float x2 = ax + dist[2], y2 = ay + dist[3];
                float st = (float)strides[s];
                out0[0 * 2100 + anchor] = (x1 + x2) * 0.5f * st;
                out0[1 * 2100 + anchor] = (y1 + y2) * 0.5f * st;
                out0[2 * 2100 + anchor] = (x2 - x1) * st;
                out0[3 * 2100 + anchor] = (y2 - y1) * st;
                int ci = (0 * C.h + r) * C.rs + q;
                float cl = ((int8_t)pc[ci] - C.zp) * C.scale;
                out0[4 * 2100 + anchor] = 1.f / (1.f + expf(-cl));
                anchor++;
            }
    }
}

bool PlFull::run(const uint8_t* rgb, float* out0) {
    if (!arena) { err = "not init"; return false; }
    conv_ms = glue_ms = tail_ms = quant_ms = 0; conv_calls = 0;
    double t0 = now_ms();
    const PlTensor& I = tens[input_tid];
    uint8_t* pi = tp(input_tid);
    for (int c = 0; c < 3; c++)
        for (int r = 0; r < I.h; r++)
            for (int q = 0; q < I.w; q++) {
                float v = rgb[(r * I.w + q) * 3 + c] / 255.0f;
                int code = (int)rintf(v / I.scale) + I.zp;
                pi[(c * I.h + r) * I.rs + q] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
            }
    quant_ms = now_ms() - t0;
#ifdef PLFULL_NATIVE_MOCK
    fprintf(stderr, "MOCKOP -1 kind -1 crc %08x\n",
            plfull_crc32(arena + act_base, ARENA_SZ - act_base));
#endif
    for (size_t i = 0; i < ops.size(); i++) {
        const uint8_t* op = ops[i].data();
        int kind = *(const int*)op;
        double a = now_ms();
        if (kind == 0) {
            int ci; memcpy(&ci, op + 4, 4);
            conv(convs[ci]);
            conv_ms += now_ms() - a;
        } else {
            glue(op);
            glue_ms += now_ms() - a;
        }
#ifdef PLFULL_NATIVE_MOCK
        // 逐算子 CRC 对比模拟器，定位首个分叉算子（window = act 区 + 尾部补零到 arena 顶）
        fprintf(stderr, "MOCKOP %zu kind %d crc %08x\n", i, kind,
                plfull_crc32(arena + act_base, ARENA_SZ - act_base));
        if (plfull_dump_after_op >= 0 && (int)i == plfull_dump_after_op && plfull_dump_path[0]) {
            FILE* d = fopen(plfull_dump_path, "wb");
            fwrite(arena + act_base, 1, ARENA_SZ - act_base, d);
            fclose(d);
            fprintf(stderr, "DUMPED_AFTER_OP %d\n", plfull_dump_after_op);
        }
#endif
    }
    double b = now_ms();
    tail(out0);
    tail_ms = now_ms() - b;
    return true;
}

void PlFull::close() {
#ifdef PLFULL_NATIVE_MOCK
    free(arena);
    arena = nullptr;
#else
    if (ctrl && ctrl != MAP_FAILED) munmap((void*)ctrl, 0x10000);
    if (arena && arena != MAP_FAILED) munmap(arena, ARENA_SZ);
    if (fd_mem >= 0) ::close(fd_mem);
    if (fd_uio >= 0) ::close(fd_uio);
#endif
    ctrl = nullptr; arena = nullptr; fd_mem = fd_uio = -1;
}