#include "sck_picker.hpp"

#if __has_feature(objc_arc)
#error "dcapture macOS backend must be compiled with manual retain-release (without -fobjc-arc)"
#endif

#import <AvailabilityMacros.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace dcapture::macos {

    namespace {

        [[maybe_unused]] std::string describe_ns_error(NSError* error) {
            if (!error)
                return "unknown error";
            const char* text = error.localizedDescription.UTF8String;
            return std::string(text ? text : "") + " (" + std::to_string(static_cast<long long>(error.code)) + ")";
        }

        // Validates source pixel dimensions against representable positive int range (before downscaling).
        [[maybe_unused]] std::optional<int> checked_source_dim(double points, double scale) noexcept {
            if (!std::isfinite(points) || !std::isfinite(scale) || points <= 0.0 || scale <= 0.0)
                return std::nullopt;
            const double scaled = points * scale;
            if (!std::isfinite(scaled) || scaled < 1.0 ||
                scaled > static_cast<double>(std::numeric_limits<int>::max() - 1)) {
                return std::nullopt;
            }
            const long long rounded = std::llround(scaled);
            if (rounded <= 0 || rounded > std::numeric_limits<int>::max())
                return std::nullopt;
            return static_cast<int>(rounded);
        }

#if defined(__MAC_14_0)
        // Single-flight coordinator for the process-wide SCContentSharingPicker singleton.
        struct PickerCoordinator {
            std::mutex mutex;
            bool in_use = false;
            uint64_t generation = 0;
        };

        PickerCoordinator& picker_coordinator() noexcept {
            static PickerCoordinator coordinator;
            return coordinator;
        }

        struct PickerWaitState {
            PickerWaitState(SourceKind kind, uint64_t gen, TimePoint dl)
                : requested_kind(kind)
                , generation(gen)
                , deadline(dl) {}

            ~PickerWaitState() {
                @autoreleasepool {
                    [saved_default_config release];
                    saved_default_config = nil;
                }
            }

            PickerWaitState(const PickerWaitState&) = delete;
            PickerWaitState& operator=(const PickerWaitState&) = delete;

            const SourceKind requested_kind;
            const uint64_t generation;
            const TimePoint deadline;

            std::mutex mutex;
            std::condition_variable cv;
            bool settled = false;
            bool cancelled = false;
            bool timed_out = false;
            bool presented = false;
            bool saved_active = false;
            id saved_default_config = nil;
            std::shared_ptr<void> retained_filter;
            FrameSize content_size{};
            std::string error;
        };

        API_AVAILABLE(macos(14.0))
        FrameSize extract_filter_pixel_size(SCContentFilter* filter) {
            if (!filter)
                return {};
            CGRect rect = filter.contentRect;
            float scale = filter.pointPixelScale;
            if (CGRectIsEmpty(rect) || !std::isfinite(scale) || scale <= 0.0f) {
                SCShareableContentInfo* info = [SCShareableContent infoForFilter:filter];
                if (info) {
                    rect = info.contentRect;
                    scale = info.pointPixelScale;
                }
            }
            if (CGRectIsEmpty(rect))
                return {};
            const double effective_scale =
                (std::isfinite(scale) && scale >= 1.0f && scale <= 4.0f) ? static_cast<double>(scale) : 1.0;
            const auto width = checked_source_dim(rect.size.width, effective_scale);
            const auto height = checked_source_dim(rect.size.height, effective_scale);
            if (!width || !height)
                return {};
            return FrameSize{*width, *height};
        }

        API_AVAILABLE(macos(14.0))
        bool filter_matches_kind(SCContentFilter* filter, SourceKind kind) noexcept {
            if (!filter)
                return false;
            const SCShareableContentStyle style = filter.style;
            if (style == SCShareableContentStyleNone)
                return true;
            switch (kind) {
                case SourceKind::Screen:
                    return style == SCShareableContentStyleDisplay;
                case SourceKind::Window:
                    return style == SCShareableContentStyleWindow;
                case SourceKind::Portal:
                    return style == SCShareableContentStyleDisplay || style == SCShareableContentStyleWindow;
            }
            return false;
        }

        API_AVAILABLE(macos(14.0))
        std::shared_ptr<void> wrap_retained_filter(SCContentFilter* filter) {
            if (!filter)
                return {};
            SCContentFilter* retained = [filter retain];
            return std::shared_ptr<void>(retained, [](void* ptr) noexcept {
                if (!ptr)
                    return;
                @autoreleasepool {
                    [static_cast<SCContentFilter*>(ptr) release];
                }
            });
        }
#endif

    } // namespace

    struct PickerCancelToken::State {
        std::mutex mutex;
        std::atomic<bool> is_cancelled{false};
#if defined(__MAC_14_0)
        std::weak_ptr<PickerWaitState> wait_state;
#endif
    };

    PickerCancelToken::PickerCancelToken()
        : state_(std::make_shared<State>()) {}

    PickerCancelToken::~PickerCancelToken() = default;

    void PickerCancelToken::cancel() noexcept {
        state_->is_cancelled.store(true, std::memory_order_release);
#if defined(__MAC_14_0)
        // Promote weak_ptr to strong shared_ptr so PickerWaitState and its condition_variable
        // stay alive across notify_all() (fixes HIGH-1 UAF).
        std::shared_ptr<PickerWaitState> ws;
        {
            std::scoped_lock lock(state_->mutex);
            ws = state_->wait_state.lock();
        }
        if (ws) {
            bool notify = false;
            {
                std::scoped_lock lock(ws->mutex);
                // Atomically settle as cancelled so a concurrent selection cannot override it (MEDIUM-1).
                if (!ws->settled) {
                    ws->settled = true;
                    ws->cancelled = true;
                    notify = true;
                }
            }
            if (notify)
                ws->cv.notify_all();
        }
#endif
    }

    bool PickerCancelToken::cancelled() const noexcept { return state_->is_cancelled.load(std::memory_order_acquire); }

} // namespace dcapture::macos

