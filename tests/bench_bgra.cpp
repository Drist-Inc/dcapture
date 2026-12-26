#include "core/bgra.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <string_view>
#include <vector>

using namespace dcapture::detail;

namespace {
    constexpr int rounds = 7;

    double benchmark(size_t w, size_t height) {
        const size_t bytes = w * height * 4;
        std::vector<uint8_t> input(bytes);
        for (size_t i = 0; i < bytes; ++i) input[i] = static_cast<uint8_t>(i * 73 + 19);
        std::array<std::vector<uint8_t>, 2> output{std::vector<uint8_t>(bytes), std::vector<uint8_t>(bytes)};
        const BgraRow rows[] = {baseline_bgra_row(true, true), bgra_row(true, true)};
        std::array<std::array<double, rounds>, 2> samples{};
        for (int round = 0; round <= rounds; ++round) {
            for (int i = 0; i < 2; ++i) {
                const int backend = (round + i) % 2;
                const size_t repeats = height == 1 ? 100000 : (w >= 3840 ? 8 : 16);
                const auto start = std::clock();
                for (size_t n = 0; n < repeats; ++n)
                    for (size_t y = 0; y < height; ++y)
                        rows[backend](input.data() + y * w * 4, output[backend].data() + y * w * 4, w);
                const auto elapsed = std::clock() - start;
                DCAPTURE_CHECK(elapsed > 0);
                const double us = 1e6 * elapsed / CLOCKS_PER_SEC / repeats;
                if (round)
                    samples[backend][round - 1] = us;
            }
        }
        DCAPTURE_CHECK(output[0] == output[1]);
        for (auto& series : samples) std::ranges::sort(series);
        const double base = samples[0][rounds / 2];
        const double selected = samples[1][rounds / 2];
        std::cout << "RGBx " << w << "x" << height << " baseline " << base << " us selected " << selected
                  << " us speedup " << base / selected << "x\n";
        return base / selected;
    }
} // namespace

int main(int argc, char** argv) {
    const bool gate = argc == 2 && std::string_view(argv[1]) == "--assert-speedup";
    if (argc != 1 && !gate)
        return 2;
    const auto speedup = benchmark(1920, 1);
    benchmark(1920, 1080);
    benchmark(3840, 2160);
    // Large frames are bandwidth-bound. Gate only the cache-resident shuffle.
    if (gate && bgra_row(true, true) != baseline_bgra_row(true, true))
        DCAPTURE_CHECK(speedup >= 1.10);
}
