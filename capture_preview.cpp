#include "media/video/screen/capture_preview.hpp"
#include "media/media_config.hpp"
#include "media/video/gpu/frame_geometry.hpp"

#include "libyuv/scale_argb.h"

#include <cstring>
#include <limits>
#include <memory>

namespace driscord::media::detail {
    bool
    copy_or_scale_bgra(const BgraVideoFrameView& src, uint8_t* dst, int dst_stride, int dst_width, int dst_height) {
        if (!src.data || !dst || src.width <= 0 || src.height <= 0 || dst_width <= 0 || dst_height <= 0 ||
            src.width > std::numeric_limits<int>::max() / 4 || dst_width > std::numeric_limits<int>::max() / 4 ||
            src.stride < src.width * 4 || dst_stride < dst_width * 4)
            return false;
        if (dst_width != src.width || dst_height != src.height) {
            return libyuv::ARGBScale(src.data,
                                     src.stride,
                                     src.width,
                                     src.height,
                                     dst,
                                     dst_stride,
                                     dst_width,
                                     dst_height,
                                     libyuv::kFilterBilinear) == 0;
        }
        const int row_bytes = dst_width * 4;
        for (int row = 0; row < dst_height; ++row) {
            std::memcpy(dst + static_cast<size_t>(row) * dst_stride,
                        src.data + static_cast<size_t>(row) * src.stride,
                        row_bytes);
        }
        return true;
    }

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
        if (!copy_or_scale_bgra(frame, pixels.get(), stride, size.width, size.height))
            return std::nullopt;
        return BgraVideoFrameView{.data = pixels.get(),
                                  .stride = stride,
                                  .width = size.width,
                                  .height = size.height,
                                  .timestamp_us = frame.timestamp_us,
                                  .keep_alive = pixels};
    }

} // namespace driscord::media::detail
