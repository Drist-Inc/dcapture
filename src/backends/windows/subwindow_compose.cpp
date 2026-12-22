#include "backends/windows/subwindow_compose.hpp"

#include "backends/windows/lock_probe.hpp"
#include "dcapture/types.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace dcapture::windows {

namespace {

constexpr size_t kMaxSubwindows = 32;
constexpr int kMaxOwnerChainDepth = 8;

struct WindowDcGuard final {
  WindowDcGuard(HWND wnd, HDC value) noexcept : window(wnd), dc(value) {}

  ~WindowDcGuard() {
    if (dc) {
      ReleaseDC(window, dc);
    }
  }

  WindowDcGuard(const WindowDcGuard &) = delete;
  WindowDcGuard &operator=(const WindowDcGuard &) = delete;

  HWND window = nullptr;
  HDC dc = nullptr;
};

struct MemDcGuard final {
  explicit MemDcGuard(HDC value) noexcept : dc(value) {}

  ~MemDcGuard() {
    if (dc) {
      DeleteDC(dc);
    }
  }

  MemDcGuard(const MemDcGuard &) = delete;
  MemDcGuard &operator=(const MemDcGuard &) = delete;

  HDC dc = nullptr;
};

struct GdiObjectGuard final {
  explicit GdiObjectGuard(HGDIOBJ value) noexcept : object(value) {}

  ~GdiObjectGuard() {
    if (object) {
      DeleteObject(object);
    }
  }

  GdiObjectGuard(const GdiObjectGuard &) = delete;
  GdiObjectGuard &operator=(const GdiObjectGuard &) = delete;

  HGDIOBJ object = nullptr;
};

struct SelectObjectGuard final {
  SelectObjectGuard(HDC target_dc, HGDIOBJ new_object) noexcept
      : dc(target_dc),
        previous(target_dc && new_object ? SelectObject(target_dc, new_object)
                                         : nullptr) {}

  ~SelectObjectGuard() {
    if (dc && previous && previous != HGDI_ERROR) {
      SelectObject(dc, previous);
    }
  }

  [[nodiscard]] bool ok() const noexcept {
    return previous != nullptr && previous != HGDI_ERROR;
  }

  SelectObjectGuard(const SelectObjectGuard &) = delete;
  SelectObjectGuard &operator=(const SelectObjectGuard &) = delete;

  HDC dc = nullptr;
  HGDIOBJ previous = nullptr;
};

struct LayeredInfo {
  bool has_alpha = false;
  bool has_color_key = false;
  uint8_t alpha = 255;
  uint8_t key_b = 0;
  uint8_t key_g = 0;
  uint8_t key_r = 0;
};

LayeredInfo query_layered_info(HWND window) noexcept {
  LayeredInfo info{};
  const LONG_PTR ex_style = GetWindowLongPtrW(window, GWL_EXSTYLE);
  if ((ex_style & WS_EX_LAYERED) == 0) {
    return info;
  }
  COLORREF key = 0;
  BYTE alpha = 255;
  DWORD flags = 0;
  if (!GetLayeredWindowAttributes(window, &key, &alpha, &flags)) {
    return info;
  }
  if ((flags & LWA_ALPHA) != 0) {
    info.has_alpha = true;
    info.alpha = alpha;
  }
  if ((flags & LWA_COLORKEY) != 0) {
    info.has_color_key = true;
    info.key_r = GetRValue(key);
    info.key_g = GetGValue(key);
    info.key_b = GetBValue(key);
  }
  return info;
}

bool get_window_bounds(HWND window, RECT &out_rect) noexcept {
  if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS,
                                      &out_rect, sizeof(out_rect))) &&
      out_rect.right > out_rect.left && out_rect.bottom > out_rect.top) {
    return true;
  }
  if (GetWindowRect(window, &out_rect) && out_rect.right > out_rect.left &&
      out_rect.bottom > out_rect.top) {
    return true;
  }
  return false;
}

bool is_owned_by_target(HWND candidate, HWND target) noexcept {
  HWND current = candidate;
  for (int depth = 0; depth < kMaxOwnerChainDepth; ++depth) {
    const HWND owner = GetWindow(current, GW_OWNER);
    if (!owner) {
      return false;
    }
    if (owner == target) {
      return true;
    }
    current = owner;
  }
  return false;
}

bool rect_dimensions_valid(const RECT &rect) noexcept {
  const int64_t w =
      static_cast<int64_t>(rect.right) - static_cast<int64_t>(rect.left);
  const int64_t h =
      static_cast<int64_t>(rect.bottom) - static_cast<int64_t>(rect.top);
  return w > 0 && h > 0 && w <= kMaxFrameDimension && h <= kMaxFrameDimension;
}

struct EnumContext {
  HWND target_window = nullptr;
  DWORD target_pid = 0;
  RECT target_rect{};
  std::vector<SubwindowRect> *results = nullptr;
  bool probe_only = false;
  bool found_any = false;
};

