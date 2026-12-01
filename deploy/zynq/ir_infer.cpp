// ir_infer — Zynq PS（自建 Linux 5.4）ncnn 推理服务（armv7 + NEON 交叉编译）。
// 模式:
//   ir_infer --port 5000 --model M.param --bins M.bin [--imgsz 320|640] [--uio|--devmem]   TCP 服务（JPEG 请求 IRYL）
//   ir_infer --model M.param --bins M.bin --image test.jpg [--imgsz ...] [--uio]            静态图（A4 go/no-go 探针）
//   ir_infer --model M.param --bins M.bin --image F.yuy2 --pl [--dump out.rgb]              原始帧走 FPGA 预处理（板端对拍 P2）
//   ir_infer --port 5000 --model M.param --bins M.bin --pl [--uvc] [--live]                原始帧请求 / 警戒区 / 实时推送
//   ir_infer --pl-test                                                                      DMA 回环自检（配 dmaloop_wrapper.bit）
// 协议（单一来源：host/protocol.py 与本文件互指）:
//   请求 = "IRYL"(4B) + u32 LE len(4B) + JPEG
//        | "IRYS"(4B) + u32 LE len(4B) + 原始 YUY2 帧（256×192×2 字节）
//        | "IRYZ"(4B) + u32 LE len(4B) + JSON {"points":[[x,y],...],"classes":[0,1]}   警戒区，320×320 坐标
//   响应 = "IRYR"(4B) + u32 LE json_len(4B) + JSON；--pl 时随后跟 "IRYF"(4B) + u32 LE len(4B) + 320×320 RGB
//   JSON = {"boxes":[[x1,y1,x2,y2,conf,cls],...],"ms":{"pre":f,"infer":f,"post":f},"dev":"zynq","w":int,"h":int}
//          相机 / 原始帧通路另含 "ms.cap"、"ms.dma"、"src"、"pl"、"alarm"、"src_w"、"src_h"
// 解码 decode.cpp 与 scripts/decode_ncnn.py 同逻辑（单一来源互指）。
#include "decode.h"
#include "net.h" // ncnn
#include "preproc_stats.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include "pl_path.h"
#include "pl_full.h"
#include "v4l2_cap.h"
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#include "stb_image.h"

namespace {

struct Args {
    int port = 5000;
    int imgsz = 320;
    bool uio = false;
    bool devmem = false;
    bool pl = false;      // 原始帧走 FPGA 预处理（DMA + 中断）
    bool pl_full = false; // 整网 63 卷积走 PL 引擎（int8），ARM 只做胶水+尾部；fp32 ncnn 仍是一键回退
    std::string pl_blob = "/root/conv/pl_blob.bin";
    std::string pl_ops = "/root/conv/pl_ops.bin";
    bool live = false;    // 相机实时模式：持续推理并把结果推给已连接的客户端
    bool pl_test = false; // DMA 回环自检；可跟字节数
    int pl_test_bytes = 0;
    bool lcd_test = false; // LCD 帧存写入自检：渐变图 → GP0 BRAM
    bool lcd_ramp = false; // LCD 写通路标定：word[j]=j 写入（配合 --dump-lcd 读出实际映射）
    bool lcd = false;      // live 推流时同步把最新帧写 LCD 帧存
    bool lcd_legacy = false;    // LCD 走旧路径（推理 lo/gain 窗口、无降噪），A/B 对比用
    std::string lcd_palette = "gray"; // LCD 色板：gray（白热）| ironbow（伪彩）
    std::string lcd_probe;      // LCD 入口探针：文件前缀，非空=开（Agent 视觉审查用）
    int lcd_probe_every = 1;    // 每 N 拍落盘一帧
    int lcd_probe_depth = 4;    // 环形深度（保留最近 D 帧）
    int lcd_shift_write = 0;    // 写通路错位补偿：1=左移一字（旧位流 GP0 W 配对竞态滞后），0=恒等（当前位流实证无错位）
    int dump_cam = 0;      // 调试：连拍 N 帧原始 YUYV 落盘 /tmp/cam_seq.yuyv 后退出（噪声量化用）
    std::string dump_lcd;  // 调试：读取 LCD 帧存原始内容落盘
    std::string model, bins, image, uvc, dump;
};

Args parse_args(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        if (s == "--port" && i + 1 < argc) a.port = std::atoi(argv[++i]);
        else if (s == "--model" && i + 1 < argc) a.model = argv[++i];
        else if (s == "--bins" && i + 1 < argc) a.bins = argv[++i];
        else if (s == "--image" && i + 1 < argc) a.image = argv[++i];
        else if (s == "--imgsz" && i + 1 < argc) a.imgsz = std::atoi(argv[++i]);
        else if (s == "--uio") a.uio = true;
        else if (s == "--devmem") a.devmem = true;
        else if (s == "--pl") a.pl = true;
        else if (s == "--pl-full") a.pl_full = true;
        else if (s == "--pl-blob" && i + 1 < argc) a.pl_blob = argv[++i];
        else if (s == "--pl-ops" && i + 1 < argc) a.pl_ops = argv[++i];
        else if (s == "--live") a.live = true;
        else if (s == "--pl-test") {
            a.pl_test = true;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') a.pl_test_bytes = std::atoi(argv[++i]);
        }
        else if (s == "--dump" && i + 1 < argc) a.dump = argv[++i];
        else if (s == "--lcd-test") a.lcd_test = true;
        else if (s == "--lcd-ramp") a.lcd_ramp = true;
        else if (s == "--lcd") a.lcd = true;
        else if (s == "--lcd-legacy") a.lcd_legacy = true;
        else if (s == "--lcd-palette" && i + 1 < argc) a.lcd_palette = argv[++i];
        else if (s == "--lcd-probe" && i + 1 < argc) a.lcd_probe = argv[++i];
        else if (s == "--lcd-probe-every" && i + 1 < argc) a.lcd_probe_every = std::atoi(argv[++i]);
        else if (s == "--lcd-probe-depth" && i + 1 < argc) a.lcd_probe_depth = std::atoi(argv[++i]);
        else if (s == "--lcd-shift-write") a.lcd_shift_write = 1;
        else if (s == "--dump-cam" && i + 1 < argc) a.dump_cam = std::atoi(argv[++i]);
        else if (s == "--dump-lcd" && i + 1 < argc) a.dump_lcd = argv[++i];
        else if (s == "--uvc") a.uvc = (i + 1 < argc && argv[i + 1][0] == '/') ? argv[++i] : "/dev/video0";
    }
    return a;
}

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// ---- UIO（AXI GPIO 握手，基线: 0x40410000 ctrl / 0x40420000 status; dtb 加 generic-uio 节点后出现）----
// --uio: /dev/uio0/1（需 dtb 节点 + cmdline uio_pdrv_genirq.of_id=generic-uio）
// --devmem: 直接 mmap /dev/mem（需先经 deploy/pl/pspl_bridge.tcl 使能电平移位器）
#define IRYL_GPIO_CTRL  0x40410000u
#define IRYL_GPIO_STATUS 0x40420000u
struct Uio {
    int fd = -1;
    volatile unsigned* regs = 0;
    bool open(int idx) {
        std::string p = "/dev/uio" + std::to_string(idx);
        fd = ::open(p.c_str(), O_RDWR | O_SYNC);
        if (fd < 0) return false;
        void* m = ::mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) { ::close(fd); fd = -1; return false; }
        regs = (volatile unsigned*)m;
        return true;
    }
    bool map_addr(unsigned base) {
        if (fd < 0) {
            fd = ::open("/dev/mem", O_RDWR | O_SYNC);
            if (fd < 0) return false;
        }
        void* m = ::mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)base);
        if (m == MAP_FAILED) { return false; }
        regs = (volatile unsigned*)m;
        return true;
    }
    void write0(unsigned v) { if (regs) regs[0] = v; }
    unsigned read0() { return regs ? regs[0] : 0xFFFFFFFFu; }
    ~Uio() { if (fd >= 0) ::close(fd); }
};

