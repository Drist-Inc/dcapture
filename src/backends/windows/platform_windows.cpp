#include "dcapture/platform/windows.hpp"

#include "backends/windows/dxgi_backend.hpp"
#include "backends/windows/gdi_backend.hpp"
#include "backends/windows/lock_probe.hpp"
#include "backends/windows/wgc_backend.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// clang-format off
#include <windows.h>
#include <dwmapi.h>
#include <roapi.h>
#include <tlhelp32.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
// clang-format on

#include <algorithm>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dcapture::windows {

using Microsoft::WRL::ComPtr;
namespace WGC = ABI::Windows::Graphics::Capture;

namespace {

struct HandleCloser final {
  void operator()(HANDLE handle) const noexcept {
    if (handle && handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }
};

using ScopedHandle = std::unique_ptr<void, HandleCloser>;

ScopedHandle open_process_limited(uint32_t pid) noexcept {
  return ScopedHandle(
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
}

std::optional<uint64_t> process_creation_time(uint32_t pid) noexcept {
  const auto process = open_process_limited(pid);
  FILETIME created{};
  FILETIME exited{};
  FILETIME kernel{};
  FILETIME user{};
  if (!process ||
      !GetProcessTimes(process.get(), &created, &exited, &kernel, &user)) {
    return std::nullopt;
  }
  return (static_cast<uint64_t>(created.dwHighDateTime) << 32) |
         static_cast<uint64_t>(created.dwLowDateTime);
}

std::unordered_map<uint32_t, uint32_t> snapshot_process_parents() {
  std::unordered_map<uint32_t, uint32_t> parents;
  const HANDLE raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (raw == INVALID_HANDLE_VALUE) {
    return parents;
  }
  const ScopedHandle snapshot(raw);

  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL ok = Process32FirstW(raw, &entry); ok;
       ok = Process32NextW(raw, &entry)) {
    parents.emplace(entry.th32ProcessID, entry.th32ParentProcessID);
  }
  return parents;
}

std::wstring query_process_image(uint32_t pid) {
  const auto process = open_process_limited(pid);
  if (!process) {
    return {};
  }
  std::wstring path(UNICODE_STRING_MAX_CHARS, L'\0');
  auto size = static_cast<DWORD>(path.size());
  if (!QueryFullProcessImageNameW(process.get(), 0, path.data(), &size)) {
    return {};
  }
  path.resize(size);
  return path;
}

bool same_path_ci(const std::wstring &left,
                  const std::wstring &right) noexcept {
  return !left.empty() &&
         CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()),
                              right.c_str(), static_cast<int>(right.size()),
                              TRUE) == CSTR_EQUAL;
}

bool is_application_frame_host(uint32_t pid) {
  std::wstring host(MAX_PATH, L'\0');
  const UINT length =
      GetSystemDirectoryW(host.data(), static_cast<UINT>(host.size()));
  if (length == 0 || length >= host.size()) {
    return false;
  }
  host.resize(length);
  host += L"\\ApplicationFrameHost.exe";
  return same_path_ci(query_process_image(pid), host);
}