BOOL CALLBACK enum_subwindows_proc(HWND hwnd, LPARAM param) noexcept {
  auto &ctx = *reinterpret_cast<EnumContext *>(param);

  // EnumWindows walks top-to-bottom in Z-order. Everything after target_window
  // is behind it.
  if (hwnd == ctx.target_window) {
    return FALSE;
  }
  if (ctx.results && ctx.results->size() >= kMaxSubwindows) {
    return FALSE;
  }

  DWORD pid = 0;
  if (GetWindowThreadProcessId(hwnd, &pid) == 0 || pid != ctx.target_pid) {
    return TRUE;
  }

  if (is_window_hidden_or_cloaked(
          static_cast<int64_t>(reinterpret_cast<intptr_t>(hwnd)))) {
    return TRUE;
  }

  const LayeredInfo layered = query_layered_info(hwnd);
  if (layered.has_alpha && layered.alpha == 0) {
    return TRUE;
  }

  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const bool is_popup = (style & WS_POPUP) != 0;
  if (!is_popup && !is_owned_by_target(hwnd, ctx.target_window)) {
    return TRUE;
  }

  RECT cand_rect{};
  if (!get_window_bounds(hwnd, cand_rect) ||
      !rect_dimensions_valid(cand_rect)) {
    return TRUE;
  }

  RECT intersection{};
  if (!IntersectRect(&intersection, &ctx.target_rect, &cand_rect)) {
    return TRUE;
  }

  ctx.found_any = true;
  if (ctx.probe_only) {
    return FALSE;
  }

  if (ctx.results) {
    ctx.results->push_back(SubwindowRect{hwnd, cand_rect});
  }
  return TRUE;
}

} // namespace

std::vector<SubwindowRect> enumerate_visible_subwindows(HWND target_window) {
  const detail::ScopedPerMonitorDpiContext dpi_guard;

  std::vector<SubwindowRect> result;
  if (!target_window || !IsWindow(target_window)) {
    return result;
  }

  DWORD target_pid = 0;
  if (GetWindowThreadProcessId(target_window, &target_pid) == 0 ||
      target_pid == 0) {
    return result;
  }

  RECT target_rect{};
  if (!get_window_bounds(target_window, target_rect) ||
      !rect_dimensions_valid(target_rect)) {
    return result;
  }

  EnumContext ctx{};
  ctx.target_window = target_window;
  ctx.target_pid = target_pid;
  ctx.target_rect = target_rect;
  ctx.results = &result;
  ctx.probe_only = false;

  EnumWindows(&enum_subwindows_proc, reinterpret_cast<LPARAM>(&ctx));

  // Reverse from top-to-bottom Z-order to bottom-to-top painter's order.
  std::reverse(result.begin(), result.end());
  return result;
}

bool has_visible_subwindows(HWND target_window) noexcept {
  const detail::ScopedPerMonitorDpiContext dpi_guard;

  if (!target_window || !IsWindow(target_window)) {
    return false;
  }

  DWORD target_pid = 0;
  if (GetWindowThreadProcessId(target_window, &target_pid) == 0 ||
      target_pid == 0) {
    return false;
  }

  RECT target_rect{};
  if (!get_window_bounds(target_window, target_rect) ||
      !rect_dimensions_valid(target_rect)) {
    return false;
  }

  EnumContext ctx{};
  ctx.target_window = target_window;
  ctx.target_pid = target_pid;
  ctx.target_rect = target_rect;
  ctx.results = nullptr;
  ctx.probe_only = true;

  EnumWindows(&enum_subwindows_proc, reinterpret_cast<LPARAM>(&ctx));
  return ctx.found_any;
}

