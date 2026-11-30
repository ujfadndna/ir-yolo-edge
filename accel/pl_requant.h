// int32 累加值 → int8 码的定点排出，与 scripts/plq.py 逐位一致。
// 全整数路径，无浮点。激活 zp 的修正已离线折进 bias_eff 与 zp_out，所以这里与 zp=0 时同形。
// 三个易错点（都踩过）：
//   1) srdhmul 的除法必须向零截断（C 语义），不是 floor——负数近零时差一个码；
//   2) 左移要 int32 饱和，不能溢出；
//   3) RoundingDivideByPOT 的负数阈值要 +1，右移是算术移位。
#ifndef PL_REQUANT_H
#define PL_REQUANT_H
#include <ap_int.h>

static const ap_int<64> I32MAX = 2147483647;
static const ap_int<64> I32MIN = -2147483648;

static inline ap_int<32> pl_sat32(ap_int<64> v) {
    if (v > I32MAX) v = I32MAX;
    if (v < I32MIN) v = I32MIN;
    return (ap_int<32>)v;
}

static inline ap_int<8> pl_requant(ap_int<32> acc, ap_int<32> bias,
                                  ap_int<32> q31, ap_int<32> shift, ap_int<32> zp_out) {
    ap_int<32> x = pl_sat32((ap_int<64>)acc + (ap_int<64>)bias);
    int ls = shift > 0 ? (int)shift : 0;
    int rs = shift < 0 ? (int)(-shift) : 0;
    ap_int<32> xs = pl_sat32((ap_int<64>)x << ls);
    ap_int<64> ab = (ap_int<64>)xs * (ap_int<64>)q31;
    ap_int<64> nudge = (ab >= 0) ? (ap_int<64>)(1 << 30) : (ap_int<64>)(1 - (1 << 30));
    ap_int<64> num = ab + nudge;
    ap_int<64> absnum = num < 0 ? (ap_int<64>)(-num) : num;
    ap_int<64> mag = absnum >> 31;
    ap_int<32> h = pl_sat32(num >= 0 ? mag : (ap_int<64>)(-mag));
    ap_int<32> r;
    if (rs > 0) {
        ap_int<64> mask = ((ap_int<64>)1 << rs) - 1;
        ap_int<32> rem = h & (ap_int<32>)mask;
        ap_int<32> thr = (ap_int<32>)(mask >> 1) + (h < 0 ? 1 : 0);
        r = (h >> rs) + (rem > thr ? 1 : 0);
    } else {
        r = h;
    }
    ap_int<64> o = (ap_int<64>)r + (ap_int<64>)zp_out;
    if (o > 127) o = 127;
    if (o < -128) o = -128;
    return (ap_int<8>)o;
}
#endif