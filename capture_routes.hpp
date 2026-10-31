#pragma once

#include "media/video/screen/capture.hpp"

#include <cstdint>

namespace driscord::media::detail {
    enum class CaptureRoute
    {
        Textures,
        Cpu
    };

    enum class PreviewMode
    {
        Disabled,
        Remote,
        Bounded,
        FullResolution,
        BoundedAndRemote,
        FullResolutionAndRemote,
    };

    enum class PreviewRoute
    {
        Gpu,
        Cpu
    };

    CaptureRoute choose_capture_route(bool device_available,
                                      bool wgc_supported,
                                      DesktopCaptureKind kind,
                                      WindowCaptureMethod window_method);
    PreviewRoute choose_preview_route(PreviewMode mode, int64_t capture_adapter, int64_t render_adapter);
} // namespace driscord::media::detail
