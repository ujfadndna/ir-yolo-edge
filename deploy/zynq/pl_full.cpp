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
// C6（12-02）：arena 映射三态，环境变量 PLFULL_ARENA 选：
//   uio   = /dev/uio4 非缓存（旧行为；Device 内存，读写均 ~72-87 周期/16B，不可合并）
//   wc    = /dev/mem+O_SYNC → ARM32 pgprot_writecombine（非缓存、无需维护；写合并 87→46 周期/16B）【默认】
//   cache = /dev/mem 不带 O_SYNC → 可缓存 WB（561 MB/s，但 HP 非一致：须在引擎交接点做 clean/invalidate）
// 维护只在 conv() 的引擎交接处：启动前 clean 输入（ARM→PL）并丢弃输出范围陈旧脏行；结束后 invalidate 输出（PL→ARM）。
// acc_buf 只被引擎读写，但为防陈旧脏行被逐出覆盖引擎写入，acc_mode≠0 时启动前也 clean 一次。
static int s_fd_nc = -1;            // cache 模式的 /dev/mem fd（无 O_SYNC）
static bool s_arena_cache = false;  // 当前是否可缓存映射
#define PLF_CM(p, n) do { if (s_arena_cache && (n) > 0) __builtin___clear_cache((char*)(p), (char*)(p) + (n)); } while (0)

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

// C6（12-02）：v/so 的逐 lane VDIV.F32（A9 非流水，实测 21 周期/lane）是胶水的算力瓶颈——板测
// cache 模式证明胶水与访存无关（glue 210.0ms 在 uio/wc/cache 三种映射下纹丝不动）。
// 用 Dekker 拆分倒数替代除法：inv = 1/(double)so 拆成 hi+lo 两个 float，v/so ≈ v*hi + v*lo
//（2 VMUL + 1 VMLA，相对误差 ~2^-46）——比 float32 正确舍入的商更接近模拟器的 float64，
// rint 结果在 2^-46 相对误差内不可能翻转，故无 ±1 码漂移（原 L60 禁止的是单精度倒数乘）。
// 标量件不依赖 NEON，放在公共区：x86 mock 的 scalar #else 分支同样走 Dekker 倒数
//（原先定义在 NEON 块内 → 原生回归编不过；板端不定义 PLFULL_NATIVE_MOCK 故板上从未暴露）。
struct PlfInv { float hi, lo; };
static inline PlfInv plf_inv(float so) {
    double inv = 1.0 / (double)so;              // VFP 双精度除法，每算子一次
    PlfInv r; r.hi = (float)inv; r.lo = (float)(inv - (double)r.hi); return r;
}
static inline float plf_div1(float v, PlfInv inv) { return v * inv.hi + v * inv.lo; }

#if defined(__ARM_NEON__) || defined(__ARM_NEON)
// ===== 板端 NEON 路径（x86 mock 不编译此块；各算子 scalar 分支逐字保留在 #else）=====
// ARMv7（Cortex-A9）NEON 无 VRINTN（ARMv8 起才有）、无向量 FDIV、无向量 VCVTR：
//  - 半偶舍入用 VFP 标量 VCVTR.S32.F32（按 FPSCR.RMode 舍入；Linux 用户态恒 0 =
//    round-half-even），与标量 (int)rintf(x) 逐位等价（溢出同为饱和，同族指令）。
//  - v/so 保持除法：本工具链 arm_neon.h 无 vdivq_f32，用 GNU C 向量除法 v0/d，GCC
//    展开为逐 lane 标量 VDIV.F32（IEEE 正确舍入，与标量逐位一致）；禁止 (1/so) 倒数乘。
#include <arm_neon.h>

static inline int32x4_t plf_rint_s32(float32x4_t v) {
    float f[4]; int o[4];
    vst1q_f32(f, v);
    // 每条 asm 只含一条指令：读入与写出由同一指令完成（允许原地 s,s），
    // 避免多指令 asm 无 "&" 早利标记时输出寄存器与未读输入寄存器重叠的错位。
    __asm__ ("vcvtr.s32.f32 %0, %1" : "=t"(o[0]) : "t"(f[0]));
    __asm__ ("vcvtr.s32.f32 %0, %1" : "=t"(o[1]) : "t"(f[1]));
    __asm__ ("vcvtr.s32.f32 %0, %1" : "=t"(o[2]) : "t"(f[2]));
    __asm__ ("vcvtr.s32.f32 %0, %1" : "=t"(o[3]) : "t"(f[3]));
    return vld1q_s32(o);
}

// int8 行内 8 元素 → 两个 f32x4：vld1_s8 → vmovl×2 符号扩展到 s32；先在 s32 域减 zp
//（精确整数减法，同标量 (int8)x - zp），精确转 f32（|v|≤383 << 2^24），再乘 scale
//（顺序与标量一致：先减后乘，不重结合）
static inline float32x4x2_t plf_deq_i8(const int8_t* p, int z, float s) {
    int16x8_t w16 = vmovl_s8(vld1_s8(p));
    float32x4_t sc = vdupq_n_f32(s);
    float32x4x2_t r;
    r.val[0] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_low_s16(w16)), vdupq_n_s32(z))), sc);
    r.val[1] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_high_s16(w16)), vdupq_n_s32(z))), sc);
    return r;
}

