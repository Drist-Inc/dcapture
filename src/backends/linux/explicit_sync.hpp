#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

namespace dcapture::linux_detail {

    class UniqueFd final {
    public:
        UniqueFd() noexcept = default;
        explicit UniqueFd(int fd) noexcept;
        ~UniqueFd() noexcept;

        UniqueFd(const UniqueFd&) = delete;
        UniqueFd& operator=(const UniqueFd&) = delete;

        UniqueFd(UniqueFd&& other) noexcept;
        UniqueFd& operator=(UniqueFd&& other) noexcept;

        [[nodiscard]] int get() const noexcept { return fd_; }
        [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
        explicit operator bool() const noexcept { return valid(); }

        void reset(int new_fd = -1) noexcept;
        [[nodiscard]] int release() noexcept;
        [[nodiscard]] UniqueFd duplicate() const noexcept;

    private:
        int fd_ = -1;
    };

    // Export an explicit sync_file fd representing prior writers on a DMA-BUF (DMA_BUF_SYNC_READ).
    // Returns an empty UniqueFd on invalid fd, unsupported kernels (< 5.20), or unsupported drivers.
    [[nodiscard]] UniqueFd export_dmabuf_read_sync_file(int dmabuf_fd) noexcept;

    // Export and merge read sync_file fds across multiple DMA-BUF plane fds, deduplicating identical
    // backing objects via fstat (st_dev, st_ino).
    [[nodiscard]] UniqueFd export_dmabuf_read_sync_file_multi(const std::vector<UniqueFd>& dmabuf_fds) noexcept;

    // Merge two sync_file fds using SYNC_IOC_MERGE. Returns empty UniqueFd on failure.
    [[nodiscard]] UniqueFd merge_sync_files(int fd_a, int fd_b) noexcept;

    // Attach a consumer completion fence to a DMA-BUF as a read fence (DMA_BUF_SYNC_READ).
    // Borrows sync_fd; caller retains ownership of sync_fd.
    [[nodiscard]] bool import_dmabuf_read_sync_file(int dmabuf_fd, int sync_fd) noexcept;

    // Wait for a sync_file fd to become signaled using poll(POLLIN).
    // Returns true only when signaled (POLLIN or fence error POLLERR), never on timeout or POLLNVAL.
    [[nodiscard]] bool wait_sync_file(int sync_fd, int timeout_ms) noexcept;

    // Coordinates exactly-once buffer return for Linux PipeWire DMA-BUF explicit sync.
    // Owned by CapturedFrame::keep_alive; weakly referenced by CapturedFrame::on_gpu_consumed.
    class EarlyReleaseToken final {
    public:
        using ReturnCallback = std::function<void()>;
        using SyncFailureCallback = std::function<void()>;

        static constexpr int kDefaultSyncWaitTimeoutMs = 200;

        EarlyReleaseToken(std::vector<UniqueFd> dmabuf_fds,
                          UniqueFd acquire_sync_fd,
                          ReturnCallback on_return_buffer,
                          bool import_sync_on_release = true,
                          SyncFailureCallback on_sync_failure = {},
                          int fallback_wait_timeout_ms = kDefaultSyncWaitTimeoutMs) noexcept;
        ~EarlyReleaseToken() noexcept;

        EarlyReleaseToken(const EarlyReleaseToken&) = delete;
        EarlyReleaseToken& operator=(const EarlyReleaseToken&) = delete;

        // Releases the underlying buffer at most once. Always takes ownership of release_sync_fd
        // (closing it even on duplicate calls or failure).
        // If a valid release_sync_fd is supplied and cannot be imported into every distinct backing
        // DMA-BUF object, falls back to waiting for fence completion; if the fence remains unsignaled
        // after fallback_wait_timeout_ms, refuses to return an unsynchronized buffer and triggers
        // on_sync_failure (if set).
        void release(UniqueFd release_sync_fd) noexcept;

        [[nodiscard]] bool released() const noexcept { return released_.load(std::memory_order_acquire); }
        [[nodiscard]] bool sync_failed() const noexcept { return sync_failed_.load(std::memory_order_acquire); }
        [[nodiscard]] int acquire_sync_fd() const noexcept { return acquire_sync_fd_.get(); }
        [[nodiscard]] size_t plane_count() const noexcept { return dmabuf_fds_.size(); }
        [[nodiscard]] int plane_fd(size_t index) const noexcept {
            return index < dmabuf_fds_.size() ? dmabuf_fds_[index].get() : -1;
        }

    private:
        std::vector<UniqueFd> dmabuf_fds_;
        UniqueFd acquire_sync_fd_;
        ReturnCallback on_return_buffer_;
        SyncFailureCallback on_sync_failure_;
        bool import_sync_on_release_ = true;
        int fallback_wait_timeout_ms_ = kDefaultSyncWaitTimeoutMs;
        std::atomic<bool> released_{false};
        std::atomic<bool> sync_failed_{false};
    };

    // Builds the CapturedFrame::on_gpu_consumed callback from a shared EarlyReleaseToken.
    // Captures only a weak_ptr to the token and adopts release_sync_fd before locking it.
    [[nodiscard]] std::function<void(int)> make_early_release_callback(const std::shared_ptr<EarlyReleaseToken>& token);

} // namespace dcapture::linux_detail
