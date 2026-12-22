#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <memory>

namespace dcapture::windows {

class DxgiBackend final : public CaptureBackend {
public:
  DxgiBackend();
  ~DxgiBackend() override;

  DxgiBackend(const DxgiBackend &) = delete;
  DxgiBackend &operator=(const DxgiBackend &) = delete;

  [[nodiscard]] std::string_view name() const noexcept override;
  [[nodiscard]] bool is_gpu() const noexcept override;
  [[nodiscard]] std::expected<void, std::string>
  start(const CaptureConfig &config) override;
  void stop() noexcept override;
  [[nodiscard]] PollResult poll() override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace dcapture::windows
