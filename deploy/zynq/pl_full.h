// 全量 PL 推理编排器：63 个卷积交给 PL 引擎，胶水算子（add/concat/maxpool/resize）与
// 检测头尾部（DFL/softmax/dist2bbox）在 ARM。权重初始化时一次性载入 arena。
// 与 scripts/pl_int8_sim.py 逐位同口径：NCHW + 行对齐 stride，激活非对称量化。
#ifndef PL_FULL_H
#define PL_FULL_H

#include <cstdint>
#include <string>
#include <vector>

struct PlTensor {
    uint32_t addr;
    int c, h, w, rs, pstride;
    float scale;
    int zp;
};

struct PlConv {
    int in_tid, out_tid;
    int w_off, param_off;
    int cin, cout, hin, win, hout, wout;
    int k, stride, pad, oc_tiles, has_silu, z_in, z_mid, z_out;
    int acc_mode, src_ch_off, acc_off;   // 拆分调用：1=写 int32 部分和 2=读回累加；ch 通道偏移；scratch 相对 act_base
};

struct PlFull {
    bool init(const char* blob_path, const char* ops_path);
    // rgb: 320*320*3 uint8（letterbox 后）；out0: 5*2100 float（letterbox 像素单位，cls 已 sigmoid）
    bool run(const uint8_t* rgb, float* out0);
    void close();

    double conv_ms = 0, glue_ms = 0, tail_ms = 0, quant_ms = 0;
    int conv_calls = 0;
    std::string err;
    size_t n_convs() const { return convs.size(); }
    size_t n_ops() const { return ops.size(); }
    // 原生测试导出 act 区用（两端无害）
    const uint8_t* act_ptr() const { return arena ? arena + act_base : 0; }
    uint32_t act_base_addr() const { return act_base; }

private:
    int fd_mem = -1, fd_uio = -1;
    volatile uint32_t* ctrl = nullptr;
    uint8_t* arena = nullptr;
    uint32_t act_base = 0;
    uint32_t param_blob_off = 0;
    int lanes = 64;
    std::vector<PlTensor> tens;
    std::vector<PlConv> convs;
    std::vector<std::vector<uint8_t> > ops;
    std::vector<int> heads;
    int input_tid = -1;

    uint8_t* tp(int tid) { return arena + act_base + tens[tid].addr; }
    void conv(const PlConv& p);
    void glue(const uint8_t* op);
    void pl_add_engine(const PlTensor& A, const PlTensor& B, const PlTensor& O, int za, int zb, int zo, int ma, int mb, int ls);
    void tail(float* out0);

    // 原生（x86 PC）测试注入点：test_pl_full_native.cpp 定义，板端构建从不引用。
    // PL_FULL_MOCK_CONV 未定义时这是空声明，零开销。
    friend void plfull_mock_conv(PlFull& self, const PlConv& p);
};

#endif