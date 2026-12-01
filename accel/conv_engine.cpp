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
#include <ap_int.h>
#include "pl_requant.h"

#define LANES 48
// 48 = 64 的降密度版（第 11 轮）：LANES=64 时 DSP 94%/BRAM 88%/LUT 81% 三重高压，
// 四种布线指令（默认/AggressiveExplore/SpreadLogic_high×2）全部无法收敛（overlap 停 200-800）。
// AR #66314：>80% LUT 极难布线，DSP/BRAM 超占用同样致拥塞——降利用率是唯一结构性解。
// 代价：算力地板 158→211ms，L0 预算仍可达（65% 效率 ≈ 325ms + 胶水 ≈ 400ms < 450ms 门）。
// 注意 LANES=48 非 32 倍数：权重行宽 pcw = ceil(pad_c/32)*32 字节（行尾零填充），
// 载入时 j*32+b >= LANES 的通道守护跳过（DDR 里那些字节是导出器的零填充）。
// K_MAX=2048：w 每银行 2048 字节恰好是 BRAM18 的 2K×9 模式，仍 1 片（2304 会溢出到 2 片，
// 实测多吃 64 片 BRAM18 直接超预算）。cin=256 的 3x3 层（2 个检测头，K=2304）由导出器
// 拆成两次 cin=128 调用 + int32 部分和（acc_mode 1=写部分和 2=读回累加），经 acc_buf 走 DDR。
#define K_MAX 2048
#define IN_MAX 57344
#define PB_MAX 192   // 必须 ≥ 最大 wout(160)：3x3 按整行处理，块不对齐行边界会写错位
#define RQ 2   // 4→2：乘法核 8→4，ab_reg 的 CARRY4 进位链减半（第 9 轮 route 后 WNS −1.253 的病根
               // 是 94% DSP 密度下的进位链拥塞）；排水组数 16→32，3x3 主力层 +1.4%、1x1 小层 +22%，预算内
