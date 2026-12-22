#include "dcapture/types.hpp"

#include <memory>
#include <mutex>
#include <utility>

namespace dcapture {
    namespace {

        std::mutex& log_mutex() {
            static std::mutex mutex;
            return mutex;
        }

        std::shared_ptr<const LogCallback>& current_callback() {
            static std::shared_ptr<const LogCallback> callback;
            return callback;
        }

    } // namespace

    void set_log_callback(LogCallback callback) {
        // Construct and destroy user-controlled std::function targets outside the global lock.
        std::shared_ptr<const LogCallback> next;
        if (callback)
            next = std::make_shared<const LogCallback>(std::move(callback));

        std::shared_ptr<const LogCallback> previous;
        {
            std::scoped_lock lock(log_mutex());
            previous = std::exchange(current_callback(), std::move(next));
        }
    }

    void log_message(LogLevel level, std::string_view message) {
        std::shared_ptr<const LogCallback> callback;
        {
            std::scoped_lock lock(log_mutex());
            callback = current_callback();
        }
        if (callback && *callback)
            (*callback)(level, message);
    }

} // namespace dcapture