// u8 行内 8 元素 → 两个 f32x4（精确转换）
static inline float32x4x2_t plf_u8_f32(uint8x8_t u) {
    uint16x8_t w16 = vmovl_u8(u);
    float32x4x2_t r;
    r.val[0] = vcvtq_f32_u32(vmovl_u16(vget_low_u16(w16)));
    r.val[1] = vcvtq_f32_u32(vmovl_u16(vget_high_u16(w16)));
    return r;
}

// Dekker 倒数的向量版（标量件 PlfInv/plf_inv/plf_div1 在文件顶部公共区）
static inline float32x4_t plf_div(float32x4_t v, PlfInv inv) {
    return vmlaq_f32(vmulq_f32(v, vdupq_n_f32(inv.hi)), v, vdupq_n_f32(inv.lo));
}

#if defined(__ARM_NEON__) || defined(__ARM_NEON)
// M1：NEON 向量 exp。exp(x) = 2^(x·log2e) = 2^n · 2^r，n = round(x·log2e)（vcvtq_s32_f32 半偶），
// r = x·log2e − n ∈ [−0.5,0.5]；2^r 用 6 阶泰勒（ln2^k/k!，相对误差 ~1e-7）；2^n 用阶码位构造，
// n ≤ −127 时阶码 ≤ 0 → 结果 0（下溢）。用于 DFL softmax（非逐位门，out0 门 1e-3）。
static inline float32x4_t plf_exp_q(float32x4_t x) {
    const float32x4_t LOG2E = vdupq_n_f32(1.4426950408889634f), ONE = vdupq_n_f32(1.f);
    float32x4_t t = vmulq_f32(x, LOG2E);
    int32x4_t n = vcvtq_s32_f32(t);
    float32x4_t r = vmlsq_f32(t, vcvtq_f32_s32(n), ONE);
    const float32x4_t c1 = vdupq_n_f32(0.6931471805599453094f), c2 = vdupq_n_f32(0.2402265069591007111f);
    const float32x4_t c3 = vdupq_n_f32(0.0555041086648215795f), c4 = vdupq_n_f32(0.0096181291076284767f);
    const float32x4_t c5 = vdupq_n_f32(0.0013333558146428443f), c6 = vdupq_n_f32(0.0001540353039338161f);
    float32x4_t p = c6;                       // Horner 自最高阶：p = c6; p = c_{k-1} + r·p; … ; p = 1 + r·p
    p = vmlaq_f32(c5, r, p); p = vmlaq_f32(c4, r, p); p = vmlaq_f32(c3, r, p);
    p = vmlaq_f32(c2, r, p); p = vmlaq_f32(c1, r, p); p = vmlaq_f32(ONE, r, p);
    int32x4_t e = vshlq_n_s32(vmaxq_s32(vaddq_s32(n, vdupq_n_s32(127)), vdupq_n_s32(0)), 23);
    return vmulq_f32(p, vreinterpretq_f32_s32(e));
}
#endif

// code = (int)rintf(v / so) + zo → clamp[-128,127] → (uint8_t) 截断：
// (uint8_t)code 的字节 = code 的低 8 位位型（负数 wrap 到 [128,255]，非负不变），
// 不是统一 +128 偏移！所以正确链 = vmax/vmin clamp → 精确窄化到 s8 → 位型重解释 u8；
// 不在 clamp 前用 vqmovun 直接饱和（[-255,-129] 会错成 0 而不是 wrap 到 [1,127]）。
static inline uint8x8_t plf_quant8(float32x4_t v0, float32x4_t v1, PlfInv inv, int zo) {
    int32x4_t c0 = vaddq_s32(plf_rint_s32(plf_div(v0, inv)), vdupq_n_s32(zo));
    int32x4_t c1 = vaddq_s32(plf_rint_s32(plf_div(v1, inv)), vdupq_n_s32(zo));
    const int32x4_t lo = vdupq_n_s32(-128), hi = vdupq_n_s32(127);
    c0 = vminq_s32(vmaxq_s32(c0, lo), hi);
    c1 = vminq_s32(vmaxq_s32(c1, lo), hi);
    return vreinterpret_u8_s8(vqmovn_s16(vcombine_s16(vqmovn_s32(c0), vqmovn_s32(c1))));
}

// ===== 16 元素版本（arena 经 /dev/uio4 映射为非 cacheable，16B 单次 VLD1/VST1 可把
// 事务数减半；语义与 8 元素版逐位一致，只是宽度不同）=====
static inline void plf_deq_i8x16(const int8_t* p, int z, float s, float32x4_t out[4]) {
    int8x16_t b8 = vld1q_s8(p);
    int16x8_t w0 = vmovl_s8(vget_low_s8(b8));
    int16x8_t w1 = vmovl_s8(vget_high_s8(b8));
    float32x4_t sc = vdupq_n_f32(s);
    int32x4_t zz = vdupq_n_s32(z);
    out[0] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_low_s16(w0)), zz)), sc);
    out[1] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_high_s16(w0)), zz)), sc);
    out[2] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_low_s16(w1)), zz)), sc);
    out[3] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_high_s16(w1)), zz)), sc);
}

