#include "sck_backend.hpp"

#include "sck_picker.hpp"

#if __has_feature(objc_arc)
#error "dcapture macOS backend must be compiled with manual retain-release (without -fobjc-arc)"
#endif

#import <AvailabilityMacros.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dcapture::macos::detail {

    namespace {

        // Keep enough surface slots for live capture, held heartbeat frame, and in-flight encode/preview.
        constexpr NSInteger kSckQueueDepth = 6;
        // Reserve at least 1 surface for ScreenCaptureKit to avoid stalling the compositor pool.
        constexpr int kMaxOutstandingGpuFrames = 5;
        constexpr Duration kResizeCheckInterval = std::chrono::milliseconds{500};
        constexpr size_t kMaxCpuPoolBuffers = 6;
        constexpr size_t kMaxDeferredLogs = 8;
        constexpr FrameSize kDefaultFallbackSize{1920, 1080};

        // Documented Apple SCStreamErrorCode numeric values so compilation works across
        // macOS 12.3, 13.x, 14.x, and 15.x SDKs (HIGH-4).
        constexpr NSInteger kScStreamErrorUserStopped = -3817;
        constexpr NSInteger kScStreamErrorSystemStoppedStream = -3821;

        // Unique queue-specific key used to detect reentrant teardown from the sample queue.
        const void* const kSampleQueueSpecificKey = &kSampleQueueSpecificKey;

        void log_noexcept(LogLevel level, std::string_view message) noexcept {
            try {
                log_message(level, message);
            } catch (...) {
            }
        }

        std::string describe_ns_error(NSError* error) {
            if (!error)
                return "unknown error";
            const char* text = error.localizedDescription.UTF8String;
            return std::string(text ? text : "") + " (" + std::to_string(static_cast<long long>(error.code)) + ")";
        }

        // Dispatches teardown diagnostics asynchronously so an application log callback
        // cannot reenter active CaptureSession::start()/stop() transitions or block semaphore signals.
        void log_async_noexcept(LogLevel level, const char* prefix, NSError* error = nil) noexcept {
            try {
                struct AsyncLog {
                    LogLevel level;
                    std::string message;
                };
                std::string msg(prefix);
                if (error)
                    msg += describe_ns_error(error);
                auto* payload = new (std::nothrow) AsyncLog{level, std::move(msg)};
                if (payload) {
                    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), payload, [](void* raw) {
                        auto* entry = static_cast<AsyncLog*>(raw);
                        log_noexcept(entry->level, entry->message);
                        delete entry;
                    });
                }
            } catch (...) {
            }
        }

        bool is_intentional_stop_error(NSError* error) noexcept {
            if (!error)
                return false;
            if (@available(macOS 12.3, *)) {
                const bool is_sck_domain =
                    [error.domain isEqualToString:SCStreamErrorDomain] ||
                    [error.domain isEqualToString:@"com.apple.ScreenCaptureKit.SCStreamErrorDomain"];
                if (!is_sck_domain)
                    return false;
                if (error.code == kScStreamErrorUserStopped)
                    return true;
                if (@available(macOS 15.0, *)) {
                    if (error.code == kScStreamErrorSystemStoppedStream)
                        return true;
                }
            }
            return false;
        }

        int64_t steady_now_us() noexcept {
            return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
        }

        int64_t sample_timestamp_us(CMSampleBufferRef sample, int64_t fallback_us) noexcept {
            const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
            if (!CMTIME_IS_NUMERIC(pts) || pts.timescale == 0)
                return fallback_us;
            const CMTime scaled = CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_Default);
            return CMTIME_IS_NUMERIC(scaled) ? static_cast<int64_t>(scaled.value) : fallback_us;
        }

        // Validates source pixel dimensions against positive representable int range before downscaling (MEDIUM-8).
        std::optional<int> checked_source_dim(double value, double scale = 1.0) noexcept {
            if (!std::isfinite(value) || !std::isfinite(scale) || value <= 0.0 || scale <= 0.0)
                return std::nullopt;
            const double scaled = value * scale;
            if (!std::isfinite(scaled) || scaled < 1.0 ||
                scaled > static_cast<double>(std::numeric_limits<int>::max() - 1)) {
                return std::nullopt;
            }
            const long long rounded = std::llround(scaled);
            if (rounded <= 0 || rounded > std::numeric_limits<int>::max())
                return std::nullopt;
            return static_cast<int>(rounded);
        }

        std::optional<int> checked_clamped_coord(double value, double scale, int limit) noexcept {
            if (!std::isfinite(value) || !std::isfinite(scale) || scale <= 0.0 || limit < 0)
                return std::nullopt;
            const double scaled = value * scale;
            if (!std::isfinite(scaled))
                return std::nullopt;
            const double clamped = std::clamp(scaled, 0.0, static_cast<double>(limit));
            return static_cast<int>(std::llround(clamped));
        }

        FrameSize compute_output_size(FrameSize source, FrameSize max_size, bool nv12) noexcept {
            if (source.empty())
                return {};
            const int limit_w = max_size.width > 0 ? std::min(max_size.width, kMaxFrameDimension) : kMaxFrameDimension;
            const int limit_h =
                max_size.height > 0 ? std::min(max_size.height, kMaxFrameDimension) : kMaxFrameDimension;
            if (nv12)
                return fit_nv12_within(source.width, source.height, limit_w, limit_h);
            return fit_within(source.width, source.height, limit_w, limit_h);
        }

        double display_scale_factor(CGDirectDisplayID display_id) noexcept {
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id);
            if (!mode)
                return 1.0;
            const size_t pixel_w = CGDisplayModeGetPixelWidth(mode);
            const size_t point_w = CGDisplayModeGetWidth(mode);
            CGDisplayModeRelease(mode);
            if (pixel_w == 0 || point_w == 0)
                return 1.0;
            return std::clamp(static_cast<double>(pixel_w) / static_cast<double>(point_w), 1.0, 4.0);
        }

        CGDirectDisplayID best_display_for_rect(CGRect bounds) noexcept {
            CGDirectDisplayID displays[16]{};
            uint32_t count = 0;
            if (CGGetDisplaysWithRect(bounds, 16, displays, &count) != kCGErrorSuccess || count == 0)
                return CGMainDisplayID();
            CGDirectDisplayID best = displays[0];
            double best_area = -1.0;
            for (uint32_t i = 0; i < count; ++i) {
                const CGRect disp_bounds = CGDisplayBounds(displays[i]);
                const CGRect inter = CGRectIntersection(bounds, disp_bounds);
                if (!CGRectIsNull(inter) && !CGRectIsEmpty(inter)) {
                    const double area = inter.size.width * inter.size.height;
                    if (std::isfinite(area) && area > best_area) {
                        best_area = area;
                        best = displays[i];
                    }
                }
            }
            return best;
        }

        std::optional<FrameSize> query_display_pixel_size(CGDirectDisplayID display_id) noexcept {
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id);
            if (!mode)
                return std::nullopt;
            const size_t width = CGDisplayModeGetPixelWidth(mode);
            const size_t height = CGDisplayModeGetPixelHeight(mode);
            CGDisplayModeRelease(mode);
            if (width == 0 || height == 0 || width > static_cast<size_t>(std::numeric_limits<int>::max()) ||
                height > static_cast<size_t>(std::numeric_limits<int>::max())) {
                return std::nullopt;
            }
            return FrameSize{static_cast<int>(width), static_cast<int>(height)};
        }

        template <typename ObjT>
        class ScopedObjcRef final {
        public:
            ScopedObjcRef() = default;
            explicit ScopedObjcRef(ObjT ptr) noexcept
                : ptr_(ptr) {}
            ~ScopedObjcRef() { reset(); }

            ScopedObjcRef(const ScopedObjcRef&) = delete;
            ScopedObjcRef& operator=(const ScopedObjcRef&) = delete;

            ScopedObjcRef(ScopedObjcRef&& other) noexcept
                : ptr_(std::exchange(other.ptr_, nil)) {}

            ScopedObjcRef& operator=(ScopedObjcRef&& other) noexcept {
                if (this != &other) {
                    reset();
                    ptr_ = std::exchange(other.ptr_, nil);
                }
                return *this;
            }

            [[nodiscard]] ObjT get() const noexcept { return ptr_; }
            [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nil; }

            void reset(ObjT next = nil) noexcept {
                if (ptr_) {
                    @autoreleasepool {
                        [ptr_ release];
                    }
                }
                ptr_ = next;
            }

        private:
            ObjT ptr_ = nil;
        };

        struct CfArrayGuard {
            CFArrayRef ref = nullptr;
            explicit CfArrayGuard(CFArrayRef r) noexcept
                : ref(r) {}
            ~CfArrayGuard() {
                if (ref)
                    CFRelease(ref);
            }
            CfArrayGuard(const CfArrayGuard&) = delete;
            CfArrayGuard& operator=(const CfArrayGuard&) = delete;
        };

        struct WindowProbe {
            bool exists = false;
            bool onscreen = true;
            FrameSize pixel_size{};
        };

        WindowProbe probe_window(CGWindowID window_id) noexcept {
            WindowProbe result{};
            CfArrayGuard windows(CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, window_id));
            if (!windows.ref)
                return result;
            if (CFArrayGetCount(windows.ref) > 0) {
                const void* entry = CFArrayGetValueAtIndex(windows.ref, 0);
                if (entry && CFGetTypeID(entry) == CFDictionaryGetTypeID()) {
                    const auto info = static_cast<CFDictionaryRef>(entry);
                    result.exists = true;

                    const void* onscreen_val = CFDictionaryGetValue(info, kCGWindowIsOnscreen);
                    if (onscreen_val && CFGetTypeID(onscreen_val) == CFBooleanGetTypeID())
                        result.onscreen = CFBooleanGetValue(static_cast<CFBooleanRef>(onscreen_val));
                    else
                        result.onscreen = false;

                    const void* bounds_val = CFDictionaryGetValue(info, kCGWindowBounds);
                    CGRect bounds = CGRectZero;
                    if (bounds_val && CFGetTypeID(bounds_val) == CFDictionaryGetTypeID() &&
                        CGRectMakeWithDictionaryRepresentation(static_cast<CFDictionaryRef>(bounds_val), &bounds) &&
                        bounds.size.width >= 1.0 && bounds.size.height >= 1.0) {
                        const double scale = display_scale_factor(best_display_for_rect(bounds));
                        const auto pixel_w = checked_source_dim(bounds.size.width, scale);
                        const auto pixel_h = checked_source_dim(bounds.size.height, scale);
                        if (pixel_w && pixel_h)
                            result.pixel_size = FrameSize{*pixel_w, *pixel_h};
                    }
                }
            }
            return result;
        }

        API_AVAILABLE(macos(12.3))
        ScopedObjcRef<SCStreamConfiguration*> create_stream_configuration(FrameSize size,
                                                                          int max_fps,
                                                                          bool use_nv12,
                                                                          bool capture_cursor) {
            SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
            if (!config)
                return {};
            config.width = static_cast<size_t>(size.width);
            config.height = static_cast<size_t>(size.height);
            config.minimumFrameInterval = CMTimeMake(1, clamp_fps(max_fps));
            config.pixelFormat =
                use_nv12 ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_32BGRA;
            config.scalesToFit = YES;
            config.queueDepth = kSckQueueDepth;
            config.showsCursor = capture_cursor ? YES : NO;
            if (use_nv12)
                config.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
            config.colorSpaceName = kCGColorSpaceSRGB;
            return ScopedObjcRef<SCStreamConfiguration*>(config);
        }

        struct PendingOp {
            PendingOp()
                : done(dispatch_semaphore_create(0)) {}
            ~PendingOp() {
                @autoreleasepool {
                    [object release];
                }
                if (done)
                    dispatch_release(done);
            }
            PendingOp(const PendingOp&) = delete;
            PendingOp& operator=(const PendingOp&) = delete;

            dispatch_semaphore_t const done;
            id object = nil;
            bool failed = false;
            std::string error;
        };

        bool wait_pending(const PendingOp& pending, Duration timeout = kDefaultInitDeadline) noexcept {
            if (!pending.done)
                return false;
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
            return dispatch_semaphore_wait(pending.done, dispatch_time(DISPATCH_TIME_NOW, ns)) == 0;
        }

        API_AVAILABLE(macos(12.3))
        std::expected<ScopedObjcRef<SCDisplay*>, std::string> fetch_display(CGDirectDisplayID display_id) {
            const auto pending = std::make_shared<PendingOp>();
            if (!pending->done)
                return std::unexpected("ScreenCaptureKit: failed to create semaphore");
            [SCShareableContent
                getShareableContentWithCompletionHandler:^(SCShareableContent* content, NSError* error) {
                  @autoreleasepool {
                      try {
                          if (!content) {
                              pending->error = describe_ns_error(error);
                          } else {
                              for (SCDisplay* candidate in content.displays) {
                                  if (candidate.displayID == display_id) {
                                      pending->object = [candidate retain];
                                      break;
                                  }
                              }
                          }
                      } catch (...) {
                      }
                      dispatch_semaphore_signal(pending->done);
                  }
                }];
            if (!wait_pending(*pending))
                return std::unexpected("ScreenCaptureKit did not list displays in time");
            if (!pending->object) {
                return std::unexpected(pending->error.empty()
                                           ? "ScreenCaptureKit has no display " + std::to_string(display_id)
                                           : "ScreenCaptureKit cannot list displays: " + pending->error);
            }
            return ScopedObjcRef<SCDisplay*>([static_cast<SCDisplay*>(pending->object) retain]);
        }

        API_AVAILABLE(macos(12.3))
        std::expected<ScopedObjcRef<SCWindow*>, std::string> fetch_window(CGWindowID window_id) {
            const auto pending = std::make_shared<PendingOp>();
            if (!pending->done)
                return std::unexpected("ScreenCaptureKit: failed to create semaphore");
            [SCShareableContent
                getShareableContentWithCompletionHandler:^(SCShareableContent* content, NSError* error) {
                  @autoreleasepool {
                      try {
                          if (!content) {
                              pending->error = describe_ns_error(error);
                          } else {
                              for (SCWindow* candidate in content.windows) {
                                  if (candidate.windowID == window_id) {
                                      pending->object = [candidate retain];
                                      break;
                                  }
                              }
                          }
                      } catch (...) {
                      }
                      dispatch_semaphore_signal(pending->done);
                  }
                }];
            if (!wait_pending(*pending))
                return std::unexpected("ScreenCaptureKit did not list windows in time");
            if (!pending->object) {
                return std::unexpected(pending->error.empty()
                                           ? "ScreenCaptureKit has no window " + std::to_string(window_id)
                                           : "ScreenCaptureKit cannot list windows: " + pending->error);
            }
            return ScopedObjcRef<SCWindow*>([static_cast<SCWindow*>(pending->object) retain]);
        }

        struct CpuBufferPool : std::enable_shared_from_this<CpuBufferPool> {
            CpuBufferPool() { free_list.reserve(kMaxCpuPoolBuffers); }

            std::shared_ptr<std::vector<uint8_t>> acquire(size_t bytes) {
                std::unique_ptr<std::vector<uint8_t>> buf;
                {
                    std::scoped_lock lock(mutex);
                    if (!free_list.empty()) {
                        buf = std::move(free_list.back());
                        free_list.pop_back();
                    }
                }
                if (!buf)
                    buf = std::make_unique<std::vector<uint8_t>>();
                buf->resize(bytes);

                auto pool = shared_from_this();
                std::vector<uint8_t>* raw = buf.release();
                return std::shared_ptr<std::vector<uint8_t>>(
                    raw, [pool = std::move(pool)](std::vector<uint8_t>* ptr) noexcept {
                        if (!ptr)
                            return;
                        std::unique_ptr<std::vector<uint8_t>> owned(ptr);
                        std::scoped_lock lock(pool->mutex);
                        if (pool->free_list.size() < kMaxCpuPoolBuffers)
                            pool->free_list.push_back(std::move(owned));
                    });
            }

            std::mutex mutex;
            std::vector<std::unique_ptr<std::vector<uint8_t>>> free_list;
        };

        struct PixelBufferUnlockGuard {
            explicit PixelBufferUnlockGuard(CVPixelBufferRef buf) noexcept
                : buffer(buf) {}
            ~PixelBufferUnlockGuard() {
                if (buffer)
                    CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
            }
            PixelBufferUnlockGuard(const PixelBufferUnlockGuard&) = delete;
            PixelBufferUnlockGuard& operator=(const PixelBufferUnlockGuard&) = delete;

            CVPixelBufferRef buffer = nullptr;
        };

        Rect extract_content_rect(NSDictionary* info, int width, int height, bool nv12) noexcept {
            const Rect full{0, 0, width, height};
            if (!info)
                return full;
            if (@available(macOS 12.3, *)) {
                id rect_obj = info[SCStreamFrameInfoContentRect];
                if (!rect_obj || CFGetTypeID((__bridge CFTypeRef) rect_obj) != CFDictionaryGetTypeID())
                    return full;
                CGRect rect = CGRectZero;
                if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef) rect_obj, &rect) ||
                    CGRectIsEmpty(rect)) {
                    return full;
                }
                double scale = 1.0;
                NSNumber* scale_num = info[SCStreamFrameInfoScaleFactor];
                if (scale_num && [scale_num isKindOfClass:[NSNumber class]]) {
                    const double s = scale_num.doubleValue;
                    if (std::isfinite(s) && s >= 1.0 && s <= 4.0)
                        scale = s;
                }
                const auto x_opt = checked_clamped_coord(rect.origin.x, scale, width);
                const auto y_opt = checked_clamped_coord(rect.origin.y, scale, height);
                if (!x_opt || !y_opt)
                    return full;
                int x = *x_opt;
                int y = *y_opt;
                const auto w_opt = checked_clamped_coord(rect.size.width, scale, width - x);
                const auto h_opt = checked_clamped_coord(rect.size.height, scale, height - y);
                if (!w_opt || !h_opt)
                    return full;
                int w = *w_opt;
                int h = *h_opt;
                if (nv12) {
                    x &= ~1;
                    y &= ~1;
                    w = std::min(w & ~1, (width - x) & ~1);
                    h = std::min(h & ~1, (height - y) & ~1);
                }
                if (w <= 0 || h <= 0)
                    return full;
                return Rect{x, y, w, h};
            }
            return full;
        }

    } // namespace

    // Owns SCStream, DCSckStreamOutput, and sample dispatch queue across synchronized or
    // deferred async teardown so resources stay alive until stop/start actually finishes (MEDIUM-4/5).
    struct StreamResources {
            enum class Phase : uint8_t
            {
                Idle,
                Starting,
                Started,
                Stopping,
                Stopped,
            };

            StreamResources()
                : stop_pending(std::make_shared<PendingOp>()) {}

            ~StreamResources() {
                @autoreleasepool {
                    if (@available(macOS 12.3, *)) {
                        if (stream) {
                            if (output_added && output) {
                                NSError* rem_err = nil;
                                (void) [static_cast<SCStream*>(stream) removeStreamOutput:output
                                                                                     type:SCStreamOutputTypeScreen
                                                                                    error:&rem_err];
                                output_added = false;
                            }
                            [stream release];
                            stream = nil;
                        }
                        if (output) {
                            [output release];
                            output = nil;
                        }
                    }
                    if (queue) {
                        dispatch_release(queue);
                        queue = nullptr;
                    }
                }
            }

            StreamResources(const StreamResources&) = delete;
            StreamResources& operator=(const StreamResources&) = delete;

            void detach_output_and_drain(bool allow_queue_sync) noexcept {
                @autoreleasepool {
                    id local_stream = nil;
                    id local_output = nil;
                    dispatch_queue_t local_queue = nullptr;
                    bool need_remove = false;
                    {
                        std::scoped_lock lock(mutex);
                        if (cleaned_up)
                            return;
                        cleaned_up = true;
                        local_stream = stream;
                        stream = nil;
                        local_output = output;
                        output = nil;
                        local_queue = queue;
                        queue = nullptr;
                        need_remove = output_added;
                        output_added = false;
                        phase = Phase::Stopped;
                    }

                    if (@available(macOS 12.3, *)) {
                        if (local_stream && need_remove && local_output) {
                            NSError* remove_error = nil;
                            if (![static_cast<SCStream*>(local_stream) removeStreamOutput:local_output
                                                                                     type:SCStreamOutputTypeScreen
                                                                                    error:&remove_error]) {
                                log_async_noexcept(LogLevel::Warning,
                                                   "ScreenCaptureKit: removeStreamOutput failed: ",
                                                   remove_error);
                            }
                        }
                        [local_stream release];
                    }

                    if (local_queue) {
                        const bool on_self = (dispatch_get_specific(kSampleQueueSpecificKey) == local_queue);
                        if (allow_queue_sync && !on_self)
                            dispatch_sync_f(local_queue, nullptr, [](void*) {});
                        dispatch_release(local_queue);
                    }

                    if (@available(macOS 12.3, *)) {
                        [local_output release];
                    }
                }
            }

            std::mutex mutex;
            Phase phase = Phase::Idle;
            bool cancel_requested = false;
            bool defer_cleanup_to_stop_cb = false;
            bool output_added = false;
            bool cleaned_up = false;
            id stream = nil;
            id output = nil;
            dispatch_queue_t queue = nullptr;
            std::shared_ptr<PendingOp> stop_pending;
        };

        // Issues exactly one stopCaptureWithCompletionHandler: and defers final resource cleanup
        // until stop completes if the bounded wait times out (MEDIUM-4/5).
        void stop_and_cleanup_resources(const std::shared_ptr<StreamResources>& res,
                                        bool wait_for_completion,
                                        bool allow_queue_sync) noexcept {
            if (!res)
                return;

            id local_stream_retained = nil;
            std::shared_ptr<PendingOp> stop_pending;
            bool should_issue_stop = false;
            bool wait_only_for_in_flight_start = false;
            bool cleanup_immediately = false;

            {
                std::scoped_lock lock(res->mutex);
                res->cancel_requested = true;
                switch (res->phase) {
                    case StreamResources::Phase::Idle:
                    case StreamResources::Phase::Stopped:
                        cleanup_immediately = !res->cleaned_up;
                        break;
                    case StreamResources::Phase::Starting:
                        // Do not issue overlapping stopCapture while startCapture is still in flight;
                        // the start completion handler will either clean up on error or issue the single stop.
                        wait_only_for_in_flight_start = true;
                        break;
                    case StreamResources::Phase::Started:
                        res->phase = StreamResources::Phase::Stopping;
                        if (!wait_for_completion)
                            res->defer_cleanup_to_stop_cb = true;
                        if (res->stream) {
                            local_stream_retained = [res->stream retain];
                            stop_pending = res->stop_pending;
                            should_issue_stop = true;
                        } else {
                            cleanup_immediately = !res->cleaned_up;
                        }
                        break;
                    case StreamResources::Phase::Stopping:
                        // Stop already issued elsewhere.
                        break;
                }
            }

            if (wait_only_for_in_flight_start)
                return;

            if (cleanup_immediately) {
                res->detach_output_and_drain(allow_queue_sync);
                return;
            }

            if (!should_issue_stop)
                return;

            @autoreleasepool {
                if (@available(macOS 12.3, *)) {
                    // Completion block holds `res` so if stopCapture times out, cleanup runs cleanly
                    // once Apple's stop completion actually arrives (zero premature release).
                    const auto res_keep = res;
                    const auto pending_keep = stop_pending;
                    [static_cast<SCStream*>(local_stream_retained)
                        stopCaptureWithCompletionHandler:^(NSError* error) {
                          @autoreleasepool {
                              bool deferred_cleanup = false;
                              {
                                  std::scoped_lock lock(res_keep->mutex);
                                  res_keep->phase = StreamResources::Phase::Stopped;
                                  deferred_cleanup = res_keep->defer_cleanup_to_stop_cb && !res_keep->cleaned_up;
                              }
                              // Signal semaphore BEFORE any deferred diagnostics so completion cannot be delayed.
                              if (pending_keep && pending_keep->done)
                                  dispatch_semaphore_signal(pending_keep->done);
                              if (error) {
                                  log_async_noexcept(
                                      LogLevel::Warning, "ScreenCaptureKit: stopCapture error: ", error);
                              }
                              if (deferred_cleanup)
                                  res_keep->detach_output_and_drain(/*allow_queue_sync=*/false);
                          }
                        }];
                    [local_stream_retained release];

                    if (wait_for_completion) {
                        const bool stopped_in_time = stop_pending && wait_pending(*stop_pending);
                        if (stopped_in_time) {
                            res->detach_output_and_drain(allow_queue_sync);
                        } else {
                            bool already_stopped = false;
                            {
                                std::scoped_lock lock(res->mutex);
                                res->defer_cleanup_to_stop_cb = true;
                                already_stopped =
                                    (res->phase == StreamResources::Phase::Stopped) && !res->cleaned_up;
                            }
                            if (already_stopped) {
                                res->detach_output_and_drain(allow_queue_sync);
                            } else {
                                log_async_noexcept(
                                    LogLevel::Warning,
                                    "ScreenCaptureKit: stopCapture timed out; deferring stream cleanup until "
                                    "stop completion");
                            }
                        }
                    }
                } else {
                    [local_stream_retained release];
                    res->detach_output_and_drain(allow_queue_sync);
                }
            }
        }

    class SckFrames final {
    public:
        struct DeferredLog {
            LogLevel level = LogLevel::Info;
            std::string message;
        };

        SckFrames(bool allow_gpu_output, bool use_nv12, bool initial_demand)
            : allow_gpu_output_(allow_gpu_output)
            , use_nv12_(use_nv12)
            , active_demand_(initial_demand)
            , cpu_pool_(allow_gpu_output ? nullptr : std::make_shared<CpuBufferPool>())
            , outstanding_gpu_frames_(allow_gpu_output ? std::make_shared<std::atomic<int>>(0) : nullptr) {
            deferred_logs_.reserve(kMaxDeferredLogs);
        }

        void on_sample(CMSampleBufferRef sample) noexcept {
            if (!sample)
                return;
            try {
                if (@available(macOS 12.3, *)) {
                    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
                    if (!attachments || CFArrayGetCount(attachments) < 1)
                        return;
                    const void* first = CFArrayGetValueAtIndex(attachments, 0);
                    if (!first || CFGetTypeID(first) != CFDictionaryGetTypeID())
                        return;
                    NSDictionary* info = (__bridge NSDictionary*) first;
                    NSNumber* status_num = info[SCStreamFrameInfoStatus];
                    if (!status_num || ![status_num isKindOfClass:[NSNumber class]])
                        return;
                    const auto status = static_cast<SCFrameStatus>(status_num.integerValue);
                    switch (status) {
                        case SCFrameStatusComplete:
                        case SCFrameStatusStarted:
                            push_pixel_buffer(sample, info);
                            return;
                        case SCFrameStatusIdle:
                        case SCFrameStatusBlank:
                            return;
                        case SCFrameStatusSuspended:
                            set_paused();
                            return;
                        case SCFrameStatusStopped:
                            set_ended();
                            return;
                    }
                    enqueue_log(LogLevel::Error, "ScreenCaptureKit: unknown frame status");
                }
            } catch (...) {
            }
        }

        void on_stream_stopped_callback(NSError* error) noexcept {
            try {
                if (is_intentional_stop_error(error)) {
                    set_ended();
                    return;
                }
                std::string reason = "stream stopped with error: ";
                reason += describe_ns_error(error);
                on_stream_error(reason);
            } catch (...) {
                on_stream_error("stream stopped with error");
            }
        }

        void on_stream_error(std::string_view reason) noexcept {
            std::optional<CapturedFrame> discarded;
            {
                std::scoped_lock lock(mutex_);
                if (stopping_ || state_ == State::Failed || state_ == State::Ended)
                    return;
                state_ = State::Failed;
                try {
                    error_.assign(reason.data(), reason.size());
                } catch (...) {
                }
                discarded = std::move(latest_);
                latest_.reset();
                wake_event_ = true;
                enqueue_log_locked(LogLevel::Warning, "ScreenCaptureKit: ", reason);
            }
            discarded.reset();
            cv_.notify_all();
        }

        void mark_stopping() noexcept {
            std::optional<CapturedFrame> discarded;
            {
                std::scoped_lock lock(mutex_);
                stopping_ = true;
                wake_requested_ = true;
                discarded = std::move(latest_);
                latest_.reset();
            }
            discarded.reset();
            cv_.notify_all();
        }

        void wake() noexcept {
            {
                std::scoped_lock lock(mutex_);
                wake_requested_ = true;
            }
            cv_.notify_all();
        }

        void set_active_demand(bool active) noexcept { active_demand_.store(active, std::memory_order_relaxed); }

        [[nodiscard]] bool wait_for_frame(TimePoint deadline) noexcept {
            std::unique_lock lock(mutex_);
            const bool ready =
                cv_.wait_until(lock, deadline, [this] { return wake_event_ || wake_requested_ || stopping_; });
            const bool woken = wake_event_ || wake_requested_;
            wake_event_ = false;
            wake_requested_ = false;
            return ready || woken;
        }

        // Flushes logs produced on the sample/delegate queue from the safe poll() thread (HIGH-2).
        void flush_deferred_logs() noexcept {
            std::vector<DeferredLog> batch;
            {
                std::scoped_lock lock(mutex_);
                if (deferred_logs_.empty())
                    return;
                batch.swap(deferred_logs_);
            }
            for (const auto& entry : batch)
                log_noexcept(entry.level, entry.message);
        }

        [[nodiscard]] PollResult take() {
            flush_deferred_logs();

            std::scoped_lock lock(mutex_);
            wake_event_ = false;
            switch (state_) {
                case State::Running:
                    if (!latest_) {
                        if (!allow_gpu_output_ && !active_demand_.load(std::memory_order_relaxed))
                            cpu_refresh_requested_.store(true, std::memory_order_release);
                        return PollResult{
                            .status = PollStatus::NoFrame,
                            .frame = std::nullopt,
                            .message = {},
                            .fell_back_to_cpu = false,
                        };
                    }
                    {
                        PollResult res{
                            .status = PollStatus::Frame,
                            .frame = std::move(latest_),
                            .message = {},
                            .fell_back_to_cpu = false,
                        };
                        latest_.reset();
                        return res;
                    }
                case State::Paused:
                    return PollResult{
                        .status = PollStatus::Paused,
                        .frame = std::nullopt,
                        .message = "ScreenCaptureKit stream suspended",
                        .fell_back_to_cpu = false,
                    };
                case State::Ended:
                    return PollResult{
                        .status = PollStatus::Ended,
                        .frame = std::nullopt,
                        .message = "ScreenCaptureKit stream stopped",
                        .fell_back_to_cpu = false,
                    };
                case State::Failed:
                    return PollResult{
                        .status = PollStatus::Failed,
                        .frame = std::nullopt,
                        .message = error_,
                        .fell_back_to_cpu = false,
                    };
            }
            return PollResult{
                .status = PollStatus::Failed,
                .frame = std::nullopt,
                .message = "ScreenCaptureKit internal state error",
                .fell_back_to_cpu = false,
            };
        }

        [[nodiscard]] std::optional<FrameSize> observed_source_size() const noexcept {
            std::scoped_lock lock(mutex_);
            return observed_source_size_;
        }

    private:
        enum class State : uint8_t
        {
            Running,
            Paused,
            Ended,
            Failed,
        };

        void enqueue_log(LogLevel level, const char* message) noexcept {
            try {
                std::scoped_lock lock(mutex_);
                enqueue_log_locked(level, message, {});
            } catch (...) {
            }
        }

        void enqueue_log_locked(LogLevel level, const char* prefix, std::string_view suffix) noexcept {
            if (deferred_logs_.size() >= kMaxDeferredLogs)
                return;
            try {
                std::string full(prefix);
                if (!suffix.empty())
                    full.append(suffix.data(), suffix.size());
                deferred_logs_.push_back(DeferredLog{level, std::move(full)});
            } catch (...) {
            }
        }

        void set_paused() {
            std::optional<CapturedFrame> discarded;
            {
                std::scoped_lock lock(mutex_);
                if (stopping_ || state_ == State::Failed || state_ == State::Ended)
                    return;
                const bool changed = (state_ != State::Paused);
                state_ = State::Paused;
                discarded = std::move(latest_);
                latest_.reset();
                if (changed)
                    wake_event_ = true;
            }
            discarded.reset();
            cv_.notify_all();
        }

        void set_ended() {
            std::optional<CapturedFrame> discarded;
            {
                std::scoped_lock lock(mutex_);
                if (stopping_ || state_ == State::Failed || state_ == State::Ended)
                    return;
                state_ = State::Ended;
                discarded = std::move(latest_);
                latest_.reset();
                wake_event_ = true;
            }
            discarded.reset();
            cv_.notify_all();
        }

        void record_observed_size(NSDictionary* info) noexcept {
            if (!info)
                return;
            if (@available(macOS 12.3, *)) {
                id rect_obj = info[SCStreamFrameInfoContentRect];
                if (!rect_obj || CFGetTypeID((__bridge CFTypeRef) rect_obj) != CFDictionaryGetTypeID())
                    return;
                CGRect rect = CGRectZero;
                if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef) rect_obj, &rect) ||
                    !std::isfinite(rect.size.width) || !std::isfinite(rect.size.height) || rect.size.width <= 0.0 ||
                    rect.size.height <= 0.0) {
                    return;
                }
                double scale_factor = 1.0;
                NSNumber* scale_num = info[SCStreamFrameInfoScaleFactor];
                if (scale_num && [scale_num isKindOfClass:[NSNumber class]]) {
                    const double s = scale_num.doubleValue;
                    if (std::isfinite(s) && s >= 1.0 && s <= 4.0)
                        scale_factor = s;
                }
                double content_scale = 1.0;
                NSNumber* content_scale_num = info[SCStreamFrameInfoContentScale];
                if (content_scale_num && [content_scale_num isKindOfClass:[NSNumber class]]) {
                    const double cs = content_scale_num.doubleValue;
                    if (std::isfinite(cs) && cs > 0.05 && cs <= 8.0)
                        content_scale = cs;
                }
                const auto src_w = checked_source_dim(rect.size.width, scale_factor / content_scale);
                const auto src_h = checked_source_dim(rect.size.height, scale_factor / content_scale);
                if (src_w && src_h) {
                    std::scoped_lock lock(mutex_);
                    observed_source_size_ = FrameSize{*src_w, *src_h};
                }
            }
        }

        void push_pixel_buffer(CMSampleBufferRef sample, NSDictionary* info) {
            CVPixelBufferRef buffer = CMSampleBufferGetImageBuffer(sample);
            if (!buffer)
                return;

            record_observed_size(info);

            const OSType format = CVPixelBufferGetPixelFormatType(buffer);
            const OSType expected_format =
                use_nv12_ ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_32BGRA;
            if (format != expected_format) {
                on_stream_error("ScreenCaptureKit delivered unexpected pixel format");
                return;
            }

            const size_t raw_w = CVPixelBufferGetWidth(buffer);
            const size_t raw_h = CVPixelBufferGetHeight(buffer);
            if (raw_w == 0 || raw_h == 0 || raw_w > static_cast<size_t>(kMaxFrameDimension) ||
                raw_h > static_cast<size_t>(kMaxFrameDimension)) {
                return;
            }
            const int width = static_cast<int>(raw_w);
            const int height = static_cast<int>(raw_h);
            const int64_t arrival_us = steady_now_us();
            const int64_t capture_us = sample_timestamp_us(sample, arrival_us);

            CapturedFrame frame{};
            frame.timing = FrameTiming{
                .capture_ts_us = capture_us,
                .arrival_ts_us = arrival_us,
                .repeated = false,
            };
            frame.color_space = use_nv12_ ? ColorSpace::Bt709Limited : ColorSpace::Srgb;

            if (allow_gpu_output_) {
                std::optional<CapturedFrame> superseded;
                {
                    std::scoped_lock lock(mutex_);
                    if (stopping_ || state_ == State::Failed || state_ == State::Ended)
                        return;
                    superseded = std::move(latest_);
                    latest_.reset();
                }
                superseded.reset();

                const int prev_outstanding = outstanding_gpu_frames_->fetch_add(1, std::memory_order_acq_rel);
                if (prev_outstanding >= kMaxOutstandingGpuFrames) {
                    outstanding_gpu_frames_->fetch_sub(1, std::memory_order_acq_rel);
                    if (!gpu_pool_pressure_logged_.exchange(true, std::memory_order_relaxed)) {
                        enqueue_log(LogLevel::Warning,
                                    "ScreenCaptureKit: downstream holds too many CVPixelBuffers; dropping frame to "
                                    "preserve surface pool");
                    }
                    return;
                }
                gpu_pool_pressure_logged_.store(false, std::memory_order_relaxed);

                CVPixelBufferRef retained = CVPixelBufferRetain(buffer);
                if (!retained) {
                    outstanding_gpu_frames_->fetch_sub(1, std::memory_order_acq_rel);
                    return;
                }
                auto counter = outstanding_gpu_frames_;
                std::shared_ptr<const void> keep_alive(
                    retained, [counter = std::move(counter)](const void* ptr) noexcept {
                        if (ptr)
                            CVPixelBufferRelease(static_cast<CVPixelBufferRef>(const_cast<void*>(ptr)));
                        counter->fetch_sub(1, std::memory_order_acq_rel);
                    });
                const Rect content = extract_content_rect(info, width, height, use_nv12_);
                frame.surface = CvPixelSurface{
                    .pixel_buffer = retained,
                    .width = width,
                    .height = height,
                    .content = content,
                    .is_nv12_420v = use_nv12_,
                };
                frame.keep_alive = std::move(keep_alive);
            } else {
                const bool should_copy = active_demand_.load(std::memory_order_relaxed) ||
                                         cpu_refresh_requested_.exchange(false, std::memory_order_acq_rel);
                if (!should_copy) {
                    std::scoped_lock lock(mutex_);
                    if (!stopping_ && state_ == State::Paused)
                        state_ = State::Running;
                    return;
                }
                if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
                    return;
                PixelBufferUnlockGuard unlock_guard{buffer};

                const auto* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
                const size_t src_stride = CVPixelBufferGetBytesPerRow(buffer);
                const int dst_stride = width * 4;
                const auto total_bytes = checked_bgra_bytes(width, height, dst_stride);
                if (!src || !total_bytes || src_stride < static_cast<size_t>(dst_stride))
                    return;

                auto storage = cpu_pool_->acquire(*total_bytes);
                if (!storage || storage->size() < *total_bytes)
                    return;
                if (src_stride == static_cast<size_t>(dst_stride)) {
                    std::memcpy(storage->data(), src, *total_bytes);
                } else {
                    uint8_t* dst = storage->data();
                    for (int row = 0; row < height; ++row) {
                        std::memcpy(dst + static_cast<size_t>(row) * static_cast<size_t>(dst_stride),
                                    src + static_cast<size_t>(row) * src_stride,
                                    static_cast<size_t>(dst_stride));
                    }
                }
                frame.surface = CpuBgraSurface{
                    .data = storage->data(),
                    .stride = dst_stride,
                    .width = width,
                    .height = height,
                };
                frame.keep_alive = std::move(storage);
            }

            std::optional<CapturedFrame> replaced;
            {
                std::scoped_lock lock(mutex_);
                if (stopping_ || state_ == State::Failed || state_ == State::Ended)
                    return;
                state_ = State::Running;
                frame.sequence = ++sequence_;
                replaced = std::move(latest_);
                latest_ = std::move(frame);
                wake_event_ = true;
            }
            replaced.reset();
            cv_.notify_one();
        }

        const bool allow_gpu_output_;
        const bool use_nv12_;
        std::atomic<bool> active_demand_{true};
        std::atomic<bool> cpu_refresh_requested_{false};
        std::atomic<bool> gpu_pool_pressure_logged_{false};
        std::shared_ptr<CpuBufferPool> cpu_pool_;
        std::shared_ptr<std::atomic<int>> outstanding_gpu_frames_;

        mutable std::mutex mutex_;
        std::condition_variable cv_;
        State state_ = State::Running;
        bool stopping_ = false;
        bool wake_event_ = false;
        bool wake_requested_ = false;
        uint64_t sequence_ = 0;
        std::optional<CapturedFrame> latest_;
        std::optional<FrameSize> observed_source_size_;
        std::string error_;
        std::vector<DeferredLog> deferred_logs_;
    };

} // namespace dcapture::macos::detail

