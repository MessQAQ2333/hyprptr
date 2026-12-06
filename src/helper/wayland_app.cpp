#include "wayland_app.hpp"

#include "detector.hpp"
#include "hyprptr/protocol.hpp"
#include "renderer.hpp"
#include "screencopy.hpp"

#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
// The vendored XML names a request argument "namespace".
#define namespace namespace_arg
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace

#include <array>
#include <cerrno>
#include <climits>
#include <cmath>
#include <map>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace hyprptr {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using nlohmann::json;

constexpr auto min_retry = 250ms;
constexpr auto max_retry = 5000ms;
constexpr auto capture_timeout = 4s;
constexpr size_t max_queued_bytes = 2 * NdjsonBuffer::max_line_size;

struct SurfaceGlobals {
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    zwlr_layer_shell_v1* shell = nullptr;
    wp_viewporter* viewporter = nullptr;
    wp_fractional_scale_manager_v1* fractional_scale = nullptr;
};

struct OverlayBuffer {
    std::unique_ptr<ShmBuffer> shm;
    int width = 0, height = 0, stride = 0;
    bool busy = false;

    void resize(wl_shm* global, int w, int h) {
        if (shm && width == w && height == h)
            return;
        const int new_stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, w);
        if (new_stride <= 0)
            throw std::runtime_error("Invalid overlay stride");
        shm = std::make_unique<ShmBuffer>(global, w, h, new_stride, WL_SHM_FORMAT_ARGB8888);
        width = w;
        height = h;
        stride = new_stride;
        static constexpr wl_buffer_listener listener{
            [](void* data, wl_buffer*) { static_cast<OverlayBuffer*>(data)->busy = false; }
        };
        wl_buffer_add_listener(shm->handle(), &listener, this);
    }
};

class OverlaySurface {
public:
    OverlaySurface(const SurfaceGlobals& globals, wl_output* output, int output_scale)
        : globals_(globals), output_scale_(output_scale) {
        surface_ = wl_compositor_create_surface(globals.compositor);
        role_ = zwlr_layer_shell_v1_get_layer_surface(globals.shell, surface_, output,
            ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "hyprptr-overlay");
        static constexpr zwlr_layer_surface_v1_listener role_listener{
            [](void* data, zwlr_layer_surface_v1* role, uint32_t serial, uint32_t w, uint32_t h) {
                auto& self = *static_cast<OverlaySurface*>(data);
                zwlr_layer_surface_v1_ack_configure(role, serial);
                if (w > INT_MAX || h > INT_MAX) {
                    self.closed_ = true;
                    return;
                }
                self.configured_ = true;
                self.width_ = static_cast<int>(w);
                self.height_ = static_cast<int>(h);
                self.dirty_ = true;
            },
            [](void* data, zwlr_layer_surface_v1*) {
                static_cast<OverlaySurface*>(data)->closed_ = true;
            }
        };
        zwlr_layer_surface_v1_add_listener(role_, &role_listener, this);
        zwlr_layer_surface_v1_set_size(role_, 0, 0);
        zwlr_layer_surface_v1_set_anchor(role_, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(role_, -1);
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            role_, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);

        auto* region = wl_compositor_create_region(globals.compositor);
        wl_surface_set_input_region(surface_, region);
        wl_region_destroy(region);

        if (globals.viewporter)
            viewport_ = wp_viewporter_get_viewport(globals.viewporter, surface_);
        if (viewport_ && globals.fractional_scale) {
            fractional_ = wp_fractional_scale_manager_v1_get_fractional_scale(globals.fractional_scale,
                                                                              surface_);
            static constexpr wp_fractional_scale_v1_listener listener{
                [](void* data, wp_fractional_scale_v1*, uint32_t scale) {
                    auto& self = *static_cast<OverlaySurface*>(data);
                    self.preferred_scale_ = scale / 120.0;
                    self.dirty_ = true;
                }
            };
            wp_fractional_scale_v1_add_listener(fractional_, &listener, this);
        }
        wl_surface_commit(surface_);
    }

