#include "dcapture/platform/linux.hpp"
#include "dcapture/session.hpp"
#include "test_check.hpp"

#include "../src/backends/linux/explicit_sync.hpp"
#include "../src/backends/linux/pipewire_backend.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

    using dcapture::linux_detail::EarlyReleaseToken;
    using dcapture::linux_detail::UniqueFd;
    using dcapture::linux_detail::drm_fourcc_to_spa_format;
    using dcapture::linux_detail::export_dmabuf_read_sync_file;
    using dcapture::linux_detail::import_dmabuf_read_sync_file;
    using dcapture::linux_detail::make_early_release_callback;
    using dcapture::linux_detail::spa_format_to_drm_fourcc;
    using dcapture::linux_detail::wait_sync_file;

    constexpr uint32_t fourcc(char a, char b, char c, char d) noexcept {
        return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
               (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
               (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
               (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
    }

    bool is_fd_open(int fd) noexcept { return ::fcntl(fd, F_GETFD) != -1 || errno != EBADF; }

    void test_unique_fd_lifecycle() {
        // Record initial stdio state rather than assuming 0/1/2 are open in headless environments.
        const bool stdio_before[3]{is_fd_open(0), is_fd_open(1), is_fd_open(2)};

        UniqueFd empty;
        DCAPTURE_CHECK(!empty.valid());
        DCAPTURE_CHECK(empty.get() == -1);
        UniqueFd neg(-42);
        DCAPTURE_CHECK(!neg.valid());
        DCAPTURE_CHECK(neg.get() == -1);
        neg.reset(-1);

        DCAPTURE_CHECK(is_fd_open(0) == stdio_before[0]);
        DCAPTURE_CHECK(is_fd_open(1) == stdio_before[1]);
        DCAPTURE_CHECK(is_fd_open(2) == stdio_before[2]);

        int fds[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(fds, O_CLOEXEC) == 0);
        const int rfd = fds[0];
        const int wfd = fds[1];

        {
            UniqueFd reader(rfd);
            UniqueFd writer(wfd);
            DCAPTURE_CHECK(reader.valid());
            DCAPTURE_CHECK(writer.valid());

            UniqueFd dup_reader = reader.duplicate();
            DCAPTURE_CHECK(dup_reader.valid());
            DCAPTURE_CHECK(dup_reader.get() != reader.get());

            UniqueFd moved(std::move(reader));
            DCAPTURE_CHECK(!reader.valid());
            DCAPTURE_CHECK(moved.get() == rfd);

            const int released_fd = writer.release();
            DCAPTURE_CHECK(!writer.valid());
            DCAPTURE_CHECK(released_fd == wfd);
            DCAPTURE_CHECK(is_fd_open(released_fd));
            DCAPTURE_CHECK(::close(released_fd) == 0);
            DCAPTURE_CHECK(!is_fd_open(released_fd));
        }

        DCAPTURE_CHECK(!is_fd_open(rfd));
    }

    void test_early_release_consumer_vs_destructor() {
        // 1. Destructor releases automatically when consumer never calls on_gpu_consumed.
        int return_count = 0;
        {
            auto token = std::make_shared<EarlyReleaseToken>(
                std::vector<UniqueFd>{},
                UniqueFd{},
                [&return_count]() { ++return_count; },
                false);
            DCAPTURE_CHECK(!token->released());
            DCAPTURE_CHECK(return_count == 0);
        }
        DCAPTURE_CHECK(return_count == 1);

        // 2. Consumer early release with a signaled fence fires immediately and closes passed fd.
        return_count = 0;
        int pipe_fds[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(pipe_fds, O_CLOEXEC) == 0);
        UniqueFd keep_writer(pipe_fds[1]);
        const char ready_byte = 1;
        DCAPTURE_CHECK(::write(keep_writer.get(), &ready_byte, 1) == 1);
        const int sync_fd_raw = pipe_fds[0];
        DCAPTURE_CHECK(is_fd_open(sync_fd_raw));

        {
            auto token = std::make_shared<EarlyReleaseToken>(
                std::vector<UniqueFd>{},
                UniqueFd{},
                [&return_count]() { ++return_count; },
                false);
            auto cb = make_early_release_callback(token);
            cb(sync_fd_raw);
            DCAPTURE_CHECK(token->released());
            DCAPTURE_CHECK(!token->sync_failed());
            DCAPTURE_CHECK(return_count == 1);
            DCAPTURE_CHECK(!is_fd_open(sync_fd_raw));

            // Second call with another fd must NOT re-invoke return callback, and MUST still close the fd.
            int pipe_fds2[2]{-1, -1};
            DCAPTURE_CHECK(::pipe2(pipe_fds2, O_CLOEXEC) == 0);
            UniqueFd keep_writer2(pipe_fds2[1]);
            cb(pipe_fds2[0]);
            DCAPTURE_CHECK(return_count == 1);
            DCAPTURE_CHECK(!is_fd_open(pipe_fds2[0]));
        }
        DCAPTURE_CHECK(return_count == 1);

        // 3. Callback invoked after token destruction must still close transferred fd and not crash.
        std::function<void(int)> dangling_cb;
        {
            auto token = std::make_shared<EarlyReleaseToken>(
                std::vector<UniqueFd>{},
                UniqueFd{},
                [&return_count]() { ++return_count; },
                false);
            dangling_cb = make_early_release_callback(token);
        }
        DCAPTURE_CHECK(return_count == 2);

        int pipe_fds3[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(pipe_fds3, O_CLOEXEC) == 0);
        UniqueFd keep_writer3(pipe_fds3[1]);
        dangling_cb(pipe_fds3[0]);
        DCAPTURE_CHECK(return_count == 2);
        DCAPTURE_CHECK(!is_fd_open(pipe_fds3[0]));
    }

    void test_early_release_unsignaled_fence_refuses_unsync_return() {
        // Regression test for C3: when fence import fails AND the release fence never signals within
        // the wait timeout, EarlyReleaseToken must NOT return the buffer to the producer, must invoke
        // the sync-failure hook, and must still close the transferred fence fd.
        int dmabuf_sim[2]{-1, -1};
        int fence_sim[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(dmabuf_sim, O_CLOEXEC) == 0);
        DCAPTURE_CHECK(::pipe2(fence_sim, O_CLOEXEC) == 0);
        UniqueFd dmabuf_w(dmabuf_sim[1]);
        UniqueFd fence_w(fence_sim[1]);
        // Note: intentionally write nothing to fence_w so fence_sim[0] stays unsignaled.

        std::vector<UniqueFd> planes;
        planes.emplace_back(dmabuf_sim[0]);

        int return_calls = 0;
        int failure_calls = 0;
        auto token = std::make_shared<EarlyReleaseToken>(
            std::move(planes),
            UniqueFd{},
            [&return_calls]() { ++return_calls; },
            true,
            [&failure_calls]() { ++failure_calls; },
            15);

        auto cb = make_early_release_callback(token);
        cb(fence_sim[0]);

        DCAPTURE_CHECK(token->released());
        DCAPTURE_CHECK(token->sync_failed());
        DCAPTURE_CHECK(return_calls == 0);
        DCAPTURE_CHECK(failure_calls == 1);
        DCAPTURE_CHECK(!is_fd_open(fence_sim[0]));

        // Even when import_sync_on_release is false, supplying an unsignaled fence must NOT be ignored.
        int fence_sim2[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(fence_sim2, O_CLOEXEC) == 0);
        UniqueFd fence_w2(fence_sim2[1]);

        int return_calls2 = 0;
        int failure_calls2 = 0;
        auto token2 = std::make_shared<EarlyReleaseToken>(
            std::vector<UniqueFd>{},
            UniqueFd{},
            [&return_calls2]() { ++return_calls2; },
            false,
            [&failure_calls2]() { ++failure_calls2; },
            15);
        auto cb2 = make_early_release_callback(token2);
        cb2(fence_sim2[0]);

        DCAPTURE_CHECK(token2->released());
        DCAPTURE_CHECK(token2->sync_failed());
        DCAPTURE_CHECK(return_calls2 == 0);
        DCAPTURE_CHECK(failure_calls2 == 1);
        DCAPTURE_CHECK(!is_fd_open(fence_sim2[0]));
    }

    void test_wait_sync_file_rejects_pollnval() {
        int fds[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(fds, O_CLOEXEC) == 0);
        const int closed_fd = fds[0];
        DCAPTURE_CHECK(::close(fds[0]) == 0);
        DCAPTURE_CHECK(::close(fds[1]) == 0);
        DCAPTURE_CHECK(!wait_sync_file(closed_fd, 5));
    }

    void test_early_release_concurrent_race() {
        constexpr int kIterations = 200;
        for (int iter = 0; iter < kIterations; ++iter) {
            std::atomic<int> calls{0};
            auto token = std::make_shared<EarlyReleaseToken>(
                std::vector<UniqueFd>{},
                UniqueFd{},
                [&calls]() { calls.fetch_add(1, std::memory_order_relaxed); },
                false);
            auto cb = make_early_release_callback(token);

            std::atomic<bool> go{false};
            std::thread t1([&] {
                while (!go.load(std::memory_order_acquire)) {
                }
                cb(-1);
            });
            std::thread t2([&] {
                while (!go.load(std::memory_order_acquire)) {
                }
                cb(-1);
            });
            std::thread t3([&] {
                while (!go.load(std::memory_order_acquire)) {
                }
                token.reset();
            });

            go.store(true, std::memory_order_release);
            t1.join();
            t2.join();
            t3.join();

            DCAPTURE_CHECK(calls.load(std::memory_order_acquire) == 1);
        }
    }

    void test_early_release_import_failure_waits_and_closes() {
        // Pipe fd is not a dma-buf, so import fails; make the simulated fence readable so fallback
        // wait observes completion and returns the buffer safely while closing the fence fd.
        int dmabuf_sim[2]{-1, -1};
        int fence_sim[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(dmabuf_sim, O_CLOEXEC) == 0);
        DCAPTURE_CHECK(::pipe2(fence_sim, O_CLOEXEC) == 0);
        UniqueFd dmabuf_w(dmabuf_sim[1]);
        UniqueFd fence_w(fence_sim[1]);
        const char byte = 1;
        DCAPTURE_CHECK(::write(fence_w.get(), &byte, 1) == 1);

        std::vector<UniqueFd> planes;
        planes.emplace_back(dmabuf_sim[0]);
        int calls = 0;
        int failures = 0;
        auto token = std::make_shared<EarlyReleaseToken>(
            std::move(planes),
            UniqueFd{},
            [&calls]() { ++calls; },
            true,
            [&failures]() { ++failures; });
        auto cb = make_early_release_callback(token);
        cb(fence_sim[0]);
        DCAPTURE_CHECK(calls == 1);
        DCAPTURE_CHECK(failures == 0);
        DCAPTURE_CHECK(!token->sync_failed());
        DCAPTURE_CHECK(!is_fd_open(fence_sim[0]));
    }

    void test_spa_drm_format_mapping() {
        // Regression test for H1: little-endian DRM FourCC <-> SPA_VIDEO_FORMAT mapping.
        const uint32_t xrgb = fourcc('X', 'R', '2', '4'); // memory [B, G, R, x] == SPA_VIDEO_FORMAT_BGRx
        const uint32_t argb = fourcc('A', 'R', '2', '4'); // memory [B, G, R, A] == SPA_VIDEO_FORMAT_BGRA
        const uint32_t xbgr = fourcc('X', 'B', '2', '4'); // memory [R, G, B, x] == SPA_VIDEO_FORMAT_RGBx
        const uint32_t abgr = fourcc('A', 'B', '2', '4'); // memory [R, G, B, A] == SPA_VIDEO_FORMAT_RGBA

        const uint32_t spa_bgrx = drm_fourcc_to_spa_format(xrgb);
        const uint32_t spa_bgra = drm_fourcc_to_spa_format(argb);
        const uint32_t spa_rgbx = drm_fourcc_to_spa_format(xbgr);
        const uint32_t spa_rgba = drm_fourcc_to_spa_format(abgr);

        DCAPTURE_CHECK(spa_bgrx != 0);
        DCAPTURE_CHECK(spa_bgra != 0);
        DCAPTURE_CHECK(spa_rgbx != 0);
        DCAPTURE_CHECK(spa_rgba != 0);

        DCAPTURE_CHECK(spa_format_to_drm_fourcc(spa_bgrx) == xrgb);
        DCAPTURE_CHECK(spa_format_to_drm_fourcc(spa_bgra) == argb);
        DCAPTURE_CHECK(spa_format_to_drm_fourcc(spa_rgbx) == xbgr);
        DCAPTURE_CHECK(spa_format_to_drm_fourcc(spa_rgba) == abgr);

        // Reversed FourCCs (memory order [x, R, G, B] etc.) must NOT be mapped as BGRA/BGRx.
        DCAPTURE_CHECK(drm_fourcc_to_spa_format(fourcc('B', 'X', '2', '4')) == 0);
        DCAPTURE_CHECK(drm_fourcc_to_spa_format(fourcc('B', 'A', '2', '4')) == 0);
        DCAPTURE_CHECK(drm_fourcc_to_spa_format(fourcc('R', 'X', '2', '4')) == 0);
        DCAPTURE_CHECK(drm_fourcc_to_spa_format(fourcc('R', 'A', '2', '4')) == 0);
    }

    void test_dmabuf_sync_invalid_fds() {
        DCAPTURE_CHECK(!export_dmabuf_read_sync_file(-1).valid());
        DCAPTURE_CHECK(!import_dmabuf_read_sync_file(-1, -1));

        int pipe_fds[2]{-1, -1};
        DCAPTURE_CHECK(::pipe2(pipe_fds, O_CLOEXEC) == 0);
        UniqueFd r(pipe_fds[0]);
        UniqueFd w(pipe_fds[1]);
        // Non-dmabuf fd must gracefully fail without crashing.
        DCAPTURE_CHECK(!export_dmabuf_read_sync_file(r.get()).valid());
        DCAPTURE_CHECK(!import_dmabuf_read_sync_file(r.get(), w.get()));
    }

    void test_pipewire_retains_pre_wait_wake() {
        if (!dcapture::linux_detail::pipewire_runtime_available())
            return;
        auto backend = dcapture::linux_detail::make_pipewire_backend();
        backend->wake();
        DCAPTURE_CHECK(backend->wait_for_frame(dcapture::Clock::now()));
        DCAPTURE_CHECK(!backend->wait_for_frame(dcapture::Clock::now()));
    }

    void test_headless_platform_probes() {
        // Smoke tests: must not crash or hang regardless of display/bus availability.
        (void) dcapture::linux_platform::pipewire_runtime_available();
        (void) dcapture::linux_platform::x11_runtime_available();
        (void) dcapture::linux_platform::portal_available();

        const auto mods = dcapture::linux_platform::query_drm_modifiers(0);
        for (const auto& entry : mods) {
            DCAPTURE_CHECK(entry.drm_format != 0);
            DCAPTURE_CHECK(!entry.modifiers.empty());
        }

        // Save and unset DISPLAY to test graceful headless X11 behavior.
        const char* prev_display = std::getenv("DISPLAY");
        const std::string saved_display = prev_display ? std::string(prev_display) : std::string{};
        const bool had_display = (prev_display != nullptr);
        DCAPTURE_CHECK(::unsetenv("DISPLAY") == 0);

        const auto screens = dcapture::linux_platform::enumerate_sources(dcapture::SourceKind::Screen);
        const auto windows = dcapture::linux_platform::enumerate_sources(dcapture::SourceKind::Window);
        DCAPTURE_CHECK(screens.empty());
        DCAPTURE_CHECK(windows.empty());
        DCAPTURE_CHECK(!dcapture::linux_platform::window_process(12345).has_value());

        auto thumb = dcapture::linux_platform::capture_thumbnail(dcapture::SourceKind::Screen, 0, {320, 180});
        DCAPTURE_CHECK(!thumb.has_value());

        if (had_display) {
            DCAPTURE_CHECK(::setenv("DISPLAY", saved_display.c_str(), 1) == 0);
        }
    }

} // namespace

int main() {
    test_unique_fd_lifecycle();
    test_early_release_consumer_vs_destructor();
    test_early_release_unsignaled_fence_refuses_unsync_return();
    test_wait_sync_file_rejects_pollnval();
    test_early_release_concurrent_race();
    test_early_release_import_failure_waits_and_closes();
    test_spa_drm_format_mapping();
    test_dmabuf_sync_invalid_fds();
    test_pipewire_retains_pre_wait_wake();
    test_headless_platform_probes();
    return 0;
}
