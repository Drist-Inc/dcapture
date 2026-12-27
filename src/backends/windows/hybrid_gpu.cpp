#include "backends/windows/hybrid_gpu.hpp"

#include "backends/windows/lock_probe.hpp"

#include <d3d10.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <iterator>
#include <utility>

namespace dcapture::windows {

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kKeyedMutexTimeoutMs = 50;

struct HandleGuard final {
  explicit HandleGuard(HANDLE value) noexcept : handle(value) {}

  ~HandleGuard() {
    if (handle && handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }

  HandleGuard(const HandleGuard &) = delete;
  HandleGuard &operator=(const HandleGuard &) = delete;

  HANDLE handle = nullptr;
};

struct MappedSubresourceGuard final {
  MappedSubresourceGuard(ID3D11DeviceContext &ctx, ID3D11Resource &res,
                         UINT subres) noexcept
      : context(ctx), resource(res), subresource(subres) {}

  ~MappedSubresourceGuard() { context.Unmap(&resource, subresource); }

  MappedSubresourceGuard(const MappedSubresourceGuard &) = delete;
  MappedSubresourceGuard &operator=(const MappedSubresourceGuard &) = delete;

  ID3D11DeviceContext &context;
  ID3D11Resource &resource;
  UINT subresource;
};

struct KeyedMutexGuard final {
  KeyedMutexGuard(IDXGIKeyedMutex &mutex, UINT64 release_key) noexcept
      : km(mutex), key(release_key) {}

  ~KeyedMutexGuard() {
    if (armed) {
      km.ReleaseSync(key);
    }
  }

  void set_release_key(UINT64 next_key) noexcept { key = next_key; }

  KeyedMutexGuard(const KeyedMutexGuard &) = delete;
  KeyedMutexGuard &operator=(const KeyedMutexGuard &) = delete;

  IDXGIKeyedMutex &km;
  UINT64 key;
  bool armed = true;
};

void enable_multithread_protection(ID3D11Device &device) noexcept {
  ComPtr<ID3D10Multithread> multithread;
  if (SUCCEEDED(device.QueryInterface(IID_PPV_ARGS(&multithread))) &&
      multithread) {
    multithread->SetMultithreadProtected(TRUE);
  }
}

std::expected<ComPtr<ID3D11Device>, std::string>
create_device_on_adapter(IDXGIAdapter1 *adapter) {
  constexpr D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
  };
  const D3D_DRIVER_TYPE driver_type =
      adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
  ComPtr<ID3D11Device> device;
  HRESULT hr = D3D11CreateDevice(adapter, driver_type, nullptr,
                                 D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 levels, static_cast<UINT>(std::size(levels)),
                                 D3D11_SDK_VERSION, &device, nullptr, nullptr);
  if (FAILED(hr) || !device) {
    hr = D3D11CreateDevice(adapter, driver_type, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                           static_cast<UINT>(std::size(levels)),
                           D3D11_SDK_VERSION, &device, nullptr, nullptr);
  }
  if (FAILED(hr) || !device) {
    return std::unexpected(detail::describe_hr("D3D11CreateDevice", hr));
  }
  enable_multithread_protection(*device.Get());
  return device;
}

} // namespace

uint64_t luid_to_u64(LUID luid) noexcept {
  return (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32) |
         static_cast<uint64_t>(luid.LowPart);
}

uint64_t query_device_luid(ID3D11Device *device) noexcept {
  if (!device) {
    return 0;
  }
  ComPtr<IDXGIDevice> dxgi_device;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) ||
      !dxgi_device) {
    return 0;
  }
  ComPtr<IDXGIAdapter> adapter;
  if (FAILED(dxgi_device->GetAdapter(&adapter)) || !adapter) {
    return 0;
  }
  DXGI_ADAPTER_DESC desc{};
  if (FAILED(adapter->GetDesc(&desc))) {
    return 0;
  }
  return luid_to_u64(desc.AdapterLuid);
}

