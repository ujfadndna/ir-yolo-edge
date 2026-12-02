// M4c csim：引擎 mode=1（elementwise add）对 Python/导出器同一整数公式逐位对拍（随机 a/b/参数）。
#include <ap_int.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
void conv_engine(ap_uint<256>* in, ap_uint<256>* wp, ap_uint<64>* out,
                 ap_uint<256>* acc_buf, int acc_mode,
                 int cin, int cout, int hin, int win, int hout, int wout,
                 int k, int stride, int pad, int oc_tiles,
                 int has_silu, int zp_in, int zp_mid, int zp_out,
                 int w_off, int p_off,
                 int mode, int nwords, int za, int zb, int Ma, int Mb, int ls, int zo);
static long long rnd(long long lo, long long hi) { return lo + rand() % (hi - lo + 1); }
int main() {
    setvbuf(stdout, NULL, _IONBF, 0);
    srand(3);
    int fails = 0; long long checked = 0;
    for (int trial = 0; trial < 40; trial++) {
        const int nwords = (int)rnd(1, 300);
        const int n = nwords * 32;
        // 参数：模拟导出器口径——ma_/mb_ ∈ (0, 3]，ls 使 max ≤ 1
        double ma_ = 0.2 + (rand() % 1000) / 400.0, mb_ = 0.2 + (rand() % 1000) / 400.0;
        int ls = 0; while (ma_ * 1.0 / (1 << ls) >= 1.0 || mb_ * 1.0 / (1 << ls) >= 1.0) ls++;
        double M = 2147483648.0 / (1 << ls);
        long long Ma = (long long)(ma_ * M + 0.5), Mb = (long long)(mb_ * M + 0.5);
        if (Ma > 2147483647LL) Ma = 2147483647LL; if (Mb > 2147483647LL) Mb = 2147483647LL;
        int za = (int)rnd(-128, 127), zb = (int)rnd(-128, 127), zo = (int)rnd(-128, 127);
        std::vector<ap_uint<256>> a(nwords), b(nwords); std::vector<ap_uint<64>> o(nwords * 4);
        for (int i = 0; i < nwords; i++) { a[i] = 0; b[i] = 0; for (int e = 0; e < 32; e++) { a[i].range(e*8+7, e*8) = (unsigned)(rnd(-128, 127) & 0xFF); b[i].range(e*8+7, e*8) = (unsigned)(rnd(-128, 127) & 0xFF); } }
        for (int i = 0; i < nwords * 4; i++) o[i] = 0;
        conv_engine(a.data(), b.data(), o.data(), nullptr, 0,
                    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                    1, nwords, za, zb, (int)Ma, (int)Mb, ls, zo);
        // 参考：同一整数公式
        for (int i = 0; i < nwords; i++) {
            for (int e = 0; e < 32; e++) {
                long long da = (long long)(signed char)(unsigned char)a[i].range(e*8+7, e*8) - za;
                long long db = (long long)(signed char)(unsigned char)b[i].range(e*8+7, e*8) - zb;
                long long acc = (da * Ma + db * Mb) << ls;
                long long num = acc + (acc >= 0 ? (1LL << 30) : (1LL - (1LL << 30)));
                bool neg = num < 0; long long mag = (neg ? -num : num) >> 31;   // 与 pl_requant 同形
                long long r = (neg ? -mag : mag) + zo; if (r > 127) r = 127; if (r < -128) r = -128;
                const int wi = (i << 2) + (e >> 3), by = ((e & 7) << 3);
                int got = (signed char)(unsigned char)o[wi].range(by + 7, by);
                checked++;
                if (got != (int)r) { if (fails < 5) printf("MISMATCH t=%d i=%d e=%d got=%d ref=%lld\n", trial, i, e, got, r); fails++; }
            }
        }
    }
    printf("ADD_MODE checked=%lld fails=%d\n", checked, fails);
    printf(fails == 0 ? "ENGINE_ADD_PASS\n" : "ENGINE_ADD_FAIL\n");
    return fails ? 1 : 0;
}
