#include "dcapture/platform/macos.hpp"

#if __has_feature(objc_arc)
#error "dcapture macOS backend must be compiled with manual retain-release (without -fobjc-arc)"
#endif

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace dcapture::macos {
    namespace {

        constexpr size_t kInlineWakeSlots = 8;

        // No-op perform callback: CFRunLoopRunInMode(..., /*returnAfterSourceHandled=*/true)
        // exits immediately after handling this source without calling CFRunLoopStop on an
        // unrelated or nested run-loop activation.
        void wake_source_perform(void* info) { (void) info; }

        struct WaitSlot {
            WaitSlot(CFRunLoopRef loop_in, CFRunLoopSourceRef source_in) noexcept
                : loop(loop_in)
                , source(source_in) {}

            ~WaitSlot() {
                if (source) {
                    CFRunLoopSourceInvalidate(source);
                    CFRelease(source);
                }
                if (loop)
                    CFRelease(loop);
            }

            WaitSlot(const WaitSlot&) = delete;
            WaitSlot& operator=(const WaitSlot&) = delete;

            CFRunLoopRef const loop;
            CFRunLoopSourceRef const source;
        };

        class MacRunLoopWaiter final : public CaptureWaiter {
        public:
            MacRunLoopWaiter() = default;
            ~MacRunLoopWaiter() override = default;

            MacRunLoopWaiter(const MacRunLoopWaiter&) = delete;
            MacRunLoopWaiter& operator=(const MacRunLoopWaiter&) = delete;

            bool wait_until(TimePoint deadline) noexcept override {
                uint64_t target_generation = 0;
                {
                    std::scoped_lock lock(mutex_);
                    if (wake_generation_ != observed_generation_) {
                        observed_generation_ = wake_generation_;
                        return true;
                    }
                    target_generation = wake_generation_;
                }

                CFRunLoopRef current_loop = CFRunLoopGetCurrent();
                CFRunLoopSourceRef raw_source = nullptr;
                if (current_loop) {
                    CFRunLoopSourceContext ctx{};
                    ctx.version = 0;
                    ctx.perform = &wake_source_perform;
                    raw_source = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &ctx);
                }

                if (!current_loop || !raw_source) {
                    if (raw_source)
                        CFRelease(raw_source);
                    std::unique_lock lock(mutex_);
                    return wait_cv_locked(lock, deadline, target_generation);
                }

                // Transfer retained ownership unconditionally to WaitSlot (exception- and concurrency-safe).
                CFRetain(current_loop);
                std::shared_ptr<WaitSlot> slot;
                try {
                    slot = std::make_shared<WaitSlot>(current_loop, raw_source);
                } catch (...) {
                    CFRunLoopSourceInvalidate(raw_source);
                    CFRelease(raw_source);
                    CFRelease(current_loop);
                    std::unique_lock lock(mutex_);
                    return wait_cv_locked(lock, deadline, target_generation);
                }

                CFRunLoopAddSource(slot->loop, slot->source, kCFRunLoopDefaultMode);

                {
                    std::unique_lock lock(mutex_);
                    if (wake_generation_ != target_generation) {
                        observed_generation_ = wake_generation_;
                        lock.unlock();
                        CFRunLoopRemoveSource(slot->loop, slot->source, kCFRunLoopDefaultMode);
                        return true;
                    }
                    try {
                        active_slots_.push_back(slot);
                    } catch (...) {
                        lock.unlock();
                        CFRunLoopRemoveSource(slot->loop, slot->source, kCFRunLoopDefaultMode);
                        lock.lock();
                        return wait_cv_locked(lock, deadline, target_generation);
                    }
                }

                struct SlotRegistrationGuard {
                    MacRunLoopWaiter& waiter;
                    std::shared_ptr<WaitSlot> slot;

                    ~SlotRegistrationGuard() {
                        {
                            std::scoped_lock lock(waiter.mutex_);
                            std::erase(waiter.active_slots_, slot);
                        }
                        CFRunLoopRemoveSource(slot->loop, slot->source, kCFRunLoopDefaultMode);
                    }
                } guard{*this, slot};

                for (auto now = Clock::now(); now < deadline; now = Clock::now()) {
                    {
                        std::scoped_lock lock(mutex_);
                        if (wake_generation_ != target_generation) {
                            observed_generation_ = wake_generation_;
                            return true;
                        }
                    }
                    const double remaining = std::chrono::duration<double>(deadline - now).count();
                    if (remaining <= 0.0)
                        break;

                    CFRunLoopRunResult result = kCFRunLoopRunTimedOut;
                    @autoreleasepool {
                        result = CFRunLoopRunInMode(kCFRunLoopDefaultMode, remaining, true);
                    }

                    if (result == kCFRunLoopRunFinished) {
                        std::unique_lock lock(mutex_);
                        return wait_cv_locked(lock, deadline, target_generation);
                    }
                    {
                        std::scoped_lock lock(mutex_);
                        if (wake_generation_ != target_generation) {
                            observed_generation_ = wake_generation_;
                            return true;
                        }
                    }
                    if (result == kCFRunLoopRunTimedOut)
                        break;
                }

                std::scoped_lock lock(mutex_);
                if (wake_generation_ != target_generation) {
                    observed_generation_ = wake_generation_;
                    return true;
                }
                return false;
            }

            void wake() noexcept override {
                // Zero-allocation inline snapshot for up to kInlineWakeSlots concurrent waiters
                // so CF signaling never executes while holding mutex_.
                std::array<std::shared_ptr<WaitSlot>, kInlineWakeSlots> inline_slots{};
                size_t inline_count = 0;
                std::vector<std::shared_ptr<WaitSlot>> overflow_slots;
                {
                    std::scoped_lock lock(mutex_);
                    ++wake_generation_;
                    const size_t total = active_slots_.size();
                    inline_count = std::min(total, kInlineWakeSlots);
                    for (size_t i = 0; i < inline_count; ++i)
                        inline_slots[i] = active_slots_[i];
                    if (total > kInlineWakeSlots) {
                        try {
                            overflow_slots.assign(active_slots_.begin() + static_cast<std::ptrdiff_t>(kInlineWakeSlots),
                                                  active_slots_.end());
                        } catch (...) {
                            // Best effort: inline_slots already covers up to 8 concurrent waiters.
                        }
                    }
                }
                cv_.notify_all();
                for (size_t i = 0; i < inline_count; ++i) {
                    CFRunLoopSourceSignal(inline_slots[i]->source);
                    CFRunLoopWakeUp(inline_slots[i]->loop);
                }
                for (const auto& slot : overflow_slots) {
                    CFRunLoopSourceSignal(slot->source);
                    CFRunLoopWakeUp(slot->loop);
                }
            }

        private:
            bool wait_cv_locked(std::unique_lock<std::mutex>& lock,
                                TimePoint deadline,
                                uint64_t target_generation) noexcept {
                const bool signalled = cv_.wait_until(
                    lock, deadline, [this, target_generation] { return wake_generation_ != target_generation; });
                if (wake_generation_ != target_generation) {
                    observed_generation_ = wake_generation_;
                    return true;
                }
                return signalled;
            }

            std::mutex mutex_;
            std::condition_variable cv_;
            uint64_t wake_generation_ = 0;
            uint64_t observed_generation_ = 0;
            std::vector<std::shared_ptr<WaitSlot>> active_slots_;
        };

    } // namespace

    std::unique_ptr<CaptureWaiter> create_runloop_waiter() { return std::make_unique<MacRunLoopWaiter>(); }

} // namespace dcapture::macos
