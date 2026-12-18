#include "media/video/screen/windows/wgc_texture_capture.hpp"

#include "media/media_config.hpp"
#include "utils/log.hpp"
#include "utils/metrics.hpp"

#include "api/make_ref_counted.h"
#include "modules/desktop_capture/win/screen_capture_utils.h"
#include "rtc_base/logging.h"
#include "rtc_base/time_utils.h"

#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directX.direct3d11.interop.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <roapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <utility>

namespace driscord::media::detail {
    using Microsoft::WRL::ComPtr;
    namespace WGC = ABI::Windows::Graphics::Capture;
    using ABI::Windows::Foundation::IClosable;
    using ABI::Windows::Graphics::SizeInt32;

    namespace {
        constexpr auto kPixelFormat =
            ABI::Windows::Graphics::DirectX::DirectXPixelFormat::DirectXPixelFormat_B8G8R8A8UIntNormalized;
        constexpr INT32 kPoolBuffers = 8;

        struct FrameSignal final {
            FrameSignal() noexcept
                : handle(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
            ~FrameSignal() {
                if (handle)
                    CloseHandle(handle);
            }
            FrameSignal(const FrameSignal&) = delete;
            FrameSignal& operator=(const FrameSignal&) = delete;

            void signal() const noexcept {
                if (handle)
                    SetEvent(handle);
            }

            void reset() const noexcept {
                if (handle)
                    ResetEvent(handle);
            }

            HANDLE handle = nullptr;
        };

        class AgileFrameArrivedHandler final
            : public Microsoft::WRL::RuntimeClass<
                  Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                  ABI::Windows::Foundation::ITypedEventHandler<WGC::Direct3D11CaptureFramePool*, IInspectable*>,
                  IAgileObject> {
        public:
            explicit AgileFrameArrivedHandler(std::shared_ptr<FrameSignal> signal)
                : signal_(std::move(signal)) {}

            IFACEMETHODIMP Invoke(WGC::IDirect3D11CaptureFramePool*, IInspectable*) override {
                signal_->signal();
                return S_OK;
            }

        private:
            std::shared_ptr<FrameSignal> signal_;
        };

        class AgileItemClosedHandler final
            : public Microsoft::WRL::RuntimeClass<
                  Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                  ABI::Windows::Foundation::ITypedEventHandler<WGC::GraphicsCaptureItem*, IInspectable*>,
                  IAgileObject> {
        public:
            AgileItemClosedHandler(std::shared_ptr<std::atomic<bool>> closed, std::shared_ptr<FrameSignal> signal)
                : closed_(std::move(closed))
                , signal_(std::move(signal)) {}

            IFACEMETHODIMP Invoke(WGC::IGraphicsCaptureItem*, IInspectable*) override {
                closed_->store(true);
                signal_->signal();
                return S_OK;
            }

        private:
            std::shared_ptr<std::atomic<bool>> closed_;
            std::shared_ptr<FrameSignal> signal_;
        };

        bool screen_trace_enabled() {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(L"DRISCORD_SCREEN_TRACE", value, static_cast<DWORD>(std::size(value))) ==
                       1 &&
                   value[0] == L'1';
        }

        bool soft_realtime_trace_enabled() {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(L"DRISCORD_SCREEN_TRACE_GPU_SOFT_REALTIME",
                                           value,
                                           static_cast<DWORD>(std::size(value))) == 1 &&
                   value[0] == L'1';
        }

        bool paced_trace_enabled() {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(L"DRISCORD_SCREEN_TRACE_WGC_PACED",
                                           value,
                                           static_cast<DWORD>(std::size(value))) == 1 &&
                   value[0] == L'1';
        }

        struct WgcTrace {
            using Clock = utils::MetricsClock;

            WgcTrace() {
                LARGE_INTEGER frequency{};
                if (enabled && QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0)
                    qpc_ticks_to_ms = 1000.0 / static_cast<double>(frequency.QuadPart);
            }

            const bool enabled = screen_trace_enabled();
            Clock::time_point started = enabled ? Clock::now() : Clock::time_point{};

