#include "explicit_sync.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#endif

#if __has_include(<linux/sync_file.h>)
#include <linux/sync_file.h>
#endif

namespace dcapture::linux_detail {
    namespace {

        constexpr size_t kMaxTrackedPlanes = 4;

        [[maybe_unused]] int ioctl_retry(int fd, unsigned long request, void* arg) noexcept {
            int result = -1;
            do {
                result = ::ioctl(fd, request, arg);
            } while (result == -1 && errno == EINTR);
            return result;
        }

        struct FileIdentity {
            dev_t dev = 0;
            ino_t ino = 0;

            bool operator==(const FileIdentity&) const = default;
        };

        bool query_identity(int fd, FileIdentity& out) noexcept {
            struct stat info{};
            if (::fstat(fd, &info) != 0)
                return false;
            out = FileIdentity{
                .dev = info.st_dev,
                .ino = info.st_ino,
            };
            return true;
        }

        // Fixed-capacity deduplication helper (zero heap allocations in noexcept paths).
        class PlaneDeduplicator final {
        public:
            bool mark_if_new(int fd) noexcept {
                FileIdentity id{};
                if (!query_identity(fd, id))
                    return true;
                for (size_t i = 0; i < count_; ++i) {
                    if (seen_[i] == id)
                        return false;
                }
                if (count_ < kMaxTrackedPlanes)
                    seen_[count_++] = id;
                return true;
            }

        private:
            std::array<FileIdentity, kMaxTrackedPlanes> seen_{};
            size_t count_ = 0;
        };

    } // namespace

    UniqueFd::UniqueFd(int fd) noexcept
        : fd_(fd >= 0 ? fd : -1) {}

    UniqueFd::~UniqueFd() noexcept { reset(); }

    UniqueFd::UniqueFd(UniqueFd&& other) noexcept
        : fd_(std::exchange(other.fd_, -1)) {}

    UniqueFd& UniqueFd::operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    void UniqueFd::reset(int new_fd) noexcept {
        const int sanitized = new_fd >= 0 ? new_fd : -1;
        if (fd_ >= 0 && fd_ != sanitized) {
            // Never retry close() on EINTR on Linux: the fd is already released by the kernel.
            (void) ::close(fd_);
        }
        fd_ = sanitized;
    }

    int UniqueFd::release() noexcept { return std::exchange(fd_, -1); }

    UniqueFd UniqueFd::duplicate() const noexcept {
        if (fd_ < 0)
            return UniqueFd{};
        int dup_fd = -1;
        do {
            dup_fd = ::fcntl(fd_, F_DUPFD_CLOEXEC, 0);
        } while (dup_fd == -1 && errno == EINTR);
        return UniqueFd{dup_fd};
    }

    UniqueFd export_dmabuf_read_sync_file(int dmabuf_fd) noexcept {
#if defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE) && defined(DMA_BUF_SYNC_READ)
        if (dmabuf_fd < 0)
            return UniqueFd{};

        dma_buf_export_sync_file args{};
        args.flags = DMA_BUF_SYNC_READ;
        args.fd = -1;

        if (ioctl_retry(dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &args) != 0)
            return UniqueFd{};

        return UniqueFd{args.fd};
#else
        (void) dmabuf_fd;
        return UniqueFd{};
#endif
    }

    UniqueFd merge_sync_files(int fd_a, int fd_b) noexcept {
#if defined(SYNC_IOC_MERGE)
        if (fd_a < 0 || fd_b < 0)
            return UniqueFd{};

        sync_merge_data merge{};
        std::memcpy(merge.name, "dcapture", sizeof("dcapture"));
        merge.fd2 = fd_b;
        merge.fence = -1;
        merge.flags = 0;
        merge.pad = 0;

        if (ioctl_retry(fd_a, SYNC_IOC_MERGE, &merge) != 0)
            return UniqueFd{};

        return UniqueFd{merge.fence};
#else
        (void) fd_a;
        (void) fd_b;
        return UniqueFd{};
#endif
    }

    UniqueFd export_dmabuf_read_sync_file_multi(const std::vector<UniqueFd>& dmabuf_fds) noexcept {
        PlaneDeduplicator dedup;
        UniqueFd combined;
        bool had_valid_plane = false;

        for (const auto& fd : dmabuf_fds) {
            if (!fd.valid())
                continue;
            had_valid_plane = true;

            if (!dedup.mark_if_new(fd.get()))
                continue;

            UniqueFd exported = export_dmabuf_read_sync_file(fd.get());
            if (!exported.valid())
                return UniqueFd{};

            if (!combined.valid()) {
                combined = std::move(exported);
            } else {
                UniqueFd merged = merge_sync_files(combined.get(), exported.get());
                if (!merged.valid())
                    return UniqueFd{};
                combined = std::move(merged);
            }
        }
        return had_valid_plane ? std::move(combined) : UniqueFd{};
    }