static inline void plf_u8_f32x16(uint8x16_t u, float32x4_t out[4]) {
    uint16x8_t w0 = vmovl_u8(vget_low_u8(u));
    uint16x8_t w1 = vmovl_u8(vget_high_u8(u));
    out[0] = vcvtq_f32_u32(vmovl_u16(vget_low_u16(w0)));
    out[1] = vcvtq_f32_u32(vmovl_u16(vget_high_u16(w0)));
    out[2] = vcvtq_f32_u32(vmovl_u16(vget_low_u16(w1)));
    out[3] = vcvtq_f32_u32(vmovl_u16(vget_high_u16(w1)));
}

static inline uint8x16_t plf_quant8x16(const float32x4_t v[4], PlfInv inv, int zo) {
    int32x4_t zz = vdupq_n_s32(zo);
    const int32x4_t lo = vdupq_n_s32(-128), hi = vdupq_n_s32(127);
    int32x4_t c[4];
    for (int i = 0; i < 4; i++) {
        c[i] = vaddq_s32(plf_rint_s32(plf_div(v[i], inv)), zz);
        c[i] = vminq_s32(vmaxq_s32(c[i], lo), hi);
    }
    int8x8_t n01 = vqmovn_s16(vcombine_s16(vqmovn_s32(c[0]), vqmovn_s32(c[1])));
    int8x8_t n23 = vqmovn_s16(vcombine_s16(vqmovn_s32(c[2]), vqmovn_s32(c[3])));
    return vreinterpretq_u8_s8(vcombine_s8(n01, n23));
}
#endif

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
    // C6（12-02）：按 PLFULL_ARENA 选映射；任一失败回退到下一档，最终回退 UIO（行为与旧版一致）
    const char* amode = getenv("PLFULL_ARENA");
    arena = (uint8_t*)MAP_FAILED;
    if (amode && !strcmp(amode, "cache")) {
        s_fd_nc = open("/dev/mem", O_RDWR);   // 无 O_SYNC：pfn_valid 为真时 ARM32 给可缓存 WB
        if (s_fd_nc >= 0) {
            arena = (uint8_t*)mmap(0, ARENA_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd_nc, ARENA_PA);
            if (arena != MAP_FAILED) s_arena_cache = true; else { ::close(s_fd_nc); s_fd_nc = -1; }
        }
    } else if (!amode || strcmp(amode, "uio")) {   // 默认 wc
        arena = (uint8_t*)mmap(0, ARENA_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd_mem, ARENA_PA);
    }
    if (arena == MAP_FAILED) arena = (uint8_t*)mmap(0, ARENA_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd_uio, 0);
    if (ctrl == MAP_FAILED || arena == MAP_FAILED) { err = "mmap fail"; return false; }
    fprintf(stderr, "ARENA_MODE=%s\n", s_arena_cache ? "cache" : (amode && !strcmp(amode, "uio") ? "uio" : "wc"));
#endif
    if (blob.size() > ARENA_SZ) { err = "blob 超出 arena"; return false; }
    memcpy(arena, blob.data(), blob.size());
    PLF_CM(arena, blob.size());   // cache 模式：权重/参数/LUT 落 DDR，引擎经 HP 直读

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
    // C6 cache 模式的引擎交接维护（HP 非一致）：clean 输入（ARM 刚写的激活）→ PL 读 DDR；
    // 输出/acc 范围先清陈旧脏行（防其后续被逐出覆盖 PL 写入）；PL 写完后 invalidate 输出 → ARM 重读 DDR。
    if (s_arena_cache) {
        const uint8_t* in_p = arena + act_base + tens[p.in_tid].addr + (size_t)p.src_ch_off * tens[p.in_tid].pstride;
        PLF_CM(in_p, (size_t)p.cin * tens[p.in_tid].pstride);
        const uint8_t* out_p = arena + act_base + tens[p.out_tid].addr;
        PLF_CM(out_p, (size_t)tens[p.out_tid].c * tens[p.out_tid].pstride);
        if (p.acc_mode) PLF_CM(arena + act_base + p.acc_off, (size_t)p.oc_tiles * p.hout * p.wout * 256);
    }
    ctrl[0] = 1;
    while (!(ctrl[0] & 2)) {}
    if (s_arena_cache) {
        const uint8_t* out_p = arena + act_base + tens[p.out_tid].addr;
        PLF_CM(out_p, (size_t)tens[p.out_tid].c * tens[p.out_tid].pstride);
    }
    conv_calls++;
}

