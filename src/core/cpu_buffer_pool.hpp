#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace dcapture::detail {

    // Each frame gets its own lifetime so a weak reference cannot reacquire recycled pixels.
    class CpuBufferPool final : public std::enable_shared_from_this<CpuBufferPool> {
        using Buffer = std::vector<uint8_t>;

    public:
        explicit CpuBufferPool(size_t slots = 4) { free_.reserve(slots); }

        [[nodiscard]] std::shared_ptr<Buffer> acquire(size_t bytes) {
            std::unique_ptr<Buffer> buffer;
            {
                std::scoped_lock lock(mutex_);
                if (!free_.empty()) {
                    // Readback and scaled output can alternate between two sizes.
                    auto match = std::find_if(free_.begin(), free_.end(),
                                              [bytes](const auto& buf) { return buf->size() == bytes; });
                    if (match != free_.end())
                        std::swap(*match, free_.back());
                    buffer = std::move(free_.back());
                    free_.pop_back();
                }
            }
            if (!buffer)
                buffer = std::make_unique<Buffer>();
            buffer->resize(bytes);
            return std::shared_ptr<Buffer>(buffer.release(), [weak = weak_from_this()](Buffer* ptr) noexcept {
                std::unique_ptr<Buffer> owned(ptr);
                if (auto pool = weak.lock()) {
                    std::scoped_lock lock(pool->mutex_);
                    if (pool->free_.size() < pool->free_.capacity())
                        pool->free_.push_back(std::move(owned));
                }
            });
        }

    private:
        std::mutex mutex_;
        std::vector<std::unique_ptr<Buffer>> free_;
    };

} // namespace dcapture::detail