namespace detail {

std::expected<ComPtr<ID3D11Device>, std::string>
create_d3d11_device_for_luid(uint64_t adapter_luid) {
  if (adapter_luid == 0) {
    return create_device_on_adapter(nullptr);
  }

  ComPtr<IDXGIFactory1> factory;
  const HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (FAILED(hr) || !factory) {
    return std::unexpected(describe_hr("CreateDXGIFactory1", hr));
  }

  for (UINT idx = 0;; ++idx) {
    ComPtr<IDXGIAdapter1> adapter;
    if (factory->EnumAdapters1(idx, &adapter) == DXGI_ERROR_NOT_FOUND) {
      break;
    }
    if (!adapter) {
      continue;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) {
      continue;
    }
    if (luid_to_u64(desc.AdapterLuid) == adapter_luid) {
      return create_device_on_adapter(adapter.Get());
    }
  }

  return std::unexpected(
      std::format("DXGI adapter LUID 0x{:016X} not found", adapter_luid));
}

std::expected<ComPtr<ID3D11Device>, std::string>
create_d3d11_device_for_monitor(HMONITOR monitor,
                                ComPtr<IDXGIOutput> *out_output) {
  if (!monitor) {
    return std::unexpected("monitor handle is null");
  }

  ComPtr<IDXGIFactory1> factory;
  const HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (FAILED(hr) || !factory) {
    return std::unexpected(describe_hr("CreateDXGIFactory1", hr));
  }

  for (UINT adapter_idx = 0;; ++adapter_idx) {
    ComPtr<IDXGIAdapter1> adapter;
    if (factory->EnumAdapters1(adapter_idx, &adapter) == DXGI_ERROR_NOT_FOUND) {
      break;
    }
    if (!adapter) {
      continue;
    }

    for (UINT output_idx = 0;; ++output_idx) {
      ComPtr<IDXGIOutput> output;
      if (adapter->EnumOutputs(output_idx, &output) == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      if (!output) {
        continue;
      }
      DXGI_OUTPUT_DESC desc{};
      if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
        auto device = create_device_on_adapter(adapter.Get());
        if (!device) {
          return std::unexpected(device.error());
        }
        if (out_output) {
          *out_output = std::move(output);
        }
        return device;
      }
    }
  }

  return std::unexpected("no DXGI output found for target monitor");
}

std::expected<ComPtr<ID3D11Device>, std::string>
validate_caller_d3d11_device(void *raw_device) {
  if (!raw_device) {
    return std::unexpected("caller D3D11 device pointer is null");
  }
  auto *unknown = static_cast<IUnknown *>(raw_device);
  ComPtr<ID3D11Device> device;
  HRESULT hr = unknown->QueryInterface(IID_PPV_ARGS(&device));
  if (FAILED(hr) || !device) {
    return std::unexpected(describe_hr("QueryInterface(ID3D11Device)", hr));
  }
  ComPtr<IDXGIDevice> dxgi_device;
  hr = device.As(&dxgi_device);
  if (FAILED(hr) || !dxgi_device) {
    return std::unexpected(describe_hr("QueryInterface(IDXGIDevice)", hr));
  }
  enable_multithread_protection(*device.Get());
  return device;
}

struct D3d11TexturePool::ReleaseToken final {
  std::weak_ptr<D3d11TexturePool> pool;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11Texture2D> texture;
  size_t index = 0;