std::optional<DWORD> find_core_window_process(HWND frame, DWORD frame_pid) {
  struct Search {
    DWORD frame_pid = 0;
    std::optional<DWORD> app_pid;
  } search{frame_pid, std::nullopt};

  EnumChildWindows(
      frame,
      [](HWND child, LPARAM param) -> BOOL {
        auto &found = *reinterpret_cast<Search *>(param);
        wchar_t class_name[64]{};
        DWORD child_pid = 0;
        if (GetClassNameW(child, class_name,
                          static_cast<int>(std::size(class_name))) > 0 &&
            std::wstring_view(class_name) == L"Windows.UI.Core.CoreWindow" &&
            GetWindowThreadProcessId(child, &child_pid) != 0 &&
            child_pid != 0 && child_pid != found.frame_pid) {
          found.app_pid = child_pid;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&search));

  return search.app_pid;
}

uint32_t resolve_app_root_process(uint32_t pid) {
  const auto image = query_process_image(pid);
  if (image.empty()) {
    return pid;
  }
  auto child_created = process_creation_time(pid);
  if (!child_created) {
    return pid;
  }

  const auto parents = snapshot_process_parents();
  std::vector<uint32_t> visited;
  uint32_t root = pid;

  for (auto it = parents.find(pid); it != parents.end();
       it = parents.find(it->second)) {
    const uint32_t parent_pid = it->second;
    if (parent_pid == 0 || parent_pid == pid ||
        std::ranges::find(visited, parent_pid) != visited.end()) {
      break;
    }
    const auto parent_created = process_creation_time(parent_pid);
    if (!parent_created || *parent_created > *child_created) {
      break;
    }
    visited.push_back(parent_pid);
    child_created = parent_created;
    if (!same_path_ci(query_process_image(parent_pid), image)) {
      break;
    }
    root = parent_pid;
  }

  return root;
}

bool is_excluded_shell_window(HWND hwnd) noexcept {
  wchar_t class_name[64]{};
  const int len =
      GetClassNameW(hwnd, class_name, static_cast<int>(std::size(class_name)));
  if (len <= 0) {
    return false;
  }
  const std::wstring_view cls(class_name, static_cast<size_t>(len));
  return cls == L"Progman" || cls == L"WorkerW" || cls == L"Shell_TrayWnd" ||
         cls == L"Shell_SecondaryTrayWnd" ||
         cls == L"Windows.UI.Core.CoreWindow";
}

std::string window_title_utf8(HWND hwnd) {
  const int len = GetWindowTextLengthW(hwnd);
  if (len <= 0) {
    return {};
  }
  std::wstring text(static_cast<size_t>(len) + 1u, L'\0');
  const int copied =
      GetWindowTextW(hwnd, text.data(), static_cast<int>(text.size()));
  if (copied <= 0) {
    return {};
  }
  text.resize(static_cast<size_t>(copied));
  return detail::wide_to_utf8(text);
}

// Auto backend cascade: WGC -> DXGI Desktop Duplication (Screen only) -> GDI.
class WindowsAutoBackend final : public CaptureBackend {
public:
  WindowsAutoBackend() = default;
  ~WindowsAutoBackend() override { stop(); }

  WindowsAutoBackend(const WindowsAutoBackend &) = delete;
  WindowsAutoBackend &operator=(const WindowsAutoBackend &) = delete;

  [[nodiscard]] std::string_view name() const noexcept override {
    return active_ ? active_->name() : std::string_view{"windows-auto"};
  }

  [[nodiscard]] bool is_gpu() const noexcept override {
    return active_ && active_->is_gpu();
  }

  [[nodiscard]] std::expected<void, std::string>
  start(const CaptureConfig &config) override {
    stop();
    if (config.kind == SourceKind::Portal) {
      return std::unexpected("Portal capture is not supported on Windows");
    }

    std::string last_error;

    if (wgc_supported()) {
      auto wgc = std::make_unique<WgcBackend>();
      auto started = wgc->start(config);
      if (started) {
        std::scoped_lock lock(wake_mutex_);
        active_ = std::move(wgc);
        return {};
      }
      last_error = std::format("WGC failed: {}", started.error());
      log_message(LogLevel::Warning, last_error);
    }

    if (config.kind == SourceKind::Screen) {
      auto dxgi = std::make_unique<DxgiBackend>();
      auto started = dxgi->start(config);
      if (started) {
        std::scoped_lock lock(wake_mutex_);
        active_ = std::move(dxgi);
        return {};
      }
      last_error = std::format("DXGI failed: {}", started.error());
      log_message(LogLevel::Warning, last_error);
    }

    auto gdi = std::make_unique<GdiBackend>();
    auto started = gdi->start(config);
    if (started) {
      std::scoped_lock lock(wake_mutex_);
      active_ = std::move(gdi);
      return {};
    }

    if (last_error.empty()) {
      return std::unexpected(std::format("GDI failed: {}", started.error()));
    }
    return std::unexpected(
        std::format("{}; GDI failed: {}", last_error, started.error()));
  }

  void stop() noexcept override {
    std::unique_ptr<CaptureBackend> old;
    {
      std::scoped_lock lock(wake_mutex_);
      old = std::move(active_);
    }
    if (old) {
      old->stop();
    }
  }

  [[nodiscard]] PollResult poll() override {
    if (!active_) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "WindowsAutoBackend is not started", false};
    }
    return active_->poll();
  }

  bool wait_for_frame(TimePoint deadline) noexcept override {
    return active_ && active_->wait_for_frame(deadline);
  }

  void wake() noexcept override {
    std::scoped_lock lock(wake_mutex_);
    if (active_) {
      active_->wake();
    }
  }

  void set_active_demand(bool active) noexcept override {
    if (active_) {
      active_->set_active_demand(active);
    }
  }

  [[nodiscard]] bool is_target_hidden() const noexcept override {
    return active_ && active_->is_target_hidden();
  }

