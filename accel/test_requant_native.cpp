// pl_requant.h 的原生对拍：读 scripts/gen_requant_vectors.py 生成的向量，逐位比对。
// 编译（Git Bash）:
//   g++ -O2 -std=c++14 -I/d/Xilinx/Vitis_HLS/2020.2/include -Iaccel \
//       accel/test_requant_native.cpp -o build/test_requant && build/test_requant
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include "pl_requant.h"

int main() {
    FILE* f = fopen("build/requant_vectors.bin", "rb");
    if (!f) { perror("open vectors"); return 1; }
    uint32_t n = 0;
    if (fread(&n, 4, 1, f) != 1) { printf("READ_FAIL\n"); return 1; }
    int err = 0, first = -1;
    for (uint32_t i = 0; i < n; i++) {
        int32_t acc, bias, q31, shift, zp; uint8_t exp;
        if (fread(&acc, 4, 1, f) != 1 || fread(&bias, 4, 1, f) != 1 || fread(&q31, 4, 1, f) != 1
            || fread(&shift, 4, 1, f) != 1 || fread(&zp, 4, 1, f) != 1 || fread(&exp, 1, 1, f) != 1) {
            printf("TRUNCATED at %u\n", i); return 1;
        }
        int8_t got = (int8_t)pl_requant(acc, bias, q31, shift, zp);
        if ((uint8_t)got != exp) {
            if (first < 0) {
                first = (int)i;
                printf("FIRST_MISMATCH i=%u acc=%d bias=%d q31=%d shift=%d zp=%d exp=%d got=%d\n",
                       i, acc, bias, q31, shift, zp, (int8_t)exp, got);
            }
            err++;
        }
    }
    fclose(f);
    printf("REQUANT_ERR=%d / %u\n", err, n);
    printf(err ? "REQUANT_NATIVE_FAIL\n" : "REQUANT_NATIVE_PASS\n");
    return err ? 1 : 0;
}