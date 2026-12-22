#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <vector>

namespace dcapture::windows {

struct SubwindowRect {
  HWND hwnd = nullptr;
  RECT rect{};
};

// Enumerates visible owned/popup windows from the same PID above
// `target_window` in Z-order whose bounds intersect `target_window`. Returned
// in bottom-to-top paint order.
[[nodiscard]] std::vector<SubwindowRect>
enumerate_visible_subwindows(HWND target_window);

[[nodiscard]] bool has_visible_subwindows(HWND target_window) noexcept;

// Composites visible owned/popup windows onto a top-down BGRA buffer
// representing `target_rect`. Returns true if at least one subwindow was
// composited.
bool compose_subwindows_bgra(HWND target_window, const RECT &target_rect,
                             uint8_t *bgra_data, int width, int height,
                             int stride);

} // namespace dcapture::windows