  ~ReleaseToken() {
    texture.Reset();
    device.Reset();
    if (auto owner = pool.lock()) {
      owner->release_slot(index);
    }
  }
};

D3d11TexturePool::D3d11TexturePool(ComPtr<ID3D11Device> device, uint64_t luid,
                                   int width, int height, DXGI_FORMAT format,
                                   std::vector<ComPtr<ID3D11Texture2D>> slots)
    : device_(std::move(device)), adapter_luid_(luid), width_(width),
      height_(height), format_(format), slots_(std::move(slots)),
      pool_state_(slots_.size()) {}

std::expected<std::shared_ptr<D3d11TexturePool>, std::string>
D3d11TexturePool::create(ComPtr<ID3D11Device> device, int width, int height,
                         DXGI_FORMAT format, size_t slot_count) {
  if (!device) {
    return std::unexpected("D3D11TexturePool device is null");
  }
  if (width <= 0 || height <= 0 || width > kMaxFrameDimension ||
      height > kMaxFrameDimension) {
    return std::unexpected("D3D11TexturePool dimensions out of bounds");
  }
  const size_t clamped = std::clamp<size_t>(slot_count, 1, kMaxSurfaceSlots);

  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = static_cast<UINT>(width);
  desc.Height = static_cast<UINT>(height);
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  desc.CPUAccessFlags = 0;
  desc.MiscFlags = 0;

  std::vector<ComPtr<ID3D11Texture2D>> slots;
  slots.reserve(clamped);
  for (size_t i = 0; i < clamped; ++i) {
    ComPtr<ID3D11Texture2D> texture;
    const HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
    if (FAILED(hr) || !texture) {
      return std::unexpected(describe_hr("CreateTexture2D(pool)", hr));
    }
    slots.push_back(std::move(texture));
  }

  const uint64_t luid = query_device_luid(device.Get());
  return std::shared_ptr<D3d11TexturePool>(new D3d11TexturePool(
      std::move(device), luid, width, height, format, std::move(slots)));
}

std::optional<D3d11TexturePool::Lease> D3d11TexturePool::acquire() {
  std::optional<size_t> index;
  {
    std::scoped_lock lock(mutex_);
    index = pool_state_.acquire();
  }
  if (!index) {
    return std::nullopt;
  }

  std::shared_ptr<ReleaseToken> token;
  try {
    token = std::make_shared<ReleaseToken>();
  } catch (...) {
    release_slot(*index);
    throw;
  }
  // Let retired pools free all unleased textures immediately.
  token->pool = weak_from_this();
  token->device = device_;
  token->texture = slots_[*index];
  token->index = *index;

  Lease lease{};
  lease.device = device_;
  lease.texture = slots_[*index];
  lease.keep_alive = std::move(token);
  return lease;
}

void D3d11TexturePool::release_slot(size_t index) noexcept {
  std::scoped_lock lock(mutex_);
  pool_state_.release(index);
}

std::expected<std::shared_ptr<std::vector<uint8_t>>, std::string>
StagingReadback::read_bgra(ID3D11Device &device, ID3D11DeviceContext &context,
                           ID3D11Texture2D &source, int width, int height) {
  if (width <= 0 || height <= 0 || width > kMaxFrameDimension ||
      height > kMaxFrameDimension) {
    return std::unexpected("StagingReadback dimensions out of bounds");
  }
  const int dst_stride = width * 4;
  const auto total_bytes = checked_bgra_bytes(width, height, dst_stride);
  if (!total_bytes) {
    return std::unexpected("StagingReadback buffer size overflow");
  }

  if (!staging_ || width_ != width || height_ != height) {
    staging_.Reset();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    const HRESULT hr = device.CreateTexture2D(&desc, nullptr, &staging_);
    if (FAILED(hr) || !staging_) {
      return std::unexpected(describe_hr("CreateTexture2D(staging)", hr));
    }
    width_ = width;
    height_ = height;
  }

  const D3D11_BOX box{
      0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
  context.CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, &source, 0, &box);

  auto buffer = acquire_buffer(*total_bytes);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  const HRESULT hr = context.Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr) || !mapped.pData) {
    return std::unexpected(describe_hr("Map(staging)", hr));
  }
  const MappedSubresourceGuard unmap_guard(context, *staging_.Get(), 0);

  if (mapped.RowPitch < static_cast<UINT>(dst_stride)) {
    return std::unexpected(
        "StagingReadback mapped RowPitch smaller than row width");
  }

  const auto *src_bytes = static_cast<const uint8_t *>(mapped.pData);
  uint8_t *dst_bytes = buffer->data();
  const size_t row_bytes = static_cast<size_t>(dst_stride);
  const size_t src_pitch = static_cast<size_t>(mapped.RowPitch);

  if (src_pitch == row_bytes) {
    std::memcpy(dst_bytes, src_bytes, *total_bytes);
    return buffer;
  }
  for (int y = 0; y < height; ++y) {
    std::memcpy(dst_bytes + static_cast<size_t>(y) * row_bytes,
                src_bytes + static_cast<size_t>(y) * src_pitch, row_bytes);
  }

  return buffer;
}

