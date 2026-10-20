#include "media/video/screen/wgc_texture_capture_win.hpp"

#include "media/media_config.hpp"
#include "utils/log.hpp"

#include "api/make_ref_counted.h"
#include "modules/desktop_capture/win/screen_capture_utils.h"
#include "rtc_base/logging.h"
#include "rtc_base/time_utils.h"

#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directX.direct3d11.interop.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>

#include <roapi.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <utility>

namespace driscord::media::detail {
    using Microsoft::WRL::ComPtr;
    namespace WGC = ABI::Windows::Graphics::Capture;
    using ABI::Windows::Foundation::IClosable;
    using ABI::Windows::Graphics::SizeInt32;

    namespace {
        constexpr auto kPixelFormat =
            ABI::Windows::Graphics::DirectX::DirectXPixelFormat::DirectXPixelFormat_B8G8R8A8UIntNormalized;
        constexpr INT32 kPoolBuffers = 5;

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
        start(std::shared_ptr<D3dDevice> d3d_device, DesktopCaptureKind kind, int64_t source_id);
        ~Impl();
        Poll poll(webrtc::scoped_refptr<D3d11FrameBuffer>& frame);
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
        std::shared_ptr<std::atomic<bool>> closed = std::make_shared<std::atomic<bool>>(false);
        SizeInt32 size{};
        Route route = Route::Direct;
        SizeInt32 textures_size{};
        std::shared_ptr<D3d11TexturePool> textures;
        bool gpu_priority_raised = false;
    };

    WgcTextureCapture::Impl::~Impl() {
        if (item && closed_token.value)
            item->remove_Closed(closed_token);
        close(session);
        close(frame_pool);
        if (gpu_priority_raised)
            restore_gpu_priority();
    }

    std::expected<void, std::string>
    WgcTextureCapture::Impl::start(std::shared_ptr<D3dDevice> d3d_device, DesktopCaptureKind kind, int64_t source_id) {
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
        ComPtr<WGC::IGraphicsCaptureSession5> session5;
        if (SUCCEEDED(session.As(&session5))) {
            ABI::Windows::Foundation::TimeSpan interval{};
            interval.Duration = std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>>(
                                    kWgcMinUpdateInterval)
                                    .count();
            const HRESULT configured = session5->put_MinUpdateInterval(interval);
            if (FAILED(configured))
                LOG_WARNING() << "WGC textures: " << describe("MinUpdateInterval", configured);
        }
        auto flag = closed;
        auto handler = Microsoft::WRL::Callback<
            ABI::Windows::Foundation::ITypedEventHandler<WGC::GraphicsCaptureItem*, IInspectable*>>(
            [flag](WGC::IGraphicsCaptureItem*, IInspectable*) -> HRESULT {
                flag->store(true);
                return S_OK;
            });
        status = item->add_Closed(handler.Get(), &closed_token);
        if (FAILED(status))
            return std::unexpected(describe("add_Closed", status));
        status = session->StartCapture();
        if (FAILED(status))
            return std::unexpected(describe("StartCapture", status));
        gpu_priority_raised = raise_gpu_priority(*d3d);
        return {};
    }

    WgcTextureCapture::Poll WgcTextureCapture::Impl::poll(webrtc::scoped_refptr<D3d11FrameBuffer>& frame) {
        if (closed->load() || FAILED(d3d->device->GetDeviceRemovedReason()))
            return Poll::Failed;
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
            close(latest);
            latest = std::move(next);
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
                RTC_LOG(LS_WARNING) << "WGC textures: " << describe("slots", created.error());
                return Poll::Failed;
            }
            textures = std::move(pool);
            textures_size = surface;
        }
        auto slot = textures->acquire(source, std::move(captured));
        if (!slot)
            return Poll::NoFrame;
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
        if (!slot)
            return Poll::NoFrame;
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
    WgcTextureCapture::start(std::shared_ptr<D3dDevice> d3d, DesktopCaptureKind kind, int64_t source_id) {
        if (!d3d || !D3d11Converter::supported(*d3d))
            return std::unexpected("the Direct3D 11 device has no video processor for BGRA to NV12");
        if (!supported())
            return std::unexpected("Windows Graphics Capture is unsupported");
        auto impl = std::make_unique<Impl>();
        if (auto started = impl->start(std::move(d3d), kind, source_id); !started)
            return std::unexpected(started.error());
        return std::unique_ptr<WgcTextureCapture>(new WgcTextureCapture(std::move(impl)));
    }

    WgcTextureCapture::WgcTextureCapture(std::unique_ptr<Impl> impl)
        : impl_(std::move(impl)) {}

    WgcTextureCapture::~WgcTextureCapture() = default;

    WgcTextureCapture::Poll WgcTextureCapture::poll(webrtc::scoped_refptr<D3d11FrameBuffer>& frame) {
        return impl_->poll(frame);
    }

} // namespace driscord::media::detail