// ---- 预处理: JPEG 内存 -> RGB -> bilinear 缩放 -> letterbox(pad=114) -> /255 -> ncnn Mat ----
// 与 eval_ncnn.py letterbox + ncnn2table mean=[0,0,0] norm=[255,255,255] pixel=RGB 一致。
// letterbox_out 非空时把量化前的 uint8 letterbox RGB（imgsz*imgsz*3）带给调用方（--pl-full 整网入口）。
ncnn::Mat preprocess(const unsigned char* jpg, int len, int imgsz, int& orig_w, int& orig_h,
                     std::vector<unsigned char>* letterbox_out = 0) {
    int ch = 0;
    unsigned char* rgb = stbi_load_from_memory(jpg, len, &orig_w, &orig_h, &ch, 3);
    if (!rgb) return ncnn::Mat();

    const float r = std::min((float)imgsz / orig_w, (float)imgsz / orig_h);
    const int nw = (int)(orig_w * r + 0.5f);
    const int nh = (int)(orig_h * r + 0.5f);
    const int left = (imgsz - nw) / 2, top = (imgsz - nh) / 2;

    std::vector<unsigned char> scaled((size_t)nw * nh * 3);
    // 双线性缩放（与 cv2.INTER_LINEAR 数值差在 1/255 量化噪声内，A3 门覆盖）
    for (int y = 0; y < nh; ++y) {
        float sy = (y + 0.5f) / r - 0.5f;
        int y0 = std::max(0, std::min((int)sy, orig_h - 1));
        int y1 = std::min(y0 + 1, orig_h - 1);
        float fy = sy < 0 ? 0 : sy - y0;
        for (int x = 0; x < nw; ++x) {
            float sx = (x + 0.5f) / r - 0.5f;
            int x0 = std::max(0, std::min((int)sx, orig_w - 1));
            int x1 = std::min(x0 + 1, orig_w - 1);
            float fx = sx < 0 ? 0 : sx - x0;
            for (int c = 0; c < 3; ++c) {
                float v00 = rgb[((size_t)y0 * orig_w + x0) * 3 + c];
                float v01 = rgb[((size_t)y0 * orig_w + x1) * 3 + c];
                float v10 = rgb[((size_t)y1 * orig_w + x0) * 3 + c];
                float v11 = rgb[((size_t)y1 * orig_w + x1) * 3 + c];
                float v = v00 * (1 - fx) * (1 - fy) + v01 * fx * (1 - fy)
                        + v10 * (1 - fx) * fy + v11 * fx * fy;
                scaled[((size_t)y * nw + x) * 3 + c] = (unsigned char)(v + 0.5f);
            }
        }
    }
    stbi_image_free(rgb);

    // 交错 RGB letterbox → from_pixels（canonical 通道；与 eval_ncnn.py 修复一致，数值同源）
    std::vector<unsigned char> padded((size_t)imgsz * imgsz * 3);
    for (int y = 0; y < imgsz; ++y) {
        unsigned char* dst = &padded[((size_t)y * imgsz) * 3];
        int sy = y - top;
        bool row_in = (sy >= 0 && sy < nh);
        const unsigned char* srow = row_in ? &scaled[((size_t)sy * nw) * 3] : 0;
        for (int x = 0; x < imgsz; ++x) {
            int sx = x - left;
            unsigned char r = 114, g = 114, b = 114;
            if (row_in && sx >= 0 && sx < nw) {
                r = srow[(size_t)sx * 3 + 0];
                g = srow[(size_t)sx * 3 + 1];
                b = srow[(size_t)sx * 3 + 2];
            }
            dst[(size_t)x * 3 + 0] = r;
            dst[(size_t)x * 3 + 1] = g;
            dst[(size_t)x * 3 + 2] = b;
        }
    }
    if (letterbox_out) *letterbox_out = padded;
    ncnn::Mat in = ncnn::Mat::from_pixels(padded.data(), ncnn::Mat::PixelType::PIXEL_RGB, imgsz, imgsz);
    const float mean[3] = {0.f, 0.f, 0.f};
    const float norm[3] = {1 / 255.f, 1 / 255.f, 1 / 255.f};
    in.substract_mean_normalize(mean, norm);
    return in;
}

std::string boxes_json(const std::vector<iryl::Det>& dets) {
    char buf[80];
    std::string j = "[";
    for (size_t i = 0; i < dets.size(); ++i) {
        const iryl::Det& d = dets[i];
        snprintf(buf, sizeof buf, "[%0.2f,%0.2f,%0.2f,%0.2f,%0.3f,%d]", d.x1, d.y1, d.x2, d.y2, d.conf, d.cls);
        if (i) j += ",";
        j += buf;
    }
    return j + "]";
}

std::atomic<int> g_cam_ok{1};  // 相机健康位：主循环按采帧超时置 0，随 JSON 上报上位机

std::string build_json(const std::vector<iryl::Det>& dets, double pre, double infer, double post,
                       int w, int h) {
    char buf[160];
    std::string j = "{\"boxes\":" + boxes_json(dets) + ",\"ms\":{";
    snprintf(buf, sizeof buf, "\"pre\":%.2f,\"infer\":%.2f,\"post\":%.2f}", pre, infer, post);
    j += buf;
    snprintf(buf, sizeof buf, ",\"dev\":\"zynq\",\"w\":%d,\"h\":%d}", w, h);
    j += buf;
    return j;
}

// 单次推理管线（每次请求独立 extractor —— 与 eval_ncnn.py 修复一致，复用属未定义行为）
std::string infer_once(ncnn::Net& net, const unsigned char* jpg, int len, int imgsz,
                       int& w, int& h, double& pre, double& infer, double& post,
                       Uio* uio_ctrl, Uio* uio_st) {
    auto t0 = std::chrono::steady_clock::now();
    ncnn::Mat in = preprocess(jpg, len, imgsz, w, h);
    pre = ms_since(t0);
    if (in.w == 0) return "{\"error\":\"jpeg_decode_fail\"}";

    if (uio_ctrl) uio_ctrl->write0(1); // START

    auto t1 = std::chrono::steady_clock::now();
    std::vector<iryl::Det> dets;
    {
        ncnn::Extractor ex = net.create_extractor();
        ex.input("in0", in);
        ncnn::Mat out;
        int ret = ex.extract("out0", out);
        infer = ms_since(t1);
        if (ret == 0 && out.dims == 2) {
            auto t2 = std::chrono::steady_clock::now();
            // dims==2: h=4+nc 行, w=N 列（decode_ncnn.py raw[0] 布局）
            dets = iryl::decode(out, out.h, out.w, imgsz, w, h);
            post = ms_since(t2);
        }
    }
    if (uio_st) {
        unsigned s = uio_st->read0();
        fprintf(stderr, "[uio] status=0x%x\n", s);
        if (uio_ctrl) uio_ctrl->write0(0);
    }
    return build_json(dets, pre, infer, post, w, h);
}

#ifdef __linux__
// ---- 相机 / 原始帧通路的公共部分 ----
static PlFull g_pf;
static bool g_pf_on = false;

// 输入张量 → 推理 → 解码。每次推理独立 extractor；orig_w/orig_h 是出框坐标所在的原图尺寸
// rgb 非空且 --pl-full 已初始化时走 PL 整网引擎；否则原样走 fp32 ncnn（一键回退）。
bool extract_dets(ncnn::Net& net, ncnn::Mat& in, int imgsz, int orig_w, int orig_h,
                  std::vector<iryl::Det>& dets, double& infer, double& post,
                  const unsigned char* rgb = nullptr) {
    if (g_pf_on && rgb) {
        static std::vector<float> out0(5 * 2100);
        const auto t1 = std::chrono::steady_clock::now();
        if (!g_pf.run(rgb, out0.data())) return false;
        infer = ms_since(t1);
        const auto t2 = std::chrono::steady_clock::now();
        dets = iryl::decode(out0.data(), 5, 2100, imgsz, orig_w, orig_h);
        post = ms_since(t2);
        return true;
    }
    ncnn::Mat out;
    bool ok = false;
    {
        ncnn::Extractor ex = net.create_extractor();
        ex.input("in0", in);
        const auto t1 = std::chrono::steady_clock::now();
        if (ex.extract("out0", out) == 0 && out.dims == 2) {
            const auto t2 = std::chrono::steady_clock::now();
            dets = iryl::decode(out, out.h, out.w, imgsz, orig_w, orig_h);
            post = ms_since(t2);
            ok = true;
        }
        infer = ms_since(t1);
    }
    return ok;
}

