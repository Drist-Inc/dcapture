#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "core/cpu_buffer_pool.hpp"
#include "dcapture/frame.hpp"
#include "dcapture/pacing.hpp"
#include "dcapture/types.hpp"

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace dcapture::windows {

[[nodiscard]] uint64_t luid_to_u64(LUID luid) noexcept;
[[nodiscard]] uint64_t query_device_luid(ID3D11Device *device) noexcept;

namespace detail {

[[nodiscard]] std::expected<Microsoft::WRL::ComPtr<ID3D11Device>, std::string>
create_d3d11_device_for_luid(uint64_t adapter_luid);

[[nodiscard]] std::expected<Microsoft::WRL::ComPtr<ID3D11Device>, std::string>
create_d3d11_device_for_monitor(
    HMONITOR monitor,
    Microsoft::WRL::ComPtr<IDXGIOutput> *out_output = nullptr);

[[nodiscard]] std::expected<Microsoft::WRL::ComPtr<ID3D11Device>, std::string>
validate_caller_d3d11_device(void *raw_device);

// Thread-safe bounded D3D11 texture pool whose leased slots can safely outlive
// the backend.
class D3d11TexturePool final
    : public std::enable_shared_from_this<D3d11TexturePool> {
public:
  struct Lease {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    std::shared_ptr<const void> keep_alive;
  };

  static std::expected<std::shared_ptr<D3d11TexturePool>, std::string>
  create(Microsoft::WRL::ComPtr<ID3D11Device> device, int width, int height,
         DXGI_FORMAT format, size_t slot_count);

  [[nodiscard]] ID3D11Device *device() const noexcept { return device_.Get(); }
  [[nodiscard]] int width() const noexcept { return width_; }
  [[nodiscard]] int height() const noexcept { return height_; }
  [[nodiscard]] DXGI_FORMAT format() const noexcept { return format_; }
  [[nodiscard]] uint64_t adapter_luid() const noexcept { return adapter_luid_; }

  [[nodiscard]] std::optional<Lease> acquire();

private:
  struct ReleaseToken;

  D3d11TexturePool(Microsoft::WRL::ComPtr<ID3D11Device> device, uint64_t luid,
                   int width, int height, DXGI_FORMAT format,
                   std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> slots);

  void release_slot(size_t index) noexcept;

  Microsoft::WRL::ComPtr<ID3D11Device> device_;
  uint64_t adapter_luid_ = 0;
  int width_ = 0;
  int height_ = 0;
  DXGI_FORMAT format_ = DXGI_FORMAT_B8G8R8A8_UNORM;
  std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> slots_;
  std::mutex mutex_;
  SlotPoolState pool_state_;
};

// Reusable staging texture reader for GPU -> CPU BGRA readback.
class StagingReadback final {
public:
  StagingReadback() = default;
  ~StagingReadback() = default;

  StagingReadback(const StagingReadback &) = delete;
  StagingReadback &operator=(const StagingReadback &) = delete;

  [[nodiscard]] std::expected<std::shared_ptr<std::vector<uint8_t>>,
                              std::string>
  read_bgra(ID3D11Device &device, ID3D11DeviceContext &context,
            ID3D11Texture2D &source, int width, int height);

  [[nodiscard]] std::shared_ptr<std::vector<uint8_t>> acquire_buffer(size_t bytes);
  void reset() noexcept;

private:
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
  std::shared_ptr<dcapture::detail::CpuBufferPool> buffers_;
  int width_ = 0;
  int height_ = 0;
};

// Scales a BGRA ID3D11Texture2D to bounded dimensions on the GPU via
// ID3D11VideoProcessor, falling back cleanly to staging readback + bilinear
// resample + UpdateSubresource if ID3D11VideoDevice is unavailable on the
// adapter.
class D3d11BgraScaler final {
public:
  D3d11BgraScaler() = default;
  ~D3d11BgraScaler() { reset(); }

  D3d11BgraScaler(const D3d11BgraScaler &) = delete;
  D3d11BgraScaler &operator=(const D3d11BgraScaler &) = delete;

  // Returns std::nullopt when all output pool slots are currently busy.
  [[nodiscard]] std::expected<std::optional<D3d11TexturePool::Lease>,
                              std::string>
  scale(Microsoft::WRL::ComPtr<ID3D11Device> device,
        ID3D11DeviceContext &context, ID3D11Texture2D &source, int src_w,
        int src_h, int dst_w, int dst_h,
        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM);

  void reset() noexcept;

private:
  [[nodiscard]] bool ensure_video_processor(ID3D11Device &device,
                                            ID3D11DeviceContext &context,
                                            int src_w, int src_h, int dst_w,
                                            int dst_h);

  static constexpr size_t kScalerPoolSlots = 4;

  Microsoft::WRL::ComPtr<ID3D11Device> vp_device_;
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_device_;
  Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
  Microsoft::WRL::ComPtr<ID3D11VideoProcessor> vp_;
  int vp_src_w_ = 0;
  int vp_src_h_ = 0;
  int vp_dst_w_ = 0;
  int vp_dst_h_ = 0;
  bool vp_interface_unavailable_ = false;
  int vp_failed_src_w_ = 0;
  int vp_failed_src_h_ = 0;
  int vp_failed_dst_w_ = 0;
  int vp_failed_dst_h_ = 0;

  std::shared_ptr<D3d11TexturePool> output_pool_;
  StagingReadback readback_;
  std::vector<uint8_t> resample_scratch_;
};

} // namespace detail

// Transfers BGRA textures from a capture ID3D11Device to a target ID3D11Device
// on another adapter LUID. Attempts NT shared handle + OpenSharedResource1
// first, falling back cleanly to bounded double-buffered staging texture
// transfer across adapters.
class HybridGpuBridge final {
public:
  enum class Mode : uint8_t {
    Uninitialized,
    SharedNtHandle,
    StagingCopy,
  };

  struct TransferOutput {
    D3d11Surface surface{};
    std::shared_ptr<const void> keep_alive;
  };

  HybridGpuBridge() = default;
  ~HybridGpuBridge();

  HybridGpuBridge(const HybridGpuBridge &) = delete;
  HybridGpuBridge &operator=(const HybridGpuBridge &) = delete;

  [[nodiscard]] std::expected<void, std::string> initialize(
      Microsoft::WRL::ComPtr<ID3D11Device> source_device,
      uint64_t target_adapter_luid,
      Microsoft::WRL::ComPtr<ID3D11Device> optional_target_device = nullptr);

  void reset() noexcept;

  [[nodiscard]] bool active() const noexcept {
    return target_device_ != nullptr;
  }
  [[nodiscard]] Mode mode() const noexcept { return mode_; }
  [[nodiscard]] uint64_t source_luid() const noexcept { return source_luid_; }
  [[nodiscard]] uint64_t target_luid() const noexcept { return target_luid_; }
  [[nodiscard]] ID3D11Device *target_device() const noexcept {
    return target_device_.Get();
  }

  // Returns std::nullopt when all target output pool slots are currently busy
  // (backpressure).
  [[nodiscard]] std::expected<std::optional<TransferOutput>, std::string>
  transfer(ID3D11Texture2D &source_texture, int width, int height,
           DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM);

private:
  struct SharedSlot {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_texture;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> src_mutex;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_texture;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> dst_mutex;
  };

  [[nodiscard]] std::expected<void, std::string>
  ensure_resources(int width, int height, DXGI_FORMAT format);
  [[nodiscard]] bool try_init_shared_slots(int width, int height,
                                           DXGI_FORMAT format);
  [[nodiscard]] std::expected<void, std::string>
  init_staging_slots(int width, int height, DXGI_FORMAT format);
  [[nodiscard]] std::expected<std::optional<TransferOutput>, std::string>
  transfer_via_shared(ID3D11Texture2D &source_texture, int width, int height,
                      DXGI_FORMAT format);
  [[nodiscard]] std::expected<std::optional<TransferOutput>, std::string>
  transfer_via_staging(ID3D11Texture2D &source_texture, int width, int height,
                       DXGI_FORMAT format);

  static constexpr size_t kSharedSlots = 2;
  static constexpr size_t kStagingSlots = 2;
  static constexpr size_t kTargetOutputSlots = 4;

  Microsoft::WRL::ComPtr<ID3D11Device> source_device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> source_context_;
  Microsoft::WRL::ComPtr<ID3D11Device> target_device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> target_context_;

  uint64_t source_luid_ = 0;
  uint64_t target_luid_ = 0;
  Mode mode_ = Mode::Uninitialized;
  bool shared_handle_probed_failed_ = false;

  int configured_width_ = 0;
  int configured_height_ = 0;
  DXGI_FORMAT configured_format_ = DXGI_FORMAT_UNKNOWN;

  std::vector<SharedSlot> shared_slots_;
  size_t shared_cursor_ = 0;

  std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> staging_slots_;
  size_t staging_cursor_ = 0;

  std::shared_ptr<detail::D3d11TexturePool> target_pool_;
};

} // namespace dcapture::windows
