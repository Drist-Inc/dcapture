#include "backends/windows/wgc_backend.hpp"

#include "backends/windows/hybrid_gpu.hpp"
#include "backends/windows/lock_probe.hpp"
#include "backends/windows/subwindow_compose.hpp"
#include "dcapture/platform/windows.hpp"

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <roapi.h>
#include <roerrorapi.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <limits>
#include <mutex>
#include <utility>

namespace dcapture::windows {

using Microsoft::WRL::ComPtr;
namespace WGC = ABI::Windows::Graphics::Capture;
using ABI::Windows::Foundation::IClosable;
using ABI::Windows::Graphics::SizeInt32;

namespace {

constexpr auto kPixelFormat = ABI::Windows::Graphics::DirectX::
    DirectXPixelFormat::DirectXPixelFormat_B8G8R8A8UIntNormalized;
constexpr INT32 kPoolBuffers = 8;
constexpr int kMaxDirectInFlight = 4;
constexpr size_t kCopyPoolSlots = 4;
constexpr LONGLONG kMaxWaitTicks100Ns = 24LL * 3600LL * 10'000'000LL;

template <typename T, size_t N>
HRESULT activation_factory(const wchar_t (&class_name)[N], ComPtr<T> &factory) {
  Microsoft::WRL::Wrappers::HStringReference id(class_name);
  return RoGetActivationFactory(id.Get(), IID_PPV_ARGS(&factory));
}

template <typename T>
void close_winrt_object(const ComPtr<T> &object) noexcept {
  if (!object) {
    return;
  }
  ComPtr<IClosable> closable;
  if (SUCCEEDED(object.As(&closable)) && closable) {
    closable->Close();
  }
}

struct ScopedWgcFrameCloser final {
  explicit ScopedWgcFrameCloser(
      ComPtr<WGC::IDirect3D11CaptureFrame> &value) noexcept
      : frame(value) {}

  ~ScopedWgcFrameCloser() {
    if (armed && frame) {
      close_winrt_object(frame);
    }
  }

  void disarm() noexcept { armed = false; }

  ScopedWgcFrameCloser(const ScopedWgcFrameCloser &) = delete;
  ScopedWgcFrameCloser &operator=(const ScopedWgcFrameCloser &) = delete;