// M4c：add 上 PL（引擎 mode=1）。a 走 gmem0（in 基址）、b 走 gmem1（wp 基址）、out 走 gmem2。
// 寄存器映射（HLS 按声明序 8 字节一对）：mode 0xc8、nwords 0xd0、za 0xd8、zb 0xe0、Ma 0xe8、Mb 0xf0、ls 0xf8、zo 0x100。
void PlFull::pl_add_engine(const PlTensor& A, const PlTensor& B, const PlTensor& O,
                           int za, int zb, int zo, int ma, int mb, int ls) {
#ifdef PLFULL_NATIVE_MOCK
    (void)A; (void)B; (void)O; (void)za; (void)zb; (void)zo; (void)ma; (void)mb; (void)ls;
    fprintf(stderr, "pl_add_engine: native mock has no PL\n"); return;
#else
    const uint32_t a_a = ARENA_PA + act_base + A.addr, b_a = ARENA_PA + act_base + B.addr, o_a = ARENA_PA + act_base + O.addr;
    const int nwords = (int)((size_t)O.c * O.h * O.rs / 32);
    ctrl[0x10 / 4] = a_a; ctrl[0x14 / 4] = 0;     // in 基址 = a
    ctrl[0x1c / 4] = b_a; ctrl[0x20 / 4] = 0;     // wp 基址 = b
    ctrl[0x28 / 4] = o_a; ctrl[0x2c / 4] = 0;     // out 基址
    ctrl[0xc8 / 4] = 1;                            // mode = add
    ctrl[0xd0 / 4] = (uint32_t)nwords;
    ctrl[0xd8 / 4] = (uint32_t)za; ctrl[0xe0 / 4] = (uint32_t)zb;
    ctrl[0xe8 / 4] = (uint32_t)ma; ctrl[0xf0 / 4] = (uint32_t)mb; ctrl[0xf8 / 4] = (uint32_t)ls;
    ctrl[0x100 / 4] = (uint32_t)zo;
    if (s_arena_cache) {   // a/b 由 PL/ARM 写入后在 DDR（非缓存路径无需维护）；cache 模式下 clean a/b、invalidate out
        const uint8_t* pa = arena + act_base + A.addr; PLF_CM(pa, (size_t)A.c * A.pstride);
        const uint8_t* pb = arena + act_base + B.addr; PLF_CM(pb, (size_t)B.c * B.pstride);
    }
    ctrl[0] = 1;
    while (!(ctrl[0] & 2)) {}
    ctrl[0xc8 / 4] = 0;                            // 回 conv 模式
    if (s_arena_cache) { const uint8_t* po = arena + act_base + O.addr; PLF_CM(po, (size_t)O.c * O.pstride); }
#endif
}