            uint64_t polls = 0;
            uint64_t frames = 0;
            uint64_t no_frame = 0;
            uint64_t failed = 0;
            uint64_t drained = 0;
            uint64_t discarded = 0;
            uint64_t slot_unavailable = 0;
            uint64_t timestamp_errors = 0;
            uint64_t age_errors = 0;

            utils::MillisecondSamples poll_time;
            utils::Samples<int64_t> timestamp_gap;
            utils::Samples<double> age;

            std::optional<int64_t> previous_timestamp;
            double qpc_ticks_to_ms = 0;

            void on_frame(WGC::IDirect3D11CaptureFrame& frame) {
                ++drained;

                ABI::Windows::Foundation::TimeSpan timestamp{};
                if (FAILED(frame.get_SystemRelativeTime(&timestamp))) {
                    ++timestamp_errors;
                    return;
                }

                // SystemRelativeTime is the compositor's QPC time in 100 ns units.
                // Use QPC explicitly rather than assuming steady_clock has its epoch.
                LARGE_INTEGER current{};
                if (qpc_ticks_to_ms > 0 && QueryPerformanceCounter(&current)) {
                    const double age_ms = static_cast<double>(current.QuadPart) * qpc_ticks_to_ms -
                                          static_cast<double>(timestamp.Duration) / 10'000.0;
                    if (age_ms >= 0) {
                        age.add(age_ms);
                    } else {
                        ++age_errors;
                    }
                } else {
                    ++age_errors;
                }

                if (previous_timestamp) {
                    const int64_t gap = timestamp.Duration - *previous_timestamp;
                    if (gap > 0) {
                        timestamp_gap.add(gap);
                    } else {
                        ++timestamp_errors;
                    }
                }

                previous_timestamp = timestamp.Duration;
            }

            void on_poll(WgcTextureCapture::Poll result, Clock::duration duration) {
                ++polls;
                poll_time.record(duration);

                switch (result) {
                    case WgcTextureCapture::Poll::Frame:
                        ++frames;
                        break;
                    case WgcTextureCapture::Poll::NoFrame:
                        ++no_frame;
                        break;
                    case WgcTextureCapture::Poll::Failed:
                        ++failed;
                        break;
                }

                report(false);
            }

            void report(bool force) {
                if (!enabled || !polls)
                    return;
                const auto now = Clock::now();
                if (!force && now - started < kScreenTraceInterval)
                    return;

                const double seconds = utils::seconds(now - started);
                LOG_INFO() << std::format(
                    "Screen trace WGC: seconds={:.2f} polls={} frames={} fps={:.2f} no_frame={} failed={} "
                    "drained={} raw_fps={:.2f} discarded={} slot_unavailable={} "
                    "raw_gap_samples={} raw_gap_avg_ms={:.3f} raw_gap_max_ms={:.3f} timestamp_errors={} "
                    "age_samples={} age_avg_ms={:.3f} age_max_ms={:.3f} age_errors={} "
                    "poll_avg_ms={:.3f} poll_max_ms={:.3f}",
                    seconds,
                    polls,
                    frames,
                    frames / seconds,
                    no_frame,
                    failed,
                    drained,
                    drained / seconds,
                    discarded,
                    slot_unavailable,
                    timestamp_gap.count,
                    timestamp_gap.average_over(timestamp_gap.count) / 10'000.0,
                    timestamp_gap.max / 10'000.0,
                    timestamp_errors,
                    age.count,
                    age.average(),
                    age.max,
                    age_errors,
                    poll_time.average(),
                    poll_time.max);

                started = now;
                polls = frames = no_frame = failed = drained = discarded = slot_unavailable = 0;
                timestamp_errors = age_errors = 0;
                timestamp_gap = {};
                poll_time = {};
                age = {};
                previous_timestamp.reset();
            }
        };