std::shared_ptr<std::vector<uint8_t>>
StagingReadback::acquire_buffer(size_t bytes) {
  if (!buffers_) {
    buffers_ = std::make_shared<dcapture::detail::CpuBufferPool>();
  }
  return buffers_->acquire(bytes);
}

void StagingReadback::reset() noexcept {
  buffers_.reset();
  staging_.Reset();
  width_ = 0;
  height_ = 0;
}

void D3d11BgraScaler::reset() noexcept {
  vp_.Reset();
  vp_enum_.Reset();
  video_context_.Reset();
  video_device_.Reset();
  vp_device_.Reset();
  vp_src_w_ = 0;
  vp_src_h_ = 0;
  vp_dst_w_ = 0;
  vp_dst_h_ = 0;
  vp_interface_unavailable_ = false;
  vp_failed_src_w_ = 0;
  vp_failed_src_h_ = 0;
  vp_failed_dst_w_ = 0;
  vp_failed_dst_h_ = 0;
  output_pool_.reset();
  readback_.reset();
  resample_scratch_.clear();
}

bool D3d11BgraScaler::ensure_video_processor(ID3D11Device &device,
                                             ID3D11DeviceContext &context,
                                             int src_w, int src_h, int dst_w,
                                             int dst_h) {
  if (vp_device_.Get() != &device) {
    vp_.Reset();
    vp_enum_.Reset();
    video_context_.Reset();
    video_device_.Reset();
    vp_device_ = &device;
    vp_interface_unavailable_ = false;
    vp_failed_src_w_ = 0;
    vp_failed_src_h_ = 0;
    vp_failed_dst_w_ = 0;
    vp_failed_dst_h_ = 0;
  }
  if (vp_interface_unavailable_) {
    return false;
  }
  if (vp_failed_src_w_ == src_w && vp_failed_src_h_ == src_h &&
      vp_failed_dst_w_ == dst_w && vp_failed_dst_h_ == dst_h) {
    return false;
  }
  if (vp_ && vp_enum_ && video_device_ && video_context_ &&
      vp_src_w_ == src_w && vp_src_h_ == src_h && vp_dst_w_ == dst_w &&
      vp_dst_h_ == dst_h) {
    return true;
  }

  vp_.Reset();
  vp_enum_.Reset();

  if (!video_device_) {
    if (FAILED(device.QueryInterface(IID_PPV_ARGS(&video_device_))) ||
        !video_device_) {
      vp_interface_unavailable_ = true;
      return false;
    }
  }
  if (!video_context_) {
    if (FAILED(context.QueryInterface(IID_PPV_ARGS(&video_context_))) ||
        !video_context_) {
      vp_interface_unavailable_ = true;
      return false;
    }
  }

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
  content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  content.InputWidth = static_cast<UINT>(src_w);
  content.InputHeight = static_cast<UINT>(src_h);
  content.OutputWidth = static_cast<UINT>(dst_w);
  content.OutputHeight = static_cast<UINT>(dst_h);
  content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

  if (FAILED(
          video_device_->CreateVideoProcessorEnumerator(&content, &vp_enum_)) ||
      !vp_enum_) {
    vp_failed_src_w_ = src_w;
    vp_failed_src_h_ = src_h;
    vp_failed_dst_w_ = dst_w;
    vp_failed_dst_h_ = dst_h;
    return false;
  }
  if (FAILED(video_device_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_)) ||
      !vp_) {
    vp_enum_.Reset();
    vp_failed_src_w_ = src_w;
    vp_failed_src_h_ = src_h;
    vp_failed_dst_w_ = dst_w;
    vp_failed_dst_h_ = dst_h;
    return false;
  }

  vp_src_w_ = src_w;
  vp_src_h_ = src_h;
  vp_dst_w_ = dst_w;
  vp_dst_h_ = dst_h;
  return true;
}

