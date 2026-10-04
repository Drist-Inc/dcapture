#pragma once

#include <cstdint>
#include <memory>

namespace driscord::media::detail {

class WindowVisibility {
public:
    WindowVisibility();
    ~WindowVisibility();

    WindowVisibility(const WindowVisibility&) = delete;
    WindowVisibility& operator=(const WindowVisibility&) = delete;

    [[nodiscard]] bool hidden(int64_t window_id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
