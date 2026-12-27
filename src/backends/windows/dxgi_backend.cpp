#include "backends/windows/dxgi_backend.hpp"

#include "backends/windows/hybrid_gpu.hpp"
#include "backends/windows/lock_probe.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <utility>
#include <vector>

namespace dcapture::windows {

using Microsoft::WRL::ComPtr;

namespace {

constexpr size_t kDxgiPoolSlots = 4;
constexpr UINT kAcquireTimeoutMs = 0;
constexpr UINT kMaxPointerShapeBytes = 4u * 1024u * 1024u;

struct PointerUpdateResult {
  bool visible_changed = false;
  bool device_lost = false;
  std::string error;
};

struct ScopedReleaseFrame final {
  explicit ScopedReleaseFrame(IDXGIOutputDuplication *dup) noexcept
      : duplication(dup) {}

  ~ScopedReleaseFrame() {
    if (duplication) {
      duplication->ReleaseFrame();
    }
  }

  ScopedReleaseFrame(const ScopedReleaseFrame &) = delete;
  ScopedReleaseFrame &operator=(const ScopedReleaseFrame &) = delete;

  IDXGIOutputDuplication *duplication = nullptr;
};

struct PointerState {
  bool visible = false;
  bool has_shape = false;
  int x = 0;
  int y = 0;
  DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
  std::vector<uint8_t> shape_data;
};

bool is_dxgi_lost_hr(HRESULT hr) noexcept {
  return hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED ||
         hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
         hr == DXGI_ERROR_SESSION_DISCONNECTED;
}

bool needs_rotation(DXGI_MODE_ROTATION rotation) noexcept {
  return rotation == DXGI_MODE_ROTATION_ROTATE90 ||
         rotation == DXGI_MODE_ROTATION_ROTATE180 ||
         rotation == DXGI_MODE_ROTATION_ROTATE270;
}

bool rotate_bgra(const uint8_t *src, int src_w, int src_h,
                 DXGI_MODE_ROTATION rotation, std::vector<uint8_t> &out,
                 int &out_w, int &out_h) {
  if (!src || src_w <= 0 || src_h <= 0 || src_w > kMaxFrameDimension ||
      src_h > kMaxFrameDimension) {
    return false;
  }

  const bool swap_dims = rotation == DXGI_MODE_ROTATION_ROTATE90 ||
                         rotation == DXGI_MODE_ROTATION_ROTATE270;
  out_w = swap_dims ? src_h : src_w;
  out_h = swap_dims ? src_w : src_h;

  const int dst_stride = out_w * 4;
  const auto total = checked_bgra_bytes(out_w, out_h, dst_stride);
  if (!total) {
    return false;
  }
  out.resize(*total);

  const size_t s_stride = static_cast<size_t>(src_w) * 4u;
  const size_t d_stride = static_cast<size_t>(dst_stride);

  if (rotation == DXGI_MODE_ROTATION_IDENTITY ||
      rotation == DXGI_MODE_ROTATION_UNSPECIFIED) {
    std::memcpy(out.data(), src, *total);
    return true;
  }

  for (int dy = 0; dy < out_h; ++dy) {
    uint8_t *dst_row = out.data() + static_cast<size_t>(dy) * d_stride;
    for (int dx = 0; dx < out_w; ++dx) {
      int sx = dx;
      int sy = dy;
      if (rotation == DXGI_MODE_ROTATION_ROTATE90) {
        sx = dy;
        sy = src_h - 1 - dx;
      } else if (rotation == DXGI_MODE_ROTATION_ROTATE180) {
        sx = src_w - 1 - dx;
        sy = src_h - 1 - dy;
      } else if (rotation == DXGI_MODE_ROTATION_ROTATE270) {
        sx = src_w - 1 - dy;
        sy = dx;
      }
      const uint8_t *sp = src + static_cast<size_t>(sy) * s_stride +
                          static_cast<size_t>(sx) * 4u;
      uint8_t *dp = dst_row + static_cast<size_t>(dx) * 4u;
      dp[0] = sp[0];
      dp[1] = sp[1];
      dp[2] = sp[2];
      dp[3] = 0xFFu;
    }
  }
  return true;
}

void blend_dxgi_pointer_bgra(uint8_t *bgra, int width, int height, int stride,
                             const PointerState &ptr) noexcept {
  if (!bgra || !ptr.visible || !ptr.has_shape || ptr.shape_data.empty()) {
    return;
  }
  if (width <= 0 || height <= 0 || stride < width * 4) {
    return;
  }

  const int shape_w = static_cast<int>(ptr.shape_info.Width);
  const int shape_h_raw = static_cast<int>(ptr.shape_info.Height);
  const int shape_h =
      ptr.shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME
          ? (shape_h_raw / 2)
          : shape_h_raw;
  const size_t pitch = static_cast<size_t>(ptr.shape_info.Pitch);

  if (shape_w <= 0 || shape_h <= 0 || pitch == 0) {
    return;
  }

  const int dst_x0 = std::max(0, ptr.x);
  const int dst_y0 = std::max(0, ptr.y);
  const int dst_x1 = std::min(width, ptr.x + shape_w);
  const int dst_y1 = std::min(height, ptr.y + shape_h);
  if (dst_x0 >= dst_x1 || dst_y0 >= dst_y1) {
    return;
  }

  const size_t dst_stride = static_cast<size_t>(stride);

  if (ptr.shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
    const size_t min_bytes = static_cast<size_t>(shape_h) * 2u * pitch;
    if (ptr.shape_data.size() < min_bytes ||
        pitch < static_cast<size_t>((shape_w + 7) / 8)) {
      return;
    }
    const uint8_t *and_plane = ptr.shape_data.data();
    const uint8_t *xor_plane =
        ptr.shape_data.data() + static_cast<size_t>(shape_h) * pitch;

    for (int dy = dst_y0; dy < dst_y1; ++dy) {
      const int sy = dy - ptr.y;
      const uint8_t *and_row = and_plane + static_cast<size_t>(sy) * pitch;
      const uint8_t *xor_row = xor_plane + static_cast<size_t>(sy) * pitch;
      uint8_t *dst_row = bgra + static_cast<size_t>(dy) * dst_stride;

      for (int dx = dst_x0; dx < dst_x1; ++dx) {
        const int sx = dx - ptr.x;
        const uint8_t mask = static_cast<uint8_t>(0x80u >> (sx & 7));
        const bool and_bit = (and_row[sx >> 3] & mask) != 0;
        const bool xor_bit = (xor_row[sx >> 3] & mask) != 0;
        uint8_t *dp = dst_row + static_cast<size_t>(dx) * 4u;

        if (!and_bit && !xor_bit) {
          dp[0] = 0;
          dp[1] = 0;
          dp[2] = 0;
          dp[3] = 0xFFu;
        } else if (!and_bit && xor_bit) {
          dp[0] = 0xFFu;
          dp[1] = 0xFFu;
          dp[2] = 0xFFu;
          dp[3] = 0xFFu;
        } else if (and_bit && xor_bit) {
          dp[0] = static_cast<uint8_t>(0xFFu - dp[0]);
          dp[1] = static_cast<uint8_t>(0xFFu - dp[1]);
          dp[2] = static_cast<uint8_t>(0xFFu - dp[2]);
          dp[3] = 0xFFu;
        }
      }
    }
    return;
  }

  if (ptr.shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR ||
      ptr.shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
    const size_t min_bytes = static_cast<size_t>(shape_h) * pitch;
    if (ptr.shape_data.size() < min_bytes ||
        pitch < static_cast<size_t>(shape_w) * 4u) {
      return;
    }
    const bool masked =
        ptr.shape_info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;

    for (int dy = dst_y0; dy < dst_y1; ++dy) {
      const int sy = dy - ptr.y;
      const uint8_t *src_row =
          ptr.shape_data.data() + static_cast<size_t>(sy) * pitch;
      uint8_t *dst_row = bgra + static_cast<size_t>(dy) * dst_stride;

      for (int dx = dst_x0; dx < dst_x1; ++dx) {
        const int sx = dx - ptr.x;
        const uint8_t *sp = src_row + static_cast<size_t>(sx) * 4u;
        uint8_t *dp = dst_row + static_cast<size_t>(dx) * 4u;

        if (masked) {
          if (sp[3] == 0) {
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = 0xFFu;
          } else {
            dp[0] = static_cast<uint8_t>(dp[0] ^ sp[0]);
            dp[1] = static_cast<uint8_t>(dp[1] ^ sp[1]);
            dp[2] = static_cast<uint8_t>(dp[2] ^ sp[2]);
            dp[3] = 0xFFu;
          }
        } else {
          const uint32_t a = sp[3];
          if (a == 255u) {
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = 0xFFu;
          } else if (a > 0u) {
            const uint32_t inv = 255u - a;
            dp[0] =
                static_cast<uint8_t>((sp[0] * a + dp[0] * inv + 127u) / 255u);
            dp[1] =
                static_cast<uint8_t>((sp[1] * a + dp[1] * inv + 127u) / 255u);
            dp[2] =
                static_cast<uint8_t>((sp[2] * a + dp[2] * inv + 127u) / 255u);
            dp[3] = 0xFFu;
          }
        }
      }
    }
  }
}

std::expected<ComPtr<IDXGIOutput>, std::string>
find_output_for_monitor(HMONITOR monitor, uint64_t *out_adapter_luid) {
  ComPtr<IDXGIFactory1> factory;
  const HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (FAILED(hr) || !factory) {
    return std::unexpected(detail::describe_hr("CreateDXGIFactory1", hr));
  }

  for (UINT adapter_idx = 0;; ++adapter_idx) {
    ComPtr<IDXGIAdapter1> adapter;
    if (factory->EnumAdapters1(adapter_idx, &adapter) == DXGI_ERROR_NOT_FOUND) {
      break;
    }
    if (!adapter) {
      continue;
    }
    DXGI_ADAPTER_DESC1 adapter_desc{};
    if (FAILED(adapter->GetDesc1(&adapter_desc))) {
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
      DXGI_OUTPUT_DESC output_desc{};
      if (SUCCEEDED(output->GetDesc(&output_desc)) &&
          output_desc.Monitor == monitor) {
        if (out_adapter_luid) {
          *out_adapter_luid = luid_to_u64(adapter_desc.AdapterLuid);
        }
        return output;
      }
    }
  }

  return std::unexpected("DXGI output for target monitor was not found");
}

} // namespace

struct DxgiBackend::Impl final {
  ~Impl() { stop(); }

