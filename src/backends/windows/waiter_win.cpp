#include "dcapture/platform/windows.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>

namespace dcapture::windows {

namespace {

constexpr LONGLONG kMaxWaitTicks100Ns = 24LL * 3600LL * 10'000'000LL;

class Win32HighResWaiter final : public CaptureWaiter {
public:
  Win32HighResWaiter() noexcept {
    timer_ = CreateWaitableTimerExW(nullptr, nullptr,
                                    CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                    TIMER_ALL_ACCESS);
    if (!timer_) {
      timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    wake_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  }

  ~Win32HighResWaiter() override {
    if (wake_event_) {
      CloseHandle(wake_event_);
    }
    if (timer_) {
      CloseHandle(timer_);
    }
  }

  Win32HighResWaiter(const Win32HighResWaiter &) = delete;
  Win32HighResWaiter &operator=(const Win32HighResWaiter &) = delete;

  bool wait_until(TimePoint deadline) noexcept override {
    for (;;) {
      {
        std::scoped_lock lock(mutex_);
        if (woken_) {
          woken_ = false;
          if (wake_event_) {
            ResetEvent(wake_event_);
          }
          return true;
        }
      }

      const auto remaining = deadline - Clock::now();
      if (remaining <= Duration::zero()) {
        return false;
      }

      if (!wake_event_) {
        const auto ms =
            std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
        const DWORD sleep_ms = static_cast<DWORD>(std::min<int64_t>(
            ms, static_cast<int64_t>(std::numeric_limits<DWORD>::max() - 1)));
        Sleep(sleep_ms);
        continue;
      }

      if (timer_) {
        const auto ticks =
            std::chrono::duration_cast<
                std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>>(
                remaining)
                .count();
        LARGE_INTEGER due{};
        due.QuadPart = -std::clamp<LONGLONG>(ticks, 1, kMaxWaitTicks100Ns);
        if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
          const HANDLE handles[2] = {wake_event_, timer_};
          const DWORD result =
              WaitForMultipleObjects(2, handles, FALSE, INFINITE);
          if (result == WAIT_OBJECT_0) {
            CancelWaitableTimer(timer_);
            std::scoped_lock lock(mutex_);
            woken_ = false;
            ResetEvent(wake_event_);
            return true;
          }
          if (result == WAIT_OBJECT_0 + 1) {
            continue;
          }
          return false;
        }
      }

      const auto ms =
          std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
      const DWORD wait_ms = static_cast<DWORD>(std::min<int64_t>(
          ms, static_cast<int64_t>(std::numeric_limits<DWORD>::max() - 1)));
      const DWORD result = WaitForSingleObject(wake_event_, wait_ms);
      if (result == WAIT_OBJECT_0) {
        std::scoped_lock lock(mutex_);
        woken_ = false;
        ResetEvent(wake_event_);
        return true;
      }
      if (result != WAIT_TIMEOUT) {
        return false;
      }
    }
  }

  void wake() noexcept override {
    std::scoped_lock lock(mutex_);
    woken_ = true;
    if (wake_event_) {
      SetEvent(wake_event_);
    }
  }

private:
  HANDLE timer_ = nullptr;
  HANDLE wake_event_ = nullptr;
  std::mutex mutex_;
  bool woken_ = false;
};

} // namespace

std::unique_ptr<CaptureWaiter> create_high_res_waiter() {
  return std::make_unique<Win32HighResWaiter>();
}

} // namespace dcapture::windows
