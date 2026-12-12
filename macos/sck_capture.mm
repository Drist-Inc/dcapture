#include "media/video/screen/macos/sck_capture.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include "media/media_config.hpp"
#include "media/video/gpu/macos/cv_pixel_frame.hpp"
#include "utils/log.hpp"
#include "utils/metrics.hpp"

#include "api/make_ref_counted.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace driscord::media::detail {
    using Clock = utils::MetricsClock;

    class SckFrames final {
    public:
        void sample(CMSampleBufferRef sample);
        void fail(const std::string& reason);
        [[nodiscard]] bool wait_until(Clock::time_point deadline);
        [[nodiscard]] SckCapture::Poll take(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame);

    private:
        enum class State
        {
            Running,
            Failed,
        };

        void put(CVPixelBufferRef buffer);

        std::mutex mutex_;
        std::condition_variable ready_;
        State state_ = State::Running;
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> latest_;
    };

    namespace {
        std::string describe(NSError* error) {
            if (!error)
                return "unknown error";
            const char* text = error.localizedDescription.UTF8String;
            return std::string(text ? text : "") + " (" + std::to_string(error.code) + ")";
        }
    } // namespace
} // namespace driscord::media::detail

@interface DRScreenStreamOutput : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithFrames:(const std::shared_ptr<driscord::media::detail::SckFrames>&)frames;
@end

@implementation DRScreenStreamOutput {
    std::shared_ptr<driscord::media::detail::SckFrames> _frames;
}

- (instancetype)initWithFrames:(const std::shared_ptr<driscord::media::detail::SckFrames>&)frames {
    if ((self = [super init]))
        _frames = frames;
    return self;
}

- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer ofType:(SCStreamOutputType)type {
    if (type == SCStreamOutputTypeScreen)
        _frames->sample(sampleBuffer);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    _frames->fail("ScreenCaptureKit stopped: " + driscord::media::detail::describe(error));
}

@end

namespace driscord::media::detail {
    namespace {

        struct Pending {
            Pending();
            ~Pending();
            Pending(const Pending&) = delete;
            Pending& operator=(const Pending&) = delete;

            dispatch_semaphore_t const done;
            SCDisplay* display = nil;
            std::string error;
        };

        Pending::Pending()
            : done(dispatch_semaphore_create(0)) {}

        Pending::~Pending() {
            [display release];
            dispatch_release(done);
        }

        bool wait(const Pending& pending) {
            const auto deadline = std::chrono::nanoseconds(kHardwareInitDeadline).count();
            return dispatch_semaphore_wait(pending.done, dispatch_time(DISPATCH_TIME_NOW, deadline)) == 0;
        }

        std::optional<FrameSize> output_size(CGDirectDisplayID display, FrameSize max_size) {
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display);
            if (!mode)
                return std::nullopt;
            const size_t width = CGDisplayModeGetPixelWidth(mode);
            const size_t height = CGDisplayModeGetPixelHeight(mode);
            CGDisplayModeRelease(mode);
            if (width == 0 || height == 0)
                return std::nullopt;
            return fit_nv12_within(static_cast<int>(width), static_cast<int>(height), max_size.width, max_size.height);
        }

        SCStreamConfiguration* create_configuration(FrameSize size, int max_fps) {
            SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
            config.width = static_cast<size_t>(size.width);
            config.height = static_cast<size_t>(size.height);
            config.minimumFrameInterval = CMTimeMake(1, max_fps);
            config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            config.scalesToFit = YES;
            config.queueDepth = static_cast<NSInteger>(kScreenCaptureKitQueueDepth);
            config.showsCursor = YES;
            config.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
            config.colorSpaceName = kCGColorSpaceSRGB;
            return config;
        }