API_AVAILABLE(macos(12.3))
@interface DCSckStreamOutput : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithFrames:(const std::shared_ptr<dcapture::macos::detail::SckFrames>&)frames;
@end

@implementation DCSckStreamOutput {
    std::shared_ptr<dcapture::macos::detail::SckFrames> _frames;
}

- (instancetype)initWithFrames:(const std::shared_ptr<dcapture::macos::detail::SckFrames>&)frames {
    if ((self = [super init]))
        _frames = frames;
    return self;
}

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    @autoreleasepool {
        (void) stream;
        if (type == SCStreamOutputTypeScreen && _frames)
            _frames->on_sample(sampleBuffer);
    }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    @autoreleasepool {
        (void) stream;
        if (_frames)
            _frames->on_stream_stopped_callback(error);
    }
}

@end

namespace dcapture::macos {

    struct SckCaptureBackend::Impl {
        enum class TargetKind : uint8_t
        {
            Display,
            Window,
            PickerFilter,
        };

        Impl(TargetKind target_kind_in,
             uint32_t target_id_in,
             FrameSize max_size_in,
             int max_fps_in,
             FrameSize initial_size,
             bool use_nv12_in,
             bool capture_cursor_in,
             bool initial_hidden,
             std::shared_ptr<detail::SckFrames> frames_in,
             std::shared_ptr<void> filter_keep_alive_in)
            : target_kind(target_kind_in)
            , target_id(target_id_in)
            , max_size(max_size_in)
            , max_fps(max_fps_in)
            , current_size(initial_size)
            , use_nv12(use_nv12_in)
            , capture_cursor(capture_cursor_in)
            , target_hidden(initial_hidden)
            , next_resize_check(Clock::now() + detail::kResizeCheckInterval)
            , frames(std::move(frames_in))
            , filter_keep_alive(std::move(filter_keep_alive_in))
            , resources(std::make_shared<detail::StreamResources>()) {
            resources->queue = dispatch_queue_create(
                "dcapture.sck.samples",
                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
            if (resources->queue) {
                dispatch_queue_set_specific(
                    resources->queue, detail::kSampleQueueSpecificKey, resources->queue, nullptr);
            }
            if (@available(macOS 12.3, *)) {
                resources->output = [[DCSckStreamOutput alloc] initWithFrames:frames];
            }
        }

        ~Impl() { teardown(); }

        Impl(const Impl&) = delete;
        Impl& operator=(const Impl&) = delete;

        void teardown() noexcept {
            std::shared_ptr<detail::StreamResources> local_res;
            std::shared_ptr<void> local_filter;
            {
                std::scoped_lock lock(op_mutex);
                if (torn_down)
                    return;
                torn_down = true;
                local_res = std::move(resources);
                local_filter = std::move(filter_keep_alive);
            }

            if (frames)
                frames->mark_stopping();

            bool on_sample_queue = false;
            if (local_res) {
                std::scoped_lock lock(local_res->mutex);
                on_sample_queue = local_res->queue &&
                                  (dispatch_get_specific(detail::kSampleQueueSpecificKey) == local_res->queue);
            }

            if (on_sample_queue) {
                struct DeferredStop {
                    std::shared_ptr<detail::StreamResources> res;
                    std::shared_ptr<void> filter;
                };
                auto* ctx = new (std::nothrow) DeferredStop{std::move(local_res), std::move(local_filter)};
                if (ctx) {
                    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ctx, [](void* raw) {
                        auto* p = static_cast<DeferredStop*>(raw);
                        @autoreleasepool {
                            detail::stop_and_cleanup_resources(p->res, /*wait_for_completion=*/false, false);
                            p->filter.reset();
                        }
                        delete p;
                    });
                    return;
                }
                @autoreleasepool {
                    detail::stop_and_cleanup_resources(local_res, /*wait_for_completion=*/false, false);
                    local_filter.reset();
                }
                return;
            }

            @autoreleasepool {
                detail::stop_and_cleanup_resources(local_res, /*wait_for_completion=*/true, true);
                local_filter.reset();
            }
        }