  ComPtr<WGC::IDirect3D11CaptureFrame> &frame;
  bool armed = true;
};

struct FrameSignal final {
  FrameSignal() noexcept
      : frame_event(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
        wake_event(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
        timer(CreateWaitableTimerExW(nullptr, nullptr,
                                     CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS)) {
    if (!timer) {
      timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
  }

  ~FrameSignal() {
    if (timer) {
      CloseHandle(timer);
    }
    if (wake_event) {
      CloseHandle(wake_event);
    }
    if (frame_event) {
      CloseHandle(frame_event);
    }
  }

  FrameSignal(const FrameSignal &) = delete;
  FrameSignal &operator=(const FrameSignal &) = delete;

  [[nodiscard]] bool ready() const noexcept {
    return frame_event != nullptr && wake_event != nullptr;
  }

  void signal_frame() const noexcept {
    if (frame_event) {
      SetEvent(frame_event);
    }
  }

  void signal_wake() const noexcept {
    if (wake_event) {
      SetEvent(wake_event);
    }
  }

  void reset_frame() const noexcept {
    if (frame_event) {
      ResetEvent(frame_event);
    }
  }

  // Returns true if woken early by frame arrival or wake(), false on deadline
  // timeout.
  bool wait_until(TimePoint deadline) const noexcept {
    if (!ready()) {
      return false;
    }

    for (;;) {
      const auto remaining = deadline - Clock::now();
      if (remaining <= Duration::zero()) {
        return false;
      }

      if (timer) {
        const auto ticks =
            std::chrono::duration_cast<
                std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>>(
                remaining)
                .count();
        LARGE_INTEGER due{};
        due.QuadPart = -std::clamp<LONGLONG>(ticks, 1, kMaxWaitTicks100Ns);
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
          const HANDLE handles[3] = {wake_event, frame_event, timer};
          const DWORD result =
              WaitForMultipleObjects(3, handles, FALSE, INFINITE);
          if (result == WAIT_OBJECT_0 || result == WAIT_OBJECT_0 + 1) {
            CancelWaitableTimer(timer);
            return true;
          }
          if (result == WAIT_OBJECT_0 + 2) {
            continue;
          }
          return false;
        }
      }

      const auto ms =
          std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
      const DWORD wait_ms = static_cast<DWORD>(std::min<int64_t>(
          ms, static_cast<int64_t>(std::numeric_limits<DWORD>::max() - 1)));
      const HANDLE handles[2] = {wake_event, frame_event};
      const DWORD result = WaitForMultipleObjects(2, handles, FALSE, wait_ms);
      if (result == WAIT_OBJECT_0 || result == WAIT_OBJECT_0 + 1) {
        return true;
      }
      if (result != WAIT_TIMEOUT) {
        return false;
      }
    }
  }

  HANDLE frame_event = nullptr;
  HANDLE wake_event = nullptr;
  HANDLE timer = nullptr;
};

class AgileFrameArrivedHandler final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          ABI::Windows::Foundation::ITypedEventHandler<
              WGC::Direct3D11CaptureFramePool *, IInspectable *>,
          IAgileObject> {
public:
  explicit AgileFrameArrivedHandler(std::shared_ptr<FrameSignal> signal)
      : signal_(std::move(signal)) {}

  IFACEMETHODIMP Invoke(WGC::IDirect3D11CaptureFramePool *,
                        IInspectable *) override {
    if (signal_) {
      signal_->signal_frame();
    }
    return S_OK;
  }

private:
  std::shared_ptr<FrameSignal> signal_;
};

class AgileItemClosedHandler final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          ABI::Windows::Foundation::ITypedEventHandler<
              WGC::GraphicsCaptureItem *, IInspectable *>,
          IAgileObject> {
public:
  AgileItemClosedHandler(std::shared_ptr<std::atomic<bool>> closed,
                         std::shared_ptr<FrameSignal> signal)
      : closed_(std::move(closed)), signal_(std::move(signal)) {}

  IFACEMETHODIMP Invoke(WGC::IGraphicsCaptureItem *, IInspectable *) override {
    if (closed_) {
      closed_->store(true, std::memory_order_release);
    }
    if (signal_) {
      signal_->signal_frame();
    }
    return S_OK;
  }

private:
  std::shared_ptr<std::atomic<bool>> closed_;
  std::shared_ptr<FrameSignal> signal_;
};

struct DirectFrameLease final {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<WGC::IDirect3D11CaptureFrame> capture_frame;
  std::shared_ptr<std::atomic<int>> in_flight;

  ~DirectFrameLease() {
    texture.Reset();
    close_winrt_object(capture_frame);
    capture_frame.Reset();
    device.Reset();
    if (in_flight) {
      in_flight->fetch_sub(1, std::memory_order_acq_rel);
    }
  }
};

bool is_device_lost_hr(HRESULT hr) noexcept {
  return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
         hr == DXGI_ERROR_DEVICE_HUNG ||
         hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR || hr == RO_E_CLOSED;
}

bool get_window_capture_rect(HWND hwnd, RECT &out_rect) noexcept {
  const detail::ScopedPerMonitorDpiContext dpi_guard;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                      &out_rect, sizeof(out_rect))) &&
      out_rect.right > out_rect.left && out_rect.bottom > out_rect.top) {
    return true;
  }
  if (GetWindowRect(hwnd, &out_rect) && out_rect.right > out_rect.left &&
      out_rect.bottom > out_rect.top) {
    return true;
  }
  return false;
}

std::expected<ComPtr<WGC::IGraphicsCaptureItem>, std::string>
create_capture_item(SourceKind kind, int64_t source_id, HMONITOR *out_monitor,
                    HWND *out_hwnd) {
  ComPtr<IGraphicsCaptureItemInterop> interop;
  HRESULT hr = activation_factory(
      RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem, interop);
  if (FAILED(hr) || !interop) {
    return std::unexpected(
        detail::describe_hr("GraphicsCaptureItem interop factory", hr));
  }

  ComPtr<WGC::IGraphicsCaptureItem> item;
  switch (kind) {
  case SourceKind::Screen: {
    const auto monitor = detail::resolve_monitor(source_id);
    if (!monitor) {
      return std::unexpected("target monitor was not found");
    }
    if (out_monitor) {
      *out_monitor = monitor->handle;
    }
    hr = interop->CreateForMonitor(monitor->handle, IID_PPV_ARGS(&item));
    break;
  }
  case SourceKind::Window: {
    const auto hwnd = reinterpret_cast<HWND>(static_cast<intptr_t>(source_id));
    if (!hwnd || !IsWindow(hwnd)) {
      return std::unexpected("target window handle is invalid");
    }
    if (out_hwnd) {
      *out_hwnd = hwnd;
    }
    hr = interop->CreateForWindow(hwnd, IID_PPV_ARGS(&item));
    break;
  }
  case SourceKind::Portal:
    return std::unexpected("Portal capture is not supported on Windows");
  }

  if (FAILED(hr) || !item) {
    return std::unexpected(
        detail::describe_hr("CreateForMonitor/CreateForWindow", hr));
  }
  return item;
}

} // namespace

struct WgcBackend::Impl final {
  enum class Route : uint8_t {
    Direct,
    Copy,
  };

  ~Impl() { stop(); }

  std::expected<void, std::string> start(const CaptureConfig &cfg);
  void stop() noexcept;
  PollResult poll();
  bool wait_for_frame(TimePoint deadline) noexcept;
  void wake() noexcept;
  [[nodiscard]] bool is_target_hidden() const noexcept;

