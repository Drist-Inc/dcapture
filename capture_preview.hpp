#pragma once

#include "media/types.hpp"
#include <optional>

namespace driscord::media::detail {
    std::optional<BgraVideoFrameView> stream_thumbnail(const BgraVideoFrameView& frame);
    bool preview_frame_valid(const BgraVideoFrameView& frame);
} // namespace driscord::media::detail
