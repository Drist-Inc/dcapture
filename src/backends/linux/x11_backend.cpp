#include "x11_backend.hpp"

#include "core/bgra.hpp"

#ifndef DCAPTURE_HAVE_X11_HEADERS
#if __has_include(<X11/Xlib.h>) && __has_include(<X11/Xatom.h>) && __has_include(<X11/Xutil.h>)
#define DCAPTURE_HAVE_X11_HEADERS 1
#else
#define DCAPTURE_HAVE_X11_HEADERS 0
#endif
#endif

#if DCAPTURE_HAVE_X11_HEADERS

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#if __has_include(<X11/extensions/XShm.h>)
#include <X11/extensions/XShm.h>
#define DCAPTURE_HAVE_XSHM_HEADER 1
#else
#define DCAPTURE_HAVE_XSHM_HEADER 0
#endif

#if __has_include(<X11/extensions/Xcomposite.h>)
#include <X11/extensions/Xcomposite.h>
#define DCAPTURE_HAVE_XCOMPOSITE_HEADER 1
#else
#define DCAPTURE_HAVE_XCOMPOSITE_HEADER 0
#endif

#if __has_include(<X11/extensions/Xdamage.h>)
#include <X11/extensions/Xdamage.h>
#define DCAPTURE_HAVE_XDAMAGE_HEADER 1
#else
#define DCAPTURE_HAVE_XDAMAGE_HEADER 0
#endif

#if __has_include(<X11/extensions/Xrandr.h>)
#include <X11/extensions/Xrandr.h>
#define DCAPTURE_HAVE_XRANDR_HEADER 1
#else
#define DCAPTURE_HAVE_XRANDR_HEADER 0
#endif

#include <dlfcn.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dcapture::linux_detail {
    namespace {

        constexpr size_t kX11CpuPoolSlots = 4;

        // Inline XRes 1.2 ABI definitions so we do not require libXRes headers at compile time.
        struct XResClientIdSpecLocal {
            XID client;
            unsigned int mask;
        };

        struct XResClientIdValueLocal {
            XResClientIdSpecLocal spec;
            long length;
            void* value;
        };

        constexpr unsigned int kXResLocalClientPidMask = 1u << 1;

        struct X11Lib {
            decltype(&::XInitThreads) init_threads = nullptr;
            decltype(&::XOpenDisplay) open_display = nullptr;
            decltype(&::XCloseDisplay) close_display = nullptr;
            decltype(&::XDefaultScreen) default_screen = nullptr;
            decltype(&::XScreenCount) screen_count = nullptr;
            decltype(&::XRootWindow) root_window = nullptr;
            decltype(&::XDisplayWidth) display_width = nullptr;
            decltype(&::XDisplayHeight) display_height = nullptr;
            decltype(&::XDefaultVisual) default_visual = nullptr;
            decltype(&::XDefaultDepth) default_depth = nullptr;
            decltype(&::XSync) sync = nullptr;
            decltype(&::XPending) pending = nullptr;
            decltype(&::XNextEvent) next_event = nullptr;
            decltype(&::XSelectInput) select_input = nullptr;
            decltype(&::XSetErrorHandler) set_error_handler = nullptr;
            decltype(&::XNextRequest) next_request = nullptr;
            decltype(&::XGetWindowAttributes) get_window_attributes = nullptr;
            decltype(&::XGetGeometry) get_geometry = nullptr;
            decltype(&::XGetImage) get_image = nullptr;
            decltype(&::XFreePixmap) free_pixmap = nullptr;
            decltype(&::XInternAtom) intern_atom = nullptr;
            decltype(&::XGetWindowProperty) get_window_property = nullptr;
            decltype(&::XQueryTree) query_tree = nullptr;
            decltype(&::XFetchName) fetch_name = nullptr;
            decltype(&::XFree) free = nullptr;
        };

#if DCAPTURE_HAVE_XSHM_HEADER
        struct XExtLib {
            decltype(&::XShmQueryExtension) shm_query_extension = nullptr;
            decltype(&::XShmCreateImage) shm_create_image = nullptr;
            decltype(&::XShmAttach) shm_attach = nullptr;
            decltype(&::XShmDetach) shm_detach = nullptr;
            decltype(&::XShmGetImage) shm_get_image = nullptr;
        };
#endif

#if DCAPTURE_HAVE_XDAMAGE_HEADER
        struct XDamageLib {
            decltype(&::XDamageQueryExtension) query_extension = nullptr;
            decltype(&::XDamageCreate) create = nullptr;
            decltype(&::XDamageDestroy) destroy = nullptr;
            decltype(&::XDamageSubtract) subtract = nullptr;
        };
#endif

#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
        struct XCompositeLib {
            decltype(&::XCompositeQueryExtension) query_extension = nullptr;
            decltype(&::XCompositeQueryVersion) query_version = nullptr;
            decltype(&::XCompositeRedirectWindow) redirect_window = nullptr;
            decltype(&::XCompositeUnredirectWindow) unredirect_window = nullptr;
            decltype(&::XCompositeNameWindowPixmap) name_window_pixmap = nullptr;
        };
#endif

        struct XResLib {
            Status (*query_extension)(Display*, int*, int*) = nullptr;
            Status (*query_version)(Display*, int*, int*) = nullptr;
            Status (*query_client_ids)(Display*, long, XResClientIdSpecLocal*, long*, XResClientIdValueLocal**) =
                nullptr;
            pid_t (*client_pid)(XResClientIdValueLocal*) = nullptr;
            void (*destroy_client_ids)(long, XResClientIdValueLocal*) = nullptr;
        };

#if DCAPTURE_HAVE_XRANDR_HEADER
        struct XRandrLib {
            decltype(&::XRRQueryExtension) query_extension = nullptr;
            decltype(&::XRRGetScreenResourcesCurrent) get_screen_resources_current = nullptr;
            decltype(&::XRRFreeScreenResources) free_screen_resources = nullptr;
            decltype(&::XRRGetCrtcInfo) get_crtc_info = nullptr;
            decltype(&::XRRFreeCrtcInfo) free_crtc_info = nullptr;
            decltype(&::XRRGetOutputInfo) get_output_info = nullptr;
            decltype(&::XRRFreeOutputInfo) free_output_info = nullptr;
            decltype(&::XRRGetOutputPrimary) get_output_primary = nullptr;
        };
#endif

        std::optional<X11Lib> load_x11_lib() noexcept {
            void* handle = ::dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
            if (!handle)
                return std::nullopt;

            const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                return fn != nullptr;
            };

            X11Lib lib{};
            const bool ok =
                load(lib.init_threads, "XInitThreads") && load(lib.open_display, "XOpenDisplay") &&
                load(lib.close_display, "XCloseDisplay") && load(lib.default_screen, "XDefaultScreen") &&
                load(lib.screen_count, "XScreenCount") && load(lib.root_window, "XRootWindow") &&
                load(lib.display_width, "XDisplayWidth") && load(lib.display_height, "XDisplayHeight") &&
                load(lib.default_visual, "XDefaultVisual") && load(lib.default_depth, "XDefaultDepth") &&
                load(lib.sync, "XSync") && load(lib.pending, "XPending") && load(lib.next_event, "XNextEvent") &&
                load(lib.select_input, "XSelectInput") && load(lib.set_error_handler, "XSetErrorHandler") &&
                load(lib.next_request, "XNextRequest") &&
                load(lib.get_window_attributes, "XGetWindowAttributes") && load(lib.get_geometry, "XGetGeometry") &&
                load(lib.get_image, "XGetImage") && load(lib.free_pixmap, "XFreePixmap") &&
                load(lib.intern_atom, "XInternAtom") && load(lib.get_window_property, "XGetWindowProperty") &&
                load(lib.query_tree, "XQueryTree") && load(lib.fetch_name, "XFetchName") && load(lib.free, "XFree");
            if (!ok) {
                ::dlclose(handle);
                return std::nullopt;
            }
            (void) lib.init_threads();
            return lib;
        }

        const X11Lib* x11_lib() noexcept {
            static const std::optional<X11Lib> loaded = load_x11_lib();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }

#if DCAPTURE_HAVE_XSHM_HEADER
        const XExtLib* xext_lib() noexcept {
            static const std::optional<XExtLib> loaded = []() -> std::optional<XExtLib> {
                void* handle = ::dlopen("libXext.so.6", RTLD_NOW | RTLD_LOCAL);
                if (!handle)
                    return std::nullopt;
                const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                    fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                    return fn != nullptr;
                };
                XExtLib lib{};
                if (load(lib.shm_query_extension, "XShmQueryExtension") &&
                    load(lib.shm_create_image, "XShmCreateImage") && load(lib.shm_attach, "XShmAttach") &&
                    load(lib.shm_detach, "XShmDetach") && load(lib.shm_get_image, "XShmGetImage")) {
                    return lib;
                }
                ::dlclose(handle);
                return std::nullopt;
            }();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }
#endif

#if DCAPTURE_HAVE_XDAMAGE_HEADER
        const XDamageLib* xdamage_lib() noexcept {
            static const std::optional<XDamageLib> loaded = []() -> std::optional<XDamageLib> {
                void* handle = ::dlopen("libXdamage.so.1", RTLD_NOW | RTLD_LOCAL);
                if (!handle)
                    return std::nullopt;
                const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                    fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                    return fn != nullptr;
                };
                XDamageLib lib{};
                if (load(lib.query_extension, "XDamageQueryExtension") && load(lib.create, "XDamageCreate") &&
                    load(lib.destroy, "XDamageDestroy") && load(lib.subtract, "XDamageSubtract")) {
                    return lib;
                }
                ::dlclose(handle);
                return std::nullopt;
            }();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }
#endif

#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
        const XCompositeLib* xcomposite_lib() noexcept {
            static const std::optional<XCompositeLib> loaded = []() -> std::optional<XCompositeLib> {
                void* handle = ::dlopen("libXcomposite.so.1", RTLD_NOW | RTLD_LOCAL);
                if (!handle)
                    return std::nullopt;
                const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                    fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                    return fn != nullptr;
                };
                XCompositeLib lib{};
                if (load(lib.query_extension, "XCompositeQueryExtension") &&
                    load(lib.query_version, "XCompositeQueryVersion") &&
                    load(lib.redirect_window, "XCompositeRedirectWindow") &&
                    load(lib.unredirect_window, "XCompositeUnredirectWindow") &&
                    load(lib.name_window_pixmap, "XCompositeNameWindowPixmap")) {
                    return lib;
                }
                ::dlclose(handle);
                return std::nullopt;
            }();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }
#endif

        const XResLib* xres_lib() noexcept {
            static const std::optional<XResLib> loaded = []() -> std::optional<XResLib> {
                void* handle = ::dlopen("libXRes.so.1", RTLD_NOW | RTLD_LOCAL);
                if (!handle)
                    return std::nullopt;
                const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                    fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                    return fn != nullptr;
                };
                XResLib lib{};
                if (load(lib.query_client_ids, "XResQueryClientIds") && load(lib.client_pid, "XResGetClientPid") &&
                    load(lib.destroy_client_ids, "XResClientIdsDestroy")) {
                    (void) load(lib.query_extension, "XResQueryExtension");
                    (void) load(lib.query_version, "XResQueryVersion");
                    return lib;
                }
                ::dlclose(handle);
                return std::nullopt;
            }();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }

#if DCAPTURE_HAVE_XRANDR_HEADER
        const XRandrLib* xrandr_lib() noexcept {
            static const std::optional<XRandrLib> loaded = []() -> std::optional<XRandrLib> {
                void* handle = ::dlopen("libXrandr.so.2", RTLD_NOW | RTLD_LOCAL);
                if (!handle)
                    return std::nullopt;
                const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                    fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                    return fn != nullptr;
                };
                XRandrLib lib{};
                if (load(lib.query_extension, "XRRQueryExtension") &&
                    load(lib.get_screen_resources_current, "XRRGetScreenResourcesCurrent") &&
                    load(lib.free_screen_resources, "XRRFreeScreenResources") &&
                    load(lib.get_crtc_info, "XRRGetCrtcInfo") && load(lib.free_crtc_info, "XRRFreeCrtcInfo") &&
                    load(lib.get_output_info, "XRRGetOutputInfo") && load(lib.free_output_info, "XRRFreeOutputInfo") &&
                    load(lib.get_output_primary, "XRRGetOutputPrimary")) {
                    return lib;
                }
                ::dlclose(handle);
                return std::nullopt;
            }();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }
#endif

        // Process-wide serialized X11 error trap around XSetErrorHandler + XSync.
        // Uses atomic handler state to avoid data races with unrelated Xlib threads and releases
        // the global mutex immediately in finish() so nested scopes after finish() never deadlock.
        class X11ErrorTrap final {
        public:
            X11ErrorTrap(const X11Lib& x11, Display* display) noexcept
                : x11_(x11)
                , display_(display)
                , lock_(global_mutex()) {
                if (display_) {
                    x11_.sync(display_, False);
                    first_serial_.store(x11_.next_request(display_), std::memory_order_release);
                    last_error_.store(0, std::memory_order_release);
                    active_display_.store(display_, std::memory_order_release);
                    saved_prev_ = x11_.set_error_handler(&X11ErrorTrap::handler);
                    previous_handler_.store(saved_prev_, std::memory_order_release);
                    active_ = true;
                } else {
                    lock_.unlock();
                }
            }

            ~X11ErrorTrap() noexcept { (void) finish(); }

            X11ErrorTrap(const X11ErrorTrap&) = delete;
            X11ErrorTrap& operator=(const X11ErrorTrap&) = delete;

            unsigned char finish() noexcept {
                if (!active_)
                    return trapped_error_;
                x11_.sync(display_, False);
                // Clear active_display_ before restoring so unrelated threads still forward via previous_handler_.
                active_display_.store(nullptr, std::memory_order_release);
                x11_.set_error_handler(saved_prev_);
                saved_prev_ = nullptr;
                trapped_error_ = last_error_.load(std::memory_order_acquire);
                active_ = false;
                if (lock_.owns_lock())
                    lock_.unlock();
                return trapped_error_;
            }

        private:
            static std::mutex& global_mutex() noexcept {
                static std::mutex m;
                return m;
            }

            static int handler(Display* display, XErrorEvent* event) noexcept {
                Display* trapped = active_display_.load(std::memory_order_acquire);
                if (display && display == trapped && event) {
                    const unsigned long first = first_serial_.load(std::memory_order_acquire);
                    // Modular sequence comparison handles unsigned long wraparound cleanly.
                    if (static_cast<long>(event->serial - first) >= 0) {
                        unsigned char expected = 0;
                        (void) last_error_.compare_exchange_strong(
                            expected, event->error_code, std::memory_order_acq_rel);
                        return 0;
                    }
                }
                if (XErrorHandler prev = previous_handler_.load(std::memory_order_acquire))
                    return prev(display, event);
                return 0;
            }

            static inline std::atomic<Display*> active_display_{nullptr};
            static inline std::atomic<unsigned long> first_serial_{0};
            static inline std::atomic<unsigned char> last_error_{0};
            static inline std::atomic<XErrorHandler> previous_handler_{nullptr};

            const X11Lib& x11_;
            Display* display_ = nullptr;
            std::unique_lock<std::mutex> lock_;
            XErrorHandler saved_prev_ = nullptr;
            bool active_ = false;
            unsigned char trapped_error_ = 0;
        };

        class ScopedDisplay final {
        public:
            explicit ScopedDisplay(const X11Lib* x11) noexcept
                : x11_(x11) {
                if (x11_) {
                    const char* env_display = std::getenv("DISPLAY");
                    if (env_display && env_display[0] != '\0')
                        display_ = x11_->open_display(nullptr);
                }
            }

            ~ScopedDisplay() noexcept { reset(); }

            ScopedDisplay(const ScopedDisplay&) = delete;
            ScopedDisplay& operator=(const ScopedDisplay&) = delete;

            ScopedDisplay(ScopedDisplay&& other) noexcept
                : x11_(other.x11_)
                , display_(std::exchange(other.display_, nullptr)) {}

            ScopedDisplay& operator=(ScopedDisplay&& other) noexcept {
                if (this != &other) {
                    reset();
                    x11_ = other.x11_;
                    display_ = std::exchange(other.display_, nullptr);
                }
                return *this;
            }

            void reset() noexcept {
                if (display_ && x11_) {
                    x11_->close_display(display_);
                }
                display_ = nullptr;
            }

            [[nodiscard]] Display* get() const noexcept { return display_; }
            explicit operator bool() const noexcept { return display_ != nullptr; }

        private:
            const X11Lib* x11_ = nullptr;
            Display* display_ = nullptr;
        };

        void destroy_ximage(XImage* img) noexcept {
            if (img && img->f.destroy_image) {
                img->f.destroy_image(img);
            }
        }

        int64_t monotonic_now_us() noexcept {
            return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        }

        class X11BufferPool final {
        public:
            std::shared_ptr<std::vector<uint8_t>> acquire(size_t bytes) {
                std::scoped_lock lock(mutex_);
                for (auto& slot : slots_) {
                    if (slot && slot.use_count() == 1) {
                        slot->resize(bytes);
                        return slot;
                    }
                }
                auto buf = std::make_shared<std::vector<uint8_t>>(bytes);
                if (slots_.size() < kX11CpuPoolSlots)
                    slots_.push_back(buf);
                return buf;
            }

        private:
            std::mutex mutex_;
            std::vector<std::shared_ptr<std::vector<uint8_t>>> slots_;
        };

        struct ChannelLayout {
            unsigned long mask = 0;
            unsigned int shift = 0;
            unsigned int max_val = 0;
        };

        ChannelLayout analyze_mask(unsigned long mask) noexcept {
            if (mask == 0)
                return {};
            unsigned int shift = 0;
            unsigned long shifted = mask;
            while ((shifted & 1ul) == 0 && shift < 64) {
                shifted >>= 1;
                ++shift;
            }
            return ChannelLayout{
                .mask = mask,
                .shift = shift,
                .max_val = static_cast<unsigned int>(shifted),
            };
        }

        uint8_t extract_channel_u8(unsigned long pixel, const ChannelLayout& ch) noexcept {
            if (ch.max_val == 0)
                return 0;
            const unsigned long raw = (pixel & ch.mask) >> ch.shift;
            if (ch.max_val == 255u)
                return static_cast<uint8_t>(raw);
            return static_cast<uint8_t>((raw * 255ul + (ch.max_val / 2ul)) / ch.max_val);
        }

        // Safely converts an XImage into tightly packed BGRA8888 (alpha = 0xFF).
        // Uses fallback_visual masks when XGetImage on an XComposite pixmap returns zero masks.
        bool convert_ximage_to_bgra(const XImage* image,
                                    const Visual* fallback_visual,
                                    std::vector<uint8_t>& out,
                                    int& out_stride) {
            if (!image || !image->data || image->width <= 0 || image->height <= 0 ||
                image->width > kMaxFrameDimension || image->height > kMaxFrameDimension || image->bytes_per_line <= 0) {
                return false;
            }

            const uint64_t dst_stride_u64 = static_cast<uint64_t>(image->width) * 4u;
            const uint64_t dst_bytes_u64 = dst_stride_u64 * static_cast<uint64_t>(image->height);
            if (dst_stride_u64 > static_cast<uint64_t>(std::numeric_limits<int>::max()) ||
                dst_bytes_u64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                return false;
            }

            unsigned long r_mask = image->red_mask;
            unsigned long g_mask = image->green_mask;
            unsigned long b_mask = image->blue_mask;
            if (r_mask == 0 && g_mask == 0 && b_mask == 0 && fallback_visual) {
                r_mask = fallback_visual->red_mask;
                g_mask = fallback_visual->green_mask;
                b_mask = fallback_visual->blue_mask;
            }
            if (r_mask == 0 || g_mask == 0 || b_mask == 0)
                return false;

            const ChannelLayout r_ch = analyze_mask(r_mask);
            const ChannelLayout g_ch = analyze_mask(g_mask);
            const ChannelLayout b_ch = analyze_mask(b_mask);
            if (r_ch.max_val == 0 || g_ch.max_val == 0 || b_ch.max_val == 0)
                return false;

            const bool fast_bgrx = image->bits_per_pixel == 32 && image->byte_order == LSBFirst &&
                                   r_mask == 0x00FF0000ul && g_mask == 0x0000FF00ul && b_mask == 0x000000FFul;

            if (image->bits_per_pixel == 32 && static_cast<uint64_t>(image->bytes_per_line) < dst_stride_u64)
                return false;

            const uint64_t min_bpp_row =
                (static_cast<uint64_t>(image->width) * static_cast<uint64_t>(std::max(1, image->bits_per_pixel)) + 7u) /
                8u;
            if (static_cast<uint64_t>(image->bytes_per_line) < min_bpp_row)
                return false;

            out.resize(static_cast<size_t>(dst_bytes_u64));
            out_stride = static_cast<int>(dst_stride_u64);

            if (fast_bgrx) {
                const auto convert_bgrx = detail::bgra_row(false, true);
                for (int y = 0; y < image->height; ++y) {
                    const auto* src = reinterpret_cast<const uint8_t*>(image->data) +
                                      static_cast<size_t>(y) * static_cast<size_t>(image->bytes_per_line);
                    uint8_t* dst = out.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_stride_u64);
                    convert_bgrx(src, dst, static_cast<size_t>(image->width));
                }
                return true;
            }

            if (image->bits_per_pixel == 32 && image->byte_order == LSBFirst) {
                for (int y = 0; y < image->height; ++y) {
                    const auto* src = reinterpret_cast<const uint8_t*>(image->data) +
                                      static_cast<size_t>(y) * static_cast<size_t>(image->bytes_per_line);
                    uint8_t* dst = out.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_stride_u64);
                    for (int x = 0; x < image->width; ++x) {
                        uint32_t pixel = 0;
                        std::memcpy(&pixel, src + static_cast<size_t>(x) * 4u, sizeof(pixel));
                        const size_t off = static_cast<size_t>(x) * 4u;
                        dst[off + 0] = extract_channel_u8(pixel, b_ch);
                        dst[off + 1] = extract_channel_u8(pixel, g_ch);
                        dst[off + 2] = extract_channel_u8(pixel, r_ch);
                        dst[off + 3] = 0xFFu;
                    }
                }
                return true;
            }

            if (!image->f.get_pixel)
                return false;
            for (int y = 0; y < image->height; ++y) {
                uint8_t* dst = out.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_stride_u64);
                for (int x = 0; x < image->width; ++x) {
                    const unsigned long pixel = image->f.get_pixel(const_cast<XImage*>(image), x, y);
                    const size_t off = static_cast<size_t>(x) * 4u;
                    dst[off + 0] = extract_channel_u8(pixel, b_ch);
                    dst[off + 1] = extract_channel_u8(pixel, g_ch);
                    dst[off + 2] = extract_channel_u8(pixel, r_ch);
                    dst[off + 3] = 0xFFu;
                }
            }
            return true;
        }

        struct ScreenRectInfo {
            int64_t id = 0;
            int screen_index = 0;
            Rect bounds{};
            std::string title;
            bool primary = false;
        };

        std::vector<ScreenRectInfo> query_x11_screens(const X11Lib& x11, Display* display) {
            std::vector<ScreenRectInfo> screens;
            const int default_screen = x11.default_screen(display);

#if DCAPTURE_HAVE_XRANDR_HEADER
            if (const XRandrLib* rr = xrandr_lib()) {
                int ev_base = 0;
                int err_base = 0;
                if (rr->query_extension(display, &ev_base, &err_base)) {
                    ::Window root = x11.root_window(display, default_screen);
                    X11ErrorTrap trap(x11, display);
                    XRRScreenResources* res = rr->get_screen_resources_current(display, root);
                    const RROutput primary_output = rr->get_output_primary(display, root);
                    if (trap.finish() == 0 && res) {
                        for (int i = 0; i < res->noutput; ++i) {
                            X11ErrorTrap out_trap(x11, display);
                            XRROutputInfo* out_info = rr->get_output_info(display, res, res->outputs[i]);
                            if (out_trap.finish() != 0 || !out_info) {
                                if (out_info)
                                    rr->free_output_info(out_info);
                                continue;
                            }
                            if (out_info->connection == RR_Connected && out_info->crtc != None) {
                                X11ErrorTrap crtc_trap(x11, display);
                                XRRCrtcInfo* crtc = rr->get_crtc_info(display, res, out_info->crtc);
                                if (crtc_trap.finish() == 0 && crtc && crtc->width > 0 && crtc->height > 0) {
                                    ScreenRectInfo info{};
                                    info.id = static_cast<int64_t>(res->outputs[i]);
                                    info.screen_index = default_screen;
                                    info.bounds = Rect{
                                        .x = crtc->x,
                                        .y = crtc->y,
                                        .width = static_cast<int>(crtc->width),
                                        .height = static_cast<int>(crtc->height),
                                    };
                                    info.title = out_info->name ? std::string(out_info->name)
                                                                : ("Display " + std::to_string(screens.size() + 1));
                                    info.primary = (res->outputs[i] == primary_output);
                                    screens.push_back(std::move(info));
                                }
                                if (crtc)
                                    rr->free_crtc_info(crtc);
                            }
                            rr->free_output_info(out_info);
                        }
                        rr->free_screen_resources(res);
                    }
                }
            }
#endif

            if (!screens.empty()) {
                bool any_primary = false;
                for (const auto& s : screens) {
                    if (s.primary) {
                        any_primary = true;
                        break;
                    }
                }
                if (!any_primary)
                    screens.front().primary = true;
                return screens;
            }

            const int count = x11.screen_count(display);
            for (int i = 0; i < count; ++i) {
                const int w = x11.display_width(display, i);
                const int h = x11.display_height(display, i);
                if (w <= 0 || h <= 0)
                    continue;
                screens.push_back(ScreenRectInfo{
                    .id = static_cast<int64_t>(i),
                    .screen_index = i,
                    .bounds = Rect{
                        .x = 0,
                        .y = 0,
                        .width = w,
                        .height = h,
                    },
                    .title = "Screen " + std::to_string(i + 1),
                    .primary = (i == default_screen),
                });
            }
            return screens;
        }

        pid_t xres_client_pid(const X11Lib& x11, Display* display, ::Window window) noexcept {
            const XResLib* xres = xres_lib();
            if (!xres)
                return 0;

            if (xres->query_extension && xres->query_version) {
                int ev = 0;
                int err = 0;
                int major = 0;
                int minor = 0;
                if (!xres->query_extension(display, &ev, &err) || !xres->query_version(display, &major, &minor) ||
                    (major < 1 || (major == 1 && minor < 2))) {
                    return 0;
                }
            }

            XResClientIdSpecLocal spec{
                .client = window,
                .mask = kXResLocalClientPidMask,
            };
            long count = 0;
            XResClientIdValueLocal* ids = nullptr;
            X11ErrorTrap trap(x11, display);
            const Status status = xres->query_client_ids(display, 1, &spec, &count, &ids);
            pid_t pid = 0;
            if (trap.finish() == 0 && status == Success && ids) {
                for (long i = 0; i < count && pid <= 0; ++i) {
                    pid = xres->client_pid(&ids[i]);
                }
            }
            if (ids)
                xres->destroy_client_ids(count, ids);
            return pid > 0 ? pid : 0;
        }

        pid_t net_wm_pid(const X11Lib& x11, Display* display, ::Window window) noexcept {
            const Atom pid_atom = x11.intern_atom(display, "_NET_WM_PID", True);
            if (pid_atom == None)
                return 0;
            X11ErrorTrap trap(x11, display);
            Atom actual_type = None;
            int actual_format = 0;
            unsigned long count = 0;
            unsigned long remaining = 0;
            unsigned char* data = nullptr;
            const int status = x11.get_window_property(
                display, window, pid_atom, 0, 1, False, XA_CARDINAL, &actual_type, &actual_format, &count, &remaining,
                &data);
            pid_t pid = 0;
            if (trap.finish() == 0 && status == Success && data && actual_type == XA_CARDINAL && actual_format == 32 &&
                count == 1) {
                // Xlib stores format-32 property values in unsigned long slots even on LP64.
                const unsigned long value = *reinterpret_cast<const unsigned long*>(data);
                if (value > 0 && value <= static_cast<unsigned long>(std::numeric_limits<pid_t>::max()))
                    pid = static_cast<pid_t>(value);
            }
            if (data)
                x11.free(data);
            return pid;
        }

        bool is_valid_user_process(pid_t pid) noexcept {
            if (pid <= 1)
                return false;
            const std::string path = "/proc/" + std::to_string(pid);
            struct stat info{};
            if (::stat(path.c_str(), &info) != 0 || info.st_uid != ::getuid())
                return false;
            std::ifstream cmdline(path + "/cmdline");
            return cmdline.peek() != std::ifstream::traits_type::eof();
        }

        std::string query_window_title(const X11Lib& x11, Display* display, ::Window window) {
            const Atom net_wm_name = x11.intern_atom(display, "_NET_WM_NAME", True);
            const Atom utf8_string = x11.intern_atom(display, "UTF8_STRING", True);
            if (net_wm_name != None && utf8_string != None) {
                X11ErrorTrap trap(x11, display);
                Atom type = None;
                int format = 0;
                unsigned long count = 0;
                unsigned long remaining = 0;
                unsigned char* data = nullptr;
                const int status = x11.get_window_property(
                    display, window, net_wm_name, 0, 1024, False, utf8_string, &type, &format, &count, &remaining,
                    &data);
                std::string result;
                if (trap.finish() == 0 && status == Success && data && type == utf8_string && format == 8 &&
                    count > 0) {
                    result.assign(reinterpret_cast<const char*>(data), count);
                }
                if (data)
                    x11.free(data);
                if (!result.empty())
                    return result;
            }

            X11ErrorTrap trap(x11, display);
            char* legacy_name = nullptr;
            const Status fetched = x11.fetch_name(display, window, &legacy_name);
            std::string title;
            if (trap.finish() == 0 && fetched != 0 && legacy_name) {
                title = legacy_name;
            }
            if (legacy_name)
                x11.free(legacy_name);
            return title;
        }

        std::vector<::Window> query_client_windows(const X11Lib& x11, Display* display, ::Window root) {
            std::vector<::Window> windows;

            const auto try_ewmh_list = [&](const char* atom_name) -> bool {
                const Atom prop = x11.intern_atom(display, atom_name, True);
                if (prop == None)
                    return false;
                X11ErrorTrap trap(x11, display);
                Atom type = None;
                int format = 0;
                unsigned long count = 0;
                unsigned long remaining = 0;
                unsigned char* data = nullptr;
                const int status = x11.get_window_property(
                    display, root, prop, 0, 4096, False, XA_WINDOW, &type, &format, &count, &remaining, &data);
                const bool ok =
                    trap.finish() == 0 && status == Success && data && type == XA_WINDOW && format == 32 && count > 0;
                if (ok) {
                    const auto* raw = reinterpret_cast<const ::Window*>(data);
                    windows.assign(raw, raw + count);
                }
                if (data)
                    x11.free(data);
                return ok;
            };

            if (try_ewmh_list("_NET_CLIENT_LIST_STACKING") || try_ewmh_list("_NET_CLIENT_LIST")) {
                return windows;
            }

            X11ErrorTrap trap(x11, display);
            ::Window root_ret = None;
            ::Window parent_ret = None;
            ::Window* children = nullptr;
            unsigned int nchildren = 0;
            const Status ok = x11.query_tree(display, root, &root_ret, &parent_ret, &children, &nchildren);
            if (trap.finish() == 0 && ok != 0 && children) {
                windows.assign(children, children + nchildren);
            }
            if (children)
                x11.free(children);
            return windows;
        }