std::expected<std::optional<D3d11TexturePool::Lease>, std::string>
D3d11BgraScaler::scale(ComPtr<ID3D11Device> device,
                       ID3D11DeviceContext &context, ID3D11Texture2D &source,
                       int src_w, int src_h, int dst_w, int dst_h,
                       DXGI_FORMAT format) {
  if (!device) {
    return std::unexpected("D3d11BgraScaler device is null");
  }
  if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 ||
      dst_w > kMaxFrameDimension || dst_h > kMaxFrameDimension) {
    return std::unexpected("D3d11BgraScaler dimensions out of bounds");
  }

  if (!output_pool_ || output_pool_->device() != device.Get() ||
      output_pool_->width() != dst_w || output_pool_->height() != dst_h ||
      output_pool_->format() != format) {
    auto created = D3d11TexturePool::create(device, dst_w, dst_h, format,
                                            kScalerPoolSlots);
    if (!created) {
      return std::unexpected(created.error());
    }
    output_pool_ = std::move(*created);
  }

  auto lease = output_pool_->acquire();
  if (!lease) {
    return std::optional<D3d11TexturePool::Lease>{std::nullopt};
  }

  if (ensure_video_processor(*device.Get(), context, src_w, src_h, dst_w,
                             dst_h)) {
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_desc{};
    in_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    in_desc.Texture2D.MipSlice = 0;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_desc{};
    out_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    out_desc.Texture2D.MipSlice = 0;

    ComPtr<ID3D11VideoProcessorInputView> in_view;
    ComPtr<ID3D11VideoProcessorOutputView> out_view;
    if (SUCCEEDED(video_device_->CreateVideoProcessorInputView(
            &source, vp_enum_.Get(), &in_desc, &in_view)) &&
        SUCCEEDED(video_device_->CreateVideoProcessorOutputView(
            lease->texture.Get(), vp_enum_.Get(), &out_desc, &out_view)) &&
        in_view && out_view) {
      const RECT src_rect{0, 0, src_w, src_h};
      const RECT dst_rect{0, 0, dst_w, dst_h};
      video_context_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE,
                                                        &src_rect);
      video_context_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE,
                                                      &dst_rect);
      video_context_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE,
                                                        &dst_rect);

      D3D11_VIDEO_PROCESSOR_STREAM stream{};
      stream.Enable = TRUE;
      stream.pInputSurface = in_view.Get();

      if (SUCCEEDED(video_context_->VideoProcessorBlt(vp_.Get(), out_view.Get(),
                                                      0, 1, &stream))) {
        return std::optional<D3d11TexturePool::Lease>{std::move(*lease)};
      }
    }
    vp_failed_src_w_ = src_w;
    vp_failed_src_h_ = src_h;
    vp_failed_dst_w_ = dst_w;
    vp_failed_dst_h_ = dst_h;
  }

  // Software staging fallback when hardware VideoProcessor is unavailable or
  // rejected the input surface.
  auto cpu_src =
      readback_.read_bgra(*device.Get(), context, source, src_w, src_h);
  if (!cpu_src) {
    return std::unexpected(cpu_src.error());
  }

  const int dst_stride = dst_w * 4;
  const auto dst_bytes = checked_bgra_bytes(dst_w, dst_h, dst_stride);
  if (!dst_bytes) {
    return std::unexpected("D3d11BgraScaler destination size overflow");
  }
  resample_scratch_.resize(*dst_bytes);
  if (!resample_bgra((*cpu_src)->data(), src_w, src_h, src_w * 4,
                     resample_scratch_.data(), dst_w, dst_h, dst_stride)) {
    return std::unexpected("D3d11BgraScaler CPU fallback resample failed");
  }

  context.UpdateSubresource(lease->texture.Get(), 0, nullptr,
                            resample_scratch_.data(),
                            static_cast<UINT>(dst_stride), 0);
  return std::optional<D3d11TexturePool::Lease>{std::move(*lease)};
}

} // namespace detail

HybridGpuBridge::~HybridGpuBridge() { reset(); }

