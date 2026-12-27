#include "../src/backends/linux/x11_backend.hpp"
#include "test_check.hpp"

#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include <string_view>

// Fail one entire poll, including shared memory and both direct read attempts.
static int failed_reads = 0;
extern "C" void* __real_dlsym(void*, const char*);
extern "C" void* __wrap_dlsym(void* handle, const char* symbol) {
    void* fn = __real_dlsym(handle, symbol);
    if (fn && std::string_view(symbol) == "XShmGetImage") {
        static auto read = reinterpret_cast<decltype(&XShmGetImage)>(fn);
        return reinterpret_cast<void*>(+[](Display* d, Drawable w, XImage* image, int x, int y, unsigned long mask) {
            return failed_reads ? False : read(d, w, image, x, y, mask);
        });
    }
    if (fn && std::string_view(symbol) == "XGetImage") {
        return reinterpret_cast<void*>(+[](Display* d, Drawable w, int x, int y, unsigned width, unsigned height,
                                           unsigned long mask, int format) -> XImage* {
            if (failed_reads) {
                --failed_reads;
                return nullptr;
            }
            return XGetImage(d, w, x, y, width, height, mask, format);
        });
    }
    return fn;
}

int main() {
    using namespace dcapture;
    XInitThreads();
    Display* display = XOpenDisplay(nullptr);
    DCAPTURE_CHECK(display);
    const auto window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0, 320, 240, 0, 0, 0x123456);
    XMapWindow(display, window);
    XSync(display, False);

    CaptureConfig config;
    config.kind = SourceKind::Window;
    config.source_id = static_cast<int64_t>(window);
    auto backend = linux_detail::make_x11_backend();
    DCAPTURE_CHECK(backend->start(config));
    auto first = backend->poll();
    DCAPTURE_CHECK(first.frame);
    const auto original = std::get<CpuBgraSurface>(first.frame->surface);
    DCAPTURE_CHECK(original.width == 320 && original.height == 240 && original.data[0] == 0x56);
    // Without XComposite, damage tracking still suppresses unchanged frames.
    DCAPTURE_CHECK(backend->poll().status == PollStatus::NoFrame);

    XSetWindowBackground(display, window, 0x112233);
    XClearWindow(display, window);
    XSync(display, False);
    DCAPTURE_CHECK(backend->poll().frame);
    // No new damage arrives after this update misses its publication deadline.
    for (int i = 0; i < 2; ++i) {
        backend->on_frame_rate_limited();
        auto retry = backend->poll();
        DCAPTURE_CHECK(retry.frame && std::get<CpuBgraSurface>(retry.frame->surface).data[0] == 0x33);
    }
    DCAPTURE_CHECK(backend->poll().status == PollStatus::NoFrame);

    XSetWindowBackground(display, window, 0x654321);
    XResizeWindow(display, window, 160, 120);
    XClearWindow(display, window);
    XSync(display, False);
    auto resized = backend->poll();
    DCAPTURE_CHECK(resized.frame);
    const auto current = std::get<CpuBgraSurface>(resized.frame->surface);
    DCAPTURE_CHECK(current.width == 160 && current.height == 120 && current.data[0] == 0x21);
    auto thumb = linux_detail::x11_capture_thumbnail(config.kind, config.source_id, {80, 60});
    DCAPTURE_CHECK(thumb && thumb->width == 80 && thumb->height == 60 && thumb->bgra[0] == 0x21);

    XSetWindowBackground(display, window, 0xabcdef);
    XClearWindow(display, window);
    XSync(display, False);
    failed_reads = 2;
    DCAPTURE_CHECK(backend->poll().status == PollStatus::NoFrame && failed_reads == 0);
    auto recovered = backend->poll();
    DCAPTURE_CHECK(recovered.frame && std::get<CpuBgraSurface>(recovered.frame->surface).data[0] == 0xef);
    DCAPTURE_CHECK(backend->poll().status == PollStatus::NoFrame);

    XDestroyWindow(display, window);
    XSync(display, False);
    DCAPTURE_CHECK(backend->poll().status == PollStatus::Ended);
    backend.reset();
    XCloseDisplay(display);
    DCAPTURE_CHECK(original.data[0] == 0x56 && current.data[0] == 0x21);
}