void PlFull::glue(const uint8_t* op) {
    const uint8_t* p = op;
    int kind = rd<int>(p);
    if (kind == 1) {           // add：反量化相加再量化（与模拟器同口径，rintf 半偶）
        int a = rd<int>(p), b = rd<int>(p), o = rd<int>(p);
        float sa = rd<float>(p); int za = (int)rd<float>(p);
        float sb = rd<float>(p); int zb = (int)rd<float>(p);
        float so = rd<float>(p); int zo = (int)rd<float>(p);
        const int eng = rd<int>(p), ma = rd<int>(p), mb = rd<int>(p), ls = rd<int>(p);   // M4c
        const PlTensor& A = tens[a]; const PlTensor& B = tens[b]; const PlTensor& O = tens[o];
#ifndef PLFULL_NATIVE_MOCK
        // x86 mock 没有 PL：engine=1 的 add 必须落回下面的软件加法，否则原生回归里 6 次加法被静默跳过
        if (eng) { pl_add_engine(A, B, O, (int)A.zp, (int)B.zp, zo, ma, mb, ls); return; }
#endif
        const PlfInv inv = plf_inv(so);
        const uint8_t* pa = tp(a); const uint8_t* pb = tp(b); uint8_t* po = tp(o);
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
        for (int c = 0; c < O.c; c++)
            for (int r = 0; r < O.h; r++) {
                const int8_t* ra = (const int8_t*)pa + (c * A.h + r) * A.rs;
                const int8_t* rb = (const int8_t*)pb + (c * B.h + r) * B.rs;
                uint8_t* ro = po + (c * O.h + r) * O.rs;
                int q = 0;
                for (; q + 16 <= O.w; q += 16) {
                    float32x4_t va[4], vb[4], s[4];
                    plf_deq_i8x16(ra + q, za, sa, va);
                    plf_deq_i8x16(rb + q, zb, sb, vb);
                    for (int i = 0; i < 4; i++) s[i] = vaddq_f32(va[i], vb[i]);
                    vst1q_u8(ro + q, plf_quant8x16(s, inv, zo));
                }
                for (; q + 8 <= O.w; q += 8) {
                    float32x4x2_t va = plf_deq_i8(ra + q, za, sa);
                    float32x4x2_t vb = plf_deq_i8(rb + q, zb, sb);
                    vst1_u8(ro + q, plf_quant8(vaddq_f32(va.val[0], vb.val[0]),
                                               vaddq_f32(va.val[1], vb.val[1]), inv, zo));
                }
                for (; q < O.w; q++) {
                    float v = ((int8_t)ra[q] - za) * sa + ((int8_t)rb[q] - zb) * sb;
                    int code = (int)rintf(plf_div1(v, inv)) + zo;
                    ro[q] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                }
            }
#else
        for (int c = 0; c < O.c; c++)
            for (int r = 0; r < O.h; r++)
                for (int q = 0; q < O.w; q++) {
                    int ia = (c * A.h + r) * A.rs + q, ib = (c * B.h + r) * B.rs + q;
                    int io = (c * O.h + r) * O.rs + q;
                    float v = ((int8_t)pa[ia] - za) * sa + ((int8_t)pb[ib] - zb) * sb;
                    int code = (int)rintf(plf_div1(v, inv)) + zo;
                    po[io] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                }
#endif
    } else if (kind == 2) {    // concat：按通道偏移拷贝 + requant
        int o = rd<int>(p), c = rd<int>(p), h = rd<int>(p), w = rd<int>(p);
        int np = rd<int>(p);
        const PlTensor& O = tens[o]; uint8_t* po = tp(o);
        const PlfInv inv = plf_inv(O.scale);
        for (int i = 0; i < np; i++) {
            int s = rd<int>(p), sc = rd<int>(p), off = rd<int>(p);
            float ss = rd<float>(p); int sz = rd<int>(p);
            const PlTensor& S = tens[s]; const uint8_t* ps = tp(s);
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
            for (int ch = 0; ch < sc; ch++)
                for (int r = 0; r < h; r++) {
                    const int8_t* sr = (const int8_t*)ps + (ch * S.h + r) * S.rs;
                    uint8_t* orow = po + ((off + ch) * h + r) * O.rs;
                    int q = 0;
                    for (; q + 16 <= w; q += 16) {
                        float32x4_t v[4];
                        plf_deq_i8x16(sr + q, sz, ss, v);
                        vst1q_u8(orow + q, plf_quant8x16(v, inv, O.zp));
                    }
                    for (; q + 8 <= w; q += 8) {
                        float32x4x2_t v = plf_deq_i8(sr + q, sz, ss);
                        vst1_u8(orow + q, plf_quant8(v.val[0], v.val[1], inv, O.zp));
                    }
                    for (; q < w; q++) {
                        float v = ((int8_t)sr[q] - sz) * ss;
                        int code = (int)rintf(plf_div1(v, inv)) + O.zp;
                        orow[q] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                    }
                }
#else
            for (int ch = 0; ch < sc; ch++)
                for (int r = 0; r < h; r++)
                    for (int q = 0; q < w; q++) {
                        int is = (ch * S.h + r) * S.rs + q;
                        int io = ((off + ch) * h + r) * O.rs + q;
                        float v = ((int8_t)ps[is] - sz) * ss;
                        int code = (int)rintf(plf_div1(v, inv)) + O.zp;
                        po[io] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                    }
#endif
        }
    } else if (kind == 3) {    // maxpool k5 s1 p2，补边用 -128（等价于 fp32 的 -inf）
        int s = rd<int>(p), o = rd<int>(p), c = rd<int>(p), h = rd<int>(p), w = rd<int>(p);
        int k = rd<int>(p), st = rd<int>(p), pd = rd<int>(p);
        const PlTensor& S = tens[s]; const PlTensor& O = tens[o];
        const uint8_t* ps = tp(s); uint8_t* po = tp(o);
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
        if (st == 1 && k == 2 * pd + 1 && k <= 5) {
            // 12-02 板上逐算子仪器（PLFULL_OPTIME）：maxpool 9.4ms/个，占剩余胶水 54%。瓶颈是直接在非缓存 arena
            // 上做 5 行跨步 vld1q（每次 16B ~71 拍，强序无法重叠）。先把整张输入平面拷进缓存内存（≤1 MB），
            // NEON 在缓存上算，输出仍直写 arena——读值相同 → 写集与逐位结果不变。
            static uint8_t stage[1 << 20];
            const size_t sbytes = (size_t)c * S.h * S.rs;
            if (sbytes <= sizeof(stage)) { memcpy(stage, ps, sbytes); ps = stage; }
            // 全向量化（含边界行/列）：每 chunk 16 个输出，(ky,kx) 平移向量用 vld1q×2 +
            // vextq 组装；窗口位置越界的 lane（标量版是 continue 跳过）按补边 -128 语义
            // vbslq 屏蔽成 -128 后再 vmaxq_s8——max 不变、逐位一致；中心元 (ky=kx=pd)
            // 恒在界内，-128 不会伪造更大值。越界行整行取 -128（同 continue）。
            // guard 保证 lo/hi 载入与 16B store 都落在本行 stride 内（qv>=pd 使
            // row+qv-pd 不越过 channel 行首，无越前读）。
            // 行 padding 不写——与标量行为一致，未来算子勿读 padding：store 前
            // overhang lane（qv+j>=w）用目的行原值回填，NEON 写集与标量逐字节一致。
            const int8x16_t NEG = vdupq_n_s8(-128);
            for (int ch = 0; ch < c; ch++) {
                const int8_t* base = (const int8_t*)ps + ch * S.h * S.rs;
                uint8_t* orow0 = po + ch * h * O.rs;
                for (int r = 0; r < h; r++) {
                    int qv = 0;
                    for (; qv < w && qv < pd; qv++) {  // 头部 [0,pd) 走 scalar：chunk 需 qv>=pd
                        int best = -128;
                        for (int ky = 0; ky < k; ky++)
                            for (int kx = 0; kx < k; kx++) {
                                int iy = r * st + ky - pd, ix = qv * st + kx - pd;
                                if (iy < 0 || iy >= S.h || ix < 0 || ix >= S.w) continue;
                                int v = (int8_t)base[iy * S.rs + ix];
                                if (v > best) best = v;
                            }
                        orow0[r * O.rs + qv] = (uint8_t)best;
                    }
                    while (qv < w && qv + 16 <= O.rs && qv + 16 + 15 - pd < S.rs) {
                        uint8_t mb[5][16];
                        uint8x16_t msk[5];
                        for (int kx = 0; kx < k; kx++) {
                            for (int j = 0; j < 16; j++) {
                                int pos = qv - pd + kx + j;
                                mb[kx][j] = (pos < 0 || pos >= S.w) ? 0xff : 0;
                            }
                            msk[kx] = vld1q_u8(mb[kx]);
                        }
                        int8x16_t acc = NEG;
                        for (int ky = 0; ky < k; ky++) {
                            int iy = r + ky - pd;
                            if (iy < 0 || iy >= S.h) continue;  // 整行越界：保持 -128，等价 continue
                            const int8_t* row = base + iy * S.rs;
                            int8x16_t vlo = vld1q_s8(row + qv - pd);
                            int8x16_t vhi = vld1q_s8(row + qv - pd + 16);
                            for (int kx = 0; kx < k; kx++) {
                                // VEXT 的立即数必须是编译期常量：k<=5（guard 已保证），
                                // 按 case 展开常量移位
                                int8x16_t wv;
                                switch (kx) {
                                    case 0: wv = vextq_s8(vlo, vhi, 0); break;
                                    case 1: wv = vextq_s8(vlo, vhi, 1); break;
                                    case 2: wv = vextq_s8(vlo, vhi, 2); break;
                                    case 3: wv = vextq_s8(vlo, vhi, 3); break;
                                    default: wv = vextq_s8(vlo, vhi, 4); break;
                                }
                                acc = vmaxq_s8(acc, vbslq_s8(msk[kx], NEG, wv));
                            }
                        }
                        // 行 padding 不写——与标量行为一致，未来算子勿读 padding：
                        // overhang lane（qv+j>=w）用目的行原值回填后再整 16B store
                        uint8_t sb[16];
                        for (int j = 0; j < 16; j++) sb[j] = (qv + j < w) ? 0xff : 0;
                        int8x16_t stv = vbslq_s8(vld1q_u8(sb), acc,
                                                 vld1q_s8((int8_t*)orow0 + r * O.rs + qv));
                        vst1q_s8((int8_t*)orow0 + r * O.rs + qv, stv);
                        qv += 16;
                    }
                    for (; qv < w; qv++) {
                        int best = -128;
                        for (int ky = 0; ky < k; ky++)
                            for (int kx = 0; kx < k; kx++) {
                                int iy = r * st + ky - pd, ix = qv * st + kx - pd;
                                if (iy < 0 || iy >= S.h || ix < 0 || ix >= S.w) continue;
                                int v = (int8_t)base[iy * S.rs + ix];
                                if (v > best) best = v;
                            }
                        orow0[r * O.rs + qv] = (uint8_t)best;
                    }
                }
            }
        } else
#endif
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
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
        // 12-02（同 maxpool 的缓存暂存）：源平面拷进缓存，NEON 在缓存上算进缓存输出缓冲，再按行只回拷 w 字节——
        // 写集与原实现逐字节相同（行 padding 不写），读值相同 → 逐位一致。
        static uint8_t sstage[1 << 17], ostage[1 << 19];   // 源 ≤128 KB（40×40×64），输出 ≤512 KB（80×80×64）
        const size_t sbytes = (size_t)c * S.h * S.rs, obytes = (size_t)c * h * O.rs;
        const uint8_t* ps2 = ps; uint8_t* po2 = po; bool staged = false;
        if (sbytes <= sizeof(sstage) && obytes <= sizeof(ostage)) {
            memcpy(sstage, ps, sbytes); ps2 = sstage; po2 = ostage; staged = true;
        }
        for (int ch = 0; ch < c; ch++)
            for (int r = 0; r < h; r++) {
                // 行复制 + 水平 ×2：vzip 将 src 连续 16/8 字节展开为 32/16 字节（偶奇成对
                // 复制），与标量 out[q]=src[q>>1] 逐位一致；行尾不足向量宽度的走 scalar，
                // 奇数宽度语义逐字保留（只读 src[0..(w-1)>>1]，与标量同范围）。
                const uint8_t* sr = ps2 + (ch * S.h + (r >> 1)) * S.rs;
                uint8_t* orow = po2 + (ch * h + r) * O.rs;
                int q = 0;
                for (; q + 32 <= w; q += 32) {
                    uint8x16_t s16v = vld1q_u8(sr + (q >> 1));
                    uint8x16x2_t z = vzipq_u8(s16v, s16v);
                    vst1q_u8(orow + q, z.val[0]);
                    vst1q_u8(orow + q + 16, z.val[1]);
                }
                for (; q + 16 <= w; q += 16) {
                    uint8x8_t s8v = vld1_u8(sr + (q >> 1));
                    uint8x8x2_t z = vzip_u8(s8v, s8v);
                    vst1_u8(orow + q, z.val[0]);
                    vst1_u8(orow + q + 8, z.val[1]);
                }
                for (; q < w; q++)
                    orow[q] = sr[q >> 1];
            }
        if (staged) {
            for (int ch = 0; ch < c; ch++)
                for (int r = 0; r < h; r++)
                    memcpy(po + (ch * h + r) * O.rs, ostage + (ch * h + r) * O.rs, (size_t)w);
        }
#else
        for (int ch = 0; ch < c; ch++)
            for (int r = 0; r < h; r++)
                for (int q = 0; q < w; q++)
                    po[(ch * h + r) * O.rs + q] = ps[(ch * S.h + (r >> 1)) * S.rs + (q >> 1)];
#endif
    }
}