bool compose_subwindows_bgra(HWND target_window, const RECT &target_rect,
                             uint8_t *bgra_data, int width, int height,
                             int stride) {
  const detail::ScopedPerMonitorDpiContext dpi_guard;

  if (!bgra_data || width <= 0 || height <= 0 || width > kMaxFrameDimension ||
      height > kMaxFrameDimension) {
    return false;
  }
  if (!checked_bgra_bytes(width, height, stride).has_value()) {
    return false;
  }
  if (!rect_dimensions_valid(target_rect)) {
    return false;
  }

  const auto subwindows = enumerate_visible_subwindows(target_window);
  if (subwindows.empty()) {
    return false;
  }

  const WindowDcGuard screen_dc(nullptr, GetDC(nullptr));
  if (!screen_dc.dc) {
    return false;
  }
  const MemDcGuard mem_dc(CreateCompatibleDC(screen_dc.dc));
  if (!mem_dc.dc) {
    return false;
  }

  bool composed_any = false;
  const size_t dst_stride = static_cast<size_t>(stride);

  for (const auto &sub : subwindows) {
    if (!IsWindow(sub.hwnd)) {
      continue;
    }

    // Under Per-Monitor DPI awareness, both GetWindowRect and
    // DWMWA_EXTENDED_FRAME_BOUNDS are in physical pixels. PrintWindow renders
    // relative to GetWindowRect.
    RECT win_rect{};
    if (!GetWindowRect(sub.hwnd, &win_rect) ||
        !rect_dimensions_valid(win_rect)) {
      continue;
    }
    const int win_w = static_cast<int>(win_rect.right - win_rect.left);
    const int win_h = static_cast<int>(win_rect.bottom - win_rect.top);
    if (!checked_bgra_bytes(win_w, win_h, win_w * 4).has_value()) {
      continue;
    }

    // Compute clipped copy region in destination buffer coordinates using int64
    // to avoid overflow.
    const int64_t rel_left = static_cast<int64_t>(sub.rect.left) -
                             static_cast<int64_t>(target_rect.left);
    const int64_t rel_top = static_cast<int64_t>(sub.rect.top) -
                            static_cast<int64_t>(target_rect.top);
    const int64_t rel_right = static_cast<int64_t>(sub.rect.right) -
                              static_cast<int64_t>(target_rect.left);
    const int64_t rel_bottom = static_cast<int64_t>(sub.rect.bottom) -
                               static_cast<int64_t>(target_rect.top);

    const int64_t dst_x0 = std::max<int64_t>(0, rel_left);
    const int64_t dst_y0 = std::max<int64_t>(0, rel_top);
    const int64_t dst_x1 = std::min<int64_t>(width, rel_right);
    const int64_t dst_y1 = std::min<int64_t>(height, rel_bottom);
    if (dst_x0 >= dst_x1 || dst_y0 >= dst_y1) {
      continue;
    }

    // Source offset within the PrintWindow DIB (origin at win_rect.left,
    // win_rect.top).
    const int64_t src_x0 = (static_cast<int64_t>(target_rect.left) + dst_x0) -
                           static_cast<int64_t>(win_rect.left);
    const int64_t src_y0 = (static_cast<int64_t>(target_rect.top) + dst_y0) -
                           static_cast<int64_t>(win_rect.top);
    const int64_t copy_w = dst_x1 - dst_x0;
    const int64_t copy_h = dst_y1 - dst_y0;
    if (src_x0 < 0 || src_y0 < 0 || src_x0 + copy_w > win_w ||
        src_y0 + copy_h > win_h) {
      continue;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = win_w;
    bmi.bmiHeader.biHeight = -win_h; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *dib_bits = nullptr;
    const GdiObjectGuard bitmap(CreateDIBSection(
        mem_dc.dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0));
    if (!bitmap.object || !dib_bits) {
      continue;
    }

    const SelectObjectGuard selected(mem_dc.dc, bitmap.object);
    if (!selected.ok()) {
      continue;
    }

    const size_t src_stride = static_cast<size_t>(win_w) * 4u;
    std::memset(dib_bits, 0, src_stride * static_cast<size_t>(win_h));

    bool used_print_window = true;
    BOOL captured = PrintWindow(sub.hwnd, mem_dc.dc, PW_RENDERFULLCONTENT);
    if (!captured) {
      captured = PrintWindow(sub.hwnd, mem_dc.dc, 0);
    }
    if (!captured) {
      used_print_window = false;
      captured = BitBlt(mem_dc.dc, 0, 0, win_w, win_h, screen_dc.dc,
                        win_rect.left, win_rect.top, SRCCOPY | CAPTUREBLT);
    }
    if (!captured) {
      continue;
    }

    GdiFlush();

    const LayeredInfo layered =
        used_print_window ? query_layered_info(sub.hwnd) : LayeredInfo{};
    if (layered.has_alpha && layered.alpha == 0) {
      continue;
    }

    const auto *src_base = static_cast<const uint8_t *>(dib_bits);
    for (int64_t row = 0; row < copy_h; ++row) {
      const uint8_t *src_row = src_base +
                               static_cast<size_t>(src_y0 + row) * src_stride +
                               static_cast<size_t>(src_x0) * 4u;
      uint8_t *dst_row = bgra_data +
                         static_cast<size_t>(dst_y0 + row) * dst_stride +
                         static_cast<size_t>(dst_x0) * 4u;
      for (int64_t col = 0; col < copy_w; ++col) {
        const size_t off = static_cast<size_t>(col) * 4u;
        const uint8_t sb = src_row[off + 0];
        const uint8_t sg = src_row[off + 1];
        const uint8_t sr = src_row[off + 2];

        if (layered.has_color_key && sb == layered.key_b &&
            sg == layered.key_g && sr == layered.key_r) {
          continue;
        }

        if (layered.has_alpha && layered.alpha < 255u) {
          const uint32_t a = layered.alpha;
          const uint32_t inv = 255u - a;
          dst_row[off + 0] = static_cast<uint8_t>(
              (sb * a + dst_row[off + 0] * inv + 127u) / 255u);
          dst_row[off + 1] = static_cast<uint8_t>(
              (sg * a + dst_row[off + 1] * inv + 127u) / 255u);
          dst_row[off + 2] = static_cast<uint8_t>(
              (sr * a + dst_row[off + 2] * inv + 127u) / 255u);
          dst_row[off + 3] = 0xFFu;
        } else {
          dst_row[off + 0] = sb;
          dst_row[off + 1] = sg;
          dst_row[off + 2] = sr;
          dst_row[off + 3] = 0xFFu;
        }
      }
    }

    composed_any = true;
  }

  return composed_any;
}

} // namespace dcapture::windows