        void check_dynamic_resize() {
            const TimePoint now = Clock::now();
            FrameSize prev_size{};
            TargetKind kind_snapshot = TargetKind::Display;
            uint32_t id_snapshot = 0;
            std::shared_ptr<void> filter_snapshot;
            std::shared_ptr<detail::StreamResources> res_snapshot;
            {
                std::scoped_lock lock(op_mutex);
                if (torn_down || now < next_resize_check)
                    return;
                next_resize_check = now + detail::kResizeCheckInterval;
                prev_size = current_size;
                kind_snapshot = target_kind;
                id_snapshot = target_id;
                filter_snapshot = filter_keep_alive;
                res_snapshot = resources;
            }

            std::optional<FrameSize> source_size;
            switch (kind_snapshot) {
                case TargetKind::Display:
                    target_hidden.store(false, std::memory_order_relaxed);
                    source_size = detail::query_display_pixel_size(static_cast<CGDirectDisplayID>(id_snapshot));
                    break;
                case TargetKind::Window: {
                    const auto probed = detail::probe_window(static_cast<CGWindowID>(id_snapshot));
                    if (probed.exists) {
                        target_hidden.store(!probed.onscreen, std::memory_order_relaxed);
                        if (!probed.pixel_size.empty())
                            source_size = probed.pixel_size;
                    }
                    if (!source_size && frames)
                        source_size = frames->observed_source_size();
                    break;
                }
                case TargetKind::PickerFilter:
                    target_hidden.store(false, std::memory_order_relaxed);
#if defined(__MAC_14_0)
                    @autoreleasepool {
                        if (@available(macOS 14.0, *)) {
                            if (filter_snapshot) {
                                auto* filter = static_cast<SCContentFilter*>(filter_snapshot.get());
                                const CGRect rect = filter.contentRect;
                                const float scale = filter.pointPixelScale;
                                if (!CGRectIsEmpty(rect)) {
                                    const double eff = (std::isfinite(scale) && scale >= 1.0f && scale <= 4.0f)
                                                           ? static_cast<double>(scale)
                                                           : 1.0;
                                    const auto w = detail::checked_source_dim(rect.size.width, eff);
                                    const auto h = detail::checked_source_dim(rect.size.height, eff);
                                    if (w && h)
                                        source_size = FrameSize{*w, *h};
                                }
                            }
                        }
                    }
#endif
                    if (!source_size && frames)
                        source_size = frames->observed_source_size();
                    break;
            }

            if (!source_size || !res_snapshot)
                return;
            const FrameSize next = detail::compute_output_size(*source_size, max_size, use_nv12);
            if (next.empty() || next == prev_size)
                return;
            if (resize_in_flight->exchange(true, std::memory_order_acq_rel))
                return;

            bool requested = false;
            @autoreleasepool {
                if (@available(macOS 12.3, *)) {
                    detail::ScopedObjcRef<SCStream*> stream_ref;
                    {
                        std::scoped_lock lock(res_snapshot->mutex);
                        if (res_snapshot->phase == detail::StreamResources::Phase::Started && res_snapshot->stream)
                            stream_ref.reset([static_cast<SCStream*>(res_snapshot->stream) retain]);
                    }
                    if (!stream_ref) {
                        resize_in_flight->store(false, std::memory_order_release);
                        return;
                    }
                    auto config = detail::create_stream_configuration(next, max_fps, use_nv12, capture_cursor);
                    if (!config) {
                        resize_in_flight->store(false, std::memory_order_release);
                        return;
                    }
                    const auto flag = resize_in_flight;
                    const auto applied_size = pending_applied_size;
                    [stream_ref.get()
                        updateConfiguration:config.get()
                          completionHandler:^(NSError* error) {
                            @autoreleasepool {
                                if (error) {
                                    detail::log_async_noexcept(
                                        LogLevel::Warning, "ScreenCaptureKit: updateConfiguration failed: ", error);
                                } else {
                                    std::scoped_lock lock(applied_size->mutex);
                                    applied_size->size = next;
                                }
                                flag->store(false, std::memory_order_release);
                            }
                          }];
                    requested = true;
                } else {
                    resize_in_flight->store(false, std::memory_order_release);
                }
            }
            if (requested) {
                try {
                    log_message(LogLevel::Info,
                                "ScreenCaptureKit: requested output resize to " + std::to_string(next.width) + "x" +
                                    std::to_string(next.height));
                } catch (...) {
                }
            }
        }

