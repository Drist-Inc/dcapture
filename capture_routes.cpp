#include "media/video/screen/capture_routes.hpp"

#include "utils/log.hpp"

namespace driscord::media::detail {
    CaptureRoute choose_capture_route(bool device_available,
                                      bool wgc_supported,
                                      DesktopCaptureKind kind,
                                      WindowCaptureMethod window_method) {
        if (!device_available || !wgc_supported)
            return CaptureRoute::Cpu;

        switch (kind) {
            case DesktopCaptureKind::Screen:
                return CaptureRoute::Textures;
            case DesktopCaptureKind::Window:
                return window_method == WindowCaptureMethod::Wgc ? CaptureRoute::Textures : CaptureRoute::Cpu;
            case DesktopCaptureKind::Portal:
                return CaptureRoute::Cpu;
        }

        LOG_ERROR() << "choose_capture_route: no kind " << static_cast<int>(kind);
        return CaptureRoute::Cpu;
    }

    PreviewRoute choose_preview_route(PreviewMode mode, int64_t capture_adapter, int64_t render_adapter) {
        if (capture_adapter == 0 || capture_adapter != render_adapter)
            return PreviewRoute::Cpu;

        switch (mode) {
            case PreviewMode::Bounded:
            case PreviewMode::FullResolution:
                return PreviewRoute::Gpu;
            case PreviewMode::Disabled:
            case PreviewMode::Remote:
            case PreviewMode::BoundedAndRemote:
            case PreviewMode::FullResolutionAndRemote:
                return PreviewRoute::Cpu;
        }

        LOG_ERROR() << "choose_preview_route: no mode " << static_cast<int>(mode);
        return PreviewRoute::Cpu;
    }
} // namespace driscord::media::detail
