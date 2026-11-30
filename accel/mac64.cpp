// 64 路 MAC 骨架时序探针：把 v8 胜者版的 oc 空间展开从 32 路加倍到 64 路，
// 其余结构不动，用来单独回答"64 路在 100MHz / -2 上能不能收时序"。
// 门：WNS >= +0.5ns 才继续写全引擎；>= +1.5ns 才试 128 路。
#include <ap_int.h>
#define OC 64
#define IC 32
#define P 6400
#define BLOCK 32

void mac64(ap_uint<256>* in, ap_int<8>* wt, ap_uint<256>* out) {
#pragma HLS INTERFACE m_axi port=in  offset=slave bundle=gmem0 depth=6400 num_read_outstanding=16 max_read_burst_length=64
#pragma HLS INTERFACE m_axi port=wt  offset=slave bundle=gmem1 depth=2048
#pragma HLS INTERFACE m_axi port=out offset=slave bundle=gmem2 depth=51200 num_write_outstanding=16 max_write_burst_length=64
#pragma HLS INTERFACE s_axilite port=in  bundle=ctrl
#pragma HLS INTERFACE s_axilite port=wt  bundle=ctrl
#pragma HLS INTERFACE s_axilite port=out bundle=ctrl
#pragma HLS INTERFACE s_axilite port=return bundle=ctrl

    ap_int<8> w[OC][IC];
#pragma HLS ARRAY_PARTITION variable=w complete dim=1
#pragma HLS BIND_STORAGE variable=w type=ram_2p impl=bram
    for (int i = 0; i < OC * IC; i++) {
#pragma HLS PIPELINE II=1
        w[i / IC][i % IC] = wt[i];
    }

    for (int base = 0; base < P; base += BLOCK) {
        ap_uint<256> in_buf[BLOCK];
#pragma HLS BIND_STORAGE variable=in_buf type=ram_2p impl=bram
        for (int i = 0; i < BLOCK; i++) {
#pragma HLS PIPELINE II=1
            in_buf[i] = in[base + i];
        }
        ap_uint<256> out_buf[BLOCK * (OC / 8)];
#pragma HLS BIND_STORAGE variable=out_buf type=ram_2p impl=bram
        for (int b = 0; b < BLOCK; b++) {
            ap_int<8> x[IC];
#pragma HLS ARRAY_PARTITION variable=x complete
            for (int ic = 0; ic < IC; ic++) {
#pragma HLS UNROLL
                x[ic] = in_buf[b].range(ic * 8 + 7, ic * 8);
            }
            ap_int<32> acc[OC];
#pragma HLS ARRAY_PARTITION variable=acc complete
            for (int oc = 0; oc < OC; oc++) {
#pragma HLS UNROLL
                acc[oc] = 0;
            }
            for (int ic = 0; ic < IC; ic++) {
#pragma HLS PIPELINE II=1
                for (int oc = 0; oc < OC; oc++) {
#pragma HLS UNROLL
                    acc[oc] += w[oc][ic] * x[ic];
                }
            }
            for (int k = 0; k < OC / 8; k++) {
#pragma HLS UNROLL
                ap_uint<256> ow = 0;
                for (int j = 0; j < 8; j++) {
#pragma HLS UNROLL
                    ow.range(j * 32 + 31, j * 32) = acc[k * 8 + j];
                }
                out_buf[b * (OC / 8) + k] = ow;
            }
        }
        for (int i = 0; i < BLOCK * (OC / 8); i++) {
#pragma HLS PIPELINE II=1
            out[base * (OC / 8) + i] = out_buf[i];
        }
    }
}