  PollResult process_frame(ComPtr<WGC::IDirect3D11CaptureFrame> captured);
  PollResult output_direct(ComPtr<WGC::IDirect3D11CaptureFrame> captured,
                           ComPtr<ID3D11Texture2D> source,
                           const D3D11_TEXTURE2D_DESC &desc, int width,
                           int height, FrameTiming timing);
  PollResult output_copy(ID3D11Texture2D &source, DXGI_FORMAT format, int width,
                         int height, FrameTiming timing);
  PollResult output_scaled_gpu(ID3D11Texture2D &source, DXGI_FORMAT format,
                               int src_w, int src_h, FrameSize target,
                               FrameTiming timing);
  PollResult output_cpu(ID3D11Texture2D &source, int width, int height,
                        FrameSize target, FrameTiming timing,
                        bool compose_subwindows);
  PollResult output_composed_gpu(ID3D11Texture2D &source, int width, int height,
                                 FrameSize target, FrameTiming timing);

  CaptureConfig config{};
  bool started = false;
  bool gpu_output = true;
  Route route = Route::Direct;
  HMONITOR target_monitor = nullptr;
  HWND target_hwnd = nullptr;
  uint64_t capture_luid = 0;
  uint64_t sequence = 0;

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>
      direct3d_device;
  ComPtr<WGC::IGraphicsCaptureItem> item;
  ComPtr<WGC::IDirect3D11CaptureFramePool> frame_pool;
  ComPtr<WGC::IGraphicsCaptureSession> session;
  EventRegistrationToken frame_arrived_token{};
  EventRegistrationToken closed_token{};
  SizeInt32 pool_size{};

  mutable std::mutex signal_mutex;
  std::shared_ptr<FrameSignal> frame_signal;
  std::shared_ptr<std::atomic<bool>> closed;
  std::shared_ptr<std::atomic<int>> direct_in_flight;

  std::shared_ptr<detail::D3d11TexturePool> copy_pool;
  std::shared_ptr<detail::D3d11TexturePool> compose_upload_pool;
  detail::StagingReadback readback;
  detail::D3d11BgraScaler gpu_scaler;
  HybridGpuBridge hybrid_bridge;
};

std::expected<void, std::string>
WgcBackend::Impl::start(const CaptureConfig &cfg) {
  stop();

  if (cfg.kind == SourceKind::Portal) {
    return std::unexpected("WGC does not support Portal sources");
  }

  detail::ensure_com_mta();
  if (!wgc_supported()) {
    return std::unexpected(
        "Windows Graphics Capture is not supported on this OS");
  }

  config = cfg;
  config.max_fps = clamp_fps(cfg.max_fps);
  gpu_output = cfg.allow_gpu_output;
  route = Route::Direct;
  sequence = 0;

  HMONITOR monitor = nullptr;
  HWND hwnd = nullptr;
  auto created_item =
      create_capture_item(config.kind, config.source_id, &monitor, &hwnd);
  if (!created_item) {
    return std::unexpected(created_item.error());
  }
  target_monitor = monitor;
  target_hwnd = hwnd;

  if (config.windows.d3d11_device) {
    auto validated =
        detail::validate_caller_d3d11_device(config.windows.d3d11_device);
    if (!validated) {
      return std::unexpected(validated.error());
    }
    device = std::move(*validated);
  } else if (target_monitor) {
    auto mon_dev =
        detail::create_d3d11_device_for_monitor(target_monitor, nullptr);
    if (mon_dev) {
      device = std::move(*mon_dev);
    } else {
      auto fallback_dev = detail::create_d3d11_device_for_luid(0);
      if (!fallback_dev) {
        return std::unexpected(fallback_dev.error());
      }
      device = std::move(*fallback_dev);
    }
  } else {
    auto created_dev = detail::create_d3d11_device_for_luid(0);
    if (!created_dev) {
      return std::unexpected(created_dev.error());
    }
    device = std::move(*created_dev);
  }

  device->GetImmediateContext(&context);
  if (!context) {
    stop();
    return std::unexpected("failed to acquire ID3D11DeviceContext");
  }

  capture_luid = query_device_luid(device.Get());

  if (gpu_output && config.windows.enable_hybrid_gpu &&
      config.windows.preferred_adapter_luid != 0 && capture_luid != 0 &&
      capture_luid != config.windows.preferred_adapter_luid) {
    auto bridge_ok =
        hybrid_bridge.initialize(device, config.windows.preferred_adapter_luid);
    if (!bridge_ok) {
      log_message(LogLevel::Warning,
                  std::format("WgcBackend: HybridGpuBridge unavailable ({}); "
                              "continuing on capture adapter",
                              bridge_ok.error()));
    }
  }

  ComPtr<IDXGIDevice> dxgi_device;
  HRESULT hr = device.As(&dxgi_device);
  if (FAILED(hr) || !dxgi_device) {
    stop();
    return std::unexpected(
        detail::describe_hr("QueryInterface(IDXGIDevice)", hr));
  }

  ComPtr<IInspectable> inspectable;
  hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), &inspectable);
  if (FAILED(hr) || !inspectable) {
    stop();
    return std::unexpected(
        detail::describe_hr("CreateDirect3D11DeviceFromDXGIDevice", hr));
  }
  hr = inspectable.As(&direct3d_device);
  if (FAILED(hr) || !direct3d_device) {
    stop();
    return std::unexpected(
        detail::describe_hr("QueryInterface(IDirect3DDevice)", hr));
  }

  item = std::move(*created_item);
  hr = item->get_Size(&pool_size);
  if (FAILED(hr) || pool_size.Width <= 0 || pool_size.Height <= 0) {
    stop();
    return std::unexpected(
        detail::describe_hr("IGraphicsCaptureItem::get_Size", hr));
  }

  ComPtr<WGC::IDirect3D11CaptureFramePoolStatics> statics;
  hr = activation_factory(
      RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool,
      statics);
  ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> statics2;
  if (SUCCEEDED(hr) && statics) {
    hr = statics.As(&statics2);
  }
  if (FAILED(hr) || !statics2) {
    stop();
    return std::unexpected(
        detail::describe_hr("IDirect3D11CaptureFramePoolStatics2", hr));
  }

  hr = statics2->CreateFreeThreaded(direct3d_device.Get(), kPixelFormat,
                                    kPoolBuffers, pool_size, &frame_pool);
  if (FAILED(hr) || !frame_pool) {
    stop();
    return std::unexpected(detail::describe_hr("CreateFreeThreaded", hr));
  }

  hr = frame_pool->CreateCaptureSession(item.Get(), &session);
  if (FAILED(hr) || !session) {
    stop();
    return std::unexpected(detail::describe_hr("CreateCaptureSession", hr));
  }

