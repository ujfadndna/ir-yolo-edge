// pl_full 的 x86 原生整网测试（板子缺席时的 S5 去风险）：
// conv 用与 RTL 同源的 accel/pl_requant.h（Vitis HLS ap_int 头在 g++ 下原生可用），
// 数学口径 = 模拟器（引擎↔模拟器逐位等价已由 65 层 csim 实证）。
// 验证对象：编排器 ops 走查顺序、arena 地址规划、glue（add/concat/maxpool/resize）、
//           量化（rgb→int8）、tail（DFL/dist2bbox/sigmoid）、blob/ops 格式一致性。
// 对拍：输出 .out0.bin 交 scripts/check_pl_full.py 与模拟器 golden .npy 比对。
// 编译（Git Bash）:
//   g++ -O2 -std=c++14 -DPLFULL_NATIVE_MOCK -I deploy/zynq -I accel \
//       -I /d/Xilinx/Vitis_HLS/2020.2/include \
//       deploy/zynq/test_pl_full_native.cpp deploy/zynq/pl_full.cpp \
//       -o build/native-tests/test_pl_full_native.exe
// 运行:
//   build/native-tests/test_pl_full_native.exe build/pl_blob.bin build/pl_ops.bin \
//       build/plfull_case build/plfull_native
// 对拍:
//   python scripts/check_pl_full.py --board build/plfull_native --out docs/metrics/metrics_pl_full_native.json
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <ctime>
#include "pl_full.h"
#include "pl_requant.h"

extern int plfull_dump_after_op;
extern const char* plfull_dump_path;

