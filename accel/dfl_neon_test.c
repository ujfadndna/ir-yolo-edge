// DFL NEON 差分测试：同一组 logits，标量（原 tail 代码）vs NEON，定位不一致来源。
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <arm_neon.h>
static inline float32x4_t plf_exp_q(float32x4_t x) {
    const float32x4_t LOG2E = vdupq_n_f32(1.4426950408889634f), ONE = vdupq_n_f32(1.f);
    float32x4_t t = vmulq_f32(x, LOG2E);
    int32x4_t n = vcvtq_s32_f32(t);
    float32x4_t r = vmlsq_f32(t, vcvtq_f32_s32(n), ONE);
    const float32x4_t c1 = vdupq_n_f32(0.6931471805599453094f), c2 = vdupq_n_f32(0.2402265069591007111f);
    const float32x4_t c3 = vdupq_n_f32(0.0555041086648215795f), c4 = vdupq_n_f32(0.0096181291076284767f);
    const float32x4_t c5 = vdupq_n_f32(0.0013333558146428443f), c6 = vdupq_n_f32(0.0001540353039338161f);
    float32x4_t p = c6;
    p = vmlaq_f32(c5, r, p); p = vmlaq_f32(c4, r, p); p = vmlaq_f32(c3, r, p);
    p = vmlaq_f32(c2, r, p); p = vmlaq_f32(c1, r, p); p = vmlaq_f32(ONE, r, p);
    int32x4_t e = vshlq_n_s32(vmaxq_s32(vaddq_s32(n, vdupq_n_s32(127)), vdupq_n_s32(0)), 23);
    return vmulq_f32(p, vreinterpretq_f32_s32(e));
}
int main(void) {
    srand(7); float scale = 0.2197f; int zp = -112;
    // (1) exp 本身
    float worst_e = 0; float xs[] = {0.f, -0.3f, -1.f, -5.f, -20.f, -50.f, -87.f, -100.f, -0.4999f, -0.5001f};
    for (int i = 0; i < 10; i++) { float32x4_t v = plf_exp_q(vdupq_n_f32(xs[i])); float o = vgetq_lane_f32(v, 0); float r = expf(xs[i]); float rel = fabsf(o - r) / (r > 0 ? r : 1e-30f); if (rel > worst_e) worst_e = rel; printf("exp(%.3f) neon=%.7g ref=%.7g rel=%.2e\n", xs[i], o, r, rel); }
    printf("exp worst rel = %.2e\n", worst_e);
    // (2) DFL 整体
    float worst = 0; int bad = 0;
    for (int t = 0; t < 20000; t++) {
        signed char lg[16]; for (int j = 0; j < 16; j++) lg[j] = (signed char)(rand() % 256 - 128);
        // 标量
        float f[16], mx = -1e30f; for (int j = 0; j < 16; j++) { f[j] = (lg[j] - zp) * scale; if (f[j] > mx) mx = f[j]; }
        float sum = 0, acc = 0; for (int j = 0; j < 16; j++) { f[j] = expf(f[j] - mx); sum += f[j]; } for (int j = 0; j < 16; j++) acc += f[j] / sum * j;
        // NEON
        int8x16_t vv; memcpy(&vv, lg, 16);
        int16x8_t w0 = vmovl_s8(vget_low_s8(vv)), w1 = vmovl_s8(vget_high_s8(vv));
        int32x4_t vzi = vdupq_n_s32(zp); float32x4_t vs = vdupq_n_f32(scale); float32x4_t g[4];
        g[0] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_low_s16(w0)), vzi)), vs);
        g[1] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_high_s16(w0)), vzi)), vs);
        g[2] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_low_s16(w1)), vzi)), vs);
        g[3] = vmulq_f32(vcvtq_f32_s32(vsubq_s32(vmovl_s16(vget_high_s16(w1)), vzi)), vs);
        float32x4_t m = vmaxq_f32(vmaxq_f32(g[0], g[1]), vmaxq_f32(g[2], g[3]));
        float32x2_t m2 = vpmax_f32(vget_low_f32(m), vget_high_f32(m)); m2 = vpmax_f32(m2, m2);
        float32x4_t mxv = vdupq_n_f32(vget_lane_f32(m2, 0));
        float32x4_t av = vdupq_n_f32(0.f), sv = vdupq_n_f32(0.f); const float32x4_t idx4 = {0.f, 1.f, 2.f, 3.f};
        for (int i = 0; i < 4; i++) { float32x4_t e = plf_exp_q(vsubq_f32(g[i], mxv)); sv = vaddq_f32(sv, e); av = vmlaq_f32(av, e, vaddq_f32(vdupq_n_f32((float)(i * 4)), idx4)); }
        sv = vaddq_f32(sv, vrev64q_f32(sv)); av = vaddq_f32(av, vrev64q_f32(av));
        float32x2_t s2 = vadd_f32(vget_low_f32(sv), vget_high_f32(sv)); float32x2_t a2 = vadd_f32(vget_low_f32(av), vget_high_f32(av));
        float dn = vget_lane_f32(a2, 0) / vget_lane_f32(s2, 0);
        float d = fabsf(dn - acc); if (d > worst) { worst = d; if (bad < 5) { printf("DFL t=%d scalar=%.6f neon=%.6f d=%.2e | mx=%.4f sum=%.4f\n", t, acc, dn, d, mx, sum); bad++; } }
    }
    printf("DFL worst abs diff = %.3e\n", worst);
    return 0;
}
