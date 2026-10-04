#include "media/video/screen/window_visibility.hpp"

// Platform headers stay in this file: Xlib's macros (None, Status, Bool)
// would leak into every WebRTC header included after them.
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
    // Null without an X server to talk to.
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
        // i3 and most other window managers unmap what is on a workspace
        // that is not shown, as they do a minimized window.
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
        // A window on another virtual desktop is cloaked.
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