#if defined(                                                                   \
    ____x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession2_INTERFACE_DEFINED__)
  {
    ComPtr<WGC::IGraphicsCaptureSession2> session2;
    if (SUCCEEDED(session.As(&session2)) && session2) {
      session2->put_IsCursorCaptureEnabled(
          config.windows.capture_cursor ? TRUE : FALSE);
    }
  }
#endif

#if defined(                                                                   \
    ____x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession3_INTERFACE_DEFINED__)
  {
    ComPtr<WGC::IGraphicsCaptureSession3> session3;
    if (SUCCEEDED(session.As(&session3)) && session3) {
      session3->put_IsBorderRequired(config.windows.hide_border ? FALSE : TRUE);
    }
  }
#endif

#if defined(                                                                   \
    ____x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession5_INTERFACE_DEFINED__)
  {
    constexpr int64_t kWgcMinUpdateInterval100Ns = 10'000; // 1 ms in 100 ns units
    ComPtr<WGC::IGraphicsCaptureSession5> session5;
    if (SUCCEEDED(session.As(&session5)) && session5) {
      ABI::Windows::Foundation::TimeSpan interval{};
      interval.Duration = kWgcMinUpdateInterval100Ns;
      const HRESULT interval_hr = session5->put_MinUpdateInterval(interval);
      if (FAILED(interval_hr)) {
        log_message(
            LogLevel::Warning,
            detail::describe_hr("WgcBackend MinUpdateInterval", interval_hr));
      }
    }
  }
#endif

  auto local_signal = std::make_shared<FrameSignal>();
  if (!local_signal->ready()) {
    const DWORD err = GetLastError();
    stop();
    return std::unexpected(detail::describe_hr("CreateEventW(FrameSignal)",
                                               HRESULT_FROM_WIN32(err)));
  }
  auto local_closed = std::make_shared<std::atomic<bool>>(false);
  auto local_in_flight = std::make_shared<std::atomic<int>>(0);

  auto arrived_handler =
      Microsoft::WRL::Make<AgileFrameArrivedHandler>(local_signal);
  if (!arrived_handler) {
    stop();
    return std::unexpected("failed to allocate AgileFrameArrivedHandler");
  }
  hr =
      frame_pool->add_FrameArrived(arrived_handler.Get(), &frame_arrived_token);
  if (FAILED(hr)) {
    stop();
    return std::unexpected(detail::describe_hr("add_FrameArrived", hr));
  }

  auto closed_handler =
      Microsoft::WRL::Make<AgileItemClosedHandler>(local_closed, local_signal);
  if (!closed_handler) {
    stop();
    return std::unexpected("failed to allocate AgileItemClosedHandler");
  }
  hr = item->add_Closed(closed_handler.Get(), &closed_token);
  if (FAILED(hr)) {
    stop();
    return std::unexpected(detail::describe_hr("add_Closed", hr));
  }

  {
    std::scoped_lock lock(signal_mutex);
    frame_signal = std::move(local_signal);
    closed = std::move(local_closed);
    direct_in_flight = std::move(local_in_flight);
  }

  hr = session->StartCapture();
  if (FAILED(hr)) {
    stop();
    return std::unexpected(detail::describe_hr("StartCapture", hr));
  }

  started = true;
  return {};
}

void WgcBackend::Impl::stop() noexcept {
  std::shared_ptr<FrameSignal> old_signal;
  {
    std::scoped_lock lock(signal_mutex);
    old_signal = std::move(frame_signal);
    closed.reset();
    direct_in_flight.reset();
  }
  if (old_signal) {
    old_signal->signal_wake();
  }

  if (frame_pool && frame_arrived_token.value != 0) {
    frame_pool->remove_FrameArrived(frame_arrived_token);
    frame_arrived_token.value = 0;
  }
  if (item && closed_token.value != 0) {
    item->remove_Closed(closed_token);
    closed_token.value = 0;
  }

  close_winrt_object(session);
  close_winrt_object(frame_pool);

  session.Reset();
  frame_pool.Reset();
  item.Reset();
  direct3d_device.Reset();

  hybrid_bridge.reset();
  gpu_scaler.reset();
  copy_pool.reset();
  compose_upload_pool.reset();
  readback.reset();
  context.Reset();
  device.Reset();

  pool_size = {};
  target_monitor = nullptr;
  target_hwnd = nullptr;
  capture_luid = 0;
  started = false;
}

