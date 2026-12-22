#include "backends/windows/gdi_backend.hpp"

#include "backends/windows/lock_probe.hpp"
#include "backends/windows/subwindow_compose.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <dwmapi.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <vector>

namespace dcapture::windows {

namespace {

struct ScreenDcGuard final {
  explicit ScreenDcGuard(HDC value) noexcept : dc(value) {}

  ~ScreenDcGuard() {
    if (dc) {
      ReleaseDC(nullptr, dc);
    }
  }

  ScreenDcGuard(const ScreenDcGuard &) = delete;
  ScreenDcGuard &operator=(const ScreenDcGuard &) = delete;

  HDC dc = nullptr;
};

struct IconInfoGuard final {
  ~IconInfoGuard() {
    if (info.hbmMask) {
      DeleteObject(info.hbmMask);
    }
    if (info.hbmColor) {
      DeleteObject(info.hbmColor);
    }
  }

  ICONINFO info{};
};

void draw_cursor_into_dc(HDC target_dc, const RECT &origin_rect) noexcept {
  CURSORINFO ci{};
  ci.cbSize = sizeof(ci);
  if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) {
    return;
  }
  if (ci.ptScreenPos.x < origin_rect.left ||
      ci.ptScreenPos.x >= origin_rect.right ||
      ci.ptScreenPos.y < origin_rect.top ||
      ci.ptScreenPos.y >= origin_rect.bottom) {
    return;
  }

  IconInfoGuard icon_guard;
  int hotspot_x = 0;
  int hotspot_y = 0;
  if (GetIconInfo(ci.hCursor, &icon_guard.info)) {
    hotspot_x = static_cast<int>(icon_guard.info.xHotspot);
    hotspot_y = static_cast<int>(icon_guard.info.yHotspot);
  }

  const int draw_x =
      static_cast<int>(ci.ptScreenPos.x - origin_rect.left) - hotspot_x;
  const int draw_y =
      static_cast<int>(ci.ptScreenPos.y - origin_rect.top) - hotspot_y;
  // Omit DI_DEFAULTSIZE so cxWidth=0, cyWidth=0 preserves the cursor resource's
  // actual dimensions.
  DrawIconEx(target_dc, draw_x, draw_y, ci.hCursor, 0, 0, 0, nullptr,
             DI_NORMAL);
}

void fill_opaque_alpha(uint8_t *bgra, int width, int height,
                       int stride) noexcept {
  const size_t row_stride = static_cast<size_t>(stride);
  for (int y = 0; y < height; ++y) {
    uint8_t *row = bgra + static_cast<size_t>(y) * row_stride;
    for (int x = 0; x < width; ++x) {
      row[static_cast<size_t>(x) * 4u + 3u] = 0xFFu;
    }
  }
}

} // namespace

struct GdiBackend::Impl final {
  ~Impl() { stop(); }

  std::expected<void, std::string> start(const CaptureConfig &cfg);
  void stop() noexcept;
  PollResult poll();
  [[nodiscard]] bool is_target_hidden() const noexcept;

  bool ensure_dib(HDC reference_dc, int width, int height) noexcept;
  void release_dib() noexcept;
  PollResult finalize_bgra(std::shared_ptr<std::vector<uint8_t>> buffer,
                           int width, int height);
  PollResult poll_screen();
  PollResult poll_window();

  CaptureConfig config{};
  bool started = false;
  HMONITOR monitor = nullptr;
  HWND hwnd = nullptr;
  uint64_t sequence = 0;

  HDC mem_dc = nullptr;
  HBITMAP dib_bitmap = nullptr;
  HGDIOBJ previous_bitmap = nullptr;
  void *dib_bits = nullptr;
  int dib_width = 0;
  int dib_height = 0;
};

void GdiBackend::Impl::release_dib() noexcept {
  if (mem_dc && previous_bitmap && previous_bitmap != HGDI_ERROR) {
    SelectObject(mem_dc, previous_bitmap);
    previous_bitmap = nullptr;
  }
  if (dib_bitmap) {
    DeleteObject(dib_bitmap);
    dib_bitmap = nullptr;
  }
  if (mem_dc) {
    DeleteDC(mem_dc);
    mem_dc = nullptr;
  }
  dib_bits = nullptr;
  dib_width = 0;
  dib_height = 0;
}

