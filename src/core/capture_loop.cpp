#include "dcapture/backend.hpp"
#include "dcapture/session.hpp"

#include "core/time_math.hpp"

#if defined(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
#if defined(_WIN32)
#include "dcapture/platform/windows.hpp"
#elif defined(__APPLE__)
#include "dcapture/platform/macos.hpp"
#elif defined(__linux__) && !defined(__ANDROID__)
#include "dcapture/platform/linux.hpp"
#endif
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace dcapture {
    namespace {

        class SteadyClock final : public CaptureClock {
        public:
            [[nodiscard]] TimePoint now() const noexcept override { return Clock::now(); }

            [[nodiscard]] int64_t now_us() const noexcept override {
                return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
            }
        };

        class DefaultWaiter final : public CaptureWaiter {
        public:
            bool wait_until(TimePoint deadline) noexcept override {
                std::unique_lock lock(mutex_);
                if (generation_ != observed_) {
                    observed_ = generation_;
                    return true;
                }
                const bool woken = cv_.wait_until(lock, deadline, [this] { return generation_ != observed_; });
                if (woken)
                    observed_ = generation_;
                return woken;
            }

            void wake() noexcept override {
                {
                    std::scoped_lock lock(mutex_);
                    ++generation_;
                }
                cv_.notify_all();
            }

        private:
            std::mutex mutex_;
            std::condition_variable cv_;
            uint64_t generation_ = 0;
            uint64_t observed_ = 0;
        };

        [[nodiscard]] std::shared_ptr<CaptureWaiter> make_platform_waiter() {
#if defined(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
#if defined(_WIN32)
            if (auto waiter = dcapture::windows::create_high_res_waiter())
                return std::shared_ptr<CaptureWaiter>(std::move(waiter));
#elif defined(__APPLE__)
            if (auto waiter = dcapture::macos::create_runloop_waiter())
                return std::shared_ptr<CaptureWaiter>(std::move(waiter));
#endif
#endif
            return std::shared_ptr<CaptureWaiter>(make_default_waiter());
        }

        void safe_record_duration(DurationStats& stats, Duration sample) noexcept {
            if (sample < Duration::zero())
                return;
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(sample).count();
            if (us < 0)
                return;
            if (stats.sum_us > std::numeric_limits<int64_t>::max() - us)
                return;
            stats.record(sample);
        }

        void safe_record_age_us(DurationStats& stats, int64_t arrival_us, int64_t capture_us) noexcept {
            if (capture_us <= 0 || arrival_us < capture_us)
                return;
            using U64 = uint64_t;
            const U64 diff_u = static_cast<U64>(arrival_us) - static_cast<U64>(capture_us);
            constexpr int64_t kMaxDurationUs =
                std::chrono::duration_cast<std::chrono::microseconds>(Duration::max()).count();
            if (diff_u > static_cast<U64>(kMaxDurationUs))
                return;
            const int64_t diff_us = static_cast<int64_t>(diff_u);
            if (stats.sum_us > std::numeric_limits<int64_t>::max() - diff_us)
                return;
            stats.record(std::chrono::duration_cast<Duration>(std::chrono::microseconds{diff_us}));
        }

        void invoke_error_noexcept(const CaptureCallbacks& callbacks, std::string message) noexcept {
            if (!callbacks.on_error)
                return;
            try {
                callbacks.on_error(std::move(message));
            } catch (...) {
                // Prevent exceptions from user error callback from terminating the worker thread.
            }
        }

        [[nodiscard]] bool can_hold_for_repeat(const CapturedFrame& frame) noexcept {
            // Never retain frames with an early-release GPU hook; recycling can overwrite the backing surface
            // or re-expose an expired acquire fence / duplicate release callback.
            return !static_cast<bool>(frame.on_gpu_consumed);
        }

        struct SharedState {
            // Synchronization contract:
            // - state_mutex_ protects only small in-memory state; it is NEVER held over
            //   backend operations, user callbacks, or std::thread::join().
            // - External start()/stop() serialize via `transitioning_` + `transition_cv_`
            //   instead of holding a mutex across join()/backend calls.
            // - The capture worker holds a shared_ptr<SharedState> so destroying CaptureSession
            //   from inside a worker callback is safe (worker detaches and runs cleanup to completion).
            mutable std::mutex state_mutex_;
            std::condition_variable transition_cv_;
            bool transitioning_ = false;
            size_t pending_stops_ = 0;
            std::thread::id transition_owner_{};

            CaptureCallbacks callbacks_;
            bool injected_backend_ = false;
            std::shared_ptr<CaptureBackend> backend_;
            std::shared_ptr<CaptureWaiter> waiter_;
            std::shared_ptr<CaptureClock> clock_;

            std::thread worker_;
            std::thread::id worker_thread_id_{};
            bool worker_running_ = false;
            std::shared_ptr<CaptureBackend> starting_backend_;
            bool reset_cancelled_start_ = false;

            CaptureConfig config_{};
            CaptureState state_ = CaptureState::Stopped;
            bool stop_requested_ = false;

            DemandState desired_demand_{};
            int desired_max_fps_ = kDefaultCaptureFps;
            bool refresh_requested_ = false;
            uint64_t control_revision_ = 0;

            CaptureMetrics metrics_{};
            std::string restore_token_;

            SharedState(CaptureCallbacks callbacks,
                        std::unique_ptr<CaptureBackend> backend,
                        std::unique_ptr<CaptureWaiter> waiter,
                        std::shared_ptr<CaptureClock> clock,
                        bool injected)
                : callbacks_(std::move(callbacks))
                , injected_backend_(injected)
                , backend_(std::move(backend))
                , waiter_(waiter ? std::shared_ptr<CaptureWaiter>(std::move(waiter)) : make_platform_waiter())
                , clock_(clock ? std::move(clock) : make_steady_clock()) {}

            ~SharedState() {
                if (worker_.joinable()) {
                    if (worker_.get_id() == std::this_thread::get_id())
                        worker_.detach();
                    else
                        worker_.join();
                }
            }

            [[nodiscard]] bool is_on_worker_thread_locked() const noexcept {
                return worker_running_ && (worker_thread_id_ == std::this_thread::get_id());
            }

            [[nodiscard]] bool is_cancelled() const noexcept {
                std::scoped_lock lock(state_mutex_);
                return stop_requested_;
            }

            std::expected<void, std::string> start_backend(const std::shared_ptr<CaptureBackend>& backend,
                                                           const CaptureConfig& config) {
                {
                    std::scoped_lock lock(state_mutex_);
                    if (stop_requested_)
                        return std::unexpected("capture start cancelled by stop()");
                    starting_backend_ = backend;
                }
                struct ClearStarting {
                    SharedState& state;
                    ~ClearStarting() {
                        std::scoped_lock lock(state.state_mutex_);
                        state.starting_backend_.reset();
                    }
                } cleanup{*this};
                return backend->start(config);
            }

            void stop_backend(CaptureBackend& backend) noexcept {
                {
                    std::scoped_lock lock(state_mutex_);
                    reset_cancelled_start_ = false;
                }
                try {
                    backend.stop();
                } catch (...) {
                    // Ignore backend stop exceptions during teardown.
                }
            }

            void wake_worker() noexcept {
                std::shared_ptr<CaptureBackend> backend;
                std::shared_ptr<CaptureWaiter> waiter;
                {
                    std::scoped_lock lock(state_mutex_);
                    backend = backend_;
                    waiter = waiter_;
                }
                if (backend)
                    backend->wake();
                if (waiter)
                    waiter->wake();
            }

            void run_loop(std::shared_ptr<SharedState> self,
                          std::shared_ptr<CaptureBackend> backend,
                          std::shared_ptr<CaptureWaiter> waiter,
                          std::shared_ptr<CaptureClock> clock,
                          CaptureConfig config,
                          std::string initial_token) noexcept {
                (void) self;
                {
                    std::scoped_lock lock(state_mutex_);
                    worker_thread_id_ = std::this_thread::get_id();
                }

                // Track whether backend->stop() must still be invoked on worker exit.
                bool backend_active = true;
                bool terminal_failed = false;
                bool emit_ended = false;
                std::string terminal_error;

                const auto stop_backend_once = [&]() noexcept {
                    if (!backend_active)
                        return;
                    backend_active = false;
                    stop_backend(*backend);
                };

                try {
                    // Deliver initial restore token sequentially on the worker before any poll/device-loss token.
                    if (!initial_token.empty() && !is_cancelled() && callbacks_.on_restore_token)
                        callbacks_.on_restore_token(std::move(initial_token));

                    if (!is_cancelled()) {
                        const TimePoint start_time = clock->now();
                        CapturePacer publish_pacer(config.max_fps);
                        CapturePacer poll_pacer(config.max_fps);
                        publish_pacer.reset(start_time);
                        poll_pacer.reset(start_time);

                        DemandGate demand_gate(config.initial_demand);
                        CaptureHold hold(start_time, config.stall_after, config.retry_every);
                        CaptureHeartbeat heartbeat(config.idle_repeat_every);

                        bool last_backend_demand = demand_gate.should_process_frame();
                        backend->set_active_demand(last_backend_demand);

                        std::optional<CapturedFrame> held_frame;
                        std::optional<TimePoint> last_delivered_at;
                        TimePoint last_observed_time = start_time;
                        uint64_t next_sequence = 1;
                        uint64_t seen_control_revision = 0;
                        bool reported_paused = false;
                        bool last_publish_was_repeat = false;

                        const auto sync_backend_demand = [&]() {
                            const bool effective_demand = demand_gate.should_process_frame();
                            if (effective_demand != last_backend_demand) {
                                last_backend_demand = effective_demand;
                                backend->set_active_demand(effective_demand);
                            }
                        };

                        const auto sync_controls = [&](bool* got_refresh = nullptr) -> bool {
                            bool stop = false;
                            DemandState next_demand{};
                            int next_fps = config.max_fps;
                            bool refresh = false;
                            {
                                std::scoped_lock lock(state_mutex_);
                                stop = stop_requested_;
                                next_demand = desired_demand_;
                                next_fps = desired_max_fps_;
                                refresh = refresh_requested_;
                                refresh_requested_ = false;
                                seen_control_revision = control_revision_;
                            }
                            if (got_refresh)
                                *got_refresh = refresh;
                            if (stop)
                                return false;

                            publish_pacer.set_max_fps(next_fps);
                            poll_pacer.set_max_fps(next_fps);
                            demand_gate.set_demand(next_demand);
                            if (refresh)
                                demand_gate.request_refresh();
                            sync_backend_demand();
                            return true;
                        };

                        const auto update_paused = [&](bool now_paused) {
                            if (now_paused == reported_paused)
                                return;
                            reported_paused = now_paused;
                            {
                                std::scoped_lock lock(state_mutex_);
                                if (state_ == CaptureState::Running || state_ == CaptureState::Paused)
                                    state_ = now_paused ? CaptureState::Paused : CaptureState::Running;
                                if (now_paused)
                                    ++metrics_.pause_transitions;
                            }
                            if (callbacks_.on_paused)
                                callbacks_.on_paused(now_paused);
                        };

                        const auto deliver_frame = [&](CapturedFrame& frame, bool repeated, TimePoint now) {
                            if (is_cancelled())
                                return;
                            const int64_t now_us = clock->now_us();
                            frame.sequence = next_sequence++;
                            frame.timing.repeated = repeated;
                            if (repeated) {
                                frame.timing.arrival_ts_us = now_us;
                                frame.timing.capture_ts_us = now_us;
                            } else if (frame.timing.arrival_ts_us == 0) {
                                frame.timing.arrival_ts_us = now_us;
                            }

                            {
                                std::scoped_lock lock(state_mutex_);
                                if (repeated)
                                    ++metrics_.frames_repeated;
                                else
                                    ++metrics_.frames_fresh;

                                if (last_delivered_at.has_value() && now >= *last_delivered_at)
                                    safe_record_duration(metrics_.frame_interval,
                                                         detail::saturating_elapsed(now, *last_delivered_at));
                                last_delivered_at = now;

                                if (!repeated)
                                    safe_record_age_us(
                                        metrics_.frame_age, frame.timing.arrival_ts_us, frame.timing.capture_ts_us);

                                const FrameSize dims = frame.dimensions();
                                if (!dims.empty()) {
                                    metrics_.source_width = dims.width;
                                    metrics_.source_height = dims.height;
                                }
                                metrics_.gpu_active = frame.is_gpu();
                            }

                            if (held_frame.has_value())
                                heartbeat.on_frame(now);
                            else
                                heartbeat.reset();
                            last_publish_was_repeat = repeated;
                            if (callbacks_.on_frame)
                                callbacks_.on_frame(frame);
                        };

                        const auto maybe_repeat_paused = [&](TimePoint now) {
                            if (is_cancelled())
                                return;
                            if (!held_frame.has_value()) {
                                (void) hold.should_repeat(now);
                                return;
                            }
                            const bool refresh = demand_gate.consume_refresh();
                            sync_backend_demand();
                            const bool turn = hold.should_repeat(now);
                            if (refresh || turn)
                                deliver_frame(*held_frame, true, now);
                        };

                        bool running = true;
                        while (running) {
                            if (!sync_controls())
                                break;

                            const TimePoint loop_now = clock->now();
                            if (loop_now == TimePoint::max()) {
                                terminal_failed = true;
                                terminal_error = "capture clock exhausted at TimePoint::max()";
                                break;
                            }
                            if (loop_now < last_observed_time) {
                                // Backward clock discontinuity: re-anchor heartbeat and pacers together.
                                heartbeat.reset();
                                publish_pacer.reset(loop_now);
                                poll_pacer.reset(loop_now);
                            }
                            last_observed_time = loop_now;

                            if (!demand_gate.should_process_frame()) {
                                {
                                    std::scoped_lock lock(state_mutex_);
                                    ++metrics_.frames_gated_idle;
                                }
                                poll_pacer.on_tick(loop_now);
                                const TimePoint deadline = poll_pacer.next_deadline();
                                bool skip_wait = false;
                                {
                                    std::scoped_lock lock(state_mutex_);
                                    skip_wait = stop_requested_ || (control_revision_ != seen_control_revision);
                                }
                                if (!skip_wait && (clock->now() < deadline || clock->now() == TimePoint::max()))
                                    (void) waiter->wait_until(deadline);
                                continue;
                            }

                            if (backend->is_target_hidden()) {
                                hold.on_hidden();
                                update_paused(true);
                                if (is_cancelled())
                                    break;
                            }

                            if (hold.should_probe(loop_now)) {
                                const TimePoint poll_start = clock->now();
                                PollResult result = backend->poll();
                                const TimePoint poll_end = clock->now();

                                if (is_cancelled())
                                    break;

                                {
                                    std::scoped_lock lock(state_mutex_);
                                    if (poll_end >= poll_start)
                                        safe_record_duration(metrics_.poll_latency,
                                                             detail::saturating_elapsed(poll_end, poll_start));
                                    if (result.fell_back_to_cpu)
                                        ++metrics_.fallbacks_to_cpu;
                                }

                                switch (result.status) {
                                    case PollStatus::Frame: {
                                        if (!result.frame.has_value()) {
                                            hold.on_unavailable(poll_end);
                                            update_paused(hold.paused());
                                            poll_pacer.on_tick(poll_end);
                                            break;
                                        }
                                        hold.on_live(poll_end);
                                        update_paused(false);
                                        if (is_cancelled())
                                            break;

                                        const bool refresh = demand_gate.consume_refresh();
                                        sync_backend_demand();

                                        bool accepted = false;
                                        if (refresh || last_publish_was_repeat) {
                                            // Fresh frames always take priority over a preceding synthetic idle repeat,
                                            // preventing heartbeat repeats from starving slightly-late fresh arrivals.
                                            publish_pacer.reset(poll_end);
                                            (void) publish_pacer.allow_push_frame(poll_end);
                                            accepted = true;
                                        } else if (publish_pacer.allow_push_frame(poll_end)) {
                                            accepted = true;
                                        }

                                        if (accepted) {
                                            if (can_hold_for_repeat(*result.frame)) {
                                                held_frame = *result.frame;
                                            } else {
                                                held_frame.reset();
                                                heartbeat.reset();
                                            }
                                            poll_pacer.on_tick(poll_end);
                                            deliver_frame(*result.frame, false, poll_end);
                                        } else {
                                            backend->on_frame_rate_limited();
                                            std::scoped_lock lock(state_mutex_);
                                            ++metrics_.frames_rate_limited;
                                        }
                                        break;
                                    }

                                    case PollStatus::NoFrame: {
                                        hold.on_unavailable(poll_end);
                                        update_paused(hold.paused());
                                        if (is_cancelled())
                                            break;

                                        if (hold.paused()) {
                                            maybe_repeat_paused(poll_end);
                                        } else if (held_frame.has_value()) {
                                            const bool refresh = demand_gate.consume_refresh();
                                            if (refresh) {
                                                sync_backend_demand();
                                                publish_pacer.reset(poll_end);
                                                (void) publish_pacer.allow_push_frame(poll_end);
                                                deliver_frame(*held_frame, true, poll_end);
                                            } else if (heartbeat.should_repeat(poll_end, poll_pacer.interval(), false) &&
                                                       publish_pacer.allow_push_frame(poll_end)) {
                                                deliver_frame(*held_frame, true, poll_end);
                                            }
                                        }
                                        poll_pacer.on_tick(poll_end);
                                        break;
                                    }

                                    case PollStatus::Paused: {
                                        hold.on_hidden();
                                        update_paused(true);
                                        if (is_cancelled())
                                            break;
                                        maybe_repeat_paused(poll_end);
                                        poll_pacer.on_tick(poll_end);
                                        break;
                                    }

                                    case PollStatus::SecureDesktop: {
                                        hold.on_secure_desktop();
                                        update_paused(true);
                                        if (is_cancelled())
                                            break;
                                        maybe_repeat_paused(poll_end);
                                        poll_pacer.on_tick(poll_end);
                                        break;
                                    }

                                    case PollStatus::DeviceLost: {
                                        // Invalidate held GPU surfaces belonging to the lost device.
                                        held_frame.reset();
                                        heartbeat.reset();
                                        last_publish_was_repeat = false;
                                        hold.on_hidden();
                                        update_paused(true);
                                        if (is_cancelled())
                                            break;

                                        stop_backend_once();
                                        if (is_cancelled())
                                            break;

                                        {
                                            std::scoped_lock lock(state_mutex_);
                                            ++metrics_.backend_restarts;
                                        }
                                        auto restarted = start_backend(backend, config);
                                        if (!restarted.has_value()) {
                                            terminal_failed = true;
                                            terminal_error = restarted.error().empty()
                                                                 ? std::string("capture backend restart failed")
                                                                 : std::move(restarted.error());
                                            running = false;
                                            break;
                                        }

                                        backend_active = true;

                                        if (is_cancelled())
                                            break;

                                        last_backend_demand = demand_gate.should_process_frame();
                                        backend->set_active_demand(last_backend_demand);

                                        std::string new_token = backend->restore_token();
                                        if (!new_token.empty()) {
                                            bool token_changed = false;
                                            {
                                                std::scoped_lock lock(state_mutex_);
                                                if (restore_token_ != new_token) {
                                                    restore_token_ = new_token;
                                                    token_changed = true;
                                                }
                                            }
                                            if (token_changed && !is_cancelled() && callbacks_.on_restore_token)
                                                callbacks_.on_restore_token(std::move(new_token));
                                        }

                                        log_message(LogLevel::Info, "dcapture: backend restarted after device loss");
                                        const TimePoint after_restart = clock->now();
                                        poll_pacer.reset(after_restart);
                                        publish_pacer.reset(after_restart);
                                        break;
                                    }

                                    case PollStatus::Ended: {
                                        emit_ended = true;
                                        running = false;
                                        break;
                                    }

                                    case PollStatus::Failed: {
                                        terminal_failed = true;
                                        terminal_error = result.message.empty() ? std::string("capture backend failed")
                                                                                : std::move(result.message);
                                        running = false;
                                        break;
                                    }
                                }
                            } else {
                                maybe_repeat_paused(loop_now);
                                poll_pacer.on_tick(loop_now);
                            }

                            if (!running || is_cancelled())
                                break;

                            // Apply any control changes (such as set_max_fps inside on_frame) BEFORE
                            // computing the wait deadline so dynamic FPS changes adjust the immediate wait
                            // without issuing a spurious premature poll at the old timestamp.
                            bool controls_changed = false;
                            {
                                std::scoped_lock lock(state_mutex_);
                                controls_changed = stop_requested_ || (control_revision_ != seen_control_revision);
                            }
                            if (controls_changed) {
                                const bool was_processing = demand_gate.should_process_frame();
                                bool got_refresh = false;
                                if (!sync_controls(&got_refresh))
                                    break;
                                if (got_refresh || (demand_gate.should_process_frame() && !was_processing))
                                    continue;
                            }

                            const TimePoint after_now = clock->now();
                            TimePoint deadline = poll_pacer.next_deadline();
                            if (hold.paused()) {
                                const auto hold_dl = hold.next_deadline(after_now, true);
                                if (hold_dl.has_value() && *hold_dl > after_now)
                                    deadline = *hold_dl;
                                else
                                    deadline = detail::saturating_add(after_now, config.retry_every);

                                // While probing is suppressed during a hold, always use the interruptible
                                // generic waiter so a persistently signaled native frame event cannot busy-spin.
                                if (clock->now() < deadline || clock->now() == TimePoint::max())
                                    (void) waiter->wait_until(deadline);
                            } else {
                                if (deadline <= after_now) {
                                    poll_pacer.on_tick(after_now);
                                    deadline = poll_pacer.next_deadline();
                                }
                                if (held_frame.has_value()) {
                                    if (const auto hb_dl = heartbeat.next_deadline(); hb_dl.has_value()) {
                                        const TimePoint earliest_hb = std::max(*hb_dl, publish_pacer.next_deadline());
                                        deadline = std::min(deadline, std::max(after_now, earliest_hb));
                                    }
                                }

                                // Final check right before entering native wait to minimize wake window.
                                // Native backends overriding wait_for_frame() are expected to retain pre-wait wake() signals.
                                bool skip_wait = false;
                                {
                                    std::scoped_lock lock(state_mutex_);
                                    skip_wait = stop_requested_ || (control_revision_ != seen_control_revision);
                                }
                                const TimePoint wait_now = clock->now();
                                if (!skip_wait && (wait_now < deadline || wait_now == TimePoint::max())) {
                                    if (wait_now == TimePoint::max()) {
                                        (void) waiter->wait_until(deadline);
                                    } else if (!backend->wait_for_frame(deadline) && !is_cancelled() &&
                                               clock->now() < deadline) {
                                        (void) waiter->wait_until(deadline);
                                    }
                                }
                            }
                        }
                    }
                } catch (const std::exception& ex) {
                    terminal_failed = true;
                    terminal_error =
                        ex.what() && ex.what()[0] != '\0' ? std::string(ex.what()) : std::string("capture worker exception");
                } catch (...) {
                    terminal_failed = true;
                    terminal_error = "unknown capture worker exception";
                }

                // Centralized, guaranteed exactly-once backend shutdown and terminal state publication.
                stop_backend_once();

                const bool cancelled = is_cancelled();
                {
                    std::scoped_lock lock(state_mutex_);
                    if (!injected_backend_)
                        backend_.reset();
                    if (terminal_failed && !cancelled)
                        state_ = CaptureState::Failed;
                    else
                        state_ = CaptureState::Stopped;
                }

                if (!cancelled) {
                    if (terminal_failed) {
                        invoke_error_noexcept(callbacks_, std::move(terminal_error));
                    } else if (emit_ended && callbacks_.on_ended) {
                        try {
                            callbacks_.on_ended();
                        } catch (...) {
                            // Never let exceptions from on_ended terminate the worker thread.
                        }
                    }
                }

                {
                    std::scoped_lock lock(state_mutex_);
                    worker_running_ = false;
                    worker_thread_id_ = std::thread::id{};
                }
            }
        };

    } // namespace

    std::shared_ptr<CaptureClock> make_steady_clock() { return std::make_shared<SteadyClock>(); }

    std::unique_ptr<CaptureWaiter> make_default_waiter() { return std::make_unique<DefaultWaiter>(); }

    std::expected<std::unique_ptr<CaptureBackend>, std::string> create_platform_backend(const CaptureConfig& config) {
#if defined(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
#if defined(_WIN32)
        return dcapture::windows::create_backend(config);
#elif defined(__APPLE__)
        return dcapture::macos::create_backend(config);
#elif defined(__ANDROID__)
        (void) config;
        return std::unexpected(std::string("desktop capture is not supported on Android"));
#elif defined(__linux__)
        return dcapture::linux_platform::create_backend(config);
#else
        (void) config;
        return std::unexpected(std::string("desktop capture is not supported on this platform"));
#endif
#else
        (void) config;
        return std::unexpected(std::string("platform capture backends are disabled in this build"));
#endif
    }

    bool portal_available() noexcept {
#if defined(DCAPTURE_ENABLE_PLATFORM_BACKENDS) && defined(__linux__) && !defined(__ANDROID__)
        return dcapture::linux_platform::portal_available();
#else
        return false;
#endif
    }

    std::vector<SourceInfo> enumerate_sources(SourceKind kind) {
#if defined(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
#if defined(_WIN32)
        return dcapture::windows::enumerate_sources(kind);
#elif defined(__APPLE__)
        return dcapture::macos::enumerate_sources(kind);
#elif defined(__linux__) && !defined(__ANDROID__)
        return dcapture::linux_platform::enumerate_sources(kind);
#else
        (void) kind;
        return {};
#endif
#else
        (void) kind;
        return {};
#endif
    }

    std::optional<uint32_t> window_process(int64_t window_id) {
#if defined(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
#if defined(_WIN32)
        return dcapture::windows::window_process(window_id);
#elif defined(__APPLE__)
        return dcapture::macos::window_process(window_id);
#elif defined(__linux__) && !defined(__ANDROID__)
        return dcapture::linux_platform::window_process(window_id);
#else
        (void) window_id;
        return std::nullopt;
#endif
#else
        (void) window_id;
        return std::nullopt;
#endif
    }

    std::expected<DesktopThumbnail, std::string>
    capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size) {
#if defined(DCAPTURE_ENABLE_PLATFORM_BACKENDS)
#if defined(_WIN32)
        return dcapture::windows::capture_thumbnail(kind, source_id, max_size);
#elif defined(__APPLE__)
        return dcapture::macos::capture_thumbnail(kind, source_id, max_size);
#elif defined(__ANDROID__)
        (void) kind;
        (void) source_id;
        (void) max_size;
        return std::unexpected(std::string("desktop thumbnail capture is not supported on Android"));
#elif defined(__linux__)
        return dcapture::linux_platform::capture_thumbnail(kind, source_id, max_size);
#else
        (void) kind;
        (void) source_id;
        (void) max_size;
        return std::unexpected(std::string("desktop thumbnail capture is not supported on this platform"));
#endif
#else
        (void) kind;
        (void) source_id;
        (void) max_size;
        return std::unexpected(std::string("platform capture backends are disabled in this build"));
#endif
    }

    // -------------------------------------------------------------------------
    // CaptureSession::Impl
    // -------------------------------------------------------------------------

    struct CaptureSession::Impl {
        std::shared_ptr<SharedState> shared;

        Impl(CaptureCallbacks callbacks,
             std::unique_ptr<CaptureBackend> backend,
             std::unique_ptr<CaptureWaiter> waiter,
             std::shared_ptr<CaptureClock> clock,
             bool injected)
            : shared(std::make_shared<SharedState>(
                  std::move(callbacks), std::move(backend), std::move(waiter), std::move(clock), injected)) {}
    };

    // -------------------------------------------------------------------------
    // CaptureSession public API
    // -------------------------------------------------------------------------

    CaptureSession::CaptureSession(CaptureCallbacks callbacks)
        : impl_(std::make_unique<Impl>(std::move(callbacks), nullptr, nullptr, nullptr, false)) {}

    CaptureSession::CaptureSession(CaptureCallbacks callbacks,
                                   std::unique_ptr<CaptureBackend> backend,
                                   std::unique_ptr<CaptureWaiter> waiter,
                                   std::shared_ptr<CaptureClock> clock)
        : impl_(std::make_unique<Impl>(std::move(callbacks),
                                       std::move(backend),
                                       std::move(waiter),
                                       std::move(clock),
                                       true)) {}

    CaptureSession::~CaptureSession() {
        auto shared = impl_->shared;
        bool on_worker = false;
        std::thread detached_worker;
        {
            std::scoped_lock lock(shared->state_mutex_);
            on_worker = shared->is_on_worker_thread_locked();
            if (on_worker) {
                shared->stop_requested_ = true;
                ++shared->control_revision_;
                detached_worker = std::move(shared->worker_);
            }
        }
        if (on_worker) {
            // Safe self-destruction from inside a worker callback:
            // worker holds its own shared_ptr<SharedState>, so detaching avoids
            // std::terminate and guarantees clean teardown without UAF.
            if (detached_worker.joinable())
                detached_worker.detach();
            shared->wake_worker();
            return;
        }
        stop();
    }

    std::expected<void, std::string> CaptureSession::start(const CaptureConfig& config) {
        auto shared = impl_->shared;

        struct TransitionGuard {
            std::shared_ptr<SharedState> state;
            bool active = false;

            ~TransitionGuard() {
                if (!active)
                    return;
                {
                    std::scoped_lock lock(state->state_mutex_);
                    state->transitioning_ = false;
                    state->transition_owner_ = std::thread::id{};
                }
                state->transition_cv_.notify_all();
            }
        };

        std::thread stale_worker;
        std::shared_ptr<CaptureBackend> injected_backend;
        bool is_injected = false;
        bool reset_cancelled_start = false;
        TransitionGuard transition{shared, false};
        {
            std::unique_lock lock(shared->state_mutex_);
            if (shared->is_on_worker_thread_locked())
                return std::unexpected(std::string("cannot call CaptureSession::start() from capture callback thread"));
            if (shared->transitioning_ && shared->transition_owner_ == std::this_thread::get_id())
                return std::unexpected(std::string("recursive CaptureSession::start() is not allowed"));

            shared->transition_cv_.wait(lock, [&] { return !shared->transitioning_ && shared->pending_stops_ == 0; });
            if (shared->worker_running_)
                return std::unexpected(std::string("capture session is already running"));

            shared->transitioning_ = true;
            shared->transition_owner_ = std::this_thread::get_id();
            shared->stop_requested_ = false;
            transition.active = true;
            stale_worker = std::move(shared->worker_);
            is_injected = shared->injected_backend_;
            injected_backend = shared->backend_;
            reset_cancelled_start = shared->reset_cancelled_start_;
        }

        if (stale_worker.joinable())
            stale_worker.join();

        std::shared_ptr<CaptureBackend> backend;
        bool backend_needs_rollback = false;
        const auto rollback_backend = [&]() noexcept {
            if (!backend_needs_rollback || !backend)
                return;
            backend_needs_rollback = false;
            shared->stop_backend(*backend);
            std::scoped_lock lock(shared->state_mutex_);
            shared->worker_running_ = false;
            if (!shared->injected_backend_)
                shared->backend_.reset();
        };

        try {
            if (is_injected) {
                backend = std::move(injected_backend);
                if (!backend)
                    return std::unexpected(std::string("injected capture backend is null"));
                // Reset before publishing the new attempt so its own cancellation cannot be lost.
                if (reset_cancelled_start)
                    shared->stop_backend(*backend);
            } else {
                auto created = create_platform_backend(config);
                if (!created.has_value())
                    return std::unexpected(std::move(created.error()));
                backend = std::shared_ptr<CaptureBackend>(std::move(*created));
            }

            CaptureConfig normalized = config;
            normalized.max_fps = clamp_fps(config.max_fps);
            if (normalized.retry_every <= Duration::zero())
                normalized.retry_every = kDefaultRetryEvery;
            if (normalized.stall_after < Duration::zero())
                normalized.stall_after = Duration::zero();
            if (normalized.idle_repeat_every <= Duration::zero())
                normalized.idle_repeat_every = kDefaultIdleRepeatEvery;

            // Run backend startup and property queries outside all locks.
            auto started = shared->start_backend(backend, normalized);
            if (!started.has_value()) {
                std::scoped_lock lock(shared->state_mutex_);
                shared->state_ = shared->stop_requested_ ? CaptureState::Stopped : CaptureState::Failed;
                return std::unexpected(std::move(started.error()));
            }
            backend_needs_rollback = true;

            // Honor cancellation if a nested or concurrent stop() ran during backend->start().
            if (shared->is_cancelled()) {
                rollback_backend();
                std::scoped_lock lock(shared->state_mutex_);
                shared->state_ = CaptureState::Stopped;
                return std::unexpected(std::string("capture start cancelled by stop()"));
            }

            const bool backend_is_gpu = backend->is_gpu();
            std::string token = backend->restore_token();
            std::shared_ptr<CaptureWaiter> waiter;
            std::shared_ptr<CaptureClock> clock;
            {
                std::scoped_lock lock(shared->state_mutex_);
                if (shared->stop_requested_) {
                    // Cancelled concurrently while querying properties.
                    shared->state_ = CaptureState::Stopped;
                } else {
                    shared->backend_ = backend;
                    shared->config_ = normalized;
                    shared->state_ = CaptureState::Running;
                    shared->desired_demand_ = normalized.initial_demand;
                    shared->desired_max_fps_ = normalized.max_fps;
                    shared->refresh_requested_ = false;
                    shared->control_revision_ = 0;
                    shared->metrics_ = CaptureMetrics{};
                    shared->metrics_.gpu_active = backend_is_gpu;
                    shared->restore_token_ = token;
                    shared->worker_running_ = true;
                    waiter = shared->waiter_;
                    clock = shared->clock_;
                }
            }

            if (shared->is_cancelled()) {
                rollback_backend();
                std::scoped_lock lock(shared->state_mutex_);
                shared->state_ = CaptureState::Stopped;
                return std::unexpected(std::string("capture start cancelled by stop()"));
            }

            // Hold state_mutex_ across std::thread creation so shared->worker_ and
            // shared->worker_thread_id_ are published before the worker can pass its entry lock
            // or execute any callback (prevents races with re-entrant stop() or ~CaptureSession()).
            {
                std::scoped_lock lock(shared->state_mutex_);
                shared->worker_ = std::thread([shared,
                                               backend,
                                               waiter = std::move(waiter),
                                               clock = std::move(clock),
                                               normalized = std::move(normalized),
                                               token = std::move(token)]() mutable {
                    shared->run_loop(shared,
                                     std::move(backend),
                                     std::move(waiter),
                                     std::move(clock),
                                     std::move(normalized),
                                     std::move(token));
                });
                shared->worker_thread_id_ = shared->worker_.get_id();
            }
            backend_needs_rollback = false;
            return {};
        } catch (const std::exception& ex) {
            rollback_backend();
            {
                std::scoped_lock lock(shared->state_mutex_);
                shared->state_ = CaptureState::Failed;
            }
            return std::unexpected(std::string("capture start failed: ") + ex.what());
        } catch (...) {
            rollback_backend();
            {
                std::scoped_lock lock(shared->state_mutex_);
                shared->state_ = CaptureState::Failed;
            }
            return std::unexpected(std::string("capture start failed with unknown exception"));
        }
    }

    void CaptureSession::stop() noexcept {
        auto shared = impl_->shared;

        std::shared_ptr<CaptureBackend> starting;
        bool skip_wait_for_transition = false;
        {
            std::scoped_lock lock(shared->state_mutex_);
            const bool on_worker = shared->is_on_worker_thread_locked();
            const bool on_transition_owner =
                shared->transitioning_ && (shared->transition_owner_ == std::this_thread::get_id());
            skip_wait_for_transition = on_worker || on_transition_owner;
            // Reserve the transition before cancellation wakes a starter and its queued successors.
            if (!skip_wait_for_transition)
                ++shared->pending_stops_;
            shared->stop_requested_ = true;
            starting = std::move(shared->starting_backend_);
            ++shared->control_revision_;
        }
        // Unblock an interactive picker before waiting for the transition or joining a restart.
        if (starting) {
            starting->cancel_start();
            // The attempt may have failed or rolled back before cancel_start() reached the backend.
            if (shared->injected_backend_) {
                std::scoped_lock lock(shared->state_mutex_);
                shared->reset_cancelled_start_ = true;
            }
        }
        shared->wake_worker();

        if (skip_wait_for_transition) {
            // Re-entrant stop from worker callback or nested inside synchronous start():
            // cancellation flag is set without deadlocking on our own thread/transition.
            return;
        }

        std::thread to_join;
        {
            std::unique_lock lock(shared->state_mutex_);
            shared->transition_cv_.wait(lock, [&] { return !shared->transitioning_; });
            --shared->pending_stops_;
            shared->transitioning_ = true;
            shared->transition_owner_ = std::this_thread::get_id();
            shared->stop_requested_ = true;
            ++shared->control_revision_;
            to_join = std::move(shared->worker_);
        }
        shared->wake_worker();

        if (to_join.joinable())
            to_join.join();

        {
            std::scoped_lock lock(shared->state_mutex_);
            shared->state_ = CaptureState::Stopped;
            shared->worker_running_ = false;
            shared->transitioning_ = false;
            shared->transition_owner_ = std::thread::id{};
        }
        shared->transition_cv_.notify_all();
    }

    void CaptureSession::set_demand(DemandState demand) noexcept {
        auto shared = impl_->shared;
        {
            std::scoped_lock lock(shared->state_mutex_);
            if (shared->desired_demand_ == demand)
                return;
            shared->desired_demand_ = demand;
            ++shared->control_revision_;
        }
        shared->wake_worker();
    }

    void CaptureSession::set_max_fps(int max_fps) noexcept {
        auto shared = impl_->shared;
        const int clamped = clamp_fps(max_fps);
        {
            std::scoped_lock lock(shared->state_mutex_);
            if (shared->desired_max_fps_ == clamped)
                return;
            shared->desired_max_fps_ = clamped;
            ++shared->control_revision_;
        }
        shared->wake_worker();
    }

    void CaptureSession::request_refresh() noexcept {
        auto shared = impl_->shared;
        {
            std::scoped_lock lock(shared->state_mutex_);
            shared->refresh_requested_ = true;
            ++shared->control_revision_;
        }
        shared->wake_worker();
    }

    CaptureState CaptureSession::state() const noexcept {
        std::scoped_lock lock(impl_->shared->state_mutex_);
        return impl_->shared->state_;
    }

    bool CaptureSession::paused() const noexcept { return state() == CaptureState::Paused; }

    bool CaptureSession::failed() const noexcept { return state() == CaptureState::Failed; }

    CaptureMetrics CaptureSession::metrics() const {
        std::scoped_lock lock(impl_->shared->state_mutex_);
        return impl_->shared->metrics_;
    }

    std::string CaptureSession::restore_token() const {
        std::scoped_lock lock(impl_->shared->state_mutex_);
        return impl_->shared->restore_token_;
    }

} // namespace dcapture