#if defined(__MAC_14_0)

API_AVAILABLE(macos(14.0))
@interface DCSckPickerObserver : NSObject <SCContentSharingPickerObserver>
- (instancetype)initWithState:(const std::shared_ptr<dcapture::macos::PickerWaitState>&)state;
@end

@implementation DCSckPickerObserver {
    std::shared_ptr<dcapture::macos::PickerWaitState> _state;
}

- (instancetype)initWithState:(const std::shared_ptr<dcapture::macos::PickerWaitState>&)state {
    if ((self = [super init]))
        _state = state;
    return self;
}

- (void)contentSharingPicker:(SCContentSharingPicker*)picker
         didUpdateWithFilter:(SCContentFilter*)filter
                   forStream:(SCStream*)stream {
    @autoreleasepool {
        (void) picker;
        // Only accept updates for a newly picked stream; ignore updates belonging to unrelated streams.
        if (stream != nil || !_state)
            return;
        try {
            if (!dcapture::macos::filter_matches_kind(filter, _state->requested_kind)) {
                {
                    std::scoped_lock lock(_state->mutex);
                    if (_state->settled)
                        return;
                    _state->error = "ScreenCaptureKit content sharing picker returned an unexpected source type";
                    _state->settled = true;
                }
                _state->cv.notify_all();
                return;
            }
            std::shared_ptr<void> wrapped = dcapture::macos::wrap_retained_filter(filter);
            const dcapture::FrameSize size = dcapture::macos::extract_filter_pixel_size(filter);
            {
                std::scoped_lock lock(_state->mutex);
                if (_state->settled || dcapture::Clock::now() >= _state->deadline)
                    return;
                _state->retained_filter = std::move(wrapped);
                _state->content_size = size;
                _state->settled = true;
            }
            _state->cv.notify_all();
        } catch (...) {
            {
                std::scoped_lock lock(_state->mutex);
                if (!_state->settled)
                    _state->settled = true;
            }
            _state->cv.notify_all();
        }
    }
}

- (void)contentSharingPicker:(SCContentSharingPicker*)picker didCancelForStream:(SCStream*)stream {
    @autoreleasepool {
        (void) picker;
        if (stream != nil || !_state)
            return;
        {
            std::scoped_lock lock(_state->mutex);
            if (_state->settled)
                return;
            _state->cancelled = true;
            _state->settled = true;
        }
        _state->cv.notify_all();
    }
}

- (void)contentSharingPickerStartDidFailWithError:(NSError*)error {
    @autoreleasepool {
        if (!_state)
            return;
        try {
            const std::string description = dcapture::macos::describe_ns_error(error);
            {
                std::scoped_lock lock(_state->mutex);
                if (_state->settled)
                    return;
                _state->error = "ScreenCaptureKit content sharing picker failed: " + description;
                _state->settled = true;
            }
        } catch (...) {
            std::scoped_lock lock(_state->mutex);
            if (!_state->settled)
                _state->settled = true;
        }
        _state->cv.notify_all();
    }
}

@end

#endif

namespace dcapture::macos {

    bool picker_runtime_available() noexcept {
        @autoreleasepool {
#if defined(__MAC_14_0)
            if (@available(macOS 14.0, *)) {
                return NSClassFromString(@"SCContentSharingPicker") != nil;
            }
#endif
            return false;
        }
    }

