#pragma once

#include "dcapture/types.hpp"

#include <limits>
#include <type_traits>

namespace dcapture::detail {

    [[nodiscard]] constexpr TimePoint saturating_add(TimePoint tp, Duration delta) noexcept {
        using Rep = Duration::rep;
        constexpr Rep kMax = std::numeric_limits<Rep>::max();
        constexpr Rep kMin = std::numeric_limits<Rep>::min();
        const Rep a = tp.time_since_epoch().count();
        const Rep b = delta.count();
        if (b > 0 && a > kMax - b)
            return TimePoint::max();
        if (b < 0 && a < kMin - b)
            return TimePoint::min();
        return TimePoint{Duration{a + b}};
    }

    // Returns saturated non-negative elapsed duration `later - earlier` (0 if later <= earlier).
    // Performs subtraction in unsigned representation so signed overflow is impossible.
    [[nodiscard]] constexpr Duration saturating_elapsed(TimePoint later, TimePoint earlier) noexcept {
        using Rep = Duration::rep;
        using URep = std::make_unsigned_t<Rep>;
        const Rep a = later.time_since_epoch().count();
        const Rep b = earlier.time_since_epoch().count();
        if (a <= b)
            return Duration::zero();
        const URep diff = static_cast<URep>(a) - static_cast<URep>(b);
        constexpr URep kMax = static_cast<URep>(std::numeric_limits<Rep>::max());
        return Duration{diff >= kMax ? std::numeric_limits<Rep>::max() : static_cast<Rep>(diff)};
    }

} // namespace dcapture::detail