bool GdiBackend::Impl::ensure_dib(HDC reference_dc, int width,
                                  int height) noexcept {
  if (width <= 0 || height <= 0 || width > kMaxFrameDimension ||
      height > kMaxFrameDimension) {
    return false;
  }
  if (!checked_bgra_bytes(width, height, width * 4).has_value()) {
    return false;
  }
  if (mem_dc && dib_bitmap && dib_bits && dib_width == width &&
      dib_height == height) {
    return true;
  }

  release_dib();

  mem_dc = CreateCompatibleDC(reference_dc);
  if (!mem_dc) {
    return false;
  }

  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = width;
  bmi.bmiHeader.biHeight = -height; // top-down BGRA
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  dib_bitmap =
      CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
  if (!dib_bitmap || !dib_bits) {
    release_dib();
    return false;
  }

  previous_bitmap = SelectObject(mem_dc, dib_bitmap);
  if (!previous_bitmap || previous_bitmap == HGDI_ERROR) {
    previous_bitmap = nullptr;
    release_dib();
    return false;
  }

  dib_width = width;
  dib_height = height;
  return true;
}

PollResult
GdiBackend::Impl::finalize_bgra(std::shared_ptr<std::vector<uint8_t>> buffer,
                                int width, int height) {
  int out_w = width;
  int out_h = height;
  int out_stride = width * 4;

  const FrameSize target =
      detail::compute_bounded_size(width, height, config.max_size);
  if (target.empty()) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "GDI bounded target size is empty", false};
  }

  if (target.width != width || target.height != height) {
    out_w = target.width;
    out_h = target.height;
    out_stride = out_w * 4;
    const auto out_bytes = checked_bgra_bytes(out_w, out_h, out_stride);
    if (!out_bytes) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "GDI scaled buffer overflow", false};
    }
    auto scaled = std::make_shared<std::vector<uint8_t>>(*out_bytes);
    if (!detail::resample_bgra(buffer->data(), width, height, width * 4,
                               scaled->data(), out_w, out_h, out_stride)) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "GDI BGRA resample failed", false};
    }
    buffer = std::move(scaled);
  }

  const int64_t now_us = detail::qpc_now_us();

  CpuBgraSurface cpu{};
  cpu.data = buffer->data();
  cpu.stride = out_stride;
  cpu.width = out_w;
  cpu.height = out_h;

  CapturedFrame frame{};
  frame.surface = cpu;
  frame.timing = FrameTiming{now_us, now_us, false};
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(buffer);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

std::expected<void, std::string>
GdiBackend::Impl::start(const CaptureConfig &cfg) {
  stop();

  config = cfg;
  config.max_fps = clamp_fps(cfg.max_fps);
  sequence = 0;

  switch (config.kind) {
  case SourceKind::Screen: {
    const auto resolved = detail::resolve_monitor(config.source_id);
    if (!resolved) {
      return std::unexpected("target monitor was not found for GDI capture");
    }
    monitor = resolved->handle;
    started = true;
    return {};
  }
  case SourceKind::Window: {
    const auto target =
        reinterpret_cast<HWND>(static_cast<intptr_t>(config.source_id));
    if (!target || !IsWindow(target)) {
      return std::unexpected("target window handle is invalid for GDI capture");
    }
    hwnd = target;
    started = true;
    return {};
  }
  case SourceKind::Portal:
    return std::unexpected("Portal capture is not supported on Windows");
  }

  log_message(LogLevel::Error, std::format("GdiBackend: unknown source kind {}",
                                           static_cast<int>(config.kind)));
  return std::unexpected("unknown source kind");
}

void GdiBackend::Impl::stop() noexcept {
  release_dib();
  monitor = nullptr;
  hwnd = nullptr;
  started = false;
}

