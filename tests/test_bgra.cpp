#include "core/bgra.hpp"
#include "core/cpu_buffer_pool.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <span>
#include <thread>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {
    using namespace dcapture::detail;

    void buffer_lifetimes() {
        auto pool = std::make_shared<CpuBufferPool>();
        auto first = pool->acquire(64);
        auto scaled = pool->acquire(16);
        auto* pixels = first->data();
        auto* small = scaled->data();
        (*first)[0] = 77;
        std::shared_ptr<const void> held = first;
        std::weak_ptr<const void> stale = held;
        first.reset();
        auto second = pool->acquire(64);
        DCAPTURE_CHECK(second->data() != pixels);
        DCAPTURE_CHECK(pixels[0] == 77);
        std::thread consumer([frame = std::move(held)]() mutable { frame.reset(); });
        consumer.join();
        scaled.reset();

        auto next = pool->acquire(64);
        DCAPTURE_CHECK(next->data() == pixels);
        DCAPTURE_CHECK(!stale.lock());
        DCAPTURE_CHECK(pool->acquire(16)->data() == small);
        (*next)[0] = 42;
        std::weak_ptr<CpuBufferPool> retired = pool;
        pool.reset();
        DCAPTURE_CHECK(retired.expired());
        DCAPTURE_CHECK((*next)[0] == 42);
    }

    void cold_start() {
        std::array<BgraRow, 4> selected{};
        std::barrier start(4);
        std::array<std::thread, 4> workers;
        for (size_t i = 0; i < workers.size(); ++i) {
            workers[i] = std::thread([&, i] {
                start.arrive_and_wait();
                selected[i] = bgra_row(true, true);
            });
        }
        for (auto& worker : workers) worker.join();
        for (const auto row : selected) DCAPTURE_CHECK(row == bgra_row(true, true));
#if defined(DCAPTURE_HAVE_AVX2)
        const BgraRow expected = bgra_supports_avx512()  ? avx512_bgra_row(true, true)
                                 : bgra_supports_avx2()  ? avx2_bgra_row(true, true)
                                 : bgra_supports_sse41() ? sse41_bgra_row(true, true)
                                                         : baseline_bgra_row(true, true);
        DCAPTURE_CHECK(selected[0] == expected);
        const char* runtime_name = bgra_supports_avx512()  ? "AVX-512"
                                   : bgra_supports_avx2()  ? "AVX2"
                                   : bgra_supports_sse41() ? "SSE4.1"
                                                           : "baseline";
        std::cout << "BGRA runtime: " << runtime_name << '\n';
#elif defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
        DCAPTURE_CHECK(selected[0] == baseline_bgra_row(true, true));
        std::cout << "BGRA runtime: NEON\n";
#else
        DCAPTURE_CHECK(selected[0] == baseline_bgra_row(true, true));
        std::cout << "BGRA runtime: baseline\n";
#endif
    }

    void check_row(std::span<const uint8_t> src, std::span<uint8_t> storage, size_t offset, size_t pixels) {
        for (bool swap : {false, true}) {
            for (bool opaque : {false, true}) {
                std::vector<BgraRow> candidates = {baseline_bgra_row(swap, opaque), bgra_row(swap, opaque)};
#ifdef DCAPTURE_HAVE_AVX2
                if (swap || opaque) {
                    if (bgra_supports_sse41())
                        candidates.push_back(sse41_bgra_row(swap, opaque));
                    if (bgra_supports_avx2())
                        candidates.push_back(avx2_bgra_row(swap, opaque));
                    if (bgra_supports_avx512())
                        candidates.push_back(avx512_bgra_row(swap, opaque));
                }
#endif
                for (auto convert : candidates) {
                    std::ranges::fill(storage, 0xa5);
                    auto* dst = storage.data() + offset;
                    convert(src.data(), dst, pixels);
                    for (size_t i = 0; i < pixels * 4; i += 4) {
                        DCAPTURE_CHECK(dst[i] == src[i + (swap ? 2 : 0)]);
                        DCAPTURE_CHECK(dst[i + 1] == src[i + 1]);
                        DCAPTURE_CHECK(dst[i + 2] == src[i + (swap ? 0 : 2)]);
                        DCAPTURE_CHECK(dst[i + 3] == (opaque ? 255 : src[i + 3]));
                    }
                    const auto untouched = [](uint8_t b) { return b == 0xa5; };
                    DCAPTURE_CHECK(std::ranges::all_of(storage.first(offset), untouched));
                    DCAPTURE_CHECK(std::ranges::all_of(storage.subspan(offset + pixels * 4), untouched));
                }
            }
        }
    }

    void fill_pixels(std::span<uint8_t> data) {
        uint32_t state = 0x12345678;
        for (auto& byte : data) {
            state = state * 1664525u + 1013904223u;
            byte = static_cast<uint8_t>(state >> 24);
        }
    }

#if defined(__unix__) || defined(__APPLE__)
    void guarded_rows() {
        const auto page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        DCAPTURE_CHECK(page >= 1024 && page <= 1024 * 1024);
        auto* base = static_cast<uint8_t*>(mmap(nullptr, page * 5, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        DCAPTURE_CHECK(base != MAP_FAILED);
        std::span<uint8_t> input(base + page, page);
        std::span<uint8_t> output(base + page * 3, page);
        DCAPTURE_CHECK(mprotect(input.data(), page, PROT_READ | PROT_WRITE) == 0);
        DCAPTURE_CHECK(mprotect(output.data(), page, PROT_READ | PROT_WRITE) == 0);
        fill_pixels(input);
        DCAPTURE_CHECK(mprotect(input.data(), page, PROT_READ) == 0);
        for (size_t width = 1; width <= 65; ++width) {
            const size_t end = page - width * 4;
            for (size_t src : {size_t{0}, end})
                for (size_t dst : {size_t{0}, end}) check_row(input.subspan(src, width * 4), output, dst, width);
        }
        DCAPTURE_CHECK(munmap(base, page * 5) == 0);
    }
#endif
} // namespace

int main() {
    cold_start();
    buffer_lifetimes();
    std::vector<uint8_t> input(4 * 16384 + 32);
    fill_pixels(input);
    const auto original = input;
    std::vector<uint8_t> output(input.size());
    const auto check = [&](size_t width) {
        for (size_t offset = 0; offset < 32; ++offset) {
            check_row(std::span(input).subspan(offset, width * 4),
                      std::span(output).first(width * 4 + 32),
                      31 - offset,
                      width);
        }
    };
    for (size_t width = 0; width <= 129; ++width) check(width);
    for (size_t width : {1919, 1920, 3840, 16384}) check(width);
    DCAPTURE_CHECK(input == original);
#if defined(__unix__) || defined(__APPLE__)
    guarded_rows();
#endif
}
