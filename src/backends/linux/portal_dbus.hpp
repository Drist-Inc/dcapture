#pragma once

#include "dcapture/types.hpp"
#include "explicit_sync.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>

namespace dcapture::linux_detail {

    struct PortalStartOptions {
        SourceKind kind = SourceKind::Portal;
        bool embed_cursor = true;
        std::string restore_token;
        std::chrono::milliseconds method_timeout{10000};
        std::chrono::milliseconds picker_timeout{120000};
        const std::atomic<bool>* cancel_flag = nullptr;
    };

    struct PortalStartError {
        std::string message;
        bool cancelled = false;
    };

    struct PortalStreamInfo {
        uint32_t node_id = 0;
        int width = 0;
        int height = 0;
        uint32_t source_type = 0;
        std::string stream_id;
        std::string restore_token;
        UniqueFd pipewire_fd;
    };

    // Checks whether libdbus-1.so.3 can be loaded and org.freedesktop.portal.Desktop is owned or
    // activatable on the session bus without blocking indefinitely.
    [[nodiscard]] bool portal_service_available() noexcept;

    // XDG Desktop Portal ScreenCast session client loaded dynamically via libdbus-1.so.3.
    class PortalScreenCastSession final {
    public:
        PortalScreenCastSession();
        ~PortalScreenCastSession() noexcept;

        PortalScreenCastSession(const PortalScreenCastSession&) = delete;
        PortalScreenCastSession& operator=(const PortalScreenCastSession&) = delete;

        [[nodiscard]] std::expected<PortalStreamInfo, PortalStartError> start(const PortalStartOptions& options);

        // Non-blocking check for Session.Closed signal from the portal.
        [[nodiscard]] bool poll_session_closed() noexcept;

        void close() noexcept;

        [[nodiscard]] std::string restore_token() const;
        [[nodiscard]] bool is_open() const noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

} // namespace dcapture::linux_detail