bool GdiBackend::Impl::is_target_hidden() const noexcept {
  if (!started || config.kind != SourceKind::Window) {
    return false;
  }
  return is_window_hidden_or_cloaked(config.source_id);
}

PollResult GdiBackend::Impl::poll() {
  if (!started) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "GdiBackend is not started", false};
  }

  if (is_secure_desktop_active()) {
    return PollResult{PollStatus::SecureDesktop, std::nullopt,
                      "secure desktop active", false};
  }

  switch (config.kind) {
  case SourceKind::Screen:
    return poll_screen();
  case SourceKind::Window:
    return poll_window();
  case SourceKind::Portal:
    return PollResult{PollStatus::Failed, std::nullopt,
                      "Portal not supported on Windows", false};
  }

  log_message(LogLevel::Error, std::format("GdiBackend: invalid source kind {}",
                                           static_cast<int>(config.kind)));
  return PollResult{PollStatus::Failed, std::nullopt, "invalid source kind",
                    false};
}

PollResult GdiBackend::Impl::poll_screen() {
  const detail::ScopedPerMonitorDpiContext dpi_guard;

  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (!monitor || !GetMonitorInfoW(monitor, &info)) {
    return PollResult{PollStatus::DeviceLost, std::nullopt,
                      "target monitor is no longer available", false};
  }

  const int width =
      static_cast<int>(info.rcMonitor.right - info.rcMonitor.left);
  const int height =
      static_cast<int>(info.rcMonitor.bottom - info.rcMonitor.top);
  const int stride = width * 4;
  const auto total_bytes = checked_bgra_bytes(width, height, stride);
  if (!total_bytes) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "monitor dimensions out of bounds", false};
  }

  const ScreenDcGuard screen_dc(GetDC(nullptr));
  if (!screen_dc.dc) {
    return PollResult{PollStatus::Failed, std::nullopt, "GetDC(nullptr) failed",
                      false};
  }

  if (!ensure_dib(screen_dc.dc, width, height)) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "failed to create GDI DIB section", false};
  }

  if (!BitBlt(mem_dc, 0, 0, width, height, screen_dc.dc, info.rcMonitor.left,
              info.rcMonitor.top, SRCCOPY | CAPTUREBLT)) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "BitBlt failed for screen capture", false};
  }

  if (config.windows.capture_cursor) {
    draw_cursor_into_dc(mem_dc, info.rcMonitor);
  }

  GdiFlush();

  auto buffer = std::make_shared<std::vector<uint8_t>>(*total_bytes);
  std::memcpy(buffer->data(), dib_bits, *total_bytes);
  fill_opaque_alpha(buffer->data(), width, height, stride);

  return finalize_bgra(std::move(buffer), width, height);
}

