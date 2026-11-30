// HP 口持续带宽探针。PoC 实测有效带宽仅 ~124MB/s，而单口 64 位 @100MHz 理论 800MB/s，
// 差 6 倍——整网 I/O 地板必须由实测定，不能猜。本核做参数化块拷贝，PS 侧计时。
// 块读 + 块写形成 m_axi 突发推断区（与 v8 胜者版同一手法）。
#include <ap_int.h>
#define BLOCK 64

void bw_probe(ap_uint<256>* src, ap_uint<256>* dst, int nwords) {
#pragma HLS INTERFACE m_axi port=src offset=slave bundle=gmem0 depth=262144 num_read_outstanding=16 max_read_burst_length=64
#pragma HLS INTERFACE m_axi port=dst offset=slave bundle=gmem1 depth=262144 num_write_outstanding=16 max_write_burst_length=64
#pragma HLS INTERFACE s_axilite port=src bundle=ctrl
#pragma HLS INTERFACE s_axilite port=dst bundle=ctrl
#pragma HLS INTERFACE s_axilite port=nwords bundle=ctrl
#pragma HLS INTERFACE s_axilite port=return bundle=ctrl

    ap_uint<256> buf[BLOCK];
#pragma HLS BIND_STORAGE variable=buf type=ram_2p impl=bram
    for (int base = 0; base < nwords; base += BLOCK) {
        for (int i = 0; i < BLOCK; i++) {
#pragma HLS PIPELINE II=1
            buf[i] = src[base + i];
        }
        for (int i = 0; i < BLOCK; i++) {
#pragma HLS PIPELINE II=1
            dst[base + i] = buf[i];
        }
    }
}