#pragma once

#include "hyprptr/types.hpp"

#include <memory>
#include <opencv2/core.hpp>
#include <wayland-client.h>

struct zwlr_screencopy_manager_v1;
struct zwlr_screencopy_frame_v1;

namespace hyprptr {

class ShmBuffer {
public:
    ShmBuffer(wl_shm* shm, uint32_t width, uint32_t height, uint32_t stride, uint32_t format);
    ~ShmBuffer();
    ShmBuffer(const ShmBuffer&) = delete;
    ShmBuffer& operator=(const ShmBuffer&) = delete;

    wl_buffer* handle() const { return buffer_; }
    unsigned char* data() const { return data_; }

private:
    wl_buffer* buffer_ = nullptr;
    unsigned char* data_ = nullptr;
    size_t size_ = 0;
};

class Screencopy {
public:
    Screencopy(zwlr_screencopy_manager_v1* manager, wl_shm* shm, wl_output* output);
    ~Screencopy();
    Screencopy(const Screencopy&) = delete;
    Screencopy& operator=(const Screencopy&) = delete;

    bool done() const { return ready_ || !error_.empty(); }
    const std::string& error() const { return error_; }
    cv::Mat image(const MonitorInfo& monitor) const;

private:
    void copy();
    static void on_buffer(void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t, uint32_t);
    static void on_flags(void*, zwlr_screencopy_frame_v1*, uint32_t);
    static void on_ready(void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t);
    static void on_failed(void*, zwlr_screencopy_frame_v1*);
    static void on_buffer_done(void*, zwlr_screencopy_frame_v1*);

    wl_shm* shm_;
    zwlr_screencopy_frame_v1* frame_;
    std::unique_ptr<ShmBuffer> buffer_;
    uint32_t format_ = 0, width_ = 0, height_ = 0, stride_ = 0;
    bool ready_ = false, y_invert_ = false;
    std::string error_;
};

} // namespace hyprptr
