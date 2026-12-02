// conv_engine 的 csim 对拍：读 scripts/gen_engine_vectors.py 导出的逐层向量，逐位比对。
// 向量来自模拟器跑真实图片的中间张量，所以这是整网级联下的逐层对拍。
// v2：头部 15→16 整数（h[15]=acc_mode）。acc_mode=1 的记录 out 槽存的是期望的 int32 部分和，
// acc_mode=2 的记录在比对前把上一次写进 acc 暂存区的部分和读回（驱动/板上同一物理区）。
#include <cstdio>
#include <cstdint>
#include <vector>
#include <map>
#include <ap_int.h>

void conv_engine(ap_uint<256>* in, ap_uint<256>* wp, ap_uint<64>* out,
                 ap_uint<256>* acc_buf, int acc_mode,
                 int cin, int cout, int hin, int win, int hout, int wout,
                 int k, int stride, int pad, int oc_tiles,
                 int has_silu, int zp_in, int zp_mid, int zp_out,
                 int w_off, int p_off,
                 int mode, int nwords, int za, int zb, int Ma, int Mb, int ls, int zo);

int main() {
    setvbuf(stdout, NULL, _IONBF, 0);
    FILE* f = fopen("build/engine_vectors.bin", "rb");
    if (!f) f = fopen("D:/Yolo_Red/build/engine_vectors.bin", "rb");
    if (!f) { perror("open vectors"); return 1; }
    uint32_t n = 0;
    if (fread(&n, 4, 1, f) != 1) { printf("READ_FAIL\n"); return 1; }
    int total_err = 0, layers = 0, total_elems = 0;
    std::vector<ap_uint<256> > acc_scr(1600);   // acc_mode!=0 共用的 DDR 暂存区
    for (uint32_t i = 0; i < n; i++) {
        int h[16], sz[3];
        if (fread(h, 4, 16, f) != 16 || fread(sz, 4, 3, f) != 3) { printf("TRUNC_HDR %u\n", i); return 1; }
        int cin = h[0], cout = h[1], hin = h[2], win = h[3], hout = h[4], wout = h[5];
        int k = h[6], stride = h[7], pad = h[8], tiles = h[9], silu = h[10];
        int zi = h[11], zm = h[12], zo = h[13], nw_in = h[14], acc_mode = h[15];
        int nw_wp = sz[0], nw_out = sz[1], p_off = sz[2];
        std::vector<ap_uint<256> > in(nw_in), wp(nw_wp), exp(nw_out);
        std::vector<ap_uint<64> > out(nw_out * 4);
        if (fread(in.data(), 32, nw_in, f) != (size_t)nw_in ||
            fread(wp.data(), 32, nw_wp, f) != (size_t)nw_wp ||
            fread(exp.data(), 32, nw_out, f) != (size_t)nw_out) { printf("TRUNC_DATA %u\n", i); return 1; }
        conv_engine(in.data(), wp.data(), out.data(), acc_scr.data(), acc_mode,
                    cin, cout, hin, win, hout, wout, k, stride, pad, tiles, silu, zi, zm, zo, 0, p_off, 0, 0, 0, 0, 0, 0, 0, 0);
        int err = 0, first = -1, elems;
        if (acc_mode == 1) {
            // out 不写；比 acc 暂存区（256 位字，每字 8 lane 的 int32）
            for (int w = 0; w < nw_out; w++)
                if (acc_scr[w] != exp[w]) { if (first < 0) first = w; err++; }
            elems = nw_out * 8;
        } else {
            int rs = (wout + 31) & ~31;
            for (int oc = 0; oc < cout; oc++)
                for (int r = 0; r < hout; r++)
                    for (int c = 0; c < wout; c++) {
                        int idx = (oc * hout + r) * rs + c;
                        int8_t g = (int8_t)out[idx / 8].range((idx % 8) * 8 + 7, (idx % 8) * 8);
                        int8_t e = (int8_t)exp[idx / 32].range((idx % 32) * 8 + 7, (idx % 32) * 8);
                        if (g != e) { if (first < 0) first = idx; err++; }
                    }
            elems = cout * hout * wout;
        }
        total_err += err; layers++; total_elems += elems;
        printf("LAYER %2u k%d s%d cin=%3d cout=%3d %3dx%-3d tiles=%d silu=%d am=%d ERR=%d/%d%s\n",
               i, k, stride, cin, cout, hout, wout, tiles, silu, acc_mode, err, elems,
               err ? "  <== FAIL" : "");
        if (err && first >= 0) printf("   first idx=%d\n", first);
    }
    fclose(f);
    printf("ENGINE_CSIM_ERR=%d / %d  layers=%d\n", total_err, total_elems, layers);
    printf(total_err ? "ENGINE_CSIM_FAIL\n" : "ENGINE_CSIM_PASS\n");
    return total_err ? 1 : 0;
}
