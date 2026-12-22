#include "core/bgra.hpp"

#include <cstring>

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
#include <arm_neon.h>
#elif defined(DCAPTURE_HAVE_AVX2) && defined(_MSC_VER)
#include <intrin.h>
#endif

namespace dcapture::detail {
#ifdef DCAPTURE_HAVE_AVX2
    BgraRow avx2_bgra_row(bool swap_rb, bool force_opaque) noexcept;
#endif

    namespace {
        void copy_bgra(const uint8_t* src, uint8_t* dst, size_t pixels) noexcept {
            if (pixels)
                std::memcpy(dst, src, pixels * 4);
        }

        template<bool Swap, bool Opaque>
        void baseline(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
            while (count >= 4) {
                auto pixels = vld1q_u8(src);
                if constexpr (Swap)
                    pixels = vqtbl1q_u8(pixels, vld1q_u8(kSwapRb));
                if constexpr (Opaque)
                    pixels = vorrq_u8(pixels, vreinterpretq_u8_u32(vdupq_n_u32(kOpaqueAlpha)));
                vst1q_u8(dst, pixels);
                src += 16;
                dst += 16;
                count -= 4;
            }
            bgra_tail<Swap, Opaque>(src, dst, count);
#elif defined(__x86_64__) || defined(_M_X64)
            for (size_t i = 0; i < count; ++i) {
                uint32_t pixel;
                std::memcpy(&pixel, src + i * 4, 4);
                if constexpr (Swap) {
                    // Exchange bytes 0 and 2 without disturbing green or alpha.
                    const uint32_t diff = (pixel ^ (pixel >> 16)) & 0xffu;
                    pixel ^= diff | (diff << 16);
                }
                if constexpr (Opaque)
                    pixel |= kOpaqueAlpha;
                std::memcpy(dst + i * 4, &pixel, 4);
            }
#else
            bgra_tail<Swap, Opaque>(src, dst, count);
#endif
        }

#ifdef DCAPTURE_HAVE_AVX2
        bool supports_avx2() noexcept {
#if defined(_MSC_VER)
            int regs[4];
            __cpuid(regs, 0);
            if (regs[0] < 7)
                return false;
            __cpuidex(regs, 1, 0);
            constexpr int avx_osxsave = (1 << 28) | (1 << 27);
            if ((regs[2] & avx_osxsave) != avx_osxsave || (_xgetbv(0) & 6) != 6)
                return false;
            __cpuidex(regs, 7, 0);
            return (regs[1] & (1 << 5)) != 0;
#else
            return __builtin_cpu_supports("avx2");
#endif
        }
#endif
    } // namespace

    BgraRow baseline_bgra_row(bool swap_rb, bool force_opaque) noexcept {
        if (!swap_rb)
            return force_opaque ? baseline<false, true> : copy_bgra;
        return force_opaque ? baseline<true, true> : baseline<true, false>;
    }

    BgraRow bgra_row(bool swap_rb, bool force_opaque) noexcept {
#ifdef DCAPTURE_HAVE_AVX2
        static const bool avx2 = supports_avx2();
        if (avx2 && (swap_rb || force_opaque))
            return avx2_bgra_row(swap_rb, force_opaque);
#endif
        return baseline_bgra_row(swap_rb, force_opaque);
    }
} // namespace dcapture::detail
