#include "core/bgra.hpp"

#include <smmintrin.h>

namespace dcapture::detail {
    namespace {
        alignas(64) const uint8_t kSse41SwapRb[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};

        template<bool Swap, bool Opaque>
        void sse41(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
            const __m128i order = _mm_load_si128(reinterpret_cast<const __m128i*>(kSse41SwapRb));
            const __m128i alpha = _mm_set1_epi32(static_cast<int>(kOpaqueAlpha));
            while (count >= 4) {
                __m128i pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
                if constexpr (Swap)
                    pixels = _mm_shuffle_epi8(pixels, order);
                if constexpr (Opaque)
                    pixels = _mm_or_si128(pixels, alpha);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), pixels);
                src += 16;
                dst += 16;
                count -= 4;
            }
            bgra_tail<Swap, Opaque>(src, dst, count);
        }
    } // namespace

    BgraRow sse41_bgra_row(bool swap_rb, bool force_opaque) noexcept {
        if (!swap_rb)
            return sse41<false, true>;
        return force_opaque ? sse41<true, true> : sse41<true, false>;
    }
} // namespace dcapture::detail
