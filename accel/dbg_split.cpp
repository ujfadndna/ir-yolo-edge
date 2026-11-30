// 诊断：原生跑向量文件的第 idx 条记录，打印 am=1 部分和的引擎值 vs 期望值。
// g++ -O2 -std=c++14 -I/d/Xilinx/Vitis_HLS/2020.2/include accel/dbg_split.cpp build/engine_dbg.o -o build/dbg_split
#include <cstdio>
#include <cstdint>
#include <vector>
#include <ap_int.h>

void conv_engine(ap_uint<256>* in, ap_uint<256>* wp, ap_uint<64>* out,
                 ap_uint<256>* acc_buf, int acc_mode,
                 int cin, int cout, int hin, int win, int hout, int wout,
                 int k, int stride, int pad, int oc_tiles,
                 int has_silu, int zp_in, int zp_mid, int zp_out,
                 int w_off, int p_off);

int main(int argc, char** argv) {
    int target = argc > 1 ? atoi(argv[1]) : 57;
    FILE* f = fopen("build/engine_vectors.bin", "rb");
    if (!f) { perror("open"); return 1; }
    uint32_t n = 0;
    fread(&n, 4, 1, f);
    std::vector<ap_uint<256> > acc_scr(1600);
    for (uint32_t i = 0; i < n; i++) {
        int h[16], sz[3];
        if (fread(h, 4, 16, f) != 16 || fread(sz, 4, 3, f) != 3) { printf("TRUNC\n"); return 1; }
        int nw_in = h[14], am = h[15];
        int nw_wp = sz[0], nw_out = sz[1], p_off = sz[2];
        std::vector<ap_uint<256> > in(nw_in), wp(nw_wp), exp(nw_out);
        std::vector<ap_uint<64> > out(nw_out * 4 + 4);
        if (fread(in.data(), 32, nw_in, f) != (size_t)nw_in ||
            fread(wp.data(), 32, nw_wp, f) != (size_t)nw_wp ||
            fread(exp.data(), 32, nw_out, f) != (size_t)nw_out) { printf("TRUNC2\n"); return 1; }
        if ((int)i == target) {
            printf("REC %u am=%d cin=%d cout=%d %dx%d nw_in=%d nw_wp=%d nw_out=%d p_off=%d\n",
                   i, am, h[0], h[1], h[4], h[5], nw_in, nw_wp, nw_out, p_off);
            conv_engine(in.data(), wp.data(), out.data(), acc_scr.data(), am,
                        h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9],
                        h[10], h[11], h[12], h[13], 0, p_off);
            int bad = 0;
            for (int w = 0; w < nw_out && bad < 3; w++) {
                if (acc_scr[w] != exp[w]) {
                    bad++;
                    printf("word %d: eng=%08x%08x exp=%08x%08x\n", w,
                           (uint32_t)(acc_scr[w].range(63, 32)).to_uint64(),
                           (uint32_t)(acc_scr[w].range(31, 0)).to_uint64(),
                           (uint32_t)(exp[w].range(63, 32)).to_uint64(),
                           (uint32_t)(exp[w].range(31, 0)).to_uint64());
                }
            }
            printf("first-3-mismatch printed; total words=%d\n", nw_out);
            // 再看引擎写了哪些字是非零的
            int nz = 0;
            for (int w = 0; w < 800; w++) if (acc_scr[w] != 0) nz++;
            printf("engine nonzero words: %d/800\n", nz);
            return 0;
        }
    }
    printf("REC %d not found\n", target);
    return 1;
}