std::expected<void, std::string>
HybridGpuBridge::initialize(ComPtr<ID3D11Device> source_device,
                            uint64_t target_adapter_luid,
                            ComPtr<ID3D11Device> optional_target_device) {
  reset();
  if (!source_device) {
    return std::unexpected("HybridGpuBridge source device is null");
  }
  if (target_adapter_luid == 0 && !optional_target_device) {
    return std::unexpected(
        "HybridGpuBridge requires target adapter LUID or target device");
  }

  ComPtr<ID3D11Device> target_device = std::move(optional_target_device);
  if (!target_device) {
    auto created = detail::create_d3d11_device_for_luid(target_adapter_luid);
    if (!created) {
      return std::unexpected(created.error());
    }
    target_device = std::move(*created);
  }

  const uint64_t src_luid = query_device_luid(source_device.Get());
  const uint64_t dst_luid = query_device_luid(target_device.Get());
  if (dst_luid == 0) {
    return std::unexpected(
        "HybridGpuBridge failed to query target adapter LUID");
  }

  ComPtr<ID3D11DeviceContext> src_ctx;
  source_device->GetImmediateContext(&src_ctx);
  ComPtr<ID3D11DeviceContext> dst_ctx;
  target_device->GetImmediateContext(&dst_ctx);
  if (!src_ctx || !dst_ctx) {
    return std::unexpected(
        "HybridGpuBridge failed to obtain immediate contexts");
  }

  source_device_ = std::move(source_device);
  source_context_ = std::move(src_ctx);
  target_device_ = std::move(target_device);
  target_context_ = std::move(dst_ctx);
  source_luid_ = src_luid;
  target_luid_ = dst_luid;
  mode_ = Mode::Uninitialized;
  shared_handle_probed_failed_ = false;
  return {};
}

void HybridGpuBridge::reset() noexcept {
  shared_slots_.clear();
  staging_slots_.clear();
  target_pool_.reset();
  source_context_.Reset();
  source_device_.Reset();
  target_context_.Reset();
  target_device_.Reset();
  source_luid_ = 0;
  target_luid_ = 0;
  configured_width_ = 0;
  configured_height_ = 0;
  configured_format_ = DXGI_FORMAT_UNKNOWN;
  shared_cursor_ = 0;
  staging_cursor_ = 0;
  mode_ = Mode::Uninitialized;
  shared_handle_probed_failed_ = false;
}

bool HybridGpuBridge::try_init_shared_slots(int width, int height,
                                            DXGI_FORMAT format) {
  ComPtr<ID3D11Device1> target_device1;
  if (FAILED(target_device_.As(&target_device1)) || !target_device1) {
    return false;
  }

  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = static_cast<UINT>(width);
  desc.Height = static_cast<UINT>(height);
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  desc.CPUAccessFlags = 0;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                   D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

  std::vector<SharedSlot> slots;
  slots.reserve(kSharedSlots);
  for (size_t i = 0; i < kSharedSlots; ++i) {
    SharedSlot slot{};
    if (FAILED(source_device_->CreateTexture2D(&desc, nullptr,
                                               &slot.src_texture)) ||
        !slot.src_texture) {
      return false;
    }
    if (FAILED(slot.src_texture.As(&slot.src_mutex)) || !slot.src_mutex) {
      return false;
    }
    ComPtr<IDXGIResource1> dxgi_res;
    if (FAILED(slot.src_texture.As(&dxgi_res)) || !dxgi_res) {
      return false;
    }
    HANDLE raw_handle = nullptr;
    if (FAILED(dxgi_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ,
                                            nullptr, &raw_handle)) ||
        !raw_handle) {
      return false;
    }
    const HandleGuard handle_guard(raw_handle);

    if (FAILED(target_device1->OpenSharedResource1(
            raw_handle, IID_PPV_ARGS(&slot.dst_texture))) ||
        !slot.dst_texture) {
      return false;
    }
    if (FAILED(slot.dst_texture.As(&slot.dst_mutex)) || !slot.dst_mutex) {
      return false;
    }
    slots.push_back(std::move(slot));
  }

  shared_slots_ = std::move(slots);
  shared_cursor_ = 0;
  mode_ = Mode::SharedNtHandle;
  return true;
}

