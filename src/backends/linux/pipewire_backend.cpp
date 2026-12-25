#include "pipewire_backend.hpp"

#include "core/bgra.hpp"
#include "explicit_sync.hpp"
#include "portal_dbus.hpp"

#ifndef DCAPTURE_HAVE_PIPEWIRE_HEADERS
#if __has_include(<pipewire/pipewire.h>) && __has_include(<spa/param/video/format-utils.h>)
#define DCAPTURE_HAVE_PIPEWIRE_HEADERS 1
#else
#define DCAPTURE_HAVE_PIPEWIRE_HEADERS 0
#endif
#endif

#ifndef DCAPTURE_HAVE_EGL_GBM_HEADERS
#if __has_include(<EGL/egl.h>) && __has_include(<EGL/eglext.h>) && __has_include(<gbm.h>)
#define DCAPTURE_HAVE_EGL_GBM_HEADERS 1
#else
#define DCAPTURE_HAVE_EGL_GBM_HEADERS 0
#endif
#endif

#if __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#elif __has_include(<drm/drm_fourcc.h>)
#include <drm/drm_fourcc.h>
#elif __has_include(<libdrm/drm_fourcc.h>)
#include <libdrm/drm_fourcc.h>
#else
#define DRM_FORMAT_FOURCC_LOCAL(a, b, c, d)                                                                            \
    (static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) | (static_cast<uint32_t>(c) << 16) |                   \
     (static_cast<uint32_t>(d) << 24))
#define DRM_FORMAT_XRGB8888 DRM_FORMAT_FOURCC_LOCAL('X', 'R', '2', '4')
#define DRM_FORMAT_ARGB8888 DRM_FORMAT_FOURCC_LOCAL('A', 'R', '2', '4')
#define DRM_FORMAT_XBGR8888 DRM_FORMAT_FOURCC_LOCAL('X', 'B', '2', '4')
#define DRM_FORMAT_ABGR8888 DRM_FORMAT_FOURCC_LOCAL('A', 'B', '2', '4')
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1ULL)
#endif

#if DCAPTURE_HAVE_EGL_GBM_HEADERS
#define EGL_NO_X11
#define MESA_EGL_NO_X11_HEADERS
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <gbm.h>
#endif

#if DCAPTURE_HAVE_PIPEWIRE_HEADERS
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
#include <spa/utils/result.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dcapture::linux_detail {
    namespace {

        // Authoritative mapping between little-endian DRM FourCC and SPA_VIDEO_FORMAT_*.
        // In Linux DRM FourCC, XRGB8888 is little-endian memory order [B, G, R, x] == SPA BGRx.
        struct FormatMapping {
            uint32_t drm_format;
            uint32_t spa_format;
        };

#if DCAPTURE_HAVE_PIPEWIRE_HEADERS
        constexpr std::array<FormatMapping, 4> kFormatMappings{{
            {DRM_FORMAT_XRGB8888, SPA_VIDEO_FORMAT_BGRx},
            {DRM_FORMAT_ARGB8888, SPA_VIDEO_FORMAT_BGRA},
            {DRM_FORMAT_XBGR8888, SPA_VIDEO_FORMAT_RGBx},
            {DRM_FORMAT_ABGR8888, SPA_VIDEO_FORMAT_RGBA},
        }};
#else
        // Standard SPA_VIDEO_FORMAT numeric values for headerless builds.
        constexpr uint32_t kSpaFormatBgrx = 8;
        constexpr uint32_t kSpaFormatRgbx = 7;
        constexpr uint32_t kSpaFormatBgra = 12;
        constexpr uint32_t kSpaFormatRgba = 11;
        constexpr std::array<FormatMapping, 4> kFormatMappings{{
            {DRM_FORMAT_XRGB8888, kSpaFormatBgrx},
            {DRM_FORMAT_ARGB8888, kSpaFormatBgra},
            {DRM_FORMAT_XBGR8888, kSpaFormatRgbx},
            {DRM_FORMAT_ABGR8888, kSpaFormatRgba},
        }};
#endif

#if DCAPTURE_HAVE_PIPEWIRE_HEADERS || DCAPTURE_HAVE_EGL_GBM_HEADERS
        std::optional<std::filesystem::path> find_drm_render_node(uint64_t target_drm_device_id,
                                                                  uint64_t* resolved_dev_id = nullptr) {
            std::error_code ec;
            const std::filesystem::path dri_dir("/dev/dri");
            if (!std::filesystem::exists(dri_dir, ec))
                return std::nullopt;

            std::vector<std::filesystem::path> nodes;
            for (const auto& entry : std::filesystem::directory_iterator(dri_dir, ec)) {
                const std::string name = entry.path().filename().string();
                if (name.starts_with("renderD"))
                    nodes.push_back(entry.path());
            }
            std::sort(nodes.begin(), nodes.end());

            std::optional<std::filesystem::path> fallback;
            uint64_t fallback_dev = 0;

            for (const auto& node : nodes) {
                struct stat st{};
                if (::stat(node.c_str(), &st) != 0)
                    continue;
                const uint64_t rdev = static_cast<uint64_t>(st.st_rdev);
                if (target_drm_device_id != 0 && rdev == target_drm_device_id) {
                    if (resolved_dev_id)
                        *resolved_dev_id = rdev;
                    return node;
                }
                if (!fallback.has_value()) {
                    fallback = node;
                    fallback_dev = rdev;
                }
            }

            if (fallback.has_value() && resolved_dev_id)
                *resolved_dev_id = fallback_dev;
            return fallback;
        }
#endif

#if DCAPTURE_HAVE_EGL_GBM_HEADERS
        struct EglGbmLib {
            decltype(&::gbm_create_device) gbm_create = nullptr;
            decltype(&::gbm_device_destroy) gbm_destroy = nullptr;
            PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display = nullptr;
            decltype(&::eglInitialize) initialize = nullptr;
            decltype(&::eglTerminate) terminate = nullptr;
            decltype(&::eglQueryString) query_string = nullptr;
            PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_modifiers = nullptr;
        };

        std::optional<EglGbmLib> load_egl_gbm_lib() noexcept {
            void* gbm_handle = ::dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
            void* egl_handle = ::dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!gbm_handle || !egl_handle) {
                if (gbm_handle)
                    ::dlclose(gbm_handle);
                if (egl_handle)
                    ::dlclose(egl_handle);
                return std::nullopt;
            }

            const auto get_proc =
                reinterpret_cast<decltype(&::eglGetProcAddress)>(::dlsym(egl_handle, "eglGetProcAddress"));
            if (!get_proc) {
                ::dlclose(gbm_handle);
                ::dlclose(egl_handle);
                return std::nullopt;
            }

            const auto load_egl = [&]<class T>(T& fn, const char* symbol) noexcept {
                fn = reinterpret_cast<T>(get_proc(symbol));
                if (!fn)
                    fn = reinterpret_cast<T>(::dlsym(egl_handle, symbol));
                return fn != nullptr;
            };

            EglGbmLib lib{};
            lib.gbm_create = reinterpret_cast<decltype(lib.gbm_create)>(::dlsym(gbm_handle, "gbm_create_device"));
            lib.gbm_destroy = reinterpret_cast<decltype(lib.gbm_destroy)>(::dlsym(gbm_handle, "gbm_device_destroy"));

            const bool ok = lib.gbm_create && lib.gbm_destroy &&
                            load_egl(lib.get_platform_display, "eglGetPlatformDisplayEXT") &&
                            load_egl(lib.initialize, "eglInitialize") && load_egl(lib.terminate, "eglTerminate") &&
                            load_egl(lib.query_string, "eglQueryString") &&
                            load_egl(lib.query_modifiers, "eglQueryDmaBufModifiersEXT");
            if (!ok) {
                ::dlclose(gbm_handle);
                ::dlclose(egl_handle);
                return std::nullopt;
            }

            // Keep libgbm.so.1 and libEGL.so.1 loaded for process lifetime.
            return lib;
        }

        const EglGbmLib* egl_gbm_lib() noexcept {
            static const std::optional<EglGbmLib> loaded = load_egl_gbm_lib();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }

        bool has_egl_extension(const char* extensions, std::string_view target) noexcept {
            if (!extensions)
                return false;
            std::string_view list(extensions);
            while (!list.empty()) {
                const size_t space = list.find(' ');
                const std::string_view token = list.substr(0, space);
                if (token == target)
                    return true;
                if (space == std::string_view::npos)
                    break;
                list.remove_prefix(space + 1);
            }
            return false;
        }

        struct ScopedGbmDevice final {
            const EglGbmLib* lib = nullptr;
            gbm_device* device = nullptr;
            ~ScopedGbmDevice() noexcept {
                if (device && lib)
                    lib->gbm_destroy(device);
            }
        };

        struct ScopedEglDisplay final {
            const EglGbmLib* lib = nullptr;
            EGLDisplay display = EGL_NO_DISPLAY;
            ~ScopedEglDisplay() noexcept {
                if (display != EGL_NO_DISPLAY && lib)
                    lib->terminate(display);
            }
        };
#endif

