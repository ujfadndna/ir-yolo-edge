// v4l2_cap.h — 板端 UVC 相机采集（Linux 专用）：V4L2 内存映射流式采集，后台线程只保留最新一帧。
// Tiny1-B 的 256×192 流是 YUYV（每像素 16 位小端，装载 14 位数据），这里不做任何转换，原样交给 FPGA。
#pragma once

#ifdef __linux__

#include <pthread.h>

#include <stdint.h>

namespace iryl {

class V4l2Capture {
 public:
    V4l2Capture() {}
    ~V4l2Capture();
    // dev 形如 /dev/video0。协商不到指定的 YUYV 分辨率则返回 false，原因打到 stderr
    bool open(const char* dev, int w, int h);
    bool start();
    void stop();
    // 把最新一帧拷到 out（最多 cap 字节）并返回字节数；自上次调用以来没有新帧则返回 0。线程安全。
    unsigned latest(unsigned char* out, unsigned cap);
    unsigned long frames();
    int width() const { return w_; }
    int height() const { return h_; }

 private:
    V4l2Capture(const V4l2Capture&);
    V4l2Capture& operator=(const V4l2Capture&);
    void loop();
    static void* trampoline(void* arg);

    int fd_ = -1;
    int w_ = 0, h_ = 0;
    unsigned char* buf_[4] = {0, 0, 0, 0};
    unsigned len_[4] = {0, 0, 0, 0};
    bool streaming_ = false;
    bool running_ = false;
    pthread_t th_;
    pthread_mutex_t mu_ = PTHREAD_MUTEX_INITIALIZER;
    unsigned char* hold_ = 0;
    unsigned hold_len_ = 0;
    bool fresh_ = false;
    unsigned long frames_ = 0;
};

} // namespace iryl

#endif