// 静态图 --pl-full：与 infer_once 同构，但推理段换成 PL 整网引擎（letterbox uint8 → g_pf.run → 解码）。
// JSON 输出与 infer_once 同构（A4 探针/上位机零改动）。引擎 320 原生：imgsz≠320 或 run 失败
// 一律回退 fp32 ncnn（stderr 留痕，不退出）。
std::string infer_once_pl(ncnn::Net& net, const unsigned char* jpg, int len, int imgsz,
                          int& w, int& h, double& pre, double& infer, double& post) {
    if (imgsz != 320) {
        fprintf(stderr, "[pl-full] imgsz=%d 不为 320，回退 fp32\n", imgsz);
        return infer_once(net, jpg, len, imgsz, w, h, pre, infer, post, 0, 0);
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<unsigned char> padded;
    ncnn::Mat in = preprocess(jpg, len, imgsz, w, h, &padded);
    pre = ms_since(t0);
    if (in.w == 0) return "{\"error\":\"jpeg_decode_fail\"}";

    std::vector<float> out0(5 * 2100);
    const auto t1 = std::chrono::steady_clock::now();
    const bool ok = g_pf.run(padded.data(), &out0[0]);
    infer = ms_since(t1);
    if (!ok) {
        fprintf(stderr, "[pl-full] run fail: %s\n", g_pf.err.c_str());
        return infer_once(net, jpg, len, imgsz, w, h, pre, infer, post, 0, 0);
    }
    const auto t2 = std::chrono::steady_clock::now();
    const std::vector<iryl::Det> dets = iryl::decode(&out0[0], 5, 2100, imgsz, w, h);
    post = ms_since(t2);
    return build_json(dets, pre, infer, post, w, h);
}

// 延迟多出 cap、dma，并带上窗口参数与整帧统计
std::string build_json_ext(const std::vector<iryl::Det>& dets, double cap, double pre, double dma, double infer,
                           double post, const char* src, bool pl_on, unsigned lo, unsigned gain, unsigned min14,
                           unsigned max14, bool alarm, int imgsz, int src_w, int src_h) {
    char tail[480];
    snprintf(tail, sizeof tail,
             ",\"ms\":{\"cap\":%.2f,\"pre\":%.2f,\"dma\":%.2f,\"infer\":%.2f,\"post\":%.2f},"
             "\"dev\":\"zynq\",\"src\":\"%s\",\"pl\":{\"on\":%d,\"lo\":%u,\"gain\":%u,\"min\":%u,\"max\":%u},"
             "\"alarm\":%d,\"w\":%d,\"h\":%d,\"src_w\":%d,\"src_h\":%d,\"cam_ok\":%d}",
             cap, pre, dma, infer, post, src, pl_on ? 1 : 0, lo, gain, min14, max14, alarm ? 1 : 0, imgsz, imgsz,
             src_w, src_h, g_cam_ok.load());
    return "{\"boxes\":" + boxes_json(dets) + tail;
}

// ---- 警戒区：上位机下发多边形（320×320 坐标）与报警类别；目标框中心落入即报警 ----
struct Zone {
    bool on = false;
    bool alarm_cls[8] = {};
    float x[16], y[16];
    int n = 0;
};
Zone g_zone;
std::string g_dump_path;  // 非空时把下一帧 FPGA 输出原样落盘（板端对拍 P2）
const unsigned char* g_arm_frame = 0;  // ARM 侧回退预处理的结果画面，实时模式随结果一起推送

bool point_in_poly(float px, float py, const Zone& z) {
    bool inside = false;
    for (int i = 0, j = z.n - 1; i < z.n; j = i++) {
        const bool cross = (z.y[i] > py) != (z.y[j] > py) &&
                           px < (z.x[j] - z.x[i]) * (py - z.y[i]) / (z.y[j] - z.y[i]) + z.x[i];
        if (cross) inside = !inside;
    }
    return inside;
}

// 从 key 对应的 '[' 之后读一串数字（分隔符为空白和 [ ] ,），遇到非数字字符为止
int read_numbers(const char* s, const char* key, float* out, int maxn) {
    const char* p = strstr(s, key);
    if (!p) return 0;
    p = strchr(p, '[');
    if (!p) return 0;
    int n = 0;
    for (++p; *p && n < maxn; ++p) {
        if (*p == ' ' || *p == '[' || *p == ']' || *p == ',') continue;
        char* e = 0;
        const float v = strtof(p, &e);
        if (e == p) break;
        out[n++] = v;
        p = e - 1;
    }
    return n;
}

bool parse_zone(const std::string& body) {
    float v[64];
    Zone z;
    const int np = read_numbers(body.c_str(), "\"points\"", v, 64);
    if (np == 0 && body.find("\"points\"") != std::string::npos) {  // 空点集 = 清除警戒区
        g_zone = Zone();
        return true;
    }
    if (np < 6 || np % 2) return false;  // 至少 3 个点
    for (int i = 0; i + 1 < np && z.n < 16; i += 2) {
        z.x[z.n] = v[i];
        z.y[z.n] = v[i + 1];
        ++z.n;
    }
    const int nc = read_numbers(body.c_str(), "\"classes\"", v, 64);
    for (int i = 0; i < nc; ++i) {
        const int c = (int)v[i];
        if (c >= 0 && c < 8) z.alarm_cls[c] = true;
    }
    z.on = z.n >= 3;
    if (z.on) g_zone = z;
    return z.on;
}

bool zone_alarm(const std::vector<iryl::Det>& dets) {
    if (!g_zone.on) return false;
    for (size_t i = 0; i < dets.size(); ++i) {
        const iryl::Det& d = dets[i];
        if (d.cls < 8 && g_zone.alarm_cls[d.cls] &&
            point_in_poly((d.x1 + d.x2) * 0.5f, (d.y1 + d.y2) * 0.5f, g_zone)) return true;
    }
    return false;
}

// 报警灯：PS 侧 LED（sysfs）。首次调用时摘掉心跳触发器；节点不存在则跳过，不影响主流程
void set_alarm_led(bool on) {
    static FILE* f = 0;
    static bool tried = false;
    if (!tried) {
        tried = true;
        if (FILE* t = fopen("/sys/class/leds/ps_led0/trigger", "w")) { fputs("none", t); fclose(t); }
        f = fopen("/sys/class/leds/ps_led0/brightness", "w");
        if (!f) fprintf(stderr, "[led] ps_led0 不可用，报警灯跳过\n");
    }
    if (!f) return;
    rewind(f);
    fputs(on ? "1" : "0", f);
    fflush(f);
}

// ---- PL 通路一帧：FPGA 预处理 → from_pixels → 推理 → 解码。出框坐标即 320×320 输入坐标 ----
std::string infer_pl(ncnn::Net& net, iryl::PlPath& path, const unsigned char* yuy2, unsigned len, int imgsz,
                     const char* src, int src_w, int src_h) {
    if (imgsz != 320) return "{\"error\":\"raw_needs_320\"}";
    const unsigned lo_used = path.lo, gain_used = path.gain;  // run() 返回时已更新为下一帧的窗口
    const auto t0 = std::chrono::steady_clock::now();
    if (!path.run(yuy2, len)) return "{\"error\":\"pl_path_fail\"}";
    const double dma = ms_since(t0);
    if (!g_dump_path.empty()) {
        if (FILE* f = fopen(g_dump_path.c_str(), "wb")) {
            fwrite(path.out, 1, iryl::OUT_LEN, f);
            fclose(f);
            fprintf(stderr, "[pl] dumped %u B -> %s\n", iryl::OUT_LEN, g_dump_path.c_str());
        }
        g_dump_path.clear();
    }
    ncnn::Mat in = ncnn::Mat::from_pixels(path.out, ncnn::Mat::PixelType::PIXEL_RGB, imgsz, imgsz);
    const float mean[3] = {0.f, 0.f, 0.f};
    const float norm[3] = {1 / 255.f, 1 / 255.f, 1 / 255.f};
    in.substract_mean_normalize(mean, norm);
    const double pre = ms_since(t0);
    std::vector<iryl::Det> dets;
    double infer = 0, post = 0;
    if (!extract_dets(net, in, imgsz, imgsz, imgsz, dets, infer, post, path.out)) return "{\"error\":\"extract_fail\"}";
    return build_json_ext(dets, 0, pre, dma, infer, post, src, true, lo_used, gain_used, path.min14, path.max14,
                          zone_alarm(dets), imgsz, src_w, src_h);
}

// ---- 回退链第 2 级（--pl 关闭）：ARM 做预处理。窗口映射与契约一致，插值用浮点双线性 ----
std::string infer_arm_raw(ncnn::Net& net, const unsigned char* yuy2, unsigned len, int imgsz,
                         unsigned& lo, unsigned& gain, const char* src, int src_w, int src_h, const char* dump = 0) {
    if (imgsz != 320) return "{\"error\":\"raw_needs_320\"}";
    if (len != 256u * 192u * 2u) return "{\"error\":\"raw_len\"}";
    const unsigned lo_used = lo, gain_used = gain;
    const auto t0 = std::chrono::steady_clock::now();
    static unsigned short y14[256 * 192];
    static unsigned char gray[192][256];
    static std::vector<unsigned char> padded((size_t)320 * 320 * 3, 114);  // 补边行只需填一次
    unsigned mn = 0x3FFF, mx = 0;
    for (int i = 0; i < 256 * 192; ++i) {
        const unsigned q = ((unsigned)yuy2[2 * i] | ((unsigned)yuy2[2 * i + 1] << 8)) >> 2;
        y14[i] = (unsigned short)q;
        if (q < mn) mn = q;
        if (q > mx) mx = q;
    }
    for (int i = 0; i < 256 * 192; ++i) {
        const unsigned q = y14[i];
        const unsigned p = ((q > lo_used ? q - lo_used : 0u) * gain_used) >> 8;
        gray[i / 256][i % 256] = (unsigned char)(p > 255 ? 255 : p);
    }
    for (int y = 0; y < 240; ++y) {
        const float sy = (y + 0.5f) * 0.8f - 0.5f;
        const int y0 = std::max(0, std::min((int)sy, 191));
        const int y1 = std::min(y0 + 1, 191);
        const float fy = sy < 0 ? 0 : sy - y0;
        unsigned char* dst = &padded[(size_t)(y + 40) * 320 * 3];
        for (int x = 0; x < 320; ++x) {
            const float sx = (x + 0.5f) * 0.8f - 0.5f;
            const int x0 = std::max(0, std::min((int)sx, 255));
            const int x1 = std::min(x0 + 1, 255);
            const float fx = sx < 0 ? 0 : sx - x0;
            const float v00 = gray[y0][x0], v01 = gray[y0][x1], v10 = gray[y1][x0], v11 = gray[y1][x1];
            const float v = v00 * (1 - fx) * (1 - fy) + v01 * fx * (1 - fy) + v10 * (1 - fx) * fy + v11 * fx * fy;
            const unsigned char g = (unsigned char)(v + 0.5f);
            dst[(size_t)x * 3] = dst[(size_t)x * 3 + 1] = dst[(size_t)x * 3 + 2] = g;
        }
    }
    if (dump) {  // 把预处理结果落盘，供 PC 与参考实现对拍
        if (FILE* f = fopen(dump, "wb")) {
            fwrite(padded.data(), 1, padded.size(), f);
            fclose(f);
        }
    }
    g_arm_frame = padded.data();
    ncnn::Mat in = ncnn::Mat::from_pixels(padded.data(), ncnn::Mat::PixelType::PIXEL_RGB, imgsz, imgsz);
    const float mean[3] = {0.f, 0.f, 0.f};
    const float norm[3] = {1 / 255.f, 1 / 255.f, 1 / 255.f};
    in.substract_mean_normalize(mean, norm);
    const double pre = ms_since(t0);
    std::vector<iryl::Det> dets;
    double infer = 0, post = 0;
    if (!extract_dets(net, in, imgsz, imgsz, imgsz, dets, infer, post, padded.data())) return "{\"error\":\"extract_fail\"}";
    iryl::window_from_stats(mn, mx, lo, gain);
    return build_json_ext(dets, 0, pre, 0, infer, post, src, false, lo_used, gain_used, mn, mx,
                          zone_alarm(dets), imgsz, src_w, src_h);
}

// ---- DMA 回环自检（配 dmaloop_wrapper.bit）：图案写入缓冲区 → DMA 原样搬到另一段 → 逐字节比对 ----
unsigned char pattern(unsigned i) { return (unsigned char)((i * 2654435761u) >> 13); }

// 状态寄存器位（PG021）：bit0 Halted，bit1 Idle，bit12 IOC_Irq
unsigned dma_sr_print(iryl::UioDmaRegs& r, const char* tag, int ms) {
    const unsigned s1 = r.rd(iryl::DMA_MM2S_SR), s2 = r.rd(iryl::DMA_S2MM_SR);
    fprintf(stderr, "[pl-test] t=%4dms MM2S CR=%08x SR=%08x LEN=%-6u | S2MM CR=%08x SR=%08x LEN=%-6u\n", ms,
            r.rd(iryl::DMA_MM2S_CR), s1, r.rd(iryl::DMA_MM2S_LEN),
            r.rd(iryl::DMA_S2MM_CR), s2, r.rd(iryl::DMA_S2MM_LEN));
    return (s1 >> 12) & 1u;
}

int pl_loopback_test(unsigned n) {
    iryl::PlPath p;
    if (!p.init()) return 1;
    const uint32_t dst = 0x3F080000u;  // 源、目的一样长，目的区不能与源区重叠
    unsigned char* got = static_cast<unsigned char*>(p.buf.map) + (dst - iryl::BUF_PA);
    for (uint32_t i = 0; i < n; ++i) p.in[i] = pattern(i);
    for (uint32_t i = 0; i < n; ++i) got[i] = (unsigned char)~pattern(i);
    p.ctrl.wr(0x08, 1);
    p.ctrl.wr(0x08, 0);
    dma_sr_print(p.regs, "before", 0);
    // 环境变量 IRYL_NOIRQ=1：不开 DMA 完成中断，只轮询状态寄存器（把「数据搬运」和「中断送达」分开排查）
    // 环境变量 IRYL_SRC=3f020000：指定源地址（排查地址相关的解码错误）
    const bool irq_en = getenv("IRYL_NOIRQ") == 0;
    const uint32_t src = getenv("IRYL_SRC") ? (uint32_t)strtoul(getenv("IRYL_SRC"), 0, 16) : iryl::IN_PA;
    iryl::DmaXfer x;
    x.in_pa = src;
    x.in_len = n;
    x.out_pa = dst;
    x.out_len = n;
    iryl::dma_arm(p.regs, x, irq_en);
    // 分开看两件事：先轮询状态寄存器看数据是否搬完，再单独等中断
    bool done = false;
    for (int ms = 0; ms <= 1000 && !done; ms += 50) {
        usleep(ms ? 50000 : 0);
        done = dma_sr_print(p.regs, "poll", ms) != 0;
    }
    uint32_t first_bad = n;
    for (uint32_t i = 0; i < n; ++i) {
        if (got[i] != pattern(i)) { first_bad = i; break; }
    }
    const bool irq = irq_en ? p.dma.wait_irq(300) : false;
    printf("DMA_LOOPBACK bytes=%u data=%s first_bad=%u irq=%s\n", n, first_bad == n ? "OK" : "BAD", first_bad,
           irq ? "SEEN" : "NONE");
    return (done && first_bad == n) ? 0 : 1;
}
#endif  // __linux__

// ---- TCP 收发 ----
bool recv_bytes(int c, void* p, size_t n) {
    char* b = (char*)p;
    while (n) {
        const ssize_t k = ::recv(c, b, n, MSG_WAITALL);
        if (k <= 0) return false;
        b += k;
        n -= (size_t)k;
    }
    return true;
}

bool send_all(int c, const void* p, size_t n) {
    const char* b = (const char*)p;
    while (n) {
        const ssize_t k = ::send(c, b, n, MSG_NOSIGNAL);
        if (k <= 0) return false;
        b += k;
        n -= (size_t)k;
    }
    return true;
}

bool send_msg(int c, const char* magic, const void* body, unsigned len) {
    std::string m(magic, 4);
    m.append((const char*)&len, 4);
    return send_all(c, m.data(), m.size()) && send_all(c, body, len);
}

bool load_net(ncnn::Net& net, const Args& a) {
    net.opt.use_vulkan_compute = false;
    net.opt.num_threads = 2;  // Cortex-A9 双核
    net.opt.use_bf16_storage = true;  // 探针：权重/激活 bf16 存储（带宽减半，运算仍 fp32）；增益 <5% 则移除
    if (net.load_param(a.model.c_str()) != 0) { fprintf(stderr, "load_param FAIL\n"); return false; }
    if (net.load_model(a.bins.c_str()) != 0) { fprintf(stderr, "load_model FAIL\n"); return false; }
    return true;
}

// ---- TCP 服务模式：JPEG（IRYL）、原始帧（IRYS）、警戒区（IRYZ） ----
int serve(const Args& a) {
    ncnn::Net net;
    if (!load_net(net, a)) return 1;

    Uio ctrl, st;
    bool uio_ok = false;
    if (a.devmem) {
        uio_ok = ctrl.map_addr(IRYL_GPIO_CTRL) && st.map_addr(IRYL_GPIO_STATUS);
        fprintf(stderr, "[devmem] ctrl=%s status=%s\n", ctrl.regs ? "ok" : "MISS", st.regs ? "ok" : "MISS");
    } else if (a.uio) {
        uio_ok = ctrl.open(0) && st.open(1);
        fprintf(stderr, "[uio] ctrl=%s status=%s\n", uio_ok ? "ok" : "MISS", uio_ok ? "ok" : "MISS");
    }

#ifdef __linux__
    iryl::PlPath path;  // --pl：原始帧走 FPGA 预处理。init 先核对位流与电平移位器，不满足即退出，不碰 PL
    if (a.pl && !path.init()) return 1;
    if (a.pl_full) {
        if (!g_pf.init(a.pl_blob.c_str(), a.pl_ops.c_str())) {
            fprintf(stderr, "[pl-full] init fail: %s\n", g_pf.err.c_str()); return 1;
        }
        g_pf_on = true;
        fprintf(stderr, "[pl-full] ready\n");
    }
    unsigned arm_lo = 0, arm_gain = 4;  // --pl 关闭时的 ARM 侧窗口
#endif

    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)a.port);
    if (::bind(srv, (sockaddr*)&addr, sizeof addr) != 0) { perror("bind"); return 1; }
    ::listen(srv, 2);
    fprintf(stderr, "[ir_infer] listening :%d imgsz=%d model=%s pl=%d\n", a.port, a.imgsz, a.model.c_str(),
            a.pl ? 1 : 0);

    while (true) {
        int c = ::accept(srv, 0, 0);
        if (c < 0) continue;
        while (true) {
            char hdr[8];
            if (!recv_bytes(c, hdr, 8)) break;
            unsigned len = 0;
            memcpy(&len, hdr + 4, 4);
            if (len == 0 || len > (32u << 20)) { fprintf(stderr, "bad len %u\n", len); break; }
            std::vector<unsigned char> body(len);
            if (!recv_bytes(c, &body[0], len)) break;

            if (memcmp(hdr, "IRYZ", 4) == 0) {
                const bool ok = parse_zone(std::string((const char*)&body[0], len));
                const std::string r = ok ? "{\"zone\":\"ok\",\"points\":" + std::to_string(g_zone.n) + ",\"boxes\":[],\"ms\":{}}"
                                         : "{\"zone\":\"bad\",\"boxes\":[],\"ms\":{}}";
                if (!send_msg(c, "IRYR", r.data(), (unsigned)r.size())) break;
                fprintf(stderr, "[zone] %s points=%d\n", ok ? "set" : "rejected", g_zone.n);
                continue;
            }
            if (memcmp(hdr, "IRYS", 4) == 0) {
#ifdef __linux__
                const std::string json = a.pl ? infer_pl(net, path, &body[0], len, a.imgsz, "raw", 256, 192)
                                              : infer_arm_raw(net, &body[0], len, a.imgsz, arm_lo, arm_gain, "raw", 256, 192);
                fprintf(stderr, "[ir_infer] raw %uB -> %zuB\n", len, json.size());
                if (!send_msg(c, "IRYR", json.data(), (unsigned)json.size())) break;
                if (a.pl && !send_msg(c, "IRYF", path.out, iryl::OUT_LEN)) break;
#else
                const std::string json = "{\"error\":\"raw_needs_linux\"}";
                if (!send_msg(c, "IRYR", json.data(), (unsigned)json.size())) break;
#endif
                continue;
            }
            if (memcmp(hdr, "IRYL", 4) != 0) break;

            int w = 0, h = 0;
            double pre = 0, infer = 0, post = 0;
            std::string json = infer_once(net, &body[0], (int)len, a.imgsz, w, h, pre, infer, post,
                                          uio_ok ? &ctrl : 0, uio_ok ? &st : 0);
            unsigned jlen = (unsigned)json.size();
            std::string resp = "IRYR";
            resp.append((const char*)&jlen, 4);
            resp += json;
            ssize_t sent = ::send(c, resp.data(), (ssize_t)resp.size(), MSG_NOSIGNAL);
            fprintf(stderr, "[ir_infer] served %uB -> %uB %.1f/%.1f/%.1f ms (%zd)\n", len, jlen, pre, infer, post, sent);
        }
        ::close(c);
    }
    return 0;
}