        void sync_applied_size() noexcept {
            std::optional<FrameSize> applied;
            {
                std::scoped_lock lock(pending_applied_size->mutex);
                if (pending_applied_size->size) {
                    applied = *pending_applied_size->size;
                    pending_applied_size->size.reset();
                }
            }
            if (applied) {
                std::scoped_lock lock(op_mutex);
                current_size = *applied;
            }
        }

        struct AppliedSizeState {
            std::mutex mutex;
            std::optional<FrameSize> size;
        };

        std::mutex op_mutex;
        const TargetKind target_kind;
        const uint32_t target_id;
        const FrameSize max_size;
        const int max_fps;
        FrameSize current_size;
        const bool use_nv12;
        const bool capture_cursor;
        std::atomic<bool> target_hidden{false};
        TimePoint next_resize_check;
        const std::shared_ptr<detail::SckFrames> frames;
        std::shared_ptr<void> filter_keep_alive;
        std::shared_ptr<detail::StreamResources> resources;
        std::shared_ptr<std::atomic<bool>> resize_in_flight = std::make_shared<std::atomic<bool>>(false);
        std::shared_ptr<AppliedSizeState> pending_applied_size = std::make_shared<AppliedSizeState>();
        bool torn_down = false;
    };

    SckCaptureBackend::SckCaptureBackend() = default;