void PlFull::tail(float* out0) {
    // 6 个检测头 → 2100 锚点（P3 1600 + P4 400 + P5 100），DFL(16 bin) + dist2bbox + sigmoid
    const int strides[3] = {8, 16, 32};
    int anchor = 0;
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
    // M1：头张量先拷进缓存内存（arena 非缓存 strided 字节读 ~70 拍/次 × 13.4 万次/bin-loop ≈ 14 ms 的主体），
    // 6 个头共 ~210 KB，一次 16B NEON 拷贝 ≈ 1 ms；之后 DFL 全在 L1/L2 命中。
    static std::vector<uint8_t> head_copy;
    size_t need = 0;
    for (int i = 0; i < 6; i++) { const PlTensor& T = tens[heads[i]]; need += (size_t)T.c * T.h * T.rs; }
    if (head_copy.size() < need) head_copy.resize(need);
    size_t off = 0; const uint8_t* hc[6];
    for (int i = 0; i < 6; i++) {
        const PlTensor& T = tens[heads[i]]; size_t n = (size_t)T.c * T.h * T.rs;
        const uint8_t* src = tp(heads[i]); uint8_t* dst = head_copy.data() + off; hc[i] = dst;
        size_t k = 0;
        for (; k + 16 <= n; k += 16) vst1q_u8(dst + k, vld1q_u8(src + k));
        for (; k < n; k++) dst[k] = src[k];
        off += n;
    }
    // hc 按头序号 0..5 索引（heads[] 里是张量 ID，不能混用——12-02 踩过：越界读到栈外，板端 segfault）
    const uint8_t* pb6[6] = {hc[0], hc[1], hc[2], hc[3], hc[4], hc[5]};
#else
    const uint8_t* pb6[6];
    for (int i = 0; i < 6; i++) pb6[i] = tp(heads[i]);
#endif
    for (int s = 0; s < 3; s++) {
        const PlTensor& B = tens[heads[s * 2]];
        const PlTensor& C = tens[heads[s * 2 + 1]];
        const uint8_t* pb = pb6[s * 2];
        const uint8_t* pc = pb6[s * 2 + 1];
        int h = B.h, w = B.w;
        for (int r = 0; r < h; r++)
            for (int q = 0; q < w; q++) {
                int cell = r * w + q;
                float dist[4];
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
                // M1（12-02）：DFL 16 bin 向量化。原标量版每 bin 16 次 expf（A9 软浮点 ~100 拍），一帧 40 万次
                // ≈ tail 39 ms 的主体。NEON exp = 2^x 位技巧（n=round(x·log2e)，r=x·log2e−n）+
                // 2^r 的 6 阶泰勒（r∈[−0.5,0.5]，相对误差 ~1e-7）→ out0 门（1e-3）不受扰。
                const int32x4_t vzi = vdupq_n_s32(B.zp); const float32x4_t vs = vdupq_n_f32(B.scale);
                const float32x4_t idx4 = {0.f, 1.f, 2.f, 3.f};
                for (int d = 0; d < 4; d++) {
                    int8_t tmp[16];
                    for (int j = 0; j < 16; j++) tmp[j] = (int8_t)pb[((d * 16 + j) * h + r) * B.rs + q];
                    int8x16_t v = vld1q_s8(tmp);
                    int16x8_t w0 = vmovl_s8(vget_low_s8(v)), w1 = vmovl_s8(vget_high_s8(v));
                    float32x4_t f[4];
                    f[0] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_low_s16(w0)), vzi)), vs);
                    f[1] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_high_s16(w0)), vzi)), vs);
                    f[2] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_low_s16(w1)), vzi)), vs);
                    f[3] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_high_s16(w1)), vzi)), vs);
                    float32x4_t m = vmaxq_f32(vmaxq_f32(f[0], f[1]), vmaxq_f32(f[2], f[3]));
                    float32x2_t m2 = vpmax_f32(vget_low_f32(m), vget_high_f32(m));
                    m2 = vpmax_f32(m2, m2);
                    const float32x4_t mx = vdupq_n_f32(vget_lane_f32(m2, 0));
                    float32x4_t acc = vdupq_n_f32(0.f), sum = vdupq_n_f32(0.f);
                    for (int i = 0; i < 4; i++) {
                        float32x4_t e = plf_exp_q(vsubq_f32(f[i], mx));
                        sum = vaddq_f32(sum, e);
                        acc = vmlaq_f32(acc, e, vaddq_f32(vdupq_n_f32((float)(i * 4)), idx4));   // j = i*4+0..3
                    }
                    sum = vaddq_f32(sum, vrev64q_f32(sum)); acc = vaddq_f32(acc, vrev64q_f32(acc));
                    float32x2_t s2 = vadd_f32(vget_low_f32(sum), vget_high_f32(sum));
                    float32x2_t a2 = vadd_f32(vget_low_f32(acc), vget_high_f32(acc));
                    dist[d] = vget_lane_f32(a2, 0) / vget_lane_f32(s2, 0);
                }
