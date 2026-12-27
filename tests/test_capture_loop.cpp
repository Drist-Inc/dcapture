#include "dcapture/dcapture.hpp"
#include "../src/backends/macos/sck_backend.hpp"
#include "test_check.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
    using namespace dcapture;
    using namespace std::chrono_literals;

    constexpr auto kWatchdogTimeout = 5s;

    class FakeClock final : public CaptureClock {
    public:
        explicit FakeClock(TimePoint start = TimePoint{} + 10s) noexcept
            : now_ns_(std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count()) {}

        [[nodiscard]] TimePoint now() const noexcept override {
            return TimePoint{std::chrono::duration_cast<Duration>(
                std::chrono::nanoseconds{now_ns_.load(std::memory_order_acquire)})};
        }

        [[nodiscard]] int64_t now_us() const noexcept override {
            return now_ns_.load(std::memory_order_acquire) / 1000;
        }

        void advance(Duration delta) noexcept {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(delta).count();
            now_ns_.fetch_add(ns, std::memory_order_acq_rel);
        }

        void set(TimePoint tp) noexcept {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
            now_ns_.store(ns, std::memory_order_release);
        }

    private:
        std::atomic<int64_t> now_ns_{0};
    };

    class FakeWaiter final : public CaptureWaiter {
    public:
        explicit FakeWaiter(std::shared_ptr<FakeClock> clock, bool block_until_wake = false)
            : clock_(std::move(clock))
            , block_until_wake_(block_until_wake) {}

        bool wait_until(TimePoint deadline) noexcept override {
            std::unique_lock lock(mutex_);
            ++wait_count_;
            last_deadline_ = deadline;
            if (!block_until_wake_) {
                if (woken_) {
                    woken_ = false;
                    return true;
                }
                if (clock_->now() < deadline)
                    clock_->set(deadline);
                return false;
            }
            waiting_ = true;
            state_cv_.notify_all();
            wake_cv_.wait(lock, [this] { return woken_ || advance_to_deadline_; });
            waiting_ = false;
            if (woken_) {
                woken_ = false;
                return true;
            }
            advance_to_deadline_ = false;
            if (clock_->now() < deadline)
                clock_->set(deadline);
            return false;
        }

        void wake() noexcept override {
            {
                std::scoped_lock lock(mutex_);
                woken_ = true;
            }
            wake_cv_.notify_all();
        }

        void wait_until_blocked() {
            std::unique_lock lock(mutex_);
            const bool ok = state_cv_.wait_for(lock, kWatchdogTimeout, [this] { return waiting_; });
            DCAPTURE_CHECK(ok);
        }

        void step_deadline() {
            {
                std::scoped_lock lock(mutex_);
                advance_to_deadline_ = true;
            }
            wake_cv_.notify_all();
        }

        [[nodiscard]] int wait_count() const {
            std::scoped_lock lock(mutex_);
            return wait_count_;
        }

    private:
        std::shared_ptr<FakeClock> clock_;
        bool block_until_wake_ = false;
        mutable std::mutex mutex_;
        std::condition_variable wake_cv_;
        std::condition_variable state_cv_;
        bool waiting_ = false;
        bool woken_ = false;
        bool advance_to_deadline_ = false;
        int wait_count_ = 0;
        TimePoint last_deadline_{};
    };

    CapturedFrame make_test_frame(int width = 1920, int height = 1080, bool gpu = true, int64_t capture_ts_us = 0) {
        CapturedFrame frame;
        if (gpu) {
            D3d11Surface surf{};
            surf.width = width;
            surf.height = height;
            frame.surface = surf;
        } else {
            CpuBgraSurface surf{};
            surf.stride = width * 4;
            surf.width = width;
            surf.height = height;
            frame.surface = surf;
        }
        frame.timing.capture_ts_us = capture_ts_us;
        return frame;
    }

    PollResult make_poll_result(PollStatus status,
                                std::optional<CapturedFrame> frame = std::nullopt,
                                std::string message = {},
                                bool fell_back_to_cpu = false) {
        PollResult res{};
        res.status = status;
        res.frame = std::move(frame);
        res.message = std::move(message);
        res.fell_back_to_cpu = fell_back_to_cpu;
        return res;
    }

    class ScriptedBackend final : public CaptureBackend {
    public:
        using PollFn = std::function<PollResult(int poll_index)>;
        using StartFn = std::function<std::expected<void, std::string>(int start_index, const CaptureConfig&)>;
        using WaitFn = std::function<bool(TimePoint deadline)>;
        using StopFn = std::function<void()>;

        ScriptedBackend(PollFn on_poll,
                        StartFn on_start = nullptr,
                        WaitFn on_wait = nullptr,
                        bool gpu = true,
                        StopFn on_stop = nullptr)
            : on_poll_(std::move(on_poll))
            , on_start_(std::move(on_start))
            , on_wait_(std::move(on_wait))
            , on_stop_(std::move(on_stop))
            , gpu_(gpu) {}

        [[nodiscard]] std::string_view name() const noexcept override { return "scripted"; }
        [[nodiscard]] bool is_gpu() const noexcept override { return gpu_; }

        [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig& config) override {
            const int idx = start_count_.fetch_add(1, std::memory_order_acq_rel);
            if (on_start_)
                return on_start_(idx, config);
            return {};
        }

        void cancel_start() noexcept override {
            if (on_cancel)
                on_cancel();
        }
        StopFn on_cancel;

        void on_frame_rate_limited() noexcept override { ++rate_limited; }
        int rate_limited = 0;

        void stop() noexcept override {
            stop_count_.fetch_add(1, std::memory_order_acq_rel);
            if (on_stop_)
                on_stop_();
        }

        [[nodiscard]] PollResult poll() override {
            const int idx = poll_count_.fetch_add(1, std::memory_order_acq_rel);
            return on_poll_(idx);
        }

        bool wait_for_frame(TimePoint deadline) noexcept override {
            if (on_wait_)
                return on_wait_(deadline);
            return false;
        }

        void set_active_demand(bool active) noexcept override {
            active_demand_.store(active, std::memory_order_release);
            std::scoped_lock lock(mutex_);
            demand_history_.push_back(active);
        }

        [[nodiscard]] bool is_active_demand() const noexcept {
            return active_demand_.load(std::memory_order_acquire);
        }

        [[nodiscard]] bool is_target_hidden() const noexcept override {
            return target_hidden_.load(std::memory_order_acquire);
        }

        [[nodiscard]] std::string restore_token() const override {
            std::scoped_lock lock(mutex_);
            return restore_token_;
        }

        void set_restore_token(std::string token) {
            std::scoped_lock lock(mutex_);
            restore_token_ = std::move(token);
        }

        void set_target_hidden(bool hidden) noexcept { target_hidden_.store(hidden, std::memory_order_release); }

        [[nodiscard]] int poll_count() const noexcept { return poll_count_.load(std::memory_order_acquire); }
        [[nodiscard]] int start_count() const noexcept { return start_count_.load(std::memory_order_acquire); }
        [[nodiscard]] int stop_count() const noexcept { return stop_count_.load(std::memory_order_acquire); }

        [[nodiscard]] std::vector<bool> demand_history() const {
            std::scoped_lock lock(mutex_);
            return demand_history_;
        }

    private:
        PollFn on_poll_;
        StartFn on_start_;
        WaitFn on_wait_;
        StopFn on_stop_;
        bool gpu_ = true;
        std::atomic<int> poll_count_{0};
        std::atomic<int> start_count_{0};
        std::atomic<int> stop_count_{0};
        std::atomic<bool> active_demand_{false};
        std::atomic<bool> target_hidden_{false};
        mutable std::mutex mutex_;
        std::string restore_token_;
        std::vector<bool> demand_history_;
    };

    struct EventSync {
        std::mutex mutex;
        std::condition_variable cv;
        bool ended = false;
        bool errored = false;
        std::string error_message;
        std::vector<bool> pause_events;
        std::vector<std::string> tokens;
        std::vector<uint64_t> sequences;
        std::vector<int64_t> arrival_timestamps;
        std::vector<int> frame_widths;

        void wait_ended() {
            std::unique_lock lock(mutex);
            const bool ok = cv.wait_for(lock, kWatchdogTimeout, [this] { return ended; });
            DCAPTURE_CHECK(ok);
        }

        void wait_errored() {
            std::unique_lock lock(mutex);
            const bool ok = cv.wait_for(lock, kWatchdogTimeout, [this] { return errored; });
            DCAPTURE_CHECK(ok);
        }

        void wait_frames(size_t count) {
            std::unique_lock lock(mutex);
            const bool ok = cv.wait_for(lock, kWatchdogTimeout, [this, count] { return sequences.size() >= count; });
            DCAPTURE_CHECK(ok);
        }
    };

    CaptureCallbacks make_callbacks(EventSync& sync) {
        return CaptureCallbacks{
            .on_frame =
                [&](const CapturedFrame& frame) {
                    {
                        std::scoped_lock lock(sync.mutex);
                        sync.sequences.push_back(frame.sequence);
                        sync.arrival_timestamps.push_back(frame.timing.arrival_ts_us);
                        sync.frame_widths.push_back(frame.dimensions().width);
                    }
                    sync.cv.notify_all();
                },
            .on_paused =
                [&](bool paused) {
                    {
                        std::scoped_lock lock(sync.mutex);
                        sync.pause_events.push_back(paused);
                    }
                    sync.cv.notify_all();
                },
            .on_ended =
                [&]() {
                    {
                        std::scoped_lock lock(sync.mutex);
                        sync.ended = true;
                    }
                    sync.cv.notify_all();
                },
            .on_error =
                [&](std::string msg) {
                    {
                        std::scoped_lock lock(sync.mutex);
                        sync.errored = true;
                        sync.error_message = std::move(msg);
                    }
                    sync.cv.notify_all();
                },
            .on_restore_token =
                [&](std::string token) {
                    {
                        std::scoped_lock lock(sync.mutex);
                        sync.tokens.push_back(std::move(token));
                    }
                    sync.cv.notify_all();
                },
        };
    }

    // 1. 240Hz native push backend paced to 60fps without drift.
    void test_session_240hz_to_60fps_no_drift() {
        auto clock = std::make_shared<FakeClock>(TimePoint{} + 100s);
        const TimePoint start_tp = clock->now();
        int push_index = 0;

        auto backend = std::make_unique<ScriptedBackend>(
            [&](int idx) -> PollResult {
                if (idx >= 240)
                    return make_poll_result(PollStatus::Ended);
                return make_poll_result(PollStatus::Frame, make_test_frame(2560, 1440, true, clock->now_us() - 500));
            },
            nullptr,
            [&](TimePoint) -> bool {
                ++push_index;
                clock->set(start_tp + std::chrono::nanoseconds(static_cast<int64_t>(push_index) * 1'000'000'000LL / 240));
                return true;
            },
            true);
        ScriptedBackend* backend_ptr = backend.get();

        auto waiter = std::make_unique<FakeWaiter>(clock);
        EventSync sync;

        CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);
        CaptureConfig cfg;
        cfg.max_fps = 60;
        DCAPTURE_CHECK(session.start(cfg).has_value());

        sync.wait_ended();
        DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
        session.stop();
        DCAPTURE_CHECK(backend_ptr->stop_count() == 1);

        const CaptureMetrics m = session.metrics();
        DCAPTURE_CHECK(m.frames_fresh == 60);
        DCAPTURE_CHECK(m.frames_rate_limited == 180);
        DCAPTURE_CHECK(m.frames_repeated == 0);
        DCAPTURE_CHECK(m.source_width == 2560);
        DCAPTURE_CHECK(m.source_height == 1440);
        DCAPTURE_CHECK(m.gpu_active);
        DCAPTURE_CHECK(m.frame_age.count == 60);
        DCAPTURE_CHECK(sync.sequences.size() == 60);
        for (size_t i = 0; i < sync.sequences.size(); ++i)
            DCAPTURE_CHECK(sync.sequences[i] == i + 1);
    }

    // 2. Regression H5: Alternating NoFrame at deadline + slightly late Frame must NEVER starve.
    void test_session_no_frame_does_not_starve_late_fresh_frames() {
        auto clock = std::make_shared<FakeClock>(TimePoint{} + 10s);
        const TimePoint t0 = clock->now();
        int step = 0;

        // 50fps (20ms interval):
        // step 0: t=0ms -> Frame
        // step 1: t=20ms -> NoFrame, then wait_for_frame wakes at t=21ms
        // step 2: t=21ms -> Frame (MUST be accepted!)
        // Repeat for 10 alternating pairs.
        auto backend = std::make_unique<ScriptedBackend>(
            [&](int idx) -> PollResult {
                if (idx == 0)
                    return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, true));
                if (idx > 20)
                    return make_poll_result(PollStatus::Ended);
                if ((idx % 2) == 1)
                    return make_poll_result(PollStatus::NoFrame);
                return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, true));
            },
            nullptr,
            [&](TimePoint) -> bool {
                ++step;
                const int pair = (step + 1) / 2;
                if ((step % 2) == 1)
                    clock->set(t0 + std::chrono::milliseconds(pair * 20));
                else
                    clock->set(t0 + std::chrono::milliseconds(pair * 20 + 1));
                return true;
            },
            true);

        auto waiter = std::make_unique<FakeWaiter>(clock);
        EventSync sync;
        CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);

        CaptureConfig cfg;
        cfg.max_fps = 50;
        cfg.stall_after = 5s;
        cfg.idle_repeat_every = 5s;
        DCAPTURE_CHECK(session.start(cfg).has_value());
        sync.wait_ended();
        session.stop();

        const CaptureMetrics m = session.metrics();
        DCAPTURE_CHECK(m.frames_fresh == 11);
        DCAPTURE_CHECK(m.frames_rate_limited == 0);
    }

    // 3. Regression H6: Rate-limited frame B must NOT overwrite published held frame A.
    void test_session_rate_limited_frame_does_not_replace_held_frame() {
        auto clock = std::make_shared<FakeClock>(TimePoint{} + 10s);
        const TimePoint t0 = clock->now();
        int step = 0;

        auto backend = std::make_unique<ScriptedBackend>(
            [&](int idx) -> PollResult {
                // idx 0 at t=0ms: Frame A (width 1111) -> accepted and held.
                if (idx == 0)
                    return make_poll_result(PollStatus::Frame, make_test_frame(1111, 720, false));
                // idx 1 at t=5ms: Frame B (width 2222) -> rate-limited, must NOT replace held frame A.
                if (idx == 1)
                    return make_poll_result(PollStatus::Frame, make_test_frame(2222, 720, false));
                // idx 2 at t=1100ms: NoFrame -> idle heartbeat repeats held frame A (width 1111).
                if (idx == 2)
                    return make_poll_result(PollStatus::NoFrame);
                return make_poll_result(PollStatus::Ended);
            },
            nullptr,
            [&](TimePoint) -> bool {
                ++step;
                if (step == 1)
                    clock->set(t0 + 5ms);
                else
                    clock->set(t0 + 1100ms);
                return true;
            },
            false);

        auto waiter = std::make_unique<FakeWaiter>(clock);
        EventSync sync;
        auto* backend_ptr = backend.get();
        CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);

        CaptureConfig cfg;
        cfg.max_fps = 60;
        cfg.stall_after = 10s;
        cfg.idle_repeat_every = 500ms;
        DCAPTURE_CHECK(session.start(cfg).has_value());
        sync.wait_ended();
        session.stop();

        const CaptureMetrics m = session.metrics();
        DCAPTURE_CHECK(m.frames_fresh == 1);
        DCAPTURE_CHECK(m.frames_rate_limited == 1);
        DCAPTURE_CHECK(backend_ptr->rate_limited == 1);
        DCAPTURE_CHECK(m.frames_repeated == 1);
        DCAPTURE_CHECK((sync.frame_widths == std::vector<int>{1111, 1111}));
    }

    // 4. DemandGate OFF -> refresh (with demand-aware backend, H8) -> ON transitions.
    void test_session_demand_gate_off_to_on_and_refresh() {
        auto clock = std::make_shared<FakeClock>(TimePoint{} + 10s);
        auto waiter_raw = std::make_unique<FakeWaiter>(clock, /*block_until_wake=*/true);
        FakeWaiter* waiter_ptr = waiter_raw.get();

        ScriptedBackend* backend_ptr = nullptr;
        auto backend_raw = std::make_unique<ScriptedBackend>([&](int idx) -> PollResult {
            // Demand-aware backend: produces frames ONLY while set_active_demand(true) is active!
            if (!backend_ptr || !backend_ptr->is_active_demand())
                return make_poll_result(PollStatus::NoFrame);
            return make_poll_result(
                PollStatus::Frame, make_test_frame(1920, 1080, false, clock->now_us()), {}, idx == 0);
        });
        backend_ptr = backend_raw.get();

        EventSync sync;
        CaptureSession session(make_callbacks(sync), std::move(backend_raw), std::move(waiter_raw), clock);

        CaptureConfig cfg;
        cfg.max_fps = 60;
        cfg.initial_demand = DemandState{.encode = false, .local_preview = false, .remote_preview = false,};
        DCAPTURE_CHECK(session.start(cfg).has_value());

        // Loop must gate idle and block on waiter without polling backend.
        waiter_ptr->wait_until_blocked();
        DCAPTURE_CHECK(backend_ptr->poll_count() == 0);
        DCAPTURE_CHECK(!backend_ptr->is_active_demand());
        DCAPTURE_CHECK(session.metrics().frames_fresh == 0);
        DCAPTURE_CHECK(session.metrics().frames_gated_idle >= 1);

        // One-shot refresh while demand is OFF activates demand-aware backend for 1 frame, then deactivates it.
        session.request_refresh();
        sync.wait_frames(1);
        waiter_ptr->wait_until_blocked();
        DCAPTURE_CHECK(backend_ptr->poll_count() == 1);
        DCAPTURE_CHECK(!backend_ptr->is_active_demand());
        DCAPTURE_CHECK(session.metrics().frames_fresh == 1);
        DCAPTURE_CHECK(session.metrics().fallbacks_to_cpu == 1);

        // Turning demand ON activates backend and resumes normal capture.
        clock->advance(20ms);
        session.set_demand(DemandState{.encode = true, .local_preview = false, .remote_preview = false,});
        sync.wait_frames(2);
        waiter_ptr->wait_until_blocked();
        waiter_ptr->step_deadline();
        sync.wait_frames(3);

        session.stop();
        DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
        DCAPTURE_CHECK(session.metrics().frames_fresh >= 3);
    }

    // 5. CaptureHold stall -> pause -> repeat -> live resume -> secure desktop -> live resume + H7 persistent wake.
    void test_session_hold_stall_pause_secure_desktop_and_no_spin() {
        auto clock = std::make_shared<FakeClock>(TimePoint{} + 50s);
        auto waiter = std::make_unique<FakeWaiter>(clock);
        std::atomic<int> native_wait_calls{0};

        auto backend = std::make_unique<ScriptedBackend>(
            [&](int idx) -> PollResult {
                if (idx == 0)
                    return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, true));
                if (idx <= 14)
                    return make_poll_result(PollStatus::NoFrame);
                if (idx == 15)
                    return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, true));
                if (idx <= 17)
                    return make_poll_result(PollStatus::SecureDesktop);
                if (idx == 18)
                    return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, true));
                return make_poll_result(PollStatus::Ended);
            },
            nullptr,
            [&](TimePoint dl) -> bool {
                // Deliberately simulate a native wait that wakes immediately (persistent event) when called,
                // advancing only 1ms when unpaused. If called while paused, this would spin hundreds of times!
                native_wait_calls.fetch_add(1, std::memory_order_relaxed);
                if (clock->now() < dl)
                    clock->set(dl);
                return true;
            },
            true);
        FakeWaiter* waiter_ptr = waiter.get();

        EventSync sync;
        CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);

        CaptureConfig cfg;
        cfg.max_fps = 50; // 20ms interval
        cfg.stall_after = 200ms;
        cfg.retry_every = 100ms;
        cfg.idle_repeat_every = 5000ms;
        DCAPTURE_CHECK(session.start(cfg).has_value());

        sync.wait_ended();
        session.stop();

        const CaptureMetrics m = session.metrics();
        DCAPTURE_CHECK(m.frames_fresh == 3);
        DCAPTURE_CHECK(m.frames_repeated >= 2);
        DCAPTURE_CHECK(m.pause_transitions == 2);
        DCAPTURE_CHECK((sync.pause_events == std::vector<bool>{true, false, true, false}));
        // H7 check: paused waits went through generic waiter, NOT spinning on native wait_for_frame.
        DCAPTURE_CHECK(waiter_ptr->wait_count() >= 2);
        DCAPTURE_CHECK(native_wait_calls.load(std::memory_order_relaxed) < 50);
    }

    // 6. Idle heartbeat repeats held frame on static screen, obeys max_fps (M2), and never repeats early-release GPU frames (C2).
    void test_session_idle_heartbeat_pacing_and_early_release_safety() {
        // 6a: Standard static screen heartbeat
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 20s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            const auto captured = clock->now_us() - 500;

            auto backend = std::make_unique<ScriptedBackend>([captured](int idx) -> PollResult {
                if (idx == 0)
                    return make_poll_result(PollStatus::Frame, make_test_frame(1920, 1080, false, captured));
                if (idx <= 100)
                    return make_poll_result(PollStatus::NoFrame);
                return make_poll_result(PollStatus::Ended);
            });

            EventSync sync;
            uint64_t delivered = 0;
            int64_t last_arrival = 0;
            auto cb = make_callbacks(sync);
            cb.on_frame = [&](const CapturedFrame& frame) {
                ++delivered;
                DCAPTURE_CHECK(frame.sequence == delivered);
                DCAPTURE_CHECK(frame.timing.repeated == (delivered > 1));
                DCAPTURE_CHECK(frame.timing.arrival_ts_us == clock->now_us());
                DCAPTURE_CHECK(frame.timing.arrival_ts_us > last_arrival);
                last_arrival = frame.timing.arrival_ts_us;
                DCAPTURE_CHECK(frame.timing.capture_ts_us == (delivered == 1 ? captured : last_arrival));
            };
            CaptureSession session(std::move(cb), std::move(backend), std::move(waiter), clock);

            CaptureConfig cfg;
            cfg.max_fps = 50;
            cfg.stall_after = 10s;
            cfg.idle_repeat_every = 500ms;
            DCAPTURE_CHECK(session.start(cfg).has_value());

            sync.wait_ended();
            session.stop();

            const CaptureMetrics m = session.metrics();
            DCAPTURE_CHECK(m.frames_fresh == 1);
            DCAPTURE_CHECK(m.frames_repeated >= 3);
            DCAPTURE_CHECK(m.pause_transitions == 0);
            DCAPTURE_CHECK(delivered == m.frames_fresh + m.frames_repeated);
            DCAPTURE_CHECK(m.frame_age.count == 1 && m.frame_age.sum_us == 500);
        }

        // 6b: Regression M2: 1fps capture with 10ms idle_repeat_every must NOT exceed 1fps.
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 20s);
            const TimePoint t0 = clock->now();
            int wakes = 0;

            auto backend = std::make_unique<ScriptedBackend>(
                [](int idx) -> PollResult {
                    if (idx == 0)
                        return make_poll_result(PollStatus::Frame, make_test_frame(640, 360, false));
                    if (idx <= 100)
                        return make_poll_result(PollStatus::NoFrame);
                    return make_poll_result(PollStatus::Ended);
                },
                nullptr,
                [&](TimePoint) -> bool {
                    ++wakes;
                    clock->set(t0 + std::chrono::milliseconds(wakes * 20)); // 2 seconds total
                    return true;
                },
                false);

            auto waiter = std::make_unique<FakeWaiter>(clock);
            EventSync sync;
            CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);

            CaptureConfig cfg;
            cfg.max_fps = 1;
            cfg.stall_after = 10s;
            cfg.idle_repeat_every = 10ms;
            DCAPTURE_CHECK(session.start(cfg).has_value());
            sync.wait_ended();
            session.stop();

            const CaptureMetrics m = session.metrics();
            DCAPTURE_CHECK(m.frames_fresh == 1);
            DCAPTURE_CHECK(m.frames_repeated <= 2); // At most 1fps over 2 seconds, NOT 100!
        }

        // 6c: Regression C2 + P2-H3: Early-release GPU frame (`on_gpu_consumed` set) must NEVER be repeated
        // and must NEVER cause heartbeat busy-spin (simulated time must advance cleanly across NoFrame polls!).
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 20s);
            const TimePoint t0 = clock->now();
            auto waiter = std::make_unique<FakeWaiter>(clock);
            FakeWaiter* waiter_ptr = waiter.get();
            std::atomic<int> release_calls{0};

            auto backend = std::make_unique<ScriptedBackend>([&](int idx) -> PollResult {
                // Switching to an early-release surface must also discard the previous held frame.
                if (idx == 0)
                    return make_poll_result(PollStatus::Frame, make_test_frame(640, 360, false));
                if (idx == 1) {
                    CapturedFrame frame = make_test_frame(1920, 1080, true);
                    frame.on_gpu_consumed = [&release_calls, lease = std::make_shared<int>()](int) {
                        // Delivery must not duplicate the backend's release callback.
                        DCAPTURE_CHECK(lease.use_count() == 1);
                        release_calls.fetch_add(1, std::memory_order_acq_rel);
                    };
                    return make_poll_result(PollStatus::Frame, std::move(frame));
                }
                if (idx <= 26)
                    return make_poll_result(PollStatus::NoFrame);
                return make_poll_result(PollStatus::Ended);
            });

            EventSync sync;
            int total_frames = 0;
            auto cb = make_callbacks(sync);
            cb.on_frame = [&](const CapturedFrame& frame) {
                ++total_frames;
                if (frame.on_gpu_consumed)
                    frame.on_gpu_consumed(-1);
            };

            CaptureSession session(std::move(cb), std::move(backend), std::move(waiter), clock);
            CaptureConfig cfg;
            cfg.max_fps = 10; // 100ms interval
            cfg.stall_after = 5s;
            cfg.retry_every = 100ms;
            cfg.idle_repeat_every = 100ms;
            DCAPTURE_CHECK(session.start(cfg).has_value());

            sync.wait_ended();
            session.stop();

            DCAPTURE_CHECK(total_frames == 2);
            DCAPTURE_CHECK(release_calls.load(std::memory_order_acquire) == 1);
            DCAPTURE_CHECK(session.metrics().frames_repeated == 0);
            DCAPTURE_CHECK(clock->now() - t0 >= 2500ms);
            DCAPTURE_CHECK(waiter_ptr->wait_count() >= 26);
        }

        // 6d: Regression P2-H4: 1fps + 1s heartbeat must NOT starve fresh frames arriving 1ms after NoFrame!
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 10s);
            const TimePoint t0 = clock->now();
            int step = 0;

            auto backend = std::make_unique<ScriptedBackend>(
                [](int idx) -> PollResult {
                    if (idx == 0)
                        return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, false));
                    if (idx > 20)
                        return make_poll_result(PollStatus::Ended);
                    if ((idx % 2) == 1)
                        return make_poll_result(PollStatus::NoFrame);
                    return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, false));
                },
                nullptr,
                [&](TimePoint) -> bool {
                    ++step;
                    const int pair = (step + 1) / 2;
                    if ((step % 2) == 1)
                        clock->set(t0 + std::chrono::milliseconds(pair * 1000));
                    else
                        clock->set(t0 + std::chrono::milliseconds(pair * 1000 + 1));
                    return true;
                },
                false);

            auto waiter = std::make_unique<FakeWaiter>(clock);
            EventSync sync;
            CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);

            CaptureConfig cfg;
            cfg.max_fps = 1;
            cfg.stall_after = 10s;
            cfg.idle_repeat_every = 1s;
            DCAPTURE_CHECK(session.start(cfg).has_value());
            sync.wait_ended();
            session.stop();

            const CaptureMetrics m = session.metrics();
            DCAPTURE_CHECK(m.frames_fresh == 11);
            DCAPTURE_CHECK(m.frames_rate_limited == 0);
        }
    }

    // 7. DeviceLost recovery, restore-token strict ordering (H4), failure, and worker exception boundary (H11).
    void test_session_device_lost_ordering_and_terminal_states() {
        // 7a: Restore-token ordering under immediate DeviceLost across 50 iterations (H4).
        for (int iter = 0; iter < 50; ++iter) {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 30s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            ScriptedBackend* backend_ptr = nullptr;

            auto backend = std::make_unique<ScriptedBackend>(
                [](int idx) -> PollResult {
                    if (idx == 0)
                        return make_poll_result(PollStatus::DeviceLost, std::nullopt, "DXGI_ERROR_DEVICE_RESET");
                    if (idx == 1)
                        return make_poll_result(PollStatus::Frame, make_test_frame());
                    return make_poll_result(PollStatus::Ended);
                },
                [&](int start_idx, const CaptureConfig&) -> std::expected<void, std::string> {
                    if (backend_ptr)
                        backend_ptr->set_restore_token(start_idx == 0 ? "token-v1" : "token-v2");
                    return {};
                });
            backend_ptr = backend.get();
            backend_ptr->set_restore_token("token-v1");

            EventSync sync;
            CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);

            CaptureConfig cfg;
            cfg.max_fps = 60;
            cfg.retry_every = 100ms;
            DCAPTURE_CHECK(session.start(cfg).has_value());
            sync.wait_ended();

            DCAPTURE_CHECK(session.state() == CaptureState::Stopped);
            DCAPTURE_CHECK(session.restore_token() == "token-v2");
            DCAPTURE_CHECK(session.metrics().backend_restarts == 1);
            DCAPTURE_CHECK(session.metrics().frames_fresh == 1);
            DCAPTURE_CHECK((sync.tokens == std::vector<std::string>{"token-v1", "token-v2"}));
            DCAPTURE_CHECK((sync.pause_events == std::vector<bool>{true, false}));
            // Backend stopped once during DeviceLost and once on final Ended = 2 total stops for 2 starts.
            DCAPTURE_CHECK(backend_ptr->start_count() == 2);
            DCAPTURE_CHECK(backend_ptr->stop_count() == 2);
            session.stop();
            DCAPTURE_CHECK(backend_ptr->stop_count() == 2);
        }

        // 7b: Unrecoverable DeviceLost (restart fails)
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 30s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<ScriptedBackend>(
                [](int) -> PollResult { return make_poll_result(PollStatus::DeviceLost); },
                [](int start_idx, const CaptureConfig&) -> std::expected<void, std::string> {
                    if (start_idx > 0)
                        return std::unexpected(std::string("GPU removed permanently"));
                    return {};
                });
            ScriptedBackend* backend_ptr = backend.get();

            EventSync sync;
            CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);
            DCAPTURE_CHECK(session.start(CaptureConfig{}).has_value());
            sync.wait_errored();

            DCAPTURE_CHECK(session.failed());
            DCAPTURE_CHECK(session.state() == CaptureState::Failed);
            DCAPTURE_CHECK(sync.error_message == "GPU removed permanently");
            DCAPTURE_CHECK(session.metrics().backend_restarts == 1);
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
            session.stop();
            DCAPTURE_CHECK(session.state() == CaptureState::Stopped);
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
        }

        // 7c: Direct PollStatus::Failed stops backend exactly once before on_error.
        {
            auto clock = std::make_shared<FakeClock>();
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<ScriptedBackend>([](int) -> PollResult {
                return make_poll_result(PollStatus::Failed, std::nullopt, "portal stream failed");
            });
            ScriptedBackend* backend_ptr = backend.get();

            EventSync sync;
            CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);
            DCAPTURE_CHECK(session.start(CaptureConfig{}).has_value());
            sync.wait_errored();

            DCAPTURE_CHECK(session.failed());
            DCAPTURE_CHECK(sync.error_message == "portal stream failed");
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
            session.stop();
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
        }

        // 7d: Worker exception boundary (H11): throwing poll() must NOT terminate process.
        {
            auto clock = std::make_shared<FakeClock>();
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<ScriptedBackend>([](int) -> PollResult {
                throw std::runtime_error("simulated driver exception");
            });
            ScriptedBackend* backend_ptr = backend.get();

            EventSync sync;
            CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);
            DCAPTURE_CHECK(session.start(CaptureConfig{}).has_value());
            sync.wait_errored();

            DCAPTURE_CHECK(session.failed());
            DCAPTURE_CHECK(sync.error_message == "simulated driver exception");
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
            session.stop();
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
        }
    }

    // 8. Regressions C1, H1, H2, H3: Re-entrant stop, self-destruction in callback, cancellation in on_paused,
    //    and concurrent external stop + callback start().
    void test_session_reentrancy_and_lifecycle_safety() {
        // 8a: Worker-only re-entrant stop() WITHOUT external stop() transitions to Stopped & stops backend once (H2).
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 5s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            std::mutex m;
            std::condition_variable cv;
            bool backend_stopped = false;

            auto backend = std::make_unique<ScriptedBackend>(
                [](int) -> PollResult { return make_poll_result(PollStatus::Frame, make_test_frame()); },
                nullptr,
                nullptr,
                true,
                [&] {
                    {
                        std::scoped_lock lock(m);
                        backend_stopped = true;
                    }
                    cv.notify_all();
                });
            ScriptedBackend* backend_ptr = backend.get();

            std::unique_ptr<CaptureSession> session;
            std::atomic<int> frames_seen{0};
            CaptureCallbacks cb{};
            cb.on_frame = [&](const CapturedFrame&) {
                if (frames_seen.fetch_add(1, std::memory_order_acq_rel) == 0 && session)
                    session->stop();
            };
            session = std::make_unique<CaptureSession>(std::move(cb), std::move(backend), std::move(waiter), clock);
            DCAPTURE_CHECK(session->start(CaptureConfig{}).has_value());

            {
                std::unique_lock lock(m);
                DCAPTURE_CHECK(cv.wait_for(lock, kWatchdogTimeout, [&] { return backend_stopped; }));
            }
            // Poll state without calling external stop(): must already be Stopped!
            const auto deadline = std::chrono::steady_clock::now() + kWatchdogTimeout;
            while (session->state() != CaptureState::Stopped && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();

            DCAPTURE_CHECK(session->state() == CaptureState::Stopped);
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
            DCAPTURE_CHECK(frames_seen.load(std::memory_order_acquire) == 1);
        }

        // 8b: Destroying CaptureSession from INSIDE on_frame callback (C1) must not std::terminate or leak!
        {
            struct StopSignal {
                std::mutex m;
                std::condition_variable cv;
                bool backend_stopped = false;
                bool state_destroyed = false;
                std::atomic<bool> ready{false};
            };
            auto signal = std::make_shared<StopSignal>();
            auto state_guard = std::shared_ptr<void>(nullptr, [signal](void*) {
                std::scoped_lock lock(signal->m);
                signal->state_destroyed = true;
                signal->cv.notify_all();
            });
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 5s);
            auto waiter = std::make_unique<FakeWaiter>(clock);

            auto backend = std::make_unique<ScriptedBackend>(
                [](int) -> PollResult { return make_poll_result(PollStatus::Frame, make_test_frame()); },
                nullptr,
                nullptr,
                true,
                [signal] {
                    std::scoped_lock lock(signal->m);
                    signal->backend_stopped = true;
                    signal->cv.notify_all();
                });

            auto own_m = std::make_shared<std::mutex>();
            auto session_box = std::make_shared<std::unique_ptr<CaptureSession>>();
            CaptureCallbacks cb{};
            cb.on_frame = [signal, own_m, session_box, guard = std::move(state_guard)](const CapturedFrame&) {
                (void) guard;
                while (!signal->ready.load(std::memory_order_acquire))
                    std::this_thread::yield();
                std::unique_ptr<CaptureSession> local;
                {
                    std::scoped_lock lock(*own_m);
                    local = std::move(*session_box);
                }
                local.reset(); // Destroys CaptureSession from worker thread!
            };
            {
                std::scoped_lock lock(*own_m);
                *session_box =
                    std::make_unique<CaptureSession>(std::move(cb), std::move(backend), std::move(waiter), clock);
            }
            DCAPTURE_CHECK((*session_box)->start(CaptureConfig{}).has_value());
            signal->ready.store(true, std::memory_order_release);

            std::unique_lock lock(signal->m);
            DCAPTURE_CHECK(signal->cv.wait_for(
                lock, kWatchdogTimeout, [&] { return signal->backend_stopped && signal->state_destroyed; }));
        }

        // 8c: Cancellation inside on_paused(true) cancels repeated frame AND cancels DeviceLost restart (H3).
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 5s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<ScriptedBackend>([](int idx) -> PollResult {
                if (idx == 0)
                    return make_poll_result(PollStatus::Frame, make_test_frame());
                return make_poll_result(PollStatus::DeviceLost);
            });
            ScriptedBackend* backend_ptr = backend.get();

            std::unique_ptr<CaptureSession> session;
            std::atomic<int> frames_seen{0};
            std::atomic<int> paused_seen{0};
            CaptureCallbacks cb{};
            cb.on_frame = [&](const CapturedFrame&) { frames_seen.fetch_add(1, std::memory_order_acq_rel); };
            cb.on_paused = [&](bool paused) {
                if (paused && session) {
                    paused_seen.fetch_add(1, std::memory_order_acq_rel);
                    session->stop();
                }
            };
            session = std::make_unique<CaptureSession>(std::move(cb), std::move(backend), std::move(waiter), clock);
            DCAPTURE_CHECK(session->start(CaptureConfig{}).has_value());

            const auto deadline = std::chrono::steady_clock::now() + kWatchdogTimeout;
            while (paused_seen.load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            session->stop();

            DCAPTURE_CHECK(frames_seen.load(std::memory_order_acquire) == 1);
            DCAPTURE_CHECK(backend_ptr->start_count() == 1); // No restart after on_paused called stop()!
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
        }

        // 8d: Concurrent external stop() + callback start() must reject worker start() with zero deadlock (H1).
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 5s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<ScriptedBackend>([](int) -> PollResult {
                return make_poll_result(PollStatus::Frame, make_test_frame());
            });

            std::unique_ptr<CaptureSession> session;
            std::mutex m;
            std::condition_variable cv;
            bool in_callback = false;
            bool proceed_callback = false;
            bool callback_start_failed = false;

            CaptureCallbacks cb{};
            cb.on_frame = [&](const CapturedFrame&) {
                {
                    std::unique_lock lock(m);
                    in_callback = true;
                    cv.notify_all();
                    DCAPTURE_CHECK(cv.wait_for(lock, kWatchdogTimeout, [&] { return proceed_callback; }));
                }
                const auto res = session->start(CaptureConfig{});
                callback_start_failed = !res.has_value();
            };

            session = std::make_unique<CaptureSession>(std::move(cb), std::move(backend), std::move(waiter), clock);
            DCAPTURE_CHECK(session->start(CaptureConfig{}).has_value());

            {
                std::unique_lock lock(m);
                DCAPTURE_CHECK(cv.wait_for(lock, kWatchdogTimeout, [&] { return in_callback; }));
            }

            std::thread external_stopper([&] { session->stop(); });
            {
                std::scoped_lock lock(m);
                proceed_callback = true;
            }
            cv.notify_all();

            external_stopper.join();
            DCAPTURE_CHECK(callback_start_failed);
            DCAPTURE_CHECK(session->state() == CaptureState::Stopped);
        }

        // 8e: Regression P2-H1: Exception from backend->start() must release transition ownership cleanly.
        {
            auto clock = std::make_shared<FakeClock>();
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<ScriptedBackend>(
                [](int) -> PollResult { return make_poll_result(PollStatus::Ended); },
                [](int, const CaptureConfig&) -> std::expected<void, std::string> {
                    throw std::runtime_error("backend start boom");
                });

            CaptureSession session(CaptureCallbacks{}, std::move(backend), std::move(waiter), clock);
            const auto res = session.start(CaptureConfig{});
            DCAPTURE_CHECK(!res.has_value());
            DCAPTURE_CHECK(session.failed());
            // Must NOT deadlock on stop() or destructor!
            session.stop();
            DCAPTURE_CHECK(session.state() == CaptureState::Stopped);
        }

        // 8f: Regression P2-H2: Nested stop() inside synchronous backend->start() must cancel cleanly without deadlock.
        {
            auto clock = std::make_shared<FakeClock>();
            auto waiter = std::make_unique<FakeWaiter>(clock);
            std::unique_ptr<CaptureSession> session;
            auto backend = std::make_unique<ScriptedBackend>(
                [](int) -> PollResult { return make_poll_result(PollStatus::Frame, make_test_frame()); },
                [&](int, const CaptureConfig&) -> std::expected<void, std::string> {
                    if (session) {
                        // Recursive start() must also fail cleanly without deadlock.
                        DCAPTURE_CHECK(!session->start(CaptureConfig{}).has_value());
                        session->stop();
                    }
                    return {};
                });
            ScriptedBackend* backend_ptr = backend.get();

            session = std::make_unique<CaptureSession>(CaptureCallbacks{}, std::move(backend), std::move(waiter), clock);
            const auto res = session->start(CaptureConfig{});
            DCAPTURE_CHECK(!res.has_value());
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
            DCAPTURE_CHECK(session->state() == CaptureState::Stopped);
            session->stop();
        }

        // 8g: Regression P2-M2: Dynamic FPS increase (1fps -> 60fps) takes effect immediately on next poll.
        {
            auto clock = std::make_shared<FakeClock>(TimePoint{} + 10s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            std::atomic<int> delivered_count{0};
            auto backend = std::make_unique<ScriptedBackend>([&](int) -> PollResult {
                if (delivered_count.load(std::memory_order_acquire) >= 2)
                    return make_poll_result(PollStatus::Ended);
                return make_poll_result(PollStatus::Frame, make_test_frame(1280, 720, false));
            });

            std::unique_ptr<CaptureSession> session;
            EventSync sync;
            CaptureCallbacks cb = make_callbacks(sync);
            auto orig_on_frame = cb.on_frame;
            cb.on_frame = [&](const CapturedFrame& frame) {
                orig_on_frame(frame);
                delivered_count.fetch_add(1, std::memory_order_acq_rel);
                if (frame.sequence == 1 && session)
                    session->set_max_fps(60);
            };

            session = std::make_unique<CaptureSession>(std::move(cb), std::move(backend), std::move(waiter), clock);
            CaptureConfig cfg;
            cfg.max_fps = 1;
            DCAPTURE_CHECK(session->start(cfg).has_value());
            sync.wait_ended();
            session->stop();

            DCAPTURE_CHECK(sync.arrival_timestamps.size() == 2);
            const int64_t delta_us = sync.arrival_timestamps[1] - sync.arrival_timestamps[0];
            DCAPTURE_CHECK(delta_us >= 16'000 && delta_us < 100'000); // Took effect at ~16.67ms, NOT 1,000,000us!
        }

        // 8h: Regression P2-M3: Saturated clock at TimePoint::max() terminates cleanly without spinning.
        {
            auto clock = std::make_shared<FakeClock>(TimePoint::max());
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<ScriptedBackend>(
                [](int) -> PollResult { return make_poll_result(PollStatus::Frame, make_test_frame()); });
            ScriptedBackend* backend_ptr = backend.get();

            EventSync sync;
            CaptureSession session(make_callbacks(sync), std::move(backend), std::move(waiter), clock);
            DCAPTURE_CHECK(session.start(CaptureConfig{}).has_value());
            sync.wait_errored();
            DCAPTURE_CHECK(session.failed());
            DCAPTURE_CHECK(backend_ptr->poll_count() == 0);
            DCAPTURE_CHECK(backend_ptr->stop_count() == 1);
            session.stop();
        }

        // 8i: Regression P2-M1: Retained-wake native backend wakes immediately on pre-wait request_refresh().
        {
            class RetainedWakeBackend final : public CaptureBackend {
            public:
                explicit RetainedWakeBackend(std::shared_ptr<FakeClock> clock)
                    : clock_(std::move(clock)) {}

                [[nodiscard]] std::string_view name() const noexcept override { return "retained_wake"; }
                [[nodiscard]] bool is_gpu() const noexcept override { return false; }
                [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig&) override { return {}; }
                void stop() noexcept override {}

                [[nodiscard]] PollResult poll() override {
                    const int idx = polls_.fetch_add(1, std::memory_order_acq_rel);
                    if (idx >= 2)
                        return make_poll_result(PollStatus::Ended);
                    return make_poll_result(PollStatus::Frame, make_test_frame(640, 360, false));
                }

                bool wait_for_frame(TimePoint deadline) noexcept override {
                    std::unique_lock lock(mutex_);
                    if (gen_ != observed_) {
                        observed_ = gen_;
                        return true;
                    }
                    if (clock_->now() < deadline)
                        clock_->set(deadline);
                    return false;
                }

                void wake() noexcept override {
                    std::scoped_lock lock(mutex_);
                    ++gen_;
                }

            private:
                std::shared_ptr<FakeClock> clock_;
                std::atomic<int> polls_{0};
                std::mutex mutex_;
                uint64_t gen_ = 0;
                uint64_t observed_ = 0;
            };

            auto clock = std::make_shared<FakeClock>(TimePoint{} + 10s);
            auto waiter = std::make_unique<FakeWaiter>(clock);
            auto backend = std::make_unique<RetainedWakeBackend>(clock);

            std::unique_ptr<CaptureSession> session;
            EventSync sync;
            CaptureCallbacks cb = make_callbacks(sync);
            auto orig_on_frame = cb.on_frame;
            cb.on_frame = [&](const CapturedFrame& frame) {
                orig_on_frame(frame);
                if (frame.sequence == 1 && session)
                    session->request_refresh();
            };

            session = std::make_unique<CaptureSession>(std::move(cb), std::move(backend), std::move(waiter), clock);
            CaptureConfig cfg;
            cfg.max_fps = 1;
            DCAPTURE_CHECK(session->start(cfg).has_value());
            sync.wait_ended();
            session->stop();

            DCAPTURE_CHECK(sync.arrival_timestamps.size() == 2);
            DCAPTURE_CHECK(sync.arrival_timestamps[1] == sync.arrival_timestamps[0]); // Delivered at 0us, not 1s!
        }
    }

    void test_stop_interrupts_stream_start() {
        using Lifecycle = macos::detail::StreamLifecycle;
        for (int blocked_start : {0, 1}) {
            std::binary_semaphore entered{0};
            Lifecycle stream;
            stream.phase = Lifecycle::Phase::Starting;
            auto backend = std::make_unique<ScriptedBackend>(
                [](int) { return make_poll_result(PollStatus::DeviceLost); },
                [&](int index, const CaptureConfig&) -> std::expected<void, std::string> {
                    if (index != blocked_start)
                        return {};
                    entered.release();
                    auto result = stream.wait_for_start(1min); // Longer than the test timeout: cancellation must wake us.
                    DCAPTURE_CHECK(!result && result.error().find("cancelled") != std::string::npos);
                    return result;
                });
            backend->on_cancel = [&] { stream.cancel_start(); };
            CaptureSession session({}, std::move(backend), nullptr, nullptr);
            std::thread starter([&] {
                DCAPTURE_CHECK(session.start({}).has_value() == (blocked_start == 1));
            });
            DCAPTURE_CHECK(entered.try_acquire_for(kWatchdogTimeout));
            session.request_refresh();
            {
                std::scoped_lock lock(stream.mutex);
                DCAPTURE_CHECK(!stream.cancel_requested);
            }
            session.stop();
            starter.join();
            DCAPTURE_CHECK(session.state() == CaptureState::Stopped);
            DCAPTURE_CHECK(stream.finish_start(true)); // Late success must schedule cleanup.
        }

        Lifecycle timeout;
        timeout.phase = Lifecycle::Phase::Starting;
        DCAPTURE_CHECK(!timeout.wait_for_start(0ms));
        DCAPTURE_CHECK(timeout.finish_start(false));

        Lifecycle failure;
        DCAPTURE_CHECK(!failure.finish_start(false, "denied"));
        const auto result = failure.wait_for_start(0ms);
        DCAPTURE_CHECK(!result && result.error().find("denied") != std::string::npos);

        Lifecycle success;
        DCAPTURE_CHECK(!success.finish_start(true));
        DCAPTURE_CHECK(success.wait_for_start(0ms));
    }

    void test_stop_precedes_queued_start() {
        std::binary_semaphore first_started{0}, queued{0}, cancelled{0}, resume_stop{0}, second_started{0};
        std::atomic<bool> cancel_pending{false};
        auto backend = std::make_unique<ScriptedBackend>(
            [](int) { return make_poll_result(PollStatus::Ended); },
            [&](int index, const CaptureConfig&) -> std::expected<void, std::string> {
                if (index == 0) {
                    first_started.release();
                    DCAPTURE_CHECK(cancelled.try_acquire_for(kWatchdogTimeout));
                    return std::unexpected("picker cancelled");
                }
                second_started.release();
                if (cancel_pending.exchange(false))
                    return std::unexpected("stale cancellation");
                return {};
            },
            nullptr, false, [&] { cancel_pending.store(false); });
        backend->on_cancel = [&] {
            cancelled.release();
            // Hold stop() between cancelling the picker and claiming the transition.
            DCAPTURE_CHECK(resume_stop.try_acquire_for(kWatchdogTimeout));
            // The first start has failed. A late cancellation must not poison the queued retry.
            cancel_pending.store(true);
        };
        CaptureSession session({}, std::move(backend), nullptr, nullptr);
        std::thread first([&] { DCAPTURE_CHECK(!session.start({})); });
        DCAPTURE_CHECK(first_started.try_acquire_for(kWatchdogTimeout));
        std::thread second([&] {
            queued.release();
            DCAPTURE_CHECK(session.start({}));
        });
        DCAPTURE_CHECK(queued.try_acquire_for(kWatchdogTimeout));
        std::thread stopper([&] { session.stop(); });
        first.join();
        DCAPTURE_CHECK(!second_started.try_acquire_for(100ms));
        resume_stop.release();
        stopper.join();
        DCAPTURE_CHECK(second_started.try_acquire_for(kWatchdogTimeout));
        second.join();
        session.stop();
    }

    // 9. Concurrent stop() / control / metrics stress test (TSan validation).
    void test_session_concurrent_stop_stress() {
        for (int cycle = 0; cycle < 15; ++cycle) {
            auto clock = make_steady_clock();
            auto waiter = make_default_waiter();
            auto backend = std::make_unique<ScriptedBackend>(
                [](int idx) -> PollResult {
                    if ((idx % 3) == 0)
                        return make_poll_result(PollStatus::Frame, make_test_frame(640, 360, false));
                    return make_poll_result(PollStatus::NoFrame);
                },
                nullptr,
                nullptr,
                false);

            std::atomic<uint64_t> delivered{0};
            CaptureCallbacks cb{};
            cb.on_frame = [&](const CapturedFrame&) { delivered.fetch_add(1, std::memory_order_relaxed); };

            CaptureSession session(std::move(cb), std::move(backend), std::move(waiter), clock);
            CaptureConfig cfg;
            cfg.max_fps = 240;
            DCAPTURE_CHECK(session.start(cfg).has_value());

            std::atomic<bool> stop_hammer{false};
            std::thread controller([&] {
                int step = 0;
                while (!stop_hammer.load(std::memory_order_acquire)) {
                    session.set_demand(DemandState{
                        .encode = (step % 2) == 0,
                        .local_preview = (step % 3) == 0,
                        .remote_preview = false,
                    });
                    session.set_max_fps((step % 2) == 0 ? 120 : 240);
                    session.request_refresh();
                    (void) session.state();
                    (void) session.paused();
                    (void) session.failed();
                    (void) session.metrics();
                    (void) session.restore_token();
                    ++step;
                }
            });

            const auto wait_delivered = [&] {
                const auto deadline = std::chrono::steady_clock::now() + kWatchdogTimeout;
                while (delivered.load(std::memory_order_relaxed) == 0 &&
                       std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::yield();
                }
            };

            std::thread stopper_a([&] {
                wait_delivered();
                session.stop();
            });
            std::thread stopper_b([&] {
                wait_delivered();
                session.stop();
            });

            stopper_a.join();
            stopper_b.join();
            stop_hammer.store(true, std::memory_order_release);
            controller.join();
            session.stop();
            DCAPTURE_CHECK(session.state() == CaptureState::Stopped);
        }
    }

} // namespace

int main() {
    test_session_240hz_to_60fps_no_drift();
    test_session_no_frame_does_not_starve_late_fresh_frames();
    test_session_rate_limited_frame_does_not_replace_held_frame();
    test_session_demand_gate_off_to_on_and_refresh();
    test_session_hold_stall_pause_secure_desktop_and_no_spin();
    test_session_idle_heartbeat_pacing_and_early_release_safety();
    test_session_device_lost_ordering_and_terminal_states();
    test_session_reentrancy_and_lifecycle_safety();
    test_stop_interrupts_stream_start();
    test_stop_precedes_queued_start();
    test_session_concurrent_stop_stress();
    std::cout << "test_capture_loop: ALL PASSED\n";
    return 0;
}