private:
  // Only wake() runs concurrently with backend replacement on the worker.
  std::mutex wake_mutex_;
  std::unique_ptr<CaptureBackend> active_;
};

} // namespace

bool wgc_supported() noexcept {
  detail::ensure_com_mta();

  ComPtr<WGC::IGraphicsCaptureSessionStatics> session_statics;
  Microsoft::WRL::Wrappers::HStringReference session_id(
      RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession);
  if (FAILED(RoGetActivationFactory(session_id.Get(),
                                    IID_PPV_ARGS(&session_statics))) ||
      !session_statics) {
    return false;
  }
  boolean supported = FALSE;
  if (FAILED(session_statics->IsSupported(&supported)) || supported == FALSE) {
    return false;
  }

  // Verify desktop capture interop (Windows 10 1903+) and free-threaded frame
  // pool (1809+).
  ComPtr<IGraphicsCaptureItemInterop> item_interop;
  Microsoft::WRL::Wrappers::HStringReference item_id(
      RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem);
  if (FAILED(
          RoGetActivationFactory(item_id.Get(), IID_PPV_ARGS(&item_interop))) ||
      !item_interop) {
    return false;
  }

  ComPtr<WGC::IDirect3D11CaptureFramePoolStatics> pool_statics;
  Microsoft::WRL::Wrappers::HStringReference pool_id(
      RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool);
  if (FAILED(
          RoGetActivationFactory(pool_id.Get(), IID_PPV_ARGS(&pool_statics))) ||
      !pool_statics) {
    return false;
  }
  ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> pool_statics2;
  if (FAILED(pool_statics.As(&pool_statics2)) || !pool_statics2) {
    return false;
  }

  return true;
}

std::expected<std::unique_ptr<CaptureBackend>, std::string>
create_backend(const CaptureConfig &config) {
  if (config.kind == SourceKind::Portal) {
    return std::unexpected("Portal capture is not supported on Windows");
  }

  switch (config.windows.method) {
  case WindowsMethod::Auto:
    return std::make_unique<WindowsAutoBackend>();
  case WindowsMethod::Wgc:
    if (!wgc_supported()) {
      return std::unexpected(
          "Windows Graphics Capture is not supported on this OS");
    }
    return std::make_unique<WgcBackend>();
  case WindowsMethod::Dxgi:
    if (config.kind != SourceKind::Screen) {
      return std::unexpected(
          "DXGI Desktop Duplication only supports screen capture");
    }
    return std::make_unique<DxgiBackend>();
  case WindowsMethod::Gdi:
    return std::make_unique<GdiBackend>();
  }

  log_message(LogLevel::Error,
              std::format("windows::create_backend: invalid method {}",
                          static_cast<int>(config.windows.method)));
  return std::unexpected("invalid Windows capture method");
}