#if DCAPTURE_HAVE_XSHM_HEADER
        struct ShmImageState final {
            const X11Lib* x11 = nullptr;
            const XExtLib* xext = nullptr;
            Display* display = nullptr;
            XImage* image = nullptr;
            XShmSegmentInfo seg{};
            int width = 0;
            int height = 0;
            bool attached = false;
            bool shm_id_valid = false;
            bool shm_addr_valid = false;

            ~ShmImageState() noexcept { destroy(); }

            bool create(const X11Lib& x11_ref,
                        const XExtLib& xext_ref,
                        Display* dpy,
                        Visual* visual,
                        unsigned int depth,
                        int w,
                        int h) noexcept {
                destroy();
                if (!dpy || !visual || w <= 0 || h <= 0 || w > kMaxFrameDimension || h > kMaxFrameDimension)
                    return false;

                x11 = &x11_ref;
                xext = &xext_ref;
                display = dpy;
                seg = XShmSegmentInfo{};
                seg.shmid = -1;
                seg.shmaddr = reinterpret_cast<char*>(-1);
                seg.readOnly = False;

                image = xext->shm_create_image(display, visual, depth, ZPixmap, nullptr, &seg,
                                               static_cast<unsigned int>(w), static_cast<unsigned int>(h));
                if (!image || image->bytes_per_line <= 0) {
                    destroy();
                    return false;
                }

                const uint64_t bytes_u64 =
                    static_cast<uint64_t>(image->bytes_per_line) * static_cast<uint64_t>(image->height);
                if (bytes_u64 == 0 || bytes_u64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                    destroy();
                    return false;
                }

                seg.shmid = ::shmget(IPC_PRIVATE, static_cast<size_t>(bytes_u64), IPC_CREAT | 0600);
                if (seg.shmid < 0) {
                    destroy();
                    return false;
                }
                shm_id_valid = true;

                void* addr = ::shmat(seg.shmid, nullptr, 0);
                if (addr == reinterpret_cast<void*>(-1)) {
                    destroy();
                    return false;
                }
                seg.shmaddr = static_cast<char*>(addr);
                image->data = seg.shmaddr;
                shm_addr_valid = true;

                X11ErrorTrap trap(*x11, display);
                const Status attach_ok = xext->shm_attach(display, &seg);
                if (trap.finish() != 0 || attach_ok == 0) {
                    destroy();
                    return false;
                }
                attached = true;

                // Mark segment for automatic removal once both X server and client detach.
                if (::shmctl(seg.shmid, IPC_RMID, nullptr) == 0) {
                    shm_id_valid = false;
                }
                width = w;
                height = h;
                return true;
            }

            void destroy() noexcept {
                if (attached && x11 && xext && display) {
                    X11ErrorTrap trap(*x11, display);
                    (void) xext->shm_detach(display, &seg);
                    (void) trap.finish();
                    attached = false;
                }
                if (image) {
                    // Prevent XDestroyImage from calling free() on SHM memory.
                    image->data = nullptr;
                    destroy_ximage(image);
                    image = nullptr;
                }
                if (shm_addr_valid && seg.shmaddr != reinterpret_cast<char*>(-1)) {
                    (void) ::shmdt(seg.shmaddr);
                    seg.shmaddr = reinterpret_cast<char*>(-1);
                    shm_addr_valid = false;
                }
                if (shm_id_valid && seg.shmid >= 0) {
                    if (::shmctl(seg.shmid, IPC_RMID, nullptr) == 0) {
                        seg.shmid = -1;
                        shm_id_valid = false;
                    }
                }
                width = 0;
                height = 0;
                display = nullptr;
            }
        };