#ifdef __linux__
// ---- 相机实时模式：采集线程只留最新帧，主循环逐帧推理并推送给已连接的客户端 ----
// YUY2(256×192) → 灰度窗口映射 → 1.25× 双线性 → 320×320×3 补边（推流线程专用；数学与 infer_arm_raw
// 一致，缓冲为 thread_local——与推理线程的静态缓冲互不可见，避免双线程写同一静态区）
void yuy2_to_rgb320(const unsigned char* yuy2, unsigned lo, unsigned gain, unsigned char* out) {
    thread_local static unsigned short y14[256 * 192];
    thread_local static unsigned char gray[192][256];
    thread_local static std::vector<unsigned char> padded((size_t)320 * 320 * 3, 114);  // 补边行只需填一次
    for (int i = 0; i < 256 * 192; ++i) {
        const unsigned q = ((unsigned)yuy2[2 * i] | ((unsigned)yuy2[2 * i + 1] << 8)) >> 2;
        y14[i] = (unsigned short)q;
    }
    for (int i = 0; i < 256 * 192; ++i) {
        const unsigned q = y14[i];
        const unsigned p = ((q > lo ? q - lo : 0u) * gain) >> 8;
        gray[i / 256][i % 256] = (unsigned char)(p > 255 ? 255 : p);
    }
    for (int y = 0; y < 240; ++y) {
        const float sy = (y + 0.5f) * 0.8f - 0.5f;
        const int y0 = std::max(0, std::min((int)sy, 191));
        const int y1 = std::min(y0 + 1, 191);
        const float fy = sy < 0 ? 0 : sy - y0;
        unsigned char* dst = &padded[(size_t)(y + 40) * 320 * 3];
        for (int x = 0; x < 320; ++x) {
            const float sx = (x + 0.5f) * 0.8f - 0.5f;
            const int x0 = std::max(0, std::min((int)sx, 255));
            const int x1 = std::min(x0 + 1, 255);
            const float fx = sx < 0 ? 0 : sx - x0;
            const float v00 = gray[y0][x0], v01 = gray[y0][x1], v10 = gray[y1][x0], v11 = gray[y1][x1];
            const float v = v00 * (1 - fx) * (1 - fy) + v01 * fx * (1 - fy) + v10 * (1 - fx) * fy + v11 * fx * fy;
            const unsigned char g = (unsigned char)(v + 0.5f);
            dst[(size_t)x * 3] = dst[(size_t)x * 3 + 1] = dst[(size_t)x * 3 + 2] = g;
        }
    }
    memcpy(out, padded.data(), padded.size());
}

