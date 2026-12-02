// 通用 int8 卷积引擎（全量 PL 加速器的计算核心）——M3 版（12-02）：固定网格 64 lane × KP 双乘。
//
// 数据通路（M3，模型 scripts/EngineSweep.py 预测 conv 311→~150ms@100MHz）：
//  · MAC 阵列 = 4 个 k 槽 × 32 个 lane 对 = 128 个 24×8 乘法（DSP48E1，双乘打包：A=w'_hi·2^16+w'_lo，B=x'），
//    每 DSP 两个 int8 积；累加走 fabric 32b 加法树（原型 accel/mac_pack_proto.cpp 穷举 0 错、DSP=N/2、II=1）。
//  · 权重：每 lane 32 位字 = 4 个连续 k（k 组）。k 组定义（导出器 kk_of）：k=1 → 4 个连续 ic；
//    k=3 → 每 ic 平面按行分 3 组（3 真 tap + 1 无效），无效位权重 0 且引擎 xu=0 谓词。
//  · 输入 lb 按 ic&3 分 4 bank：1×1 的 4 个连续 ic 落 4 个不同 bank（4 读/拍 → KP=4，cin/4 拍/像素）；
//    3×3 同 ic 平面的 tap 落同一 bank（2 口）→ 每拍读 2 个行字算 3 个 tap（每 ic 每像素 3 拍，9cin/3）。
//  · 排水 RQ=8：64/8=8 组 × ~13 拍 ≈ 20 拍/像素。
// 布局/约定沿用：NCHW、行 stride 对齐 32B、tile-major 权重块、acc_buf 部分和拆分、SiLU 查表。
#include <ap_int.h>
#include "pl_requant.h"

#define LANES 64
#define KP 4
#define K_MAX 2048                 // 每 lane 权重字节数上限 → 32 位字 K_MAX/KP = 512（BRAM18 512×36）
#define IN_MAX 57344
#define PB_MAX 192
#define RQ 4   // M3：8→4——8 份 requant 的 64 位乘法核吃 ~96 DSP（224+96 超 220），4 份排水 64/4+12=28 拍/像素（+8 拍 ≈ 0.8ms）
#define CW_MAX 8192
// R1（12-02）：out_buf 每 lane 每块最多 rows×nwo 个字，rows=min(rpb,hout)：最坏 wout=10 层 hout=10 行×RSo 32→4 字=40；
// wout=20：9×4=36；wout=40：4×8=32；wout=80：2×12=24；3×3 层 rpb=1。原 80 按 rpb 上限（19 行）设，实际 hout 截住用不到。
#define OW_MAX 48
#define LB_BANKS 4
#define LBW (IN_MAX / 32 / LB_BANKS)        // 每 bank 448 个 256 位字
#define SLOT_W (CW_MAX / 32 / LB_BANKS)     // 3x3 环缓冲每 slot 每 bank 64 字

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }

// C1：每层一次的 32×32 常量乘法用 32 拍移位加（II=1），零 DSP、零时序风险；非内联 → 单实例共享。
static unsigned mul32u(unsigned a, unsigned b) {
#pragma HLS INLINE off
    unsigned r = 0;
    for (int i = 0; i < 32; i++) {
#pragma HLS PIPELINE II=1
        if (b & 1u) r += a;
        a <<= 1; b >>= 1;
    }
    return r;
}