bool WgcBackend::Impl::wait_for_frame(TimePoint deadline) noexcept {
  std::shared_ptr<FrameSignal> sig;
  std::shared_ptr<std::atomic<bool>> closed_flag;
  {
    std::scoped_lock lock(signal_mutex);
    sig = frame_signal;
    closed_flag = closed;
  }
  if (!sig || !sig->ready()) {
    return false;
  }
  if (closed_flag && closed_flag->load(std::memory_order_acquire)) {
    return true;
  }
  return sig->wait_until(deadline);
}

void WgcBackend::Impl::wake() noexcept {
  std::shared_ptr<FrameSignal> sig;
  {
    std::scoped_lock lock(signal_mutex);
    sig = frame_signal;
  }
  if (sig) {
    sig->signal_wake();
  }
}

bool WgcBackend::Impl::is_target_hidden() const noexcept {
  if (!started || config.kind != SourceKind::Window) {
    return false;
  }
  return is_window_hidden_or_cloaked(config.source_id);
}

PollResult WgcBackend::Impl::poll() {
  if (!started || !device || !frame_pool) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "WgcBackend is not started", false};
  }

  if (is_secure_desktop_active()) {
    return PollResult{PollStatus::SecureDesktop, std::nullopt,
                      "secure desktop active", false};
  }

  if (config.kind == SourceKind::Window &&
      (!target_hwnd || !IsWindow(target_hwnd))) {
    return PollResult{PollStatus::Ended, std::nullopt, "target window closed",
                      false};
  }

  std::shared_ptr<FrameSignal> sig;
  std::shared_ptr<std::atomic<bool>> closed_flag;
  {
    std::scoped_lock lock(signal_mutex);
    sig = frame_signal;
    closed_flag = closed;
  }

  if (closed_flag && closed_flag->load(std::memory_order_acquire)) {
    const PollStatus status = config.kind == SourceKind::Window
                                  ? PollStatus::Ended
                                  : PollStatus::DeviceLost;
    return PollResult{status, std::nullopt, "WGC capture item closed", false};
  }

  const HRESULT removed_reason = device->GetDeviceRemovedReason();
  if (FAILED(removed_reason)) {
    return PollResult{
        PollStatus::DeviceLost, std::nullopt,
        detail::describe_hr("GetDeviceRemovedReason", removed_reason), false};
  }

  if (sig) {
    sig->reset_frame();
  }

  ComPtr<WGC::IDirect3D11CaptureFrame> latest;
  for (;;) {
    ComPtr<WGC::IDirect3D11CaptureFrame> next;
    const HRESULT hr = frame_pool->TryGetNextFrame(&next);
    if (FAILED(hr)) {
      close_winrt_object(latest);
      const PollStatus status =
          is_device_lost_hr(hr) ? PollStatus::DeviceLost : PollStatus::Failed;
      return PollResult{status, std::nullopt,
                        detail::describe_hr("TryGetNextFrame", hr), false};
    }
    if (!next) {
      break;
    }
    if (latest) {
      close_winrt_object(latest);
    }
    latest = std::move(next);
  }

  if (!latest) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }

  return process_frame(std::move(latest));
}