// 与 python zlib.crc32 同款（IEEE 802.3），用于逐算子 act 区对拍
unsigned int plfull_crc32(const unsigned char* p, size_t n) {
    static unsigned int tab[256];
    static int init = 0;
    if (!init) {
        for (unsigned int i = 0; i < 256; i++) {
            unsigned int c = i;
            for (int j = 0; j < 8; j++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            tab[i] = c;
        }
        init = 1;
    }
    unsigned int c = 0xFFFFFFFFu;
    for (size_t k = 0; k < n; k++) c = tab[(c ^ p[k]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// 权重/参数块布局（accel/conv_engine.cpp ↔ scripts/pl_int8_sim.py _conv ↔ scripts/pl_quant_export.py）：
//   权重 12-02 M3 k 组布局：tile 块 [KG][LANES][4]，元素 (ki, oc) 字节地址 =
//                w_off + (oc/lanes)*wstride + kg(ki)*lanes*4 + (oc%lanes)*4 + j(ki)，wstride = KG*lanes*4；
//                k=1：kg=ki>>2、j=ki&3；k=3：ic=ki/9、tap=ki%9，kg=ic*3+tap/3、j=tap%3（j=3 为无效槽）。
//   参数块每记录连续（pad_c = oc_tiles*lanes）：bias int32[pad_c] 在 pb+0、q31 int32[pad_c] 在 pb+4*pad_c、
//                shift int32[pad_c] 在 pb+8*pad_c、lut int8[256] 在 pb+12*pad_c（索引 bias/q31/shift[oc]、lut[c+128]）。
//   lanes 必须取表里的 pf.lanes（64）：曾硬编码 48 → 参数块步距错位、原生回归 mAP 0（板端不经 mock，故未暴露）。
// mock 部分和与引擎 256b 字打包不同（int32[(oc*hout+oy)*wout+ox]），mode1/mode2 两侧同为 mock，自洽即可。
void plfull_mock_conv(PlFull& pf, const PlConv& p) {    const PlTensor& TI = pf.tens[p.in_tid];
    const PlTensor& TO = pf.tens[p.out_tid];
    {
        static int dbg_n = 0;
        if (dbg_n < 3)
            fprintf(stderr, "MOCKCONV %d in_tid=%d out_tid=%d TI.addr=%u TO.addr=%u TI.pstride=%u TO.pstride=%d w_off=%d param_off=%d am=%d\n",
                    dbg_n++, p.in_tid, p.out_tid, TI.addr, TO.addr, TI.pstride, TO.pstride, p.w_off, p.param_off, p.acc_mode);
    }
    const uint8_t* in = pf.arena + pf.act_base + TI.addr
                      + (uint32_t)p.src_ch_off * (uint32_t)TI.pstride;
    uint8_t* out = pf.arena + pf.act_base + TO.addr;
    const uint8_t* wp = pf.arena + p.w_off;
    const uint8_t* pb = pf.arena + pf.param_blob_off + p.param_off;
    const int LANES = pf.lanes;
    const int pad_c = p.oc_tiles * LANES;
    const int* bias = (const int*)(pb);
    const int* q31 = (const int*)(pb + 4 * pad_c);
    const int* shift = (const int*)(pb + 8 * pad_c);
    const int8_t* lut = (const int8_t*)(pb + 12 * pad_c);  // bias/q31/shift 之后恰是 256 项 LUT
    int32_t* partial = (int32_t*)(pf.arena + pf.act_base + (uint32_t)p.acc_off);

    for (int oc = 0; oc < p.cout; oc++) {
        for (int oy = 0; oy < p.hout; oy++) {
            for (int ox = 0; ox < p.wout; ox++) {
                long long acc = (p.acc_mode == 2)
                    ? (long long)partial[(oc * p.hout + oy) * p.wout + ox] : 0;
                for (int ic = 0; ic < p.cin; ic++) {
                    const uint8_t* irow = in + (size_t)ic * TI.pstride;
                    for (int ky = 0; ky < p.k; ky++) {
                        int iy = oy * p.stride + ky - p.pad;
                        for (int kx = 0; kx < p.k; kx++) {
                            int ix = ox * p.stride + kx - p.pad;
                            int x = (iy >= 0 && iy < TI.h && ix >= 0 && ix < TI.w)
                                  ? (int)(int8_t)irow[iy * TI.rs + ix]
                                  : (int)(int8_t)(uint8_t)p.z_in;  // 补边 = zp_in（引擎同款）
                            // 12-02 M3 k 组布局：tile 块 [KG][LANES][4]，元素 (ki, oc) 在
                            // w_off + (oc/lanes)*wstride + kg(ki)*LANES*4 + (oc%lanes)*4 + j(ki)
                            int ki = ic * p.k * p.k + ky * p.k + kx;
                            int kg, jj;
                            if (p.k == 1) { kg = ki >> 2; jj = ki & 3; }
                            else { int kk_i = ki / 9, tap = ki % 9; kg = kk_i * 3 + tap / 3; jj = tap % 3; }
                            const int KG = (p.k == 1) ? ((p.cin + 3) / 4) : (p.cin * 3);
                            const size_t wstride = (size_t)KG * pf.lanes * 4;
                            acc += (long long)(int8_t)wp[(size_t)(oc / pf.lanes) * wstride + (size_t)kg * pf.lanes * 4
                                                       + (size_t)(oc % pf.lanes) * 4 + jj] * x;
                        }
                    }
                }
                int32_t acc32 = (acc > 2147483647LL) ? 2147483647 : ((acc < -2147483648LL) ? (-2147483647 - 1) : (int32_t)acc);
                if (p.acc_mode == 1) {
                    partial[(oc * p.hout + oy) * p.wout + ox] = acc32;
                    continue;
                }
                int8_t c = pl_requant(acc32, bias[oc], q31[oc], shift[oc], p.z_mid);
                int8_t v = p.has_silu ? lut[(int)c + 128] : c;
                out[(size_t)oc * TO.pstride + oy * TO.rs + ox] = (uint8_t)v;
            }
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 5) { printf("usage: test_pl_full_native blob ops case_dir out_dir [max_cases=0] [dump_act=]\n"); return 1; }
    PlFull pf;
    if (!pf.init(argv[1], argv[2])) { printf("INIT_FAIL %s\n", pf.err.c_str()); return 1; }
    printf("INIT_OK convs=%zu ops=%zu\n", pf.n_convs(), pf.n_ops());
    int max_cases = argc > 5 ? atoi(argv[5]) : 0;
    const char* dump_act = argc > 6 ? argv[6] : "";
    plfull_dump_path = dump_act;
    plfull_dump_after_op = argc > 7 ? atoi(argv[7]) : -1;
    std::ifstream mf(std::string(argv[3]) + "/manifest.txt");
    std::string line;
    int n = 0, fail = 0;
    double sum_q = 0, sum_c = 0, sum_g = 0, sum_t = 0;
    while (std::getline(mf, line)) {
        if (line.empty()) continue;
        std::istringstream ss(line);
        std::string stem; int W, H; ss >> stem >> W >> H;
        std::string rp = std::string(argv[3]) + "/" + stem + ".rgb";
        FILE* f = fopen(rp.c_str(), "rb");
        if (!f) { printf("MISSING %s\n", rp.c_str()); fail++; continue; }
        std::vector<uint8_t> rgb(320 * 320 * 3);
        if (fread(rgb.data(), 1, rgb.size(), f) != rgb.size()) { printf("SHORT %s\n", stem.c_str()); fclose(f); fail++; continue; }
        fclose(f);
        std::vector<float> out0(5 * 2100);
        clock_t t0 = clock();
        if (!pf.run(rgb.data(), out0.data())) { printf("RUN_FAIL %s\n", pf.err.c_str()); fail++; continue; }
        double wall = double(clock() - t0) / CLOCKS_PER_SEC * 1000.0;
        std::string op = std::string(argv[4]) + "/" + stem + ".out0.bin";
        FILE* g = fopen(op.c_str(), "wb");
        if (!g) { printf("WRITE_FAIL %s\n", op.c_str()); fail++; continue; }
        fwrite(out0.data(), 4, out0.size(), g); fclose(g);
        printf("CASE %s quant=%.1f conv=%.1f glue=%.1f tail=%.1f wall=%.0f ms calls=%d\n",
               stem.c_str(), pf.quant_ms, pf.conv_ms, pf.glue_ms, pf.tail_ms, wall, pf.conv_calls);
        sum_q += pf.quant_ms; sum_c += pf.conv_ms; sum_g += pf.glue_ms; sum_t += pf.tail_ms;
        n++;
        if (max_cases && n >= max_cases) {
            // dump_after_op 模式下 run() 循环里已 dump 过，不能再被跑完的状态覆盖
            if (dump_act[0] && plfull_dump_after_op < 0) {
                FILE* d = fopen(dump_act, "wb");
                fwrite(pf.act_ptr(), 1, 0x1000000 - pf.act_base_addr(), d);
                fclose(d);
            }
            break;
        }
    }
    if (n) printf("AVG_MS quant=%.1f conv=%.1f glue=%.1f tail=%.1f\n", sum_q / n, sum_c / n, sum_g / n, sum_t / n);
    printf(fail ? "PLFULL_NATIVE_FAIL\n" : "PLFULL_NATIVE_RUN_OK\n");
    pf.close();
    return fail ? 1 : 0;
}