// YUY2(256×192) → 灰度窗口映射 256×192（LCD 用；数学与 infer_arm_raw 的灰度段一致）
void yuy2_to_gray256(const unsigned char* yuy2, unsigned lo, unsigned gain, unsigned char* gray_out) {
    for (int i = 0; i < 256 * 192; ++i) {
        const unsigned q = ((unsigned)yuy2[2 * i] | ((unsigned)yuy2[2 * i + 1] << 8)) >> 2;
        const unsigned p = ((q > lo ? q - lo : 0u) * gain) >> 8;
        gray_out[i] = (unsigned char)(p > 255 ? 255 : p);
    }
}

// 写通路模式（位流时序竞态相关，换位流后须 --lcd-ramp+--dump-lcd 重标定）
int g_shift_write = 0;  // 1：数据滞后一字补偿（旧位流）；0：恒等写（ILA 位流标定）

void lcd_wr_words(iryl::Uio& lcd, const unsigned* words) {
    if (g_shift_write)  // BRAM[k]=words[k+1]（k<24575），bram[0]=上一事务尾字
        for (int w = 0; w < 24575; ++w) lcd.wr(w * 4, words[w + 1]);
    else
        for (int w = 0; w < 24576; ++w) lcd.wr(w * 4, words[w]);
}