PollResult
WgcBackend::Impl::process_frame(ComPtr<WGC::IDirect3D11CaptureFrame> captured) {
  ScopedWgcFrameCloser frame_closer(captured);

  FrameTiming timing{};
  ABI::Windows::Foundation::TimeSpan rel_time{};
  if (SUCCEEDED(captured->get_SystemRelativeTime(&rel_time))) {
    timing.capture_ts_us = detail::qpc_100ns_to_us(rel_time.Duration);
  }
  timing.arrival_ts_us = detail::qpc_now_us();
  if (timing.capture_ts_us == 0) {
    timing.capture_ts_us = timing.arrival_ts_us;
  }

  SizeInt32 content{};
  if (FAILED(captured->get_ContentSize(&content)) || content.Width <= 0 ||
      content.Height <= 0) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }
  if (content.Width > kMaxFrameDimension ||
      content.Height > kMaxFrameDimension) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "WGC content size exceeds maximum", false};
  }

  ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surface;
  ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>
      access;
  ComPtr<ID3D11Texture2D> source;
  if (FAILED(captured->get_Surface(&surface)) || !surface ||
      FAILED(surface.As(&access)) || !access ||
      FAILED(access->GetInterface(IID_PPV_ARGS(&source))) || !source) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }

  D3D11_TEXTURE2D_DESC desc{};
  source->GetDesc(&desc);

  if (content.Width != pool_size.Width || content.Height != pool_size.Height) {
    const bool grew_beyond_surface =
        content.Width > static_cast<INT32>(desc.Width) ||
        content.Height > static_cast<INT32>(desc.Height);
    if (grew_beyond_surface) {
      // Release the clipped frame before recreating the frame pool so drivers
      // never reject Recreate while holding an outdated surface lease.
      source.Reset();
      access.Reset();
      surface.Reset();
      close_winrt_object(captured);
      captured.Reset();
      frame_closer.disarm();
    }

    const HRESULT hr = frame_pool->Recreate(direct3d_device.Get(), kPixelFormat,
                                            kPoolBuffers, content);
    if (FAILED(hr)) {
      if (config.kind == SourceKind::Window &&
          (!target_hwnd || !IsWindow(target_hwnd))) {
        return PollResult{PollStatus::Ended, std::nullopt,
                          "target window closed during resize", false};
      }
      if (config.kind == SourceKind::Window &&
          is_window_hidden_or_cloaked(config.source_id)) {
        return PollResult{PollStatus::Paused, std::nullopt,
                          "target window hidden during resize", false};
      }
      // Treat transient Recreate failures during rapid resize as DeviceLost so
      // CaptureSession cleanly restarts WGC instead of permanently terminating.
      return PollResult{
          PollStatus::DeviceLost, std::nullopt,
          detail::describe_hr("Direct3D11CaptureFramePool::Recreate", hr),
          false};
    }
    pool_size = content;

    // If the target grew beyond the acquired surface, discard this clipped
    // frame and wait for the next frame from the resized pool.
    if (grew_beyond_surface) {
      return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
    }
  }

  const int width = std::min<int>(content.Width, static_cast<int>(desc.Width));
  const int height =
      std::min<int>(content.Height, static_cast<int>(desc.Height));
  if (width <= 0 || height <= 0 || width > kMaxFrameDimension ||
      height > kMaxFrameDimension) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }

  const FrameSize target =
      detail::compute_bounded_size(width, height, config.max_size);
  if (target.empty()) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "WGC bounded target size is empty", false};
  }

  const bool need_subwindow_compose = config.kind == SourceKind::Window &&
                                      config.windows.enable_subwindow_compose &&
                                      target_hwnd &&
                                      has_visible_subwindows(target_hwnd);

  if (!gpu_output) {
    return output_cpu(*source.Get(), width, height, target, timing,
                      need_subwindow_compose);
  }

  if (need_subwindow_compose) {
    return output_composed_gpu(*source.Get(), width, height, target, timing);
  }

  if (target.width != width || target.height != height) {
    return output_scaled_gpu(*source.Get(), desc.Format, width, height, target,
                             timing);
  }

  if (hybrid_bridge.active()) {
    auto bridged =
        hybrid_bridge.transfer(*source.Get(), width, height, desc.Format);
    if (!bridged) {
      if (FAILED(device->GetDeviceRemovedReason())) {
        return PollResult{PollStatus::DeviceLost, std::nullopt, bridged.error(),
                          false};
      }
      log_message(LogLevel::Warning,
                  std::format("WgcBackend: HybridGpuBridge transfer failed "
                              "({}); falling back to capture GPU",
                              bridged.error()));
      hybrid_bridge.reset();
    } else if (!bridged->has_value()) {
      return PollResult{PollStatus::NoFrame, std::nullopt,
                        "hybrid GPU bridge slots busy", false};
    } else {
      auto &out = **bridged;
      CapturedFrame frame{};
      frame.surface = out.surface;
      frame.timing = timing;
      frame.color_space = ColorSpace::Srgb;
      frame.sequence = ++sequence;
      frame.keep_alive = std::move(out.keep_alive);
      return PollResult{PollStatus::Frame, std::move(frame), {}, false};
    }
  }

  if (route == Route::Direct &&
      (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) {
    route = Route::Copy;
  }

  switch (route) {
  case Route::Direct: {
    if (direct_in_flight && direct_in_flight->load(std::memory_order_acquire) <
                                kMaxDirectInFlight) {
      frame_closer.disarm();
      return output_direct(std::move(captured), std::move(source), desc, width,
                           height, timing);
    }
    return output_copy(*source.Get(), desc.Format, width, height, timing);
  }
  case Route::Copy:
    return output_copy(*source.Get(), desc.Format, width, height, timing);
  }

  log_message(LogLevel::Error, std::format("WgcBackend: invalid route {}",
                                           static_cast<int>(route)));
  return PollResult{PollStatus::Failed, std::nullopt,
                    "invalid WGC capture route", false};
}

