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

#define LANES 64
// K_MAX=1152（cin≤128 的 3x3）：w[64][2304] 每 bank 2304B 超 BRAM18 的 2KB 要两片，
// 实测吃 128 个 BRAM18 直接超预算。降到 1152 后每 bank 一片，省 64 个。
// cin=256 的 3x3 层（2 个检测头）由导出器拆成两次调用 + int32 部分和累加。
#define K_MAX 2304
#define IN_MAX 57344
#define PB_MAX 192   // 必须 ≥ 最大 wout(160)：3x3 按整行处理，块不对齐行边界会写错位
#define RQ 8
#define CW_MAX 8192

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }

void conv_engine(ap_uint<256>* in, ap_uint<256>* wp, ap_uint<64>* out,
                 int cin, int cout, int hin, int win, int hout, int wout,
                 int k, int stride, int pad, int oc_tiles,
                 int has_silu, int zp_in, int zp_mid, int zp_out,
                 int w_off, int p_off) {
#pragma HLS INTERFACE m_axi port=in  offset=slave bundle=gmem0 depth=3328 num_read_outstanding=8 max_read_burst_length=64
#pragma HLS INTERFACE m_axi port=wp  offset=slave bundle=gmem1 depth=4608 num_read_outstanding=8 max_read_burst_length=64
#pragma HLS INTERFACE m_axi port=out offset=slave bundle=gmem2 depth=13312 num_write_outstanding=8 max_write_burst_length=64
#pragma HLS INTERFACE s_axilite port=in    bundle=ctrl
#pragma HLS INTERFACE s_axilite port=wp    bundle=ctrl
#pragma HLS INTERFACE s_axilite port=out   bundle=ctrl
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
    // 64 位打包字 + 读改写（RMW）：排出阶段对每个 bank 恰好 1 读 + 1 写，RAM_2P BRAM 两端口正好够，
    // 写回循环按整字读出直接进 gmem2。上一版把 out_buf 按字节摊成 512 个 LUTRAM bank，
    // 字节级读出的 512:1 大 mux 吃掉 62K LUT 直接爆板（实测 103K/53.2K）；
    // 64 bank × 24 字 × 64b = 12KB，每 bank 一片 BRAM18，共 64 片。
    ap_uint<64> out_buf[LANES][PB_MAX / 8];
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
    const int STin = hin * RSi;
    const int ST = hout * RSo;
    const int bytes = cin * STin;
    const int resident = bytes <= IN_MAX;
    int rpb = imax(1, imin(PB_MAX / wout, IN_MAX / (cin * RSi)));
    if (k == 3) rpb = 1;
    const int pblk = rpb * wout;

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
        // 权重 DDR 布局：整层 k-major (K, oc_tiles*LANES)，一个字装 32 个 oc 的同一个 k
        const int K = cin * k * k;
        for (int kk = 0; kk < K; kk++) {
            for (int j = 0; j < LANES / 32; j++) {
#pragma HLS PIPELINE II=1
                ap_uint<256> word = wp[w_off / 32 + (kk * oc_tiles + t) * (LANES / 32) + j];
                for (int b = 0; b < 32; b++) {
#pragma HLS UNROLL
                    w[j * 32 + b][kk] = (ap_int<8>)word.range(b * 8 + 7, b * 8);
                }
            }
        }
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
                ap_uint<256> lw = wp[p_off / 32 + (3 * pad_c * 4) / 32 + j];
                for (int b = 0; b < 32; b++) {
#pragma HLS UNROLL
                    lut[j * 32 + b] = (ap_int<8>)lw.range(b * 8 + 7, b * 8);
                }
            }
        }

        for (int base = 0; base < P; base += pblk) {
            const int n = imin(pblk, P - base);
            const int oy0 = base / wout;
            const int rows = (n + wout - 1) / wout;
            if (!resident) {
                if (k == 1) {
                    int nw = (rows * RSi) / 32;
                    for (int ic = 0; ic < cin; ic++) {
                        for (int i = 0; i < nw; i++) {
#pragma HLS PIPELINE II=1
                            lb[ic * ((rpb * RSi) / 32) + i] = in[(ic * STin + oy0 * RSi) / 32 + i];
                        }
                    }
                }
            }
            for (int p = 0; p < n; p++) {
                const int gp = base + p;
                const int oy = gp / wout;
                const int ox = gp - oy * wout;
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
                for (int oc = 0; oc < LANES; oc++) {
#pragma HLS UNROLL
                    acc[oc] = 0;
                }
                if (k == 1) {
                    for (int ic = 0; ic < cin; ic++) {
#pragma HLS PIPELINE II=1
                        int idx = resident ? (ic * STin + oy * RSi + ox)
                                           : (ic * (rpb * RSi) + (oy - oy0) * RSi + ox);
                        ap_int<8> x = (ap_int<8>)lb[idx / 32].range((idx % 32) * 8 + 7, (idx % 32) * 8);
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
                const int wi = p >> 3;
                const int by = (p & 7) * 8;
                for (int j = 0; j < LANES; j += RQ) {
#pragma HLS PIPELINE II=1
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
            // 输出按行写：每 oc 每行 RSo/8 个 64 位字。行起点不对齐 8 字节时一个输出字
            // 跨缓冲里相邻两个字（w0/w1），按 off 做字节旋转；无效字节（行尾 padding 与块尾）
            // 清零。同一 bank 读 w0/w1 各一次，RAM_2P 两端口正好。
            const int nwo = RSo / 8;
            for (int oc = 0; oc < LANES; oc++) {
                int goc = t * LANES + oc;
                if (goc >= cout) continue;
                for (int r = 0; r < rows; r++) {
                    for (int i = 0; i < nwo; i++) {
#pragma HLS PIPELINE II=1
                        int p0 = r * wout + i * 8;
                        int w0 = p0 >> 3;
                        // 行尾 padding 的字可能越过 n 甚至缓冲末尾，钳到合法范围；
                        // 越界字节反正会被下面的 mask 清零，读到什么无所谓
                        const int NWB = PB_MAX / 8;
                        if (w0 > NWB - 1) w0 = NWB - 1;
                        int w1 = (w0 + 1 > NWB - 1) ? NWB - 1 : w0 + 1;
                        int off = p0 & 7;
                        ap_uint<64> wa = out_buf[oc][w0];
                        ap_uint<64> wb = out_buf[oc][w1];
                        ap_uint<64> ow = 0;
                        for (int b = 0; b < 8; b++) {
#pragma HLS UNROLL
                            int sb = off + b;
                            ap_uint<8> v = (sb < 8) ? (ap_uint<8>)wa.range(sb * 8 + 7, sb * 8)
                                                    : (ap_uint<8>)wb.range((sb - 8) * 8 + 7, (sb - 8) * 8);
                            int col = i * 8 + b;
                            if (col >= wout || p0 + b >= n) v = 0;
                            ow.range(b * 8 + 7, b * 8) = v;
                        }
                        out[(goc * ST + (oy0 + r) * RSo) / 8 + i] = ow;
                    }
                }
            }
        }
    }
}