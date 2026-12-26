#include "core/bgra.hpp"

#include <immintrin.h>

namespace dcapture::detail {
    namespace {
        alignas(64) const uint8_t kAvx2SwapRb[32] = {
            2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
            2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
        };

        template<bool Swap, bool Opaque>
        void avx2(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
            const __m256i order = _mm256_load_si256(reinterpret_cast<const __m256i*>(kAvx2SwapRb));
            const __m256i alpha = _mm256_set1_epi32(static_cast<int>(kOpaqueAlpha));
            while (count >= 16) {
                __m256i p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
                __m256i p1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + 32));
                if constexpr (Swap) {
                    p0 = _mm256_shuffle_epi8(p0, order);
                    p1 = _mm256_shuffle_epi8(p1, order);
                }
                if constexpr (Opaque) {
                    p0 = _mm256_or_si256(p0, alpha);
                    p1 = _mm256_or_si256(p1, alpha);
                }
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), p0);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 32), p1);
                src += 64;
                dst += 64;
                count -= 16;
            }
            if (count >= 8) {
                __m256i p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
                if constexpr (Swap)
                    p0 = _mm256_shuffle_epi8(p0, order);
                if constexpr (Opaque)
                    p0 = _mm256_or_si256(p0, alpha);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), p0);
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