#else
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
#endif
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
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
    // u8 RGB → /255 → /I.scale（C6：两处除法均改 Dekker 拆分倒数乘，精度 2^-46，非单精度倒数）→ vrint 半偶 → +zp → clamp → u8。
    // vld3_u8 一次解交织 8 个 RGB 三元组，三通道行并行写出；行尾走 scalar（公式逐字同标量）。
    {
        const PlfInv inv255 = plf_inv(255.0f);
        const PlfInv invI = plf_inv(I.scale);
        for (int r = 0; r < I.h; r++) {
            const uint8_t* src = rgb + (size_t)r * I.w * 3;
            uint8_t* p0 = pi + (0 * I.h + r) * I.rs;
            uint8_t* p1 = pi + (1 * I.h + r) * I.rs;
            uint8_t* p2 = pi + (2 * I.h + r) * I.rs;
            int q = 0;
            for (; q + 16 <= I.w; q += 16) {
                uint8x16x3_t g = vld3q_u8(src + q * 3);
                float32x4_t f0[4], f1[4], f2[4];
                plf_u8_f32x16(g.val[0], f0);
                plf_u8_f32x16(g.val[1], f1);
                plf_u8_f32x16(g.val[2], f2);
                for (int i = 0; i < 4; i++) {
                    f0[i] = plf_div(f0[i], inv255);
                    f1[i] = plf_div(f1[i], inv255);
                    f2[i] = plf_div(f2[i], inv255);
                }
                vst1q_u8(p0 + q, plf_quant8x16(f0, invI, I.zp));
                vst1q_u8(p1 + q, plf_quant8x16(f1, invI, I.zp));
                vst1q_u8(p2 + q, plf_quant8x16(f2, invI, I.zp));
            }
            for (; q + 8 <= I.w; q += 8) {
                uint8x8x3_t g = vld3_u8(src + q * 3);
                float32x4x2_t f0 = plf_u8_f32(g.val[0]);
                float32x4x2_t f1 = plf_u8_f32(g.val[1]);
                float32x4x2_t f2 = plf_u8_f32(g.val[2]);
                vst1_u8(p0 + q, plf_quant8(plf_div(f0.val[0], inv255), plf_div(f0.val[1], inv255), invI, I.zp));
                vst1_u8(p1 + q, plf_quant8(plf_div(f1.val[0], inv255), plf_div(f1.val[1], inv255), invI, I.zp));
                vst1_u8(p2 + q, plf_quant8(plf_div(f2.val[0], inv255), plf_div(f2.val[1], inv255), invI, I.zp));
            }
            for (; q < I.w; q++)
                for (int c = 0; c < 3; c++) {
                    float v = plf_div1((float)rgb[(r * I.w + q) * 3 + c], inv255);
                    int code = (int)rintf(plf_div1(v, invI)) + I.zp;
                    pi[(c * I.h + r) * I.rs + q] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                }
        }
    }