PollResult
WgcBackend::Impl::output_direct(ComPtr<WGC::IDirect3D11CaptureFrame> captured,
                                ComPtr<ID3D11Texture2D> source,
                                const D3D11_TEXTURE2D_DESC &desc, int width,
                                int height, FrameTiming timing) {
  auto lease = std::make_shared<DirectFrameLease>();
  lease->device = device;
  lease->texture = source;
  lease->capture_frame = std::move(captured);
  lease->in_flight = direct_in_flight;
  if (lease->in_flight) {
    lease->in_flight->fetch_add(1, std::memory_order_acq_rel);
  }

  D3d11Surface surf{};
  surf.device = device.Get();
  surf.texture = source.Get();
  surf.adapter_luid = capture_luid;
  surf.dxgi_format = static_cast<uint32_t>(desc.Format);
  surf.width = static_cast<int>(desc.Width);
  surf.height = static_cast<int>(desc.Height);
  surf.content = Rect{0, 0, width, height};
  surf.is_nv12 = (desc.Format == DXGI_FORMAT_NV12);

  CapturedFrame frame{};
  frame.surface = surf;
  frame.timing = timing;
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(lease);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

PollResult WgcBackend::Impl::output_copy(ID3D11Texture2D &source,
                                         DXGI_FORMAT format, int width,
                                         int height, FrameTiming timing) {
  if (!copy_pool || copy_pool->device() != device.Get() ||
      copy_pool->width() != width || copy_pool->height() != height ||
      copy_pool->format() != format) {
    auto created = detail::D3d11TexturePool::create(device, width, height,
                                                    format, kCopyPoolSlots);
    if (!created) {
      const bool lost = FAILED(device->GetDeviceRemovedReason());
      return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                        std::nullopt, created.error(), false};
    }
    copy_pool = std::move(*created);
  }

  auto lease = copy_pool->acquire();
  if (!lease) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "WGC copy pool slots busy", false};
  }

  const D3D11_BOX box{
      0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
  context->CopySubresourceRegion(lease->texture.Get(), 0, 0, 0, 0, &source, 0,
                                 &box);

  D3d11Surface surf{};
  surf.device = lease->device.Get();
  surf.texture = lease->texture.Get();
  surf.adapter_luid = copy_pool->adapter_luid();
  surf.dxgi_format = static_cast<uint32_t>(format);
  surf.width = width;
  surf.height = height;
  surf.content = Rect{0, 0, width, height};
  surf.is_nv12 = (format == DXGI_FORMAT_NV12);

  CapturedFrame frame{};
  frame.surface = surf;
  frame.timing = timing;
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(lease->keep_alive);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

PollResult WgcBackend::Impl::output_scaled_gpu(ID3D11Texture2D &source,
                                               DXGI_FORMAT format, int src_w,
                                               int src_h, FrameSize target,
                                               FrameTiming timing) {
  auto scaled = gpu_scaler.scale(device, *context.Get(), source, src_w, src_h,
                                 target.width, target.height, format);
  if (!scaled) {
    const bool lost = FAILED(device->GetDeviceRemovedReason());
    return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                      std::nullopt, scaled.error(), false};
  }
  if (!scaled->has_value()) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "WGC scaler pool slots busy", false};
  }

  auto &scaled_lease = **scaled;
  if (hybrid_bridge.active()) {
    auto bridged = hybrid_bridge.transfer(*scaled_lease.texture.Get(),
                                          target.width, target.height, format);
    if (!bridged) {
      if (FAILED(device->GetDeviceRemovedReason())) {
        return PollResult{PollStatus::DeviceLost, std::nullopt, bridged.error(),
                          false};
      }
      log_message(LogLevel::Warning,
                  std::format("WgcBackend: HybridGpuBridge transfer failed "
                              "({}); falling back to capture GPU",
                              bridged.error()));
      hybrid_bridge.reset();
    } else if (!bridged->has_value()) {
      return PollResult{PollStatus::NoFrame, std::nullopt,
                        "hybrid GPU bridge slots busy", false};
    } else {
      auto &out = **bridged;
      CapturedFrame frame{};
      frame.surface = out.surface;
      frame.timing = timing;
      frame.color_space = ColorSpace::Srgb;
      frame.sequence = ++sequence;
      frame.keep_alive = std::move(out.keep_alive);
      return PollResult{PollStatus::Frame, std::move(frame), {}, false};
    }
  }

  D3d11Surface surf{};
  surf.device = scaled_lease.device.Get();
  surf.texture = scaled_lease.texture.Get();
  surf.adapter_luid = capture_luid;
  surf.dxgi_format = static_cast<uint32_t>(format);
  surf.width = target.width;
  surf.height = target.height;
  surf.content = Rect{0, 0, target.width, target.height};
  surf.is_nv12 = (format == DXGI_FORMAT_NV12);

  CapturedFrame frame{};
  frame.surface = surf;
  frame.timing = timing;
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(scaled_lease.keep_alive);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

PollResult WgcBackend::Impl::output_cpu(ID3D11Texture2D &source, int width,
                                        int height, FrameSize target,
                                        FrameTiming timing,
                                        bool compose_subwindows) {
  auto buffer =
      readback.read_bgra(*device.Get(), *context.Get(), source, width, height);
  if (!buffer) {
    const bool lost = FAILED(device->GetDeviceRemovedReason());
    return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                      std::nullopt, buffer.error(), false};
  }

  const int src_stride = width * 4;
  if (compose_subwindows && target_hwnd) {
    RECT target_rect{};
    if (get_window_capture_rect(target_hwnd, target_rect)) {
      compose_subwindows_bgra(target_hwnd, target_rect, (*buffer)->data(),
                              width, height, src_stride);
    }
  }

  std::shared_ptr<std::vector<uint8_t>> out_buf = std::move(*buffer);
  int out_w = width;
  int out_h = height;
  int out_stride = src_stride;

  if (target.width != width || target.height != height) {
    out_w = target.width;
    out_h = target.height;
    out_stride = out_w * 4;
    const auto out_bytes = checked_bgra_bytes(out_w, out_h, out_stride);
    if (!out_bytes) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "WGC CPU scale buffer overflow", false};
    }
    auto scaled = std::make_shared<std::vector<uint8_t>>(*out_bytes);
    if (!detail::resample_bgra(out_buf->data(), width, height, src_stride,
                               scaled->data(), out_w, out_h, out_stride)) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "WGC CPU scale resample failed", false};
    }
    out_buf = std::move(scaled);
  }

  CpuBgraSurface cpu{};
  cpu.data = out_buf->data();
  cpu.stride = out_stride;
  cpu.width = out_w;
  cpu.height = out_h;

  CapturedFrame frame{};
  frame.surface = cpu;
  frame.timing = timing;
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(out_buf);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