// 写通路标定：word[j] = j（唯一可识别）写入 → --dump-lcd 读出实际映射 f(bram位置)=S序号
int lcd_ramp_run() {
    iryl::Uio lcd;
    if (!lcd.open_by_name("ir-lcd-bram")) { fprintf(stderr, "[lcd] ir-lcd-bram UIO 缺失\n"); return 1; }
    static unsigned words[24576];
    for (int j = 0; j < 24576; ++j) words[j] = (unsigned)j;
    lcd_wr_words(lcd, words);
    fprintf(stderr, "[lcd] ramp 已写入\n");
    return 0;
}

// ---- LCD 入口探针：把每拍写入帧存的 words 原样落盘（Agent 视觉审查；--lcd-probe 开启）----
// 帧文件 <prefix><seq%depth>.bin（24576×4B，先 .tmp 再 rename 原子化）；meta 追加 seq/lo/hi 供色调观测
std::string g_probe_prefix;
int g_probe_every = 1, g_probe_depth = 4;
unsigned long g_probe_seq = 0;

void lcd_probe_commit(const unsigned* words, unsigned lo_meta, unsigned hi_meta) {
    if (g_probe_prefix.empty()) return;
    const int every = g_probe_every < 1 ? 1 : g_probe_every;
    if (g_probe_seq % (unsigned long)every) { ++g_probe_seq; return; }
    char path[256], tmp[264];
    std::snprintf(path, sizeof path, "%s%lu.bin", g_probe_prefix.c_str(), g_probe_seq % (unsigned long)g_probe_depth);
    std::snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (FILE* f = fopen(tmp, "wb")) {
        fwrite(words, 4, 24576, f);
        fclose(f);
        rename(tmp, path);
    }
    if (FILE* m = fopen((g_probe_prefix + "meta.log").c_str(), "a")) {
        fprintf(m, "%lu lo=%u hi=%u\n", g_probe_seq, lo_meta, hi_meta);
        fclose(m);
    }
    ++g_probe_seq;
}