    std::expected<PickedContentFilter, std::string>
    pick_content_filter(SourceKind kind, Duration timeout, const std::shared_ptr<PickerCancelToken>& cancel_token) {
        @autoreleasepool {
#if defined(__MAC_14_0)
            if (@available(macOS 14.0, *)) {
                if (NSClassFromString(@"SCContentSharingPicker") == nil)
                    return std::unexpected("SCContentSharingPicker requires macOS 14+");

                // HIGH-3: Reject blocking main-thread picker invocation to avoid recursive
                // CFRunLoopRunInMode reentrancy deadlocks with application/session lifecycle locks.
                if ([NSThread isMainThread]) {
                    return std::unexpected(
                        "SCContentSharingPicker cannot block synchronously on the main thread; "
                        "start capture from a background thread");
                }

                if (cancel_token && cancel_token->cancelled())
                    return std::unexpected("ScreenCaptureKit content sharing picker was cancelled");

                SCContentSharingPickerMode allowed_modes = 0;
                SCShareableContentStyle present_style = SCShareableContentStyleNone;
                switch (kind) {
                    case SourceKind::Screen:
                        allowed_modes = SCContentSharingPickerModeSingleDisplay;
                        present_style = SCShareableContentStyleDisplay;
                        break;
                    case SourceKind::Window:
                        allowed_modes = SCContentSharingPickerModeSingleWindow;
                        present_style = SCShareableContentStyleWindow;
                        break;
                    case SourceKind::Portal:
                        allowed_modes =
                            SCContentSharingPickerModeSingleDisplay | SCContentSharingPickerModeSingleWindow;
                        present_style = SCShareableContentStyleNone;
                        break;
                }
                if (allowed_modes == 0) {
                    log_message(LogLevel::Error,
                                "SCContentSharingPicker: unknown source kind " +
                                    std::to_string(static_cast<int>(kind)));
                    return std::unexpected("SCContentSharingPicker: unsupported source kind");
                }

                uint64_t generation = 0;
                {
                    auto& coord = picker_coordinator();
                    std::scoped_lock lock(coord.mutex);
                    if (coord.in_use)
                        return std::unexpected("ScreenCaptureKit content sharing picker is already active");
                    coord.in_use = true;
                    generation = ++coord.generation;
                }

                // Unconditional RAII guard owning observer, coordinator slot, and main-queue cleanup
                // on all normal and exception unwinding paths (fixes MEDIUM-7).
                struct PickerSessionGuard {
                    uint64_t generation = 0;
                    std::shared_ptr<PickerWaitState> state;
                    DCSckPickerObserver* observer = nil;
                    bool cleanup_dispatched = false;

                    ~PickerSessionGuard() {
                        if (!cleanup_dispatched) {
                            if (state) {
                                std::scoped_lock lock(state->mutex);
                                if (!state->settled) {
                                    state->settled = true;
                                    state->cancelled = true;
                                }
                            }
                            if (observer && state) {
                                DCSckPickerObserver* obs = observer;
                                auto st = state;
                                const uint64_t gen = generation;
                                dispatch_async(dispatch_get_main_queue(), ^{
                                  @autoreleasepool {
                                      cleanup_on_main(st, obs, gen);
                                  }
                                });
                            } else {
                                auto& coord = picker_coordinator();
                                std::scoped_lock lock(coord.mutex);
                                if (coord.generation == generation)
                                    coord.in_use = false;
                            }
                        }
                        if (observer) {
                            @autoreleasepool {
                                [observer release];
                                observer = nil;
                            }
                        }
                    }

                    static void cleanup_on_main(const std::shared_ptr<PickerWaitState>& st,
                                                DCSckPickerObserver* obs,
                                                uint64_t gen) noexcept {
                        bool was_presented = false;
                        bool restore_active = false;
                        SCContentSharingPickerConfiguration* restore_cfg = nil;
                        {
                            std::scoped_lock lock(st->mutex);
                            was_presented = st->presented;
                            restore_active = st->saved_active;
                            restore_cfg = static_cast<SCContentSharingPickerConfiguration*>(st->saved_default_config);
                            st->saved_default_config = nil;
                        }
                        if (was_presented) {
                            SCContentSharingPicker* picker = [SCContentSharingPicker sharedPicker];
                            [picker removeObserver:obs];
                            if (restore_cfg)
                                picker.defaultConfiguration = restore_cfg;
                            picker.active = restore_active ? YES : NO;
                        }
                        [restore_cfg release];

                        auto& coord = picker_coordinator();
                        std::scoped_lock lock(coord.mutex);
                        if (coord.generation == gen)
                            coord.in_use = false;
                    }
                } session_guard{generation, nullptr, nil, false};

                const TimePoint deadline =
                    Clock::now() + (timeout > Duration::zero() ? timeout : kDefaultPickerTimeout);
                const auto state = std::make_shared<PickerWaitState>(kind, generation, deadline);
                session_guard.state = state;

                session_guard.observer = [[DCSckPickerObserver alloc] initWithState:state];
                if (!session_guard.observer)
                    return std::unexpected("SCContentSharingPicker: failed to allocate observer");

                struct CancelLinkGuard {
                    std::shared_ptr<PickerCancelToken::State> token_state;
                    ~CancelLinkGuard() {
                        if (!token_state)
                            return;
                        std::scoped_lock lock(token_state->mutex);
                        token_state->wait_state.reset();
                    }
                } cancel_guard{cancel_token ? cancel_token->state() : nullptr};

                if (cancel_guard.token_state) {
                    std::scoped_lock lock(cancel_guard.token_state->mutex);
                    cancel_guard.token_state->wait_state = state;
                    if (cancel_guard.token_state->is_cancelled.load(std::memory_order_acquire)) {
                        std::scoped_lock wait_lock(state->mutex);
                        state->settled = true;
                        state->cancelled = true;
                        return std::unexpected("ScreenCaptureKit content sharing picker was cancelled");
                    }
                }

                DCSckPickerObserver* observer = session_guard.observer;
                dispatch_async(dispatch_get_main_queue(), ^{
                  @autoreleasepool {
                      {
                          std::scoped_lock lock(state->mutex);
                          // M1/MEDIUM-2: Do not present a stale picker if settled, cancelled, or past deadline.
                          if (state->settled || state->cancelled || Clock::now() >= state->deadline)
                              return;
                          state->presented = true;
                      }
                      SCContentSharingPicker* picker = [SCContentSharingPicker sharedPicker];
                      SCContentSharingPickerConfiguration* previous = [picker.defaultConfiguration copy];
                      const BOOL previous_active = picker.isActive;
                      {
                          std::scoped_lock lock(state->mutex);
                          state->saved_default_config = previous;
                          state->saved_active = (previous_active == YES);
                          // Re-check cancellation/expiry right before configuring and presenting.
                          if (state->settled || state->cancelled || Clock::now() >= state->deadline) {
                              state->presented = false;
                              return;
                          }
                      }

                      SCContentSharingPickerConfiguration* config =
                          [[SCContentSharingPickerConfiguration alloc] init];
                      config.allowedPickerModes = allowed_modes;
                      config.allowsChangingSelectedContent = NO;
                      picker.defaultConfiguration = config;
                      [config release];

                      [picker addObserver:observer];
                      picker.active = YES;

                      if (present_style == SCShareableContentStyleNone) {
                          [picker present];
                      } else {
                          [picker presentPickerUsingContentStyle:present_style];
                      }
                  }
                });

                // MEDIUM-2: Hold state->mutex continuously across wait_until() and terminal timeout settlement.
                bool cancelled = false;
                bool timed_out = false;
                std::string error;
                std::shared_ptr<void> retained_filter;
                FrameSize content_size{};
                {
                    std::unique_lock lock(state->mutex);
                    (void) state->cv.wait_until(lock, deadline, [&state] { return state->settled; });
                    if (!state->settled) {
                        state->settled = true;
                        state->timed_out = true;
                    }
                    cancelled = state->cancelled;
                    timed_out = state->timed_out;
                    error = std::move(state->error);
                    retained_filter = std::move(state->retained_filter);
                    content_size = state->content_size;
                }

                // Schedule cleanup on the main queue strictly ordered after presentation.
                dispatch_async(dispatch_get_main_queue(), ^{
                  @autoreleasepool {
                      PickerSessionGuard::cleanup_on_main(state, observer, generation);
                  }
                });
                session_guard.cleanup_dispatched = true;

                if (!error.empty())
                    return std::unexpected(std::move(error));
                if (cancelled)
                    return std::unexpected("ScreenCaptureKit content sharing picker was cancelled");
                if (timed_out)
                    return std::unexpected("ScreenCaptureKit content sharing picker timed out");
                if (!retained_filter)
                    return std::unexpected("ScreenCaptureKit content sharing picker returned no content filter");

                return PickedContentFilter{
                    .retained_filter = std::move(retained_filter),
                    .content_size = content_size,
                };
            }
#else
            (void) kind;
            (void) timeout;
            (void) cancel_token;
#endif
            return std::unexpected("SCContentSharingPicker requires macOS 14+");
        }
    }

} // namespace dcapture::macos