#define CW_MAX 8192
// out_buf 行对齐打包字的最坏块字数：19 行 × 4 字 = 76（wout=10 的 1x1 层），取 80 覆盖
#define OW_MAX 80

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }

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

    const int P = hout * wout;
    const int RSi = (win + 31) & ~31;
    const int RSo = (wout + 31) & ~31;
    // 入口常量链拆拍：RSi→mul(hin*RSi)→mul(cin*STin)→icmp(resident) 两条 32x32 乘法
    // 串在一拍里是综合关键路径（RSi_reg→icmp −2.1ns，RSi→rpb_reg→mul −1.4ns 同源）。
    // volatile 强制调度器插寄存器边界，每链多一拍、每层调用多 ~6 周期，可忽略。
    volatile int v_stin = hin * RSi;
    const int STin = v_stin;
    const int ST = hout * RSo;
    volatile int v_bytes = cin * STin;
    const int bytes = v_bytes;
    const int resident = bytes <= IN_MAX;
    volatile int v_den = cin * RSi;
    int rpb = imax(1, imin(PB_MAX / wout, IN_MAX / v_den));
    if (k == 3) rpb = 1;
    volatile int v_astep = rpb * RSi;          // 非驻留 1x1 的每 ic 步长（字节）
    const int astep_nres = v_astep;
    volatile int v_pblk = rpb * wout;
    const int pblk = v_pblk;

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

    for (int t = 0; t < oc_tiles; t++) {
        // 权重 DDR 布局：整层 k-major (K, oc_tiles*pcw)，每 tile 行宽 pcw 字节
        // （pad_c 向上对齐 32B；LANES=48 非 32 倍数，行尾零填充到字边界）。
        // 一个 256 位字装 32 个 oc 的同一个 k；j*32+b >= LANES 的通道是零填充，跳过写。
        const int K = cin * k * k;
        const int pad_c = oc_tiles * LANES;
        const int pcw = (LANES + 31) & ~31;   // 每 tile 段宽 64B（与导出器 wpad 段宽一致）
        const int wj = pcw / 32;              // 每 tile 段的字数 = 2
        for (int kk = 0; kk < K; kk++) {
            for (int j = 0; j < wj; j++) {
#pragma HLS PIPELINE II=1
                ap_uint<256> word = wp[w_off / 32 + (kk * oc_tiles + t) * wj + j];
                for (int b = 0; b < 32; b++) {
#pragma HLS UNROLL
                    int lane = j * 32 + b;
                    if (lane < LANES) w[lane][kk] = (ap_int<8>)word.range(b * 8 + 7, b * 8);
                }
            }
        }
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
            if (!resident) {
                if (k == 1) {
                    volatile int v_nw = (rows * RSi) / 32;
                    volatile int v_lw = astep_nres / 32;
                    const int nw = v_nw, lw = v_lw;
                    int wsrc = (oy0 * RSi) / 32;
                    int wdst = 0;
                    for (int ic = 0; ic < cin; ic++) {
                        for (int i = 0; i < nw; i++) {
#pragma HLS PIPELINE II=1
                            lb[wdst + i] = in[wsrc + i];
                        }
                        wsrc += STin / 32;
                        wdst += lw;
                    }
                }
            }
            // F2: oy/ox 随 p 增量维护（块首 ox=0, oy=oy0；ox 到 wout-1 归零并 oy+1），
            // 删每像素 36 拍 sdiv。gp 保留给 acc_buf 寻址。
            int oy = oy0;
            int ox = 0;
            for (int p = 0; p < n; p++) {
                const int gp = base + p;
                if (k == 3 && !resident) {
                    for (int ky = 0; ky < 3; ky++) {
                        int iy = oy * stride + ky - pad;
                        if (iy < 0 || iy >= hin) continue;
                        int slot = iy & 3;
                        if (slot_tag[slot] == iy) continue;
                        slot_tag[slot] = iy;
                        int nw = RSi / 32;
                        for (int ic = 0; ic < cin; ic++) {
                            for (int i = 0; i < nw; i++) {
#pragma HLS PIPELINE II=1
                                lb[slot * (CW_MAX / 32) + ic * nw + i] =
                                    in[(ic * STin + iy * RSi) / 32 + i];
                            }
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
                        ap_uint<256> pw = acc_buf[(t * P + gp) * (LANES / 8) + g];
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
                if (k == 1) {
                    // 地址增量寄存器：原写法每周期算一次 ic*STin 的 32x32 乘法，
                    // 是综合关键路径 RSi_reg→icmp（−2.1ns）的源头；改为每 ic 一次加法
                    // （1 周期 loop-carried recurrence，II=1 不变），功能逐位等价
                    int a = (resident ? oy * RSi : (oy - oy0) * RSi) + ox;
                    const int astep = resident ? STin : astep_nres;
                    for (int ic = 0; ic < cin; ic++) {
#pragma HLS PIPELINE II=1
                        ap_int<8> x = (ap_int<8>)lb[a / 32].range((a % 32) * 8 + 7, (a % 32) * 8);
                        a += astep;
                        for (int oc = 0; oc < LANES; oc++) {
#pragma HLS UNROLL
                            acc[oc] += w[oc][ic] * x;
                        }
                    }
                } else {
                    for (int ic = 0; ic < cin; ic++) {
                        for (int ky = 0; ky < 3; ky++) {
                            for (int kx = 0; kx < 3; kx++) {
#pragma HLS PIPELINE II=1
                                int iy = oy * stride + ky - pad;
                                int ix = ox * stride + kx - pad;
                                ap_int<8> x = (ap_int<8>)zp_in;
                                if (iy >= 0 && iy < hin && ix >= 0 && ix < win) {
                                    int idx = resident ? (ic * STin + iy * RSi + ix)
                                                       : ((iy & 3) * CW_MAX + ic * RSi + ix);
                                    x = (ap_int<8>)lb[idx / 32].range((idx % 32) * 8 + 7, (idx % 32) * 8);
                                }
                                for (int oc = 0; oc < LANES; oc++) {
#pragma HLS UNROLL
                                    acc[oc] += w[oc][ic * 9 + ky * 3 + kx] * x;
                                }
                            }
                        }
                    }
                }
                // 行对齐字索引：块内行 = oy - oy0，行占 RSo/8 字，无新除法（复用已有 oy/ox）。
                // DEPENDENCE inter false：j 迭代写不同 bank、p 迭代写不同字，迭代间确无依赖——
                // 上一版缺它，HLS 对 RMW 排出保守调度成 II=2。
                const int rbl = oy - oy0;
                const int wi = rbl * (RSo >> 3) + (ox >> 3);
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
                        acc_buf[(t * P + gp) * (LANES / 8) + g] = pw;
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
                if (ox == wout - 1) { ox = 0; oy = oy + 1; } else { ox = ox + 1; }
            }
            // 输出按行写：行对齐存储 → 每输出字恰一次单字读；行尾 padding 与块尾字节清零。
            // acc_mode=1（写部分和）不写 int8 输出。
            const int nwo = RSo / 8;
            const int wrb = RSo >> 3;
            if (acc_mode != 1) {
            for (int oc = 0; oc < LANES; oc++) {
                int goc = t * LANES + oc;
                if (goc >= cout) continue;
                for (int r = 0; r < rows; r++) {
                    for (int i = 0; i < nwo; i++) {
#pragma HLS PIPELINE II=1
                        int p0 = r * wout + i * 8;
                        ap_uint<64> ow = out_buf[oc][r * wrb + i];
                        for (int b = 0; b < 8; b++) {
#pragma HLS UNROLL
                            int col = i * 8 + b;
                            if (col >= wout || p0 + b >= n) ow.range(b * 8 + 7, b * 8) = 0;
                        }
                        out[(goc * ST + (oy0 + r) * RSo) / 8 + i] = ow;
                    }
                }
            }
            }
            oy0 += rows;   // F2: 块计数器步进（rows 见块首）
        }
    }
}