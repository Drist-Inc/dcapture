#include "backends/windows/lock_probe.hpp"

#include "dcapture/platform/windows.hpp"

#include <dwmapi.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>

namespace dcapture::windows {

namespace {

using SetThreadDpiAwarenessContextFn =
    DPI_AWARENESS_CONTEXT(WINAPI *)(DPI_AWARENESS_CONTEXT);

SetThreadDpiAwarenessContextFn resolve_set_thread_dpi_context() noexcept {
  static const SetThreadDpiAwarenessContextFn fn =
      []() noexcept -> SetThreadDpiAwarenessContextFn {
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) {
      return nullptr;
    }
    return reinterpret_cast<SetThreadDpiAwarenessContextFn>(
        GetProcAddress(user32, "SetThreadDpiAwarenessContext"));
  }();
  return fn;
}

struct DesktopGuard final {
  explicit DesktopGuard(HDESK value) noexcept : handle(value) {}

  ~DesktopGuard() {
    if (handle) {
      CloseDesktop(handle);
    }
  }

  DesktopGuard(const DesktopGuard &) = delete;
  DesktopGuard &operator=(const DesktopGuard &) = delete;

  HDESK handle = nullptr;
};

struct ComMtaGuard final {
  ComMtaGuard() noexcept : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}

  ~ComMtaGuard() {
    if (SUCCEEDED(hr)) {
      CoUninitialize();
    }
  }

  ComMtaGuard(const ComMtaGuard &) = delete;
  ComMtaGuard &operator=(const ComMtaGuard &) = delete;

  HRESULT hr = E_FAIL;
};

int64_t query_qpc_frequency() noexcept {
  LARGE_INTEGER freq{};
  if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) {
    return 0;
  }
  return freq.QuadPart;
}

std::string monitor_friendly_name(const wchar_t *device_name) {
  if (!device_name || device_name[0] == L'\0') {
    return {};
  }
  DISPLAY_DEVICEW dd{};
  dd.cb = sizeof(dd);
  if (EnumDisplayDevicesW(device_name, 0, &dd, 0) &&
      dd.DeviceString[0] != L'\0') {
    return detail::wide_to_utf8(dd.DeviceString);
  }
  return {};
}

} // namespace

bool is_secure_desktop_active() noexcept {
  const HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  if (!desk) {
    return GetLastError() == ERROR_ACCESS_DENIED;
  }
  const DesktopGuard guard(desk);

  std::array<wchar_t, 128> name{};
  DWORD needed = 0;
  if (!GetUserObjectInformationW(
          desk, UOI_NAME, name.data(),
          static_cast<DWORD>(name.size() * sizeof(wchar_t)), &needed)) {
    return GetLastError() == ERROR_INSUFFICIENT_BUFFER;
  }
  name.back() = L'\0';

  const int cmp = CompareStringOrdinal(name.data(), -1, L"Default", -1, TRUE);
  return cmp != CSTR_EQUAL;
}

bool is_window_hidden_or_cloaked(int64_t hwnd) noexcept {
  const auto window = reinterpret_cast<HWND>(static_cast<intptr_t>(hwnd));
  if (!window || !IsWindow(window)) {
    return true;
  }
  if (!IsWindowVisible(window) || IsIconic(window)) {
    return true;
  }

  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked,
                                      sizeof(cloaked))) &&
      cloaked != 0) {
    return true;
  }
  return false;
}

namespace detail {

ScopedPerMonitorDpiContext::ScopedPerMonitorDpiContext() noexcept {
  const auto fn = resolve_set_thread_dpi_context();
  if (!fn) {
    return;
  }
  DPI_AWARENESS_CONTEXT prev = fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (!prev) {
    prev = fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
  }
  if (prev) {
    previous_ = prev;
    restore_fn_ = reinterpret_cast<void *>(fn);
  }
}

ScopedPerMonitorDpiContext::~ScopedPerMonitorDpiContext() {
  if (previous_ && restore_fn_) {
    const auto fn =
        reinterpret_cast<SetThreadDpiAwarenessContextFn>(restore_fn_);
    fn(static_cast<DPI_AWARENESS_CONTEXT>(previous_));
  }
}

void ensure_com_mta() noexcept {
  static thread_local ComMtaGuard guard;
  (void)guard;
}

std::string wide_to_utf8(std::wstring_view text) {
  if (text.empty()) {
    return {};
  }
  const int src_len = static_cast<int>(text.size());
  const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), src_len,
                                         nullptr, 0, nullptr, nullptr);
  if (needed <= 0) {
    return {};
  }
  std::string result(static_cast<size_t>(needed), '\0');
  const int written =
      WideCharToMultiByte(CP_UTF8, 0, text.data(), src_len, result.data(),
                          needed, nullptr, nullptr);
  if (written <= 0) {
    return {};
  }
  result.resize(static_cast<size_t>(written));
  return result;
}

std::string describe_hr(const char *operation, HRESULT hr) {
  return std::format("{} failed (0x{:08X})", operation,
                     static_cast<unsigned long>(hr));
}

int64_t qpc_ticks_to_us(int64_t ticks) noexcept {
  static const int64_t freq = query_qpc_frequency();
  if (freq <= 0 || ticks <= 0) {
    return 0;
  }
  const int64_t secs = ticks / freq;
  const int64_t rem = ticks % freq;
  return secs * 1'000'000 + (rem * 1'000'000) / freq;
}