    SckCaptureBackend::~SckCaptureBackend() { stop(); }

    std::string_view SckCaptureBackend::name() const noexcept { return "ScreenCaptureKit"; }

    bool SckCaptureBackend::is_gpu() const noexcept { return gpu_active_.load(std::memory_order_acquire); }

    std::expected<void, std::string> SckCaptureBackend::start(const CaptureConfig& config) {
        const bool initial_demand = config.initial_demand.any_active();
        uint64_t my_generation = 0;
        std::shared_ptr<PickerCancelToken> picker_cancel;
        {
            std::shared_ptr<Impl> prev_impl;
            std::shared_ptr<detail::SckFrames> prev_frames;
            std::shared_ptr<PickerCancelToken> prev_cancel;
            std::shared_ptr<detail::StreamResources> prev_pending;
            {
                std::scoped_lock lock(lifecycle_mutex_);
                my_generation = ++generation_;
                gpu_active_.store(false, std::memory_order_release);
                active_demand_.store(initial_demand, std::memory_order_release);
                prev_impl = std::move(impl_);
                prev_frames = std::move(frames_);
                prev_cancel = std::move(active_picker_cancel_);
                prev_pending = std::move(pending_resources_);
                picker_cancel = std::make_shared<PickerCancelToken>();
                active_picker_cancel_ = picker_cancel;
            }
            if (prev_cancel)
                prev_cancel->cancel();
            if (prev_pending) {
                std::scoped_lock lock(prev_pending->mutex);
                prev_pending->cancel_requested = true;
            }
            if (prev_frames)
                prev_frames->mark_stopping();
            if (prev_impl)
                prev_impl->teardown();
        }

        struct PickerCancelCleanup {
            SckCaptureBackend& self;
            std::shared_ptr<PickerCancelToken> token;
            ~PickerCancelCleanup() {
                std::scoped_lock lock(self.lifecycle_mutex_);
                if (self.active_picker_cancel_ == token)
                    self.active_picker_cancel_.reset();
            }
        } cancel_cleanup{*this, picker_cancel};

        if (@available(macOS 12.3, *)) {
            @autoreleasepool {
                if (NSClassFromString(@"SCStream") == nil)
                    return std::unexpected("ScreenCaptureKit is unavailable at runtime");

                const int fps = clamp_fps(config.max_fps);
                const bool allow_gpu = config.allow_gpu_output;
                const bool use_nv12 = allow_gpu && config.macos.prefer_nv12_420v;
                const bool use_picker = config.macos.use_system_picker || config.kind == SourceKind::Portal;

                Impl::TargetKind target_kind = Impl::TargetKind::Display;
                uint32_t target_id = 0;
                bool initial_hidden = false;
                FrameSize source_size{};
                detail::ScopedObjcRef<SCContentFilter*> filter;
                std::shared_ptr<void> filter_keep_alive;

                if (use_picker) {
                    auto picked = pick_content_filter(config.kind, kDefaultPickerTimeout, picker_cancel);
                    if (!picked)
                        return std::unexpected(picked.error());
                    target_kind = Impl::TargetKind::PickerFilter;
                    filter_keep_alive = std::move(picked->retained_filter);
                    filter.reset([static_cast<SCContentFilter*>(filter_keep_alive.get()) retain]);
                    source_size = picked->content_size;
                    if (source_size.empty()) {
                        const auto main_size = detail::query_display_pixel_size(CGMainDisplayID());
                        source_size = main_size ? *main_size : detail::kDefaultFallbackSize;
                    }
                } else {
                    switch (config.kind) {
                        case SourceKind::Screen: {
                            if (config.source_id < 0 ||
                                config.source_id > static_cast<int64_t>(std::numeric_limits<CGDirectDisplayID>::max())) {
                                return std::unexpected("ScreenCaptureKit: invalid display id " +
                                                       std::to_string(config.source_id));
                            }
                            const auto display_id = static_cast<CGDirectDisplayID>(config.source_id);
                            auto display = detail::fetch_display(display_id);
                            if (!display)
                                return std::unexpected(display.error());
                            const auto mode_size = detail::query_display_pixel_size(display_id);
                            if (mode_size) {
                                source_size = *mode_size;
                            } else if (display->get().width > 0 && display->get().height > 0) {
                                source_size = FrameSize{
                                    static_cast<int>(display->get().width),
                                    static_cast<int>(display->get().height),
                                };
                            }
                            filter.reset([[SCContentFilter alloc] initWithDisplay:display->get() excludingWindows:@[]]);
                            target_kind = Impl::TargetKind::Display;
                            target_id = display_id;
                            break;
                        }
                        case SourceKind::Window: {
                            if (config.source_id <= 0 ||
                                config.source_id > static_cast<int64_t>(std::numeric_limits<CGWindowID>::max())) {
                                return std::unexpected("ScreenCaptureKit: invalid window id " +
                                                       std::to_string(config.source_id));
                            }
                            const auto window_id = static_cast<CGWindowID>(config.source_id);
                            auto window = detail::fetch_window(window_id);
                            if (!window)
                                return std::unexpected(window.error());
                            filter.reset([[SCContentFilter alloc] initWithDesktopIndependentWindow:window->get()]);
                            const auto probed = detail::probe_window(window_id);
                            if (probed.exists)
                                initial_hidden = !probed.onscreen;
#if defined(__MAC_14_0)
                            if (@available(macOS 14.0, *)) {
                                if (filter) {
                                    const CGRect cr = filter.get().contentRect;
                                    const float sc = filter.get().pointPixelScale;
                                    if (!CGRectIsEmpty(cr) && std::isfinite(sc) && sc >= 1.0f && sc <= 4.0f) {
                                        const auto pw = detail::checked_source_dim(cr.size.width, sc);
                                        const auto ph = detail::checked_source_dim(cr.size.height, sc);
                                        if (pw && ph)
                                            source_size = FrameSize{*pw, *ph};
                                    }
                                }
                            }
#endif
                            if (source_size.empty() && probed.exists && !probed.pixel_size.empty()) {
                                source_size = probed.pixel_size;
                            } else if (source_size.empty()) {
                                const CGRect frame = window->get().frame;
                                if (frame.size.width > 0.0 && frame.size.height > 0.0) {
                                    const double scale =
                                        detail::display_scale_factor(detail::best_display_for_rect(frame));
                                    const auto pw = detail::checked_source_dim(frame.size.width, scale);
                                    const auto ph = detail::checked_source_dim(frame.size.height, scale);
                                    if (pw && ph)
                                        source_size = FrameSize{*pw, *ph};
                                }
                            }
                            target_kind = Impl::TargetKind::Window;
                            target_id = window_id;
                            break;
                        }
                        case SourceKind::Portal:
                            return std::unexpected("ScreenCaptureKit: system picker unavailable");
                    }
                }

                {
                    std::scoped_lock lock(lifecycle_mutex_);
                    if (generation_ != my_generation)
                        return std::unexpected("ScreenCaptureKit startup was cancelled");
                }

                if (!filter)
                    return std::unexpected("ScreenCaptureKit: failed to create content filter");

                const FrameSize output_size = detail::compute_output_size(source_size, config.max_size, use_nv12);
                if (output_size.empty())
                    return std::unexpected("ScreenCaptureKit: source has empty dimensions");

                const auto frames = std::make_shared<detail::SckFrames>(
                    allow_gpu, use_nv12, active_demand_.load(std::memory_order_acquire));
                auto impl = std::make_shared<Impl>(target_kind,
                                                   target_id,
                                                   config.max_size,
                                                   fps,
                                                   output_size,
                                                   use_nv12,
                                                   config.macos.capture_cursor,
                                                   initial_hidden,
                                                   frames,
                                                   std::move(filter_keep_alive));
                const auto res = impl->resources;
                if (!res || !res->queue || !res->output || !res->stop_pending || !res->stop_pending->done)
                    return std::unexpected("ScreenCaptureKit: failed to allocate capture resources");

                auto stream_cfg =
                    detail::create_stream_configuration(output_size, fps, use_nv12, config.macos.capture_cursor);
                if (!stream_cfg)
                    return std::unexpected("ScreenCaptureKit: failed to allocate stream configuration");

                res->stream = [[SCStream alloc] initWithFilter:filter.get()
                                                 configuration:stream_cfg.get()
                                                      delegate:static_cast<DCSckStreamOutput*>(res->output)];
                filter.reset();
                stream_cfg.reset();
                if (!res->stream)
                    return std::unexpected("ScreenCaptureKit: failed to create SCStream");

                NSError* add_error = nil;
                if (![static_cast<SCStream*>(res->stream)
                        addStreamOutput:static_cast<DCSckStreamOutput*>(res->output)
                                   type:SCStreamOutputTypeScreen
                     sampleHandlerQueue:res->queue
                                  error:&add_error]) {
                    return std::unexpected("ScreenCaptureKit rejected stream output: " +
                                           detail::describe_ns_error(add_error));
                }
                {
                    std::scoped_lock lock(res->mutex);
                    res->output_added = true;
                    res->phase = detail::StreamResources::Phase::Starting;
                }

                // Register pending resources under lifecycle_mutex_ so a concurrent stop() immediately
                // propagates cancel_requested into the starting stream state machine.
                {
                    std::scoped_lock lock(lifecycle_mutex_);
                    if (generation_ != my_generation) {
                        res->detach_output_and_drain(/*allow_queue_sync=*/true);
                        return std::unexpected("ScreenCaptureKit startup was cancelled");
                    }
                    pending_resources_ = res;
                }

                struct PendingResourcesCleanup {
                    SckCaptureBackend& self;
                    std::shared_ptr<detail::StreamResources> target;
                    ~PendingResourcesCleanup() {
                        std::scoped_lock lock(self.lifecycle_mutex_);
                        if (self.pending_resources_ == target)
                            self.pending_resources_.reset();
                    }
                } pending_cleanup{*this, res};

                const auto start_pending = std::make_shared<detail::PendingOp>();
                if (!start_pending->done) {
                    res->detach_output_and_drain(/*allow_queue_sync=*/true);
                    return std::unexpected("ScreenCaptureKit: failed to create start semaphore");
                }

                // Unified start/cancel coordination: if start times out or is cancelled while in flight,
                // this completion handler issues the single stopCapture and cleans up resources (MEDIUM-4/5).
                [static_cast<SCStream*>(res->stream) startCaptureWithCompletionHandler:^(NSError* failure) {
                  @autoreleasepool {
                      bool trigger_late_stop = false;
                      bool cleanup_on_failure = false;
                      if (failure) {
                          start_pending->failed = true;
                          try {
                              start_pending->error = detail::describe_ns_error(failure);
                          } catch (...) {
                          }
                          std::scoped_lock lock(res->mutex);
                          res->phase = detail::StreamResources::Phase::Stopped;
                          cleanup_on_failure = res->cancel_requested && !res->cleaned_up;
                      } else {
                          std::scoped_lock lock(res->mutex);
                          if (res->cancel_requested) {
                              res->phase = detail::StreamResources::Phase::Started;
                              trigger_late_stop = true;
                          } else {
                              res->phase = detail::StreamResources::Phase::Started;
                          }
                      }
                      dispatch_semaphore_signal(start_pending->done);

                      if (trigger_late_stop) {
                          detail::stop_and_cleanup_resources(res, /*wait_for_completion=*/false, false);
                      } else if (cleanup_on_failure) {
                          res->detach_output_and_drain(/*allow_queue_sync=*/false);
                      }
                  }
                }];

                if (!detail::wait_pending(*start_pending)) {
                    impl->teardown();
                    return std::unexpected("ScreenCaptureKit did not start in time");
                }
                if (start_pending->failed) {
                    impl->teardown();
                    return std::unexpected(start_pending->error.empty()
                                               ? "ScreenCaptureKit did not start"
                                               : "ScreenCaptureKit did not start: " + start_pending->error);
                }

                // MEDIUM-3: Commit impl_, frames_, gpu_active_, and reconciled demand atomically
                // inside the generation-validated critical section.
                bool superseded = false;
                {
                    std::scoped_lock lock(lifecycle_mutex_);
                    if (generation_ != my_generation) {
                        superseded = true;
                    } else {
                        frames->set_active_demand(active_demand_.load(std::memory_order_acquire));
                        frames_ = frames;
                        impl_ = impl;
                        gpu_active_.store(allow_gpu, std::memory_order_release);
                    }
                }
                if (superseded) {
                    impl->teardown();
                    return std::unexpected("ScreenCaptureKit startup was cancelled");
                }
                return {};
            }
        }

        return std::unexpected("ScreenCaptureKit requires macOS 12.3 or later");
    }

