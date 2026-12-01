// 通用 int8 卷积引擎（全量 PL 加速器的计算核心）。泛化 accel/conv1x1.cpp 的 v8 胜者模式：
// oc 空间展开共享输入 + K 流水 II=1（UG1399 高效 MAC），块读块写推断 m_axi 突发。
//
// 布局 NCHW，**行 stride 对齐 32 字节**：引擎按 256 位字访存，行起点与平面起点都必须字对齐。
// 只对平面对齐不够——win=80 时第 1 行起点 80 不是 32 的倍数，整行会错位。
// 1x1：按行块处理。输入整块 ≤ IN_MAX 时一次连续读入（长突发），否则每通道读整块行（连续）。
// 3x3：4 行循环缓冲，槽位 = iy&3，只在槽里没有该行时读 DDR → s=1/s=2 都是 1× 输入流量。
//      已核对所有 3x3 层 cin*align32(win) ≤ 8192，故 4 槽只要 32KB。
//      K 循环写成 ic/ky/kx 三重嵌套而非扁平索引，避免运行时除以 9/3 毁掉 II=1。
// requant 按 8 路串行排出：64 路全展开的 32×32 乘法会再吃 128+ DSP 直接爆预算。
// SiLU 折进排出阶段过 256 项 LUT，不单独跑一遍激活。
// C1 DSP 节食（12-02）：实现后分层报告实锤 192 个 DSP 里只有 48 个在做卷积——其余是 FSM 的
// 索引乘法（ic*STin、oy*RSi、goc*ST …）被 Vivado 吸进 DSP48。现全部改为随计数器同步的增量
// 寄存器（像素级：oy*RSi/oy*stride/ox*stride 随 F2 的 oy/ox 计数器同步 +=；块级/tile 级同理），
// 每层一次的常量乘法绑定 fabric（latency 3，每层多 ~30 拍可忽略）。功能逐位不变（csim 65 层门）。
#include <ap_int.h>
#include "pl_requant.h"

#define LANES 64
// 12-02 C2：回到 64 路。第 11 轮降 48 的三重高压（DSP 94%/BRAM 88%/LUT 81%）里，DSP 那一重
// 经 C1 分层报告实锤有 ~96 个是 FSM 索引乘法（已节食）；模型：64 路 MAC 地板 310→199ms（−110），
// 96 路只再省 3ms 却超 BRAM（163/140），64 是本网络通道分布（cout∈{16,32,64,128,256}）的甜点。
// AR #66314：>80% LUT 极难布线——LUT 预算是本版能否布通的真门槛（模型 Phase 1 判定）。
// 代价历史：48 路时 L0 预算 65% 效率 ≈ 325ms + 胶水 ≈ 400ms < 450ms 门。
// 注意 LANES=64 时 pcw=64、wj=2（与 48 路时填充到 64B 一致），权重载入守护 lane<LANES 恒真。
// K_MAX=2048：w 每银行 2048 字节恰好是 BRAM18 的 2K×9 模式，仍 1 片（2304 会溢出到 2 片，
// 实测多吃 64 片 BRAM18 直接超预算）。cin=256 的 3x3 层（2 个检测头，K=2304）由导出器
// 拆成两次 cin=128 调用 + int32 部分和（acc_mode 1=写部分和 2=读回累加），经 acc_buf 走 DDR。
#define K_MAX 2048
#define IN_MAX 57344
#define PB_MAX 192   // 必须 ≥ 最大 wout(160)：3x3 按整行处理，块不对齐行边界会写错位
#define RQ 4   // 12-02 C3：2→4。排水组数 LANES/RQ：48/2=24 组→64/4=16 组，每像素排水 35→~28 拍；
               // 代价 4 组 requant 乘法核（+4 DSP，C1 释放的预算内）。第 7 轮历史：64 路 RQ=4 时 LUT 42K 可布。
#define CW_MAX 8192
// out_buf 行对齐打包字的最坏块字数：19 行 × 4 字 = 76（wout=10 的 1x1 层），取 80 覆盖
#define OW_MAX 80

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }

