#include "screencopy.hpp"

#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include <cerrno>
#include <climits>
#include <cmath>
#include <opencv2/imgproc.hpp>
#include <stdexcept>
#include <sys/mman.h>
#include <system_error>
#include <unistd.h>

namespace hyprptr {
namespace {

int bytes_per_pixel(uint32_t format) {
    switch (format) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
    case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_XBGR8888:
        return 4;
    case WL_SHM_FORMAT_RGB888:
    case WL_SHM_FORMAT_BGR888:
        return 3;
    default:
        return 0;
    }
}

void orient_image(cv::Mat& image, const MonitorInfo& monitor) {
    // Hyprland 0.57 renders screencopy buffers in the output's logical orientation.
    // Legacy quarter-turn captures can be recognized by their transposed aspect ratio.
    const int transform = monitor.transform;
    if (transform != WL_OUTPUT_TRANSFORM_90 && transform != WL_OUTPUT_TRANSFORM_270 &&
        transform != WL_OUTPUT_TRANSFORM_FLIPPED_90 && transform != WL_OUTPUT_TRANSFORM_FLIPPED_270)
        return;
    if (monitor.w <= 0 || monitor.h <= 0)
        return;
    const double aspect = std::log(monitor.w / monitor.h);
    const double captured = std::log(static_cast<double>(image.cols) / image.rows);
    if (std::abs(captured - aspect) <= std::abs(captured + aspect) + 0.01)
        return;
    const bool clockwise = transform == WL_OUTPUT_TRANSFORM_270 ||
                           transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
    if (transform >= WL_OUTPUT_TRANSFORM_FLIPPED)
        cv::flip(image, image, 1);
    cv::rotate(image, image, clockwise ? cv::ROTATE_90_CLOCKWISE : cv::ROTATE_90_COUNTERCLOCKWISE);
}

} // namespace

ShmBuffer::ShmBuffer(wl_shm* shm, uint32_t width, uint32_t height, uint32_t stride,
                     uint32_t format) {
    const uint64_t bytes = uint64_t{stride} * height;
    if (!width || !height || !stride || width > INT_MAX || bytes > INT_MAX)
        throw std::runtime_error("Invalid Wayland SHM buffer dimensions");

    const int fd = memfd_create("hyprptr-shm", MFD_CLOEXEC);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "memfd_create");
    if (ftruncate(fd, bytes) < 0) {
        const int error = errno;
        close(fd);
        throw std::system_error(error, std::generic_category(), "ftruncate");
    }
    void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        const int error = errno;
        close(fd);
        throw std::system_error(error, std::generic_category(), "mmap");
    }
    auto* pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(bytes));
    close(fd);
    if (pool) {
        buffer_ = wl_shm_pool_create_buffer(pool, 0, width, height, stride, format);
        wl_shm_pool_destroy(pool);
    }
    if (!buffer_) {
        munmap(mapping, bytes);
        throw std::runtime_error("Could not create Wayland SHM buffer");
    }
    data_ = static_cast<unsigned char*>(mapping);
    size_ = bytes;
}

ShmBuffer::~ShmBuffer() {
    wl_buffer_destroy(buffer_);
    munmap(data_, size_);
}

Screencopy::Screencopy(zwlr_screencopy_manager_v1* manager, wl_shm* shm, wl_output* output)
    : shm_(shm), frame_(zwlr_screencopy_manager_v1_capture_output(manager, 0, output)) {
    if (!frame_)
        throw std::runtime_error("Could not create screencopy frame");
    static constexpr zwlr_screencopy_frame_v1_listener listener{
        .buffer = on_buffer,
        .flags = on_flags,
        .ready = on_ready,
        .failed = on_failed,
        .damage = [](void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t, uint32_t) {},
        .linux_dmabuf = [](void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t) {},
        .buffer_done = on_buffer_done,
    };
    zwlr_screencopy_frame_v1_add_listener(frame_, &listener, this);
}

Screencopy::~Screencopy() {
    zwlr_screencopy_frame_v1_destroy(frame_);
}

void Screencopy::copy() {
    const int pixel_size = bytes_per_pixel(format_);
    if (buffer_ || done())
        return;
    if (!width_ || !pixel_size || stride_ < uint64_t{width_} * pixel_size) {
        error_ = "No supported SHM format offered by the screencopy frame";
        return;
    }
    try {
        buffer_ = std::make_unique<ShmBuffer>(shm_, width_, height_, stride_, format_);
        zwlr_screencopy_frame_v1_copy(frame_, buffer_->handle());
    } catch (const std::exception& error) {
        error_ = error.what();
    }
}

void Screencopy::on_buffer(void* data, zwlr_screencopy_frame_v1* frame, uint32_t format,
                           uint32_t width, uint32_t height, uint32_t stride) {
    auto& self = *static_cast<Screencopy*>(data);
    self.format_ = format;
    self.width_ = width;
    self.height_ = height;
    self.stride_ = stride;
    if (zwlr_screencopy_frame_v1_get_version(frame) <
        ZWLR_SCREENCOPY_FRAME_V1_BUFFER_DONE_SINCE_VERSION)
        self.copy();
}

void Screencopy::on_flags(void* data, zwlr_screencopy_frame_v1*, uint32_t flags) {
    static_cast<Screencopy*>(data)->y_invert_ = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
}

void Screencopy::on_ready(void* data, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t) {
    static_cast<Screencopy*>(data)->ready_ = true;
}

void Screencopy::on_failed(void* data, zwlr_screencopy_frame_v1*) {
    static_cast<Screencopy*>(data)->error_ = "Compositor could not capture the output";
}

void Screencopy::on_buffer_done(void* data, zwlr_screencopy_frame_v1*) {
    static_cast<Screencopy*>(data)->copy();
}

cv::Mat Screencopy::image(const MonitorInfo& monitor) const {
    if (!ready_ || !buffer_)
        throw std::runtime_error("Screencopy frame did not deliver pixels");

    const int pixel_size = bytes_per_pixel(format_);
    const cv::Mat pixels(height_, width_, CV_8UC(pixel_size), buffer_->data(), stride_);
    const bool rgb = format_ == WL_SHM_FORMAT_ABGR8888 || format_ == WL_SHM_FORMAT_XBGR8888 ||
                     format_ == WL_SHM_FORMAT_BGR888;
    cv::Mat bgr(height_, width_, CV_8UC3);
    if (pixel_size == 4) {
        cv::cvtColor(pixels, bgr, rgb ? cv::COLOR_RGBA2BGR : cv::COLOR_BGRA2BGR);
    } else if (rgb) {
        cv::cvtColor(pixels, bgr, cv::COLOR_RGB2BGR);
    } else {
        pixels.copyTo(bgr);
    }
    if (y_invert_)
        cv::flip(bgr, bgr, 0);
    orient_image(bgr, monitor);
    return bgr;
}

} // namespace hyprptr