    bool import_dmabuf_read_sync_file(int dmabuf_fd, int sync_fd) noexcept {
#if defined(DMA_BUF_IOCTL_IMPORT_SYNC_FILE) && defined(DMA_BUF_SYNC_READ)
        if (dmabuf_fd < 0 || sync_fd < 0)
            return false;

        dma_buf_import_sync_file args{};
        args.flags = DMA_BUF_SYNC_READ;
        args.fd = sync_fd;

        return ioctl_retry(dmabuf_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &args) == 0;
#else
        (void) dmabuf_fd;
        (void) sync_fd;
        return false;
#endif
    }

    bool wait_sync_file(int sync_fd, int timeout_ms) noexcept {
        if (sync_fd < 0)
            return true;

        pollfd pfd{};
        pfd.fd = sync_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int result = 0;
        do {
            result = ::poll(&pfd, 1, timeout_ms);
        } while (result == -1 && errno == EINTR);

        if (result <= 0)
            return false;
        if ((pfd.revents & POLLNVAL) != 0)
            return false;
        return (pfd.revents & (POLLIN | POLLERR)) != 0;
    }

    EarlyReleaseToken::EarlyReleaseToken(std::vector<UniqueFd> dmabuf_fds,
                                         UniqueFd acquire_sync_fd,
                                         ReturnCallback on_return_buffer,
                                         bool import_sync_on_release,
                                         SyncFailureCallback on_sync_failure,
                                         int fallback_wait_timeout_ms) noexcept
        : dmabuf_fds_(std::move(dmabuf_fds))
        , acquire_sync_fd_(std::move(acquire_sync_fd))
        , on_return_buffer_(std::move(on_return_buffer))
        , on_sync_failure_(std::move(on_sync_failure))
        , import_sync_on_release_(import_sync_on_release)
        , fallback_wait_timeout_ms_(fallback_wait_timeout_ms >= 0 ? fallback_wait_timeout_ms
                                                                 : kDefaultSyncWaitTimeoutMs) {}

    EarlyReleaseToken::~EarlyReleaseToken() noexcept { release(UniqueFd{}); }

    void EarlyReleaseToken::release(UniqueFd release_sync_fd) noexcept {
        if (released_.exchange(true, std::memory_order_acq_rel)) {
            // Already released; release_sync_fd closes automatically when leaving scope.
            return;
        }

        bool safe_to_return = true;
        if (release_sync_fd.valid()) {
            bool all_imported = false;
            if (import_sync_on_release_ && !dmabuf_fds_.empty()) {
                PlaneDeduplicator dedup;
                bool any_valid_plane = false;
                all_imported = true;
                for (const auto& fd : dmabuf_fds_) {
                    if (!fd.valid())
                        continue;
                    any_valid_plane = true;
                    if (!dedup.mark_if_new(fd.get()))
                        continue;
                    if (!import_dmabuf_read_sync_file(fd.get(), release_sync_fd.get())) {
                        all_imported = false;
                    }
                }
                if (!any_valid_plane)
                    all_imported = false;
            }

            if (!all_imported) {
                // If fence could not be imported into every distinct backing dma-buf (or explicit
                // import is disabled), we must verify the consumer fence actually signaled before
                // handing the buffer back to the producer.
                safe_to_return = wait_sync_file(release_sync_fd.get(), fallback_wait_timeout_ms_);
            }
        }

        release_sync_fd.reset();

        ReturnCallback return_cb = std::move(on_return_buffer_);
        SyncFailureCallback failure_cb = std::move(on_sync_failure_);

        if (safe_to_return) {
            if (return_cb) {
                try {
                    return_cb();
                } catch (...) {
                }
            }
        } else {
            sync_failed_.store(true, std::memory_order_release);
            // Do not invoke return_cb: returning an unsynchronized buffer risks producer overwrites
            // while downstream GPU work is still reading it. Notify stream so it can fall back / retire.
            if (failure_cb) {
                try {
                    failure_cb();
                } catch (...) {
                }
            }
        }
    }

    std::function<void(int)> make_early_release_callback(const std::shared_ptr<EarlyReleaseToken>& token) {
        std::weak_ptr<EarlyReleaseToken> weak = token;
        return [weak](int release_sync_fd) noexcept {
            // Adopt fd ownership immediately so it is closed even if token has expired.
            UniqueFd fence{release_sync_fd};
            if (auto active = weak.lock()) {
                active->release(std::move(fence));
            }
        };
    }

} // namespace dcapture::linux_detail
