#include "media/video/screen/capture_preview.hpp"
#include "media/media_config.hpp"
#include "media/video/gpu/frame_geometry.hpp"

#include "libyuv/scale_argb.h"
#if !defined(__ANDROID__)
#include "modules/desktop_capture/desktop_capturer.h"
#endif

#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#if !defined(__ANDROID__)
namespace {
    class PreviewCapturer final
        : public webrtc::DesktopCapturer
        , private webrtc::DesktopCapturer::Callback {
    public:
        PreviewCapturer(std::unique_ptr<webrtc::DesktopCapturer> capturer,
                        std::function<void(const webrtc::DesktopFrame&)> on_preview)
            : capturer_(std::move(capturer))
            , on_preview_(std::move(on_preview)) {}

        void Start(webrtc::DesktopCapturer::Callback* callback) override {
            callback_ = callback;
            capturer_->Start(this);
        }
        void CaptureFrame() override { capturer_->CaptureFrame(); }
        void SetMaxFrameRate(uint32_t rate) override { capturer_->SetMaxFrameRate(rate); }
        void SetSharedMemoryFactory(std::unique_ptr<webrtc::SharedMemoryFactory> factory) override {
            capturer_->SetSharedMemoryFactory(std::move(factory));
        }
        void SetExcludedWindow(webrtc::WindowId window) override { capturer_->SetExcludedWindow(window); }
        webrtc::DelegatedSourceListController* GetDelegatedSourceListController() override {
            return capturer_->GetDelegatedSourceListController();
        }
        bool GetSourceList(SourceList* sources) override { return capturer_->GetSourceList(sources); }
        bool SelectSource(SourceId source) override { return capturer_->SelectSource(source); }
        bool FocusOnSelectedSource() override { return capturer_->FocusOnSelectedSource(); }
        bool IsOccluded(const webrtc::DesktopVector& position) override { return capturer_->IsOccluded(position); }
#if defined(WEBRTC_USE_GIO)
        webrtc::DesktopCaptureMetadata GetMetadata() override { return capturer_->GetMetadata(); }
#endif

    private:
        void OnFrameCaptureStart() override { callback_->OnFrameCaptureStart(); }
        void OnCaptureResult(Result result, std::unique_ptr<webrtc::DesktopFrame> frame) override {
            if (result == Result::SUCCESS && frame && on_preview_)
                on_preview_(*frame);
            callback_->OnCaptureResult(result, std::move(frame));
        }

        std::unique_ptr<webrtc::DesktopCapturer> capturer_;
        const std::function<void(const webrtc::DesktopFrame&)> on_preview_;
        webrtc::DesktopCapturer::Callback* callback_ = nullptr;
    };
} // namespace
#endif

namespace driscord::media::detail {
    bool preview_frame_valid(const BgraVideoFrameView& frame) {
        return frame.data && frame.keep_alive && frame.width > 0 && frame.height > 0 &&
               frame.width <= kRemotePreviewMaxWidth && frame.height <= kRemotePreviewMaxHeight &&
               frame.stride >= frame.width * 4;
    }

    std::optional<BgraVideoFrameView> stream_thumbnail(const BgraVideoFrameView& frame) {
        if (!frame.data || frame.width <= 0 || frame.height <= 0 || frame.width > std::numeric_limits<int>::max() / 4 ||
            frame.stride < frame.width * 4)
            return std::nullopt;
        const auto size = fit_within(frame.width, frame.height, kRemotePreviewMaxWidth, kRemotePreviewMaxHeight);
        if (size.width == frame.width && size.height == frame.height && frame.keep_alive)
            return frame;
        const int stride = size.width * 4;
        auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(stride) * size.height);
        if (size.width != frame.width || size.height != frame.height) {
            if (libyuv::ARGBScale(frame.data,
                                  frame.stride,
                                  frame.width,
                                  frame.height,
                                  pixels->data(),
                                  stride,
                                  size.width,
                                  size.height,
                                  libyuv::kFilterBilinear) != 0)
                return std::nullopt;
        } else {
            for (int row = 0; row < size.height; ++row)
                std::memcpy(pixels->data() + static_cast<size_t>(row) * stride,
                            frame.data + static_cast<size_t>(row) * frame.stride,
                            stride);
        }
        return BgraVideoFrameView{.data = pixels->data(),
                                  .stride = stride,
                                  .width = size.width,
                                  .height = size.height,
                                  .timestamp_us = frame.timestamp_us,
                                  .keep_alive = pixels};
    }

#if !defined(__ANDROID__)
    std::unique_ptr<webrtc::DesktopCapturer>
    make_preview_capturer(std::unique_ptr<webrtc::DesktopCapturer> capturer,
                          std::function<void(const webrtc::DesktopFrame&)> on_preview) {
        return std::make_unique<PreviewCapturer>(std::move(capturer), std::move(on_preview));
    }
#endif
} // namespace driscord::media::detail