    ~OverlaySurface() {
        if (mapped_ && !closed_) {
            // Hyprland may animate a snapshot of the last buffer on unmap.
            // Clear the visible pixels before the null-buffer commit.
            if (clear_buffer_) {
                if (!viewport_ && wl_surface_get_version(surface_) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
                    wl_surface_set_buffer_scale(surface_, 1);
                wl_surface_attach(surface_, clear_buffer_->handle(), 0, 0);
                wl_surface_damage(surface_, 0, 0, INT_MAX, INT_MAX);
                wl_surface_commit(surface_);
            }
            wl_surface_attach(surface_, nullptr, 0, 0);
            wl_surface_commit(surface_);
        }
        if (frame_)
            wl_callback_destroy(frame_);
        if (fractional_)
            wp_fractional_scale_v1_destroy(fractional_);
        if (viewport_)
            wp_viewport_destroy(viewport_);
        zwlr_layer_surface_v1_destroy(role_);
        wl_surface_destroy(surface_);
    }

    void invalidate() { dirty_ = true; }

    void set_output_scale(int scale) {
        if (output_scale_ != scale) {
            output_scale_ = scale;
            invalidate();
        }
    }

    void draw(const OverlayLayers& layers, const MonitorInfo& monitor) {
        if (!configured_ || closed_ || !dirty_ || frame_)
            return;

        auto slot = std::ranges::find_if(buffers_, [](const OverlayBuffer& b) { return !b.busy; });
        if (slot == buffers_.end())
            return;
        auto dimension = [](double value) {
            if (!std::isfinite(value) || value <= 0 || value >= INT_MAX)
                throw std::runtime_error("Invalid overlay dimensions");
            return static_cast<int>(std::max(1.0, std::round(value)));
        };

        dirty_ = false;
        try {
            const int w = width_ ? width_ : dimension(monitor.w);
            const int h = height_ ? height_ : dimension(monitor.h);
            const double scale = viewport_
                ? (preferred_scale_ > 0 ? preferred_scale_ : monitor.scale)
                : output_scale_;
            const int pw = dimension(w * scale);
            const int ph = dimension(h * scale);
            if (!clear_buffer_)
                clear_buffer_ = std::make_unique<ShmBuffer>(globals_.shm, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
            slot->resize(globals_.shm, pw, ph);
            paint(*slot, w, h, layers);

            if (viewport_)
                wp_viewport_set_destination(viewport_, w, h);
            else if (wl_surface_get_version(surface_) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
                wl_surface_set_buffer_scale(surface_, output_scale_);
            wl_surface_attach(surface_, slot->shm->handle(), 0, 0);
            if (wl_surface_get_version(surface_) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
                wl_surface_damage_buffer(surface_, 0, 0, pw, ph);
            else
                wl_surface_damage(surface_, 0, 0, w, h);

            frame_ = wl_surface_frame(surface_);
            static constexpr wl_callback_listener listener{
                [](void* data, wl_callback* callback, uint32_t) {
                    auto& self = *static_cast<OverlaySurface*>(data);
                    wl_callback_destroy(callback);
                    self.frame_ = nullptr;
                }
            };
            if (frame_)
                wl_callback_add_listener(frame_, &listener, this);
            slot->busy = true;
            mapped_ = true;
            wl_surface_commit(surface_);
        } catch (const std::exception& error) {
            log_error("overlay", error.what());
        }
    }

private:
    static void paint(OverlayBuffer& buffer, int w, int h, const OverlayLayers& layers) {
        std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> image(
            cairo_image_surface_create_for_data(buffer.shm->data(), CAIRO_FORMAT_ARGB32,
                                                buffer.width, buffer.height, buffer.stride),
            cairo_surface_destroy);
        std::unique_ptr<cairo_t, decltype(&cairo_destroy)> cr(cairo_create(image.get()), cairo_destroy);
        cairo_scale(cr.get(), static_cast<double>(buffer.width) / w,
                    static_cast<double>(buffer.height) / h);
        render_overlays(cr.get(), w, h, layers);
        cairo_surface_flush(image.get());
        if (const auto status = cairo_status(cr.get()); status != CAIRO_STATUS_SUCCESS)
            throw std::runtime_error(cairo_status_to_string(status));
    }

    const SurfaceGlobals& globals_;
    int output_scale_;
    wl_surface* surface_ = nullptr;
    zwlr_layer_surface_v1* role_ = nullptr;
    wp_viewport* viewport_ = nullptr;
    wp_fractional_scale_v1* fractional_ = nullptr;
    wl_callback* frame_ = nullptr;
    std::array<OverlayBuffer, 2> buffers_;
    std::unique_ptr<ShmBuffer> clear_buffer_;
    double preferred_scale_ = 0;
    int width_ = 0, height_ = 0;
    bool configured_ = false, closed_ = false, mapped_ = false, dirty_ = true;
};

struct Output {
    explicit Output(wl_output* handle) : handle(handle) {}
    ~Output() {
        overlay.reset();
        if (wl_output_get_version(handle) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
            wl_output_release(handle);
        else
            wl_output_destroy(handle);
    }
    wl_output* handle;
    std::string name;
    int scale = 1;
    std::unique_ptr<OverlaySurface> overlay;
};

struct DetectRequest {
    uint64_t id = 0;
    DetectInput input;
    OverlayVisualConfig visual;
    std::string typed;
};

} // namespace

struct WaylandApp::Impl {
    explicit Impl(std::filesystem::path path)
        : socket_path(std::move(path)), display(wl_display_connect(nullptr)) {}

    ~Impl() {
        if (ipc >= 0)
            close(ipc);
        if (!display)
            return;
        cancel_capture();
        if (startup_sync)
            wl_callback_destroy(startup_sync);
        outputs.clear();
        if (screencopy)
            zwlr_screencopy_manager_v1_destroy(screencopy);
        if (globals.fractional_scale)
            wp_fractional_scale_manager_v1_destroy(globals.fractional_scale);
        if (globals.viewporter)
            wp_viewporter_destroy(globals.viewporter);
        if (globals.shell) {
            if (zwlr_layer_shell_v1_get_version(globals.shell) >= ZWLR_LAYER_SHELL_V1_DESTROY_SINCE_VERSION)
                zwlr_layer_shell_v1_destroy(globals.shell);
            else
                wl_proxy_destroy(reinterpret_cast<wl_proxy*>(globals.shell));
        }
        if (globals.shm)
            wl_shm_destroy(globals.shm);
        if (globals.compositor)
            wl_compositor_destroy(globals.compositor);
        if (registry)
            wl_registry_destroy(registry);
        wl_display_flush(display);
        wl_display_disconnect(display);
    }

    void bind_global(wl_registry* reg, uint32_t name, std::string_view interface, uint32_t version) {
        auto bind = [&](const wl_interface& iface) {
            return wl_registry_bind(reg, name, &iface, std::min(version, static_cast<uint32_t>(iface.version)));
        };
        if (interface == wl_compositor_interface.name && !globals.compositor)
            globals.compositor = static_cast<wl_compositor*>(bind(wl_compositor_interface));
        else if (interface == wl_shm_interface.name && !globals.shm)
            globals.shm = static_cast<wl_shm*>(bind(wl_shm_interface));
        else if (interface == zwlr_layer_shell_v1_interface.name && !globals.shell)
            globals.shell = static_cast<zwlr_layer_shell_v1*>(bind(zwlr_layer_shell_v1_interface));
        else if (interface == wp_viewporter_interface.name && !globals.viewporter)
            globals.viewporter = static_cast<wp_viewporter*>(bind(wp_viewporter_interface));
        else if (interface == wp_fractional_scale_manager_v1_interface.name && !globals.fractional_scale)
            globals.fractional_scale =
                static_cast<wp_fractional_scale_manager_v1*>(bind(wp_fractional_scale_manager_v1_interface));
        else if (interface == zwlr_screencopy_manager_v1_interface.name && !screencopy)
            screencopy = static_cast<zwlr_screencopy_manager_v1*>(bind(zwlr_screencopy_manager_v1_interface));
        else if (interface == wl_output_interface.name) {
            auto output = std::make_unique<Output>(static_cast<wl_output*>(bind(wl_output_interface)));
            static constexpr wl_output_listener listener{
                .geometry = [](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t,
                               const char*, const char*, int32_t) {},
                .mode = [](void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {},
                .done = [](void*, wl_output*) {},
                .scale = [](void* data, wl_output*, int32_t scale) {
                    static_cast<Output*>(data)->scale = std::max(1, scale);
                },
                .name = [](void* data, wl_output*, const char* value) {
                    static_cast<Output*>(data)->name = value;
                },
                .description = [](void*, wl_output*, const char*) {},
            };
            wl_output_add_listener(output->handle, &listener, output.get());
            outputs.emplace(name, std::move(output));
        }
    }

    void schedule_startup_sync() {
        startup_sync = wl_display_sync(display);
        if (!startup_sync)
            throw std::runtime_error("Could not synchronize Wayland registry");
        static constexpr wl_callback_listener listener{
            [](void* data, wl_callback* callback, uint32_t) {
                auto& self = *static_cast<Impl*>(data);
                wl_callback_destroy(callback);
                self.startup_sync = nullptr;
            }
        };
        wl_callback_add_listener(startup_sync, &listener, this);
    }

    void start_registry() {
        registry = wl_display_get_registry(display);
        if (!registry)
            throw std::runtime_error("Could not get Wayland registry");
        static constexpr wl_registry_listener listener{
            [](void* data, wl_registry* reg, uint32_t id, const char* interface, uint32_t version) {
                static_cast<Impl*>(data)->bind_global(reg, id, interface, version);
            },
            [](void* data, wl_registry*, uint32_t id) {
                auto& self = *static_cast<Impl*>(data);
                self.outputs.erase(id);
                if (self.capture && self.capture_output == id)
                    self.finish_capture("Requested output was removed");
            }
        };
        wl_registry_add_listener(registry, &listener, this);
        schedule_startup_sync();
    }

    void advance_startup() {
        if (startup_sync || initialized)
            return;
        if (!registry_bound) {
            registry_bound = true;
            // The second sync waits for the name and scale events from the output binds.
            schedule_startup_sync();
            return;
        }
        if (!globals.compositor || !globals.shm || !globals.shell)
            throw std::runtime_error("Wayland compositor does not provide layer-shell and SHM");
        initialized = true;
    }

    auto find_output(std::string_view name) {
        if (name.empty())
            return outputs.begin();
        return std::ranges::find_if(outputs, [&](const auto& item) { return item.second->name == name; });
    }

    void update_overlays() {
        for (auto& [id, output] : outputs) {
            auto on_output = [&](const auto& layer) {
                if (!layer)
                    return false;
                if (layer->monitor.name.empty())
                    return id == outputs.begin()->first;
                return layer->monitor.name == output->name;
            };
            const OverlayLayers layers{
                on_output(bisect) ? &*bisect : nullptr,
                on_output(detect) && !detect->targets.empty() ? &*detect : nullptr,
                on_output(cheatsheet) ? &*cheatsheet : nullptr,
                on_output(debug_hud) ? &*debug_hud : nullptr,
            };
            if (pending_detect || !layers.visible()) {
                output->overlay.reset();
                continue;
            }
            const MonitorInfo& monitor = layers.bisect ? layers.bisect->monitor
                : layers.detect ? layers.detect->monitor
                : layers.cheatsheet ? layers.cheatsheet->monitor : layers.debug_hud->monitor;
            if (!output->overlay)
                output->overlay = std::make_unique<OverlaySurface>(globals, output->handle, output->scale);
            output->overlay->set_output_scale(output->scale);
            if (redraw)
                output->overlay->invalidate();
            output->overlay->draw(layers, monitor);
        }
        redraw = false;
    }

    void cancel_capture() {
        pending_detect.reset();
        capture.reset();
        if (hide_sync) {
            wl_callback_destroy(hide_sync);
            hide_sync = nullptr;
        }
    }

    void queue_message(const json& message) {
        auto line = message.dump();
        if (line.size() > NdjsonBuffer::max_line_size ||
            queued_bytes + line.size() + 1 > max_queued_bytes) {
            drop_ipc = true;
            return;
        }
        line += '\n';
        queued_bytes += line.size();
        send_queue.push_back(std::move(line));
    }

    void finish_capture(std::string error, std::vector<HintTarget> targets = {}) {
        const auto id = pending_detect->id;
        const bool ok = error.empty();
        if (ok) {
            detect = DetectOverlay{std::move(pending_detect->input.monitor), id, std::move(targets),
                                   std::move(pending_detect->typed), std::move(pending_detect->visual)};
        } else {
            log_debug("screencopy", error);
        }
        queue_message({{"type", "detect_result"}, {"request_id", id}, {"ok", ok}, {"error", error},
                       {"targets", ok ? json(detect->targets) : json::array()}});
        cancel_capture();
        redraw = true;
    }

    void request_capture(DetectRequest request) {
        if (pending_detect)
            finish_capture("Detection superseded by a newer request");
        bisect.reset();
        detect.reset();
        pending_detect = std::move(request);
        capture_deadline = Clock::now() + capture_timeout;
        update_overlays();

        // Complete a display roundtrip in the poll loop after all null-buffer commits.
        hide_sync = wl_display_sync(display);
        if (!hide_sync) {
            finish_capture("Could not synchronize hidden overlays before capture");
            return;
        }
        static constexpr wl_callback_listener listener{
            [](void* data, wl_callback* callback, uint32_t) {
                auto& self = *static_cast<Impl*>(data);
                wl_callback_destroy(callback);
                self.hide_sync = nullptr;
            }
        };
        wl_callback_add_listener(hide_sync, &listener, this);
    }

    void advance_capture() {
        if (!pending_detect)
            return;
        if (Clock::now() >= capture_deadline) {
            finish_capture("Timed out waiting for a screencopy frame");
            return;
        }
        if (hide_sync)
            return;
        if (!capture) {
            const auto output = find_output(pending_detect->input.monitor.name);
            if (!screencopy || output == outputs.end()) {
                finish_capture(!screencopy ? "Compositor does not provide wlr-screencopy"
                                          : "Requested Wayland output was not found");
                return;
            }
            try {
                capture_output = output->first;
                capture = std::make_unique<Screencopy>(screencopy, globals.shm, output->second->handle);
            } catch (const std::exception& error) {
                finish_capture(error.what());
            }
            return;
        }
        if (!capture->done())
            return;
        if (!capture->error().empty()) {
            finish_capture(capture->error());
            return;
        }
        std::vector<HintTarget> targets;
        try {
            auto& input = pending_detect->input;
            input.bgr_frame = capture->image(input.monitor);
            targets = detect_targets(input);
        } catch (const std::exception& error) {
            finish_capture(error.what());
            return;
        }
        finish_capture({}, std::move(targets));
    }

    void clear_submode() {
        if (pending_detect)
            finish_capture("Detection canceled");
        bisect.reset();
        detect.reset();
    }

    void handle_message(const json& message) {
        const auto& type = message.at("type").get_ref<const std::string&>();
        if (type == "overlay_hide") {
            clear_submode();
        } else if (type == "overlay_bisect") {
            const auto stage = message.at("stage").get<std::string>();
            if (stage != "tile" && stage != "bisect")
                throw std::invalid_argument("Invalid bisect stage " + stage);
            BisectOverlay layer{
                message.at("monitor").get<MonitorInfo>(), message.at("scope_rect").get<Rect>(),
                message.at("active_rect").get<Rect>(), stage == "tile" ? BisectStage::Tile : BisectStage::Bisect,
                message.at("cells").get<std::vector<BisectCell>>(), message.value("typed", std::string{}),
                message.value("visual", OverlayVisualConfig{}),
            };
            clear_submode();
            bisect = std::move(layer);
        } else if (type == "detect_request") {
            DetectRequest request;
            request.id = message.at("request_id").get<uint64_t>();
            try {
                request.input.monitor = message.at("monitor").get<MonitorInfo>();
                request.input.scope_rect = message.at("scope_rect").get<Rect>();
                request.input.hint_chars = message.at("hint_chars").get<std::string>();
                request.input.config = message.value("detect_cfg", DetectConfig{});
                request.input.dump_images = message.value("dump_images", false);
                request.input.dump_dir = message.value("dump_dir", std::string{});
                request.visual = message.value("visual", OverlayVisualConfig{});
            } catch (const std::exception& error) {
                queue_message({{"type", "detect_result"}, {"request_id", request.id}, {"ok", false},
                               {"error", error.what()}, {"targets", json::array()}});
                return;
            }
            request_capture(std::move(request));
        } else if (type == "detect_update") {
            const auto id = message.at("request_id").get<uint64_t>();
            if (pending_detect && pending_detect->id == id)
                pending_detect->typed = message.at("typed").get<std::string>();
            if (detect && detect->request_id == id)
                detect->typed = message.at("typed").get<std::string>();
        } else if (type == "cheatsheet_set") {
            if (message.at("visible").get<bool>()) {
                cheatsheet = CheatsheetOverlay{
                    message.at("monitor").get<MonitorInfo>(),
                    message.at("groups").get<std::vector<CheatsheetGroup>>(),
                    message.value("visual", OverlayVisualConfig{}),
                };
            } else {
                cheatsheet.reset();
            }
        } else if (type == "debug_hud_set") {
            if (message.at("visible").get<bool>()) {
                debug_hud = DebugHudOverlay{
                    message.at("monitor").get<MonitorInfo>(), message.at("hud").get<DebugHudState>(),
                    message.value("visual", OverlayVisualConfig{}),
                };
            } else {
                debug_hud.reset();
            }
        } else {
            log_debug("ipc", "Ignoring unknown message " + type);
            return;
        }
        redraw = true;
    }

    void try_connect() {
        if (!initialized || ipc >= 0 || Clock::now() < retry_at)
            return;
        ipc = connect_unix_socket(socket_path, true);
        if (ipc < 0) {
            retry_at = Clock::now() + retry_delay;
            retry_delay = std::min(retry_delay * 2, max_retry);
            return;
        }
        retry_delay = min_retry;
        queue_message({{"type", "hello"}, {"role", "helper"}});
        log_info("ipc", "Connected to " + socket_path.string());
    }

    void disconnect_ipc() {
        close(ipc);
        ipc = -1;
        receive_buffer = {};
        send_queue.clear();
        send_offset = 0;
        queued_bytes = 0;
        drop_ipc = false;
        cancel_capture();
        bisect.reset();
        detect.reset();
        cheatsheet.reset();
        debug_hud.reset();
        retry_at = Clock::now() + retry_delay;
        log_info("ipc", "Plugin disconnected");
    }

    bool read_ipc() {
        std::array<char, 8192> bytes;
        // Bound each batch so Wayland events get service even during a burst of HUD updates.
        for (int batch = 0; batch < 8; ++batch) {
            const auto count = recv(ipc, bytes.data(), bytes.size(), 0);
            if (count < 0)
                return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
            if (!count)
                return false;
            receive_buffer.append(bytes.data(), count);
            while (auto line = receive_buffer.next_line()) {
                try {
                    handle_message(json::parse(*line));
                } catch (const std::exception& error) {
                    log_warn("ipc", error.what());
                }
            }
        }
        return true;
    }

    bool write_ipc() {
        while (!send_queue.empty()) {
            const auto& line = send_queue.front();
            const auto count = send(ipc, line.data() + send_offset, line.size() - send_offset,
                                    MSG_NOSIGNAL);
            if (count <= 0)
                return count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
            send_offset += count;
            queued_bytes -= count;
            if (send_offset == line.size()) {
                send_queue.pop_front();
                send_offset = 0;
            }
        }
        return true;
    }

    int poll_timeout() const {
        auto timeout = Clock::time_point::max();
        if (initialized && ipc < 0)
            timeout = retry_at;
        if (pending_detect)
            timeout = std::min(timeout, capture_deadline);
        if (timeout == Clock::time_point::max())
            return -1;
        return static_cast<int>(std::max(0ms, std::chrono::ceil<std::chrono::milliseconds>(
            timeout - Clock::now())).count());
    }

    int run(int signal_fd) {
        if (!display)
            throw std::runtime_error("Could not connect to the Wayland display");
        start_registry();
        const int display_fd = wl_display_get_fd(display);

        for (;;) {
            if (wl_display_dispatch_pending(display) < 0)
                throw std::runtime_error("Wayland event dispatch failed");
            advance_startup();
            advance_capture();
            if (drop_ipc)
                disconnect_ipc();
            try_connect();
            if (initialized)
                update_overlays();

            // The display read reservation must be released on every branch after prepare_read.
            if (wl_display_prepare_read(display) != 0)
                continue;
            short wayland_events = POLLIN;
            if (wl_display_flush(display) < 0) {
                if (errno != EAGAIN) {
                    wl_display_cancel_read(display);
                    throw std::runtime_error("Wayland flush failed");
                }
                wayland_events |= POLLOUT;
            }

            const short ipc_events = POLLIN | (send_queue.empty() ? 0 : POLLOUT);
            pollfd fds[]{{display_fd, wayland_events, 0}, {ipc, ipc_events, 0}, {signal_fd, POLLIN, 0}};
            const int result = poll(fds, std::size(fds), poll_timeout());
            const int poll_error = errno;
            if (result > 0 && (fds[0].revents & POLLIN)) {
                if (wl_display_read_events(display) < 0)
                    throw std::runtime_error("Wayland read failed");
            } else {
                wl_display_cancel_read(display);
            }

            if (result < 0) {
                if (poll_error == EINTR)
                    continue;
                throw std::system_error(poll_error, std::generic_category(), "poll");
            }
            if (fds[2].revents & POLLIN)
                return 0;
            constexpr short disconnect_events = POLLERR | POLLHUP | POLLNVAL;
            if (fds[0].revents & disconnect_events)
                throw std::runtime_error("Wayland compositor disconnected");

            const short events = fds[1].revents;
            if ((events & disconnect_events) || ((events & POLLIN) && !read_ipc()) ||
                ((events & POLLOUT) && !write_ipc()))
                disconnect_ipc();
        }
    }

    std::filesystem::path socket_path;
    wl_display* display;
    wl_registry* registry = nullptr;
    wl_callback* startup_sync = nullptr;
    SurfaceGlobals globals;
    zwlr_screencopy_manager_v1* screencopy = nullptr;
    std::map<uint32_t, std::unique_ptr<Output>> outputs;
    bool registry_bound = false, initialized = false, redraw = false;

    std::optional<BisectOverlay> bisect;
    std::optional<DetectOverlay> detect;
    std::optional<CheatsheetOverlay> cheatsheet;
    std::optional<DebugHudOverlay> debug_hud;

    std::optional<DetectRequest> pending_detect;
    wl_callback* hide_sync = nullptr;
    std::unique_ptr<Screencopy> capture;
    uint32_t capture_output = 0;
    Clock::time_point capture_deadline;

    int ipc = -1;
    NdjsonBuffer receive_buffer;
    std::deque<std::string> send_queue;
    size_t send_offset = 0, queued_bytes = 0;
    bool drop_ipc = false;
    Clock::time_point retry_at = Clock::now();
    std::chrono::milliseconds retry_delay = min_retry;
};

WaylandApp::WaylandApp(std::filesystem::path socket_path)
    : impl_(std::make_unique<Impl>(std::move(socket_path))) {}

WaylandApp::~WaylandApp() = default;

int WaylandApp::run(int signal_fd) { return impl_->run(signal_fd); }

} // namespace hyprptr
