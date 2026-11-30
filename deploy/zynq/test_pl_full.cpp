// 板端整网对拍：读 letterbox RGB → PlFull（63 卷积走 PL + ARM 胶水 + ARM 尾部）→ 写 out0。
// 用法: ./test_pl_full <blob> <ops> <case_dir> <out_dir>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include "pl_full.h"

int main(int argc, char** argv) {
    if (argc < 5) { printf("usage: test_pl_full blob ops case_dir out_dir\n"); return 1; }
    PlFull pf;
    if (!pf.init(argv[1], argv[2])) { printf("INIT_FAIL %s\n", pf.err.c_str()); return 1; }
    printf("INIT_OK convs=%zu ops=%zu\n", pf.n_convs(), pf.n_ops());
    std::ifstream mf(std::string(argv[3]) + "/manifest.txt");
    std::string line;
    int n = 0, fail = 0;
    double sum_conv = 0, sum_glue = 0, sum_tail = 0, sum_quant = 0;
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
        if (!pf.run(rgb.data(), out0.data())) { printf("RUN_FAIL %s\n", pf.err.c_str()); fail++; continue; }
        std::string op = std::string(argv[4]) + "/" + stem + ".out0.bin";
        FILE* g = fopen(op.c_str(), "wb");
        if (!g) { printf("WRITE_FAIL %s\n", op.c_str()); fail++; continue; }
        fwrite(out0.data(), 4, out0.size(), g); fclose(g);
        double total = pf.quant_ms + pf.conv_ms + pf.glue_ms + pf.tail_ms;
        printf("CASE %s quant=%.2f conv=%.2f glue=%.2f tail=%.2f total=%.2f ms calls=%d\n",
               stem.c_str(), pf.quant_ms, pf.conv_ms, pf.glue_ms, pf.tail_ms, total, pf.conv_calls);
        sum_quant += pf.quant_ms; sum_conv += pf.conv_ms; sum_glue += pf.glue_ms; sum_tail += pf.tail_ms;
        n++;
    }
    if (n) printf("AVG_MS quant=%.2f conv=%.2f glue=%.2f tail=%.2f total=%.2f  FPS=%.2f\n",
                  sum_quant / n, sum_conv / n, sum_glue / n, sum_tail / n,
                  (sum_quant + sum_conv + sum_glue + sum_tail) / n,
                  1000.0 * n / (sum_quant + sum_conv + sum_glue + sum_tail));
    printf(fail ? "PLFULL_BOARD_FAIL\n" : "PLFULL_BOARD_RUN_OK\n");
    pf.close();
    return fail ? 1 : 0;
}