// M4c（12-02）elementwise add 模式：mode=1 时 in=a（gmem0）、wp=b（gmem1）、out=gmem2，流式处理 nwords 个
// 256 位字（32 元素/字）：acc64 = (a−za)·Ma + (b−zb)·Mb，out = rint_t0((acc64<<ls)/2^31) + zo（gemmlowp 同款舍入）。
// Ma/Mb = round((sa|sb)/so · 2^31/K)，K = 2^ls 吸收 sa/so ≥ 1 的量级；64 位整数路径零 requant DSP。
// 模拟器 _add 用同一公式作 golden；精度 2^-31 相对，优于 ARM 的 float32 路径。
void conv_engine(ap_uint<256>* in, ap_uint<256>* wp, ap_uint<64>* out,
                 ap_uint<256>* acc_buf, int acc_mode,
                 int cin, int cout, int hin, int win, int hout, int wout,
                 int k, int stride, int pad, int oc_tiles,
                 int has_silu, int zp_in, int zp_mid, int zp_out,
                 int w_off, int p_off,
                 int mode, int nwords, int za, int zb, int Ma, int Mb, int ls, int zo) {
// R2a（12-02）：曾在飞突发 8→4 省 BRAM，板测 conv +4% 后恢复 8（见下）；out 口（64 位宽）保持 4。
// R2c（12-02）：mul32u 在 E 版被 HLS 复制成 9 份（~100 LUT/份，本意"单实例共享"）；ALLOCATION 限 1 份（UG1448 语法，
// 放调用方作用域）。调用点全在每层一次的常量计算里、不在流水环内，不影响 II。
#pragma HLS ALLOCATION function instances=mul32u limit=1
// R2a 复盘（12-02 板测）：in/wp 在飞 8→4 后 conv 143→149 ms（+4%），疑似突发带宽下降；本版恢复 8（+4 RAMB36，83→87 格仍远低于
// 80% 线），只保留 acc_buf 写通道收窄。若 conv 回到 143 即坐实归因。
// R2c（12-02 面积审查项 4）：acc_buf 只在拆分层按 8 字突发读写，却与 in 共用 bundle 后按 outstanding×burst 开了 256 拍写缓冲 + 字节
// 合并逻辑（gmem0 适配器 4.9K LUT 的主因）。写通道收窄为 2×8。HLS 214-215：同 bundle 的口适配器参数必须完全一致（读 8/64、写 2/8），
// in 虽只读也要带相同写参数（不生效）。
#pragma HLS INTERFACE m_axi port=in  offset=slave bundle=gmem0 depth=3328 num_read_outstanding=8 max_read_burst_length=64 num_write_outstanding=2 max_write_burst_length=8
#pragma HLS INTERFACE m_axi port=acc_buf offset=slave bundle=gmem0 depth=1600 num_read_outstanding=8 max_read_burst_length=64 num_write_outstanding=2 max_write_burst_length=8
#pragma HLS INTERFACE m_axi port=wp  offset=slave bundle=gmem1 depth=4608 num_read_outstanding=8 max_read_burst_length=64
#pragma HLS INTERFACE m_axi port=out offset=slave bundle=gmem2 depth=13312 num_write_outstanding=4 max_write_burst_length=64
#pragma HLS INTERFACE s_axilite port=in    bundle=ctrl
#pragma HLS INTERFACE s_axilite port=wp    bundle=ctrl
#pragma HLS INTERFACE s_axilite port=out   bundle=ctrl
#pragma HLS INTERFACE s_axilite port=acc_buf bundle=ctrl
#pragma HLS INTERFACE s_axilite port=acc_mode bundle=ctrl
#pragma HLS INTERFACE s_axilite port=cin      bundle=ctrl
#pragma HLS INTERFACE s_axilite port=cout     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=hin      bundle=ctrl
#pragma HLS INTERFACE s_axilite port=win      bundle=ctrl
#pragma HLS INTERFACE s_axilite port=hout     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=wout     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=k        bundle=ctrl
#pragma HLS INTERFACE s_axilite port=stride   bundle=ctrl
#pragma HLS INTERFACE s_axilite port=pad      bundle=ctrl
#pragma HLS INTERFACE s_axilite port=oc_tiles bundle=ctrl
#pragma HLS INTERFACE s_axilite port=has_silu bundle=ctrl
#pragma HLS INTERFACE s_axilite port=zp_in    bundle=ctrl
#pragma HLS INTERFACE s_axilite port=zp_mid   bundle=ctrl
#pragma HLS INTERFACE s_axilite port=zp_out   bundle=ctrl
#pragma HLS INTERFACE s_axilite port=w_off    bundle=ctrl
#pragma HLS INTERFACE s_axilite port=p_off    bundle=ctrl
#pragma HLS INTERFACE s_axilite port=mode   bundle=ctrl
#pragma HLS INTERFACE s_axilite port=nwords bundle=ctrl
#pragma HLS INTERFACE s_axilite port=za     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=zb     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=Ma     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=Mb     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=ls     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=zo     bundle=ctrl
#pragma HLS INTERFACE s_axilite port=return   bundle=ctrl
    // ---- M4c：elementwise add（mode=1）。a/b 行主序 int8 张量同形（rs 对齐 32B），每字 32 元素。
    // a 走 gmem0（in 基址寄存器 = a 地址）、b 走 gmem1（wp 基址 = b 地址）、out 走 gmem2——驱动按算子写基址即可。
    // 独立 64 位整数路径，不碰 w/lb/acc；每字 8 组 × 4 元素。
    if (mode == 1) {
        // 每字 2 次 256 位读（长突发）、8 拍 × 4 元素（流水 II=1，排水级同款粒度）：
        // 32 元素全展开会让 64 个 9×32 乘法走 LUT（+31K LUT，II=4，12-02 实锤）。
        // 乘子拆 16+15 位两段：9×16 / 9×15 映射 DSP48（25×18），避免 9×32 走 LUT（+28K LUT 实锤）。
        // Ma/Mb ≥ 0（sa/so > 0）；da/db 为 9 位有符号。
        // 两段都用 17 位有符号（主机 ap_int 探针三次实锤）：与 ap_uint 混合按无符号出结果；低段可达 0xFFFF、
        // 高段可达 0x10000（Ma=2^30 时恰 2^14，15 位有符号上限 16383 装不下回绕成负）。9×17 仍在 DSP48E1 的 25×18 口内。
        const ap_int<17> Ma_lo = (ap_int<17>)(Ma & 0xFFFF), Mb_lo = (ap_int<17>)(Mb & 0xFFFF);
        const ap_int<17> Ma_hi = (ap_int<17>)((Ma >> 16) & 0x1FFFF), Mb_hi = (ap_int<17>)((Mb >> 16) & 0x1FFFF);
        for (int i = 0; i < nwords; i++) {
            ap_uint<256> wa = in[i];
            ap_uint<256> wb = wp[i];
            ap_uint<256> ow = 0;
            for (int g = 0; g < 8; g++) {
#pragma HLS PIPELINE II=1
                ap_uint<32> ow32;
                for (int u = 0; u < 4; u++) {
#pragma HLS UNROLL
                    const int e = g * 4 + u;
                    const ap_int<9> da = (ap_int<9>)((ap_int<8>)wa.range(e * 8 + 7, e * 8)) - (ap_int<9>)za;
                    const ap_int<9> db = (ap_int<9>)((ap_int<8>)wb.range(e * 8 + 7, e * 8)) - (ap_int<9>)zb;
                    ap_int<64> pa = (ap_int<64>)(da * Ma_lo) + ((ap_int<64>)(da * Ma_hi) << 16);
                    ap_int<64> pb = (ap_int<64>)(db * Mb_lo) + ((ap_int<64>)(db * Mb_hi) << 16);
                    ap_int<64> acc = (pa + pb) << ls;
                    // gemmlowp 舍入，与 pl_requant 逐位同形：num = acc + (acc≥0 ? 2^30 : 1−2^30)，
                    // 然后 |num| >> 31 向零截移（算术右移在负数整倍数处差 1，csim 36845 错实锤），再按 num 符号取反。
                    const ap_int<64> num = acc + ((acc >= 0) ? ap_int<64>(1 << 30) : ap_int<64>(1 - (1 << 30)));
                    const bool neg = num < 0;
                    ap_int<64> mag = neg ? (ap_int<64>)(-num) : num;
                    mag >>= 31;
                    ap_int<32> r = (ap_int<32>)(neg ? (ap_int<64>)(-mag) : mag) + zo;
                    if (r > 127) r = 127;
                    if (r < -128) r = -128;
                    ow32.range(u * 8 + 7, u * 8) = (ap_uint<8>)r;
                }
                ow = (ow >> 32) | ((ap_uint<256>)ow32 << 224);   // 移位寄存器：g=0 落最低 32 位
            }
            for (int j = 0; j < 4; j++) {
#pragma HLS UNROLL
                out[(i << 2) + j] = ow.range(j * 64 + 63, j * 64);   // 行主序连续：32 元素 → 4 个 64 位字
            }
        }
        return;
    }
    // 权重：每 lane 一个 32 位字宽 BRAM（512×32），4 个连续 k 打包；存无符号偏置 w' = w + 128
    ap_uint<32> w[LANES][K_MAX / KP];
#pragma HLS ARRAY_PARTITION variable=w complete dim=1
#pragma HLS BIND_STORAGE variable=w type=ram_2p impl=bram
    int ccorr[8][8];   // 16384·K − 128·Σ_k w'[oc][oc&7]（R2c 12-02：直接在装载环里维护）。二维 [i&7][b]：b 是常量下标，
                        // 装载环写口只剩 8:1 mux；一维 ccorr[(i&7)*8+b] HLS 不把 b 当常量，建了 8 个 64:1 读写选择器（Multiplexer +8.9K 实锤）
#pragma HLS ARRAY_PARTITION variable=ccorr complete dim=0
    ap_uint<256> lb[LB_BANKS][LBW];
#pragma HLS ARRAY_PARTITION variable=lb complete dim=1
#pragma HLS BIND_STORAGE variable=lb type=ram_2p impl=bram
    ap_uint<64> out_buf[RQ][LANES / RQ][OW_MAX];   // [分区 u][lane>>2][字]，lane = jb*4+u
// R1（12-02 布线根因）：原 complete dim=1 → 64 个 64 位宽 RAM，每个必占一块 RAMB36（UG473 72 位模式）而深度只用
// 40/512 → 64 格 BRAM（99.3% 的 46%），E@125 布线 4h+ 不收敛。改 4 个 RAM：每区 16 lane×48 字 = 768 深×64 位 = 2 块 RAMB36 → 共 8 格。
// 分区号必须编译期固定：第一版用 cyclic factor=4 + 动态 j+u 索引，HLS 不认 j≡0 (mod 4)，给 4 个 RMW 各配 4:1 选择器，
// Vivado 综合 LUT 41,207→42,682 被资源门拦下。显式 [RQ][LANES/RQ] 后排水环按 u 静态选区；回写按 oc&3 动态选（每拍 1 读）。
#pragma HLS ARRAY_PARTITION variable=out_buf complete dim=1
#pragma HLS BIND_STORAGE variable=out_buf type=ram_2p impl=bram
    ap_int<8> lut[256];
#pragma HLS ARRAY_PARTITION variable=lut complete
    ap_int<32> breg[LANES], pq[LANES], psh[LANES];
#pragma HLS ARRAY_PARTITION variable=breg complete
#pragma HLS ARRAY_PARTITION variable=pq complete
#pragma HLS ARRAY_PARTITION variable=psh complete
    int slot_tag[4];
#pragma HLS ARRAY_PARTITION variable=slot_tag complete

    const int RSi = (win + 31) & ~31;
    const int RSo = (wout + 31) & ~31;
    const int P = (int)mul32u(hout, wout);
    const int STin = (int)mul32u(hin, RSi);
    const int ST = (int)mul32u(hout, RSo);
    const int bytes = (int)mul32u(cin, STin);
    const int resident = bytes <= IN_MAX;
    const int v_den = (int)mul32u(cin, RSi);
    int rpb = imax(1, imin(PB_MAX / wout, IN_MAX / v_den));
    if (k == 3) rpb = 1;
    const int astep_nres = (int)mul32u(rpb, RSi);
    const int pblk = (int)mul32u(rpb, wout);
    const int padRSi = (int)mul32u(pad, RSi);
    const int sRSi = (int)mul32u(stride, RSi);
    const int nw_row = RSi >> 5;
    const int wrb = RSo >> 3;
    const int plane_words = (int)mul32u(hin, nw_row);     // 驻留：每 ic 平面字数
    const int lw = astep_nres >> 5;                       // 非驻留 1x1：每 ic 平面块字数
    // M3：k 组数（与导出器 kg 一致）：k=1 → ceil(cin/4)；k=3 → cin·3（每 ic 平面 3 行）
    const int KG = (k == 3) ? (cin * 3) : ((cin + KP - 1) / KP);
    // 3x3 行基址增量用常量：iy·nw_row = oySnw + KR[ky]，oySnw = oy·stride·nw_row（行回卷 += sRn）
    const int sRn = (int)mul32u(stride, nw_row);
    const int padnw = padRSi >> 5;                  // pad·nw_row
    const int KR0 = -padnw, KR1 = nw_row - padnw, KR2 = (nw_row << 1) - padnw;   // (ky − pad)·nw_row
    const int K = (k == 3) ? (cin * 9) : cin;

    if (resident) {
        // 按 ic 平面连续流入；平面 p → bank p&3，平面内字连续（与 in[] 同序，长突发）
        int wsrc = 0, pbase = 0;
        for (int p = 0; p < cin; p++) {
            for (int idx = 0; idx < plane_words; idx++) {
#pragma HLS PIPELINE II=1
                lb[p & 3][pbase + idx] = in[wsrc];
                wsrc++;
            }
            if ((p & 3) == 3) pbase += plane_words;   // 每 4 个 ic 平面进一个 bank 的下一平面槽
        }
    }
    if (k == 3) {
        for (int r = 0; r < 4; r++) {
#pragma HLS UNROLL
            slot_tag[r] = -1;
        }
    }

    int tP = 0;
    int tLST = 0;
    int kwbase = w_off >> 5;
    const int cinnw = (int)mul32u(cin, nw_row);
    const int kwwords = KG * (LANES / 8);              // 每 tile 权重 256 位字数（8 lane/字）
    for (int t = 0; t < oc_tiles; t++) {
        int oyRSi = 0, oyRSo = 0, oyS = 0, oySRSi = 0, oySnw = 0;   // oySnw = oy·stride·nw_row（3x3 驻留行基址）
        // R2c（12-02 面积审查项 2A）：ccorr 直接维护——tile 开头置 16384·K，装载每拍减 128·s。原先 swp[h][b] 累加后
        // 在 tile 末尾用 64 路全展开的 32 位减法器算 ccorr = 16384·K − (swp<<7)，每 tile 只算一次却占 ~1.5K LUT。
        // 写口仍是 8:1 mux（b 常量、i&7 动态），与原 swp 相同；数值路径 16384K − Σ(128·s) 逐位同。
        for (int h = 0; h < 8; h++) {
#pragma HLS UNROLL
            for (int b = 0; b < 8; b++) {
#pragma HLS UNROLL
                ccorr[h][b] = 16384 * K;
            }
        }
        // 权重装载（M3）：每 256 位字 = 8 个 lane 的 32 位 k 组字；连续读 → 长突发；每拍写 8 个不同 bank。
        // 有效位：k=1 → 4·kg+j < K；k=3 → j < 3（每行第 4 槽无效）。无效位不进 Σw'，MAC 时 xu=0。
        for (int i = 0; i < kwwords; i++) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=w inter false
            ap_uint<256> word = wp[kwbase + i];
            const int kg = i >> 3;
            for (int b = 0; b < 8; b++) {
#pragma HLS UNROLL
                ap_uint<32> w32 = word.range(b * 32 + 31, b * 32);
                ap_uint<32> wu;
                int s = 0;
                for (int j = 0; j < KP; j++) {
#pragma HLS UNROLL
                    const int act = (k == 3) ? (j < 3) : ((kg * KP + j) < K);
                    ap_uint<8> wb = act ? ap_uint<8>(w32.range(j * 8 + 7, j * 8) + 128u) : ap_uint<8>(128u);
                    wu.range(j * 8 + 7, j * 8) = wb;
                    if (act) s += (int)wb;
                }
                w[(i & 7) * 8 + b][kg] = wu;
                ccorr[i & 7][b] -= (s << 7);              // R2c：直接从 16384·K 里扣，不再经 swp（b 常量 → 8:1 写 mux）
            }
        }
        kwbase += kwwords;
        const int pad_c = oc_tiles * LANES;
        for (int j = 0; j < LANES / 8; j++) {
#pragma HLS PIPELINE II=1
            ap_uint<256> bw = wp[p_off / 32 + (t * LANES) / 8 + j];
            ap_uint<256> qw = wp[p_off / 32 + (pad_c + t * LANES) / 8 + j];
            ap_uint<256> sw = wp[p_off / 32 + (2 * pad_c + t * LANES) / 8 + j];
            for (int b = 0; b < 8; b++) {
#pragma HLS UNROLL
                breg[j * 8 + b] = (ap_int<32>)bw.range(b * 32 + 31, b * 32);
                pq[j * 8 + b] = (ap_int<32>)qw.range(b * 32 + 31, b * 32);
                psh[j * 8 + b] = (ap_int<32>)sw.range(b * 32 + 31, b * 32);
            }
        }
        if (has_silu) {
            for (int j = 0; j < 8; j++) {
#pragma HLS PIPELINE II=1
                ap_uint<256> lw_ = wp[p_off / 32 + (3 * pad_c * 4) / 32 + j];
                for (int b = 0; b < 32; b++) {
#pragma HLS UNROLL
                    lut[j * 32 + b] = (ap_int<8>)lw_.range(b * 8 + 7, b * 8);
                }
            }
        }

        int oy0 = 0;
        for (int base = 0; base < P; base += pblk) {
            const int n = imin(pblk, P - base);
            const int rows = imin(rpb, hout - oy0);
            const int oy0RSi = oyRSi;
            const int oy0RSo = oyRSo;
            if (!resident) {
                if (k == 1) {
                    const int nw = (int)mul32u(rows, nw_row);
                    const int total = (int)mul32u(cin, nw);
                    // F5：ic 外层并入同一流水；bank = ic&3，平面块基址 (ic>>2)·lw
                    int wsrc = oy0RSi >> 5, wdst = 0, i = 0, icn = 0, icb = 0;
                    for (int ii = 0; ii < total; ii++) {
#pragma HLS PIPELINE II=1
                        lb[icn & 3][icb + wdst] = in[wsrc];
                        wsrc++; wdst++;
                        if (i == nw - 1) { i = 0; wdst = 0; wsrc += (STin >> 5) - nw; icn++; if ((icn & 3) == 0) icb += lw; } else { i++; }
                    }
                }
            }
            int oy = oy0, ox = 0, oxS = 0;
            for (int p = 0; p < n; p++) {
                const int gp = base + p;
                if (k == 3 && !resident) {
                    for (int ky = 0; ky < 3; ky++) {
                        int iy = oyS + ky - pad;
                        if (iy < 0 || iy >= hin) continue;
                        int slot = iy & 3;
                        if (slot_tag[slot] == iy) continue;
                        slot_tag[slot] = iy;
                        // 行装填：平面 ic → bank ic&3，slot 区 slot·SLOT_W + (ic>>2)·nw_row
                        int wsrc = (oySRSi - padRSi + ky * RSi) >> 5, dst = slot * SLOT_W, i = 0, icn = 0, icb = 0;
                        for (int ii = 0; ii < cinnw; ii++) {
#pragma HLS PIPELINE II=1
                            lb[icn & 3][icb + dst] = in[wsrc];
                            wsrc++; dst++;
                            if (i == nw_row - 1) { i = 0; dst = slot * SLOT_W; wsrc += (STin >> 5) - nw_row; icn++; if ((icn & 3) == 0) icb += nw_row; } else { i++; }
                        }
                    }
                }
                ap_int<32> acc[LANES];
#pragma HLS ARRAY_PARTITION variable=acc complete
                if (acc_mode == 2) {
                    for (int g = 0; g < LANES / 8; g++) {
#pragma HLS PIPELINE II=1
                        ap_uint<256> pw = acc_buf[(tP + gp) * (LANES / 8) + g];
                        for (int u = 0; u < 8; u++) {
#pragma HLS UNROLL
                            acc[g * 8 + u] = (ap_int<32>)pw.range(u * 32 + 31, u * 32);
                        }
                    }
                } else {
                    for (int oc = 0; oc < LANES; oc++) {
#pragma HLS UNROLL
                        acc[oc] = 0;
                    }
                }
                int sx = 0;     // Σ x'（每像素，共享）
                // ---- M3 统一 MAC 环：一个流水环跑 KG 个 k 组，分支只产生 xu[4]/wg，乘法阵列（KP×LANES/2=128 个
                // 24×8 乘法）在两条通路间共享（12-02 实锤：分两个环写 → HLS 各建一套 = 224 DSP 超 220）。
                // 1×1：k 组 g = 4 个连续 ic（bank 0..3），pb1 增量 = 平面基址，rem = 剩余有效 ic；
                // 3×3：k 组 g = (ic, r)，计数器维护，行基址 = icpbase + oySnw + KR[r]（驻留）/ (iy&3)·SLOT_W + icnbase（环缓冲）。
                const int is3 = (k == 3);
                const int ixS = oxS - pad;                         // 3x3 tap 列基准 ix = ixS + kx
                const int wcol1 = ox >> 5, by1 = (ox & 31) << 3;  // 1x1 取数位置
                const int rb1 = (resident ? oyRSi : (oyRSi - oy0RSi)) >> 5;
                const int wcol3 = ixS >> 5, by3 = (ixS & 31) << 3;
                const int straddle = (ixS & 31) >= 30;
                const ap_uint<8> zp_u = ap_uint<8>((ap_uint<8>)((ap_int<8>)zp_in) + 128u);
                int pb1 = 0, rem = cin;            // 1x1：平面基址（增量）、剩余 ic
                int ic = 0, r = 0, icpbase = 0, icnbase = 0;   // 3x3（oySnw 是 tile 级影子寄存器）
                for (int g = 0; g < KG; g++) {
#pragma HLS PIPELINE II=1
                    ap_uint<8> xu[KP];
                    int wg = g;
                    if (!is3) {
                        for (int j = 0; j < KP; j++) {
#pragma HLS UNROLL
                            const int act = j < rem;
                            ap_uint<8> x = act ? ap_uint<8>(lb[j][pb1 + rb1 + wcol1].range(by1 + 7, by1) + 128u) : ap_uint<8>(0);
                            xu[j] = x;
                            sx += (int)x;
                        }
                    } else {
                        const int ib = ic & 3;
                        const int iy = oyS + r - pad;
                        const int iny = (iy >= 0) && (iy < hin);
                        const int rbase = resident ? (icpbase + oySnw + (r == 0 ? KR0 : (r == 1 ? KR1 : KR2)))
                                                   : (((iy & 3) * SLOT_W) + icnbase);
                        xu[3] = 0;
                        if (iny) {
                            ap_uint<256> w0 = lb[ib][rbase + wcol3];
                            ap_uint<256> w1 = straddle ? lb[ib][rbase + wcol3 + 1] : w0;
                            for (int j = 0; j < 3; j++) {
#pragma HLS UNROLL
                                const int ix = ixS + j;
                                const int inx = (ix >= 0) && (ix < win);
                                const int bofs = by3 + j * 8;
                                ap_uint<8> x = (bofs < 256) ? w0.range(bofs + 7, bofs) : w1.range(bofs + 7 - 256, bofs - 256);
                                xu[j] = inx ? ap_uint<8>(x + 128u) : zp_u;
                            }
                        } else {
                            xu[0] = zp_u; xu[1] = zp_u; xu[2] = zp_u;
                        }
                        sx += (int)xu[0] + (int)xu[1] + (int)xu[2];
                    }
                    // 共享 MAC：每 lane 对一个 24×8 乘法/槽，4 槽；P 低 16/高 32 位分到两个累加器
                    for (int d = 0; d < LANES / 2; d++) {
#pragma HLS UNROLL
                        ap_uint<32> wl = w[2 * d][wg], wh = w[2 * d + 1][wg];
                        int plo = 0, phi = 0;
                        for (int j = 0; j < KP; j++) {
#pragma HLS UNROLL
                            ap_uint<24> A = ((ap_uint<24>)wh.range(j * 8 + 7, j * 8) << 16) | (ap_uint<24>)wl.range(j * 8 + 7, j * 8);
                            ap_uint<48> Pr = A * (ap_uint<18>)xu[j];
                            plo += (int)Pr.range(15, 0);
                            phi += (int)Pr.range(47, 16);
                        }
                        acc[2 * d] += plo;
                        acc[2 * d + 1] += phi;
                    }
                    // 增量步进（无乘法）
                    if (!is3) {
                        pb1 += resident ? plane_words : lw; rem -= KP;
                    } else {
                        if (r == 2) { r = 0; ic = ic + 1; if ((ic & 3) == 0) { icpbase += plane_words; icnbase += nw_row; } } else { r = r + 1; }
                    }
                }
                const int xcorr = sx << 7;
                const int wi = ((oyRSo - oy0RSo) >> 3) + (ox >> 3);
                const int by = (ox & 7) * 8;
                if (acc_mode == 1) {
                    for (int g = 0; g < LANES / 8; g++) {
#pragma HLS PIPELINE II=1
                        ap_uint<256> pw;
                        for (int u = 0; u < 8; u++) {
#pragma HLS UNROLL
                            pw.range(u * 32 + 31, u * 32) = (ap_int<32>)(acc[g * 8 + u] + ccorr[g][u] - xcorr);
                        }
                        acc_buf[(tP + gp) * (LANES / 8) + g] = pw;
                    }
                } else {
                for (int jb = 0; jb < LANES / RQ; jb++) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=out_buf inter false
                    for (int u = 0; u < RQ; u++) {
#pragma HLS UNROLL
                        const int jl = jb * RQ + u;            // lane 编号；分区 u 编译期固定
                        ap_int<8> c = pl_requant(acc[jl] + ccorr[jl >> 3][jl & 7] - xcorr, breg[jl], pq[jl], psh[jl], zp_mid);
                        ap_int<8> v = has_silu ? lut[(int)c + 128] : c;
                        ap_uint<64> cur = out_buf[u][jb][wi];
                        cur.range(by + 7, by) = (ap_uint<8>)v;
                        out_buf[u][jb][wi] = cur;
                    }
                }
                }
                if (ox == wout - 1) {
                    ox = 0; oy = oy + 1;
                    oxS = 0; oyS += stride; oyRSi += RSi; oyRSo += RSo; oySRSi += sRSi; oySnw += sRn;
                } else {
                    ox = ox + 1; oxS += stride;
                }
            }
            const int nwo = RSo / 8;
            if (acc_mode != 1) {
            int ocST = 0;
            for (int oc = 0; oc < LANES; oc++) {
                int goc = t * LANES + oc;
                const int goST = tLST + ocST;
                ocST += ST;
                if (goc >= cout) continue;
                int rRSo = 0, rw = 0, rWRB = 0;
                for (int r = 0; r < rows; r++) {
                    for (int i = 0; i < nwo; i++) {
#pragma HLS PIPELINE II=1
                        int p0 = rw + i * 8;
                        ap_uint<64> ow = out_buf[oc & (RQ - 1)][oc >> 2][rWRB + i];   // 分区 = lane&3，区内序号 = lane>>2
                        for (int b = 0; b < 8; b++) {
#pragma HLS UNROLL
                            int col = i * 8 + b;
                            if (col >= wout || p0 + b >= n) ow.range(b * 8 + 7, b * 8) = 0;
                        }
                        out[(goST + oy0RSo + rRSo) / 8 + i] = ow;
                    }
                    rRSo += RSo; rw += wout; rWRB += wrb;
                }
            }
            }
            oy0 += rows;
        }
        tP += P;
        tLST += LANES * ST;
    }
}