// 灰度 256×192 → ×2 放大 RGB565 → LCD 帧存（24576 字，每字 2 像素，低半字=偶数列）
void lcd_write_gray(iryl::Uio& lcd, const unsigned char* gray, unsigned lo_meta = 0, unsigned hi_meta = 0) {
    fprintf(stderr, "[lcd] w: fill words\n");
    static unsigned words[24576];
    for (int sy = 0; sy < 192; ++sy) {
        const unsigned char* row = gray + sy * 256;
        unsigned* wrow = words + sy * 128;
        for (int sx = 0; sx < 256; ++sx) {
            const unsigned g = row[sx];
            const unsigned rgb565 = ((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3);
            if (sx & 1) wrow[sx >> 1] |= rgb565 << 16;
            else wrow[sx >> 1] = rgb565;
        }
    }
    // 写通路配对是位流时序竞态：旧位流数据滞后一字（--lcd-shift-write 补偿），ILA 位流实证恒等。
    // 每换位流后必须用 --lcd-test + --dump-lcd 全帧比对重验（docs/metrics/p3/lcd_write_shift.md）。
    lcd_wr_words(lcd, words);
    lcd_probe_commit(words, lo_meta, hi_meta);
}

int lcd_test_run() {
    fprintf(stderr, "[lcd] step1 open\n");
    iryl::Uio lcd;
    if (!lcd.open_by_name("ir-lcd-bram")) { fprintf(stderr, "[lcd] ir-lcd-bram UIO 缺失（dtb/位流）\n"); return 1; }
    fprintf(stderr, "[lcd] step2 fill\n");
    static unsigned char gray[256 * 192];
    for (int y = 0; y < 192; ++y)
        for (int x = 0; x < 256; ++x)
            gray[y * 256 + x] = (unsigned char)(x * 255 / 255 + (y / 16) * 8);
    fprintf(stderr, "[lcd] step3 write\n");
    lcd_write_gray(lcd, gray);
    fprintf(stderr, "[lcd] step4 done\n");
    return 0;
}

// 调试：连拍 N 帧原始 YUYV（场景保持静止，供 PC 算时域噪声定降噪参数）
int cam_dump_run(const std::string& dev, unsigned n) {
    iryl::V4l2Capture cam;
    if (!cam.open(dev.c_str(), 256, 192) || !cam.start()) return 1;
    FILE* f = fopen("/tmp/cam_seq.yuyv", "wb");
    if (!f) { perror("cam_dump"); return 1; }
    unsigned saved = 0;
    unsigned char buf[256 * 192 * 2];
    while (saved < n) {
        const unsigned got = cam.latest(buf, sizeof buf);
        if (got) { fwrite(buf, 1, got, f); ++saved; }
        else ::usleep(2000);
    }
    fclose(f);
    fprintf(stderr, "[cam] %u 帧 → /tmp/cam_seq.yuyv\n", saved);
    return 0;
}

// ---- LCD 显示管线（显示专用，与推理预处理契约无关）----
// 时域：14 位域运动自适应 EMA（静止累积降噪，|Δ|>阈值直通防拖影）
// 色调：每帧 16384-bin 直方图 → p0.5/p99.5 百分位裁剪窗口（窗口时间平滑防跳变）→ 线性 LUT
// 色阶：4×4 Bayer 有序抖动 → 256 项色板（gray=白热 / ironbow=伪彩）→ RGB565
static const unsigned char bayer4[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
static const int LCD_MOT_TH = 24;  // DN；由 scripts/cam_sigma.py 量化后校准
static unsigned short lcd_pal[256];

void lcd_build_palette(const std::string& name) {
    if (name == "ironbow") {
        const float st[][3] = {{0, 0, 0}, {64, 0, 96}, {192, 32, 32}, {240, 160, 0}, {255, 255, 128}};
        const float tp[] = {0.f, 0.25f, 0.5f, 0.75f, 1.f};
        for (int i = 0; i < 256; ++i) {
            const float t = i / 255.f;
            int k = 0;
            while (k < 3 && t > tp[k + 1]) ++k;
            const float u = (t - tp[k]) / (tp[k + 1] - tp[k]);
            const unsigned r = (unsigned)(st[k][0] + (st[k + 1][0] - st[k][0]) * u);
            const unsigned g = (unsigned)(st[k][1] + (st[k + 1][1] - st[k][1]) * u);
            const unsigned b = (unsigned)(st[k][2] + (st[k + 1][2] - st[k][2]) * u);
            lcd_pal[i] = (unsigned short)((r >> 3 << 11) | (g >> 2 << 5) | (b >> 3));
        }
    } else {  // gray：白热，与旧路径同构
        for (int i = 0; i < 256; ++i)
            lcd_pal[i] = (unsigned short)(((i >> 3) << 11) | ((i >> 2) << 5) | (i >> 3));
    }
}

// 灰度索引 → 色板 → RGB565 帧存（低半字=偶源列；抖动偏移已在调用方应用）
void lcd_write_index(iryl::Uio& lcd, const unsigned char* idx8, unsigned lo_meta, unsigned hi_meta) {
    static unsigned words[24576];
    for (int sy = 0; sy < 192; ++sy) {
        const unsigned char* row = idx8 + sy * 256;
        unsigned* wrow = words + sy * 128;
        for (int sx = 0; sx < 256; sx += 2)
            wrow[sx >> 1] = (unsigned)lcd_pal[row[sx]] | ((unsigned)lcd_pal[row[sx + 1]] << 16);
    }
    lcd_wr_words(lcd, words);  // 同 lcd_write_gray：写通路模式见该处注释
    lcd_probe_commit(words, lo_meta, hi_meta);
}

void lcd_pipeline_tick(iryl::Uio& lcd, const unsigned char* yuy2) {
    static unsigned short ema[256 * 192];
    static unsigned hist[16384];
    static unsigned short lut[16384];
    static unsigned lo_sm = 0, hi_sm = 16383;
    static bool init = false;
    static unsigned char idx8[256 * 192];

    static unsigned short cur[256 * 192];
    for (int i = 0; i < 256 * 192; ++i)
        cur[i] = (unsigned short)(((unsigned)yuy2[2 * i] | ((unsigned)yuy2[2 * i + 1] << 8)) >> 2);
    if (!init) {
        memcpy(ema, cur, sizeof ema);
        init = true;
    } else {
        for (int i = 0; i < 256 * 192; ++i) {
            const int d = (int)cur[i] - (int)ema[i];
            ema[i] = (unsigned short)((d > LCD_MOT_TH || d < -LCD_MOT_TH) ? cur[i] : (int)ema[i] + (d >> 2));
        }
    }

    memset(hist, 0, sizeof hist);
    for (int i = 0; i < 256 * 192; ++i) ++hist[ema[i]];
    const unsigned n = 256u * 192u, t_lo = n / 200, t_hi = n - 1 - n / 200;
    unsigned acc = 0;
    int lo = 0, hi = 16383;
    bool got_lo = false;
    for (int v = 0; v < 16384; ++v) {
        acc += hist[v];
        if (!got_lo && acc >= t_lo) { lo = v; got_lo = true; }
        if (acc >= t_hi) { hi = v; break; }
    }
    lo_sm += (unsigned)((int)(lo - (int)lo_sm) >> 3);
    hi_sm += (unsigned)((int)(hi - (int)hi_sm) >> 3);
    if (hi_sm <= lo_sm) hi_sm = lo_sm + 1;
    const unsigned gain = (255u << 8) / (hi_sm - lo_sm);
    for (int v = 0; v < 16384; ++v) {
        const unsigned p = (unsigned)((v > (int)lo_sm ? v - (int)lo_sm : 0) * gain) >> 8;
        lut[v] = (unsigned short)(p > 255 ? 255 : p);
    }

    for (int y = 0; y < 192; ++y) {
        const unsigned char* bt = bayer4[y & 3];
        for (int x = 0; x < 256; ++x) {
            const int g = lut[ema[y * 256 + x]] + (int)bt[x & 3] - 8;
            idx8[y * 256 + x] = (unsigned char)(g < 0 ? 0 : (g > 255 ? 255 : g));
        }
    }
    lcd_write_index(lcd, idx8, lo_sm, hi_sm);
}

int serve_live(const Args& a) {
    ncnn::Net net;
    if (!load_net(net, a)) return 1;
    iryl::PlPath path;
    if (a.pl && !path.init()) return 1;
    if (a.pl_full) {
        if (!g_pf.init(a.pl_blob.c_str(), a.pl_ops.c_str())) {
            fprintf(stderr, "[pl-full] init fail: %s\n", g_pf.err.c_str()); return 1;
        }
        g_pf_on = true;
        fprintf(stderr, "[pl-full] ready\n");
    }
    iryl::V4l2Capture cam;
    if (a.uvc.empty()) { fprintf(stderr, "--live 需要配 --uvc [设备]\n"); return 2; }
    if (!cam.open(a.uvc.c_str(), 256, 192) || !cam.start()) return 1;
    iryl::Uio lcd;
    bool lcd_ok = false;
    if (a.lcd) {
        lcd_ok = lcd.open_by_name("ir-lcd-bram");
        fprintf(stderr, "[lcd] 帧存 UIO %s\n", lcd_ok ? "已映射" : "缺失（--lcd 忽略）");
        if (lcd_ok && !a.lcd_legacy) {
            lcd_build_palette(a.lcd_palette);
            fprintf(stderr, "[lcd] 显示管线开（色板 %s，运动阈值 %d DN）\n", a.lcd_palette.c_str(), LCD_MOT_TH);
        }
        if (lcd_ok && !a.lcd_probe.empty()) {
            g_probe_prefix = a.lcd_probe;
            g_probe_every = a.lcd_probe_every;
            g_probe_depth = a.lcd_probe_depth < 1 ? 1 : a.lcd_probe_depth;
            const size_t slash = g_probe_prefix.find_last_of('/');
            if (slash != std::string::npos && slash > 0) ::mkdir(g_probe_prefix.substr(0, slash).c_str(), 0755);
            fprintf(stderr, "[lcd] 探针开 %s every=%d depth=%d\n", g_probe_prefix.c_str(), g_probe_every, g_probe_depth);
        }
        if (lcd_ok && a.lcd_shift_write) {
            g_shift_write = 1;
            fprintf(stderr, "[lcd] 写通路左移补偿开（旧位流竞态）\n");
        }
    }

    // 推流/推理解耦：推理线程每 ~1.34s 出一次框（json/lo/gain），主循环每 ~200ms 推一帧最新画面。
    // IRYR+IRYF 帧序协议不变，客户端零改动；框相对画面滞后一个推理周期属预期（标注延迟）。
    struct LiveShared {
        std::mutex mtx;
        std::string json = "{}";
        bool json_valid = false;  // 首帧推理完成前不推流（占位 json 会被客户端按缺字段拒收）
        unsigned lo = 0, gain = 4;
        unsigned char cam[256 * 192 * 2];
        unsigned cam_len = 0;
        std::vector<unsigned char> pl_frame;  // --pl 时 IRYF 用推理输出快照（PL 画面与推理同节奏）
    } sh;
    if (a.pl) sh.pl_frame.resize(iryl::OUT_LEN);

    unsigned long count = 0, alarms = 0;
    std::thread infer_thr([&] {
        unsigned char buf[256 * 192 * 2];
        for (;;) {
            unsigned len = 0, lo = 0, gain = 4;
            {
                std::lock_guard<std::mutex> lk(sh.mtx);
                len = sh.cam_len;
                if (len) memcpy(buf, sh.cam, len);
                lo = sh.lo;
                gain = sh.gain;
            }
            if (len == 0) { ::usleep(5000); continue; }
            std::string j = a.pl ? infer_pl(net, path, buf, len, a.imgsz, "uvc", cam.width(), cam.height())
                                 : infer_arm_raw(net, buf, len, a.imgsz, lo, gain, "uvc", cam.width(), cam.height());
            const bool alarm = j.find("\"alarm\":1") != std::string::npos;
            set_alarm_led(alarm);
            {
                std::lock_guard<std::mutex> lk(sh.mtx);
                sh.json = j;
                sh.json_valid = true;
                if (!a.pl) { sh.lo = lo; sh.gain = gain; }
                else memcpy(sh.pl_frame.data(), path.out, iryl::OUT_LEN);
            }
            ++count;
            if (alarm) ++alarms;
            if (count % 40 == 0)
                fprintf(stderr, "[live] frames=%lu alarms=%lu %s\n", count, alarms, j.c_str());
        }
    });

    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)a.port);
    if (::bind(srv, (sockaddr*)&addr, sizeof addr) != 0) { perror("bind"); return 1; }
    ::listen(srv, 1);
    fcntl(srv, F_SETFL, fcntl(srv, F_GETFL, 0) | O_NONBLOCK);
    fprintf(stderr, "[ir_infer] live: uvc=%s pl=%d port=%d imgsz=%d\n", a.uvc.c_str(), a.pl ? 1 : 0, a.port, a.imgsz);

    int cli = -1;
    unsigned char buf[256 * 192 * 2];
    std::vector<unsigned char> rgb(iryl::OUT_LEN);
    auto last_send = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto last_feed = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto last_lcd = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto last_cam_good = std::chrono::steady_clock::now();
    auto last_cam_retry = std::chrono::steady_clock::now();
    while (true) {
        if (cli < 0) {
            cli = ::accept(srv, 0, 0);
        } else {
            char hdr[8];
            const ssize_t r = ::recv(cli, hdr, 8, MSG_PEEK | MSG_DONTWAIT);
            if (r == 0) {
                ::close(cli);
                cli = -1;
            } else if (r == 8 && memcmp(hdr, "IRYZ", 4) == 0 && recv_bytes(cli, hdr, 8)) {
                unsigned len = 0;
                memcpy(&len, hdr + 4, 4);
                if (len > 0 && len < 65536) {
                    std::vector<char> body(len);
                    if (recv_bytes(cli, &body[0], len)) {
                        const bool ok = parse_zone(std::string(&body[0], len));
                        fprintf(stderr, "[zone] %s points=%d\n", ok ? "set" : "rejected", g_zone.n);
                    }
                }
            }
        }
        const auto now = std::chrono::steady_clock::now();
        // 喂帧给推理线程独立节拍（50ms）——推流被 ready 门控期间推理也要有输入，否则首帧死锁
        if (now - last_feed >= std::chrono::milliseconds(50)) {
            const unsigned n = cam.latest(buf, sizeof buf);
            if (n > 0) {
                std::lock_guard<std::mutex> lk(sh.mtx);
                memcpy(sh.cam, buf, n);
                sh.cam_len = n;
                last_cam_good = now;
            }
            last_feed = now;
        }
        g_cam_ok = (now - last_cam_good < std::chrono::milliseconds(4000)) ? 1 : 0;
        if (!g_cam_ok && now - last_cam_retry >= std::chrono::seconds(6)) {
            last_cam_retry = now;
            if (cam.open(a.uvc.c_str(), 256, 192) && cam.start()) {
                fprintf(stderr, "[uvc] auto-reconnect OK %s\n", a.uvc.c_str());
                last_cam_good = now;
            }
        }
        bool ready = false;
        {
            std::lock_guard<std::mutex> lk(sh.mtx);
            ready = sh.json_valid;
        }
        if (cli >= 0 && ready && now - last_send >= std::chrono::milliseconds(180)) {
            std::string json;
            unsigned lo, gain;
            {
                std::lock_guard<std::mutex> lk(sh.mtx);
                json = sh.json;
                lo = sh.lo;
                gain = sh.gain;
            }
            yuy2_to_rgb320(buf, lo, gain, rgb.data());
            const unsigned char* frame_out = a.pl ? sh.pl_frame.data() : rgb.data();
            if (!send_msg(cli, "IRYR", json.data(), (unsigned)json.size()) ||
                !send_msg(cli, "IRYF", frame_out, iryl::OUT_LEN)) {
                ::close(cli);
                cli = -1;
            }
            last_send = now;
        }
        // LCD 独立节拍：不依赖 TCP 客户端，无人连接时也持续显示最新画面
        if (lcd_ok && now - last_lcd >= std::chrono::milliseconds(180)) {
            const unsigned n = cam.latest(buf, sizeof buf);
            if (n > 0) {
                if (a.lcd_legacy) {
                    unsigned lo, gain;
                    {
                        std::lock_guard<std::mutex> lk(sh.mtx);
                        lo = sh.lo;
                        gain = sh.gain;
                    }
                    thread_local unsigned char gray[256 * 192];
                    yuy2_to_gray256(buf, lo, gain, gray);
                    lcd_write_gray(lcd, gray, lo, gain);
                } else {
                    lcd_pipeline_tick(lcd, buf);
                }
                last_lcd = now;
            }
        }
        ::usleep(2000);
    }
}
#endif  // __linux__

} // namespace