#else
    {
        const PlfInv inv255 = plf_inv(255.0f), invI = plf_inv(I.scale);
        for (int c = 0; c < 3; c++)
            for (int r = 0; r < I.h; r++)
                for (int q = 0; q < I.w; q++) {
                    float v = plf_div1((float)rgb[(r * I.w + q) * 3 + c], inv255);
                    int code = (int)rintf(plf_div1(v, invI)) + I.zp;
                    pi[(c * I.h + r) * I.rs + q] = (uint8_t)(code < -128 ? -128 : (code > 127 ? 127 : code));
                }
    }
#endif
    quant_ms = now_ms() - t0;
#ifdef PLFULL_NATIVE_MOCK
    fprintf(stderr, "MOCKOP -1 kind -1 crc %08x\n",
            plfull_crc32(arena + act_base, ARENA_SZ - act_base));
#endif
    // 仪器（12-02 M4 复盘）：PLFULL_OPTIME=1 → 逐算子打印胶水耗时 + 按 kind 汇总（add=1 concat=2 maxpool=3 resize=4），
    // 用来回答"glue 52 ms 花在哪"（之前只有 glue 总计时，add 上 PL 的收益只能靠减法猜）。
    static const bool optime = getenv("PLFULL_OPTIME") != nullptr;
    double kind_ms[8] = {0};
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
        if (optime && kind != 0 && kind < 8) {
            double d = now_ms() - a;
            kind_ms[kind] += d;
            printf("OP %zu kind %d %.2f ms\n", i, kind, d);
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
    if (optime) {
        printf("GLUE_BY_KIND add=%.2f concat=%.2f maxpool=%.2f resize=%.2f (total glue %.2f ms)\n",
               kind_ms[1], kind_ms[2], kind_ms[3], kind_ms[4], glue_ms);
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
    if (s_fd_nc >= 0) { ::close(s_fd_nc); s_fd_nc = -1; }
#endif
    ctrl = nullptr; arena = nullptr; fd_mem = fd_uio = -1; s_arena_cache = false;
}