#endif

        DesktopThumbnail scale_bgra_thumbnail(const std::vector<uint8_t>& src,
                                              int src_w,
                                              int src_h,
                                              int src_stride,
                                              FrameSize max_size) {
            FrameSize target{src_w, src_h};
            if (!max_size.empty()) {
                target = fit_within(src_w, src_h, max_size.width, max_size.height);
            }
            if (target.empty()) {
                target = FrameSize{src_w, src_h};
            }

            DesktopThumbnail thumb{};
            thumb.width = target.width;
            thumb.height = target.height;
            thumb.stride = target.width * 4;
            thumb.bgra.resize(static_cast<size_t>(thumb.stride) * static_cast<size_t>(thumb.height));

            if (target.width == src_w && target.height == src_h && thumb.stride == src_stride) {
                std::memcpy(thumb.bgra.data(), src.data(), thumb.bgra.size());
                return thumb;
            }

            for (int y = 0; y < target.height; ++y) {
                const int sy = std::min(src_h - 1,
                                        static_cast<int>((static_cast<int64_t>(y) * src_h) / target.height));
                const uint8_t* src_row = src.data() + static_cast<size_t>(sy) * static_cast<size_t>(src_stride);
                uint8_t* dst_row = thumb.bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(thumb.stride);
                for (int x = 0; x < target.width; ++x) {
                    const int sx = std::min(src_w - 1,
                                            static_cast<int>((static_cast<int64_t>(x) * src_w) / target.width));
                    std::memcpy(dst_row + static_cast<size_t>(x) * 4u, src_row + static_cast<size_t>(sx) * 4u, 4u);
                }
            }
            return thumb;
        }

        class X11CaptureBackend final : public CaptureBackend {
        public:
            X11CaptureBackend() = default;
            ~X11CaptureBackend() override { stop(); }

            [[nodiscard]] std::string_view name() const noexcept override { return "x11"; }
            [[nodiscard]] bool is_gpu() const noexcept override { return false; }

            [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig& config) override {
                stop();

                const X11Lib* x11 = x11_lib();
                if (!x11)
                    return std::unexpected("libX11.so.6 is unavailable");

                ScopedDisplay dpy(x11);
                if (!dpy)
                    return std::unexpected("failed to open X11 display");

                x11_ = x11;
                display_ = std::move(dpy);
                config_ = config;
                sequence_ = 0;
                has_captured_first_ = false;
                window_destroyed_ = false;
                pixmap_invalidated_ = false;
                target_hidden_.store(false, std::memory_order_release);

#if DCAPTURE_HAVE_XSHM_HEADER
                const XExtLib* xext = xext_lib();
                shm_supported_ = xext != nullptr && xext->shm_query_extension(display_.get()) != 0;
#endif

#if DCAPTURE_HAVE_XDAMAGE_HEADER
                if (const XDamageLib* xdamage = xdamage_lib()) {
                    int err_base = 0;
                    damage_supported_ = xdamage->query_extension(display_.get(), &damage_event_base_, &err_base) != 0;
                }
#endif

#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
                if (const XCompositeLib* xcomp = xcomposite_lib()) {
                    int ev = 0;
                    int err = 0;
                    int major = 0;
                    int minor = 0;
                    composite_supported_ = xcomp->query_extension(display_.get(), &ev, &err) != 0 &&
                                           xcomp->query_version(display_.get(), &major, &minor) != 0 &&
                                           (major > 0 || minor >= 2);
                }
#endif

                switch (config.kind) {
                    case SourceKind::Screen:
                    case SourceKind::Portal:
                        return start_screen(config.source_id);
                    case SourceKind::Window:
                        return start_window(static_cast<::Window>(config.source_id));
                }

                stop();
                return std::unexpected("unsupported X11 source kind");
            }

            void stop() noexcept override {
                if (display_ && x11_) {
                    if (named_pixmap_ != None) {
                        X11ErrorTrap trap(*x11_, display_.get());
                        x11_->free_pixmap(display_.get(), named_pixmap_);
                        (void) trap.finish();
                        named_pixmap_ = None;
                    }
#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
                    if (redirected_window_ && target_window_ != None) {
                        if (const XCompositeLib* xcomp = xcomposite_lib()) {
                            X11ErrorTrap trap(*x11_, display_.get());
                            xcomp->unredirect_window(display_.get(), target_window_, CompositeRedirectAutomatic);
                            (void) trap.finish();
                        }
                        redirected_window_ = false;
                    }
#endif
#if DCAPTURE_HAVE_XDAMAGE_HEADER
                    if (damage_ != None) {
                        if (const XDamageLib* xdamage = xdamage_lib()) {
                            X11ErrorTrap trap(*x11_, display_.get());
                            xdamage->destroy(display_.get(), damage_);
                            (void) trap.finish();
                        }
                        damage_ = None;
                    }
#endif
#if DCAPTURE_HAVE_XSHM_HEADER
                    shm_.destroy();
#endif
                }

                display_.reset();
                target_window_ = None;
                capture_bounds_ = {};
                pixmap_width_ = 0;
                pixmap_height_ = 0;
                has_captured_first_ = false;
                window_destroyed_ = false;
                pixmap_invalidated_ = false;
                target_hidden_.store(false, std::memory_order_release);
            }

            [[nodiscard]] PollResult poll() override {
                if (!display_ || !x11_) {
                    return PollResult{
                        .status = PollStatus::Failed,
                        .frame = std::nullopt,
                        .message = "X11 backend is not started",
                        .fell_back_to_cpu = false,
                    };
                }

                switch (config_.kind) {
                    case SourceKind::Screen:
                    case SourceKind::Portal:
                        return poll_screen();
                    case SourceKind::Window:
                        return poll_window();
                }

                return PollResult{
                    .status = PollStatus::Failed,
                    .frame = std::nullopt,
                    .message = "invalid X11 source kind",
                    .fell_back_to_cpu = false,
                };
            }

            [[nodiscard]] bool is_target_hidden() const noexcept override {
                return target_hidden_.load(std::memory_order_acquire);
            }

        private:
            std::expected<void, std::string> start_screen(int64_t source_id) {
                const auto screens = query_x11_screens(*x11_, display_.get());
                if (screens.empty()) {
                    stop();
                    return std::unexpected("no X11 screens found");
                }

                const ScreenRectInfo* selected = nullptr;
                if (source_id != 0) {
                    for (const auto& s : screens) {
                        if (s.id == source_id) {
                            selected = &s;
                            break;
                        }
                    }
                    if (!selected) {
                        stop();
                        return std::unexpected("requested X11 screen source_id is not available");
                    }
                } else {
                    selected = &screens.front();
                    for (const auto& s : screens) {
                        if (s.primary) {
                            selected = &s;
                            break;
                        }
                    }
                }

                screen_index_ = selected->screen_index;
                target_window_ = x11_->root_window(display_.get(), screen_index_);
                capture_bounds_ = selected->bounds;

#if DCAPTURE_HAVE_XDAMAGE_HEADER
                if (damage_supported_) {
                    if (const XDamageLib* xdamage = xdamage_lib()) {
                        X11ErrorTrap trap(*x11_, display_.get());
                        damage_ = xdamage->create(display_.get(), target_window_, XDamageReportNonEmpty);
                        if (trap.finish() != 0)
                            damage_ = None;
                    }
                }
#endif

#if DCAPTURE_HAVE_XSHM_HEADER
                if (shm_supported_) {
                    if (const XExtLib* xext = xext_lib()) {
                        (void) shm_.create(*x11_,
                                           *xext,
                                           display_.get(),
                                           x11_->default_visual(display_.get(), screen_index_),
                                           static_cast<unsigned int>(x11_->default_depth(display_.get(), screen_index_)),
                                           capture_bounds_.width,
                                           capture_bounds_.height);
                    }
                }
#endif

                return {};
            }

            std::expected<void, std::string> start_window(::Window window) {
                if (window == None) {
                    stop();
                    return std::unexpected("invalid X11 window id");
                }

                XWindowAttributes attrs{};
                {
                    X11ErrorTrap trap(*x11_, display_.get());
                    const Status ok = x11_->get_window_attributes(display_.get(), window, &attrs);
                    if (trap.finish() != 0 || ok == 0) {
                        stop();
                        return std::unexpected("X11 window does not exist");
                    }
                }

                target_window_ = window;
                target_hidden_.store(attrs.map_state != IsViewable, std::memory_order_release);

                // Subscribe to StructureNotify on our private connection to detect remap/resize/destroy
                // even when a window unmaps and remaps at identical dimensions between polls.
                {
                    X11ErrorTrap trap(*x11_, display_.get());
                    (void) x11_->select_input(display_.get(), target_window_, StructureNotifyMask);
                    (void) trap.finish();
                }

#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
                if (composite_supported_) {
                    if (const XCompositeLib* xcomp = xcomposite_lib()) {
                        X11ErrorTrap trap(*x11_, display_.get());
                        xcomp->redirect_window(display_.get(), target_window_, CompositeRedirectAutomatic);
                        if (trap.finish() == 0)
                            redirected_window_ = true;
                    }
                }
#endif

#if DCAPTURE_HAVE_XDAMAGE_HEADER
                if (damage_supported_) {
                    if (const XDamageLib* xdamage = xdamage_lib()) {
                        X11ErrorTrap trap(*x11_, display_.get());
                        damage_ = xdamage->create(display_.get(), target_window_, XDamageReportNonEmpty);
                        if (trap.finish() != 0)
                            damage_ = None;
                    }
                }
#endif

                return {};
            }

            bool consume_events() noexcept {
                [[maybe_unused]] bool damaged = false;
                while (x11_->pending(display_.get()) > 0) {
                    XEvent event{};
                    x11_->next_event(display_.get(), &event);
#if DCAPTURE_HAVE_XDAMAGE_HEADER
                    if (damage_ != None && event.type == damage_event_base_ + XDamageNotify) {
                        damaged = true;
                        continue;
                    }
#endif
                    if (config_.kind == SourceKind::Window) {
                        if (event.type == DestroyNotify && event.xdestroywindow.window == target_window_) {
                            window_destroyed_ = true;
                            pixmap_invalidated_ = true;
                        } else if ((event.type == MapNotify && event.xmap.window == target_window_) ||
                                   (event.type == UnmapNotify && event.xunmap.window == target_window_) ||
                                   (event.type == ConfigureNotify && event.xconfigure.window == target_window_)) {
                            pixmap_invalidated_ = true;
                            damaged = true;
                        }
                    }
                }

#if DCAPTURE_HAVE_XDAMAGE_HEADER
                if (damage_ == None)
                    return true;
                if (damaged) {
                    if (const XDamageLib* xdamage = xdamage_lib()) {
                        X11ErrorTrap trap(*x11_, display_.get());
                        xdamage->subtract(display_.get(), damage_, None, None);
                        (void) trap.finish();
                    }
                }
                return damaged;
#else
                return true;
#endif
            }

            PollResult poll_screen() {
                const bool damaged = consume_events();
                if (has_captured_first_ && !damaged) {
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                // Clamp bounds to current root geometry in case of RandR reconfiguration.
                const int root_w = x11_->display_width(display_.get(), screen_index_);
                const int root_h = x11_->display_height(display_.get(), screen_index_);
                if (root_w <= 0 || root_h <= 0) {
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }
                const int x = std::clamp(capture_bounds_.x, 0, root_w - 1);
                const int y = std::clamp(capture_bounds_.y, 0, root_h - 1);
                const int w = std::min(capture_bounds_.width, root_w - x);
                const int h = std::min(capture_bounds_.height, root_h - y);
                if (w <= 0 || h <= 0 || w > kMaxFrameDimension || h > kMaxFrameDimension) {
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                Visual* default_visual = x11_->default_visual(display_.get(), screen_index_);
                const int64_t ts_us = monotonic_now_us();

#if DCAPTURE_HAVE_XSHM_HEADER
                if (shm_.attached && shm_.image && shm_.width == w && shm_.height == h) {
                    if (const XExtLib* xext = xext_lib()) {
                        X11ErrorTrap trap(*x11_, display_.get());
                        const Bool ok = xext->shm_get_image(display_.get(), target_window_, shm_.image, x, y, AllPlanes);
                        if (trap.finish() == 0 && ok != 0) {
                            return build_frame_from_ximage(shm_.image, default_visual, ts_us);
                        }
                        // SHM read failed; fall back cleanly to XGetImage.
                        shm_.destroy();
                    }
                }
#endif

                X11ErrorTrap trap(*x11_, display_.get());
                XImage* image = x11_->get_image(display_.get(),
                                                target_window_,
                                                x,
                                                y,
                                                static_cast<unsigned int>(w),
                                                static_cast<unsigned int>(h),
                                                AllPlanes,
                                                ZPixmap);
                if (trap.finish() != 0 || !image) {
                    destroy_ximage(image);
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                PollResult res = build_frame_from_ximage(image, default_visual, ts_us);
                destroy_ximage(image);
                return res;
            }

            void reset_named_pixmap() noexcept {
                if (named_pixmap_ != None && display_ && x11_) {
                    X11ErrorTrap trap(*x11_, display_.get());
                    x11_->free_pixmap(display_.get(), named_pixmap_);
                    (void) trap.finish();
                }
                named_pixmap_ = None;
                pixmap_width_ = 0;
                pixmap_height_ = 0;
            }

            PollResult poll_window() {
                const bool damaged = consume_events();
                if (window_destroyed_) {
                    reset_named_pixmap();
                    return PollResult{
                        .status = PollStatus::Ended,
                        .frame = std::nullopt,
                        .message = "X11 target window destroyed",
                        .fell_back_to_cpu = false,
                    };
                }

                XWindowAttributes attrs{};
                {
                    X11ErrorTrap trap(*x11_, display_.get());
                    const Status ok = x11_->get_window_attributes(display_.get(), target_window_, &attrs);
                    const unsigned char err = trap.finish();
                    if (err == BadWindow || err == BadDrawable || ok == 0) {
                        reset_named_pixmap();
                        return PollResult{
                            .status = PollStatus::Ended,
                            .frame = std::nullopt,
                            .message = "X11 target window closed",
                            .fell_back_to_cpu = false,
                        };
                    }
                    if (err != 0) {
                        return PollResult{
                            .status = PollStatus::NoFrame,
                            .frame = std::nullopt,
                            .message = {},
                            .fell_back_to_cpu = false,
                        };
                    }
                }

                if (attrs.map_state != IsViewable || attrs.width <= 0 || attrs.height <= 0 ||
                    attrs.width > kMaxFrameDimension || attrs.height > kMaxFrameDimension) {
                    target_hidden_.store(true, std::memory_order_release);
                    reset_named_pixmap();
                    return PollResult{
                        .status = PollStatus::Paused,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                const bool was_hidden = target_hidden_.exchange(false, std::memory_order_acq_rel);
                const bool resized = (attrs.width != pixmap_width_ || attrs.height != pixmap_height_);
                const bool reacquire_pixmap = std::exchange(pixmap_invalidated_, false) || resized || was_hidden;

                if (has_captured_first_ && !reacquire_pixmap && !damaged) {
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                Drawable source_drawable = target_window_;
#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
                if (composite_supported_) {
                    if (reacquire_pixmap || named_pixmap_ == None) {
                        reset_named_pixmap();
                        if (const XCompositeLib* xcomp = xcomposite_lib()) {
                            X11ErrorTrap trap(*x11_, display_.get());
                            Pixmap pm = xcomp->name_window_pixmap(display_.get(), target_window_);
                            if (trap.finish() == 0 && pm != None) {
                                named_pixmap_ = pm;
                                pixmap_width_ = attrs.width;
                                pixmap_height_ = attrs.height;
                            }
                        }
                    }
                    if (named_pixmap_ != None)
                        source_drawable = named_pixmap_;
                }
#endif

                const int64_t ts_us = monotonic_now_us();
                XImage* image = nullptr;
                unsigned char err = 0;
                for (int attempt = 0; attempt < 2; ++attempt) {
                    X11ErrorTrap trap(*x11_, display_.get());
                    image = x11_->get_image(display_.get(),
                                            source_drawable,
                                            0,
                                            0,
                                            static_cast<unsigned int>(attrs.width),
                                            static_cast<unsigned int>(attrs.height),
                                            AllPlanes,
                                            ZPixmap);
                    err = trap.finish();
                    if (err == 0 && image)
                        break;

                    destroy_ximage(image);
                    image = nullptr;

                    // Window resize can invalidate the XComposite backing pixmap mid-capture
                    // (producing BadMatch or BadDrawable). Reset it and retry once with fresh geometry.
                    if (source_drawable == named_pixmap_ || err == BadMatch || err == BadDrawable ||
                        err == BadWindow) {
                        reset_named_pixmap();
                        pixmap_invalidated_ = true;
                    }
                    if (attempt == 1 || err == BadWindow)
                        break;

                    XWindowAttributes refreshed{};
                    {
                        X11ErrorTrap attr_trap(*x11_, display_.get());
                        const Status ok = x11_->get_window_attributes(display_.get(), target_window_, &refreshed);
                        const unsigned char aerr = attr_trap.finish();
                        if (aerr != 0 || ok == 0 || refreshed.map_state != IsViewable || refreshed.width <= 0 ||
                            refreshed.height <= 0 || refreshed.width > kMaxFrameDimension ||
                            refreshed.height > kMaxFrameDimension) {
                            break;
                        }
                    }
                    attrs = refreshed;
                    source_drawable = target_window_;
#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
                    if (composite_supported_) {
                        if (const XCompositeLib* xcomp = xcomposite_lib()) {
                            X11ErrorTrap pm_trap(*x11_, display_.get());
                            Pixmap pm = xcomp->name_window_pixmap(display_.get(), target_window_);
                            if (pm_trap.finish() == 0 && pm != None) {
                                named_pixmap_ = pm;
                                pixmap_width_ = attrs.width;
                                pixmap_height_ = attrs.height;
                                source_drawable = named_pixmap_;
                                pixmap_invalidated_ = false;
                            }
                        }
                    }
#endif
                }
                if (err != 0 || !image) {
                    destroy_ximage(image);
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                PollResult res = build_frame_from_ximage(image, attrs.visual, ts_us);
                destroy_ximage(image);
                return res;
            }

            PollResult build_frame_from_ximage(const XImage* image,
                                               const Visual* fallback_visual,
                                               int64_t capture_ts_us) {
                if (!image || image->width <= 0 || image->height <= 0 || image->width > kMaxFrameDimension ||
                    image->height > kMaxFrameDimension) {
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                const uint64_t bytes_u64 =
                    static_cast<uint64_t>(image->width) * static_cast<uint64_t>(image->height) * 4u;
                if (bytes_u64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                auto buffer = pool_.acquire(static_cast<size_t>(bytes_u64));
                int stride = 0;
                if (!convert_ximage_to_bgra(image, fallback_visual, *buffer, stride)) {
                    return PollResult{
                        .status = PollStatus::NoFrame,
                        .frame = std::nullopt,
                        .message = {},
                        .fell_back_to_cpu = false,
                    };
                }

                has_captured_first_ = true;
                CapturedFrame frame{};
                frame.surface = CpuBgraSurface{
                    .data = buffer->data(),
                    .stride = stride,
                    .width = image->width,
                    .height = image->height,
                };
                frame.timing = FrameTiming{
                    .capture_ts_us = capture_ts_us,
                    .arrival_ts_us = monotonic_now_us(),
                    .repeated = false,
                };
                frame.color_space = ColorSpace::Srgb;
                frame.sequence = ++sequence_;
                frame.keep_alive = std::move(buffer);

                return PollResult{
                    .status = PollStatus::Frame,
                    .frame = std::move(frame),
                    .message = {},
                    .fell_back_to_cpu = false,
                };
            }

            const X11Lib* x11_ = nullptr;
            ScopedDisplay display_{nullptr};
            CaptureConfig config_{};
            int screen_index_ = 0;
            ::Window target_window_ = None;
            Rect capture_bounds_{};

#if DCAPTURE_HAVE_XSHM_HEADER
            bool shm_supported_ = false;
            ShmImageState shm_;
#endif

#if DCAPTURE_HAVE_XDAMAGE_HEADER
            bool damage_supported_ = false;
            int damage_event_base_ = 0;
            Damage damage_ = None;
#endif

#if DCAPTURE_HAVE_XCOMPOSITE_HEADER
            bool composite_supported_ = false;
            bool redirected_window_ = false;
#endif
            Pixmap named_pixmap_ = None;
            int pixmap_width_ = 0;
            int pixmap_height_ = 0;

            bool has_captured_first_ = false;
            bool window_destroyed_ = false;
            bool pixmap_invalidated_ = false;
            uint64_t sequence_ = 0;
            std::atomic<bool> target_hidden_{false};
            X11BufferPool pool_;
        };

    } // namespace

    bool x11_runtime_available() noexcept { return x11_lib() != nullptr; }

    bool x11_display_available() noexcept {
        const X11Lib* x11 = x11_lib();
        if (!x11)
            return false;
        ScopedDisplay dpy(x11);
        return static_cast<bool>(dpy);
    }

    std::unique_ptr<CaptureBackend> make_x11_backend() { return std::make_unique<X11CaptureBackend>(); }

    std::vector<SourceInfo> x11_enumerate_sources(SourceKind kind) {
        std::vector<SourceInfo> sources;
        const X11Lib* x11 = x11_lib();
        if (!x11)
            return sources;

        ScopedDisplay dpy(x11);
        if (!dpy)
            return sources;

        switch (kind) {
            case SourceKind::Screen: {
                const auto screens = query_x11_screens(*x11, dpy.get());
                sources.reserve(screens.size());
                for (const auto& s : screens) {
                    sources.push_back(SourceInfo{
                        .id = s.id,
                        .kind = SourceKind::Screen,
                        .title = s.title,
                        .process_id = 0,
                        .width = s.bounds.width,
                        .height = s.bounds.height,
                        .primary = s.primary,
                    });
                }
                return sources;
            }
            case SourceKind::Window: {
                const int default_screen = x11->default_screen(dpy.get());
                const ::Window root = x11->root_window(dpy.get(), default_screen);
                const auto windows = query_client_windows(*x11, dpy.get(), root);
                sources.reserve(windows.size());
                for (::Window win : windows) {
                    XWindowAttributes attrs{};
                    X11ErrorTrap trap(*x11, dpy.get());
                    const Status ok = x11->get_window_attributes(dpy.get(), win, &attrs);
                    if (trap.finish() != 0 || ok == 0)
                        continue;
                    if (attrs.c_class != InputOutput || attrs.override_redirect != False || attrs.width <= 1 ||
                        attrs.height <= 1) {
                        continue;
                    }
                    std::string title = query_window_title(*x11, dpy.get(), win);
                    if (title.empty())
                        continue;

                    pid_t pid = xres_client_pid(*x11, dpy.get(), win);
                    if (pid == 0)
                        pid = net_wm_pid(*x11, dpy.get(), win);
                    const uint32_t resolved_pid = is_valid_user_process(pid) ? static_cast<uint32_t>(pid) : 0u;

                    sources.push_back(SourceInfo{
                        .id = static_cast<int64_t>(win),
                        .kind = SourceKind::Window,
                        .title = std::move(title),
                        .process_id = resolved_pid,
                        .width = attrs.width,
                        .height = attrs.height,
                        .primary = false,
                    });
                }
                return sources;
            }
            case SourceKind::Portal:
                return sources;
        }
        return sources;
    }

    std::optional<uint32_t> x11_window_process(int64_t window_id) {
        if (window_id <= 0)
            return std::nullopt;
        const X11Lib* x11 = x11_lib();
        if (!x11)
            return std::nullopt;

        ScopedDisplay dpy(x11);
        if (!dpy)
            return std::nullopt;

        const auto window = static_cast<::Window>(window_id);
        pid_t pid = xres_client_pid(*x11, dpy.get(), window);
        if (pid == 0)
            pid = net_wm_pid(*x11, dpy.get(), window);
        if (!is_valid_user_process(pid))
            return std::nullopt;
        return static_cast<uint32_t>(pid);
    }

    std::expected<DesktopThumbnail, std::string>
    x11_capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size) {
        if (kind == SourceKind::Portal)
            return std::unexpected("Portal sources do not support direct thumbnail capture");

        CaptureConfig config{};
        config.kind = kind;
        config.source_id = source_id;
        config.allow_gpu_output = false;

        auto backend = make_x11_backend();
        auto started = backend->start(config);
        if (!started)
            return std::unexpected(started.error());

        PollResult res = backend->poll();
        backend->stop();

        if (res.status != PollStatus::Frame || !res.frame.has_value()) {
            return std::unexpected(res.message.empty() ? "failed to capture X11 thumbnail" : res.message);
        }

        const auto* cpu = std::get_if<CpuBgraSurface>(&res.frame->surface);
        if (!cpu || !cpu->data || cpu->width <= 0 || cpu->height <= 0 || cpu->stride <= 0) {
            return std::unexpected("unexpected non-CPU X11 thumbnail surface");
        }

        const size_t bytes = static_cast<size_t>(cpu->stride) * static_cast<size_t>(cpu->height);
        std::vector<uint8_t> raw(cpu->data, cpu->data + bytes);
        return scale_bgra_thumbnail(raw, cpu->width, cpu->height, cpu->stride, max_size);
    }

} // namespace dcapture::linux_detail

#else

namespace dcapture::linux_detail {

    namespace {
        class X11StubBackend final : public CaptureBackend {
        public:
            [[nodiscard]] std::string_view name() const noexcept override { return "x11"; }
            [[nodiscard]] bool is_gpu() const noexcept override { return false; }
            [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig& /*config*/) override {
                return std::unexpected("dcapture was built without X11 headers");
            }
            void stop() noexcept override {}
            [[nodiscard]] PollResult poll() override {
                return PollResult{
                    .status = PollStatus::Failed,
                    .frame = std::nullopt,
                    .message = "dcapture was built without X11 headers",
                    .fell_back_to_cpu = false,
                };
            }
        };
    } // namespace

    bool x11_runtime_available() noexcept { return false; }
    bool x11_display_available() noexcept { return false; }
    std::unique_ptr<CaptureBackend> make_x11_backend() { return std::make_unique<X11StubBackend>(); }
    std::vector<SourceInfo> x11_enumerate_sources(SourceKind /*kind*/) { return {}; }
    std::optional<uint32_t> x11_window_process(int64_t /*window_id*/) { return std::nullopt; }
    std::expected<DesktopThumbnail, std::string>
    x11_capture_thumbnail(SourceKind /*kind*/, int64_t /*source_id*/, FrameSize /*max_size*/) {
        return std::unexpected("dcapture was built without X11 headers");
    }

} // namespace dcapture::linux_detail

#endif
