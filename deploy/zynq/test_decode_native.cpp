// decode.cpp x86 原生单测（板上移植前先在 PC 验证数学，与 scripts/test_decode_ncnn.py 同一套合成用例）
// 构建: g++ -O2 -std=c++14 test_decode_native.cpp decode.cpp -o test_decode_native
// 期望输出: NATIVE_DECODE_PASS
#include "../zynq/decode.h"

#include <cmath>
#include <cstdio>
#include <vector>

int main() {
    // 合成: (10, 2100)，imgsz=320, 原图 1024x768
    // r = min(320/1024, 320/768) = 0.3125; padw = 0, padh = 40
    const int C = 10, N = 2100;
    std::vector<float> raw(C * N, 0.0f);
    auto set = [&](int row, int col, float v) { raw[(size_t)row * N + col] = v; };

    // 锚点 0: 高分同类框 (0.9, cls=1) + 重叠低分框 (0.8, cls=1) → NMS 应只剩前者
    set(0, 0, 160.f); set(1, 0, 200.f); set(2, 0, 64.f); set(3, 0, 64.f); // cx,cy,w,h 网格像素
    set(4 + 1, 0, 0.9f);
    set(0, 1, 160.f); set(1, 1, 200.f); set(2, 1, 60.f); set(3, 1, 60.f);
    set(4 + 1, 1, 0.8f);
    // 锚点 2: 低于 conf 的框（应被过滤）
    set(0, 2, 100.f); set(1, 2, 100.f); set(2, 2, 50.f); set(3, 2, 50.f);
    set(4 + 4, 2, 0.2f);

    auto dets = iryl::decode(raw.data(), C, N, 320, 1024, 768, 0.25f, 0.45f);

    if (dets.size() != 1) { printf("FAIL n=%zu\n", dets.size()); return 1; }
    const auto& d = dets[0];
    // letterbox 逆变换: r=0.3125, padw=0, padh=40
    // x1=(160-32-0)/0.3125=409.6  y1=(200-32-40)/0.3125=409.6
    // x2=(160+32)/0.3125=614.4    y2=(200+32-40)/0.3125=614.4
    const float exp[4] = {409.6f, 409.6f, 614.4f, 614.4f};
    const float got[4] = {d.x1, d.y1, d.x2, d.y2};
    for (int i = 0; i < 4; ++i) {
        if (std::fabs(got[i] - exp[i]) > 0.01f) {
            printf("FAIL coord[%d] got=%.3f exp=%.3f\n", i, got[i], exp[i]);
            return 1;
        }
    }
    if (std::fabs(d.conf - 0.9f) > 1e-4 || d.cls != 1) { printf("FAIL conf/cls\n"); return 1; }
    printf("NATIVE_DECODE_PASS\n");
    return 0;
}