std::expected<void, std::string>
HybridGpuBridge::init_staging_slots(int width, int height, DXGI_FORMAT format) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = static_cast<UINT>(width);
  desc.Height = static_cast<UINT>(height);
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;

  std::vector<ComPtr<ID3D11Texture2D>> slots;
  slots.reserve(kStagingSlots);
  for (size_t i = 0; i < kStagingSlots; ++i) {
    ComPtr<ID3D11Texture2D> staging;
    const HRESULT hr =
        source_device_->CreateTexture2D(&desc, nullptr, &staging);
    if (FAILED(hr) || !staging) {
      return std::unexpected(
          detail::describe_hr("CreateTexture2D(hybrid staging)", hr));
    }
    slots.push_back(std::move(staging));
  }

  staging_slots_ = std::move(slots);
  staging_cursor_ = 0;
  mode_ = Mode::StagingCopy;
  return {};
}

std::expected<void, std::string>
HybridGpuBridge::ensure_resources(int width, int height, DXGI_FORMAT format) {
  if (configured_width_ == width && configured_height_ == height &&
      configured_format_ == format && target_pool_ &&
      mode_ != Mode::Uninitialized) {
    return {};
  }

  shared_slots_.clear();
  staging_slots_.clear();
  target_pool_.reset();
  mode_ = Mode::Uninitialized;

  auto pool = detail::D3d11TexturePool::create(target_device_, width, height,
                                               format, kTargetOutputSlots);
  if (!pool) {
    return std::unexpected(pool.error());
  }

  if (!shared_handle_probed_failed_ &&
      try_init_shared_slots(width, height, format)) {
    target_pool_ = std::move(*pool);
    configured_width_ = width;
    configured_height_ = height;
    configured_format_ = format;
    log_message(LogLevel::Info,
                std::format("HybridGpuBridge: using NT shared handle transfer "
                            "(0x{:016X} -> 0x{:016X})",
                            source_luid_, target_luid_));
    return {};
  }

  shared_handle_probed_failed_ = true;
  auto staging_ok = init_staging_slots(width, height, format);
  if (!staging_ok) {
    return std::unexpected(staging_ok.error());
  }

  target_pool_ = std::move(*pool);
  configured_width_ = width;
  configured_height_ = height;
  configured_format_ = format;
  log_message(LogLevel::Info,
              std::format("HybridGpuBridge: using double-buffered staging "
                          "transfer (0x{:016X} -> 0x{:016X})",
                          source_luid_, target_luid_));
  return {};
}