    void SckCaptureBackend::stop() noexcept {
        std::shared_ptr<detail::SckFrames> old_frames;
        std::shared_ptr<Impl> old_impl;
        std::shared_ptr<PickerCancelToken> old_cancel;
        std::shared_ptr<detail::StreamResources> old_pending;
        {
            std::scoped_lock lock(lifecycle_mutex_);
            ++generation_;
            gpu_active_.store(false, std::memory_order_release);
            old_frames = std::move(frames_);
            old_impl = std::move(impl_);
            old_cancel = std::move(active_picker_cancel_);
            old_pending = std::move(pending_resources_);
        }
        if (old_cancel)
            old_cancel->cancel();
        if (old_pending) {
            std::scoped_lock lock(old_pending->mutex);
            old_pending->cancel_requested = true;
        }
        if (old_frames)
            old_frames->mark_stopping();
        if (old_impl)
            old_impl->teardown();
    }

    PollResult SckCaptureBackend::poll() {
        std::shared_ptr<Impl> active;
        {
            std::scoped_lock lock(lifecycle_mutex_);
            active = impl_;
        }
        if (!active) {
            return PollResult{
                .status = PollStatus::Failed,
                .frame = std::nullopt,
                .message = "ScreenCaptureKit backend is not started",
                .fell_back_to_cpu = false,
            };
        }
        active->sync_applied_size();
        active->check_dynamic_resize();
        return active->frames->take();
    }

