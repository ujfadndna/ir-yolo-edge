// M2a 原型：DSP48E1 int8 双乘打包（共享 x）。证明两件事：
//  (1) 代数无损：w' = w+128, x' = x+128 无符号化后 A = w'_hi·2^16 + w'_lo（24b）、B = x'（18b），
//      P = A·B 的低 16 位 = w'_lo·x'、高 32 位 = w'_hi·x'，精确无借位（w'·x' ≤ 65025 < 2^16）；
//      Σ_k w·x = Σ_k w'·x' − 128·Σ_k w' − 128·Σ_k x' + 16384·K，三项全是精确整数。
//  (2) 综合：每对 lane 一个 25×18 乘法 → DSP48 数 = N/2；累加走 fabric 32b 加法（acc_reg + P_reg 一拍）。
// 对照：scalar_mac（原引擎形：每 lane 一个 mac_muladd）。csim 穷举 65536 组合 + 随机 K=1152；csynth 读 DSP 数。
#include <ap_int.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#ifndef K_LEN
#define K_LEN 1152
#endif
#ifndef PAIRS
#define PAIRS 8
#endif

// 打包内核：PAIRS 对 lane，共享 x[K]；输出每对的两个 int32 精确累加
void mac_pack(const ap_int<8> w_lo[PAIRS][K_LEN], const ap_int<8> w_hi[PAIRS][K_LEN],
              const ap_int<8> x[K_LEN], int acc_lo[PAIRS], int acc_hi[PAIRS]) {
#pragma HLS ARRAY_PARTITION variable=w_lo complete dim=1
#pragma HLS ARRAY_PARTITION variable=w_hi complete dim=1
    int sx = 0;                       // Σ x'（共享）
    int a_lo[PAIRS], a_hi[PAIRS];
#pragma HLS ARRAY_PARTITION variable=a_lo complete
#pragma HLS ARRAY_PARTITION variable=a_hi complete
    for (int p = 0; p < PAIRS; p++) {
#pragma HLS UNROLL
        a_lo[p] = 0; a_hi[p] = 0;
    }
    for (int k = 0; k < K_LEN; k++) {
#pragma HLS PIPELINE II=1
        ap_uint<8> xu = (ap_uint<8>)x[k] + 128u;
        sx += (int32_t)xu;
        for (int p = 0; p < PAIRS; p++) {
#pragma HLS UNROLL
            ap_uint<8> wlu = (ap_uint<8>)w_lo[p][k] + 128u;
            ap_uint<8> whu = (ap_uint<8>)w_hi[p][k] + 128u;
            ap_uint<24> A = ((ap_uint<24>)whu << 16) | (ap_uint<24>)wlu;
            ap_uint<18> B = (ap_uint<18>)xu;
            ap_uint<48> P = A * B;
            a_lo[p] += (int32_t)P.range(15, 0);
            a_hi[p] += (int32_t)P.range(47, 16);
        }
    }
    for (int p = 0; p < PAIRS; p++) {
#pragma HLS UNROLL
        acc_lo[p] = a_lo[p]; acc_hi[p] = a_hi[p];
    }
    // 还原在 tb 做（ccorr 每通道常量折 bias；xcorr = 128·sx 每像素一次）
}

// 对照：原引擎形，每 lane 一个乘累加
void mac_scalar(const ap_int<8> w_lo[PAIRS][K_LEN], const ap_int<8> w_hi[PAIRS][K_LEN],
                const ap_int<8> x[K_LEN], int acc_lo[PAIRS], int acc_hi[PAIRS]) {
#pragma HLS ARRAY_PARTITION variable=w_lo complete dim=1
#pragma HLS ARRAY_PARTITION variable=w_hi complete dim=1
    int a_lo[PAIRS], a_hi[PAIRS];
#pragma HLS ARRAY_PARTITION variable=a_lo complete
#pragma HLS ARRAY_PARTITION variable=a_hi complete
    for (int p = 0; p < PAIRS; p++) {
#pragma HLS UNROLL
        a_lo[p] = 0; a_hi[p] = 0;
    }
    for (int k = 0; k < K_LEN; k++) {
#pragma HLS PIPELINE II=1
        for (int p = 0; p < PAIRS; p++) {
#pragma HLS UNROLL
            a_lo[p] += w_lo[p][k] * x[k];
            a_hi[p] += w_hi[p][k] * x[k];
        }
    }
    for (int p = 0; p < PAIRS; p++) {
#pragma HLS UNROLL
        acc_lo[p] = a_lo[p]; acc_hi[p] = a_hi[p];
    }
}

