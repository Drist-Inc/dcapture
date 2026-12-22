#include "dcapture/platform/macos.hpp"

#include "sck_backend.hpp"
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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dcapture::macos {
    namespace {

        template <typename RefT, void (*ReleaseFn)(RefT)>
        class ScopedCfRef final {
        public:
            ScopedCfRef() = default;
            explicit ScopedCfRef(RefT ref) noexcept
                : ref_(ref) {}
            ~ScopedCfRef() { reset(); }

            ScopedCfRef(const ScopedCfRef&) = delete;
            ScopedCfRef& operator=(const ScopedCfRef&) = delete;

            [[nodiscard]] RefT get() const noexcept { return ref_; }
            [[nodiscard]] explicit operator bool() const noexcept { return ref_ != nullptr; }

            void reset(RefT next = nullptr) noexcept {
                if (ref_)
                    ReleaseFn(ref_);
                ref_ = next;
            }

        private:
            RefT ref_ = nullptr;
        };

        void release_cf_array(CFArrayRef r) { CFRelease(r); }

        std::string cf_string_to_utf8(CFStringRef str) {
            if (!str)
                return {};
            if (const char* fast = CFStringGetCStringPtr(str, kCFStringEncodingUTF8))
                return std::string(fast);
            const CFIndex length = CFStringGetLength(str);
            if (length <= 0)
                return {};
            const CFIndex max_size = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
            if (max_size <= 1)
                return {};
            std::string out(static_cast<size_t>(max_size), '\0');
            if (!CFStringGetCString(str, out.data(), max_size, kCFStringEncodingUTF8))
                return {};
            out.resize(std::char_traits<char>::length(out.c_str()));
            return out;
        }

        // Validates source pixel dimensions against representable positive int range before scaling (MEDIUM-8).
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

        FrameSize display_pixel_size(CGDirectDisplayID display_id) noexcept {
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id);
            if (mode) {
                const size_t w = CGDisplayModeGetPixelWidth(mode);
                const size_t h = CGDisplayModeGetPixelHeight(mode);
                CGDisplayModeRelease(mode);
                if (w > 0 && h > 0 && w <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
                    h <= static_cast<size_t>(std::numeric_limits<int>::max())) {
                    return FrameSize{static_cast<int>(w), static_cast<int>(h)};
                }
            }
            const size_t w = CGDisplayPixelsWide(display_id);
            const size_t h = CGDisplayPixelsHigh(display_id);
            if (w > 0 && h > 0 && w <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
                h <= static_cast<size_t>(std::numeric_limits<int>::max())) {
                return FrameSize{static_cast<int>(w), static_cast<int>(h)};
            }
            return {};
        }

        // Renders CGImageRef into tightly packed sRGB premultiplied BGRA8 (little-endian [B,G,R,A]).
        std::expected<DesktopThumbnail, std::string> cgimage_to_bgra(CGImageRef image, FrameSize max_size) {
            if (!image)
                return std::unexpected("macOS thumbnail capture returned null image");
            const size_t raw_w = CGImageGetWidth(image);
            const size_t raw_h = CGImageGetHeight(image);
            if (raw_w == 0 || raw_h == 0 || raw_w > static_cast<size_t>(std::numeric_limits<int>::max()) ||
                raw_h > static_cast<size_t>(std::numeric_limits<int>::max())) {
                return std::unexpected("macOS thumbnail image has invalid dimensions");
            }
            const int limit_w = max_size.width > 0 ? std::min(max_size.width, kMaxFrameDimension) : kMaxFrameDimension;
            const int limit_h =
                max_size.height > 0 ? std::min(max_size.height, kMaxFrameDimension) : kMaxFrameDimension;
            const FrameSize target = fit_within(static_cast<int>(raw_w), static_cast<int>(raw_h), limit_w, limit_h);
            if (target.empty())
                return std::unexpected("macOS thumbnail target size is empty");

            const int stride = target.width * 4;
            const auto total_bytes = checked_bgra_bytes(target.width, target.height, stride);
            if (!total_bytes)
                return std::unexpected("macOS thumbnail buffer size overflow");

            DesktopThumbnail thumb{};
            thumb.width = target.width;
            thumb.height = target.height;
            thumb.stride = stride;
            thumb.bgra.resize(*total_bytes);

            ScopedCfRef<CGColorSpaceRef, CGColorSpaceRelease> color_space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
            if (!color_space)
                color_space.reset(CGColorSpaceCreateDeviceRGB());
            if (!color_space)
                return std::unexpected("macOS thumbnail failed to create CGColorSpace");

            const CGBitmapInfo bitmap_info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                                             static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
            ScopedCfRef<CGContextRef, CGContextRelease> ctx(CGBitmapContextCreate(thumb.bgra.data(),
                                                                                  static_cast<size_t>(target.width),
                                                                                  static_cast<size_t>(target.height),
                                                                                  8,
                                                                                  static_cast<size_t>(stride),
                                                                                  color_space.get(),
                                                                                  bitmap_info));
            if (!ctx)
                return std::unexpected("macOS thumbnail failed to create CGBitmapContext");

            CGContextSetInterpolationQuality(ctx.get(), kCGInterpolationMedium);
            CGContextDrawImage(ctx.get(),
                               CGRectMake(0, 0, static_cast<CGFloat>(target.width), static_cast<CGFloat>(target.height)),
                               image);
            return thumb;
        }

#if defined(__MAC_14_0)
        std::string describe_ns_error(NSError* error) {
            if (!error)
                return "unknown error";
            const char* text = error.localizedDescription.UTF8String;
            return std::string(text ? text : "") + " (" + std::to_string(static_cast<long long>(error.code)) + ")";
        }

        bool is_permission_denied_error(NSError* error) noexcept {
            if (!error)
                return false;
            if (@available(macOS 12.3, *)) {
                const bool is_sck_domain =
                    [error.domain isEqualToString:SCStreamErrorDomain] ||
                    [error.domain isEqualToString:@"com.apple.ScreenCaptureKit.SCStreamErrorDomain"];
                return is_sck_domain && error.code == SCStreamErrorUserDeclined;
            }
            return false;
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

        struct PendingScreenshot {
            PendingScreenshot()
                : done(dispatch_semaphore_create(0)) {}
            ~PendingScreenshot() {
                @autoreleasepool {
                    [filter release];
                }
                if (image)
                    CGImageRelease(image);
                if (done)
                    dispatch_release(done);
            }
            PendingScreenshot(const PendingScreenshot&) = delete;
            PendingScreenshot& operator=(const PendingScreenshot&) = delete;

            dispatch_semaphore_t const done;
            id filter = nil;
            FrameSize source_size{};
            CGImageRef image = nullptr;
            bool permission_denied = false;
            std::string error;
        };

        bool wait_screenshot(const PendingScreenshot& pending) noexcept {
            if (!pending.done)
                return false;
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(kDefaultInitDeadline).count();
            return dispatch_semaphore_wait(pending.done, dispatch_time(DISPATCH_TIME_NOW, ns)) == 0;
        }

        struct SckScreenshotOutcome {
            std::expected<DesktopThumbnail, std::string> result;
            bool permission_denied = false;
        };

        API_AVAILABLE(macos(14.0))
        SckScreenshotOutcome capture_thumbnail_sck(SourceKind kind, int64_t source_id, FrameSize max_size) {
            @autoreleasepool {
                const auto content_pending = std::make_shared<PendingScreenshot>();
                if (!content_pending->done) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected("SCScreenshotManager: failed to allocate semaphore"),
                        .permission_denied = false,
                    };
                }

                [SCShareableContent
                    getShareableContentWithCompletionHandler:^(SCShareableContent* content, NSError* error) {
                      @autoreleasepool {
                          try {
                              if (!content) {
                                  content_pending->permission_denied = is_permission_denied_error(error);
                                  content_pending->error = describe_ns_error(error);
                              } else {
                                  switch (kind) {
                                      case SourceKind::Screen: {
                                          const auto display_id = static_cast<CGDirectDisplayID>(source_id);
                                          for (SCDisplay* disp in content.displays) {
                                              if (disp.displayID == display_id) {
                                                  content_pending->filter = [[SCContentFilter alloc]
                                                       initWithDisplay:disp
                                                      excludingWindows:@[]];
                                                  const FrameSize sz = display_pixel_size(display_id);
                                                  content_pending->source_size =
                                                      !sz.empty() ? sz
                                                                  : FrameSize{static_cast<int>(disp.width),
                                                                              static_cast<int>(disp.height)};
                                                  break;
                                              }
                                          }
                                          break;
                                      }
                                      case SourceKind::Window: {
                                          const auto window_id = static_cast<CGWindowID>(source_id);
                                          for (SCWindow* win in content.windows) {
                                              if (win.windowID == window_id) {
                                                  SCContentFilter* f =
                                                      [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
                                                  content_pending->filter = f;
                                                  const CGRect cr = f.contentRect;
                                                  const float sc = f.pointPixelScale;
                                                  if (!CGRectIsEmpty(cr) && std::isfinite(sc) && sc >= 1.0f &&
                                                      sc <= 4.0f) {
                                                      const auto pw = checked_source_dim(cr.size.width, sc);
                                                      const auto ph = checked_source_dim(cr.size.height, sc);
                                                      if (pw && ph)
                                                          content_pending->source_size = FrameSize{*pw, *ph};
                                                  }
                                                  if (content_pending->source_size.empty() &&
                                                      win.frame.size.width > 0.0 && win.frame.size.height > 0.0) {
                                                      const double scale =
                                                          display_scale_factor(best_display_for_rect(win.frame));
                                                      const auto pw = checked_source_dim(win.frame.size.width, scale);
                                                      const auto ph = checked_source_dim(win.frame.size.height, scale);
                                                      if (pw && ph)
                                                          content_pending->source_size = FrameSize{*pw, *ph};
                                                  }
                                                  break;
                                              }
                                          }
                                          break;
                                      }
                                      case SourceKind::Portal:
                                          break;
                                  }
                              }
                          } catch (...) {
                          }
                          dispatch_semaphore_signal(content_pending->done);
                      }
                    }];

                if (!wait_screenshot(*content_pending)) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected("SCScreenshotManager: shareable content query timed out"),
                        .permission_denied = false,
                    };
                }
                if (!content_pending->filter) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected(content_pending->error.empty()
                                                      ? "SCScreenshotManager: source not found"
                                                      : "SCScreenshotManager: " + content_pending->error),
                        .permission_denied = content_pending->permission_denied,
                    };
                }

                ScopedObjcRef<SCContentFilter*> filter(
                    [static_cast<SCContentFilter*>(content_pending->filter) retain]);
                const int limit_w =
                    max_size.width > 0 ? std::min(max_size.width, kMaxFrameDimension) : kMaxFrameDimension;
                const int limit_h =
                    max_size.height > 0 ? std::min(max_size.height, kMaxFrameDimension) : kMaxFrameDimension;
                const FrameSize target =
                    !content_pending->source_size.empty()
                        ? fit_within(content_pending->source_size.width,
                                     content_pending->source_size.height,
                                     limit_w,
                                     limit_h)
                        : FrameSize{std::min(limit_w, 640), std::min(limit_h, 360)};
                if (target.empty()) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected("SCScreenshotManager: computed empty thumbnail dimensions"),
                        .permission_denied = false,
                    };
                }

                ScopedObjcRef<SCStreamConfiguration*> cfg([[SCStreamConfiguration alloc] init]);
                if (!cfg) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected("SCScreenshotManager: failed to allocate configuration"),
                        .permission_denied = false,
                    };
                }
                cfg.get().width = static_cast<size_t>(target.width);
                cfg.get().height = static_cast<size_t>(target.height);
                cfg.get().showsCursor = NO;
                cfg.get().scalesToFit = YES;
                cfg.get().colorSpaceName = kCGColorSpaceSRGB;

                const auto shot_pending = std::make_shared<PendingScreenshot>();
                if (!shot_pending->done) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected("SCScreenshotManager: failed to allocate shot semaphore"),
                        .permission_denied = false,
                    };
                }

                [SCScreenshotManager
                    captureImageWithFilter:filter.get()
                             configuration:cfg.get()
                         completionHandler:^(CGImageRef image, NSError* error) {
                           @autoreleasepool {
                               try {
                                   if (image) {
                                       shot_pending->image = CGImageRetain(image);
                                   } else {
                                       shot_pending->permission_denied = is_permission_denied_error(error);
                                       shot_pending->error = describe_ns_error(error);
                                   }
                               } catch (...) {
                               }
                               dispatch_semaphore_signal(shot_pending->done);
                           }
                         }];

                if (!wait_screenshot(*shot_pending)) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected("SCScreenshotManager: screenshot timed out"),
                        .permission_denied = false,
                    };
                }
                if (!shot_pending->image) {
                    return SckScreenshotOutcome{
                        .result = std::unexpected(shot_pending->error.empty()
                                                      ? "SCScreenshotManager returned no image"
                                                      : "SCScreenshotManager failed: " + shot_pending->error),
                        .permission_denied = shot_pending->permission_denied,
                    };
                }

                return SckScreenshotOutcome{
                    .result = cgimage_to_bgra(shot_pending->image, max_size),
                    .permission_denied = false,
                };
            }
        }