#if DCAPTURE_HAVE_PIPEWIRE_HEADERS
        constexpr size_t kPodBufferBytes = 16384;
        constexpr size_t kCpuPoolSlots = 4;
        constexpr int kDefaultStreamBuffers = 8;
        constexpr int kMinStreamBuffers = 2;
        constexpr int kMaxStreamBuffers = 16;
        constexpr uint32_t kMaxStreamRecoveryAttempts = 6;

        struct PipeWireLib {
            decltype(&::pw_init) init = nullptr;
            decltype(&::pw_thread_loop_new) thread_loop_new = nullptr;
            decltype(&::pw_thread_loop_destroy) thread_loop_destroy = nullptr;
            decltype(&::pw_thread_loop_start) thread_loop_start = nullptr;
            decltype(&::pw_thread_loop_stop) thread_loop_stop = nullptr;
            decltype(&::pw_thread_loop_lock) thread_loop_lock = nullptr;
            decltype(&::pw_thread_loop_unlock) thread_loop_unlock = nullptr;
            decltype(&::pw_thread_loop_get_loop) thread_loop_get_loop = nullptr;
            decltype(&::pw_context_new) context_new = nullptr;
            decltype(&::pw_context_destroy) context_destroy = nullptr;
            decltype(&::pw_context_connect_fd) context_connect_fd = nullptr;
            decltype(&::pw_core_disconnect) core_disconnect = nullptr;
            decltype(&::pw_properties_new) properties_new = nullptr;
            decltype(&::pw_properties_set) properties_set = nullptr;
            decltype(&::pw_properties_free) properties_free = nullptr;
            decltype(&::pw_stream_new) stream_new = nullptr;
            decltype(&::pw_stream_destroy) stream_destroy = nullptr;
            decltype(&::pw_stream_add_listener) stream_add_listener = nullptr;
            decltype(&::pw_stream_connect) stream_connect = nullptr;
            decltype(&::pw_stream_disconnect) stream_disconnect = nullptr;
            decltype(&::pw_stream_update_params) stream_update_params = nullptr;
            decltype(&::pw_stream_set_active) stream_set_active = nullptr;
            decltype(&::pw_stream_dequeue_buffer) stream_dequeue_buffer = nullptr;
            decltype(&::pw_stream_queue_buffer) stream_queue_buffer = nullptr;
            decltype(&::pw_stream_state_as_string) stream_state_as_string = nullptr;
        };

        std::optional<PipeWireLib> load_pipewire_lib() noexcept {
            void* handle = ::dlopen("libpipewire-0.3.so.0", RTLD_NOW | RTLD_LOCAL);
            if (!handle)
                return std::nullopt;

            const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                return fn != nullptr;
            };

            PipeWireLib lib{};
            const bool ok =
                load(lib.init, "pw_init") && load(lib.thread_loop_new, "pw_thread_loop_new") &&
                load(lib.thread_loop_destroy, "pw_thread_loop_destroy") &&
                load(lib.thread_loop_start, "pw_thread_loop_start") &&
                load(lib.thread_loop_stop, "pw_thread_loop_stop") &&
                load(lib.thread_loop_lock, "pw_thread_loop_lock") &&
                load(lib.thread_loop_unlock, "pw_thread_loop_unlock") &&
                load(lib.thread_loop_get_loop, "pw_thread_loop_get_loop") &&
                load(lib.context_new, "pw_context_new") && load(lib.context_destroy, "pw_context_destroy") &&
                load(lib.context_connect_fd, "pw_context_connect_fd") &&
                load(lib.core_disconnect, "pw_core_disconnect") && load(lib.properties_new, "pw_properties_new") &&
                load(lib.properties_set, "pw_properties_set") && load(lib.properties_free, "pw_properties_free") &&
                load(lib.stream_new, "pw_stream_new") && load(lib.stream_destroy, "pw_stream_destroy") &&
                load(lib.stream_add_listener, "pw_stream_add_listener") &&
                load(lib.stream_connect, "pw_stream_connect") &&
                load(lib.stream_disconnect, "pw_stream_disconnect") &&
                load(lib.stream_update_params, "pw_stream_update_params") &&
                load(lib.stream_set_active, "pw_stream_set_active") &&
                load(lib.stream_dequeue_buffer, "pw_stream_dequeue_buffer") &&
                load(lib.stream_queue_buffer, "pw_stream_queue_buffer") &&
                load(lib.stream_state_as_string, "pw_stream_state_as_string");

            if (!ok) {
                ::dlclose(handle);
                return std::nullopt;
            }

            // Keep libpipewire-0.3.so.0 loaded for process lifetime.
            return lib;
        }

        const PipeWireLib* pipewire_lib() noexcept {
            static const std::optional<PipeWireLib> loaded = load_pipewire_lib();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }

        void ensure_pw_initialized(const PipeWireLib& pw) noexcept {
            static std::once_flag once;
            std::call_once(once, [&pw] { pw.init(nullptr, nullptr); });
        }

        bool is_rgb_order_spa_format(uint32_t spa_format) noexcept {
            return spa_format == SPA_VIDEO_FORMAT_RGBx || spa_format == SPA_VIDEO_FORMAT_RGBA;
        }

        bool is_opaque_spa_format(uint32_t spa_format) noexcept {
            return spa_format == SPA_VIDEO_FORMAT_BGRx || spa_format == SPA_VIDEO_FORMAT_RGBx;
        }

        int64_t monotonic_now_us() noexcept {
            return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        }

        class CpuBufferPool final {
        public:
            std::shared_ptr<std::vector<uint8_t>> acquire(size_t bytes) {
                std::scoped_lock lock(mutex_);
                for (auto& slot : slots_) {
                    if (slot && slot.use_count() == 1) {
                        slot->resize(bytes);
                        return slot;
                    }
                }
                auto created = std::make_shared<std::vector<uint8_t>>(bytes);
                if (slots_.size() < kCpuPoolSlots)
                    slots_.push_back(created);
                return created;
            }

        private:
            std::mutex mutex_;
            std::vector<std::shared_ptr<std::vector<uint8_t>>> slots_;
        };

        [[nodiscard]] bool pod_builder_overflowed(const spa_pod_builder* builder) noexcept {
            return !builder || builder->state.offset > builder->size;
        }

        // Builds a single SPA_PARAM_EnumFormat pod using type-safe SPA builder helpers (no varargs).
        const spa_pod* build_format_pod(spa_pod_builder* builder,
                                        uint32_t spa_format,
                                        const std::vector<uint64_t>* modifiers,
                                        int max_fps) noexcept {
            spa_pod_frame obj_frame{};
            if (spa_pod_builder_push_object(builder, &obj_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat) < 0)
                return nullptr;

            spa_pod_builder_prop(builder, SPA_FORMAT_mediaType, 0);
            spa_pod_builder_id(builder, SPA_MEDIA_TYPE_video);

            spa_pod_builder_prop(builder, SPA_FORMAT_mediaSubtype, 0);
            spa_pod_builder_id(builder, SPA_MEDIA_SUBTYPE_raw);

            spa_pod_builder_prop(builder, SPA_FORMAT_VIDEO_format, 0);
            spa_pod_builder_id(builder, spa_format);

            if (modifiers && !modifiers->empty()) {
                spa_pod_builder_prop(
                    builder, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
                spa_pod_frame mod_choice{};
                spa_pod_builder_push_choice(builder, &mod_choice, SPA_CHOICE_Enum, 0);
                // First element is the default choice, followed by all allowed alternatives.
                spa_pod_builder_long(builder, std::bit_cast<int64_t>(modifiers->front()));
                for (uint64_t mod : *modifiers) {
                    spa_pod_builder_long(builder, std::bit_cast<int64_t>(mod));
                }
                spa_pod_builder_pop(builder, &mod_choice);
            }

            {
                spa_pod_builder_prop(builder, SPA_FORMAT_VIDEO_size, 0);
                spa_pod_frame size_choice{};
                spa_pod_builder_push_choice(builder, &size_choice, SPA_CHOICE_Range, 0);
                spa_pod_builder_rectangle(builder, 1920, 1080);
                spa_pod_builder_rectangle(builder, 1, 1);
                spa_pod_builder_rectangle(builder,
                                          static_cast<uint32_t>(kMaxFrameDimension),
                                          static_cast<uint32_t>(kMaxFrameDimension));
                spa_pod_builder_pop(builder, &size_choice);
            }

            {
                const uint32_t fps = static_cast<uint32_t>(clamp_fps(max_fps));
                spa_pod_builder_prop(builder, SPA_FORMAT_VIDEO_framerate, 0);
                spa_pod_frame rate_choice{};
                spa_pod_builder_push_choice(builder, &rate_choice, SPA_CHOICE_Range, 0);
                spa_pod_builder_fraction(builder, 0, 1);
                spa_pod_builder_fraction(builder, 0, 1);
                spa_pod_builder_fraction(builder, fps, 1);
                spa_pod_builder_pop(builder, &rate_choice);
            }

            {
                const uint32_t fps = static_cast<uint32_t>(clamp_fps(max_fps));
                spa_pod_builder_prop(builder, SPA_FORMAT_VIDEO_maxFramerate, 0);
                spa_pod_frame max_rate_choice{};
                spa_pod_builder_push_choice(builder, &max_rate_choice, SPA_CHOICE_Range, 0);
                spa_pod_builder_fraction(builder, fps, 1);
                spa_pod_builder_fraction(builder, 1, 1);
                spa_pod_builder_fraction(builder, fps, 1);
                spa_pod_builder_pop(builder, &max_rate_choice);
            }

            auto* pod = static_cast<const spa_pod*>(spa_pod_builder_pop(builder, &obj_frame));
            if (!pod || pod_builder_overflowed(builder))
                return nullptr;
            return pod;
        }

        struct PendingBufferReturn {
            pw_buffer* buffer = nullptr;
            uint64_t registration_id = 0;
        };

        // Shared runtime state allowing EarlyReleaseToken on arbitrary consumer threads to return
        // buffers safely via PipeWire loop events with monotonic buffer registration IDs (no ABA).
        struct StreamRuntime final {
            const PipeWireLib* pw = nullptr;
            pw_loop* loop = nullptr;
            pw_stream* stream = nullptr;
            spa_source* return_event = nullptr;
            spa_source* fallback_event = nullptr;

            std::mutex return_mutex;
            bool closed = false;
            bool fallback_requested = false;
            bool recreate_requested = false;
            std::vector<PendingBufferReturn> pending_returns;
            std::vector<uint64_t> pending_sync_failures;

            // Only accessed on the PipeWire loop thread (under loop serialization).
            uint64_t next_registration_id = 0;
            std::unordered_map<pw_buffer*, uint64_t> live_buffers;

            void enqueue_return(pw_buffer* buffer, uint64_t registration_id) noexcept {
                if (!buffer || registration_id == 0)
                    return;
                try {
                    std::scoped_lock lock(return_mutex);
                    if (closed || !loop || !return_event)
                        return;
                    pending_returns.push_back(PendingBufferReturn{
                        .buffer = buffer,
                        .registration_id = registration_id,
                    });
                    (void) pw_loop_signal_event(loop, return_event);
                } catch (...) {
                }
            }

            void request_fallback(bool force_recreate = false) noexcept {
                std::scoped_lock lock(return_mutex);
                if (closed || !loop || !fallback_event)
                    return;
                fallback_requested = true;
                if (force_recreate)
                    recreate_requested = true;
                (void) pw_loop_signal_event(loop, fallback_event);
            }

            void enqueue_sync_failure(uint64_t registration_id) noexcept {
                if (registration_id == 0)
                    return;
                try {
                    std::scoped_lock lock(return_mutex);
                    if (closed || !loop || !fallback_event)
                        return;
                    pending_sync_failures.push_back(registration_id);
                    (void) pw_loop_signal_event(loop, fallback_event);
                } catch (...) {
                }
            }

            bool is_registration_live_on_loop_thread(uint64_t registration_id) const noexcept {
                for (const auto& [buf, id] : live_buffers) {
                    (void) buf;
                    if (id == registration_id)
                        return true;
                }
                return false;
            }

            void drain_returns_on_loop_thread() noexcept {
                std::vector<PendingBufferReturn> to_return;
                {
                    std::scoped_lock lock(return_mutex);
                    if (closed)
                        return;
                    to_return.swap(pending_returns);
                }
                if (!pw || !stream)
                    return;
                for (const auto& item : to_return) {
                    const auto it = live_buffers.find(item.buffer);
                    if (it != live_buffers.end() && it->second == item.registration_id) {
                        (void) pw->stream_queue_buffer(stream, item.buffer);
                    }
                }
            }
        };

        // RAII guard ensuring a dequeued pw_buffer is always requeued unless ownership transfers.
        class DequeuedBufferGuard final {
        public:
            DequeuedBufferGuard(const PipeWireLib& pw, pw_stream* stream, pw_buffer* buffer) noexcept
                : pw_(pw)
                , stream_(stream)
                , buffer_(buffer) {}

            ~DequeuedBufferGuard() noexcept {
                if (buffer_ && stream_) {
                    (void) pw_.stream_queue_buffer(stream_, buffer_);
                }
            }

            DequeuedBufferGuard(const DequeuedBufferGuard&) = delete;
            DequeuedBufferGuard& operator=(const DequeuedBufferGuard&) = delete;

            [[nodiscard]] pw_buffer* get() const noexcept { return buffer_; }
            [[nodiscard]] pw_buffer* release() noexcept { return std::exchange(buffer_, nullptr); }

        private:
            const PipeWireLib& pw_;
            pw_stream* stream_ = nullptr;
            pw_buffer* buffer_ = nullptr;
        };

        class PipeWireCaptureBackend final : public CaptureBackend {
        public:
            PipeWireCaptureBackend() = default;
            ~PipeWireCaptureBackend() override { stop(); }

            [[nodiscard]] std::string_view name() const noexcept override { return "pipewire"; }

            [[nodiscard]] bool is_gpu() const noexcept override {
                return gpu_active_.load(std::memory_order_acquire);
            }

            [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig& config) override {
                if (start_cancelled_.load(std::memory_order_acquire))
                    return std::unexpected("PipeWire capture startup cancelled");

                std::scoped_lock lifecycle(lifecycle_mutex_);
                teardown_locked();

                if (start_cancelled_.load(std::memory_order_acquire))
                    return std::unexpected("PipeWire capture startup cancelled");

                const PipeWireLib* pw = pipewire_lib();
                if (!pw)
                    return std::unexpected("libpipewire-0.3.so.0 is unavailable");
                ensure_pw_initialized(*pw);

                config_ = config;
                stopping_.store(false, std::memory_order_release);
                // Re-check start_cancelled_ after clearing stopping_ so a concurrent cancel_start()
                // is never lost before entering the Portal picker.
                if (start_cancelled_.load(std::memory_order_acquire)) {
                    stopping_.store(true, std::memory_order_release);
                    return std::unexpected("PipeWire capture startup cancelled");
                }
                dmabuf_disabled_.store(!config.allow_gpu_output || !config.linux_opts.prefer_dmabuf,
                                       std::memory_order_release);
                fallback_pending_.store(false, std::memory_order_release);
                fallback_recreated_.store(false, std::memory_order_release);
                reconnect_pending_.store(false, std::memory_order_release);
                stream_recovery_attempts_.store(0, std::memory_order_release);
                recreating_stream_.store(false, std::memory_order_release);
                gpu_active_.store(false, std::memory_order_release);
                fell_back_to_cpu_.store(false, std::memory_order_release);
                stream_ended_.store(false, std::memory_order_release);
                stream_paused_.store(false, std::memory_order_release);
                sequence_.store(0, std::memory_order_release);
                format_valid_ = false;
                negotiated_dmabuf_ = false;
                negotiated_modifier_ = DRM_FORMAT_MOD_INVALID;
                video_info_ = {};
                portal_node_id_ = 0;

                {
                    std::scoped_lock lock(frame_mutex_);
                    latest_frame_.reset();
                    stream_error_.clear();
                    fallback_deadline_ = TimePoint{};
                }

                PortalStartOptions portal_opts{
                    .kind = config.kind,
                    .embed_cursor = config.linux_opts.embed_cursor,
                    .restore_token = config.linux_opts.restore_token,
                    .method_timeout = std::chrono::milliseconds(10000),
                    .picker_timeout = std::chrono::milliseconds(120000),
                    .cancel_flag = &stopping_,
                };

                auto portal_res = portal_.start(portal_opts);
                if (!portal_res) {
                    return std::unexpected(portal_res.error().message);
                }
                PortalStreamInfo stream_info = std::move(*portal_res);
                portal_node_id_ = stream_info.node_id;
                {
                    std::scoped_lock lock(meta_mutex_);
                    restore_token_ = stream_info.restore_token;
                }

                resolved_drm_device_id_ = config.linux_opts.target_drm_device_id;
                drm_modifiers_.clear();
                if (!dmabuf_disabled_.load(std::memory_order_acquire)) {
                    (void) find_drm_render_node(config.linux_opts.target_drm_device_id, &resolved_drm_device_id_);
                    drm_modifiers_ = query_drm_modifiers(resolved_drm_device_id_);
                    if (drm_modifiers_.empty()) {
                        dmabuf_disabled_.store(true, std::memory_order_release);
                    }
                }

                pw_ = pw;
                thread_loop_ = pw_->thread_loop_new("dcapture-pw", nullptr);
                if (!thread_loop_) {
                    portal_.close();
                    return std::unexpected("pw_thread_loop_new failed");
                }

                pw_loop* loop = pw_->thread_loop_get_loop(thread_loop_);
                context_ = pw_->context_new(loop, nullptr, 0);
                if (!context_) {
                    teardown_locked();
                    return std::unexpected("pw_context_new failed");
                }

                if (pw_->thread_loop_start(thread_loop_) < 0) {
                    teardown_locked();
                    return std::unexpected("pw_thread_loop_start failed");
                }
                loop_started_ = true;

                runtime_ = std::make_shared<StreamRuntime>();
                runtime_->pw = pw_;
                runtime_->loop = loop;

                pw_->thread_loop_lock(thread_loop_);

                // pw_context_connect_fd takes ownership of the fd even on failure.
                const int pw_fd = stream_info.pipewire_fd.release();
                core_ = pw_->context_connect_fd(context_, pw_fd, nullptr, 0);
                if (!core_) {
                    pw_->thread_loop_unlock(thread_loop_);
                    teardown_locked();
                    return std::unexpected("pw_context_connect_fd failed");
                }

                runtime_->return_event = pw_loop_add_event(loop, &PipeWireCaptureBackend::on_return_event, this);
                runtime_->fallback_event = pw_loop_add_event(loop, &PipeWireCaptureBackend::on_fallback_event, this);
                if (!runtime_->return_event || !runtime_->fallback_event) {
                    pw_->thread_loop_unlock(thread_loop_);
                    teardown_locked();
                    return std::unexpected("pw_loop_add_event failed");
                }

                const int connect_res = create_and_connect_stream_on_loop_thread(
                    !dmabuf_disabled_.load(std::memory_order_acquire));
                pw_->thread_loop_unlock(thread_loop_);

                if (connect_res < 0) {
                    teardown_locked();
                    return std::unexpected("pw_stream_connect failed with code " + std::to_string(connect_res));
                }

                return {};
            }

            void stop() noexcept override {
                // Signal cancellation immediately without blocking so an active portal picker exits promptly.
                stopping_.store(true, std::memory_order_release);
                frame_cv_.notify_all();

                std::scoped_lock lifecycle(lifecycle_mutex_);
                teardown_locked();
            }

            [[nodiscard]] PollResult poll() override {
                PollResult result{};
                if (portal_.poll_session_closed()) {
                    stream_ended_.store(true, std::memory_order_release);
                }

                // Enforce bounded SHM fallback / resize stream-recovery deadline (H12).
                if (fallback_pending_.load(std::memory_order_acquire) ||
                    reconnect_pending_.load(std::memory_order_acquire)) {
                    TimePoint deadline{};
                    {
                        std::scoped_lock lock(frame_mutex_);
                        deadline = fallback_deadline_;
                    }
                    if (deadline != TimePoint{} && Clock::now() >= deadline) {
                        if (fallback_pending_.load(std::memory_order_acquire) &&
                            !fallback_recreated_.exchange(true, std::memory_order_acq_rel)) {
                            {
                                std::scoped_lock lock(frame_mutex_);
                                fallback_deadline_ = Clock::now() + std::chrono::seconds(3);
                            }
                            if (runtime_)
                                runtime_->request_fallback(true);
                        } else {
                            const bool was_reconnect = reconnect_pending_.exchange(false, std::memory_order_acq_rel);
                            fallback_pending_.store(false, std::memory_order_release);
                            std::scoped_lock lock(frame_mutex_);
                            if (stream_error_.empty()) {
                                stream_error_ = was_reconnect ? "PipeWire stream recovery timed out"
                                                              : "PipeWire SHM fallback negotiation timed out";
                            }
                        }
                    }
                }

                std::optional<CapturedFrame> frame;
                std::string error_msg;
                bool fell_back = false;
                {
                    std::scoped_lock lock(frame_mutex_);
                    frame = std::move(latest_frame_);
                    latest_frame_.reset();
                    error_msg = stream_error_;
                    fell_back = fell_back_to_cpu_.exchange(false, std::memory_order_acq_rel);
                }
                result.fell_back_to_cpu = fell_back;

                if (frame.has_value()) {
                    result.status = PollStatus::Frame;
                    result.frame = std::move(frame);
                    return result;
                }
                if (!error_msg.empty()) {
                    result.status = PollStatus::Failed;
                    result.message = std::move(error_msg);
                    return result;
                }
                if (stream_ended_.load(std::memory_order_acquire)) {
                    result.status = PollStatus::Ended;
                    return result;
                }
                if (stream_paused_.load(std::memory_order_acquire)) {
                    result.status = PollStatus::Paused;
                    return result;
                }
                result.status = PollStatus::NoFrame;
                return result;
            }

            bool wait_for_frame(TimePoint deadline) noexcept override {
                std::unique_lock lock(frame_mutex_);
                const uint64_t seen_wake = wake_count_;
                const bool woken = frame_cv_.wait_until(lock, deadline, [this, seen_wake] {
                    return latest_frame_.has_value() || stopping_.load(std::memory_order_acquire) ||
                           stream_ended_.load(std::memory_order_acquire) || !stream_error_.empty() ||
                           wake_count_ != seen_wake;
                });
                return woken;
            }

            void wake() noexcept override {
                {
                    std::scoped_lock lock(frame_mutex_);
                    ++wake_count_;
                }
                frame_cv_.notify_one();
            }

            void cancel_start() noexcept override {
                start_cancelled_.store(true, std::memory_order_release);
                stopping_.store(true, std::memory_order_release);
                frame_cv_.notify_all();
            }

            bool request_cpu_fallback() noexcept override {
                if (stopping_.load(std::memory_order_acquire) || !runtime_)
                    return false;
                schedule_shm_fallback(false);
                return true;
            }

            void set_active_demand(bool active) noexcept override {
                std::scoped_lock lifecycle(lifecycle_mutex_);
                if (!pw_ || !thread_loop_ || stopping_.load(std::memory_order_acquire))
                    return;
                pw_->thread_loop_lock(thread_loop_);
                if (stream_) {
                    (void) pw_->stream_set_active(stream_, active);
                }
                pw_->thread_loop_unlock(thread_loop_);
            }

            [[nodiscard]] std::string restore_token() const override {
                std::scoped_lock lock(meta_mutex_);
                return restore_token_;
            }

        private:
            void teardown_locked() noexcept {
                if (runtime_) {
                    std::scoped_lock lock(runtime_->return_mutex);
                    runtime_->closed = true;
                    runtime_->fallback_requested = false;
                    runtime_->recreate_requested = false;
                    runtime_->pending_returns.clear();
                    runtime_->pending_sync_failures.clear();
                }

                // Extract and destroy pending frame outside frame_mutex_.
                std::optional<CapturedFrame> dropped_frame;
                {
                    std::scoped_lock lock(frame_mutex_);
                    dropped_frame = std::move(latest_frame_);
                    latest_frame_.reset();
                }
                dropped_frame.reset();
                frame_cv_.notify_all();

                if (pw_ && thread_loop_) {
                    pw_->thread_loop_lock(thread_loop_);
                    destroy_stream_on_loop_thread();
                    if (runtime_) {
                        if (runtime_->return_event && runtime_->loop) {
                            pw_loop_destroy_source(runtime_->loop, runtime_->return_event);
                            runtime_->return_event = nullptr;
                        }
                        if (runtime_->fallback_event && runtime_->loop) {
                            pw_loop_destroy_source(runtime_->loop, runtime_->fallback_event);
                            runtime_->fallback_event = nullptr;
                        }
                    }
                    if (core_) {
                        (void) pw_->core_disconnect(core_);
                        core_ = nullptr;
                    }
                    if (context_) {
                        pw_->context_destroy(context_);
                        context_ = nullptr;
                    }
                    pw_->thread_loop_unlock(thread_loop_);

                    if (loop_started_) {
                        pw_->thread_loop_stop(thread_loop_);
                        loop_started_ = false;
                    }
                    pw_->thread_loop_destroy(thread_loop_);
                    thread_loop_ = nullptr;
                }

                if (runtime_) {
                    runtime_->loop = nullptr;
                    runtime_.reset();
                }

                portal_.close();
                format_valid_ = false;
                negotiated_dmabuf_ = false;
                gpu_active_.store(false, std::memory_order_release);
            }

            void destroy_stream_on_loop_thread() noexcept {
                if (stream_) {
                    if (stream_listener_added_) {
                        spa_hook_remove(&stream_listener_);
                        stream_listener_added_ = false;
                    }
                    (void) pw_->stream_disconnect(stream_);
                    pw_->stream_destroy(stream_);
                    stream_ = nullptr;
                }
                if (runtime_) {
                    runtime_->stream = nullptr;
                    runtime_->live_buffers.clear();
                }
                format_valid_ = false;
                negotiated_dmabuf_ = false;
            }

            int create_and_connect_stream_on_loop_thread(bool include_dmabuf) noexcept {
                recreating_stream_.store(true, std::memory_order_release);
                destroy_stream_on_loop_thread();

                pw_properties* props = pw_->properties_new(
                    PW_KEY_MEDIA_TYPE,
                    "Video",
                    PW_KEY_MEDIA_CATEGORY,
                    "Capture",
                    PW_KEY_MEDIA_ROLE,
                    "Screen",
                    nullptr);
                if (!props) {
                    recreating_stream_.store(false, std::memory_order_release);
                    return -ENOMEM;
                }

                stream_ = pw_->stream_new(core_, "dcapture-screen", props);
                if (!stream_) {
                    recreating_stream_.store(false, std::memory_order_release);
                    return -ENOMEM;
                }
                if (runtime_)
                    runtime_->stream = stream_;

                stream_events_ = pw_stream_events{};
                stream_events_.version = PW_VERSION_STREAM_EVENTS;
                stream_events_.state_changed = &PipeWireCaptureBackend::on_state_changed;
                stream_events_.param_changed = &PipeWireCaptureBackend::on_param_changed;
                stream_events_.add_buffer = &PipeWireCaptureBackend::on_add_buffer;
                stream_events_.remove_buffer = &PipeWireCaptureBackend::on_remove_buffer;
                stream_events_.process = &PipeWireCaptureBackend::on_process;

                pw_->stream_add_listener(stream_, &stream_listener_, &stream_events_, this);
                stream_listener_added_ = true;

                alignas(8) std::array<uint8_t, kPodBufferBytes> pod_buf{};
                spa_pod_builder builder{};
                builder.data = pod_buf.data();
                builder.size = static_cast<uint32_t>(pod_buf.size());

                std::array<const spa_pod*, 8> params{};
                const uint32_t param_count = build_enum_format_pods(&builder, include_dmabuf, params);
                if (param_count == 0) {
                    recreating_stream_.store(false, std::memory_order_release);
                    return -EINVAL;
                }

                const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);
                const int res = pw_->stream_connect(
                    stream_, PW_DIRECTION_INPUT, portal_node_id_, flags, params.data(), param_count);
                recreating_stream_.store(false, std::memory_order_release);
                return res;
            }

            uint32_t build_enum_format_pods(spa_pod_builder* builder,
                                            bool include_dmabuf,
                                            std::array<const spa_pod*, 8>& out) const noexcept {
                uint32_t count = 0;
                if (include_dmabuf) {
                    for (const auto& entry : drm_modifiers_) {
                        if (count >= out.size())
                            break;
                        const uint32_t spa_fmt = drm_fourcc_to_spa_format(entry.drm_format);
                        if (spa_fmt == SPA_VIDEO_FORMAT_UNKNOWN || entry.modifiers.empty())
                            continue;
                        if (const spa_pod* pod =
                                build_format_pod(builder, spa_fmt, &entry.modifiers, config_.max_fps)) {
                            out[count++] = pod;
                        }
                    }
                }

                constexpr std::array<uint32_t, 4> kShmFormats{
                    SPA_VIDEO_FORMAT_BGRx,
                    SPA_VIDEO_FORMAT_BGRA,
                    SPA_VIDEO_FORMAT_RGBx,
                    SPA_VIDEO_FORMAT_RGBA,
                };
                for (uint32_t spa_fmt : kShmFormats) {
                    if (count >= out.size())
                        break;
                    if (const spa_pod* pod = build_format_pod(builder, spa_fmt, nullptr, config_.max_fps)) {
                        out[count++] = pod;
                    }
                }
                return count;
            }

            void schedule_shm_fallback(bool force_recreate = false) noexcept {
                dmabuf_disabled_.store(true, std::memory_order_release);
                gpu_active_.store(false, std::memory_order_release);
                fallback_pending_.store(true, std::memory_order_release);
                if (runtime_) {
                    runtime_->request_fallback(force_recreate);
                }
            }

            void schedule_stream_reconnect() noexcept {
                reconnect_pending_.store(true, std::memory_order_release);
                gpu_active_.store(false, std::memory_order_release);
                if (runtime_) {
                    runtime_->request_fallback(true);
                }
            }

            static void on_return_event(void* data, uint64_t /*expirations*/) noexcept {
                auto* self = static_cast<PipeWireCaptureBackend*>(data);
                if (!self || self->stopping_.load(std::memory_order_acquire) || !self->runtime_)
                    return;
                self->runtime_->drain_returns_on_loop_thread();
            }

            static void on_fallback_event(void* data, uint64_t /*expirations*/) noexcept {
                auto* self = static_cast<PipeWireCaptureBackend*>(data);
                if (!self || self->stopping_.load(std::memory_order_acquire) || !self->pw_ || !self->core_ ||
                    !self->runtime_) {
                    return;
                }
                self->process_fallback_event_on_loop_thread();
            }

            void process_fallback_event_on_loop_thread() noexcept {
                bool should_fallback = false;
                bool force_recreate = false;
                std::vector<uint64_t> sync_failures;
                {
                    std::scoped_lock lock(runtime_->return_mutex);
                    if (runtime_->closed)
                        return;
                    should_fallback = std::exchange(runtime_->fallback_requested, false);
                    force_recreate = std::exchange(runtime_->recreate_requested, false);
                    sync_failures.swap(runtime_->pending_sync_failures);
                }

                // Discard stale sync-failure notifications from registrations that are no longer live
                // or after SHM recovery has already completed (H11).
                for (uint64_t reg_id : sync_failures) {
                    if (negotiated_dmabuf_ && runtime_->is_registration_live_on_loop_thread(reg_id)) {
                        should_fallback = true;
                        break;
                    }
                }

                if (!should_fallback)
                    return;

                renegotiate_shm_on_loop_thread(force_recreate);
            }

            void renegotiate_shm_on_loop_thread(bool force_recreate) noexcept {
                try {
                    const bool reconnecting = reconnect_pending_.load(std::memory_order_acquire);
                    if (!reconnecting) {
                        dmabuf_disabled_.store(true, std::memory_order_release);
                        fallback_pending_.store(true, std::memory_order_release);
                    }
                    format_valid_ = false;
                    negotiated_dmabuf_ = false;
                    gpu_active_.store(false, std::memory_order_release);

                    std::optional<CapturedFrame> dropped;
                    {
                        std::scoped_lock lock(frame_mutex_);
                        dropped = std::move(latest_frame_);
                        latest_frame_.reset();
                        fallback_deadline_ = Clock::now() + std::chrono::seconds(4);
                    }
                    dropped.reset();

                    const bool allow_dmabuf = !dmabuf_disabled_.load(std::memory_order_acquire);
                    int res = -EINVAL;
                    if (!force_recreate && stream_) {
                        alignas(8) std::array<uint8_t, kPodBufferBytes> pod_buf{};
                        spa_pod_builder builder{};
                        builder.data = pod_buf.data();
                        builder.size = static_cast<uint32_t>(pod_buf.size());

                        std::array<const spa_pod*, 8> params{};
                        const uint32_t param_count = build_enum_format_pods(&builder, allow_dmabuf, params);
                        if (param_count > 0) {
                            res = pw_->stream_update_params(stream_, params.data(), param_count);
                        }
                    }

                    // Safe to recreate here because on_fallback_event runs outside any pw_stream callback (C5).
                    if (res < 0 && core_ && portal_node_id_ != 0) {
                        if (!reconnecting)
                            fallback_recreated_.store(true, std::memory_order_release);
                        res = create_and_connect_stream_on_loop_thread(allow_dmabuf);
                        if (res < 0) {
                            fallback_pending_.store(false, std::memory_order_release);
                            reconnect_pending_.store(false, std::memory_order_release);
                            std::scoped_lock lock(frame_mutex_);
                            stream_error_ = reconnecting ? "PipeWire stream reconnect failed"
                                                         : "PipeWire SHM fallback stream recreation failed";
                            frame_cv_.notify_all();
                        }
                    }
                } catch (...) {
                    // Never allow C++ exceptions to cross PipeWire C callbacks.
                }
            }

            static void on_state_changed(void* data,
                                         enum pw_stream_state /*old*/,
                                         enum pw_stream_state state,
                                         const char* error) noexcept {
                auto* self = static_cast<PipeWireCaptureBackend*>(data);
                if (!self || self->stopping_.load(std::memory_order_acquire))
                    return;

                try {
                    switch (state) {
                        case PW_STREAM_STATE_ERROR: {
                            // Transient negotiation errors (e.g. during rapid window resize on Wayland)
                            // can be recovered cleanly by reconnecting pw_stream to the existing portal node.
                            if (self->portal_node_id_ != 0 &&
                                self->stream_recovery_attempts_.fetch_add(1, std::memory_order_acq_rel) <
                                    kMaxStreamRecoveryAttempts) {
                                log_message(LogLevel::Warning,
                                            std::string("PipeWireCaptureBackend: stream error (") +
                                                (error ? error : "unknown") + "); reconnecting stream");
                                self->schedule_stream_reconnect();
                                return;
                            }
                            self->fallback_pending_.store(false, std::memory_order_release);
                            self->reconnect_pending_.store(false, std::memory_order_release);
                            std::scoped_lock lock(self->frame_mutex_);
                            self->stream_error_ = error ? std::string(error) : "PipeWire stream error";
                            self->frame_cv_.notify_all();
                            return;
                        }
                        case PW_STREAM_STATE_UNCONNECTED:
                            // Ignore disconnect while tearing down, recreating, or recovering the stream.
                            if (self->recreating_stream_.load(std::memory_order_acquire) ||
                                self->fallback_pending_.load(std::memory_order_acquire) ||
                                self->reconnect_pending_.load(std::memory_order_acquire)) {
                                return;
                            }
                            self->stream_ended_.store(true, std::memory_order_release);
                            self->frame_cv_.notify_all();
                            return;
                        case PW_STREAM_STATE_PAUSED:
                            self->stream_paused_.store(true, std::memory_order_release);
                            return;
                        case PW_STREAM_STATE_STREAMING:
                            self->stream_paused_.store(false, std::memory_order_release);
                            return;
                        case PW_STREAM_STATE_CONNECTING:
                            return;
                    }
                } catch (...) {
                }
            }

            static void on_add_buffer(void* data, struct pw_buffer* buffer) noexcept {
                auto* self = static_cast<PipeWireCaptureBackend*>(data);
                if (!self || self->stopping_.load(std::memory_order_acquire) || !self->runtime_ || !buffer)
                    return;
                try {
                    const uint64_t reg_id = ++self->runtime_->next_registration_id;
                    self->runtime_->live_buffers[buffer] = reg_id;
                } catch (...) {
                }
            }

            static void on_remove_buffer(void* data, struct pw_buffer* buffer) noexcept {
                auto* self = static_cast<PipeWireCaptureBackend*>(data);
                if (!self || !self->runtime_ || !buffer)
                    return;
                self->runtime_->live_buffers.erase(buffer);
            }

            static void on_param_changed(void* data, uint32_t id, const struct spa_pod* param) noexcept {
                auto* self = static_cast<PipeWireCaptureBackend*>(data);
                if (!self || self->stopping_.load(std::memory_order_acquire) || id != SPA_PARAM_Format)
                    return;
                self->handle_format_changed(param);
            }

            void handle_format_changed(const struct spa_pod* param) noexcept {
                try {
                    // Always invalidate prior format first so invalid/unfixed formats never reuse stale state.
                    format_valid_ = false;
                    negotiated_dmabuf_ = false;
                    negotiated_modifier_ = DRM_FORMAT_MOD_INVALID;
                    gpu_active_.store(false, std::memory_order_release);

                    if (!param) {
                        std::optional<CapturedFrame> dropped;
                        {
                            std::scoped_lock lock(frame_mutex_);
                            dropped = std::move(latest_frame_);
                            latest_frame_.reset();
                        }
                        return;
                    }

                    spa_video_info_raw parsed{};
                    if (spa_format_video_raw_parse(param, &parsed) < 0)
                        return;

                    if (parsed.size.width == 0 || parsed.size.height == 0 ||
                        parsed.size.width > static_cast<uint32_t>(kMaxFrameDimension) ||
                        parsed.size.height > static_cast<uint32_t>(kMaxFrameDimension)) {
                        return;
                    }

                    if (spa_format_to_drm_fourcc(parsed.format) == 0)
                        return;

                    const spa_pod_prop* mod_prop = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier);
                    if (mod_prop && (mod_prop->flags & SPA_POD_PROP_FLAG_DONT_FIXATE) != 0) {
                        // Modifier fixation belongs to the allocating producer; wait for fixated format.
                        return;
                    }

                    const bool dmabuf_off = dmabuf_disabled_.load(std::memory_order_acquire);
                    const bool has_dmabuf_modifier =
                        (mod_prop != nullptr) && (parsed.modifier != DRM_FORMAT_MOD_INVALID);
                    if (has_dmabuf_modifier && dmabuf_off) {
                        // Never destroy/recreate stream inside on_param_changed; defer via fallback event (C5).
                        schedule_shm_fallback();
                        return;
                    }

                    const bool use_dmabuf = has_dmabuf_modifier && !dmabuf_off;
                    video_info_ = parsed;
                    format_valid_ = true;
                    negotiated_dmabuf_ = use_dmabuf;
                    negotiated_modifier_ = use_dmabuf ? parsed.modifier : DRM_FORMAT_MOD_INVALID;
                    gpu_active_.store(use_dmabuf, std::memory_order_release);

                    const auto apply_buffer_params = [&](bool include_shm_geometry) -> int {
                        alignas(8) std::array<uint8_t, 2048> pod_buf{};
                        spa_pod_builder builder{};
                        builder.data = pod_buf.data();
                        builder.size = static_cast<uint32_t>(pod_buf.size());

                        std::array<const spa_pod*, 3> params{};
                        uint32_t param_count = 0;

                        // 1. SPA_PARAM_Buffers
                        {
                            spa_pod_frame obj{};
                            spa_pod_builder_push_object(&builder, &obj, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers);

                            spa_pod_builder_prop(&builder, SPA_PARAM_BUFFERS_buffers, 0);
                            spa_pod_frame buf_choice{};
                            spa_pod_builder_push_choice(&builder, &buf_choice, SPA_CHOICE_Range, 0);
                            spa_pod_builder_int(&builder, kDefaultStreamBuffers);
                            spa_pod_builder_int(&builder, kMinStreamBuffers);
                            spa_pod_builder_int(&builder, kMaxStreamBuffers);
                            spa_pod_builder_pop(&builder, &buf_choice);

                            if (!use_dmabuf && include_shm_geometry) {
                                const uint64_t min_stride_u64 = static_cast<uint64_t>(parsed.size.width) * 4u;
                                const uint64_t min_size_u64 = min_stride_u64 * static_cast<uint64_t>(parsed.size.height);
                                constexpr uint64_t kMaxInt32 =
                                    static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
                                if (min_stride_u64 > 0 && min_stride_u64 <= kMaxInt32 && min_size_u64 > 0 &&
                                    min_size_u64 <= kMaxInt32) {
                                    const int32_t min_stride = static_cast<int32_t>(min_stride_u64);
                                    const int32_t min_size = static_cast<int32_t>(min_size_u64);
                                    const int32_t max_int = std::numeric_limits<int32_t>::max();

                                    spa_pod_builder_prop(&builder, SPA_PARAM_BUFFERS_blocks, 0);
                                    spa_pod_builder_int(&builder, 1);

                                    spa_pod_builder_prop(&builder, SPA_PARAM_BUFFERS_stride, 0);
                                    spa_pod_frame stride_choice{};
                                    spa_pod_builder_push_choice(&builder, &stride_choice, SPA_CHOICE_Range, 0);
                                    spa_pod_builder_int(&builder, min_stride);
                                    spa_pod_builder_int(&builder, min_stride);
                                    spa_pod_builder_int(&builder, max_int);
                                    spa_pod_builder_pop(&builder, &stride_choice);

                                    spa_pod_builder_prop(&builder, SPA_PARAM_BUFFERS_size, 0);
                                    spa_pod_frame size_choice{};
                                    spa_pod_builder_push_choice(&builder, &size_choice, SPA_CHOICE_Range, 0);
                                    spa_pod_builder_int(&builder, min_size);
                                    spa_pod_builder_int(&builder, min_size);
                                    spa_pod_builder_int(&builder, max_int);
                                    spa_pod_builder_pop(&builder, &size_choice);
                                }
                            }

                            spa_pod_builder_prop(&builder, SPA_PARAM_BUFFERS_dataType, 0);
                            spa_pod_frame dt_choice{};
                            spa_pod_builder_push_choice(&builder, &dt_choice, SPA_CHOICE_Flags, 0);
                            const int mask = use_dmabuf ? static_cast<int>(1u << SPA_DATA_DmaBuf)
                                                        : static_cast<int>((1u << SPA_DATA_MemFd) | (1u << SPA_DATA_MemPtr));
                            spa_pod_builder_int(&builder, mask);
                            spa_pod_builder_pop(&builder, &dt_choice);

                            if (auto* pod = static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &obj)))
                                params[param_count++] = pod;
                        }

                        // 2. SPA_PARAM_Meta: Header
                        {
                            spa_pod_frame obj{};
                            spa_pod_builder_push_object(&builder, &obj, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta);
                            spa_pod_builder_prop(&builder, SPA_PARAM_META_type, 0);
                            spa_pod_builder_id(&builder, SPA_META_Header);
                            spa_pod_builder_prop(&builder, SPA_PARAM_META_size, 0);
                            spa_pod_builder_int(&builder, static_cast<int32_t>(sizeof(spa_meta_header)));
                            if (auto* pod = static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &obj)))
                                params[param_count++] = pod;
                        }

                        // 3. SPA_PARAM_Meta: VideoCrop
                        {
                            spa_pod_frame obj{};
                            spa_pod_builder_push_object(&builder, &obj, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta);
                            spa_pod_builder_prop(&builder, SPA_PARAM_META_type, 0);
                            spa_pod_builder_id(&builder, SPA_META_VideoCrop);
                            spa_pod_builder_prop(&builder, SPA_PARAM_META_size, 0);
                            spa_pod_builder_int(&builder, static_cast<int32_t>(sizeof(spa_meta_region)));
                            if (auto* pod = static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &obj)))
                                params[param_count++] = pod;
                        }

                        if (pod_builder_overflowed(&builder) || param_count == 0)
                            return -ENOMEM;
                        return pw_->stream_update_params(stream_, params.data(), param_count);
                    };

                    int upd = apply_buffer_params(!use_dmabuf);
                    if (upd < 0 && !use_dmabuf) {
                        // Fallback to minimal SPA_PARAM_Buffers if producer rejects size/stride ranges.
                        upd = apply_buffer_params(false);
                    }
                    if (upd < 0) {
                        format_valid_ = false;
                        negotiated_dmabuf_ = false;
                        gpu_active_.store(false, std::memory_order_release);
                        if (use_dmabuf) {
                            schedule_shm_fallback();
                        } else if (stream_recovery_attempts_.fetch_add(1, std::memory_order_acq_rel) <
                                   kMaxStreamRecoveryAttempts) {
                            schedule_stream_reconnect();
                        } else {
                            fallback_pending_.store(false, std::memory_order_release);
                            reconnect_pending_.store(false, std::memory_order_release);
                            std::scoped_lock lock(frame_mutex_);
                            stream_error_ = "PipeWire SHM buffer negotiation failed";
                            frame_cv_.notify_all();
                        }
                        return;
                    }
                    const bool cleared_reconnect = reconnect_pending_.exchange(false, std::memory_order_acq_rel);
                    const bool cleared_fallback =
                        !use_dmabuf && fallback_pending_.exchange(false, std::memory_order_acq_rel);
                    if (cleared_fallback) {
                        fell_back_to_cpu_.store(true, std::memory_order_release);
                    }
                    if (cleared_fallback || cleared_reconnect) {
                        std::scoped_lock lock(frame_mutex_);
                        fallback_deadline_ = TimePoint{};
                    }
                } catch (...) {
                }
            }

            static void on_process(void* data) noexcept {
                auto* self = static_cast<PipeWireCaptureBackend*>(data);
                if (!self || self->stopping_.load(std::memory_order_acquire) || !self->pw_ || !self->stream_)
                    return;
                self->handle_process();
            }

            void handle_process() noexcept {
                try {
                    // Drain to the latest buffer to keep capture latency minimal.
                    pw_buffer* latest = nullptr;
                    while (pw_buffer* next = pw_->stream_dequeue_buffer(stream_)) {
                        if (latest)
                            (void) pw_->stream_queue_buffer(stream_, latest);
                        latest = next;
                    }
                    if (!latest)
                        return;

                    // RAII guard ensures latest is ALWAYS requeued unless EarlyReleaseToken adopts it.
                    DequeuedBufferGuard buf_guard(*pw_, stream_, latest);

                    if (!format_valid_ || !latest->buffer || latest->buffer->n_datas == 0)
                        return;

                    spa_buffer* sb = latest->buffer;
                    int64_t capture_ts_us = monotonic_now_us();

                    if (const auto* header = static_cast<const spa_meta_header*>(
                            spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(spa_meta_header)))) {
                        if ((header->flags & SPA_META_HEADER_FLAG_CORRUPTED) != 0)
                            return;
                        if (header->pts != SPA_TIME_INVALID && header->pts > 0) {
                            capture_ts_us = header->pts / 1000;
                        }
                    }

                    const int width = static_cast<int>(video_info_.size.width);
                    const int height = static_cast<int>(video_info_.size.height);
                    Rect content{
                        .x = 0,
                        .y = 0,
                        .width = width,
                        .height = height,
                    };

                    if (const auto* crop = static_cast<const spa_meta_region*>(
                            spa_buffer_find_meta_data(sb, SPA_META_VideoCrop, sizeof(spa_meta_region)))) {
                        if (spa_meta_region_is_valid(crop)) {
                            const int64_t cx = std::max<int64_t>(0, crop->region.position.x);
                            const int64_t cy = std::max<int64_t>(0, crop->region.position.y);
                            const int64_t cw = static_cast<int64_t>(crop->region.size.width);
                            const int64_t ch = static_cast<int64_t>(crop->region.size.height);
                            if (cx < width && cy < height && cw > 0 && ch > 0) {
                                const int64_t max_w = static_cast<int64_t>(width) - cx;
                                const int64_t max_h = static_cast<int64_t>(height) - cy;
                                content = Rect{
                                    .x = static_cast<int>(cx),
                                    .y = static_cast<int>(cy),
                                    .width = static_cast<int>(std::min(cw, max_w)),
                                    .height = static_cast<int>(std::min(ch, max_h)),
                                };
                            }
                        }
                    }

                    const uint32_t data_type = sb->datas[0].type;
                    if (data_type == SPA_DATA_DmaBuf) {
                        if (dmabuf_disabled_.load(std::memory_order_acquire) || !negotiated_dmabuf_) {
                            // Ignore late DMA-BUF frames while falling back to SHM.
                            return;
                        }
                        handle_dmabuf(buf_guard, width, height, content, capture_ts_us);
                    } else if (data_type == SPA_DATA_MemFd || data_type == SPA_DATA_MemPtr) {
                        handle_shm(latest, width, height, content, capture_ts_us);
                    }
                } catch (...) {
                }
            }

            void handle_dmabuf(DequeuedBufferGuard& buf_guard,
                               int width,
                               int height,
                               const Rect& content,
                               int64_t capture_ts_us) {
                pw_buffer* pw_buf = buf_guard.get();
                spa_buffer* sb = pw_buf->buffer;
                const uint32_t drm_format = spa_format_to_drm_fourcc(video_info_.format);
                if (drm_format == 0 || sb->n_datas == 0 || sb->n_datas > 4 || !runtime_) {
                    schedule_shm_fallback();
                    return;
                }

                const auto live_it = runtime_->live_buffers.find(pw_buf);
                if (live_it == runtime_->live_buffers.end()) {
                    return;
                }
                const uint64_t registration_id = live_it->second;

                DmaBufSurface surface{};
                surface.drm_format = drm_format;
                surface.modifier = negotiated_modifier_;
                surface.drm_device_id = resolved_drm_device_id_;
                surface.width = width;
                surface.height = height;
                surface.content = content;
                surface.plane_count = static_cast<uint8_t>(sb->n_datas);

                std::vector<UniqueFd> dup_fds;
                dup_fds.reserve(sb->n_datas);

                for (uint32_t i = 0; i < sb->n_datas; ++i) {
                    const spa_data& d = sb->datas[i];
                    if (d.type != SPA_DATA_DmaBuf || d.fd < 0 || !d.chunk || d.chunk->stride <= 0 ||
                        (d.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) != 0) {
                        schedule_shm_fallback();
                        return;
                    }
                    UniqueFd borrowed_src(static_cast<int>(d.fd));
                    UniqueFd dup_fd = borrowed_src.duplicate();
                    (void) borrowed_src.release(); // PipeWire owns the original fd.
                    if (!dup_fd.valid()) {
                        schedule_shm_fallback();
                        return;
                    }
                    surface.planes[i] = DmaBufPlane{
                        .fd = dup_fd.get(),
                        .offset = d.chunk->offset,
                        .stride = static_cast<uint32_t>(d.chunk->stride),
                    };
                    dup_fds.push_back(std::move(dup_fd));
                }

                UniqueFd acquire_sync;
                if (config_.linux_opts.enable_explicit_sync) {
                    acquire_sync = export_dmabuf_read_sync_file_multi(dup_fds);
                    if (!acquire_sync.valid()) {
                        // Do not silently expose an unsynchronized DMA-BUF when explicit sync was requested.
                        schedule_shm_fallback();
                        return;
                    }
                }
                surface.acquire_sync_fd = acquire_sync.get();

                std::weak_ptr<StreamRuntime> weak_rt = runtime_;
                auto token = std::make_shared<EarlyReleaseToken>(
                    std::move(dup_fds),
                    std::move(acquire_sync),
                    [weak_rt, pw_buf, registration_id]() noexcept {
                        if (auto rt = weak_rt.lock()) {
                            rt->enqueue_return(pw_buf, registration_id);
                        }
                    },
                    config_.linux_opts.enable_explicit_sync,
                    [weak_rt, registration_id]() noexcept {
                        if (auto rt = weak_rt.lock()) {
                            rt->enqueue_sync_failure(registration_id);
                        }
                    });

                // Ownership of pw_buf now belongs to EarlyReleaseToken.
                (void) buf_guard.release();

                CapturedFrame frame{};
                frame.surface = surface;
                frame.timing = FrameTiming{
                    .capture_ts_us = capture_ts_us,
                    .arrival_ts_us = monotonic_now_us(),
                    .repeated = false,
                };
                frame.color_space = ColorSpace::Srgb;
                frame.sequence = sequence_.fetch_add(1, std::memory_order_relaxed) + 1;
                frame.keep_alive = token;
                if (config_.linux_opts.enable_early_release) {
                    frame.on_gpu_consumed = make_early_release_callback(token);
                }

                publish_frame(std::move(frame));
            }

            void handle_shm(pw_buffer* pw_buf,
                            int width,
                            int height,
                            const Rect& content,
                            int64_t capture_ts_us) {
                spa_buffer* sb = pw_buf->buffer;
                const spa_data& d = sb->datas[0];
                if (!d.chunk || d.chunk->stride < 0 || content.empty() || width <= 0 || height <= 0 ||
                    content.x < 0 || content.y < 0 || content.x + content.width > width ||
                    content.y + content.height > height) {
                    return;
                }

                if ((d.chunk->flags & (SPA_CHUNK_FLAG_CORRUPTED | SPA_CHUNK_FLAG_EMPTY)) != 0)
                    return;
                if (d.chunk->size == 0 || d.maxsize == 0)
                    return;

                const uint64_t min_row_bytes = static_cast<uint64_t>(width) * 4u;
                const uint32_t stride =
                    (d.chunk->stride > 0) ? static_cast<uint32_t>(d.chunk->stride)
                                          : static_cast<uint32_t>(std::min<uint64_t>(
                                                min_row_bytes, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
                const uint32_t chunk_offset = d.chunk->offset;
                const uint32_t chunk_size = d.chunk->size;
                if (chunk_offset > d.maxsize || chunk_size > d.maxsize - chunk_offset)
                    return;

                if (stride < min_row_bytes)
                    return;

                const uint64_t crop_footprint =
                    static_cast<uint64_t>(content.y + content.height - 1) * stride +
                    static_cast<uint64_t>(content.x + content.width) * 4u;
                if (crop_footprint > chunk_size)
                    return;

                const uint8_t* base_ptr = static_cast<const uint8_t*>(d.data);
                void* mapped = nullptr;
                size_t mapped_len = 0;

                if (!base_ptr && d.type == SPA_DATA_MemFd && d.fd >= 0) {
                    const uint64_t map_size = static_cast<uint64_t>(d.mapoffset) + static_cast<uint64_t>(d.maxsize);
                    if (map_size == 0 || map_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
                        return;
                    struct stat fd_stat{};
                    if (::fstat(static_cast<int>(d.fd), &fd_stat) != 0 || fd_stat.st_size < 0 ||
                        static_cast<uint64_t>(fd_stat.st_size) < map_size) {
                        return;
                    }
                    mapped_len = static_cast<size_t>(map_size);
                    void* ptr = ::mmap(nullptr, mapped_len, PROT_READ, MAP_SHARED, static_cast<int>(d.fd), 0);
                    if (ptr == MAP_FAILED)
                        return;
                    mapped = ptr;
                    base_ptr = static_cast<const uint8_t*>(ptr) + d.mapoffset;
                }

                struct UnmapGuard {
                    void* ptr = nullptr;
                    size_t len = 0;
                    ~UnmapGuard() {
                        if (ptr)
                            (void) ::munmap(ptr, len);
                    }
                } unmap_guard{mapped, mapped_len};

                if (!base_ptr)
                    return;

                const uint64_t dst_stride_u64 = static_cast<uint64_t>(content.width) * 4u;
                const uint64_t dst_total_u64 = dst_stride_u64 * static_cast<uint64_t>(content.height);
                if (dst_stride_u64 > static_cast<uint64_t>(std::numeric_limits<int>::max()) ||
                    dst_total_u64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                    return;
                }

                auto dst_buf = cpu_pool_.acquire(static_cast<size_t>(dst_total_u64));
                const auto convert = detail::bgra_row(is_rgb_order_spa_format(video_info_.format),
                                                      is_opaque_spa_format(video_info_.format));

                for (int y = 0; y < content.height; ++y) {
                    const uint8_t* src_row = base_ptr + chunk_offset + static_cast<size_t>(content.y + y) * stride +
                                             static_cast<size_t>(content.x) * 4u;
                    uint8_t* dst_row = dst_buf->data() + static_cast<size_t>(y) * static_cast<size_t>(dst_stride_u64);
                    convert(src_row, dst_row, static_cast<size_t>(content.width));
                }

                CapturedFrame frame{};
                frame.surface = CpuBgraSurface{
                    .data = dst_buf->data(),
                    .stride = static_cast<int>(dst_stride_u64),
                    .width = content.width,
                    .height = content.height,
                };
                frame.timing = FrameTiming{
                    .capture_ts_us = capture_ts_us,
                    .arrival_ts_us = monotonic_now_us(),
                    .repeated = false,
                };
                frame.color_space = ColorSpace::Srgb;
                frame.sequence = sequence_.fetch_add(1, std::memory_order_relaxed) + 1;
                frame.keep_alive = std::move(dst_buf);

                publish_frame(std::move(frame));
            }

            void publish_frame(CapturedFrame frame) {
                stream_recovery_attempts_.store(0, std::memory_order_release);
                std::optional<CapturedFrame> replaced;
                {
                    std::scoped_lock lock(frame_mutex_);
                    if (stopping_.load(std::memory_order_acquire))
                        return;
                    replaced = std::move(latest_frame_);
                    latest_frame_ = std::move(frame);
                }
                // Destroy replaced frame outside frame_mutex_ to avoid lock inversion on EarlyReleaseToken.
                replaced.reset();
                frame_cv_.notify_one();
            }

            std::mutex lifecycle_mutex_;
            const PipeWireLib* pw_ = nullptr;
            CaptureConfig config_{};
            PortalScreenCastSession portal_;
            uint32_t portal_node_id_ = 0;
            uint64_t resolved_drm_device_id_ = 0;
            std::vector<linux_platform::DrmModifierList> drm_modifiers_;

            pw_thread_loop* thread_loop_ = nullptr;
            bool loop_started_ = false;
            pw_context* context_ = nullptr;
            pw_core* core_ = nullptr;
            pw_stream* stream_ = nullptr;
            pw_stream_events stream_events_{};
            spa_hook stream_listener_{};
            bool stream_listener_added_ = false;
            std::shared_ptr<StreamRuntime> runtime_;

            spa_video_info_raw video_info_{};
            bool format_valid_ = false;
            bool negotiated_dmabuf_ = false;
            uint64_t negotiated_modifier_ = DRM_FORMAT_MOD_INVALID;

            CpuBufferPool cpu_pool_;

            mutable std::mutex meta_mutex_;
            std::string restore_token_;

            std::mutex frame_mutex_;
            std::condition_variable frame_cv_;
            std::optional<CapturedFrame> latest_frame_;
            std::string stream_error_;
            TimePoint fallback_deadline_{};
            uint64_t wake_count_ = 0;

            std::atomic<bool> start_cancelled_{false};
            std::atomic<bool> stopping_{false};
            std::atomic<bool> dmabuf_disabled_{false};
            std::atomic<bool> fallback_pending_{false};
            std::atomic<bool> fallback_recreated_{false};
            std::atomic<bool> reconnect_pending_{false};
            std::atomic<uint32_t> stream_recovery_attempts_{0};
            std::atomic<bool> recreating_stream_{false};
            std::atomic<bool> gpu_active_{false};
            std::atomic<bool> fell_back_to_cpu_{false};
            std::atomic<bool> stream_ended_{false};
            std::atomic<bool> stream_paused_{false};
            std::atomic<uint64_t> sequence_{0};
        };
#else
        class PipeWireStubBackend final : public CaptureBackend {
        public:
            [[nodiscard]] std::string_view name() const noexcept override { return "pipewire"; }
            [[nodiscard]] bool is_gpu() const noexcept override { return false; }
            [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig& /*config*/) override {
                return std::unexpected("dcapture was built without PipeWire/SPA headers");
            }
            void stop() noexcept override {}
            [[nodiscard]] PollResult poll() override {
                return PollResult{
                    .status = PollStatus::Failed,
                    .frame = std::nullopt,
                    .message = "dcapture was built without PipeWire/SPA headers",
                    .fell_back_to_cpu = false,
                };
            }
        };
#endif

    } // namespace

    uint32_t drm_fourcc_to_spa_format(uint32_t drm_format) noexcept {
        for (const auto& entry : kFormatMappings) {
            if (entry.drm_format == drm_format)
                return entry.spa_format;
        }
        return 0;
    }

    uint32_t spa_format_to_drm_fourcc(uint32_t spa_format) noexcept {
        for (const auto& entry : kFormatMappings) {
            if (entry.spa_format == spa_format)
                return entry.drm_format;
        }
        return 0;
    }

    bool pipewire_runtime_available() noexcept {
#if DCAPTURE_HAVE_PIPEWIRE_HEADERS
        return pipewire_lib() != nullptr;
#else
        return false;
#endif
    }

    std::vector<linux_platform::DrmModifierList> query_drm_modifiers(uint64_t target_drm_device_id) {
        std::vector<linux_platform::DrmModifierList> results;
#if DCAPTURE_HAVE_EGL_GBM_HEADERS
        const EglGbmLib* lib = egl_gbm_lib();
        if (!lib)
            return results;

        const auto node = find_drm_render_node(target_drm_device_id);
        if (!node.has_value())
            return results;

        int raw_fd = ::open(node->c_str(), O_RDWR | O_CLOEXEC);
        if (raw_fd < 0)
            raw_fd = ::open(node->c_str(), O_RDONLY | O_CLOEXEC);
        UniqueFd drm_fd(raw_fd);
        if (!drm_fd.valid())
            return results;

        ScopedGbmDevice gbm{lib, lib->gbm_create(drm_fd.get())};
        if (!gbm.device)
            return results;

        ScopedEglDisplay display{lib, lib->get_platform_display(EGL_PLATFORM_GBM_KHR, gbm.device, nullptr)};
        EGLint major = 0;
        EGLint minor = 0;
        if (display.display == EGL_NO_DISPLAY || !lib->initialize(display.display, &major, &minor))
            return results;

        const char* extensions = lib->query_string(display.display, EGL_EXTENSIONS);
        if (has_egl_extension(extensions, "EGL_EXT_image_dma_buf_import_modifiers")) {
            for (const auto& mapping : kFormatMappings) {
                const uint32_t fmt = mapping.drm_format;
                EGLint count = 0;
                if (!lib->query_modifiers(display.display, static_cast<EGLint>(fmt), 0, nullptr, nullptr, &count) ||
                    count <= 0) {
                    continue;
                }
                std::vector<EGLuint64KHR> mods(static_cast<size_t>(count));
                std::vector<EGLBoolean> external(static_cast<size_t>(count));
                if (!lib->query_modifiers(
                        display.display, static_cast<EGLint>(fmt), count, mods.data(), external.data(), &count)) {
                    continue;
                }

                linux_platform::DrmModifierList list{};
                list.drm_format = fmt;
                const size_t n = std::min(mods.size(), static_cast<size_t>(count));
                // Prefer non-external modifiers first, followed by external-only modifiers.
                for (size_t i = 0; i < n; ++i) {
                    if (!external[i])
                        list.modifiers.push_back(mods[i]);
                }
                for (size_t i = 0; i < n; ++i) {
                    if (external[i])
                        list.modifiers.push_back(mods[i]);
                }
                if (!list.modifiers.empty()) {
                    results.push_back(std::move(list));
                }
            }
        }
#else
        (void) target_drm_device_id;
#endif
        return results;
    }

    std::unique_ptr<CaptureBackend> make_pipewire_backend() {
#if DCAPTURE_HAVE_PIPEWIRE_HEADERS
        return std::make_unique<PipeWireCaptureBackend>();
#else
        return std::make_unique<PipeWireStubBackend>();
#endif
    }

} // namespace dcapture::linux_detail
