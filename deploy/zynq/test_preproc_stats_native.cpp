// preproc_stats 的原生单测（S3，先于实现写）：窗口参数必须与 deploy/pl/ref/preproc_ref.py 的 window_from_stats
// 完全一致，包括恰好 0.5 时取偶数（银行家舍入）的两个用例。
#include "preproc_stats.h"

#include <cstdio>

int main() {
    struct Case { unsigned mn, mx, lo, gain; };
    const Case cases[] = {
        {0, 16383, 0, 4}, {3000, 12000, 3000, 7}, {5000, 5000, 5000, 0}, {10, 73, 10, 0}, {10, 74, 10, 1020},
        {0, 512, 0, 128},    // 65280/512 = 127.5 → 取偶 128
        {0, 1536, 0, 42},    // 65280/1536 = 42.5 → 取偶 42
    };
    for (const Case& c : cases) {
        unsigned lo = 999, gain = 999;
        iryl::window_from_stats(c.mn, c.mx, lo, gain);
        if (lo != c.lo || gain != c.gain) {
            std::printf("FAIL window(%u,%u) got (%u,%u) want (%u,%u)\n", c.mn, c.mx, lo, gain, c.lo, c.gain);
            return 1;
        }
    }
    std::puts("NATIVE_PREPROC_STATS_PASS");
    return 0;
}