static long long ref(const ap_int<8>* w, const ap_int<8>* x, int K, int& sw, int& sx) {
    long long s = 0; sw = 0; sx = 0;
    for (int k = 0; k < K; k++) { s += (long long)w[k] * x[k]; sw += (int)w[k] + 128; sx += (int)x[k] + 128; }
    return s;
}

int main(int argc, char** argv) {
    const bool do_exh = (argc < 2) || argv[1][0] == 'e';
    static ap_int<8> wl[PAIRS][K_LEN], wh[PAIRS][K_LEN], x[K_LEN];
    int pl_lo[PAIRS], pl_hi[PAIRS], ps_lo[PAIRS], ps_hi[PAIRS];
    int fails = 0; long long checked = 0;
    // (1) 穷举 w×x（K=1，逐对）：用第 0 列，其余置 zp 等价（x=−128 → x'=0 → 贡献 0 但 Σ 项仍参与，公式仍成立）
    for (int p = 0; p < PAIRS; p++) for (int k = 0; k < K_LEN; k++) { wl[p][k] = -128; wh[p][k] = -128; }
    for (int k = 1; k < K_LEN; k++) x[k] = -128;
    for (int w0 = -128; do_exh && w0 <= 127; w0++) {
        for (int xx = -128; xx <= 127; xx++) {
            for (int p = 0; p < PAIRS; p++) { wl[p][0] = w0; wh[p][0] = (ap_int<8>)(w0 ^ 0x5A); }
            x[0] = (ap_int<8>)xx;
            mac_pack(wl, wh, x, pl_lo, pl_hi);
            int sw, sx; long long r = ref(wl[0], x, K_LEN, sw, sx);
            // 还原：acc' − 128·Sw' − 128·Sx' + 16384·K
            long long lo = (long long)pl_lo[0] - 128LL * sw - 128LL * sx + 16384LL * K_LEN;
            int sw2; long long r2 = ref(wh[0], x, K_LEN, sw2, sx);
            long long hi = (long long)pl_hi[0] - 128LL * sw2 - 128LL * sx + 16384LL * K_LEN;
            checked += 2;
            if (lo != r || hi != r2) { if (fails < 5) printf("EXH FAIL w=%d x=%d lo %lld/%lld hi %lld/%lld\n", w0, xx, lo, r, hi, r2); fails++; }
        }
    }
    printf("exhaustive w×x: %lld checks, %d fails\n", checked, fails);
    // (2) 随机 K=1152，逐对 + 对照 scalar
    srand(1); checked = 0;
    for (int t = 0; t < 200; t++) {
        for (int p = 0; p < PAIRS; p++) for (int k = 0; k < K_LEN; k++) { wl[p][k] = (ap_int<8>)(rand() % 256 - 128); wh[p][k] = (ap_int<8>)(rand() % 256 - 128); }
        for (int k = 0; k < K_LEN; k++) x[k] = (ap_int<8>)(rand() % 256 - 128);
        mac_pack(wl, wh, x, pl_lo, pl_hi);
        mac_scalar(wl, wh, x, ps_lo, ps_hi);
        int swl, swh, sx1, sx2;
        for (int p = 0; p < PAIRS; p++) {
            long long rl = ref(wl[p], x, K_LEN, swl, sx1);
            long long rh = ref(wh[p], x, K_LEN, swh, sx2);
            long long lo = (long long)pl_lo[p] - 128LL * swl - 128LL * sx1 + 16384LL * K_LEN;
            long long hi = (long long)pl_hi[p] - 128LL * swh - 128LL * sx2 + 16384LL * K_LEN;
            checked += 4;
            if (lo != rl || hi != rh) { if (fails < 10) printf("RAND FAIL t=%d p=%d lo %lld/%lld hi %lld/%lld\n", t, p, lo, rl, hi, rh); fails++; }
            if (ps_lo[p] != (int32_t)rl || ps_hi[p] != (int32_t)rh) { if (fails < 10) printf("SCALAR FAIL t=%d p=%d\n", t, p); fails++; }
        }
    }
    printf("random K=%d × 200: %lld checks, total fails %d\n", K_LEN, checked, fails);
    printf(fails == 0 ? "MAC_PACK_PASS\n" : "MAC_PACK_FAIL\n");
    return fails ? 1 : 0;
}