#endif

    } // namespace

    bool screencapturekit_supported() noexcept {
        @autoreleasepool {
            if (@available(macOS 12.3, *)) {
                return NSClassFromString(@"SCStream") != nil;
            }
            return false;
        }
    }

    bool system_picker_supported() noexcept { return picker_runtime_available(); }

    bool preflight_screen_recording_permission() noexcept {
        if (@available(macOS 10.15, *)) {
            return CGPreflightScreenCaptureAccess();
        }
        return true;
    }

    std::expected<std::unique_ptr<CaptureBackend>, std::string> create_backend(const CaptureConfig& config) {
        if (!screencapturekit_supported())
            return std::unexpected("ScreenCaptureKit requires macOS 12.3 or later");

        switch (config.kind) {
            case SourceKind::Screen:
            case SourceKind::Window:
                if (config.macos.use_system_picker && !system_picker_supported())
                    return std::unexpected("SCContentSharingPicker requires macOS 14.0 or later");
                return std::make_unique<SckCaptureBackend>();
            case SourceKind::Portal:
                if (!system_picker_supported())
                    return std::unexpected("SCContentSharingPicker requires macOS 14.0 or later");
                return std::make_unique<SckCaptureBackend>();
        }
        log_message(LogLevel::Error,
                    "macOS capture: unknown source kind " + std::to_string(static_cast<int>(config.kind)));
        return std::unexpected("macOS capture: unsupported source kind");
    }

    std::vector<SourceInfo> enumerate_sources(SourceKind kind) {
        switch (kind) {
            case SourceKind::Screen: {
                uint32_t count = 0;
                if (CGGetActiveDisplayList(0, nullptr, &count) != kCGErrorSuccess || count == 0)
                    return {};
                std::vector<CGDirectDisplayID> displays(count);
                if (CGGetActiveDisplayList(count, displays.data(), &count) != kCGErrorSuccess)
                    return {};
                displays.resize(count);

                const CGDirectDisplayID main_id = CGMainDisplayID();
                std::vector<SourceInfo> out;
                out.reserve(displays.size());
                for (size_t i = 0; i < displays.size(); ++i) {
                    const CGDirectDisplayID disp = displays[i];
                    const FrameSize sz = display_pixel_size(disp);
                    const bool is_primary = (disp == main_id);
                    out.push_back(SourceInfo{
                        .id = static_cast<int64_t>(disp),
                        .kind = SourceKind::Screen,
                        .title = "Display " + std::to_string(i + 1),
                        .process_id = 0,
                        .width = sz.width,
                        .height = sz.height,
                        .primary = is_primary,
                    });
                }
                std::stable_sort(
                    out.begin(), out.end(), [](const SourceInfo& a, const SourceInfo& b) { return a.primary && !b.primary; });
                return out;
            }
            case SourceKind::Window: {
                ScopedCfRef<CFArrayRef, release_cf_array> windows(CGWindowListCopyWindowInfo(
                    kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
                if (!windows)
                    return {};

                std::vector<SourceInfo> out;
                const CFIndex count = CFArrayGetCount(windows.get());
                out.reserve(static_cast<size_t>(count > 0 ? count : 0));
                for (CFIndex i = 0; i < count; ++i) {
                    const void* entry = CFArrayGetValueAtIndex(windows.get(), i);
                    if (!entry || CFGetTypeID(entry) != CFDictionaryGetTypeID())
                        continue;
                    const auto info = static_cast<CFDictionaryRef>(entry);

                    int layer = -1;
                    const void* layer_val = CFDictionaryGetValue(info, kCGWindowLayer);
                    if (!layer_val || CFGetTypeID(layer_val) != CFNumberGetTypeID() ||
                        !CFNumberGetValue(static_cast<CFNumberRef>(layer_val), kCFNumberIntType, &layer) ||
                        layer != 0) {
                        continue;
                    }

                    int64_t window_id = 0;
                    const void* id_val = CFDictionaryGetValue(info, kCGWindowNumber);
                    if (!id_val || CFGetTypeID(id_val) != CFNumberGetTypeID() ||
                        !CFNumberGetValue(static_cast<CFNumberRef>(id_val), kCFNumberSInt64Type, &window_id) ||
                        window_id <= 0) {
                        continue;
                    }

                    int pid = 0;
                    const void* pid_val = CFDictionaryGetValue(info, kCGWindowOwnerPID);
                    if (!pid_val || CFGetTypeID(pid_val) != CFNumberGetTypeID() ||
                        !CFNumberGetValue(static_cast<CFNumberRef>(pid_val), kCFNumberIntType, &pid) || pid <= 0) {
                        continue;
                    }

                    const void* alpha_val = CFDictionaryGetValue(info, kCGWindowAlpha);
                    if (alpha_val && CFGetTypeID(alpha_val) == CFNumberGetTypeID()) {
                        double alpha = 1.0;
                        if (CFNumberGetValue(static_cast<CFNumberRef>(alpha_val), kCFNumberDoubleType, &alpha) &&
                            (!std::isfinite(alpha) || alpha <= 0.0)) {
                            continue;
                        }
                    }

                    CGRect bounds = CGRectZero;
                    const void* bounds_val = CFDictionaryGetValue(info, kCGWindowBounds);
                    if (!bounds_val || CFGetTypeID(bounds_val) != CFDictionaryGetTypeID() ||
                        !CGRectMakeWithDictionaryRepresentation(static_cast<CFDictionaryRef>(bounds_val), &bounds) ||
                        bounds.size.width < 1.0 || bounds.size.height < 1.0) {
                        continue;
                    }

                    const double scale = display_scale_factor(best_display_for_rect(bounds));
                    const auto pixel_w = checked_source_dim(bounds.size.width, scale);
                    const auto pixel_h = checked_source_dim(bounds.size.height, scale);
                    if (!pixel_w || !pixel_h)
                        continue;

                    std::string title;
                    const void* name_val = CFDictionaryGetValue(info, kCGWindowName);
                    if (name_val && CFGetTypeID(name_val) == CFStringGetTypeID())
                        title = cf_string_to_utf8(static_cast<CFStringRef>(name_val));

                    std::string owner;
                    const void* owner_val = CFDictionaryGetValue(info, kCGWindowOwnerName);
                    if (owner_val && CFGetTypeID(owner_val) == CFStringGetTypeID())
                        owner = cf_string_to_utf8(static_cast<CFStringRef>(owner_val));

                    if (title.empty())
                        title = owner;
                    if (title.empty())
                        continue;

                    out.push_back(SourceInfo{
                        .id = window_id,
                        .kind = SourceKind::Window,
                        .title = std::move(title),
                        .process_id = static_cast<uint32_t>(pid),
                        .width = *pixel_w,
                        .height = *pixel_h,
                        .primary = false,
                    });
                }
                return out;
            }
            case SourceKind::Portal:
                return {};
        }
        log_message(LogLevel::Error,
                    "macOS enumerate_sources: unknown kind " + std::to_string(static_cast<int>(kind)));
        return {};
    }

    std::optional<uint32_t> window_process(int64_t window_id) {
        if (window_id <= 0 || window_id > static_cast<int64_t>(std::numeric_limits<CGWindowID>::max()))
            return std::nullopt;
        ScopedCfRef<CFArrayRef, release_cf_array> windows(
            CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, static_cast<CGWindowID>(window_id)));
        if (!windows)
            return std::nullopt;
        if (CFArrayGetCount(windows.get()) > 0) {
            const void* entry = CFArrayGetValueAtIndex(windows.get(), 0);
            if (entry && CFGetTypeID(entry) == CFDictionaryGetTypeID()) {
                const auto info = static_cast<CFDictionaryRef>(entry);
                const void* owner = CFDictionaryGetValue(info, kCGWindowOwnerPID);
                int pid = 0;
                if (owner && CFGetTypeID(owner) == CFNumberGetTypeID() &&
                    CFNumberGetValue(static_cast<CFNumberRef>(owner), kCFNumberIntType, &pid) && pid > 0) {
                    return static_cast<uint32_t>(pid);
                }
            }
        }
        return std::nullopt;
    }

    std::expected<DesktopThumbnail, std::string>
    capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size) {
        switch (kind) {
            case SourceKind::Screen:
                if (source_id < 0 || source_id > static_cast<int64_t>(std::numeric_limits<CGDirectDisplayID>::max()))
                    return std::unexpected("macOS thumbnail: invalid display id");
                break;
            case SourceKind::Window:
                if (source_id <= 0 || source_id > static_cast<int64_t>(std::numeric_limits<CGWindowID>::max()))
                    return std::unexpected("macOS thumbnail: invalid window id");
                break;
            case SourceKind::Portal:
                return std::unexpected("macOS thumbnail: system picker sources do not support thumbnails");
        }

        std::optional<std::string> sck_error;
#if defined(__MAC_14_0)
        @autoreleasepool {
            if (@available(macOS 14.0, *)) {
                if (NSClassFromString(@"SCScreenshotManager") != nil) {
                    auto outcome = capture_thumbnail_sck(kind, source_id, max_size);
                    if (outcome.result.has_value())
                        return std::move(outcome.result);
                    if (outcome.permission_denied)
                        return std::unexpected(std::move(outcome.result.error()));
                    sck_error = std::move(outcome.result.error());
                }
            }
        }
#endif

        // MEDIUM-9: Independently guard legacy CoreGraphics capture against macOS 15+ at runtime
        // regardless of which SDK compiled this translation unit.
        if (@available(macOS 15.0, *)) {
            return std::unexpected(sck_error.has_value() ? *sck_error
                                                         : "SCScreenshotManager is unavailable on macOS 15+");
        }

#if !defined(__MAC_OS_X_VERSION_MIN_REQUIRED) || __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        ScopedCfRef<CGImageRef, CGImageRelease> image;
        switch (kind) {
            case SourceKind::Screen:
                image.reset(CGDisplayCreateImage(static_cast<CGDirectDisplayID>(source_id)));
                break;
            case SourceKind::Window:
                image.reset(CGWindowListCreateImage(CGRectNull,
                                                    kCGWindowListOptionIncludingWindow,
                                                    static_cast<CGWindowID>(source_id),
                                                    kCGWindowImageBoundsIgnoreFraming));
                break;
            case SourceKind::Portal:
                break;
        }
#pragma clang diagnostic pop
        if (!image) {
            return std::unexpected(sck_error.has_value() ? *sck_error : "macOS CoreGraphics thumbnail capture failed");
        }
        return cgimage_to_bgra(image.get(), max_size);
#else
        return std::unexpected(sck_error.has_value() ? *sck_error : "SCScreenshotManager is unavailable at runtime");
#endif
    }

} // namespace dcapture::macos
