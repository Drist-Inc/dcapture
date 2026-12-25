#include "backends/macos/syphon_sink.hpp"

#include "dcapture/frame.hpp"

#if !__has_feature(objc_arc)
#error "syphon_sink.mm must be compiled with -fobjc-arc"
#endif

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#import "SyphonServerBase.h"
#import "SyphonSubclassing.h"

#include <algorithm>
#include <cstring>
#include <string_view>

@interface DCaptureSyphonServer : SyphonServerBase
- (BOOL)publishBgraBits:(const uint8_t*)bits
           bytesPerLine:(size_t)srcStride
                  width:(size_t)width
                 height:(size_t)height;
@end

@implementation DCaptureSyphonServer

- (BOOL)publishBgraBits:(const uint8_t*)bits
           bytesPerLine:(size_t)srcStride
                  width:(size_t)width
                 height:(size_t)height {
    if (!bits || width == 0 || height == 0 || width > static_cast<size_t>(dcapture::kMaxFrameDimension)
        || height > static_cast<size_t>(dcapture::kMaxFrameDimension) || srcStride < width * 4u) {
        return NO;
    }

    IOSurfaceRef surface = [self newSurfaceForWidth:width height:height options:nil];
    if (!surface) {
        return NO;
    }

    const kern_return_t lockRc = IOSurfaceLock(surface, 0, nullptr);
    if (lockRc != kIOReturnSuccess) {
        CFRelease(surface);
        return NO;
    }

    uint8_t* dstBase = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
    const size_t dstStride = IOSurfaceGetBytesPerRow(surface);
    const size_t rowBytes = std::min(width * 4u, dstStride);

    if (dstBase && rowBytes > 0) {
        // OBS Studio's mac-syphon plugin and OpenGL Syphon clients expect the
        // IOSurface stored bottom-up (row 0 = bottom of image, row H-1 = top of image).
        for (size_t y = 0; y < height; ++y) {
            const uint8_t* srcRow = bits + (height - 1u - y) * srcStride;
            uint8_t* dstRow = dstBase + y * dstStride;
            std::memcpy(dstRow, srcRow, rowBytes);
        }
    }

    IOSurfaceUnlock(surface, 0, nullptr);
    if (dstBase && rowBytes > 0) {
        [self publish];
    }
    CFRelease(surface);
    return (dstBase != nullptr && rowBytes > 0) ? YES : NO;
}

@end

namespace dcapture::detail {
    namespace {

        std::string trim_ascii(std::string_view input) {
            size_t start = 0;
            size_t end = input.size();
            auto is_space = [](char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
            while (start < end && is_space(input[start]))
                ++start;
            while (end > start && is_space(input[end - 1]))
                --end;
            return std::string(input.substr(start, end - start));
        }

    } // namespace

    struct MacSyphonSink::Impl {
        DCaptureSyphonServer* server = nil;
    };

    MacSyphonSink::MacSyphonSink() : impl_(std::make_unique<Impl>()) {}

    MacSyphonSink::~MacSyphonSink() { stop(); }

    bool MacSyphonSink::start(const std::string& server_name, std::string* error_out) {
        stop();

        std::string effective_name = trim_ascii(server_name);
        if (effective_name.empty())
            effective_name = "DCapture Virtual Cam";

        DCaptureSyphonServer* old_srv = nil;
        @autoreleasepool {
            NSString* nsName = [NSString stringWithUTF8String:effective_name.c_str()];
            if (!nsName)
                nsName = @"DCapture Virtual Cam";

            DCaptureSyphonServer* srv = [[DCaptureSyphonServer alloc] initWithName:nsName options:nil];
            if (!srv) {
                if (error_out)
                    *error_out = "Failed to start macOS Syphon server '" + effective_name + "'";
                return false;
            }

            {
                std::lock_guard<std::mutex> lock(mu_);
                old_srv = impl_->server;
                impl_->server = srv;
                frames_published_.store(0, std::memory_order_relaxed);
                running_.store(true, std::memory_order_release);
            }
        }

        if (old_srv) {
            @autoreleasepool {
                [old_srv stop];
                old_srv = nil;
            }
        }
        return true;
    }

    void MacSyphonSink::stop() {
        DCaptureSyphonServer* srv = nil;
        {
            std::lock_guard<std::mutex> lock(mu_);
            running_.store(false, std::memory_order_release);
            if (impl_) {
                srv = impl_->server;
                impl_->server = nil;
            }
        }

        if (srv) {
            @autoreleasepool {
                [srv stop];
                srv = nil;
            }
        }
    }

    bool MacSyphonSink::publish_bgra32(const uint8_t* bits, uint32_t stride, uint32_t width, uint32_t height) {
        if (!running_.load(std::memory_order_acquire) || !bits || width == 0 || height == 0)
            return false;

        std::lock_guard<std::mutex> lock(mu_);
        if (!impl_ || !impl_->server || !running_.load(std::memory_order_relaxed))
            return false;

        bool ok = false;
        @autoreleasepool {
            ok = [impl_->server publishBgraBits:bits
                                   bytesPerLine:static_cast<size_t>(stride)
                                          width:static_cast<size_t>(width)
                                         height:static_cast<size_t>(height)]
                     ? true
                     : false;
        }
        if (ok)
            frames_published_.fetch_add(1, std::memory_order_relaxed);
        return ok;
    }

} // namespace dcapture::detail
