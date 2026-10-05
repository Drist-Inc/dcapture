#include "media/video/screen/window_visibility.hpp"

#if defined(WEBRTC_USE_X11)
#include "modules/desktop_capture/linux/x11/shared_x_display.h"
#include "modules/desktop_capture/linux/x11/x_error_trap.h"

#include <X11/Xlib.h>
#elif defined(WEBRTC_WIN)
#include <windows.h>

#include <dwmapi.h>
#endif

namespace driscord::media::detail {

#if defined(WEBRTC_USE_X11)

struct WindowVisibility::Impl {
    webrtc::scoped_refptr<webrtc::SharedXDisplay> display
        = webrtc::SharedXDisplay::CreateDefault();

    bool hidden(int64_t window_id)
    {
        if (!display) {
            return false;
        }
        XWindowAttributes attributes { };
        webrtc::XErrorTrap error_trap(display->display());
        const Status found = XGetWindowAttributes(display->display(),
            static_cast<::Window>(window_id), &attributes);
        return error_trap.GetLastErrorAndDisable() == 0 && found != 0
            && attributes.map_state != IsViewable;
    }
};

#elif defined(WEBRTC_WIN)

struct WindowVisibility::Impl {
    bool hidden(int64_t window_id)
    {
        const auto window = reinterpret_cast<HWND>(static_cast<intptr_t>(window_id));
        if (!IsWindow(window)) {
            return false;
        }
        if (IsIconic(window) || !IsWindowVisible(window)) {
            return true;
        }
        DWORD cloaked = 0;
        return SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked,
                   sizeof(cloaked)))
            && cloaked != 0;
    }
};

#else

struct WindowVisibility::Impl {
    bool hidden(int64_t) { return false; }
};

#endif

WindowVisibility::WindowVisibility()
    : impl_(std::make_unique<Impl>())
{
}

WindowVisibility::~WindowVisibility() = default;

bool WindowVisibility::hidden(int64_t window_id)
{
    return impl_->hidden(window_id);
}

}