        std::expected<SCDisplay*, std::string> copy_display(CGDirectDisplayID display) {
            const auto pending = std::make_shared<Pending>();
            [SCShareableContent
                getShareableContentWithCompletionHandler:^(SCShareableContent* content, NSError* error) {
                  if (!content)
                      pending->error = describe(error);
                  for (SCDisplay* candidate in content.displays) {
                      if (candidate.displayID == display) {
                          pending->display = [candidate retain];
                          break;
                      }
                  }
                  dispatch_semaphore_signal(pending->done);
                }];
            if (!wait(*pending))
                return std::unexpected("ScreenCaptureKit did not list the displays in time");
            if (!pending->display)
                return std::unexpected(pending->error.empty()
                                           ? "ScreenCaptureKit has no display " + std::to_string(display)
                                           : "ScreenCaptureKit cannot list the displays: " + pending->error);
            return [pending->display retain];
        }
    } // namespace

    void SckFrames::sample(CMSampleBufferRef sample) {
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
        if (!attachments || CFArrayGetCount(attachments) < 1)
            return;
        NSDictionary* info = (__bridge NSDictionary*) CFArrayGetValueAtIndex(attachments, 0);
        NSNumber* value = info[SCStreamFrameInfoStatus];
        if (!value)
            return;
        const auto status = static_cast<SCFrameStatus>(value.integerValue);
        switch (status) {
            case SCFrameStatusComplete:
            case SCFrameStatusStarted:
                put(CMSampleBufferGetImageBuffer(sample));
                return;
            case SCFrameStatusIdle:
            case SCFrameStatusBlank:
            case SCFrameStatusSuspended:
                return;
            case SCFrameStatusStopped:
                fail("ScreenCaptureKit stopped the stream");
                return;
        }
        LOG_ERROR() << "ScreenCaptureKit: no frame status " << static_cast<int>(status);
    }

    void SckFrames::put(CVPixelBufferRef buffer) {
        if (!buffer)
            return;
        if (CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            fail("ScreenCaptureKit delivered a pixel format other than 420v");
            return;
        }
        const auto width = static_cast<int>(CVPixelBufferGetWidth(buffer));
        const auto height = static_cast<int>(CVPixelBufferGetHeight(buffer));
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> frame =
            webrtc::make_ref_counted<CvPixelFrameBuffer>(CVPixelBufferRetain(buffer),
                                                         TextureView{{0, 0, width, height}, width, height});
        {
            std::scoped_lock lock(mutex_);
            if (state_ != State::Running)
                return;
            std::swap(latest_, frame);
        }
        ready_.notify_one();
    }

    void SckFrames::fail(const std::string& reason) {
        {
            std::scoped_lock lock(mutex_);
            if (state_ == State::Failed)
                return;
            state_ = State::Failed;
        }
        ready_.notify_one();
        LOG_WARNING() << "Screen capture: " << reason;
    }

    bool SckFrames::wait_until(Clock::time_point deadline) {
        std::unique_lock lock(mutex_);
        return ready_.wait_until(lock, deadline, [this] { return latest_ || state_ != State::Running; });
    }

    SckCapture::Poll SckFrames::take(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame) {
        std::scoped_lock lock(mutex_);
        if (state_ == State::Failed)
            return SckCapture::Poll::Failed;
        if (!latest_)
            return SckCapture::Poll::NoFrame;
        frame = std::move(latest_);
        return SckCapture::Poll::Frame;
    }

    struct SckCapture::Impl {
        Impl(CGDirectDisplayID display_id, FrameSize max, int fps, FrameSize initial);
        ~Impl();
        Impl(const Impl&) = delete;
        Impl& operator=(const Impl&) = delete;

        void resize();
        void release_stream();

        const CGDirectDisplayID display;
        const FrameSize max_size;
        const int max_fps;
        FrameSize size;
        Clock::time_point next_mode_check;
        const std::shared_ptr<SckFrames> frames;
        dispatch_queue_t const queue;
        DRScreenStreamOutput* const output;
        SCStream* stream = nil;
    };

    SckCapture::Impl::Impl(CGDirectDisplayID display_id, FrameSize max, int fps, FrameSize initial)
        : display(display_id)
        , max_size(max)
        , max_fps(fps)
        , size(initial)
        , next_mode_check(Clock::now() + kDisplayModeCheckInterval)
        , frames(std::make_shared<SckFrames>())
        , queue(dispatch_queue_create(
              "driscord.screen-capture",
              dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0)))
        , output([[DRScreenStreamOutput alloc] initWithFrames:frames]) {}

    SckCapture::Impl::~Impl() {
        @autoreleasepool {
            if (stream) {
                const auto pending = std::make_shared<Pending>();
                [stream stopCaptureWithCompletionHandler:^(NSError*) {
                  dispatch_semaphore_signal(pending->done);
                }];
                if (!wait(*pending))
                    LOG_WARNING() << "Screen capture: ScreenCaptureKit did not stop in time";
                release_stream();
            }
            dispatch_sync_f(queue, nullptr, [](void*) {});
            [output release];
            dispatch_release(queue);
        }
    }

    void SckCapture::Impl::release_stream() {
        [stream removeStreamOutput:output type:SCStreamOutputTypeScreen error:nil];
        [stream release];
        stream = nil;
    }

    void SckCapture::Impl::resize() {
        const auto next = output_size(display, max_size);
        if (!next || (next->width == size.width && next->height == size.height))
            return;
        size = *next;
        LOG_INFO() << "Screen capture: ScreenCaptureKit output " << size.width << "x" << size.height;
        @autoreleasepool {
            SCStreamConfiguration* config = create_configuration(size, max_fps);
            [stream updateConfiguration:config
                      completionHandler:^(NSError* error) {
                        if (error)
                            LOG_WARNING() << "Screen capture: ScreenCaptureKit kept its size: " << describe(error);
                      }];
            [config release];
        }
    }

    SckCapture::SckCapture(std::unique_ptr<Impl> impl)
        : impl_(std::move(impl)) {}

    SckCapture::~SckCapture() = default;

    std::expected<std::unique_ptr<SckCapture>, std::string>
    SckCapture::start(int64_t display_id, FrameSize max_size, int max_fps) {
        if (display_id < 0 || display_id > std::numeric_limits<CGDirectDisplayID>::max() || max_fps <= 0)
            return std::unexpected("ScreenCaptureKit cannot capture display " + std::to_string(display_id));
        @autoreleasepool {
            const auto display = static_cast<CGDirectDisplayID>(display_id);
            const auto size = output_size(display, max_size);
            if (!size)
                return std::unexpected("display " + std::to_string(display_id) + " has no display mode");
            auto found = copy_display(display);
            if (!found)
                return std::unexpected(found.error());
            auto impl = std::make_unique<Impl>(display, max_size, max_fps, *size);
            SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:*found excludingWindows:@[]];
            [*found release];
            SCStreamConfiguration* config = create_configuration(*size, max_fps);
            impl->stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:impl->output];
            [filter release];
            [config release];
            NSError* error = nil;
            if (![impl->stream addStreamOutput:impl->output
                                          type:SCStreamOutputTypeScreen
                            sampleHandlerQueue:impl->queue
                                         error:&error]) {
                impl->release_stream();
                return std::unexpected("ScreenCaptureKit rejected the output: " + describe(error));
            }
            const auto started = std::make_shared<Pending>();
            [impl->stream startCaptureWithCompletionHandler:^(NSError* failure) {
              if (failure)
                  started->error = describe(failure);
              dispatch_semaphore_signal(started->done);
            }];
            if (!wait(*started))
                return std::unexpected("ScreenCaptureKit did not start in time");
            if (!started->error.empty()) {
                impl->release_stream();
                return std::unexpected("ScreenCaptureKit did not start: " + started->error);
            }
            return std::make_unique<SckCapture>(std::move(impl));
        }
    }

    bool SckCapture::wait_until(Clock::time_point deadline) { return impl_->frames->wait_until(deadline); }

    SckCapture::Poll SckCapture::poll(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame) {
        if (const auto now = Clock::now(); now >= impl_->next_mode_check) {
            impl_->next_mode_check = now + kDisplayModeCheckInterval;
            impl_->resize();
        }
        return impl_->frames->take(frame);
    }

} // namespace driscord::media::detail
