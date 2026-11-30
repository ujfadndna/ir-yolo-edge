#include "v4l2_cap.h"

#ifdef __linux__

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace iryl {

V4l2Capture::~V4l2Capture() {
    stop();
    for (int i = 0; i < 4; ++i)
        if (buf_[i] && buf_[i] != MAP_FAILED) ::munmap(buf_[i], len_[i]);
    if (fd_ >= 0) ::close(fd_);
    std::free(hold_);
}

bool V4l2Capture::open(const char* dev, int w, int h) {
    stop();  // 断流自愈：先停旧采集线程、清理旧缓冲/句柄，再重开（支持相机重枚举后自动恢复）
    for (int i = 0; i < 4; ++i) {
        if (buf_[i] && buf_[i] != MAP_FAILED) ::munmap(buf_[i], len_[i]);
        buf_[i] = 0; len_[i] = 0;
    }
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    std::free(hold_); hold_ = 0; hold_len_ = 0; fresh_ = false;
    fd_ = ::open(dev, O_RDWR);
    if (fd_ < 0) {
        std::fprintf(stderr, "[uvc] open %s: %s\n", dev, std::strerror(errno));
        return false;
    }
    v4l2_capability cap;
    std::memset(&cap, 0, sizeof cap);
    if (::ioctl(fd_, VIDIOC_QUERYCAP, &cap) < 0 || !(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) ||
        !(cap.capabilities & V4L2_CAP_STREAMING)) {
        std::fprintf(stderr, "[uvc] %s 不是支持流式采集的视频设备\n", dev);
        return false;
    }
    v4l2_format fmt;
    std::memset(&fmt, 0, sizeof fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = static_cast<unsigned>(w);
    fmt.fmt.pix.height = static_cast<unsigned>(h);
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (::ioctl(fd_, VIDIOC_S_FMT, &fmt) < 0) {
        std::fprintf(stderr, "[uvc] S_FMT %dx%d YUYV: %s\n", w, h, std::strerror(errno));
        return false;
    }
    if (fmt.fmt.pix.width != static_cast<unsigned>(w) || fmt.fmt.pix.height != static_cast<unsigned>(h) ||
        fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV) {
        std::fprintf(stderr, "[uvc] 格式不符：得到 %ux%u %#x，要求 %dx%d YUYV\n", fmt.fmt.pix.width, fmt.fmt.pix.height,
                     fmt.fmt.pix.pixelformat, w, h);
        return false;
    }
    w_ = static_cast<int>(fmt.fmt.pix.width);
    h_ = static_cast<int>(fmt.fmt.pix.height);

    v4l2_streamparm par;  // 帧间隔 1/25 s，设不上不致命
    std::memset(&par, 0, sizeof par);
    par.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    par.parm.capture.timeperframe.numerator = 1;
    par.parm.capture.timeperframe.denominator = 25;
    ::ioctl(fd_, VIDIOC_S_PARM, &par);

    v4l2_requestbuffers req;
    std::memset(&req, 0, sizeof req);
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (::ioctl(fd_, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
        std::fprintf(stderr, "[uvc] REQBUFS: %s\n", std::strerror(errno));
        return false;
    }
    for (unsigned i = 0; i < req.count && i < 4; ++i) {
        v4l2_buffer b;
        std::memset(&b, 0, sizeof b);
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        if (::ioctl(fd_, VIDIOC_QUERYBUF, &b) < 0) {
            std::fprintf(stderr, "[uvc] QUERYBUF %u: %s\n", i, std::strerror(errno));
            return false;
        }
        len_[i] = b.length;
        buf_[i] = static_cast<unsigned char*>(::mmap(0, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, b.m.offset));
        if (buf_[i] == MAP_FAILED) {
            buf_[i] = 0;
            std::fprintf(stderr, "[uvc] mmap buffer %u: %s\n", i, std::strerror(errno));
            return false;
        }
        if (::ioctl(fd_, VIDIOC_QBUF, &b) < 0) {
            std::fprintf(stderr, "[uvc] QBUF %u: %s\n", i, std::strerror(errno));
            return false;
        }
    }
    hold_ = static_cast<unsigned char*>(std::malloc(static_cast<size_t>(w_) * h_ * 2));
    if (!hold_) return false;
    std::fprintf(stderr, "[uvc] %s: %dx%d YUYV，%u 个缓冲，每帧 %u 字节\n", dev, w_, h_, req.count, w_ * h_ * 2);
    return true;
}

bool V4l2Capture::start() {
    if (streaming_ || fd_ < 0) return streaming_;
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (::ioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
        std::fprintf(stderr, "[uvc] STREAMON: %s\n", std::strerror(errno));
        return false;
    }
    running_ = true;
    if (pthread_create(&th_, 0, trampoline, this) != 0) {
        running_ = false;
        ::ioctl(fd_, VIDIOC_STREAMOFF, &type);
        return false;
    }
    streaming_ = true;
    return true;
}

void V4l2Capture::stop() {
    if (!streaming_) return;
    running_ = false;
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;  // STREAMOFF 会唤醒阻塞中的 DQBUF
    ::ioctl(fd_, VIDIOC_STREAMOFF, &type);
    pthread_join(th_, 0);
    streaming_ = false;
}

void* V4l2Capture::trampoline(void* arg) {
    static_cast<V4l2Capture*>(arg)->loop();
    return 0;
}

void V4l2Capture::loop() {
    const unsigned frame_bytes = static_cast<unsigned>(w_ * h_ * 2);
    while (running_) {
        v4l2_buffer b;
        std::memset(&b, 0, sizeof b);
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        if (::ioctl(fd_, VIDIOC_DQBUF, &b) < 0) {
            if (errno == EINTR) continue;
            if (running_) std::fprintf(stderr, "[uvc] DQBUF: %s\n", std::strerror(errno));
            break;
        }
        const unsigned n = b.bytesused < frame_bytes ? b.bytesused : frame_bytes;
        pthread_mutex_lock(&mu_);
        std::memcpy(hold_, buf_[b.index], n);
        hold_len_ = n;
        fresh_ = true;
        ++frames_;
        pthread_mutex_unlock(&mu_);
        if (::ioctl(fd_, VIDIOC_QBUF, &b) < 0) {
            std::fprintf(stderr, "[uvc] QBUF: %s\n", std::strerror(errno));
            break;
        }
    }
}

unsigned V4l2Capture::latest(unsigned char* out, unsigned cap) {
    pthread_mutex_lock(&mu_);
    unsigned n = 0;
    if (fresh_ && hold_len_ <= cap) {
        std::memcpy(out, hold_, hold_len_);
        n = hold_len_;
        fresh_ = false;
    }
    pthread_mutex_unlock(&mu_);
    return n;
}

unsigned long V4l2Capture::frames() {
    pthread_mutex_lock(&mu_);
    const unsigned long n = frames_;
    pthread_mutex_unlock(&mu_);
    return n;
}

} // namespace iryl

#endif