  std::expected<void, std::string> start(const CaptureConfig &cfg);
  void stop() noexcept;
  PollResult poll();

  PointerUpdateResult update_pointer(const DXGI_OUTDUPL_FRAME_INFO &info);
  PollResult publish_processed_bgra(FrameTiming timing);
  PollResult publish_gpu_texture(ID3D11Texture2D &desktop_texture,
                                 DXGI_FORMAT format, int width, int height,
                                 FrameSize target, FrameTiming timing);

  CaptureConfig config{};
  bool started = false;
  bool gpu_output = true;
  bool has_presented = false;
  DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
  uint64_t capture_luid = 0;
  uint64_t sequence = 0;

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGIOutputDuplication> duplication;
  std::shared_ptr<detail::D3d11TexturePool> pool;
  std::shared_ptr<detail::D3d11TexturePool> upload_pool;
  detail::StagingReadback readback;
  detail::D3d11BgraScaler gpu_scaler;
  HybridGpuBridge hybrid_bridge;

  PointerState pointer;
  std::shared_ptr<std::vector<uint8_t>> cached_desktop_bgra;
  int cached_desktop_w = 0;
  int cached_desktop_h = 0;
};

std::expected<void, std::string>
DxgiBackend::Impl::start(const CaptureConfig &cfg) {
  stop();

  if (cfg.kind != SourceKind::Screen) {
    return std::unexpected(
        "DXGI Desktop Duplication only supports screen capture");
  }

  detail::ensure_com_mta();
  config = cfg;
  config.max_fps = clamp_fps(cfg.max_fps);
  gpu_output = cfg.allow_gpu_output;
  has_presented = false;
  rotation = DXGI_MODE_ROTATION_IDENTITY;
  sequence = 0;

  const auto monitor = detail::resolve_monitor(config.source_id);
  if (!monitor) {
    return std::unexpected("target monitor was not found");
  }

  uint64_t output_luid = 0;
  auto found_output = find_output_for_monitor(monitor->handle, &output_luid);
  if (!found_output) {
    return std::unexpected(found_output.error());
  }

  ComPtr<IDXGIOutput> output = std::move(*found_output);
  ComPtr<ID3D11Device> caller_device;
  uint64_t caller_luid = 0;

  if (config.windows.d3d11_device) {
    auto validated =
        detail::validate_caller_d3d11_device(config.windows.d3d11_device);
    if (!validated) {
      return std::unexpected(validated.error());
    }
    caller_device = std::move(*validated);
    caller_luid = query_device_luid(caller_device.Get());
  }

  if (caller_device && caller_luid != 0 && caller_luid == output_luid) {
    device = caller_device;
  } else {
    auto mon_device = detail::create_d3d11_device_for_luid(output_luid);
    if (!mon_device) {
      return std::unexpected(mon_device.error());
    }
    device = std::move(*mon_device);
  }

  device->GetImmediateContext(&context);
  if (!context) {
    stop();
    return std::unexpected(
        "failed to acquire ID3D11DeviceContext for DXGI capture");
  }

  capture_luid = query_device_luid(device.Get());

  ComPtr<IDXGIOutput1> output1;
  HRESULT hr = output.As(&output1);
  if (FAILED(hr) || !output1) {
    stop();
    return std::unexpected(
        detail::describe_hr("QueryInterface(IDXGIOutput1)", hr));
  }

  hr = output1->DuplicateOutput(device.Get(), &duplication);
  if (FAILED(hr) || !duplication) {
    stop();
    return std::unexpected(
        detail::describe_hr("IDXGIOutput1::DuplicateOutput", hr));
  }

  DXGI_OUTDUPL_DESC dupl_desc{};
  duplication->GetDesc(&dupl_desc);
  rotation = dupl_desc.Rotation;

  if (gpu_output && config.windows.enable_hybrid_gpu) {
    const uint64_t desired_luid = config.windows.preferred_adapter_luid != 0
                                      ? config.windows.preferred_adapter_luid
                                      : caller_luid;
    if (desired_luid != 0 && capture_luid != 0 &&
        capture_luid != desired_luid) {
      ComPtr<ID3D11Device> target_dev =
          (caller_device && caller_luid == desired_luid) ? caller_device
                                                         : nullptr;
      auto bridge_ok =
          hybrid_bridge.initialize(device, desired_luid, std::move(target_dev));
      if (!bridge_ok) {
        log_message(LogLevel::Warning,
                    std::format("DxgiBackend: HybridGpuBridge unavailable "
                                "({}); delivering capture GPU",
                                bridge_ok.error()));
      }
    }
  }

  started = true;
  return {};
}

void DxgiBackend::Impl::stop() noexcept {
  duplication.Reset();
  hybrid_bridge.reset();
  gpu_scaler.reset();
  pool.reset();
  upload_pool.reset();
  readback.reset();
  context.Reset();
  device.Reset();
  pointer = {};
  cached_desktop_bgra.reset();
  cached_desktop_w = 0;
  cached_desktop_h = 0;
  capture_luid = 0;
  rotation = DXGI_MODE_ROTATION_IDENTITY;
  has_presented = false;
  started = false;
}

PointerUpdateResult
DxgiBackend::Impl::update_pointer(const DXGI_OUTDUPL_FRAME_INFO &info) {
  PointerUpdateResult result{};
  if (!config.windows.capture_cursor || info.LastMouseUpdateTime.QuadPart == 0) {
    return result;
  }

  const bool was_drawn = pointer.visible && pointer.has_shape;
  const bool prev_visible = pointer.visible;
  const int prev_x = pointer.x;
  const int prev_y = pointer.y;

  const bool next_visible = info.PointerPosition.Visible != FALSE;
  const int next_x = static_cast<int>(info.PointerPosition.Position.x);
  const int next_y = static_cast<int>(info.PointerPosition.Position.y);

  pointer.visible = next_visible;
  pointer.x = next_x;
  pointer.y = next_y;

  bool shape_differs = false;
  if (info.PointerShapeBufferSize > 0) {
    if (info.PointerShapeBufferSize > kMaxPointerShapeBytes) {
      pointer.has_shape = false;
      pointer.shape_data.clear();
      shape_differs = was_drawn;
    } else {
      UINT buf_size = info.PointerShapeBufferSize;
      std::vector<uint8_t> shape_buf(buf_size);
      UINT required = 0;
      DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
      HRESULT hr = duplication->GetFramePointerShape(buf_size, shape_buf.data(),
                                                     &required, &shape_info);
      if (hr == DXGI_ERROR_MORE_DATA && required > buf_size &&
          required <= kMaxPointerShapeBytes) {
        buf_size = required;
        shape_buf.resize(buf_size);
        hr = duplication->GetFramePointerShape(buf_size, shape_buf.data(),
                                               &required, &shape_info);
      }

      if (is_dxgi_lost_hr(hr)) {
        result.device_lost = true;
        result.error = detail::describe_hr("GetFramePointerShape", hr);
        return result;
      }

      if (SUCCEEDED(hr)) {
        shape_buf.resize(std::min<size_t>(required, shape_buf.size()));
        shape_differs = !pointer.has_shape ||
                        pointer.shape_info.Type != shape_info.Type ||
                        pointer.shape_info.Width != shape_info.Width ||
                        pointer.shape_info.Height != shape_info.Height ||
                        pointer.shape_info.Pitch != shape_info.Pitch ||
                        pointer.shape_data != shape_buf;
        pointer.shape_info = shape_info;
        pointer.shape_data = std::move(shape_buf);
        pointer.has_shape = !pointer.shape_data.empty();
      } else {
        // Invalidate obsolete cached shape rather than drawing a stale cursor
        // at the new position.
        shape_differs = pointer.has_shape;
        pointer.has_shape = false;
        pointer.shape_data.clear();
      }
    }
  }

  const bool now_drawn = pointer.visible && pointer.has_shape;
  if (was_drawn != now_drawn) {
    result.visible_changed = true;
  } else if (now_drawn && (prev_visible != next_visible || prev_x != next_x ||
                           prev_y != next_y || shape_differs)) {
    result.visible_changed = true;
  }

  return result;
}

PollResult DxgiBackend::Impl::publish_processed_bgra(FrameTiming timing) {
  const auto &clean_bgra = cached_desktop_bgra;
  const int logical_w = cached_desktop_w;
  const int logical_h = cached_desktop_h;
  const int src_stride = logical_w * 4;
  const auto src_bytes = checked_bgra_bytes(logical_w, logical_h, src_stride);
  if (!src_bytes || !clean_bgra || clean_bgra->size() < *src_bytes) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "DXGI processed buffer size mismatch", false};
  }

  auto working = clean_bgra;
  if (config.windows.capture_cursor && pointer.visible && pointer.has_shape) {
    // Keep the clean desktop intact for pointer-only updates.
    working = readback.acquire_buffer(*src_bytes);
    std::memcpy(working->data(), clean_bgra->data(), *src_bytes);
    blend_dxgi_pointer_bgra(working->data(), logical_w, logical_h, src_stride,
                            pointer);
  }

  const FrameSize target =
      detail::compute_bounded_size(logical_w, logical_h, config.max_size);
  if (target.empty()) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "DXGI bounded target size is empty", false};
  }

  int out_w = logical_w;
  int out_h = logical_h;
  int out_stride = src_stride;

  if (target.width != logical_w || target.height != logical_h) {
    out_w = target.width;
    out_h = target.height;
    out_stride = out_w * 4;
    const auto out_bytes = checked_bgra_bytes(out_w, out_h, out_stride);
    if (!out_bytes) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "DXGI scaled buffer overflow", false};
    }
    auto scaled = readback.acquire_buffer(*out_bytes);
    if (!detail::resample_bgra(working->data(), logical_w, logical_h,
                               src_stride, scaled->data(), out_w, out_h,
                               out_stride)) {
      return PollResult{PollStatus::Failed, std::nullopt,
                        "DXGI BGRA resample failed", false};
    }
    working = std::move(scaled);
  }

  if (!gpu_output) {
    CpuBgraSurface cpu{};
    cpu.data = working->data();
    cpu.stride = out_stride;
    cpu.width = out_w;
    cpu.height = out_h;

    CapturedFrame frame{};
    frame.surface = cpu;
    frame.timing = timing;
    frame.color_space = ColorSpace::Srgb;
    frame.sequence = ++sequence;
    frame.keep_alive = std::move(working);
    return PollResult{PollStatus::Frame, std::move(frame), {}, false};
  }

  ComPtr<ID3D11Device> upload_device =
      hybrid_bridge.active()
          ? ComPtr<ID3D11Device>(hybrid_bridge.target_device())
          : device;
  ComPtr<ID3D11DeviceContext> upload_context;
  upload_device->GetImmediateContext(&upload_context);
  if (!upload_context) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "DXGI failed to obtain upload device context", false};
  }

  if (!upload_pool || upload_pool->device() != upload_device.Get() ||
      upload_pool->width() != out_w || upload_pool->height() != out_h) {
    auto created = detail::D3d11TexturePool::create(upload_device, out_w, out_h,
                                                    DXGI_FORMAT_B8G8R8A8_UNORM,
                                                    kDxgiPoolSlots);
    if (!created) {
      const bool lost = FAILED(upload_device->GetDeviceRemovedReason());
      return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                        std::nullopt, created.error(), false};
    }
    upload_pool = std::move(*created);
  }

  auto lease = upload_pool->acquire();
  if (!lease) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "DXGI upload pool slots busy", false};
  }

  upload_context->UpdateSubresource(lease->texture.Get(), 0, nullptr,
                                    working->data(),
                                    static_cast<UINT>(out_stride), 0);

  D3d11Surface surf{};
  surf.device = lease->device.Get();
  surf.texture = lease->texture.Get();
  surf.adapter_luid = upload_pool->adapter_luid();
  surf.dxgi_format = static_cast<uint32_t>(DXGI_FORMAT_B8G8R8A8_UNORM);
  surf.width = out_w;
  surf.height = out_h;
  surf.content = Rect{0, 0, out_w, out_h};
  surf.is_nv12 = false;

  CapturedFrame frame{};
  frame.surface = surf;
  frame.timing = timing;
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(lease->keep_alive);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

