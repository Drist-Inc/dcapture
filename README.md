# dcapture

Standalone, cross-platform C++23 library for low-latency desktop screen and window capture with zero-copy GPU surfaces, integer deadline-grid frame pacing, backpressure gating, and formal Z3 invariant verification.

## Features

- **Cross-platform native backends (zero link-time dependency on PipeWire, D-Bus, X11, or Qt)**
  - **Linux**: XDG Desktop Portal + PipeWire DMA-BUF capture with explicit sync (`sync_file`), DRM modifier negotiation, and X11 (`XShm`/`XFixes`/`XRandR`) fallback, all loaded at runtime via `dlopen`.
  - **Windows**: Windows Graphics Capture (WGC), DXGI Desktop Duplication, and GDI fallback, with hybrid GPU copy support, subwindow composition, secure-desktop/lock probing, and high-resolution waitable timers.
  - **macOS**: ScreenCaptureKit (`CMSampleBuffer` / `CVPixelBuffer` zero-copy NV12/BGRA) with optional macOS 14+ `SCContentSharingPicker` support.
- **CPU pixel conversion**: PipeWire, X11 and Windows GDI select a BGRA row kernel once per frame. BGRA copies use `memcpy`. BGRx/RGBx set alpha to 255 and RGBA preserves alpha. x86-64 checks CPU and OS support before using AVX2, little-endian AArch64 uses NEON, and other targets retain a portable path.
- **Deterministic core engine (`dcapture::CaptureSession`)**
  - **Deadline-grid pacer (`CapturePacer`)**: exact integer interval scheduling (1 to 240 fps) that avoids cumulative re-anchoring drift under jitter and bounds catch-up after pauses (zero burst storms). Separate poll and publication pacers prevent `NoFrame` polls from starving late fresh frames.
  - **Demand gate (`DemandGate`)**: suppresses capture work when no consumer is active, temporarily activating demand-aware backends for one-shot refresh wakeups.
  - **Hold & heartbeat (`CaptureHold`, `CaptureHeartbeat`)**: tracks window hide/cloak, stall timeouts, secure desktop, device-loss recovery restarts, and FPS-bounded idle frame repetition (never repeating early-release GPU surfaces).
  - **Bounded surface pool tracker (`SlotPoolState`)**: fixed-capacity ring allocation (up to `kMaxSurfaceSlots`) with O(N) wrap-around reuse.
  - **Backend wait contract**: custom `CaptureBackend` implementations overriding `wait_for_frame(deadline)` must retain pre-wait `wake()` signals (for example, via a generation counter or auto-reset event) so control updates and `stop()` never block for a full polling interval.
- **Zero-sleep unit tests & formal Z3 proofs**: `tests/formal/verify_dcapture_z3.py` verifies mathematical and 64-bit finite-width models of geometry fitting, NV12 even-dimension rounding, BGRA byte-size equivalence, unrolled slot-pool cursor scanning, pacer non-starvation/catch-up bounds, and hold/demand/heartbeat safety and liveness, paired with targeted mutant refutations.
- **Cross-platform Virtual Camera sink (`dcapture/virtual_camera.hpp`)**:
  - Pure C++23 `dcapture::VirtualCameraSink` with zero Qt or extra runtime link dependencies, supporting `BGRA32`, `BGR24`, `YUYV422`, `NV12`, and `I420` inputs (plus nearest-neighbor resizing, optional `keep_aspect` letterbox/pillarbox fitting, and `CapturedFrame` CPU convenience submission).
  - **Linux**: discovers and streams `YUYV422` to `v4l2loopback` (`/dev/video0..63`) via a non-blocking latest-frame-wins background writer thread.
  - **Windows**: publishes bottom-up `BGR24` frames to shared memory (`Local\DCaptureVirtualCamFrame_v1`) with an ABI-pinned 64-byte seqlock header for the optional DirectShow COM filter (`extras/vcam_win/`, enabled via `-DDCAPTURE_BUILD_VCAM_WIN=ON`).
  - **macOS**: publishes frames directly via a built-in Syphon server (`IOSurface`-backed, OBS Studio Syphon Client compatible, enabled by default via `VirtualCameraConfig::enable_syphon`) alongside top-down `BGRA32` POSIX shared memory (`/dcapture_vcam_v1`) for the CoreMediaIO Camera Extension template (`extras/vcam_macos/`).

