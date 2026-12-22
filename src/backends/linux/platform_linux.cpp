#include "dcapture/platform/linux.hpp"

#include "pipewire_backend.hpp"
#include "portal_dbus.hpp"
#include "x11_backend.hpp"

namespace dcapture::linux_platform {

    bool portal_available() noexcept {
        return linux_detail::pipewire_runtime_available() && linux_detail::portal_service_available();
    }

    bool pipewire_runtime_available() noexcept { return linux_detail::pipewire_runtime_available(); }

    bool x11_runtime_available() noexcept { return linux_detail::x11_runtime_available(); }

    std::vector<DrmModifierList> query_drm_modifiers(uint64_t drm_device_id) {
        return linux_detail::query_drm_modifiers(drm_device_id);
    }

    std::expected<std::unique_ptr<CaptureBackend>, std::string> create_backend(const CaptureConfig& config) {
        switch (config.kind) {
            case SourceKind::Portal:
                if (!linux_detail::pipewire_runtime_available())
                    return std::unexpected("PipeWire runtime (libpipewire-0.3.so.0) is unavailable");
                if (!linux_detail::portal_service_available())
                    return std::unexpected("XDG Desktop Portal ScreenCast service is unavailable");
                return linux_detail::make_pipewire_backend();

            case SourceKind::Screen:
            case SourceKind::Window:
                if (config.linux_opts.allow_x11_fallback && linux_detail::x11_display_available()) {
                    return linux_detail::make_x11_backend();
                }
                if (config.source_id == 0 && portal_available()) {
                    return linux_detail::make_pipewire_backend();
                }
                if (!linux_detail::x11_runtime_available())
                    return std::unexpected("X11 runtime (libX11.so.6) is unavailable");
                return std::unexpected("X11 display is unavailable and Portal capture was not requested");
        }

        log_message(LogLevel::Error,
                    "Linux capture backend: invalid source kind " + std::to_string(static_cast<int>(config.kind)));
        return std::unexpected("invalid capture source kind");
    }

    std::vector<SourceInfo> enumerate_sources(SourceKind kind) {
        switch (kind) {
            case SourceKind::Screen:
            case SourceKind::Window:
                return linux_detail::x11_enumerate_sources(kind);
            case SourceKind::Portal: {
                std::vector<SourceInfo> list;
                if (portal_available()) {
                    list.push_back(SourceInfo{
                        .id = 0,
                        .kind = SourceKind::Portal,
                        .title = "ScreenCast Portal",
                        .process_id = 0,
                        .width = 0,
                        .height = 0,
                        .primary = true,
                    });
                }
                return list;
            }
        }
        log_message(LogLevel::Error,
                    "Linux enumerate_sources: invalid source kind " + std::to_string(static_cast<int>(kind)));
        return {};
    }

    std::optional<uint32_t> window_process(int64_t window_id) { return linux_detail::x11_window_process(window_id); }

    std::expected<DesktopThumbnail, std::string>
    capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size) {
        switch (kind) {
            case SourceKind::Screen:
            case SourceKind::Window:
                return linux_detail::x11_capture_thumbnail(kind, source_id, max_size);
            case SourceKind::Portal:
                return std::unexpected("XDG Desktop Portal sources do not support direct thumbnails");
        }
        log_message(LogLevel::Error,
                    "Linux capture_thumbnail: invalid source kind " + std::to_string(static_cast<int>(kind)));
        return std::unexpected("invalid capture source kind");
    }

} // namespace dcapture::linux_platform
