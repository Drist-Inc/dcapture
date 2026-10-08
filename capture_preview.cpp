#include "media/video/screen/capture_preview.hpp"

#include "modules/desktop_capture/desktop_capturer.h"

#include <utility>

namespace {
    // Tap owned preview pixels before the outgoing frame is converted to YUV.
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

namespace driscord::media::detail {
    std::unique_ptr<webrtc::DesktopCapturer>
    make_preview_capturer(std::unique_ptr<webrtc::DesktopCapturer> capturer,
                          std::function<void(const webrtc::DesktopFrame&)> on_preview) {
        return std::make_unique<PreviewCapturer>(std::move(capturer), std::move(on_preview));
    }
} // namespace driscord::media::detail
