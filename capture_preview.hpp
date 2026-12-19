#pragma once

#include "media/types.hpp"
#include <optional>

namespace driscord::media::detail {
    bool copy_or_scale_bgra(const BgraVideoFrameView& src, uint8_t* dst, int dst_stride, int dst_width, int dst_height);
    std::optional<BgraVideoFrameView> stream_thumbnail(const BgraVideoFrameView& frame);
    bool preview_frame_valid(const BgraVideoFrameView& frame);
} // namespace driscord::media::detail