        template<typename T, size_t N>
        HRESULT activation_factory(const wchar_t (&class_name)[N], ComPtr<T>& factory) {
            Microsoft::WRL::Wrappers::HStringReference id(class_name);
            return RoGetActivationFactory(id.Get(), IID_PPV_ARGS(&factory));
        }

        std::string describe(const char* operation, HRESULT status) {
            return std::format("{} failed (0x{:08X})", operation, static_cast<unsigned long>(status));
        }

        template<typename T>
        void close(const ComPtr<T>& object) {
            ComPtr<IClosable> closable;
            if (object && SUCCEEDED(object.As(&closable)))
                closable->Close();
        }

        std::expected<ComPtr<WGC::IGraphicsCaptureItem>, std::string> create_item(DesktopCaptureKind kind,
                                                                                  int64_t source_id) {
            ComPtr<IGraphicsCaptureItemInterop> interop;
            HRESULT status = activation_factory(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem, interop);
            if (FAILED(status))
                return std::unexpected(describe("GraphicsCaptureItem factory", status));
            ComPtr<WGC::IGraphicsCaptureItem> item;
            switch (kind) {
                case DesktopCaptureKind::Screen: {
                    HMONITOR monitor = nullptr;
                    if (!webrtc::GetHmonitorFromDeviceIndex(static_cast<intptr_t>(source_id), &monitor))
                        return std::unexpected("the screen has no single monitor");
                    status = interop->CreateForMonitor(monitor, IID_PPV_ARGS(&item));
                    break;
                }
                case DesktopCaptureKind::Window:
                    status = interop->CreateForWindow(reinterpret_cast<HWND>(static_cast<intptr_t>(source_id)),
                                                      IID_PPV_ARGS(&item));
                    break;
                case DesktopCaptureKind::Portal:
                    return std::unexpected("no portal on Windows");
            }
            if (FAILED(status) || !item)
                return std::unexpected(describe("CreateForMonitor/CreateForWindow", status));
            return item;
        }
    } // namespace

    struct WgcTextureCapture::Impl {
        enum class Route
        {
            Direct,
            Copy
        };

        std::expected<void, std::string>
        start(std::shared_ptr<D3dDevice> d3d_device, DesktopCaptureKind kind, int64_t source_id, int max_fps);
        ~Impl();
        Poll poll(webrtc::scoped_refptr<D3d11FrameBuffer>& frame);
        bool wait_for_frame(utils::MetricsClock::duration timeout, void* wake_handle);
        Poll take(ComPtr<WGC::IDirect3D11CaptureFrame> captured, webrtc::scoped_refptr<D3d11FrameBuffer>& frame);
        Poll wrap(ComPtr<WGC::IDirect3D11CaptureFrame> captured,
                  ComPtr<ID3D11Texture2D> source,
                  const D3D11_TEXTURE2D_DESC& desc,
                  const TextureView& view,
                  webrtc::scoped_refptr<D3d11FrameBuffer>& frame);
        Poll copy(ID3D11Texture2D& source, const TextureView& view, webrtc::scoped_refptr<D3d11FrameBuffer>& frame);

        std::shared_ptr<D3dDevice> d3d;
        ComPtr<ID3D11DeviceContext> context;
        ComPtr<WGC::IGraphicsCaptureItem> item;
        ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> direct3d_device;
        ComPtr<WGC::IDirect3D11CaptureFramePool> frame_pool;
        ComPtr<WGC::IGraphicsCaptureSession> session;
        EventRegistrationToken closed_token{};
        EventRegistrationToken frame_arrived_token{};
        std::shared_ptr<std::atomic<bool>> closed = std::make_shared<std::atomic<bool>>(false);
        std::shared_ptr<FrameSignal> frame_signal;
        SizeInt32 size{};
        Route route = Route::Direct;
        SizeInt32 textures_size{};
        std::shared_ptr<D3d11TexturePool> textures;
        bool gpu_priority_raised = false;
        ComPtr<IDXGIDevice> priority_device;
        std::optional<INT> saved_gpu_thread_priority;
        WgcTrace trace;
    };

