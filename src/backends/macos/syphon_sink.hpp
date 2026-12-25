#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace dcapture::detail {

    class MacSyphonSink {
    public:
        MacSyphonSink();
        ~MacSyphonSink();

        MacSyphonSink(const MacSyphonSink&) = delete;
        MacSyphonSink& operator=(const MacSyphonSink&) = delete;

        bool start(const std::string& server_name, std::string* error_out = nullptr);
        void stop();

        [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
        [[nodiscard]] uint64_t frames_published() const noexcept {
            return frames_published_.load(std::memory_order_relaxed);
        }

        bool publish_bgra32(const uint8_t* bits, uint32_t stride, uint32_t width, uint32_t height);

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
        mutable std::mutex mu_;
        std::atomic<bool> running_{false};
        std::atomic<uint64_t> frames_published_{0};
    };

} // namespace dcapture::detail