PollResult DxgiBackend::Impl::publish_gpu_texture(
    ID3D11Texture2D &desktop_texture, DXGI_FORMAT format, int width, int height,
    FrameSize target, FrameTiming timing) {
  if (target.width != width || target.height != height) {
    auto scaled =
        gpu_scaler.scale(device, *context.Get(), desktop_texture, width, height,
                         target.width, target.height, format);
    if (!scaled) {
      const bool lost = FAILED(device->GetDeviceRemovedReason());
      return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                        std::nullopt, scaled.error(), false};
    }
    if (!scaled->has_value()) {
      return PollResult{PollStatus::NoFrame, std::nullopt,
                        "DXGI scaler pool slots busy", false};
    }
    auto &scaled_lease = **scaled;
    if (hybrid_bridge.active()) {
      auto bridged = hybrid_bridge.transfer(
          *scaled_lease.texture.Get(), target.width, target.height, format);
      if (!bridged) {
        if (FAILED(device->GetDeviceRemovedReason())) {
          return PollResult{PollStatus::DeviceLost, std::nullopt,
                            bridged.error(), false};
        }
        log_message(LogLevel::Warning,
                    std::format("DxgiBackend: HybridGpuBridge transfer failed "
                                "({}); falling back to capture GPU",
                                bridged.error()));
        hybrid_bridge.reset();
      } else if (!bridged->has_value()) {
        return PollResult{PollStatus::NoFrame, std::nullopt,
                          "DXGI hybrid GPU bridge slots busy", false};
      } else {
        auto &out = **bridged;
        CapturedFrame frame{};
        frame.surface = out.surface;
        frame.timing = timing;
        frame.color_space = ColorSpace::Srgb;
        frame.sequence = ++sequence;
        frame.keep_alive = std::move(out.keep_alive);
        return PollResult{PollStatus::Frame, std::move(frame), {}, false};
      }
    }

    D3d11Surface surf{};
    surf.device = scaled_lease.device.Get();
    surf.texture = scaled_lease.texture.Get();
    surf.adapter_luid = capture_luid;
    surf.dxgi_format = static_cast<uint32_t>(format);
    surf.width = target.width;
    surf.height = target.height;
    surf.content = Rect{0, 0, target.width, target.height};
    surf.is_nv12 = (format == DXGI_FORMAT_NV12);

    CapturedFrame frame{};
    frame.surface = surf;
    frame.timing = timing;
    frame.color_space = ColorSpace::Srgb;
    frame.sequence = ++sequence;
    frame.keep_alive = std::move(scaled_lease.keep_alive);
    return PollResult{PollStatus::Frame, std::move(frame), {}, false};
  }

  if (hybrid_bridge.active()) {
    auto bridged =
        hybrid_bridge.transfer(desktop_texture, width, height, format);
    if (!bridged) {
      if (FAILED(device->GetDeviceRemovedReason())) {
        return PollResult{PollStatus::DeviceLost, std::nullopt, bridged.error(),
                          false};
      }
      log_message(LogLevel::Warning,
                  std::format("DxgiBackend: HybridGpuBridge transfer failed "
                              "({}); falling back to capture GPU",
                              bridged.error()));
      hybrid_bridge.reset();
    } else if (!bridged->has_value()) {
      return PollResult{PollStatus::NoFrame, std::nullopt,
                        "DXGI hybrid GPU bridge slots busy", false};
    } else {
      auto &out = **bridged;
      CapturedFrame frame{};
      frame.surface = out.surface;
      frame.timing = timing;
      frame.color_space = ColorSpace::Srgb;
      frame.sequence = ++sequence;
      frame.keep_alive = std::move(out.keep_alive);
      return PollResult{PollStatus::Frame, std::move(frame), {}, false};
    }
  }

  if (!pool || pool->device() != device.Get() || pool->width() != width ||
      pool->height() != height || pool->format() != format) {
    auto created = detail::D3d11TexturePool::create(device, width, height,
                                                    format, kDxgiPoolSlots);
    if (!created) {
      const bool lost = FAILED(device->GetDeviceRemovedReason());
      return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                        std::nullopt, created.error(), false};
    }
    pool = std::move(*created);
  }

  auto lease = pool->acquire();
  if (!lease) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "DXGI output pool slots busy", false};
  }

  const D3D11_BOX box{
      0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
  context->CopySubresourceRegion(lease->texture.Get(), 0, 0, 0, 0,
                                 &desktop_texture, 0, &box);

  D3d11Surface surf{};
  surf.device = lease->device.Get();
  surf.texture = lease->texture.Get();
  surf.adapter_luid = pool->adapter_luid();
  surf.dxgi_format = static_cast<uint32_t>(format);
  surf.width = width;
  surf.height = height;
  surf.content = Rect{0, 0, width, height};
  surf.is_nv12 = (format == DXGI_FORMAT_NV12);

  CapturedFrame frame{};
  frame.surface = surf;
  frame.timing = timing;
  frame.color_space = ColorSpace::Srgb;
  frame.sequence = ++sequence;
  frame.keep_alive = std::move(lease->keep_alive);
  return PollResult{PollStatus::Frame, std::move(frame), {}, false};
}