std::vector<SourceInfo> enumerate_sources(SourceKind kind) {
  const detail::ScopedPerMonitorDpiContext dpi_guard;
  std::vector<SourceInfo> sources;
  switch (kind) {
  case SourceKind::Screen: {
    const auto monitors = detail::enumerate_monitors();
    sources.reserve(monitors.size());
    for (size_t i = 0; i < monitors.size(); ++i) {
      const auto &m = monitors[i];
      SourceInfo info{};
      info.id = static_cast<int64_t>(reinterpret_cast<intptr_t>(m.handle));
      info.kind = SourceKind::Screen;
      info.width = static_cast<int>(m.rect.right - m.rect.left);
      info.height = static_cast<int>(m.rect.bottom - m.rect.top);
      info.primary = m.primary;
      if (!m.friendly_name.empty()) {
        info.title = std::format("Display {} ({})", i + 1, m.friendly_name);
      } else if (!m.device_name.empty()) {
        info.title = std::format("Display {} ({})", i + 1, m.device_name);
      } else {
        info.title = std::format("Display {}", i + 1);
      }
      sources.push_back(std::move(info));
    }
    return sources;
  }
  case SourceKind::Window: {
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
          auto &out = *reinterpret_cast<std::vector<SourceInfo> *>(param);
          if (!IsWindowVisible(hwnd) || is_excluded_shell_window(hwnd)) {
            return TRUE;
          }

          DWORD cloaked = 0;
          if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                              sizeof(cloaked))) &&
              cloaked != 0) {
            return TRUE;
          }

          const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
          if ((ex_style & WS_EX_TOOLWINDOW) != 0 &&
              (ex_style & WS_EX_APPWINDOW) == 0) {
            return TRUE;
          }

          std::string title = window_title_utf8(hwnd);
          if (title.empty()) {
            return TRUE;
          }

          RECT rect{};
          if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                           &rect, sizeof(rect)))) {
            if (!GetWindowRect(hwnd, &rect)) {
              return TRUE;
            }
          }

          const int width = static_cast<int>(rect.right - rect.left);
          const int height = static_cast<int>(rect.bottom - rect.top);
          if (!IsIconic(hwnd) && (width <= 0 || height <= 0)) {
            return TRUE;
          }

          DWORD raw_pid = 0;
          GetWindowThreadProcessId(hwnd, &raw_pid);

          const int64_t id =
              static_cast<int64_t>(reinterpret_cast<intptr_t>(hwnd));
          SourceInfo info{};
          info.id = id;
          info.kind = SourceKind::Window;
          info.title = std::move(title);
          info.process_id =
              window_process(id).value_or(static_cast<uint32_t>(raw_pid));
          info.width = std::max(width, 0);
          info.height = std::max(height, 0);
          info.primary = false;
          out.push_back(std::move(info));
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&sources));
    return sources;
  }
  case SourceKind::Portal:
    return sources;
  }

  log_message(LogLevel::Error,
              std::format("windows::enumerate_sources: invalid source kind {}",
                          static_cast<int>(kind)));
  return sources;
}

std::optional<uint32_t> window_process(int64_t window_id) {
  const auto window = reinterpret_cast<HWND>(static_cast<intptr_t>(window_id));
  if (!window || !IsWindow(window)) {
    return std::nullopt;
  }
  DWORD pid = 0;
  if (GetWindowThreadProcessId(window, &pid) == 0 || pid == 0) {
    return std::nullopt;
  }
  if (is_application_frame_host(pid)) {
    const auto app_pid = find_core_window_process(window, pid);
    if (!app_pid) {
      return std::nullopt;
    }
    pid = *app_pid;
  }
  return resolve_app_root_process(pid);
}

std::expected<DesktopThumbnail, std::string>
capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size) {
  if (kind == SourceKind::Portal) {
    return std::unexpected("Portal thumbnails are not supported on Windows");
  }

  CaptureConfig cfg{};
  cfg.kind = kind;
  cfg.source_id = source_id;
  cfg.max_size = max_size;
  cfg.allow_gpu_output = false;
  cfg.windows.method = WindowsMethod::Gdi;
  cfg.windows.capture_cursor = false;
  cfg.windows.enable_subwindow_compose = false;

  GdiBackend gdi;
  auto started = gdi.start(cfg);
  if (!started) {
    return std::unexpected(started.error());
  }

  auto polled = gdi.poll();
  gdi.stop();

  if (polled.status != PollStatus::Frame || !polled.frame) {
    return std::unexpected(polled.message.empty()
                               ? "failed to capture thumbnail frame"
                               : polled.message);
  }

  const auto *cpu = std::get_if<CpuBgraSurface>(&polled.frame->surface);
  if (!cpu || !cpu->data) {
    return std::unexpected("thumbnail capture did not produce CPU BGRA frame");
  }

  const auto total_bytes =
      checked_bgra_bytes(cpu->width, cpu->height, cpu->stride);
  if (!total_bytes) {
    return std::unexpected("thumbnail buffer size overflow");
  }

  DesktopThumbnail thumb{};
  thumb.width = cpu->width;
  thumb.height = cpu->height;
  thumb.stride = cpu->stride;
  thumb.bgra.assign(cpu->data, cpu->data + *total_bytes);
  return thumb;
}

} // namespace dcapture::windows
