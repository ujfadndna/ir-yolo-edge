// ir-yolo-edge 板端解码器 — 与 scripts/decode_ncnn.py 逐步互指（改一处必须同步另一处）。
#include "decode.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace iryl {
namespace {

// decode_ncnn.py::nms 同逻辑（IoU 阈值保留）
std::vector<int> nms(const std::vector<float>& x1, const std::vector<float>& y1,
                     const std::vector<float>& x2, const std::vector<float>& y2,
                     const std::vector<float>& scores, float iou_thr) {
    const std::size_t n = scores.size();
    std::vector<int> order(n);
    for (std::size_t i = 0; i < n; ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(),
              [&scores](int a, int b) { return scores[a] > scores[b]; });
    std::vector<float> area(n);
    for (std::size_t i = 0; i < n; ++i)
        area[i] = std::max(0.0f, x2[i] - x1[i]) * std::max(0.0f, y2[i] - y1[i]);
    std::vector<int> keep;
    std::size_t pos = 0;
    while (pos < order.size()) {
        int i = order[pos];
        keep.push_back(i);
        std::vector<int> rest;
        for (std::size_t k = pos + 1; k < order.size(); ++k) rest.push_back(order[k]);
        std::vector<int> next;
        for (int j : rest) {
            float xx1 = std::max(x1[i], x1[j]);
            float yy1 = std::max(y1[i], y1[j]);
            float xx2 = std::min(x2[i], x2[j]);
            float yy2 = std::min(y2[i], y2[j]);
            float inter = std::max(0.0f, xx2 - xx1) * std::max(0.0f, yy2 - yy1);
            float iou = inter / (area[i] + area[j] - inter + 1e-9f);
            if (iou <= iou_thr) next.push_back(j);
        }
        order = next;
        pos = 0;
    }
    return keep;
}

} // namespace

std::vector<Det> decode(const float* data, int channels, int count,
                        int imgsz, int orig_w, int orig_h,
                        float conf_thres, float iou_thr) {
    // 行指针：row c = data + c*count（与 np p[c] 对齐）
    auto row = [&](int c) -> const float* { return data + static_cast<std::size_t>(c) * count; };

    std::vector<float> x1, y1, x2, y2, sc;
    std::vector<int> cl;
    x1.reserve(count / 16);
    for (int i = 0; i < count; ++i) {
        int best_c = -1;
        float best_s = conf_thres;
        for (int c = 4; c < channels; ++c) {
            float s = row(c)[i];
            if (s > best_s) { best_s = s; best_c = c - 4; }
        }
        if (best_c < 0) continue;
        float cx = row(0)[i], cy = row(1)[i];
        float w = row(2)[i], h = row(3)[i];
        x1.push_back(cx - w / 2);
        y1.push_back(cy - h / 2);
        x2.push_back(cx + w / 2);
        y2.push_back(cy + h / 2);
        sc.push_back(best_s);
        cl.push_back(best_c);
    }

    std::vector<int> keep = nms(x1, y1, x2, y2, sc, iou_thr);

    // letterbox 逆变换（decode_ncnn.py 尾段同式）
    const float r = std::min(static_cast<float>(imgsz) / orig_w,
                             static_cast<float>(imgsz) / orig_h);
    const float padw = (imgsz - orig_w * r) / 2.0f;
    const float padh = (imgsz - orig_h * r) / 2.0f;

    std::vector<Det> out;
    out.reserve(keep.size());
    for (int i : keep) {
        Det d;
        d.x1 = (x1[i] - padw) / r;
        d.y1 = (y1[i] - padh) / r;
        d.x2 = (x2[i] - padw) / r;
        d.y2 = (y2[i] - padh) / r;
        d.conf = sc[i];
        d.cls = cl[i];
        out.push_back(d);
    }
    return out;
}

} // namespace iryl