std::expected<std::optional<HybridGpuBridge::TransferOutput>, std::string>
HybridGpuBridge::transfer_via_shared(ID3D11Texture2D &source_texture, int width,
                                     int height, DXGI_FORMAT format) {
  auto lease = target_pool_->acquire();
  if (!lease) {
    return std::optional<TransferOutput>{std::nullopt};
  }

  SharedSlot &slot = shared_slots_[shared_cursor_];
  shared_cursor_ = (shared_cursor_ + 1) % shared_slots_.size();

  HRESULT hr = slot.src_mutex->AcquireSync(0, kKeyedMutexTimeoutMs);
  if (FAILED(hr) || hr == WAIT_TIMEOUT || hr == WAIT_ABANDONED) {
    return std::unexpected(
        detail::describe_hr("HybridGpuBridge source AcquireSync", hr));
  }
  {
    KeyedMutexGuard src_guard(*slot.src_mutex.Get(), 0);
    const D3D11_BOX box{
        0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
    source_context_->CopySubresourceRegion(slot.src_texture.Get(), 0, 0, 0, 0,
                                           &source_texture, 0, &box);
    src_guard.set_release_key(1);
  }

  hr = slot.dst_mutex->AcquireSync(1, kKeyedMutexTimeoutMs);
  if (FAILED(hr) || hr == WAIT_TIMEOUT || hr == WAIT_ABANDONED) {
    return std::unexpected(
        detail::describe_hr("HybridGpuBridge target AcquireSync", hr));
  }
  {
    const KeyedMutexGuard dst_guard(*slot.dst_mutex.Get(), 0);
    const D3D11_BOX box{
        0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
    target_context_->CopySubresourceRegion(lease->texture.Get(), 0, 0, 0, 0,
                                           slot.dst_texture.Get(), 0, &box);
  }

  TransferOutput output{};
  output.surface.device = lease->device.Get();
  output.surface.texture = lease->texture.Get();
  output.surface.adapter_luid = target_luid_;
  output.surface.dxgi_format = static_cast<uint32_t>(format);
  output.surface.width = width;
  output.surface.height = height;
  output.surface.content = Rect{0, 0, width, height};
  output.surface.is_nv12 = (format == DXGI_FORMAT_NV12);
  output.keep_alive = std::move(lease->keep_alive);
  return std::optional<TransferOutput>{std::move(output)};
}

std::expected<std::optional<HybridGpuBridge::TransferOutput>, std::string>
HybridGpuBridge::transfer_via_staging(ID3D11Texture2D &source_texture,
                                      int width, int height,
                                      DXGI_FORMAT format) {
  auto lease = target_pool_->acquire();
  if (!lease) {
    return std::optional<TransferOutput>{std::nullopt};
  }

  ID3D11Texture2D *staging = staging_slots_[staging_cursor_].Get();
  staging_cursor_ = (staging_cursor_ + 1) % staging_slots_.size();

  const D3D11_BOX box{
      0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
  source_context_->CopySubresourceRegion(staging, 0, 0, 0, 0, &source_texture,
                                         0, &box);

  D3D11_MAPPED_SUBRESOURCE mapped{};
  const HRESULT hr =
      source_context_->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
  if (FAILED(hr) || !mapped.pData) {
    return std::unexpected(
        detail::describe_hr("HybridGpuBridge Map(staging)", hr));
  }
  {
    const MappedSubresourceGuard unmap_guard(*source_context_.Get(), *staging,
                                             0);
    if (mapped.RowPitch < static_cast<UINT>(width) * 4u) {
      return std::unexpected(
          "HybridGpuBridge mapped RowPitch smaller than row width");
    }
    target_context_->UpdateSubresource(lease->texture.Get(), 0, nullptr,
                                       mapped.pData, mapped.RowPitch, 0);
  }

  TransferOutput output{};
  output.surface.device = lease->device.Get();
  output.surface.texture = lease->texture.Get();
  output.surface.adapter_luid = target_luid_;
  output.surface.dxgi_format = static_cast<uint32_t>(format);
  output.surface.width = width;
  output.surface.height = height;
  output.surface.content = Rect{0, 0, width, height};
  output.surface.is_nv12 = (format == DXGI_FORMAT_NV12);
  output.keep_alive = std::move(lease->keep_alive);
  return std::optional<TransferOutput>{std::move(output)};
}

std::expected<std::optional<HybridGpuBridge::TransferOutput>, std::string>
HybridGpuBridge::transfer(ID3D11Texture2D &source_texture, int width,
                          int height, DXGI_FORMAT format) {
  if (!source_device_ || !target_device_) {
    return std::unexpected("HybridGpuBridge is not initialized");
  }
  if (width <= 0 || height <= 0 || width > kMaxFrameDimension ||
      height > kMaxFrameDimension) {
    return std::unexpected("HybridGpuBridge transfer dimensions out of bounds");
  }

  auto ready = ensure_resources(width, height, format);
  if (!ready) {
    return std::unexpected(ready.error());
  }

  switch (mode_) {
  case Mode::SharedNtHandle: {
    auto result = transfer_via_shared(source_texture, width, height, format);
    if (result) {
      return result;
    }
    log_message(LogLevel::Warning,
                std::format("HybridGpuBridge shared handle transfer failed "
                            "({}); switching to staging copy",
                            result.error()));
    shared_handle_probed_failed_ = true;
    shared_slots_.clear();
    auto staging_ok = init_staging_slots(width, height, format);
    if (!staging_ok) {
      return std::unexpected(staging_ok.error());
    }
    return transfer_via_staging(source_texture, width, height, format);
  }
  case Mode::StagingCopy:
    return transfer_via_staging(source_texture, width, height, format);
  case Mode::Uninitialized:
    return std::unexpected("HybridGpuBridge mode is uninitialized");
  }

  log_message(LogLevel::Error, std::format("HybridGpuBridge invalid mode {}",
                                           static_cast<int>(mode_)));
  return std::unexpected("HybridGpuBridge invalid mode");
}

} // namespace dcapture::windows
