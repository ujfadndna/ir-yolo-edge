// ARM NEON int8 卷积基准（诚实基线，对照 PL）。out[p][oc]=sum_ic wt[oc][ic]*in[p][ic]。
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <arm_neon.h>
#define OC 32
#define IC 32
#define P 6400
static double now_ms(){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000.0+t.tv_nsec/1e6;}
static int8_t in[P*IC], wt[OC*IC];
static int32_t out[P*OC];
int main(){
    srand(42);
    for(int i=0;i<P*IC;i++)in[i]=(int8_t)(rand()%256);
    for(int i=0;i<OC*IC;i++)wt[i]=(int8_t)(rand()%256);
    double t0=now_ms();
    for(int p=0;p<P;p++){
        const int8_t* xp=in+p*IC;
        for(int oc=0;oc<OC;oc++){
            const int8_t* wp=wt+oc*IC;
            int32x4_t a0 = vdupq_n_s32(0);
            for(int ic=0;ic<IC;ic+=8){
                int16x8_t prod=vmull_s8(vld1_s8(wp+ic),vld1_s8(xp+ic));
                a0=vpadalq_s16(a0,prod);
            }
            out[p*OC+oc]=vgetq_lane_s32(a0,0)+vgetq_lane_s32(a0,1)+vgetq_lane_s32(a0,2)+vgetq_lane_s32(a0,3);
        }
    }
    double t1=now_ms();
    printf("ARM_NEON_INT8_MS=%.3f out0=%d\n",t1-t0,out[0]);
    return 0;
}