## Building & Installing

### Prerequisites

- C++23 compiler (GCC 14+, Clang 18+, or MSVC 19.38+) and CMake 3.24+
- Optional runtime-loaded headers on Linux (zero link-time dependency):
  - PipeWire / SPA (`pipewire/pipewire.h`, `spa/param/video/format-utils.h`)
  - D-Bus (`dbus/dbus.h`, `dbus/dbus-arch-deps.h`)
  - X11 extensions (`X11/Xlib.h`, `X11/extensions/Xfixes.h`, `X11/extensions/XShm.h`, `X11/extensions/Xrandr.h`)
  - EGL / GBM / DRM (`EGL/egl.h`, `EGL/eglext.h`, `gbm.h`, `drm_fourcc.h`)
- Optional `python3` with `z3-solver` for formal invariant verification tests

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix /usr/local
```

Downstream CMake consumers can link via:

```cmake
find_package(dcapture CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE dcapture::dcapture)
```

### CMake Options

| Option | Default | Description |
| --- | --- | --- |
| `DCAPTURE_BUILD_TESTS` | `ON` | Build unit tests and register Z3 formal checks |
| `DCAPTURE_INSTALL` | `ON` | Generate CMake install and `find_package(dcapture)` config rules |
| `DCAPTURE_ENABLE_RTTI` | `ON` | Build with C++ RTTI (`OFF` compiles cleanly with `-fno-rtti` / `/GR-`) |
| `DCAPTURE_ENABLE_SANITIZERS` | `OFF` | Build with AddressSanitizer + UndefinedBehaviorSanitizer |
| `DCAPTURE_ENABLE_TSAN` | `OFF` | Build with ThreadSanitizer (mutually exclusive with ASan/UBSan) |
| `DCAPTURE_REQUIRE_Z3` | `OFF` | Fail configure if `python3` + `z3` are unavailable (requires `DCAPTURE_BUILD_TESTS=ON`) |
| `DCAPTURE_ENABLE_PLATFORM_BACKENDS` | `ON` | Build native Linux/Windows/macOS backends (`OFF` builds standalone core only) |
| `DCAPTURE_BUILD_VCAM_WIN` | `OFF` | Build optional Windows DirectShow virtual camera COM filter DLL (`dcapture_vcam.dll`) |

## BGRA validation

`test_bgra` compares the selected and baseline kernels with a byte-wise reference for all four pixel orders, unaligned rows and vector tails. It checks concurrent first use and, on Unix, read-only inputs and guard pages. Linux Release builds with Python and objdump also check the emitted instructions. Z3 covers the shuffle mask, packed channel exchange and tail bounds.

```sh
cmake --build build --target bench_bgra
./build/bench_bgra --assert-speedup
```

The benchmark reports the median of seven interleaved RGBx runs for a hot row and a 1080p frame. The optional 1.10x threshold applies only to the AVX2 hot row versus the x86-64 baseline. Full frames also depend on memory bandwidth.

## Quick Example

```cpp
#include <dcapture/dcapture.hpp>

int main() {
    dcapture::CaptureSession session(dcapture::CaptureCallbacks{
        .on_frame = [](const dcapture::CapturedFrame& frame) {
            const auto dims = frame.dimensions();
            (void) dims;
        },
        .on_paused = [](bool paused) { (void) paused; },
    });

    dcapture::CaptureConfig config;
    config.kind = dcapture::SourceKind::Screen;
    config.max_fps = 60;

    auto started = session.start(config);
    if (!started.has_value())
        return 1;

    session.stop();
    return 0;
}
```

## License

[MIT](LICENSE)

The vendored macOS Syphon IPC core under `third_party/syphon/` is licensed under the BSD 3-Clause License ([licenses/Syphon-BSD.txt](licenses/Syphon-BSD.txt)).
