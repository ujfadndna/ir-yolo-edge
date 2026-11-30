#include <ap_int.h>
#include <cstdio>
#include <cstdlib>
#define OC 32
#define IC 32
#define P 6400
void conv1x1(ap_uint<256>* in, ap_int<8>* wt, ap_uint<256>* out);

int main() {
    static ap_uint<256> in[P];
    static ap_int<8> wt[OC * IC];
    static ap_uint<256> out[P * (OC / 8)];
    static ap_int<8> xin[P * IC];
    static ap_int<32> ref[P * OC];
    srand(42);
    for (int i = 0; i < P * IC; i++) xin[i] = (ap_int<8>)(rand() % 256 - 128);
    for (int i = 0; i < OC * IC; i++) wt[i] = (ap_int<8>)(rand() % 256 - 128);
    for (int p = 0; p < P; p++) {
        ap_uint<256> v = 0;
        for (int ic = 0; ic < IC; ic++) v.range(ic * 8 + 7, ic * 8) = xin[p * IC + ic];
        in[p] = v;
    }
    for (int p = 0; p < P; p++)
        for (int oc = 0; oc < OC; oc++) {
            ap_int<32> a = 0;
            for (int ic = 0; ic < IC; ic++) a += (ap_int<32>)wt[oc * IC + ic] * (ap_int<32>)xin[p * IC + ic];
            ref[p * OC + oc] = a;
        }
    conv1x1(in, wt, out);
    int err = 0;
    for (int p = 0; p < P; p++)
        for (int k = 0; k < OC / 8; k++) {
            ap_uint<256> v = out[p * (OC / 8) + k];
            for (int j = 0; j < 8; j++) {
                ap_int<32> got = v.range(j * 32 + 31, j * 32);
                if (got != ref[p * OC + k * 8 + j]) err++;
            }
        }
    printf("COSIM_ERR=%d / %d\n", err, P * OC);
    return err ? 1 : 0;
}