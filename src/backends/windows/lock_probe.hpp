#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "dcapture/types.hpp"

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dcapture::windows {

[[nodiscard]] bool is_secure_desktop_active() noexcept;
[[nodiscard]] bool is_window_hidden_or_cloaked(int64_t hwnd) noexcept;

namespace detail {

struct MonitorMatch {
  HMONITOR handle = nullptr;
  RECT rect{};
  bool primary = false;
  std::string device_name;
  std::string friendly_name;
};

// Temporarily switches the calling thread to Per-Monitor DPI awareness so
// GetWindowRect, DWMWA_EXTENDED_FRAME_BOUNDS, GetMonitorInfoW, and
// GetCursorInfo share a consistent physical-pixel coordinate space, then
// restores the previous context.
class ScopedPerMonitorDpiContext final {
public:
  ScopedPerMonitorDpiContext() noexcept;
  ~ScopedPerMonitorDpiContext();

  ScopedPerMonitorDpiContext(const ScopedPerMonitorDpiContext &) = delete;
  ScopedPerMonitorDpiContext &
  operator=(const ScopedPerMonitorDpiContext &) = delete;

private:
  void *previous_ = nullptr;
  void *restore_fn_ = nullptr;
};

void ensure_com_mta() noexcept;
[[nodiscard]] std::vector<MonitorMatch> enumerate_monitors();
[[nodiscard]] std::optional<MonitorMatch> resolve_monitor(int64_t source_id);
[[nodiscard]] std::string wide_to_utf8(std::wstring_view text);
[[nodiscard]] std::string describe_hr(const char *operation, HRESULT hr);
[[nodiscard]] int64_t qpc_now_us() noexcept;
[[nodiscard]] int64_t qpc_ticks_to_us(int64_t ticks) noexcept;
[[nodiscard]] int64_t qpc_100ns_to_us(int64_t duration_100ns) noexcept;

[[nodiscard]] FrameSize compute_bounded_size(int width, int height,
                                             FrameSize max_size) noexcept;
[[nodiscard]] bool resample_bgra(const uint8_t *src_data, int src_w, int src_h,
                                 int src_stride, uint8_t *dst_data, int dst_w,
                                 int dst_h, int dst_stride) noexcept;

} // namespace detail

} // namespace dcapture::windows
