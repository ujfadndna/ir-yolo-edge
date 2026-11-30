// ir-yolo-edge 板端解码器 — scripts/decode_ncnn.py 同逻辑 C++ 实现（单一来源，注释互指）。
// raw: ncnn out0，dims==2 (h=4+nc, w=N)：行 0..3 = cx,cy,w,h（letterbox 网格像素），
//      行 4..4+nc-1 = 各类分数（图内已含 sigmoid）。
#ifndef IR_DECODE_H
#define IR_DECODE_H

#include <vector>

namespace iryl {

struct Det {
    float x1, y1, x2, y2; // 原图像素坐标
    float conf;
    int cls;
};

// data: 行主序 (channels 行 × count 列)；与 decode_ncnn.py decode() 一致
std::vector<Det> decode(const float* data, int channels, int count,
                        int imgsz, int orig_w, int orig_h,
                        float conf_thres = 0.25f, float iou_thr = 0.45f);

} // namespace iryl

#endif // IR_DECODE_H