PollResult WgcBackend::Impl::output_composed_gpu(ID3D11Texture2D &source,
                                                 int width, int height,
                                                 FrameSize target,
                                                 FrameTiming timing) {
  auto buffer =
      readback.read_bgra(*device.Get(), *context.Get(), source, width, height);
  if (!buffer) {
    const bool lost = FAILED(device->GetDeviceRemovedReason());
    return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                      std::nullopt, buffer.error(), false};
  }

  const int src_stride = width * 4;
  RECT target_rect{};
  if (target_hwnd && get_window_capture_rect(target_hwnd, target_rect)) {
    compose_subwindows_bgra(target_hwnd, target_rect, (*buffer)->data(), width,
                            height, src_stride);
  }

  std::shared_ptr<std::vector<uint8_t>> upload_buf = std::move(*buffer);
  int upload_w = width;
  int upload_h = height;
  int upload_stride = src_stride;

  if (target.width != width || target.height != height) {
    upload_w = target.width;
    upload_h = target.height;
    upload_stride = upload_w * 4;
    const auto out_bytes =
        checked_bgra_bytes(upload_w, upload_h, upload_stride);
    if (!out_bytes) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "WGC composed GPU scale overflow", false};
    }
    auto scaled = std::make_shared<std::vector<uint8_t>>(*out_bytes);
    if (!detail::resample_bgra(upload_buf->data(), width, height, src_stride,
                               scaled->data(), upload_w, upload_h,
                               upload_stride)) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "WGC composed GPU scale failed", false};
    }
    upload_buf = std::move(scaled);
  }

  ComPtr<ID3D11Device> upload_device =
      hybrid_bridge.active()
          ? ComPtr<ID3D11Device>(hybrid_bridge.target_device())
          : device;
  ComPtr<ID3D11DeviceContext> upload_context;
  upload_device->GetImmediateContext(&upload_context);
  if (!upload_context) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "failed to get upload device context", false};
  }

  if (!compose_upload_pool ||
      compose_upload_pool->device() != upload_device.Get() ||
      compose_upload_pool->width() != upload_w ||
      compose_upload_pool->height() != upload_h) {
    auto created = detail::D3d11TexturePool::create(
        upload_device, upload_w, upload_h, DXGI_FORMAT_B8G8R8A8_UNORM,
        kCopyPoolSlots);
    if (!created) {
      return PollResult{PollStatus::Failed, std::nullopt, created.error(),
                        false};
    }
    compose_upload_pool = std::move(*created);
  }

  auto lease = compose_upload_pool->acquire();
  if (!lease) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "WGC compose upload pool busy", false};
  }

  upload_context->UpdateSubresource(lease->texture.Get(), 0, nullptr,
                                    upload_buf->data(),
                                    static_cast<UINT>(upload_stride), 0);

  D3d11Surface surf{};
  surf.device = lease->device.Get();
  surf.texture = lease->texture.Get();
  surf.adapter_luid = compose_upload_pool->adapter_luid();
  surf.dxgi_format = static_cast<uint32_t>(DXGI_FORMAT_B8G8R8A8_UNORM);
  surf.width = upload_w;
  surf.height = upload_h;
  surf.content = Rect{0, 0, upload_w, upload_h};
  surf.is_nv12 = false;

  CapturedFrame frame{};
  frame.surface = surf;
  frame.timing = timing;
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(lease->keep_alive);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

WgcBackend::WgcBackend() : impl_(std::make_unique<Impl>()) {}

WgcBackend::~WgcBackend() = default;

std::string_view WgcBackend::name() const noexcept { return "windows-wgc"; }

bool WgcBackend::is_gpu() const noexcept { return impl_->gpu_output; }

std::expected<void, std::string>
WgcBackend::start(const CaptureConfig &config) {
  return impl_->start(config);
}

void WgcBackend::stop() noexcept { impl_->stop(); }

PollResult WgcBackend::poll() { return impl_->poll(); }

bool WgcBackend::wait_for_frame(TimePoint deadline) noexcept {
  return impl_->wait_for_frame(deadline);
}

void WgcBackend::wake() noexcept { impl_->wake(); }

bool WgcBackend::is_target_hidden() const noexcept {
  return impl_->is_target_hidden();
}

} // namespace dcapture::windows