int64_t qpc_now_us() noexcept {
  LARGE_INTEGER now{};
  if (!QueryPerformanceCounter(&now)) {
    return 0;
  }
  return qpc_ticks_to_us(now.QuadPart);
}

int64_t qpc_100ns_to_us(int64_t duration_100ns) noexcept {
  if (duration_100ns <= 0) {
    return 0;
  }
  return duration_100ns / 10;
}

std::vector<MonitorMatch> enumerate_monitors() {
  const ScopedPerMonitorDpiContext dpi_guard;
  std::vector<MonitorMatch> monitors;
  EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR handle, HDC, LPRECT, LPARAM param) -> BOOL {
        auto &out = *reinterpret_cast<std::vector<MonitorMatch> *>(param);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(handle, &info)) {
          return TRUE;
        }
        MonitorMatch match{};
        match.handle = handle;
        match.rect = info.rcMonitor;
        match.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
        match.device_name = wide_to_utf8(info.szDevice);
        match.friendly_name = monitor_friendly_name(info.szDevice);
        out.push_back(std::move(match));
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&monitors));
  return monitors;
}

std::optional<MonitorMatch> resolve_monitor(int64_t source_id) {
  const auto monitors = enumerate_monitors();
  if (monitors.empty()) {
    return std::nullopt;
  }

  for (const auto &m : monitors) {
    if (static_cast<int64_t>(reinterpret_cast<intptr_t>(m.handle)) ==
        source_id) {
      return m;
    }
  }

  if (source_id == 0) {
    for (const auto &m : monitors) {
      if (m.primary) {
        return m;
      }
    }
    return monitors.front();
  }

  if (source_id > 0 && static_cast<size_t>(source_id) < monitors.size()) {
    return monitors[static_cast<size_t>(source_id)];
  }

  return std::nullopt;
}

FrameSize compute_bounded_size(int width, int height,
                               FrameSize max_size) noexcept {
  if (width <= 0 || height <= 0 || width > kMaxFrameDimension ||
      height > kMaxFrameDimension) {
    return {};
  }
  if (max_size.empty()) {
    return FrameSize{width, height};
  }
  return fit_within(width, height, max_size.width, max_size.height);
}

bool resample_bgra(const uint8_t *src_data, int src_w, int src_h,
                   int src_stride, uint8_t *dst_data, int dst_w, int dst_h,
                   int dst_stride) noexcept {
  if (!src_data || !dst_data) {
    return false;
  }
  if (!checked_bgra_bytes(src_w, src_h, src_stride).has_value() ||
      !checked_bgra_bytes(dst_w, dst_h, dst_stride).has_value()) {
    return false;
  }

  const size_t s_stride = static_cast<size_t>(src_stride);
  const size_t d_stride = static_cast<size_t>(dst_stride);

  if (src_w == dst_w && src_h == dst_h) {
    const size_t row_bytes = static_cast<size_t>(dst_w) * 4u;
    for (int y = 0; y < dst_h; ++y) {
      std::memcpy(dst_data + static_cast<size_t>(y) * d_stride,
                  src_data + static_cast<size_t>(y) * s_stride, row_bytes);
    }
    return true;
  }

  const float scale_x = static_cast<float>(src_w) / static_cast<float>(dst_w);
  const float scale_y = static_cast<float>(src_h) / static_cast<float>(dst_h);

  for (int dy = 0; dy < dst_h; ++dy) {
    const float sy = (static_cast<float>(dy) + 0.5f) * scale_y - 0.5f;
    const int y0 = std::clamp(static_cast<int>(sy), 0, src_h - 1);
    const int y1 = std::min(y0 + 1, src_h - 1);
    const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);

    const uint8_t *row0 = src_data + static_cast<size_t>(y0) * s_stride;
    const uint8_t *row1 = src_data + static_cast<size_t>(y1) * s_stride;
    uint8_t *dst_row = dst_data + static_cast<size_t>(dy) * d_stride;

    for (int dx = 0; dx < dst_w; ++dx) {
      const float sx = (static_cast<float>(dx) + 0.5f) * scale_x - 0.5f;
      const int x0 = std::clamp(static_cast<int>(sx), 0, src_w - 1);
      const int x1 = std::min(x0 + 1, src_w - 1);
      const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);

      const uint8_t *p00 = row0 + static_cast<size_t>(x0) * 4u;
      const uint8_t *p10 = row0 + static_cast<size_t>(x1) * 4u;
      const uint8_t *p01 = row1 + static_cast<size_t>(x0) * 4u;
      const uint8_t *p11 = row1 + static_cast<size_t>(x1) * 4u;
      uint8_t *dst = dst_row + static_cast<size_t>(dx) * 4u;

      for (size_t c = 0; c < 3u; ++c) {
        const float top = static_cast<float>(p00[c]) * (1.0f - fx) +
                          static_cast<float>(p10[c]) * fx;
        const float bot = static_cast<float>(p01[c]) * (1.0f - fx) +
                          static_cast<float>(p11[c]) * fx;
        const float val = top * (1.0f - fy) + bot * fy;
        dst[c] = static_cast<uint8_t>(
            std::clamp(static_cast<int>(val + 0.5f), 0, 255));
      }
      dst[3] = 0xFFu;
    }
  }
  return true;
}

} // namespace detail

} // namespace dcapture::windows