int main(int argc, char** argv) {
    Args a = parse_args(argc, argv);
#ifdef __linux__
    if (a.pl_test) return pl_loopback_test((unsigned)(a.pl_test_bytes > 0 ? a.pl_test_bytes : (int)iryl::OUT_LEN));
    if (a.lcd_test) return lcd_test_run();
    if (a.lcd_ramp) return lcd_ramp_run();
    if (a.dump_cam > 0) return cam_dump_run(a.uvc, (unsigned)a.dump_cam);
    if (!a.dump_lcd.empty()) {
        iryl::Uio lcd;
        if (!lcd.open_by_name("ir-lcd-bram")) { fprintf(stderr, "[lcd] ir-lcd-bram UIO 缺失\n"); return 1; }
        FILE* f = fopen(a.dump_lcd.c_str(), "wb");
        if (!f) { perror("dump_lcd"); return 1; }
        fwrite(lcd.map, 1, 24576u * 4u, f);
        fclose(f);
        fprintf(stderr, "[lcd] 帧存已转储 %s\n", a.dump_lcd.c_str());
        return 0;
    }
#endif
    if (a.model.empty() || a.bins.empty()) {
        fprintf(stderr, "usage: %s (--port N | --image F | --live | --pl-test) --model M.param --bins M.bin "
                        "[--imgsz 320] [--uio|--devmem] [--pl [--uvc [dev]] [--live]]\n", argv[0]);
        return 2;
    }
#ifdef __linux__
    if (a.live) return serve_live(a);
#endif

    if (!a.image.empty()) {
        // 静态图模式 = A4 go/no-go 探针: stdout 一行 JSON
        FILE* f = fopen(a.image.c_str(), "rb");
        if (!f) { perror("image"); return 1; }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        std::vector<unsigned char> jpg((size_t)n);
        if (fread(&jpg[0], 1, (size_t)n, f) != (size_t)n) { fclose(f); return 1; }
        fclose(f);

        ncnn::Net net;
        if (!load_net(net, a)) return 1;

#ifdef __linux__
        // --pl-full：A4 静态图探针可走 PL 整网引擎（63 conv 在 PL，胶水/尾部在 ARM）。
        // init 失败只打印并继续（fp32 回退），不退出。不带 --pl-full 时本块整体跳过，行为与旧版逐字节一致。
        // imgsz 守卫：PL 链 320 原生，g_pf_on 只在 imgsz==320 时武装——本图分支与 .yuy2 分支共用该
        // 开关（.yuy2 的 rgb 经 infer_pl/infer_arm_raw 进 extract_dets，无 imgsz 二次守卫），≠320 一律 fp32。
        if (a.pl_full) {
            if (a.imgsz != 320) {
                fprintf(stderr, "[pl-full] skip: imgsz!=320 (pl 链固定 320)\n");
            } else if (g_pf.init(a.pl_blob.c_str(), a.pl_ops.c_str())) {
                g_pf_on = true;
                fprintf(stderr, "[pl-full] ready\n");
            } else {
                fprintf(stderr, "[pl-full] init fail: %s\n", g_pf.err.c_str());
            }
        }
        if (a.image.size() > 5 && a.image.compare(a.image.size() - 5, 5, ".yuy2") == 0) {
            // 原始帧。--pl：走 FPGA 预处理，--dump 把 FPGA 输出落盘（板端对拍 P2）；
            // 不带 --pl：走 ARM 侧回退，跑两遍后用统计出的窗口出结果（与板上逐帧行为一致）
            std::string json;
            if (a.pl) {
                iryl::PlPath path;
                if (!path.init()) return 1;
                // 第一帧用全量程窗口，只用来取整帧统计；第二帧起才是板上的稳态行为，对拍与落盘都取第二帧
                infer_pl(net, path, &jpg[0], (unsigned)jpg.size(), a.imgsz, "raw", 256, 192);
                g_dump_path = a.dump;
                json = infer_pl(net, path, &jpg[0], (unsigned)jpg.size(), a.imgsz, "raw", 256, 192);
            } else {
                unsigned lo = 0, gain = 4;
                infer_arm_raw(net, &jpg[0], (unsigned)jpg.size(), a.imgsz, lo, gain, "raw", 256, 192);
                json = infer_arm_raw(net, &jpg[0], (unsigned)jpg.size(), a.imgsz, lo, gain, "raw", 256, 192,
                                     a.dump.empty() ? 0 : a.dump.c_str());
            }
            printf("%s\n", json.c_str());
            return 0;
        }
        // 非 .yuy2 静态图且 --pl-full 初始化成功：letterbox→量化→PL 整网→尾部→解码（fp32 回退在函数内）
        if (g_pf_on) {
            int w = 0, h = 0;
            double pre = 0, infer = 0, post = 0;
            std::string json = infer_once_pl(net, &jpg[0], (int)jpg.size(), a.imgsz, w, h, pre, infer, post);
            printf("%s\n", json.c_str());
            return 0;
        }
#endif

        Uio ctrl, st;
        bool uio_ok = false;
        if (a.devmem) {
            uio_ok = ctrl.map_addr(IRYL_GPIO_CTRL) && st.map_addr(IRYL_GPIO_STATUS);
            fprintf(stderr, "[devmem] ctrl=%s status=%s\n", ctrl.regs ? "ok" : "MISS", st.regs ? "ok" : "MISS");
        } else if (a.uio) {
            uio_ok = ctrl.open(0) && st.open(1);
            fprintf(stderr, "[uio] ctrl=%s status=%s\n", uio_ok ? "ok" : "MISS", uio_ok ? "ok" : "MISS");
        }
        int w = 0, h = 0;
        double pre = 0, infer = 0, post = 0;
        std::string json = infer_once(net, &jpg[0], (int)jpg.size(), a.imgsz, w, h, pre, infer, post,
                                      uio_ok ? &ctrl : 0, uio_ok ? &st : 0);
        printf("%s\n", json.c_str());
        return 0;
    }
    return serve(a);
}