    WgcTextureCapture::Impl::~Impl() {
        trace.report(true);
        if (frame_pool && frame_arrived_token.value)
            frame_pool->remove_FrameArrived(frame_arrived_token);
        if (item && closed_token.value)
            item->remove_Closed(closed_token);
        close(session);
        close(frame_pool);
        frame_signal.reset();
        if (saved_gpu_thread_priority) {
            const HRESULT restored = priority_device->SetGPUThreadPriority(*saved_gpu_thread_priority);
            LOG_INFO() << std::format("Screen trace: GPU thread priority restored={} status=0x{:08X}",
                                      *saved_gpu_thread_priority,
                                      static_cast<unsigned long>(restored));
        }
        if (gpu_priority_raised)
            restore_gpu_priority();
    }

    std::expected<void, std::string> WgcTextureCapture::Impl::start(std::shared_ptr<D3dDevice> d3d_device,
                                                                    DesktopCaptureKind kind,
                                                                    int64_t source_id,
                                                                    int max_fps) {
        d3d = std::move(d3d_device);
        d3d->device->GetImmediateContext(&context);
        auto created = create_item(kind, source_id);
        if (!created)
            return std::unexpected(created.error());
        item = std::move(*created);
        ComPtr<IDXGIDevice> dxgi;
        HRESULT status = d3d->device.As(&dxgi);
        if (FAILED(status))
            return std::unexpected(describe("IDXGIDevice", status));
        ComPtr<IInspectable> inspectable;
        status = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), &inspectable);
        if (FAILED(status))
            return std::unexpected(describe("CreateDirect3D11DeviceFromDXGIDevice", status));
        status = inspectable.As(&direct3d_device);
        if (FAILED(status))
            return std::unexpected(describe("IDirect3DDevice", status));
        ComPtr<WGC::IDirect3D11CaptureFramePoolStatics> statics;
        status = activation_factory(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool, statics);
        ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> statics2;
        if (SUCCEEDED(status))
            status = statics.As(&statics2);
        if (FAILED(status))
            return std::unexpected(describe("Direct3D11CaptureFramePool factory", status));
        status = item->get_Size(&size);
        if (FAILED(status) || size.Width <= 0 || size.Height <= 0)
            return std::unexpected(describe("GraphicsCaptureItem size", status));
        status = statics2->CreateFreeThreaded(direct3d_device.Get(), kPixelFormat, kPoolBuffers, size, &frame_pool);
        if (FAILED(status))
            return std::unexpected(describe("CreateFreeThreaded", status));
        status = frame_pool->CreateCaptureSession(item.Get(), &session);
        if (FAILED(status))
            return std::unexpected(describe("CreateCaptureSession", status));
        ComPtr<WGC::IGraphicsCaptureSession2> cursor_session;
        if (SUCCEEDED(session.As(&cursor_session)))
            cursor_session->put_IsCursorCaptureEnabled(true);
        ComPtr<WGC::IGraphicsCaptureSession3> session3;
        if (SUCCEEDED(session.As(&session3)))
            session3->put_IsBorderRequired(false);
        // Windows 11 24H2+ defaults to 60 Hz. Let the capture loop pace fresh
        // frames; a nonzero interval also avoids older builds' zero-interval bug.
        const bool paced_trace = trace.enabled && paced_trace_enabled();
        ComPtr<WGC::IGraphicsCaptureSession5> session5;
        if (SUCCEEDED(session.As(&session5))) {
            ABI::Windows::Foundation::TimeSpan interval{};
            interval.Duration = std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>>(
                                    kWgcMinUpdateInterval)
                                    .count();
            if (paced_trace)
                interval.Duration =
                    std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>>(
                        std::chrono::seconds(1))
                        .count() /
                    max_fps;
            const HRESULT configured = session5->put_MinUpdateInterval(interval);
            if (paced_trace)
                LOG_INFO() << std::format(
                    "Screen trace: WGC paced max_fps={} requested_interval_100ns={} set_status=0x{:08X}",
                    max_fps,
                    interval.Duration,
                    static_cast<unsigned long>(configured));
            if (FAILED(configured))
                LOG_WARNING() << "WGC textures: " << describe("MinUpdateInterval", configured);
        } else if (paced_trace) {
            LOG_WARNING() << "Screen trace: WGC paced diagnostic unavailable; MinUpdateInterval is unsupported";
        }
        frame_signal = std::make_shared<FrameSignal>();
        if (!frame_signal->handle)
            return std::unexpected(describe("CreateEventW", HRESULT_FROM_WIN32(GetLastError())));
        auto arrived_handler = Microsoft::WRL::Make<AgileFrameArrivedHandler>(frame_signal);
        if (!arrived_handler)
            return std::unexpected(describe("AgileFrameArrivedHandler", E_OUTOFMEMORY));
        status = frame_pool->add_FrameArrived(arrived_handler.Get(), &frame_arrived_token);
        if (FAILED(status))
            return std::unexpected(describe("add_FrameArrived", status));
        auto handler = Microsoft::WRL::Make<AgileItemClosedHandler>(closed, frame_signal);
        if (!handler)
            return std::unexpected(describe("AgileItemClosedHandler", E_OUTOFMEMORY));
        status = item->add_Closed(handler.Get(), &closed_token);
        if (FAILED(status))
            return std::unexpected(describe("add_Closed", status));
        status = session->StartCapture();
        if (FAILED(status))
            return std::unexpected(describe("StartCapture", status));
        gpu_priority_raised = raise_gpu_priority(*d3d);
        if (trace.enabled && soft_realtime_trace_enabled()) {
            ComPtr<IDXGIDevice> priority_dxgi;
            HRESULT saved = d3d->device.As(&priority_dxgi);
            INT previous = 0;
            if (SUCCEEDED(saved))
                saved = priority_dxgi->GetGPUThreadPriority(&previous);
            constexpr INT kSoftRealtimePriority = 0x40000010;
            const HRESULT configured =
                SUCCEEDED(saved) ? priority_dxgi->SetGPUThreadPriority(kSoftRealtimePriority) : E_ABORT;
            INT readback = 0;
            const HRESULT read = SUCCEEDED(configured) ? priority_dxgi->GetGPUThreadPriority(&readback) : E_ABORT;
            if (SUCCEEDED(configured)) {
                priority_device = std::move(priority_dxgi);
                saved_gpu_thread_priority = previous;
            }
            LOG_INFO() << std::format(
                "Screen trace: GPU soft realtime requested=0x{:08X} saved={} save_status=0x{:08X} "
                "set_status=0x{:08X} readback=0x{:08X} read_status=0x{:08X}",
                kSoftRealtimePriority,
                previous,
                static_cast<unsigned long>(saved),
                static_cast<unsigned long>(configured),
                static_cast<unsigned int>(readback),
                static_cast<unsigned long>(read));
        }
        return {};
    }

    bool WgcTextureCapture::Impl::wait_for_frame(utils::MetricsClock::duration timeout, void* wake_handle) {
        if (closed->load())
            return true;
        if (!frame_signal || !frame_signal->handle)
            return false;
        DWORD wait_ms = 0;
        if (timeout > utils::MetricsClock::duration::zero()) {
            const auto ms = std::chrono::ceil<std::chrono::milliseconds>(timeout).count();
            wait_ms =
                static_cast<DWORD>(std::min<int64_t>(ms, static_cast<int64_t>(std::numeric_limits<DWORD>::max() - 1)));
        }
        if (wake_handle) {
            const HANDLE handles[2] = {static_cast<HANDLE>(wake_handle), frame_signal->handle};
            const DWORD result = WaitForMultipleObjects(2, handles, FALSE, wait_ms);
            return result == WAIT_OBJECT_0 + 1;
        }
        return WaitForSingleObject(frame_signal->handle, wait_ms) == WAIT_OBJECT_0;
    }

    WgcTextureCapture::Poll WgcTextureCapture::Impl::poll(webrtc::scoped_refptr<D3d11FrameBuffer>& frame) {
        if (closed->load())
            return Poll::Failed;
        if (frame_signal)
            frame_signal->reset();
        const HRESULT device_status = d3d->device->GetDeviceRemovedReason();
        if (FAILED(device_status)) {
            LOG_WARNING() << "WGC textures: " << describe("GetDeviceRemovedReason", device_status);
            return Poll::Failed;
        }
        ComPtr<WGC::IDirect3D11CaptureFrame> latest;
        for (;;) {
            ComPtr<WGC::IDirect3D11CaptureFrame> next;
            const HRESULT status = frame_pool->TryGetNextFrame(&next);
            if (FAILED(status)) {
                RTC_LOG(LS_WARNING) << "WGC textures: " << describe("TryGetNextFrame", status);
                return Poll::Failed;
            }
            if (!next)
                break;
            if (trace.enabled) {
                trace.on_frame(*next.Get());
                if (latest)
                    ++trace.discarded;
            }
            if (latest) {
                close(latest);
                latest = std::move(next);
            } else {
                latest = std::move(next);
            }
        }
        if (!latest)
            return Poll::NoFrame;

        return take(std::move(latest), frame);
    }

    WgcTextureCapture::Poll WgcTextureCapture::Impl::take(ComPtr<WGC::IDirect3D11CaptureFrame> captured,
                                                          webrtc::scoped_refptr<D3d11FrameBuffer>& frame) {
        SizeInt32 content{};
        if (FAILED(captured->get_ContentSize(&content)) || content.Width <= 0 || content.Height <= 0)
            return Poll::NoFrame;
        if (content.Width != size.Width || content.Height != size.Height) {
            const HRESULT status = frame_pool->Recreate(direct3d_device.Get(), kPixelFormat, kPoolBuffers, content);
            if (FAILED(status)) {
                RTC_LOG(LS_WARNING) << "WGC textures: " << describe("Recreate", status);
                return Poll::Failed;
            }
            size = content;
        }
        ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surface;
        ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
        ComPtr<ID3D11Texture2D> source;
        if (FAILED(captured->get_Surface(&surface)) || FAILED(surface.As(&access)) ||
            FAILED(access->GetInterface(IID_PPV_ARGS(&source))))
            return Poll::NoFrame;
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        const int width = std::min(content.Width, static_cast<INT32>(desc.Width));
        const int height = std::min(content.Height, static_cast<INT32>(desc.Height));
        const TextureView view{{0, 0, width, height}, width, height};
        switch (route) {
            case Route::Direct:
                return wrap(std::move(captured), std::move(source), desc, view, frame);
            case Route::Copy:
                return copy(*source.Get(), view, frame);
        }
        LOG_ERROR() << "WGC textures: invalid route " << static_cast<int>(route);
        return Poll::Failed;
    }

    WgcTextureCapture::Poll WgcTextureCapture::Impl::wrap(ComPtr<WGC::IDirect3D11CaptureFrame> captured,
                                                          ComPtr<ID3D11Texture2D> source,
                                                          const D3D11_TEXTURE2D_DESC& desc,
                                                          const TextureView& view,
                                                          webrtc::scoped_refptr<D3d11FrameBuffer>& frame) {
        const SizeInt32 surface{static_cast<INT32>(desc.Width), static_cast<INT32>(desc.Height)};
        const bool fresh = !textures || textures_size.Width != surface.Width || textures_size.Height != surface.Height;
        if (fresh) {
            auto pool = std::make_shared<D3d11TexturePool>(d3d, surface.Width, surface.Height);
            if (auto created = pool->create_external_slots(kCaptureTextureSlots); !created) {
                LOG_WARNING() << "WGC textures: " << describe("external slots", created.error())
                              << ", copying capture frames";
                route = Route::Copy;
                textures.reset();
                return copy(*source.Get(), view, frame);
            }
            textures = std::move(pool);
            textures_size = surface;
        }
        auto slot = textures->acquire(source, std::move(captured));
        if (!slot) {
            if (trace.enabled)
                ++trace.slot_unavailable;
            return Poll::NoFrame;
        }
        auto wrapped = webrtc::make_ref_counted<D3d11FrameBuffer>(textures, std::move(slot), view);
        if (fresh) {
            if (auto probed = wrapped->shared_nv12(); !probed) {
                LOG_WARNING() << "WGC textures: the capture surface is no video processor input ("
                              << describe("NV12 conversion", probed.error()) << "); copying every frame";
                route = Route::Copy;
                textures.reset();
                return copy(*source.Get(), view, frame);
            }
        }
        frame = std::move(wrapped);
        return Poll::Frame;
    }

    WgcTextureCapture::Poll WgcTextureCapture::Impl::copy(ID3D11Texture2D& source,
                                                          const TextureView& view,
                                                          webrtc::scoped_refptr<D3d11FrameBuffer>& frame) {
        if (!textures || textures_size.Width != view.width || textures_size.Height != view.height) {
            auto fresh = std::make_shared<D3d11TexturePool>(d3d, view.width, view.height);
            if (auto created = fresh->create_slots(kCaptureTextureSlots); !created) {
                RTC_LOG(LS_WARNING) << "WGC textures: " << describe("slots", created.error());
                return Poll::Failed;
            }
            textures = std::move(fresh);
            textures_size = {view.width, view.height};
        }
        auto slot = textures->acquire();
        if (!slot) {
            if (trace.enabled)
                ++trace.slot_unavailable;
            return Poll::NoFrame;
        }
        const D3D11_BOX region{0, 0, 0, static_cast<UINT>(view.width), static_cast<UINT>(view.height), 1};
        context->CopySubresourceRegion(slot->texture.Get(), 0, 0, 0, 0, &source, 0, &region);
        frame = webrtc::make_ref_counted<D3d11FrameBuffer>(textures, std::move(slot), view);
        return Poll::Frame;
    }

    bool WgcTextureCapture::supported() {
        ComPtr<WGC::IGraphicsCaptureSessionStatics> statics;
        if (FAILED(activation_factory(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession, statics)))
            return false;
        boolean supported = false;
        return SUCCEEDED(statics->IsSupported(&supported)) && supported;
    }

    std::expected<std::unique_ptr<WgcTextureCapture>, std::string>
    WgcTextureCapture::start(std::shared_ptr<D3dDevice> d3d, DesktopCaptureKind kind, int64_t source_id, int max_fps) {
        if (max_fps <= 0)
            return std::unexpected("the screen frame rate is invalid");
        if (!d3d || !D3d11Converter::supported(*d3d))
            return std::unexpected("the Direct3D 11 device has no video processor for BGRA to NV12");
        if (!supported())
            return std::unexpected("Windows Graphics Capture is unsupported");
        auto impl = std::make_unique<Impl>();
        if (auto started = impl->start(std::move(d3d), kind, source_id, max_fps); !started)
            return std::unexpected(started.error());
        return std::unique_ptr<WgcTextureCapture>(new WgcTextureCapture(std::move(impl)));
    }

    WgcTextureCapture::WgcTextureCapture(std::unique_ptr<Impl> impl)
        : impl_(std::move(impl)) {}

    WgcTextureCapture::~WgcTextureCapture() = default;

    WgcTextureCapture::Poll WgcTextureCapture::poll(webrtc::scoped_refptr<D3d11FrameBuffer>& frame) {
        if (!impl_->trace.enabled)
            return impl_->poll(frame);
        const auto started = WgcTrace::Clock::now();
        const Poll result = impl_->poll(frame);
        const auto elapsed = WgcTrace::Clock::now() - started;
        if (impl_->textures)
            impl_->textures->trace_capture_pressure();
        impl_->trace.on_poll(result, elapsed);
        return result;
    }

    bool WgcTextureCapture::wait_for_frame(utils::MetricsClock::duration timeout, void* wake_handle) {
        return impl_->wait_for_frame(timeout, wake_handle);
    }

} // namespace driscord::media::detail
