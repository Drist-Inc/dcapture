#include "media/video/screen/capture_preview.hpp"
#include "media/media_config.hpp"
#include "media/video/gpu/frame_geometry.hpp"

#include "libyuv/scale_argb.h"

#include <cstring>
#include <limits>
#include <memory>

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
        auto pixels = std::make_shared_for_overwrite<uint8_t[]>(static_cast<size_t>(stride) * size.height);
        if (size.width != frame.width || size.height != frame.height) {
            if (libyuv::ARGBScale(frame.data,
                                  frame.stride,
                                  frame.width,
                                  frame.height,
                                  pixels.get(),
                                  stride,
                                  size.width,
                                  size.height,
                                  libyuv::kFilterBilinear) != 0)
                return std::nullopt;
        } else {
            for (int row = 0; row < size.height; ++row)
                std::memcpy(pixels.get() + static_cast<size_t>(row) * stride,
                            frame.data + static_cast<size_t>(row) * frame.stride,
                            stride);
        }
        return BgraVideoFrameView{.data = pixels.get(),
                                  .stride = stride,
                                  .width = size.width,
                                  .height = size.height,
                                  .timestamp_us = frame.timestamp_us,
                                  .keep_alive = pixels};
    }

} // namespace driscord::media::detail