    bool SckCaptureBackend::wait_for_frame(TimePoint deadline) noexcept {
        std::shared_ptr<detail::SckFrames> frames;
        {
            std::scoped_lock lock(lifecycle_mutex_);
            frames = frames_;
        }
        if (!frames)
            return false;
        return frames->wait_for_frame(deadline);
    }

    void SckCaptureBackend::wake() noexcept {
        // MEDIUM-10: Generic wake() wakes frame waiting only; explicit cancellation belongs to stop().
        std::shared_ptr<detail::SckFrames> frames;
        {
            std::scoped_lock lock(lifecycle_mutex_);
            frames = frames_;
        }
        if (frames)
            frames->wake();
    }

    void SckCaptureBackend::set_active_demand(bool active) noexcept {
        std::shared_ptr<detail::SckFrames> frames;
        {
            std::scoped_lock lock(lifecycle_mutex_);
            active_demand_.store(active, std::memory_order_release);
            frames = frames_;
        }
        if (frames)
            frames->set_active_demand(active);
    }

    bool SckCaptureBackend::is_target_hidden() const noexcept {
        std::shared_ptr<Impl> active;
        {
            std::scoped_lock lock(lifecycle_mutex_);
            active = impl_;
        }
        return active ? active->target_hidden.load(std::memory_order_relaxed) : false;
    }

} // namespace dcapture::macos