PollResult DxgiBackend::Impl::poll() {
  if (!started || !device || !context || !duplication) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "DxgiBackend is not started", false};
  }

  if (is_secure_desktop_active()) {
    return PollResult{PollStatus::SecureDesktop, std::nullopt,
                      "secure desktop active", false};
  }

  const HRESULT removed = device->GetDeviceRemovedReason();
  if (FAILED(removed)) {
    return PollResult{PollStatus::DeviceLost, std::nullopt,
                      detail::describe_hr("GetDeviceRemovedReason", removed),
                      false};
  }

  DXGI_OUTDUPL_FRAME_INFO frame_info{};
  ComPtr<IDXGIResource> desktop_resource;
  const HRESULT hr = duplication->AcquireNextFrame(
      kAcquireTimeoutMs, &frame_info, &desktop_resource);
  if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }
  if (is_dxgi_lost_hr(hr)) {
    return PollResult{PollStatus::DeviceLost, std::nullopt,
                      detail::describe_hr("AcquireNextFrame", hr), false};
  }
  if (FAILED(hr)) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      detail::describe_hr("AcquireNextFrame", hr), false};
  }

  // ReleaseFrame MUST be called before returning from poll() on every path
  // after AcquireNextFrame succeeds.
  const ScopedReleaseFrame release_guard(duplication.Get());
  if (!desktop_resource) {
    return PollResult{PollStatus::Failed, std::nullopt,
                      "AcquireNextFrame returned no resource", false};
  }

  const PointerUpdateResult ptr_update = update_pointer(frame_info);
  if (ptr_update.device_lost) {
    return PollResult{PollStatus::DeviceLost, std::nullopt, ptr_update.error,
                      false};
  }

  const bool desktop_updated = frame_info.LastPresentTime.QuadPart != 0;
  if (desktop_updated) {
    has_presented = true;
  } else if (!has_presented) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }

  const bool composite_pointer =
      config.windows.capture_cursor && pointer.has_shape && pointer.visible;
  if (!desktop_updated &&
      !(config.windows.capture_cursor && ptr_update.visible_changed)) {
    return PollResult{PollStatus::NoFrame, std::nullopt, {}, false};
  }

  ComPtr<ID3D11Texture2D> desktop_texture;
  const HRESULT qi_hr = desktop_resource.As(&desktop_texture);
  if (FAILED(qi_hr) || !desktop_texture) {
    return PollResult{
        PollStatus::Failed, std::nullopt,
        detail::describe_hr("QueryInterface(ID3D11Texture2D)", qi_hr), false};
  }

  D3D11_TEXTURE2D_DESC desc{};
  desktop_texture->GetDesc(&desc);
  const int raw_w = static_cast<int>(desc.Width);
  const int raw_h = static_cast<int>(desc.Height);
  if (raw_w <= 0 || raw_h <= 0 || raw_w > kMaxFrameDimension ||
      raw_h > kMaxFrameDimension) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "DXGI frame dimensions invalid", false};
  }

  FrameTiming timing{};
  timing.arrival_ts_us = detail::qpc_now_us();
  if (desktop_updated) {
    timing.capture_ts_us =
        detail::qpc_ticks_to_us(frame_info.LastPresentTime.QuadPart);
  } else if (frame_info.LastMouseUpdateTime.QuadPart > 0) {
    timing.capture_ts_us =
        detail::qpc_ticks_to_us(frame_info.LastMouseUpdateTime.QuadPart);
  } else {
    timing.capture_ts_us = timing.arrival_ts_us;
  }

  const bool rotated = needs_rotation(rotation);
  const bool need_cpu_pipeline =
      !gpu_output || rotated || composite_pointer || (!desktop_updated);

  if (need_cpu_pipeline) {
    if (desktop_updated || !cached_desktop_bgra) {
      cached_desktop_bgra.reset();
      auto raw_bgra = readback.read_bgra(*device.Get(), *context.Get(),
                                         *desktop_texture.Get(), raw_w, raw_h);
      if (!raw_bgra) {
        const bool lost = FAILED(device->GetDeviceRemovedReason());
        return PollResult{lost ? PollStatus::DeviceLost : PollStatus::Failed,
                          std::nullopt, raw_bgra.error(), false};
      }
      if (rotated) {
        auto rotated_bgra = readback.acquire_buffer((*raw_bgra)->size());
        if (!rotate_bgra((*raw_bgra)->data(), raw_w, raw_h, rotation,
                         *rotated_bgra, cached_desktop_w,
                         cached_desktop_h)) {
          return PollResult{PollStatus::Failed, std::nullopt,
                            "DXGI rotation failed", false};
        }
        cached_desktop_bgra = std::move(rotated_bgra);
      } else {
        cached_desktop_bgra = std::move(*raw_bgra);
        cached_desktop_w = raw_w;
        cached_desktop_h = raw_h;
      }
    }
    return publish_processed_bgra(timing);
  }

  // Pure GPU zero-CPU-copy path (unrotated display, no separate software cursor
  // overlay required).
  cached_desktop_bgra.reset();
  cached_desktop_w = 0;
  cached_desktop_h = 0;

  const FrameSize target =
      detail::compute_bounded_size(raw_w, raw_h, config.max_size);
  if (target.empty()) {
    return PollResult{PollStatus::NoFrame, std::nullopt,
                      "DXGI bounded target size is empty", false};
  }

  return publish_gpu_texture(*desktop_texture.Get(), desc.Format, raw_w, raw_h,
                             target, timing);
}

DxgiBackend::DxgiBackend() : impl_(std::make_unique<Impl>()) {}

DxgiBackend::~DxgiBackend() = default;

std::string_view DxgiBackend::name() const noexcept { return "windows-dxgi"; }

bool DxgiBackend::is_gpu() const noexcept { return impl_->gpu_output; }

std::expected<void, std::string>
DxgiBackend::start(const CaptureConfig &config) {
  return impl_->start(config);
}

void DxgiBackend::stop() noexcept { impl_->stop(); }

PollResult DxgiBackend::poll() { return impl_->poll(); }

} // namespace dcapture::windows
