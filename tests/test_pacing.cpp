#include "dcapture/dcapture.hpp"
#include "test_check.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
    using namespace dcapture;
    using namespace std::chrono_literals;

    void test_types_and_geometry() {
        // clamp_fps & even_dimension_down
        DCAPTURE_CHECK(clamp_fps(-10) == kMinCaptureFps);
        DCAPTURE_CHECK(clamp_fps(0) == kMinCaptureFps);
        DCAPTURE_CHECK(clamp_fps(60) == 60);
        DCAPTURE_CHECK(clamp_fps(500) == kMaxCaptureFps);

        DCAPTURE_CHECK(even_dimension_down(-5) == 0);
        DCAPTURE_CHECK(even_dimension_down(1) == 0);
        DCAPTURE_CHECK(even_dimension_down(2) == 2);
        DCAPTURE_CHECK(even_dimension_down(1921) == 1920);
        DCAPTURE_CHECK(even_dimension_down(kMaxFrameDimension + 100) == kMaxFrameDimension);

        // fit_within: invalid inputs
        DCAPTURE_CHECK(fit_within(0, 1080, 1920, 1080).empty());
        DCAPTURE_CHECK(fit_within(1920, -1, 1920, 1080).empty());
        DCAPTURE_CHECK(fit_within(1920, 1080, 0, 1080).empty());
        DCAPTURE_CHECK(fit_within(1920, 1080, 1920, -5).empty());

        // fit_within: already fits
        DCAPTURE_CHECK((fit_within(1280, 720, 1920, 1080) == FrameSize{1280, 720}));
        DCAPTURE_CHECK((fit_within(16384, 16384, 16384, 16384) == FrameSize{16384, 16384}));

        // fit_within: aspect-preserving downscale
        DCAPTURE_CHECK((fit_within(3840, 2160, 1920, 1080) == FrameSize{1920, 1080}));
        DCAPTURE_CHECK((fit_within(1920, 1080, 1280, 720) == FrameSize{1280, 720}));
        DCAPTURE_CHECK((fit_within(2560, 1080, 1920, 1080) == FrameSize{1920, 810}));
        DCAPTURE_CHECK((fit_within(1000, 2000, 1280, 720) == FrameSize{360, 720}));

        // fit_within: extreme INT32_MAX inputs (zero overflow)
        const int max_i32 = std::numeric_limits<int>::max();
        const FrameSize extreme = fit_within(max_i32, max_i32, max_i32, max_i32);
        DCAPTURE_CHECK(extreme.width == kMaxFrameDimension);
        DCAPTURE_CHECK(extreme.height == kMaxFrameDimension);

        const FrameSize ultra_wide = fit_within(16384, 1, 100, 100);
        DCAPTURE_CHECK(ultra_wide.width == 100);
        DCAPTURE_CHECK(ultra_wide.height == 1);

        // fit_nv12_within: native bounds & odd bounds
        DCAPTURE_CHECK((fit_nv12_within(1920, 1080, 0, 0) == FrameSize{1920, 1080}));
        DCAPTURE_CHECK((fit_nv12_within(1921, 1081, 0, 0) == FrameSize{1920, 1080}));
        DCAPTURE_CHECK((fit_nv12_within(1, 1, 0, 0) == FrameSize{2, 2}));
        DCAPTURE_CHECK((fit_nv12_within(20000, 10000, 0, 0) == FrameSize{16384, 8192}));
        DCAPTURE_CHECK(fit_nv12_within(1920, 1080, 1, 1080).empty());
        DCAPTURE_CHECK(fit_nv12_within(1920, 1080, 1920, 1).empty());

        const FrameSize odd_bound = fit_nv12_within(1920, 1080, 1281, 721);
        DCAPTURE_CHECK(odd_bound.width >= 2 && odd_bound.width <= 1281 && (odd_bound.width & 1) == 0);
        DCAPTURE_CHECK(odd_bound.height >= 2 && odd_bound.height <= 721 && (odd_bound.height & 1) == 0);

        const FrameSize max_nv12 = fit_nv12_within(16384, 16384, 16384, 16384);
        DCAPTURE_CHECK((max_nv12 == FrameSize{16384, 16384}));

        // checked_bgra_bytes
        const auto bytes_1080p = checked_bgra_bytes(1920, 1080, 1920 * 4);
        DCAPTURE_CHECK(bytes_1080p.has_value());
        DCAPTURE_CHECK(*bytes_1080p == static_cast<size_t>(1920) * 1080 * 4);

        const auto bytes_16k = checked_bgra_bytes(16384, 16384, 16384 * 4);
        DCAPTURE_CHECK(bytes_16k.has_value());
        DCAPTURE_CHECK(*bytes_16k == static_cast<size_t>(16384) * 16384 * 4);

        DCAPTURE_CHECK(!checked_bgra_bytes(0, 100, 400).has_value());
        DCAPTURE_CHECK(!checked_bgra_bytes(100, 0, 400).has_value());
        DCAPTURE_CHECK(!checked_bgra_bytes(16385, 100, 16385 * 4).has_value());
        DCAPTURE_CHECK(!checked_bgra_bytes(100, 16385, 400).has_value());
        DCAPTURE_CHECK(!checked_bgra_bytes(100, 100, 399).has_value());
        DCAPTURE_CHECK(!checked_bgra_bytes(100, 100, -400).has_value());

        // Enum names and parsing
        DCAPTURE_CHECK(source_kind_name(SourceKind::Screen) == "screen");
        DCAPTURE_CHECK(source_kind_name(SourceKind::Window) == "window");
        DCAPTURE_CHECK(source_kind_name(SourceKind::Portal) == "portal");

        DCAPTURE_CHECK(windows_method_name(WindowsMethod::Auto) == "auto");
        DCAPTURE_CHECK(windows_method_name(WindowsMethod::Wgc) == "wgc");
        DCAPTURE_CHECK(windows_method_name(WindowsMethod::Dxgi) == "dxgi");
        DCAPTURE_CHECK(windows_method_name(WindowsMethod::Gdi) == "gdi");

        DCAPTURE_CHECK(parse_windows_method("auto") == WindowsMethod::Auto);
        DCAPTURE_CHECK(parse_windows_method("WGC") == WindowsMethod::Wgc);
        DCAPTURE_CHECK(parse_windows_method("DxGi") == WindowsMethod::Dxgi);
        DCAPTURE_CHECK(parse_windows_method("gdi") == WindowsMethod::Gdi);
        DCAPTURE_CHECK(!parse_windows_method("invalid").has_value());
        DCAPTURE_CHECK(!parse_windows_method("").has_value());

        // CapturedFrame::dimensions & is_gpu
        CapturedFrame cpu_frame;
        CpuBgraSurface cpu_surf{};
        cpu_surf.stride = 7680;
        cpu_surf.width = 1920;
        cpu_surf.height = 1080;
        cpu_frame.surface = cpu_surf;
        DCAPTURE_CHECK(!cpu_frame.is_gpu());
        DCAPTURE_CHECK((cpu_frame.dimensions() == FrameSize{1920, 1080}));

        CapturedFrame d3d_frame;
        D3d11Surface d3d_surf{};
        d3d_surf.width = 1920;
        d3d_surf.height = 1088;
        d3d_surf.content = Rect{0, 0, 1920, 1080};
        d3d_frame.surface = d3d_surf;
        DCAPTURE_CHECK(d3d_frame.is_gpu());
        DCAPTURE_CHECK((d3d_frame.dimensions() == FrameSize{1920, 1080}));

        CapturedFrame dmabuf_frame;
        DmaBufSurface dmabuf_surf{};
        dmabuf_surf.width = 2560;
        dmabuf_surf.height = 1440;
        dmabuf_frame.surface = dmabuf_surf;
        DCAPTURE_CHECK(dmabuf_frame.is_gpu());
        DCAPTURE_CHECK((dmabuf_frame.dimensions() == FrameSize{2560, 1440}));

        CapturedFrame cv_frame;
        CvPixelSurface cv_surf{};
        cv_surf.width = 3840;
        cv_surf.height = 2160;
        cv_frame.surface = cv_surf;
        DCAPTURE_CHECK(cv_frame.is_gpu());
        DCAPTURE_CHECK((cv_frame.dimensions() == FrameSize{3840, 2160}));

        // preview_target_size
        DCAPTURE_CHECK(preview_target_size(PreviewMode::Disabled, 1920, 1080).empty());
        DCAPTURE_CHECK((preview_target_size(PreviewMode::Remote, 1920, 1080) == FrameSize{960, 540}));
        DCAPTURE_CHECK((preview_target_size(PreviewMode::Bounded, 1920, 1080) == FrameSize{1280, 720}));
        DCAPTURE_CHECK((preview_target_size(PreviewMode::FullResolution, 3840, 2160) == FrameSize{3840, 2160}));
        DCAPTURE_CHECK((preview_target_size(PreviewMode::FullResolution, 20000, 20000) == FrameSize{16384, 16384}));

        // Log callback dispatch & throwing callback inside noexcept invalid-enum fallback (M5)
        int log_count = 0;
        LogLevel last_level = LogLevel::Debug;
        std::string last_msg;
        set_log_callback([&](LogLevel lvl, std::string_view msg) {
            ++log_count;
            last_level = lvl;
            last_msg = std::string(msg);
        });
        log_message(LogLevel::Warning, "test log line");
        DCAPTURE_CHECK(log_count == 1);
        DCAPTURE_CHECK(last_level == LogLevel::Warning);
        DCAPTURE_CHECK(last_msg == "test log line");

        set_log_callback([](LogLevel, std::string_view) { throw std::runtime_error("boom"); });
        DCAPTURE_CHECK(source_kind_name(static_cast<SourceKind>(99)) == "unknown");
        DCAPTURE_CHECK(windows_method_name(static_cast<WindowsMethod>(99)) == "unknown");
        DCAPTURE_CHECK(preview_target_size(static_cast<PreviewMode>(99), 100, 100).empty());

        set_log_callback({});
        log_message(LogLevel::Error, "ignored after clear");
        DCAPTURE_CHECK(log_count == 1);
    }

    void test_pacer_240hz_to_60fps_no_drift() {
        CapturePacer pacer(60);
        DCAPTURE_CHECK(pacer.max_fps() == 60);
        DCAPTURE_CHECK(pacer.interval() > Duration::zero());

        const TimePoint t0 = TimePoint{} + 100s;
        pacer.reset(t0);

        // Push 2400 frames over 10 seconds at exact 240Hz; expect exactly 600 accepted (60.0 fps).
        int accepted = 0;
        for (int i = 0; i < 2400; ++i) {
            const TimePoint ts = t0 + std::chrono::nanoseconds(static_cast<int64_t>(i) * 1'000'000'000LL / 240);
            if (pacer.allow_push_frame(ts))
                ++accepted;
        }
        DCAPTURE_CHECK(accepted == 600);

        // Verify strict early rejection and exact threshold acceptance.
        pacer.reset(t0);
        DCAPTURE_CHECK(pacer.allow_push_frame(t0));
        DCAPTURE_CHECK(!pacer.allow_push_frame(t0 + 10ms));
        DCAPTURE_CHECK(!pacer.allow_push_frame(t0 + 16ms));
        DCAPTURE_CHECK(pacer.allow_push_frame(t0 + 17ms));

        // Verify no burst catch-up after a long pause (5 seconds).
        const TimePoint after_pause = t0 + 5s;
        DCAPTURE_CHECK(pacer.allow_push_frame(after_pause));
        DCAPTURE_CHECK(pacer.next_deadline() == after_pause + pacer.interval());
        DCAPTURE_CHECK(!pacer.allow_push_frame(after_pause + 1ms));
        DCAPTURE_CHECK(!pacer.allow_push_frame(after_pause + 15ms));
        DCAPTURE_CHECK(pacer.allow_push_frame(after_pause + 17ms));

        // Verify on_tick preserves non-drift grid under jitter and stays bounded.
        pacer.reset(t0);
        const Duration iv = pacer.interval();
        pacer.on_tick(t0);
        DCAPTURE_CHECK(pacer.next_deadline() == t0 + iv);
        // Jittered tick (+3ms late) must advance grid cleanly to t0 + 2*iv.
        pacer.on_tick(t0 + iv + 3ms);
        DCAPTURE_CHECK(pacer.next_deadline() == t0 + 2 * iv);
        // Long stall (+2s) re-anchors cleanly without burst catch-up.
        const TimePoint stall_now = t0 + 2s;
        pacer.on_tick(stall_now);
        DCAPTURE_CHECK(pacer.next_deadline() > stall_now);
        DCAPTURE_CHECK(pacer.next_deadline() <= stall_now + iv);

        // Dynamic FPS updates (15fps -> 60fps).
        pacer.set_max_fps(15);
        DCAPTURE_CHECK(pacer.max_fps() == 15);
        pacer.reset(t0);
        DCAPTURE_CHECK(pacer.allow_push_frame(t0));
        DCAPTURE_CHECK(!pacer.allow_push_frame(t0 + 20ms));
        pacer.set_max_fps(60);
        DCAPTURE_CHECK(pacer.allow_push_frame(t0 + 20ms));

        // Backward clock jump re-anchors cleanly without indefinite suppression (M7).
        pacer.reset(t0 + 10s);
        DCAPTURE_CHECK(pacer.allow_push_frame(t0 + 10s));
        DCAPTURE_CHECK(pacer.allow_push_frame(t0 + 1s));
        DCAPTURE_CHECK(!pacer.allow_push_frame(t0 + 1s + 5ms));
        DCAPTURE_CHECK(pacer.allow_push_frame(t0 + 1s + 17ms));

        // Extreme TimePoint boundaries (H12 & P2-M3: zero signed overflow UB, no duplicate accept at max).
        pacer.reset(TimePoint::min());
        pacer.on_tick(TimePoint::max());
        DCAPTURE_CHECK(pacer.next_deadline() == TimePoint::max());
        pacer.reset(TimePoint::max());
        DCAPTURE_CHECK(pacer.allow_push_frame(TimePoint::max()));
        DCAPTURE_CHECK(!pacer.allow_push_frame(TimePoint::max()));
        DCAPTURE_CHECK(pacer.next_deadline() == TimePoint::max());

        // Pull-only pacer FPS increase shifts existing deadline earlier immediately (P2-M2).
        CapturePacer pull_pacer(1);
        pull_pacer.reset(t0);
        pull_pacer.on_tick(t0);
        DCAPTURE_CHECK(pull_pacer.next_deadline() == t0 + 1s);
        pull_pacer.set_max_fps(60);
        DCAPTURE_CHECK(pull_pacer.next_deadline() == t0 + pull_pacer.interval());
    }

    void test_demand_gate() {
        DemandGate gate;
        DCAPTURE_CHECK(gate.active());
        DCAPTURE_CHECK(gate.should_process_frame());

        gate.set_demand(DemandState{.encode = false, .local_preview = false, .remote_preview = false,});
        DCAPTURE_CHECK(!gate.active());
        DCAPTURE_CHECK(!gate.should_process_frame());
        DCAPTURE_CHECK(!gate.consume_refresh());

        // One-shot refresh wakes gated loop even while demand is OFF.
        gate.request_refresh();
        DCAPTURE_CHECK(!gate.active());
        DCAPTURE_CHECK(gate.should_process_frame());
        DCAPTURE_CHECK(gate.consume_refresh());
        DCAPTURE_CHECK(!gate.should_process_frame());
        DCAPTURE_CHECK(!gate.consume_refresh());

        gate.set_demand(DemandState{.encode = false, .local_preview = true, .remote_preview = false,});
        DCAPTURE_CHECK(gate.active());
        DCAPTURE_CHECK(gate.should_process_frame());

        gate.set_demand(DemandState{.encode = false, .local_preview = false, .remote_preview = true,});
        DCAPTURE_CHECK(gate.active());
    }

    void test_capture_hold() {
        // Start explicitly at TimePoint{} (epoch 0) to verify zero sentinel collision.
        const TimePoint t0 = TimePoint{};
        CaptureHold hold(t0, 1500ms, 1000ms);

        DCAPTURE_CHECK(!hold.paused());
        DCAPTURE_CHECK(!hold.next_deadline(t0).has_value());
        DCAPTURE_CHECK(hold.should_probe(t0));
        DCAPTURE_CHECK(!hold.should_repeat(t0));

        // Unavailable before stall_after must not pause.
        hold.on_unavailable(t0 + 1499ms);
        DCAPTURE_CHECK(!hold.paused());

        // Unavailable at stall_after transitions to paused.
        hold.on_unavailable(t0 + 1500ms);
        DCAPTURE_CHECK(hold.paused());

        // First probe & repeat at pause entry succeed, then rate-limited by retry_every.
        const TimePoint t_pause = t0 + 1500ms;
        DCAPTURE_CHECK(hold.should_probe(t_pause));
        DCAPTURE_CHECK(!hold.should_probe(t_pause + 500ms));
        DCAPTURE_CHECK(hold.should_repeat(t_pause));
        DCAPTURE_CHECK(!hold.should_repeat(t_pause + 999ms));

        const auto dl = hold.next_deadline(t_pause + 100ms, true);
        DCAPTURE_CHECK(dl.has_value());
        DCAPTURE_CHECK(*dl == t_pause + 1000ms);

        DCAPTURE_CHECK(hold.should_probe(t_pause + 1000ms));
        DCAPTURE_CHECK(hold.should_repeat(t_pause + 1000ms));

        // Live frame clears paused state and resets timers.
        hold.on_live(t_pause + 1100ms);
        DCAPTURE_CHECK(!hold.paused());
        DCAPTURE_CHECK(!hold.next_deadline(t_pause + 1100ms).has_value());

        // Hidden and secure desktop pause immediately.
        hold.on_hidden();
        DCAPTURE_CHECK(hold.paused());
        hold.on_live(t_pause + 1200ms);
        DCAPTURE_CHECK(!hold.paused());

        hold.on_secure_desktop();
        DCAPTURE_CHECK(hold.paused());

        // TimePoint::min() must NOT collide with uninitialized sentinel (M6).
        CaptureHold min_hold(TimePoint::min(), 100ms, 1000ms);
        min_hold.on_hidden();
        DCAPTURE_CHECK(min_hold.should_probe(TimePoint::min()));
        DCAPTURE_CHECK(!min_hold.should_probe(TimePoint::min()));
        DCAPTURE_CHECK(min_hold.should_repeat(TimePoint::min()));
        DCAPTURE_CHECK(!min_hold.should_repeat(TimePoint::min()));
        const auto min_dl = min_hold.next_deadline(TimePoint::min(), true);
        DCAPTURE_CHECK(min_dl.has_value());

        // Extreme TimePoint::max() saturation (H12).
        CaptureHold max_hold(TimePoint::min(), 100ms, Duration::max());
        max_hold.on_unavailable(TimePoint::max());
        DCAPTURE_CHECK(max_hold.paused());
        DCAPTURE_CHECK(max_hold.should_probe(TimePoint::max()));
        const auto max_dl = max_hold.next_deadline(TimePoint::max(), true);
        DCAPTURE_CHECK(max_dl.has_value() && *max_dl == TimePoint::max());
    }

    void test_capture_heartbeat() {
        const TimePoint t0 = TimePoint{} + 5s;
        CaptureHeartbeat hb(1000ms);

        DCAPTURE_CHECK(!hb.next_deadline().has_value());
        DCAPTURE_CHECK(hb.should_repeat(t0, 16ms, false));

        hb.on_frame(t0);
        DCAPTURE_CHECK(hb.next_deadline().has_value());
        DCAPTURE_CHECK(*hb.next_deadline() == t0 + 1000ms);
        DCAPTURE_CHECK(!hb.should_repeat(t0 + 500ms, 16ms, false));
        DCAPTURE_CHECK(!hb.should_repeat(t0 + 983ms, 16ms, false));
        // Lookahead triggers on the last capture tick before the 1000ms deadline.
        DCAPTURE_CHECK(hb.should_repeat(t0 + 984ms, 16ms, false));
        // Refresh overrides interval.
        DCAPTURE_CHECK(hb.should_repeat(t0 + 1ms, 16ms, true));
        // Clock before last_frame returns false unless refresh_requested.
        DCAPTURE_CHECK(!hb.should_repeat(t0 - 10ms, 16ms, false));

        hb.reset();
        DCAPTURE_CHECK(!hb.next_deadline().has_value());
        DCAPTURE_CHECK(hb.should_repeat(t0 + 1ms, 16ms, false));

        // Extreme Duration::max() saturation (H12).
        CaptureHeartbeat max_hb(Duration::max());
        max_hb.on_frame(TimePoint{} + Duration{1});
        const auto dl = max_hb.next_deadline();
        DCAPTURE_CHECK(dl.has_value() && *dl == TimePoint::max());
        DCAPTURE_CHECK(!max_hb.should_repeat(TimePoint::max(), Duration::zero(), false));
    }

    void test_slot_pool_state() {
        SlotPoolState zero_pool(0);
        DCAPTURE_CHECK(zero_pool.capacity() == 0);
        DCAPTURE_CHECK(!zero_pool.acquire().has_value());
        DCAPTURE_CHECK(!zero_pool.release(0));

        // Capacity clamps to kMaxSurfaceSlots.
        SlotPoolState huge_pool(100);
        DCAPTURE_CHECK(huge_pool.capacity() == kMaxSurfaceSlots);

        SlotPoolState pool(4);
        DCAPTURE_CHECK(pool.capacity() == 4);
        DCAPTURE_CHECK(pool.occupied() == 0);

        std::vector<size_t> acquired;
        for (size_t i = 0; i < 4; ++i) {
            const auto slot = pool.acquire();
            DCAPTURE_CHECK(slot.has_value());
            DCAPTURE_CHECK(*slot == i);
            acquired.push_back(*slot);
        }
        DCAPTURE_CHECK(pool.occupied() == 4);
        DCAPTURE_CHECK(!pool.acquire().has_value());

        // Release slot 2, double-release must fail, out-of-range release must fail.
        DCAPTURE_CHECK(pool.release(2));
        DCAPTURE_CHECK(pool.occupied() == 3);
        DCAPTURE_CHECK(!pool.release(2));
        DCAPTURE_CHECK(!pool.release(4));
        DCAPTURE_CHECK(pool.occupied() == 3);

        // Next acquire reuses slot 2.
        const auto reused = pool.acquire();
        DCAPTURE_CHECK(reused.has_value());
        DCAPTURE_CHECK(*reused == 2);
        DCAPTURE_CHECK(pool.occupied() == 4);
        DCAPTURE_CHECK(!pool.acquire().has_value());

        // Reset clears all slots.
        pool.reset();
        DCAPTURE_CHECK(pool.occupied() == 0);
        const auto first_after_reset = pool.acquire();
        DCAPTURE_CHECK(first_after_reset.has_value());
        DCAPTURE_CHECK(*first_after_reset == 0);
    }

} // namespace

int main() {
    test_types_and_geometry();
    test_pacer_240hz_to_60fps_no_drift();
    test_demand_gate();
    test_capture_hold();
    test_capture_heartbeat();
    test_slot_pool_state();
    std::cout << "test_pacing: ALL PASSED\n";
    return 0;
}