PollResult GdiBackend::Impl::poll_window() {
  const detail::ScopedPerMonitorDpiContext dpi_guard;

  if (!hwnd || !IsWindow(hwnd)) {
    return PollResult{PollStatus::Ended, std::nullopt, "target window closed",
                      false};
  }

  if (is_window_hidden_or_cloaked(config.source_id)) {
    return PollResult{PollStatus::Paused, std::nullopt,
                      "target window is minimized or cloaked", false};
  }

  RECT win_rect{};
  if (!GetWindowRect(hwnd, &win_rect)) {
    return PollResult{PollStatus::Ended, std::nullopt, "GetWindowRect failed",
                      false};
  }

  const int win_w = static_cast<int>(win_rect.right - win_rect.left);
  const int win_h = static_cast<int>(win_rect.bottom - win_rect.top);
  if (win_w <= 0 || win_h <= 0 || win_w > kMaxFrameDimension ||
      win_h > kMaxFrameDimension) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }

  const ScreenDcGuard screen_dc(GetDC(nullptr));
  if (!screen_dc.dc) {
    return PollResult{PollStatus::Failed, std::nullopt, "GetDC(nullptr) failed",
                      false};
  }

  if (!ensure_dib(screen_dc.dc, win_w, win_h)) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "failed to create GDI DIB section for window", false};
  }

  const int full_stride_int = win_w * 4;
  const size_t full_stride = static_cast<size_t>(full_stride_int);
  std::memset(dib_bits, 0, full_stride * static_cast<size_t>(win_h));

  bool captured_from_screen = false;
  BOOL captured = PrintWindow(hwnd, mem_dc, PW_RENDERFULLCONTENT);
  if (!captured) {
    captured = PrintWindow(hwnd, mem_dc, 0);
  }
  if (!captured) {
    captured_from_screen = true;
    captured = BitBlt(mem_dc, 0, 0, win_w, win_h, screen_dc.dc, win_rect.left,
                      win_rect.top, SRCCOPY | CAPTUREBLT);
  }
  if (!captured) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "PrintWindow and BitBlt failed", false};
  }

  GdiFlush();

  // Composite owned/popup windows before drawing the cursor so the cursor stays
  // on top of popups. Skip manual popup composition when screen BitBlt with
  // CAPTUREBLT was used, as it already includes overlaid layered windows.
  if (config.windows.enable_subwindow_compose && !captured_from_screen) {
    compose_subwindows_bgra(hwnd, win_rect, static_cast<uint8_t *>(dib_bits),
                            win_w, win_h, full_stride_int);
  }

  if (config.windows.capture_cursor) {
    draw_cursor_into_dc(mem_dc, win_rect);
    GdiFlush();
  }

  // Crop invisible DWM shadow margins when DWMWA_EXTENDED_FRAME_BOUNDS lies
  // within win_rect.
  RECT crop_rect = win_rect;
  RECT ext_rect{};
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                      &ext_rect, sizeof(ext_rect)))) {
    RECT clamped{};
    if (IntersectRect(&clamped, &win_rect, &ext_rect) &&
        clamped.right > clamped.left && clamped.bottom > clamped.top) {
      crop_rect = clamped;
    }
  }

  const int out_w = static_cast<int>(crop_rect.right - crop_rect.left);
  const int out_h = static_cast<int>(crop_rect.bottom - crop_rect.top);
  const int out_stride = out_w * 4;
  const auto out_bytes = checked_bgra_bytes(out_w, out_h, out_stride);
  if (!out_bytes) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "window crop dimensions overflow", false};
  }

  const int src_x0 = static_cast<int>(crop_rect.left - win_rect.left);
  const int src_y0 = static_cast<int>(crop_rect.top - win_rect.top);
  if (src_x0 < 0 || src_y0 < 0 || src_x0 + out_w > win_w ||
      src_y0 + out_h > win_h) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "window crop bounds mismatch", false};
  }

  auto buffer = std::make_shared<std::vector<uint8_t>>(*out_bytes);
  const auto *src_base = static_cast<const uint8_t *>(dib_bits);
  uint8_t *dst_base = buffer->data();
  const size_t dst_stride = static_cast<size_t>(out_stride);
  const size_t src_x_bytes = static_cast<size_t>(src_x0) * 4u;

  for (int y = 0; y < out_h; ++y) {
    const uint8_t *src_row =
        src_base + static_cast<size_t>(src_y0 + y) * full_stride + src_x_bytes;
    uint8_t *dst_row = dst_base + static_cast<size_t>(y) * dst_stride;
    std::memcpy(dst_row, src_row, dst_stride);
  }

  fill_opaque_alpha(dst_base, out_w, out_h, out_stride);

  return finalize_bgra(std::move(buffer), out_w, out_h);
}

GdiBackend::GdiBackend() : impl_(std::make_unique<Impl>()) {}

GdiBackend::~GdiBackend() = default;

std::string_view GdiBackend::name() const noexcept { return "windows-gdi"; }

bool GdiBackend::is_gpu() const noexcept { return false; }

std::expected<void, std::string>
GdiBackend::start(const CaptureConfig &config) {
  return impl_->start(config);
}

void GdiBackend::stop() noexcept { impl_->stop(); }

PollResult GdiBackend::poll() { return impl_->poll(); }

bool GdiBackend::is_target_hidden() const noexcept {
  return impl_->is_target_hidden();
}

} // namespace dcapture::windows
