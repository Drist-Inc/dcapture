#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <memory>

namespace dcapture::windows {

class WgcBackend final : public CaptureBackend {
public:
  WgcBackend();
  ~WgcBackend() override;

  WgcBackend(const WgcBackend &) = delete;
  WgcBackend &operator=(const WgcBackend &) = delete;

  [[nodiscard]] std::string_view name() const noexcept override;
  [[nodiscard]] bool is_gpu() const noexcept override;
  [[nodiscard]] std::expected<void, std::string>
  start(const CaptureConfig &config) override;
  void stop() noexcept override;
  [[nodiscard]] PollResult poll() override;
  bool wait_for_frame(TimePoint deadline) noexcept override;
  void wake() noexcept override;
  [[nodiscard]] bool is_target_hidden() const noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace dcapture::windows
