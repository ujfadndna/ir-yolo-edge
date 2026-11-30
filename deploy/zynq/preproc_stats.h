// preproc_stats.h — 预处理契约第 3 步「窗口」的板端实现，与 deploy/pl/ref/preproc_ref.py 的 window_from_stats 一致。
// ARM 每帧用上一帧的整帧统计算出 lo / gain，经 AXI GPIO 通道 1 下发给 FPGA；FPGA 在下一帧首拍锁存。
#pragma once

namespace iryl {

// lo = min；range < 64 则 gain = 0；否则 gain = round(65280 / range)，恰好 0.5 时取偶数
inline void window_from_stats(unsigned min14, unsigned max14, unsigned& lo, unsigned& gain) {
    const unsigned range = max14 - min14;
    lo = min14;
    if (range < 64) {
        gain = 0;
        return;
    }
    unsigned q = 65280 / range;
    const unsigned twice = 2 * (65280 % range);
    if (twice > range || (twice == range && (q & 1))) ++q;
    gain = q;
}

// 下发字：[15:0] lo，[31:16] gain
inline unsigned ctrl_word(unsigned lo, unsigned gain) { return ((gain & 0xFFFFu) << 16) | (lo & 0xFFFFu); }

} // namespace iryl
