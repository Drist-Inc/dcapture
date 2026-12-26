#include "core/bgra.hpp"

#include <cstring>

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
#include <arm_neon.h>
#elif defined(DCAPTURE_HAVE_AVX2)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace dcapture::detail {
    namespace {
        alignas(64) const uint8_t kBgraRodataAnchor[64] = {};

        void copy_bgra(const uint8_t* src, uint8_t* dst, size_t pixels) noexcept {
            if (pixels)
                std::memcpy(dst, src, pixels * 4);
        }

        template<bool Swap, bool Opaque>
        void baseline(const uint8_t* src, uint8_t* dst, size_t count) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
            const uint8x16_t swap_tbl = vld1q_u8(kSwapRb);
            const uint8x16_t opaque_mask = vreinterpretq_u8_u32(vdupq_n_u32(kOpaqueAlpha));
            while (count >= 4) {
                auto pixels = vld1q_u8(src);
                if constexpr (Swap)
                    pixels = vqtbl1q_u8(pixels, swap_tbl);
                if constexpr (Opaque)
                    pixels = vorrq_u8(pixels, opaque_mask);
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
        struct X86BgraFeatures {
            bool sse41 = false;
            bool avx2 = false;
            bool avx512 = false;
        };

        uint64_t read_xcr0() noexcept {
#if defined(_MSC_VER)
            return _xgetbv(0);
#else
            uint32_t eax = 0;
            uint32_t edx = 0;
            __asm__ __volatile__("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
            return (static_cast<uint64_t>(edx) << 32) | eax;
#endif
        }

        void cpuid_query(int leaf, int subleaf, uint32_t regs[4]) noexcept {
#if defined(_MSC_VER)
            int raw[4]{};
            __cpuidex(raw, leaf, subleaf);
            for (int i = 0; i < 4; ++i)
                regs[i] = static_cast<uint32_t>(raw[i]);
#else
            __cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
#endif
        }

        X86BgraFeatures detect_features() noexcept {
            (void)kBgraRodataAnchor[0];
            X86BgraFeatures f{};
            uint32_t r0[4]{};
            cpuid_query(0, 0, r0);
            if (r0[0] < 1)
                return f;

            uint32_t r1[4]{};
            cpuid_query(1, 0, r1);
            const bool ssse3 = (r1[2] & (1u << 9)) != 0;
            f.sse41 = ssse3 && ((r1[2] & (1u << 19)) != 0);

            const bool osxsave = (r1[2] & (1u << 27)) != 0;
            const bool avx = (r1[2] & (1u << 28)) != 0;
            if (osxsave && avx && r0[0] >= 7) {
                const uint64_t xcr0 = read_xcr0();
                const bool ymm_ok = (xcr0 & 0x6u) == 0x6u;
                const bool zmm_ok = (xcr0 & 0xE6u) == 0xE6u;
                uint32_t r7[4]{};
                cpuid_query(7, 0, r7);
#if defined(_MSC_VER)
                constexpr uint32_t kAvx2Mask = (1u << 5) | (1u << 3) | (1u << 8);
                constexpr uint32_t kAvx512Mask = (1u << 16) | (1u << 17) | (1u << 28) | (1u << 30) | (1u << 31);
#else
                constexpr uint32_t kAvx2Mask = (1u << 5);
                constexpr uint32_t kAvx512Mask = (1u << 16) | (1u << 30) | (1u << 31);
#endif
                f.avx2 = f.sse41 && ymm_ok && ((r7[1] & kAvx2Mask) == kAvx2Mask);
                f.avx512 = f.avx2 && zmm_ok && ((r7[1] & kAvx512Mask) == kAvx512Mask);
            }
            return f;
        }

        const X86BgraFeatures& cached_features() noexcept {
            static const X86BgraFeatures f = detect_features();
            return f;
        }
#endif
    } // namespace

#ifdef DCAPTURE_HAVE_AVX2
    bool bgra_supports_sse41() noexcept { return cached_features().sse41; }
    bool bgra_supports_avx2() noexcept { return cached_features().avx2; }
    bool bgra_supports_avx512() noexcept { return cached_features().avx512; }
#endif

    BgraRow baseline_bgra_row(bool swap_rb, bool force_opaque) noexcept {
        if (!swap_rb)
            return force_opaque ? baseline<false, true> : copy_bgra;
        return force_opaque ? baseline<true, true> : baseline<true, false>;
    }

    BgraRow bgra_row(bool swap_rb, bool force_opaque) noexcept {
        if (!swap_rb && !force_opaque)
            return copy_bgra;
#ifdef DCAPTURE_HAVE_AVX2
        const auto& f = cached_features();
        if (f.avx512)
            return avx512_bgra_row(swap_rb, force_opaque);
        if (f.avx2)
            return avx2_bgra_row(swap_rb, force_opaque);
        if (f.sse41)
            return sse41_bgra_row(swap_rb, force_opaque);
#endif
        return baseline_bgra_row(swap_rb, force_opaque);
    }
} // namespace dcapture::detail
