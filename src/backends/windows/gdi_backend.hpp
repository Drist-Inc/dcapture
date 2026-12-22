#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <memory>

namespace dcapture::windows {

class GdiBackend final : public CaptureBackend {
public:
  GdiBackend();
  ~GdiBackend() override;

  GdiBackend(const GdiBackend &) = delete;
  GdiBackend &operator=(const GdiBackend &) = delete;

  [[nodiscard]] std::string_view name() const noexcept override;
  [[nodiscard]] bool is_gpu() const noexcept override;
  [[nodiscard]] std::expected<void, std::string>
  start(const CaptureConfig &config) override;
  void stop() noexcept override;
  [[nodiscard]] PollResult poll() override;
  [[nodiscard]] bool is_target_hidden() const noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace dcapture::windows
