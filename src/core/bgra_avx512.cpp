#include "core/bgra.hpp"

#include <immintrin.h>

namespace dcapture::detail {
    namespace {
        alignas(64) const uint8_t kAvx512SwapRb[64] = {
            2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
            2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
            2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
            2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
        };

        template<bool Swap, bool Opaque>
        void avx512(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
            const __m512i order = _mm512_load_si512(reinterpret_cast<const __m512i*>(kAvx512SwapRb));
            const __m512i alpha = _mm512_set1_epi32(static_cast<int>(kOpaqueAlpha));
            while (count >= 16) {
                __m512i pixels = _mm512_loadu_si512(src);
                if constexpr (Swap)
                    pixels = _mm512_shuffle_epi8(pixels, order);
                if constexpr (Opaque)
                    pixels = _mm512_or_si512(pixels, alpha);
                _mm512_storeu_si512(dst, pixels);
                src += 64;
                dst += 64;
                count -= 16;
            }
            if (count >= 8) {
                const __m256i order256 = _mm512_castsi512_si256(order);
                const __m256i alpha256 = _mm512_castsi512_si256(alpha);
                __m256i pixels = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
                if constexpr (Swap)
                    pixels = _mm256_shuffle_epi8(pixels, order256);
                if constexpr (Opaque)
                    pixels = _mm256_or_si256(pixels, alpha256);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), pixels);
                src += 32;
                dst += 32;
                count -= 8;
            }
            bgra_tail<Swap, Opaque>(src, dst, count);
        }
    } // namespace

    BgraRow avx512_bgra_row(bool swap_rb, bool force_opaque) noexcept {
        if (!swap_rb)
            return avx512<false, true>;
        return force_opaque ? avx512<true, true> : avx512<true, false>;
    }
} // namespace dcapture::detail
