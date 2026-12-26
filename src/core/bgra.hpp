#pragma once

#include <cstddef>
#include <cstdint>

namespace dcapture::detail {

    // One pixel is four bytes. Callers supply disjoint source and destination rows.
    using BgraRow = void (*)(const uint8_t*, uint8_t*, size_t pixels) noexcept;

    [[nodiscard]] BgraRow bgra_row(bool swap_rb, bool force_opaque) noexcept;
    [[nodiscard]] BgraRow baseline_bgra_row(bool swap_rb, bool force_opaque) noexcept;
#ifdef DCAPTURE_HAVE_AVX2
    [[nodiscard]] BgraRow sse41_bgra_row(bool swap_rb, bool force_opaque) noexcept;
    [[nodiscard]] BgraRow avx2_bgra_row(bool swap_rb, bool force_opaque) noexcept;
    [[nodiscard]] BgraRow avx512_bgra_row(bool swap_rb, bool force_opaque) noexcept;
    [[nodiscard]] bool bgra_supports_sse41() noexcept;
    [[nodiscard]] bool bgra_supports_avx2() noexcept;
    [[nodiscard]] bool bgra_supports_avx512() noexcept;
#endif

    inline constexpr uint32_t kOpaqueAlpha = 0xff000000u;
    alignas(64) inline constexpr uint8_t kSwapRb[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};

    template<bool Swap, bool Opaque>
    void bgra_tail(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
        for (size_t i = 0; i < count; ++i) {
            dst[0] = src[Swap ? 2 : 0];
            dst[1] = src[1];
            dst[2] = src[Swap ? 0 : 2];
            dst[3] = Opaque ? 255 : src[3];
            src += 4;
            dst += 4;
        }
    }

} // namespace dcapture::detail
