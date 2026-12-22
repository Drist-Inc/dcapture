#include "core/bgra.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <string_view>
#include <vector>

using namespace dcapture::detail;

namespace {
    constexpr size_t width = 1920;
    constexpr int rounds = 7;

    double measure(BgraRow row, const uint8_t* src, uint8_t* dst, size_t height) {
        const size_t repeats = height == 1 ? 100000 : 16;
        const auto start = std::clock();
        for (size_t n = 0; n < repeats; ++n)
            for (size_t y = 0; y < height; ++y) row(src + y * width * 4, dst + y * width * 4, width);
        const auto elapsed = std::clock() - start;
        DCAPTURE_CHECK(elapsed > 0);
        return 1e6 * elapsed / CLOCKS_PER_SEC / repeats;
    }

    double benchmark(size_t height) {
        const size_t bytes = width * height * 4;
        std::vector<uint8_t> input(bytes);
        for (size_t i = 0; i < bytes; ++i) input[i] = static_cast<uint8_t>(i * 73 + 19);
        std::array<std::vector<uint8_t>, 2> output{std::vector<uint8_t>(bytes), std::vector<uint8_t>(bytes)};
        const BgraRow rows[] = {baseline_bgra_row(true, true), bgra_row(true, true)};
        std::array<std::array<double, rounds>, 2> samples{};
        for (int round = 0; round <= rounds; ++round) {
            for (int i = 0; i < 2; ++i) {
                const int backend = (round + i) % 2;
                const double us = measure(rows[backend], input.data(), output[backend].data(), height);
                if (round)
                    samples[backend][round - 1] = us;
            }
        }
        DCAPTURE_CHECK(output[0] == output[1]);
        for (auto& series : samples) std::ranges::sort(series);
        const double base = samples[0][rounds / 2];
        const double selected = samples[1][rounds / 2];
        std::cout << "RGBx " << width << "x" << height << " baseline " << base << " us selected " << selected
                  << " us speedup " << base / selected << "x\n";
        return base / selected;
    }
} // namespace

int main(int argc, char** argv) {
    const bool gate = argc == 2 && std::string_view(argv[1]) == "--assert-speedup";
    if (argc != 1 && !gate)
        return 2;
    const auto speedup = benchmark(1);
    benchmark(1080);
    // Large frames are bandwidth-bound. Gate only the cache-resident shuffle.
    if (gate && bgra_row(true, true) != baseline_bgra_row(true, true))
        DCAPTURE_CHECK(speedup >= 1.10);
}
