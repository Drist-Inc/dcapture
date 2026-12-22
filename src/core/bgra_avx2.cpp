#include "core/bgra.hpp"

#include <immintrin.h>

namespace dcapture::detail {
    namespace {
        template<bool Swap, bool Opaque>
        void avx2(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
            while (count >= 8) {
                auto pixels = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
                if constexpr (Swap) {
                    // VPSHUFB indexes each 128-bit lane independently.
                    const auto order = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kSwapRb));
                    pixels = _mm256_shuffle_epi8(pixels, _mm256_broadcastsi128_si256(order));
                }
                if constexpr (Opaque)
                    pixels = _mm256_or_si256(pixels, _mm256_set1_epi32(static_cast<int>(kOpaqueAlpha)));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), pixels);
                src += 32;
                dst += 32;
                count -= 8;
            }
            bgra_tail<Swap, Opaque>(src, dst, count);
        }
    } // namespace

    BgraRow avx2_bgra_row(bool swap_rb, bool force_opaque) noexcept {
        if (!swap_rb)
            return avx2<false, true>;
        return force_opaque ? avx2<true, true> : avx2<true, false>;
    }
} // namespace dcapture::detail