// C1：每层一次的 32×32 常量乘法用 32 拍移位加（II=1，三个 1 拍递归），零 DSP、零时序风险；
// 操作数全为引擎内几何量（非负且 < 2^31）。非内联 → HLS 默认共享为单实例，10 处调用 × 34 拍 ≈ 0.2ms/帧。
// （BIND_OP impl=fabric latency=3 在 2020.2 被忽略——HLS 做成单拍 LUT 乘法 10.4ns 超预算，实测放弃。）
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

void conv_engine(ap_uint<256>* in, ap_uint<256>* wp, ap_uint<64>* out,
                 ap_uint<256>* acc_buf, int acc_mode,
                 int cin, int cout, int hin, int win, int hout, int wout,
                 int k, int stride, int pad, int oc_tiles,
                 int has_silu, int zp_in, int zp_mid, int zp_out,
                 int w_off, int p_off) {
#pragma HLS INTERFACE m_axi port=in  offset=slave bundle=gmem0 depth=3328 num_read_outstanding=8 max_read_burst_length=64
// acc_buf 与 in 共 bundle：同一 bundle 的端口适配器参数必须完全一致（HLS 214-215），否则 csynth 拒绝
#pragma HLS INTERFACE m_axi port=acc_buf offset=slave bundle=gmem0 depth=1600 num_read_outstanding=8 max_read_burst_length=64
#pragma HLS INTERFACE m_axi port=wp  offset=slave bundle=gmem1 depth=4608 num_read_outstanding=8 max_read_burst_length=64
#pragma HLS INTERFACE m_axi port=out offset=slave bundle=gmem2 depth=13312 num_write_outstanding=8 max_write_burst_length=64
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
#pragma HLS INTERFACE s_axilite port=return   bundle=ctrl
    ap_int<8> w[LANES][K_MAX];
#pragma HLS ARRAY_PARTITION variable=w complete dim=1
#pragma HLS BIND_STORAGE variable=w type=ram_2p impl=bram
    ap_uint<256> lb[IN_MAX / 32];
#pragma HLS BIND_STORAGE variable=lb type=ram_2p impl=bram
    // 行对齐打包字：每行按 RSo/8 补齐到字边界，写回循环恰好单字读出（无拼接、无双读），
    // 每 bank 相位分离后恰 2 端口（排出 1R+1W、写回 1R）→ 单份存储。
    // 上一版 emit 拼接读第二字使端口需求=3，HLS 复制 2 份且每份 BRAM36 → 4 片/bank 爆 BRAM。
    // 最坏块 19 行 × 4 字 = 76 字 < OW_MAX，64 位宽下每 bank 仍 1 片 BRAM18。
    ap_uint<64> out_buf[LANES][OW_MAX];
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

    // ---- 每层一次的常量：32x32 运行时乘法走 mul32u 移位加（C1），不再占 DSP48、不进关键路径。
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
    const int astep_nres = (int)mul32u(rpb, RSi);   // 非驻留 1x1 的每 ic 步长（字节）
    const int pblk = (int)mul32u(rpb, wout);
    // 3x3 索引增量用的两个每层常量：iy*RSi = oy*stride*RSi + ky*RSi − pad*RSi
    const int padRSi = (int)mul32u(pad, RSi);
    const int sRSi = (int)mul32u(stride, RSi);
    const int nw_row = RSi >> 5;        // 每行 256 位字数（RSi 为 32 倍数）
    const int wrb = RSo >> 3;           // 输出行占 64 位字数

    if (resident) {
        int nw = bytes / 32;
        for (int i = 0; i < nw; i++) {
#pragma HLS PIPELINE II=1
            lb[i] = in[i];
        }
    }
    if (k == 3) {
        for (int r = 0; r < 4; r++) {
#pragma HLS UNROLL
            slot_tag[r] = -1;
        }
    }

    // tile 级增量（C1）：t*P 与 t*LANES*ST 随 tile 累加，不乘；kwbase 为 F1 tile-major 的本 tile 权重字基址
    int tP = 0;
    int tLST = 0;
    int kwbase = w_off >> 5;
    const int cinnw = (int)mul32u(cin, nw_row);   // F4：3x3 行装填总字数 cin*nw_row（每层一次）
    for (int t = 0; t < oc_tiles; t++) {
        // 像素坐标的影子寄存器（C1）：oy*RSi / oy*RSo / oy*stride / oy*stride*RSi。
        // 每 tile 归零（oy 每 tile 从 0 起）；tile 内跨块连续（块首 oy==oy0，块间不重置），
        // 随像素计数器的行回卷同步 +=。
        int oyRSi = 0, oyRSo = 0, oyS = 0, oySRSi = 0;
        // 权重 DDR 布局（12-02 F1）：tile-major [t][k][pcw]——本 tile 的 K*wj 个 256 位字连续，
        // 一个流水环连续读 → m_axi 推断长突发（≤64 字）；原 k-major 每 kk 只读 2 字碎片（板测 NNLS 36 拍/字）。
        // 一个字装 32 个 oc 的同一个 k：字 i → kk = i/wj（wj=2 常量，移位），lane = (i%wj)*32 + b。
        const int K = (k == 3) ? (cin * 9) : cin;
        const int pad_c = oc_tiles * LANES;
        const int pcw = (LANES + 31) & ~31;   // 每 tile 段宽 64B（与导出器 wpad 段宽一致）
        const int wj = pcw / 32;              // 每 tile 段的字数 = 2
        const int kwwords = K * wj;           // 本 tile 权重字数（wj 常量 → 移位）
        for (int i = 0; i < kwwords; i++) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=w inter false
            ap_uint<256> word = wp[kwbase + i];
            const int kk = i >> 1;
            // 按奇偶显式拆 bank 半区：偶字写 bank 0..31、奇字写 bank 32..63，写地址对 i 仿射，
            // HLS 依赖分析可证相邻迭代无依赖（原 w[(i%2)*32+b][i/2] 两下标皆随 i，被保守串行化成 II=31）。
            if ((i & 1) == 0) {
                for (int b = 0; b < 32; b++) {
#pragma HLS UNROLL
                    w[b][kk] = (ap_int<8>)word.range(b * 8 + 7, b * 8);
                }
            } else {
                for (int b = 0; b < 32; b++) {
#pragma HLS UNROLL
                    if (32 + b < LANES) w[32 + b][kk] = (ap_int<8>)word.range(b * 8 + 7, b * 8);
                }
            }
        }
        kwbase += kwwords;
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
                ap_uint<256> lw = wp[p_off / 32 + (3 * pad_c * 4) / 32 + j];
                for (int b = 0; b < 32; b++) {
#pragma HLS UNROLL
                    lut[j * 32 + b] = (ap_int<8>)lw.range(b * 8 + 7, b * 8);
                }
            }
        }

        // F2: oy0/rows 改计数器维护，删 base/wout 与 (n+wout-1)/wout 两个 36 拍 sdiv。
        // 不变量：pblk = rpb*wout ⇒ base 恒为 wout 倍数 ⇒ n = imin(rpb, hout-oy0)*wout，
        // 故 (n+wout-1)/wout == imin(rpb, hout-oy0)（整除恒等）；块尾 oy0 += rows ⇒ oy0 == base/wout。
        int oy0 = 0;
        for (int base = 0; base < P; base += pblk) {
            const int n = imin(pblk, P - base);
            const int rows = imin(rpb, hout - oy0);
            // 块首 oy == oy0 → 影子寄存器直接拷贝，不乘（C1）
            const int oy0RSi = oyRSi;
            const int oy0RSo = oyRSo;
            if (!resident) {
                if (k == 1) {
                    const int nw = (int)mul32u(rows, nw_row);   // (rows*RSi)/32，每块一次
                    const int lw = astep_nres / 32;
                    const int total = (int)mul32u(cin, nw);      // 本块总字数
                    // F5（12-02）：ic 外层并入同一流水（原两层环每 ic 冲刷一次，m_axi 读时延无法重叠）。
                    // 块内 i 计数回卷时源地址跳 (STin>>5)−nw，目的地址跳 lw−nw。
                    int wsrc = oy0RSi / 32;   // (oy0*RSi)/32
                    int wdst = 0;
                    int i = 0;
                    for (int ii = 0; ii < total; ii++) {
#pragma HLS PIPELINE II=1
                        lb[wdst] = in[wsrc];
                        wsrc++; wdst++;
                        if (i == nw - 1) { i = 0; wsrc += (STin >> 5) - nw; wdst += lw - nw; } else { i++; }
                    }
                }
            }
            // F2: oy/ox 随 p 增量维护（块首 ox=0, oy=oy0；ox 到 wout-1 归零并 oy+1），
            // 删每像素 36 拍 sdiv。gp 保留给 acc_buf 寻址。
            // C1: ox*stride 影子 oxS（块首 ox=0 ⇒ 0），与 ox 同步 += stride。
            int oy = oy0;
            int ox = 0;
            int oxS = 0;
            for (int p = 0; p < n; p++) {
                const int gp = base + p;
                if (k == 3 && !resident) {
                    for (int ky = 0; ky < 3; ky++) {
                        int iy = oyS + ky - pad;             // oy*stride + ky − pad（C1）
                        if (iy < 0 || iy >= hin) continue;
                        int slot = iy & 3;
                        if (slot_tag[slot] == iy) continue;
                        slot_tag[slot] = iy;
                        int wsrc = (oySRSi - padRSi + ky * RSi) >> 5;   // (ic*STin + iy*RSi)/32 的 ic=0 值
                        int dst = slot * (CW_MAX / 32);
                        int i = 0;
                        // F4（12-02）：ic 外层并入同一流水，行内块回卷时源跳 (STin>>5)−nw_row、目的连续
                        for (int ii = 0; ii < cinnw; ii++) {
#pragma HLS PIPELINE II=1
                            lb[dst] = in[wsrc];
                            wsrc++; dst++;
                            if (i == nw_row - 1) { i = 0; wsrc += (STin >> 5) - nw_row; } else { i++; }
                        }
                    }
                }
                ap_int<32> acc[LANES];
#pragma HLS ARRAY_PARTITION variable=acc complete
                if (acc_mode == 2) {
                    // 第二次调用：读回第一次的 int32 部分和作初值（每像素 8 个 256 位字，
                    // 8 次读 II=1；只有 2 个 10x10 小层走这条路，端口压力可忽略）。
                    // 索引必须用全局像素号 gp：3x3 按块处理时块内 p 每块都从 0 重来，
                    // 用 p 会反复覆写/读错暂存区前 80 个字（csim 已踩）。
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
                // C1/C2：k=1 与 k=3 统一为一个 MAC 环（KH=KW = k==3?3:1），结构上保证只有 LANES 个 mac_muladd
                //（原两分支各一份、HLS 不复用 → 96 个 DSP）。k=1 时 pad=0/stride=1 ⇒ iy=oy、ix=ox，驻留地址公式与
                // 3×3 完全一致；非驻留 1×1 保留紧凑块布局（ic 步长 astep_nres）。ic*{STin,RSi,astep,KK} 为 flattened
                // 流水内的 1 拍递归（在 (ky,kx)=(KH−1,KW−1) 步进）；iy*RSi = oy*stride*RSi + ky*RSi − pad*RSi 全寄存器。
                const int KH = (k == 3) ? 3 : 1;
                const int KW = KH;
                const int KK = KH * KW;
                int icST = 0;   // ic*STin（驻留）
                int icRS = 0;   // ic*RSi（3×3 非驻留环缓冲）
                int icAS = 0;   // ic*astep_nres（1×1 非驻留紧凑块）
                int icW = 0;    // ic*KK（权重索引）
                for (int ic = 0; ic < cin; ic++) {
                    for (int ky = 0; ky < KH; ky++) {
                        for (int kx = 0; kx < KW; kx++) {
#pragma HLS PIPELINE II=1
                            int iy = oyS + ky - pad;
                            int ix = oxS + kx - pad;
                            ap_int<8> x = (ap_int<8>)zp_in;
                            if (iy >= 0 && iy < hin && ix >= 0 && ix < win) {
                                const int iyRSi = oySRSi - padRSi + ky * RSi;
                                int idx = resident ? (icST + iyRSi + ix)
                                                   : (k == 3 ? (((iy & 3) << 13) + icRS + ix)
                                                             : (icAS + (oyRSi - oy0RSi) + ix));
                                x = (ap_int<8>)lb[idx / 32].range((idx % 32) * 8 + 7, (idx % 32) * 8);
                            }
                            for (int oc = 0; oc < LANES; oc++) {
#pragma HLS UNROLL
                                acc[oc] += w[oc][icW + ky * KW + kx] * x;
                            }
                            if (kx == KW - 1 && ky == KH - 1) { icST += STin; icRS += RSi; icAS += astep_nres; icW += KK; }
                        }
                    }
                }
                // 行对齐字索引：块内行 rbl = oy − oy0，rbl*(RSo>>3) = ((oy−oy0)*RSo)>>3（C1：影子寄存器相减）
                // DEPENDENCE inter false：j 迭代写不同 bank、p 迭代写不同字，迭代间确无依赖——
                // 上一版缺它，HLS 对 RMW 排出保守调度成 II=2。
                const int wi = ((oyRSo - oy0RSo) >> 3) + (ox >> 3);
                const int by = (ox & 7) * 8;
                if (acc_mode == 1) {
                    // 第一次调用：不 requant，把 int32 累加值按 8 lane×32b 打包 256 位字写 DDR
                    for (int g = 0; g < LANES / 8; g++) {
#pragma HLS PIPELINE II=1
                        ap_uint<256> pw;
                        for (int u = 0; u < 8; u++) {
#pragma HLS UNROLL
                            pw.range(u * 32 + 31, u * 32) = (ap_int<32>)acc[g * 8 + u];
                        }
                        acc_buf[(tP + gp) * (LANES / 8) + g] = pw;
                    }
                } else {
                for (int j = 0; j < LANES; j += RQ) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=out_buf inter false
                    for (int u = 0; u < RQ; u++) {
#pragma HLS UNROLL
                        ap_int<8> c = pl_requant(acc[j + u], breg[j + u], pq[j + u], psh[j + u], zp_mid);
                        ap_int<8> v = has_silu ? lut[(int)c + 128] : c;
                        ap_uint<64> cur = out_buf[j + u][wi];
                        cur.range(by + 7, by) = (ap_uint<8>)v;
                        out_buf[j + u][wi] = cur;
                    }
                }
                }
                // F2: 像素计数器步进（像素级无 continue/break，必定执行）
                // C1: 影子寄存器同步步进——行回卷时 oy 侧 += {RSi, RSo, stride, stride*RSi}，ox 侧归零；否则 ox/oxS += stride
                if (ox == wout - 1) {
                    ox = 0; oy = oy + 1;
                    oxS = 0; oyS += stride; oyRSi += RSi; oyRSo += RSo; oySRSi += sRSi;
                } else {
                    ox = ox + 1; oxS += stride;
                }
            }
            // 输出按行写：行对齐存储 → 每输出字恰一次单字读；行尾 padding 与块尾字节清零。
            // acc_mode=1（写部分和）不写 int8 输出。
            const int nwo = RSo / 8;
            if (acc_mode != 1) {
            int ocST = 0;      // oc*ST 增量（C1）
            for (int oc = 0; oc < LANES; oc++) {
                int goc = t * LANES + oc;
                const int goST = tLST + ocST;
                ocST += ST;
                if (goc >= cout) continue;
                int rRSo = 0;  // r*RSo 增量
                int rw = 0;    // r*wout 增量
                int rWRB = 0;  // r*wrb 增量
                for (int r = 0; r < rows; r++) {
                    for (int i = 0; i < nwo; i++) {
#pragma HLS PIPELINE II=1
                        int p0 = rw + i * 8;
                        ap_uint<64> ow = out_buf[oc][rWRB + i];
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
            oy0 += rows;   // F2: 块计数器步进（rows 见块首）
        }
        tP += P;           // C1: tile 级增量
        tLST += LANES * ST;
    }
}
