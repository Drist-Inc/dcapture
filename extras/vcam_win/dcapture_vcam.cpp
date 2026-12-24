// Standalone Windows DirectShow Virtual Camera COM Source Filter for dcapture.
// Reads bottom-up BGR24 frames from shared memory written by dcapture::VirtualCameraSink.
// Zero dependency on DirectShow BaseClasses.

#ifndef NOMINMAX
#    define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <dshow.h>
#include <amvideo.h>
#include <initguid.h>
#include <olectl.h>
#include <strmif.h>
#include <uuids.h>
#include <vfwmsgs.h>

#include "dcapture/virtual_camera.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace {

    // {D4C7A91E-8B2F-4E3A-9C51-7F2B6A4E108D}
    // Must match dcapture::kWindowsVirtualCameraClsid.
    const CLSID kClsidDCaptureVirtualCam = {
        0xd4c7a91e,
        0x8b2f,
        0x4e3a,
        {0x9c, 0x51, 0x7f, 0x2b, 0x6a, 0x4e, 0x10, 0x8d},
    };

    constexpr wchar_t kFilterName[] = L"DCapture Virtual Cam";
    constexpr wchar_t kPinName[] = L"Capture";
    constexpr wchar_t kShmName[] = L"Local\\DCaptureVirtualCamFrame_v1";
    constexpr wchar_t kClsidStr[] = L"{D4C7A91E-8B2F-4E3A-9C51-7F2B6A4E108D}";

    constexpr LONG kMinDim = 2;
    constexpr LONG kMaxDim = 4096;
    constexpr uint64_t kMaxShmPayloadBytes = 64ULL * 1024ULL * 1024ULL;
    constexpr LONG kDefaultWidth = 720;
    constexpr LONG kDefaultHeight = 576;
    constexpr REFERENCE_TIME kDefaultAvgTimePerFrame = 400000; // 25 fps in 100ns units
    constexpr REFERENCE_TIME kMinFrameInterval = 166667; // 60 fps
    constexpr REFERENCE_TIME kMaxFrameInterval = 10000000; // 1 fps

    static_assert(alignof(dcapture::VirtualCameraSharedHeader) >= std::atomic_ref<uint64_t>::required_alignment);
    static_assert((offsetof(dcapture::VirtualCameraSharedHeader, seq) % std::atomic_ref<uint64_t>::required_alignment) == 0);
    static_assert((offsetof(dcapture::VirtualCameraSharedHeader, active) % std::atomic_ref<uint32_t>::required_alignment) == 0);
#if defined(_WIN64) || defined(__x86_64__) || defined(__aarch64__)
    static_assert(std::atomic_ref<uint64_t>::is_always_lock_free);
    static_assert(std::atomic_ref<uint32_t>::is_always_lock_free);
#endif

    HMODULE g_module = nullptr;
    std::atomic<LONG> g_dll_refs{0};

    template <typename T>
    class ComReleaseGuard {
    public:
        explicit ComReleaseGuard(T* ptr = nullptr) noexcept : ptr_(ptr) {}
        ~ComReleaseGuard() { reset(); }

        ComReleaseGuard(const ComReleaseGuard&) = delete;
        ComReleaseGuard& operator=(const ComReleaseGuard&) = delete;

        T* get() const noexcept { return ptr_; }
        T* operator->() const noexcept { return ptr_; }
        explicit operator bool() const noexcept { return ptr_ != nullptr; }

        T* release() noexcept {
            T* out = ptr_;
            ptr_ = nullptr;
            return out;
        }

        void reset(T* next = nullptr) noexcept {
            if (ptr_)
                ptr_->Release();
            ptr_ = next;
        }

    private:
        T* ptr_ = nullptr;
    };

    [[nodiscard]] uint64_t atomic_load_u64_acquire(const uint64_t* ptr) noexcept {
        return std::atomic_ref<uint64_t>(*const_cast<uint64_t*>(ptr)).load(std::memory_order_acquire);
    }

    [[nodiscard]] uint32_t atomic_load_u32_acquire(const uint32_t* ptr) noexcept {
        return std::atomic_ref<uint32_t>(*const_cast<uint32_t*>(ptr)).load(std::memory_order_acquire);
    }

    [[nodiscard]] bool compute_rgb24_layout(LONG width, LONG height, uint32_t& stride_out, LONG& size_out) noexcept {
        if (width < kMinDim || width > kMaxDim || height < kMinDim || height > kMaxDim)
            return false;
        const uint64_t row_bytes = static_cast<uint64_t>(width) * 3ULL;
        const uint64_t stride64 = (row_bytes + 3ULL) & ~3ULL;
        const uint64_t total64 = stride64 * static_cast<uint64_t>(height);
        if (stride64 > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())
            || total64 == 0
            || total64 > static_cast<uint64_t>(std::numeric_limits<LONG>::max())) {
            return false;
        }
        stride_out = static_cast<uint32_t>(stride64);
        size_out = static_cast<LONG>(total64);
        return true;
    }

    [[nodiscard]] bool read_shm_header_snapshot(const uint8_t* view, dcapture::VirtualCameraSharedHeader& out) noexcept {
        const auto* hdr = reinterpret_cast<const dcapture::VirtualCameraSharedHeader*>(view);
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint64_t seq1 = atomic_load_u64_acquire(&hdr->seq);
            if ((seq1 & 1u) != 0)
                continue;
            std::memcpy(&out, view, sizeof(out));
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t seq2 = atomic_load_u64_acquire(&hdr->seq);
            if (seq1 == seq2 && (seq2 & 1u) == 0)
                return true;
        }
        return false;
    }

    [[nodiscard]] bool validate_shm_header(const dcapture::VirtualCameraSharedHeader& hdr,
                                           uint64_t& payload_bytes_out,
                                           uint64_t& total_bytes_out) noexcept {
        if (hdr.magic != dcapture::kVirtualCameraShmMagic || hdr.version != dcapture::kVirtualCameraShmVersion)
            return false;
        if (hdr.active == 0 || hdr.pix_fmt != static_cast<uint32_t>(dcapture::VirtualCameraPixelFormat::Bgr24))
            return false;
        if (hdr.width < static_cast<uint32_t>(kMinDim) || hdr.height < static_cast<uint32_t>(kMinDim)
            || hdr.width > static_cast<uint32_t>(kMaxDim) || hdr.height > static_cast<uint32_t>(kMaxDim)) {
            return false;
        }
        const uint64_t min_stride = static_cast<uint64_t>(hdr.width) * 3ULL;
        if (static_cast<uint64_t>(hdr.stride) < min_stride)
            return false;
        const uint64_t payload = static_cast<uint64_t>(hdr.stride) * static_cast<uint64_t>(hdr.height);
        if (payload == 0 || payload > kMaxShmPayloadBytes)
            return false;
        if (payload > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) - sizeof(dcapture::VirtualCameraSharedHeader))
            return false;
        payload_bytes_out = payload;
        total_bytes_out = sizeof(dcapture::VirtualCameraSharedHeader) + payload;
        return true;
    }

    [[nodiscard]] HRESULT init_rgb24_media_type(AM_MEDIA_TYPE* mt,
                                                LONG width,
                                                LONG height,
                                                REFERENCE_TIME avg_time_per_frame) noexcept {
        if (!mt)
            return E_POINTER;
        std::memset(mt, 0, sizeof(*mt));

        uint32_t stride = 0;
        LONG image_size = 0;
        if (!compute_rgb24_layout(width, height, stride, image_size))
            return E_INVALIDARG;
        (void) stride;

        auto* vih = static_cast<VIDEOINFOHEADER*>(::CoTaskMemAlloc(sizeof(VIDEOINFOHEADER)));
        if (!vih)
            return E_OUTOFMEMORY;

        std::memset(vih, 0, sizeof(VIDEOINFOHEADER));
        const REFERENCE_TIME interval = avg_time_per_frame > 0 ? avg_time_per_frame : kDefaultAvgTimePerFrame;
        const uint64_t bitrate64 = (static_cast<uint64_t>(image_size) * 8ULL * 10000000ULL) / static_cast<uint64_t>(interval);

        vih->rcSource = {0, 0, width, height};
        vih->rcTarget = {0, 0, width, height};
        vih->AvgTimePerFrame = interval;
        vih->dwBitRate = static_cast<DWORD>(std::min<uint64_t>(bitrate64, std::numeric_limits<DWORD>::max()));
        vih->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        vih->bmiHeader.biWidth = width;
        vih->bmiHeader.biHeight = height; // positive = bottom-up DIB
        vih->bmiHeader.biPlanes = 1;
        vih->bmiHeader.biBitCount = 24;
        vih->bmiHeader.biCompression = BI_RGB;
        vih->bmiHeader.biSizeImage = static_cast<DWORD>(image_size);

        mt->majortype = MEDIATYPE_Video;
        mt->subtype = MEDIASUBTYPE_RGB24;
        mt->bFixedSizeSamples = TRUE;
        mt->bTemporalCompression = FALSE;
        mt->lSampleSize = static_cast<ULONG>(image_size);
        mt->formattype = FORMAT_VideoInfo;
        mt->cbFormat = sizeof(VIDEOINFOHEADER);
        mt->pbFormat = reinterpret_cast<BYTE*>(vih);
        return S_OK;
    }

    void free_media_type(AM_MEDIA_TYPE& mt) noexcept {
        if (mt.cbFormat != 0 && mt.pbFormat) {
            ::CoTaskMemFree(mt.pbFormat);
            mt.pbFormat = nullptr;
            mt.cbFormat = 0;
        }
        if (mt.pUnk) {
            mt.pUnk->Release();
            mt.pUnk = nullptr;
        }
    }

    [[nodiscard]] HRESULT copy_media_type(AM_MEDIA_TYPE* dst, const AM_MEDIA_TYPE* src) noexcept {
        if (!dst || !src)
            return E_POINTER;
        if (src->cbFormat > 0 && !src->pbFormat)
            return E_INVALIDARG;

        AM_MEDIA_TYPE tmp = *src;
        tmp.pbFormat = nullptr;
        tmp.pUnk = nullptr;

        if (src->cbFormat > 0) {
            tmp.pbFormat = static_cast<BYTE*>(::CoTaskMemAlloc(src->cbFormat));
            if (!tmp.pbFormat)
                return E_OUTOFMEMORY;
            std::memcpy(tmp.pbFormat, src->pbFormat, src->cbFormat);
        }
        if (src->pUnk) {
            src->pUnk->AddRef();
            tmp.pUnk = src->pUnk;
        }
        *dst = tmp;
        return S_OK;
    }

    [[nodiscard]] AM_MEDIA_TYPE* alloc_media_type_copy(const AM_MEDIA_TYPE& src) noexcept {
        auto* mt = static_cast<AM_MEDIA_TYPE*>(::CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
        if (!mt)
            return nullptr;
        if (FAILED(copy_media_type(mt, &src))) {
            ::CoTaskMemFree(mt);
            return nullptr;
        }
        return mt;
    }

    void scale_copy_bottom_up_bgr24(const uint8_t* src,
                                    uint32_t src_stride,
                                    uint32_t src_w,
                                    uint32_t src_h,
                                    uint8_t* dst,
                                    uint32_t dst_stride,
                                    uint32_t dst_w,
                                    uint32_t dst_h) noexcept {
        if (src_w == dst_w && src_h == dst_h) {
            const size_t row_bytes = static_cast<size_t>(dst_w) * 3u;
            for (uint32_t y = 0; y < dst_h; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * dst_stride,
                            src + static_cast<size_t>(y) * src_stride,
                            row_bytes);
            }
            return;
        }
        for (uint32_t dy = 0; dy < dst_h; ++dy) {
            const uint32_t sy = static_cast<uint32_t>(
                ((static_cast<uint64_t>(dy) * 2ULL + 1ULL) * src_h) / (static_cast<uint64_t>(dst_h) * 2ULL));
            const uint8_t* srow = src + static_cast<size_t>(sy) * src_stride;
            uint8_t* drow = dst + static_cast<size_t>(dy) * dst_stride;
            for (uint32_t dx = 0; dx < dst_w; ++dx) {
                const uint32_t sx = static_cast<uint32_t>(
                    ((static_cast<uint64_t>(dx) * 2ULL + 1ULL) * src_w) / (static_cast<uint64_t>(dst_w) * 2ULL));
                const uint8_t* sp = srow + static_cast<size_t>(sx) * 3u;
                uint8_t* dp = drow + static_cast<size_t>(dx) * 3u;
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
            }
        }
    }

    class DCaptureVirtualCamFilter;
    class DCaptureVirtualCamPin;

    class SingleMediaTypeEnum final : public IEnumMediaTypes {
    public:
        static HRESULT create(const AM_MEDIA_TYPE& mt, ULONG index, IEnumMediaTypes** ppEnum) noexcept {
            if (!ppEnum)
                return E_POINTER;
            *ppEnum = nullptr;
            AM_MEDIA_TYPE copy{};
            const HRESULT hr = copy_media_type(&copy, &mt);
            if (FAILED(hr))
                return hr;
            auto* inst = new (std::nothrow) SingleMediaTypeEnum(copy, index);
            if (!inst) {
                free_media_type(copy);
                return E_OUTOFMEMORY;
            }
            *ppEnum = inst;
            return S_OK;
        }

        ~SingleMediaTypeEnum() {
            free_media_type(mt_);
            g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv)
                return E_POINTER;
            if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) {
                *ppv = static_cast<IEnumMediaTypes*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(refs_.fetch_add(1) + 1); }
        ULONG STDMETHODCALLTYPE Release() override {
            const LONG r = refs_.fetch_sub(1) - 1;
            if (r == 0)
                delete this;
            return static_cast<ULONG>(r);
        }

        HRESULT STDMETHODCALLTYPE Next(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes, ULONG* pcFetched) override {
            if (!ppMediaTypes)
                return E_POINTER;
            if (cMediaTypes != 1 && !pcFetched)
                return E_POINTER;
            ULONG fetched = 0;
            if (cMediaTypes > 0 && index_ == 0) {
                ppMediaTypes[0] = alloc_media_type_copy(mt_);
                if (!ppMediaTypes[0])
                    return E_OUTOFMEMORY;
                index_ = 1;
                fetched = 1;
            }
            if (pcFetched)
                *pcFetched = fetched;
            return fetched == cMediaTypes ? S_OK : S_FALSE;
        }
        HRESULT STDMETHODCALLTYPE Skip(ULONG cMediaTypes) override {
            const ULONG remaining = index_ < 1u ? (1u - index_) : 0u;
            if (cMediaTypes <= remaining) {
                index_ += cMediaTypes;
                return S_OK;
            }
            index_ = 1u;
            return S_FALSE;
        }
        HRESULT STDMETHODCALLTYPE Reset() override {
            index_ = 0;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Clone(IEnumMediaTypes** ppEnum) override {
            return create(mt_, index_, ppEnum);
        }

    private:
        SingleMediaTypeEnum(const AM_MEDIA_TYPE& owned_mt, ULONG index) noexcept : mt_(owned_mt), index_(index) {
            g_dll_refs.fetch_add(1, std::memory_order_relaxed);
        }

        std::atomic<LONG> refs_{1};
        AM_MEDIA_TYPE mt_{};
        ULONG index_ = 0;
    };

    class SinglePinEnum final : public IEnumPins {
    public:
        explicit SinglePinEnum(IPin* pin, ULONG index = 0) : pin_(pin), index_(index) {
            if (pin_)
                pin_->AddRef();
            g_dll_refs.fetch_add(1, std::memory_order_relaxed);
        }
        ~SinglePinEnum() {
            if (pin_)
                pin_->Release();
            g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv)
                return E_POINTER;
            if (riid == IID_IUnknown || riid == IID_IEnumPins) {
                *ppv = static_cast<IEnumPins*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(refs_.fetch_add(1) + 1); }
        ULONG STDMETHODCALLTYPE Release() override {
            const LONG r = refs_.fetch_sub(1) - 1;
            if (r == 0)
                delete this;
            return static_cast<ULONG>(r);
        }

        HRESULT STDMETHODCALLTYPE Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override {
            if (!ppPins)
                return E_POINTER;
            if (cPins != 1 && !pcFetched)
                return E_POINTER;
            ULONG fetched = 0;
            if (cPins > 0 && index_ == 0 && pin_) {
                pin_->AddRef();
                ppPins[0] = pin_;
                index_ = 1;
                fetched = 1;
            }
            if (pcFetched)
                *pcFetched = fetched;
            return fetched == cPins ? S_OK : S_FALSE;
        }
        HRESULT STDMETHODCALLTYPE Skip(ULONG cPins) override {
            const ULONG remaining = index_ < 1u ? (1u - index_) : 0u;
            if (cPins <= remaining) {
                index_ += cPins;
                return S_OK;
            }
            index_ = 1u;
            return S_FALSE;
        }
        HRESULT STDMETHODCALLTYPE Reset() override {
            index_ = 0;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Clone(IEnumPins** ppEnum) override {
            if (!ppEnum)
                return E_POINTER;
            auto* inst = new (std::nothrow) SinglePinEnum(pin_, index_);
            if (!inst) {
                *ppEnum = nullptr;
                return E_OUTOFMEMORY;
            }
            *ppEnum = inst;
            return S_OK;
        }

    private:
        std::atomic<LONG> refs_{1};
        IPin* pin_ = nullptr;
        ULONG index_ = 0;
    };

    class DCaptureVirtualCamPin final : public IPin, public IAMStreamConfig, public IKsPropertySet {
    public:
        explicit DCaptureVirtualCamPin(DCaptureVirtualCamFilter* filter) noexcept
            : filter_(filter),
              init_hr_(init_rgb24_media_type(&current_mt_, kDefaultWidth, kDefaultHeight, kDefaultAvgTimePerFrame)) {}

        ~DCaptureVirtualCamPin() {
            stop_streaming();
            force_disconnect_on_destroy();
            free_media_type(current_mt_);
        }

        DCaptureVirtualCamPin(const DCaptureVirtualCamPin&) = delete;
        DCaptureVirtualCamPin& operator=(const DCaptureVirtualCamPin&) = delete;

        [[nodiscard]] HRESULT init_hr() const noexcept { return init_hr_; }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv)
                return E_POINTER;
            if (riid == IID_IUnknown || riid == IID_IPin) {
                *ppv = static_cast<IPin*>(this);
            } else if (riid == IID_IAMStreamConfig) {
                *ppv = static_cast<IAMStreamConfig*>(this);
            } else if (riid == IID_IKsPropertySet) {
                *ppv = static_cast<IKsPropertySet*>(this);
            } else {
                *ppv = nullptr;
                return E_NOINTERFACE;
            }
            AddRef();
            return S_OK;
        }

        // Delegate external lifetime to the owning filter so the pin can never outlive it.
        ULONG STDMETHODCALLTYPE AddRef() override;
        ULONG STDMETHODCALLTYPE Release() override;

        // IPin
        HRESULT STDMETHODCALLTYPE Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override {
            if (!pReceivePin)
                return E_POINTER;

            AM_MEDIA_TYPE proposed_mt{};
            LONG required_size = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (connected_pin_ || connecting_)
                    return VFW_E_ALREADY_CONNECTED;
                if (streaming_active_ || !is_filter_stopped())
                    return VFW_E_NOT_STOPPED;

                if (pmt) {
                    const HRESULT vhr = validate_media_type(*pmt, nullptr, nullptr, nullptr, &required_size);
                    if (FAILED(vhr))
                        return vhr;
                    const HRESULT chr = copy_media_type(&proposed_mt, pmt);
                    if (FAILED(chr))
                        return chr;
                    if (proposed_mt.lSampleSize == 0)
                        proposed_mt.lSampleSize = static_cast<ULONG>(required_size);
                    auto* proposed_vih = reinterpret_cast<VIDEOINFOHEADER*>(proposed_mt.pbFormat);
                    if (proposed_vih->bmiHeader.biSizeImage == 0)
                        proposed_vih->bmiHeader.biSizeImage = static_cast<DWORD>(required_size);
                } else {
                    refresh_default_from_shm_locked();
                    const HRESULT vhr = validate_media_type(current_mt_, nullptr, nullptr, nullptr, &required_size);
                    if (FAILED(vhr))
                        return vhr;
                    const HRESULT chr = copy_media_type(&proposed_mt, &current_mt_);
                    if (FAILED(chr))
                        return chr;
                }
                connecting_ = true;
            }

            // Perform all foreign COM calls outside mutex_ to prevent reentrant deadlocks.
            bool received_connection = false;
            ComReleaseGuard<IMemInputPin> mem_in;
            ComReleaseGuard<IMemAllocator> alloc;

            HRESULT hr = pReceivePin->ReceiveConnection(static_cast<IPin*>(this), &proposed_mt);
            if (SUCCEEDED(hr)) {
                received_connection = true;

                IMemInputPin* raw_mem_in = nullptr;
                hr = pReceivePin->QueryInterface(IID_IMemInputPin, reinterpret_cast<void**>(&raw_mem_in));
                if (FAILED(hr) || !raw_mem_in) {
                    hr = VFW_E_NO_TRANSPORT;
                } else {
                    mem_in.reset(raw_mem_in);
                }
            }

            if (SUCCEEDED(hr)) {
                IMemAllocator* raw_alloc = nullptr;
                hr = mem_in->GetAllocator(&raw_alloc);
                if (FAILED(hr) || !raw_alloc) {
                    hr = ::CoCreateInstance(CLSID_MemoryAllocator,
                                            nullptr,
                                            CLSCTX_INPROC_SERVER,
                                            IID_IMemAllocator,
                                            reinterpret_cast<void**>(&raw_alloc));
                }
                if (SUCCEEDED(hr) && raw_alloc) {
                    alloc.reset(raw_alloc);
                } else if (SUCCEEDED(hr)) {
                    hr = E_NOINTERFACE;
                }
            }

            if (SUCCEEDED(hr)) {
                ALLOCATOR_PROPERTIES req{};
                req.cBuffers = 2;
                req.cbBuffer = required_size;
                req.cbAlign = 1;
                req.cbPrefix = 0;

                ALLOCATOR_PROPERTIES actual{};
                hr = alloc->SetProperties(&req, &actual);
                if (SUCCEEDED(hr) && (actual.cBuffers < 1 || actual.cbBuffer < required_size))
                    hr = E_FAIL;
                if (SUCCEEDED(hr))
                    hr = mem_in->NotifyAllocator(alloc.get(), FALSE);
            }

            if (FAILED(hr)) {
                alloc.reset();
                mem_in.reset();
                if (received_connection)
                    pReceivePin->Disconnect();
                free_media_type(proposed_mt);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    connecting_ = false;
                }
                return hr;
            }

            // Retain downstream pin reference outside mutex_, then commit atomically under mutex_.
            pReceivePin->AddRef();
            AM_MEDIA_TYPE old_mt{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                old_mt = current_mt_;
                current_mt_ = proposed_mt;
                connected_pin_ = pReceivePin;
                mem_input_pin_ = mem_in.release();
                allocator_ = alloc.release();
                connecting_ = false;
            }
            free_media_type(old_mt);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }

        HRESULT STDMETHODCALLTYPE Disconnect() override {
            IPin* old_pin = nullptr;
            IMemInputPin* old_mem_in = nullptr;
            IMemAllocator* old_alloc = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (streaming_active_ || !is_filter_stopped())
                    return VFW_E_NOT_STOPPED;
                if (connecting_)
                    return E_UNEXPECTED;
                if (!connected_pin_)
                    return S_FALSE;
                old_pin = connected_pin_;
                old_mem_in = mem_input_pin_;
                old_alloc = allocator_;
                connected_pin_ = nullptr;
                mem_input_pin_ = nullptr;
                allocator_ = nullptr;
            }
            release_connection_objects(old_pin, old_mem_in, old_alloc);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pPin) override {
            if (!pPin)
                return E_POINTER;
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_pin_) {
                *pPin = nullptr;
                return VFW_E_NOT_CONNECTED;
            }
            connected_pin_->AddRef();
            *pPin = connected_pin_;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
            if (!pmt)
                return E_POINTER;
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_pin_)
                return VFW_E_NOT_CONNECTED;
            return copy_media_type(pmt, &current_mt_);
        }

        HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* pInfo) override;

        HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* pPinDir) override {
            if (!pPinDir)
                return E_POINTER;
            *pPinDir = PINDIR_OUTPUT;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* Id) override {
            if (!Id)
                return E_POINTER;
            const size_t bytes = sizeof(kPinName);
            *Id = static_cast<LPWSTR>(::CoTaskMemAlloc(bytes));
            if (!*Id)
                return E_OUTOFMEMORY;
            std::memcpy(*Id, kPinName, bytes);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* pmt) override {
            if (!pmt)
                return E_POINTER;
            return validate_media_type(*pmt);
        }

        HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** ppEnum) override {
            if (!ppEnum)
                return E_POINTER;
            std::lock_guard<std::mutex> lock(mutex_);
            refresh_default_from_shm_locked();
            return SingleMediaTypeEnum::create(current_mt_, 0, ppEnum);
        }

        HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE EndOfStream() override { return S_OK; }
        HRESULT STDMETHODCALLTYPE BeginFlush() override { return S_OK; }
        HRESULT STDMETHODCALLTYPE EndFlush() override { return S_OK; }
        HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

        // IAMStreamConfig
        HRESULT STDMETHODCALLTYPE SetFormat(AM_MEDIA_TYPE* pmt) override {
            if (!pmt)
                return E_POINTER;
            AM_MEDIA_TYPE old_mt{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (connected_pin_ || connecting_)
                    return VFW_E_ALREADY_CONNECTED;
                LONG required_size = 0;
                const HRESULT hr = validate_media_type(*pmt, nullptr, nullptr, nullptr, &required_size);
                if (FAILED(hr))
                    return hr;
                AM_MEDIA_TYPE tmp{};
                const HRESULT chr = copy_media_type(&tmp, pmt);
                if (FAILED(chr))
                    return chr;
                if (tmp.lSampleSize == 0)
                    tmp.lSampleSize = static_cast<ULONG>(required_size);
                auto* tmp_vih = reinterpret_cast<VIDEOINFOHEADER*>(tmp.pbFormat);
                if (tmp_vih->bmiHeader.biSizeImage == 0)
                    tmp_vih->bmiHeader.biSizeImage = static_cast<DWORD>(required_size);
                old_mt = current_mt_;
                current_mt_ = tmp;
                explicit_format_set_ = true;
            }
            free_media_type(old_mt);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE GetFormat(AM_MEDIA_TYPE** ppmt) override {
            if (!ppmt)
                return E_POINTER;
            std::lock_guard<std::mutex> lock(mutex_);
            refresh_default_from_shm_locked();
            *ppmt = alloc_media_type_copy(current_mt_);
            return *ppmt ? S_OK : E_OUTOFMEMORY;
        }

        HRESULT STDMETHODCALLTYPE GetNumberOfCapabilities(int* piCount, int* piSize) override {
            if (!piCount || !piSize)
                return E_POINTER;
            *piCount = 1;
            *piSize = sizeof(VIDEO_STREAM_CONFIG_CAPS);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE GetStreamCaps(int iIndex, AM_MEDIA_TYPE** ppmt, BYTE* pSCC) override {
            if (!ppmt || !pSCC)
                return E_POINTER;
            if (iIndex != 0)
                return S_FALSE;
            std::lock_guard<std::mutex> lock(mutex_);
            refresh_default_from_shm_locked();
            if (!current_mt_.pbFormat || current_mt_.cbFormat < sizeof(VIDEOINFOHEADER)) {
                *ppmt = nullptr;
                return E_OUTOFMEMORY;
            }
            *ppmt = alloc_media_type_copy(current_mt_);
            if (!*ppmt)
                return E_OUTOFMEMORY;

            const auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(current_mt_.pbFormat);
            auto* scc = reinterpret_cast<VIDEO_STREAM_CONFIG_CAPS*>(pSCC);
            std::memset(scc, 0, sizeof(*scc));
            scc->guid = FORMAT_VideoInfo;
            scc->VideoStandard = AnalogVideo_None;
            scc->InputSize = {vih->bmiHeader.biWidth, std::abs(vih->bmiHeader.biHeight)};
            scc->MinCroppingSize = {160, 120};
            scc->MaxCroppingSize = {kMaxDim, kMaxDim};
            scc->CropGranularityX = 2;
            scc->CropGranularityY = 2;
            scc->MinOutputSize = {160, 120};
            scc->MaxOutputSize = {kMaxDim, kMaxDim};
            scc->OutputGranularityX = 2;
            scc->OutputGranularityY = 2;
            scc->MinFrameInterval = kMinFrameInterval;
            scc->MaxFrameInterval = kMaxFrameInterval;
            scc->MinBitsPerSecond = 160L * 120L * 24L;
            scc->MaxBitsPerSecond = 2147483647L;
            return S_OK;
        }

        // IKsPropertySet (identifies pin as PIN_CATEGORY_CAPTURE)
        HRESULT STDMETHODCALLTYPE Set(REFGUID, DWORD, LPVOID, DWORD, LPVOID, DWORD) override { return E_NOTIMPL; }

        HRESULT STDMETHODCALLTYPE Get(REFGUID guidPropSet,
                                      DWORD dwPropID,
                                      LPVOID,
                                      DWORD,
                                      LPVOID pPropData,
                                      DWORD cbPropData,
                                      DWORD* pcbReturned) override {
            if (guidPropSet != AMPROPSETID_Pin)
                return E_PROP_SET_UNSUPPORTED;
            if (dwPropID != AMPROPERTY_PIN_CATEGORY)
                return E_PROP_ID_UNSUPPORTED;
            if (!pPropData && !pcbReturned)
                return E_POINTER;
            if (pcbReturned)
                *pcbReturned = sizeof(GUID);
            if (!pPropData)
                return S_OK;
            if (cbPropData < sizeof(GUID))
                return E_UNEXPECTED;
            std::memcpy(pPropData, &PIN_CATEGORY_CAPTURE, sizeof(GUID));
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE QuerySupported(REFGUID guidPropSet, DWORD dwPropID, DWORD* pTypeSupport) override {
            if (guidPropSet != AMPROPSETID_Pin)
                return E_PROP_SET_UNSUPPORTED;
            if (dwPropID != AMPROPERTY_PIN_CATEGORY)
                return E_PROP_ID_UNSUPPORTED;
            if (pTypeSupport)
                *pTypeSupport = KSPROPERTY_SUPPORT_GET;
            return S_OK;
        }

        HRESULT start_streaming(bool start_running) {
            DeliveryParams params{};
            ComReleaseGuard<IMemAllocator> worker_alloc;
            ComReleaseGuard<IMemInputPin> worker_mem_in;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!connected_pin_ || !allocator_ || !mem_input_pin_)
                    return S_OK;
                if (streaming_active_) {
                    set_running(start_running);
                    return S_OK;
                }
                const HRESULT vhr =
                    validate_media_type(current_mt_, &params.width, &params.height, &params.dst_stride, &params.dst_size);
                if (FAILED(vhr))
                    return vhr;
                const auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(current_mt_.pbFormat);
                params.frame_interval =
                    (vih->AvgTimePerFrame > 0) ? vih->AvgTimePerFrame : kDefaultAvgTimePerFrame;

                allocator_->AddRef();
                worker_alloc.reset(allocator_);
                mem_input_pin_->AddRef();
                worker_mem_in.reset(mem_input_pin_);
                streaming_active_ = true;
            }

            // Commit allocator outside mutex_.
            const HRESULT hr = worker_alloc->Commit();
            if (FAILED(hr)) {
                worker_alloc.reset();
                worker_mem_in.reset();
                std::lock_guard<std::mutex> lock(mutex_);
                streaming_active_ = false;
                return hr;
            }

            {
                std::lock_guard<std::mutex> slock(state_cv_mutex_);
                stop_flag_ = false;
                run_flag_ = start_running;
            }

            IMemAllocator* raw_alloc = worker_alloc.release();
            IMemInputPin* raw_mem_in = worker_mem_in.release();
            std::thread worker;
            try {
                worker = std::thread(&DCaptureVirtualCamPin::delivery_loop, this, raw_alloc, raw_mem_in, params);
            } catch (...) {
                raw_alloc->Decommit();
                raw_alloc->Release();
                raw_mem_in->Release();
                std::lock_guard<std::mutex> lock(mutex_);
                streaming_active_ = false;
                return E_OUTOFMEMORY;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                delivery_thread_ = std::move(worker);
            }
            return S_OK;
        }

        void set_running(bool running) {
            {
                std::lock_guard<std::mutex> slock(state_cv_mutex_);
                run_flag_ = running;
            }
            state_cv_.notify_all();
        }

        void stop_streaming() {
            ComReleaseGuard<IPin> downstream_pin;
            ComReleaseGuard<IMemAllocator> alloc;
            std::thread worker;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!streaming_active_ && !delivery_thread_.joinable())
                    return;
                if (connected_pin_) {
                    connected_pin_->AddRef();
                    downstream_pin.reset(connected_pin_);
                }
                if (allocator_) {
                    allocator_->AddRef();
                    alloc.reset(allocator_);
                }
                worker = std::move(delivery_thread_);
            }

            // Signal stop before DirectShow flush/decommit so the worker exits cleanly.
            {
                std::lock_guard<std::mutex> slock(state_cv_mutex_);
                stop_flag_ = true;
                run_flag_ = false;
            }
            state_cv_.notify_all();

            // DirectShow flushing protocol (all foreign COM calls and join outside internal locks):
            // 1. BeginFlush unblocks downstream IMemInputPin::Receive().
            if (downstream_pin)
                downstream_pin->BeginFlush();

            // 2. Decommit unblocks IMemAllocator::GetBuffer().
            if (alloc)
                alloc->Decommit();

            // 3. Join the delivery thread.
            if (worker.joinable())
                worker.join();

            // 4. EndFlush restores downstream pin readiness for subsequent starts.
            if (downstream_pin)
                downstream_pin->EndFlush();

            alloc.reset();
            downstream_pin.reset();

            {
                std::lock_guard<std::mutex> lock(mutex_);
                streaming_active_ = false;
            }
        }

        void force_disconnect_on_destroy() {
            IPin* old_pin = nullptr;
            IMemInputPin* old_mem_in = nullptr;
            IMemAllocator* old_alloc = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                old_pin = connected_pin_;
                old_mem_in = mem_input_pin_;
                old_alloc = allocator_;
                connected_pin_ = nullptr;
                mem_input_pin_ = nullptr;
                allocator_ = nullptr;
                connecting_ = false;
            }
            release_connection_objects(old_pin, old_mem_in, old_alloc);
        }

    private:
        struct DeliveryParams {
            LONG width = kDefaultWidth;
            LONG height = kDefaultHeight;
            uint32_t dst_stride = 0;
            LONG dst_size = 0;
            REFERENCE_TIME frame_interval = kDefaultAvgTimePerFrame;
        };

        [[nodiscard]] bool is_filter_stopped() const noexcept;

        static void release_connection_objects(IPin* pin, IMemInputPin* mem_in, IMemAllocator* alloc) noexcept {
            if (alloc) {
                alloc->Decommit();
                alloc->Release();
            }
            if (mem_in)
                mem_in->Release();
            if (pin)
                pin->Release();
        }

        HRESULT validate_media_type(const AM_MEDIA_TYPE& mt,
                                    LONG* width_out = nullptr,
                                    LONG* height_out = nullptr,
                                    uint32_t* stride_out = nullptr,
                                    LONG* size_out = nullptr) const noexcept {
            if (mt.majortype != MEDIATYPE_Video || mt.subtype != MEDIASUBTYPE_RGB24 || mt.formattype != FORMAT_VideoInfo)
                return VFW_E_TYPE_NOT_ACCEPTED;
            if (mt.cbFormat < sizeof(VIDEOINFOHEADER) || !mt.pbFormat)
                return VFW_E_TYPE_NOT_ACCEPTED;
            const auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat);
            if (vih->bmiHeader.biSize < sizeof(BITMAPINFOHEADER))
                return VFW_E_TYPE_NOT_ACCEPTED;
            if (vih->bmiHeader.biCompression != BI_RGB || vih->bmiHeader.biPlanes != 1 || vih->bmiHeader.biBitCount != 24)
                return VFW_E_TYPE_NOT_ACCEPTED;
            if (vih->bmiHeader.biHeight < kMinDim)
                return VFW_E_TYPE_NOT_ACCEPTED;

            uint32_t stride = 0;
            LONG required_size = 0;
            if (!compute_rgb24_layout(vih->bmiHeader.biWidth, vih->bmiHeader.biHeight, stride, required_size))
                return VFW_E_TYPE_NOT_ACCEPTED;
            if (vih->bmiHeader.biSizeImage != 0
                && static_cast<uint64_t>(vih->bmiHeader.biSizeImage) < static_cast<uint64_t>(required_size)) {
                return VFW_E_TYPE_NOT_ACCEPTED;
            }
            if (mt.lSampleSize != 0
                && static_cast<uint64_t>(mt.lSampleSize) < static_cast<uint64_t>(required_size)) {
                return VFW_E_TYPE_NOT_ACCEPTED;
            }

            if (width_out)
                *width_out = vih->bmiHeader.biWidth;
            if (height_out)
                *height_out = vih->bmiHeader.biHeight;
            if (stride_out)
                *stride_out = stride;
            if (size_out)
                *size_out = required_size;
            return S_OK;
        }

        void refresh_default_from_shm_locked() noexcept {
            if (connected_pin_ || connecting_ || explicit_format_set_)
                return;
            HANDLE hmap = ::OpenFileMappingW(FILE_MAP_READ, FALSE, kShmName);
            if (!hmap)
                return;
            void* view = ::MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, sizeof(dcapture::VirtualCameraSharedHeader));
            if (view) {
                dcapture::VirtualCameraSharedHeader snap{};
                uint64_t payload_bytes = 0;
                uint64_t total_bytes = 0;
                if (read_shm_header_snapshot(static_cast<const uint8_t*>(view), snap)
                    && validate_shm_header(snap, payload_bytes, total_bytes)) {
                    const REFERENCE_TIME interval =
                        (snap.fps_num > 0 && snap.fps_den > 0)
                            ? static_cast<REFERENCE_TIME>((10000000ULL * snap.fps_den) / snap.fps_num)
                            : kDefaultAvgTimePerFrame;
                    AM_MEDIA_TYPE next_mt{};
                    if (SUCCEEDED(init_rgb24_media_type(
                            &next_mt, static_cast<LONG>(snap.width), static_cast<LONG>(snap.height), interval))) {
                        free_media_type(current_mt_);
                        current_mt_ = next_mt;
                    }
                }
                ::UnmapViewOfFile(view);
            }
            ::CloseHandle(hmap);
        }

        void delivery_loop(IMemAllocator* raw_alloc, IMemInputPin* raw_mem_in, DeliveryParams params) {
            ComReleaseGuard<IMemAllocator> alloc(raw_alloc);
            ComReleaseGuard<IMemInputPin> mem_in(raw_mem_in);

            const auto frame_period =
                std::chrono::nanoseconds(static_cast<int64_t>(params.frame_interval) * 100LL);

            HANDLE hmap = nullptr;
            const uint8_t* view = nullptr;
            size_t view_size = 0;
            std::vector<uint8_t> scratch;
            REFERENCE_TIME stream_ts = 0;
            bool has_deadline = false;
            std::chrono::steady_clock::time_point next_deadline{};

            auto close_shm = [&]() noexcept {
                if (view) {
                    ::UnmapViewOfFile(view);
                    view = nullptr;
                }
                if (hmap) {
                    ::CloseHandle(hmap);
                    hmap = nullptr;
                }
                view_size = 0;
            };

            for (;;) {
                // Gate live delivery on running state (Pause stops publishing without tearing down).
                {
                    std::unique_lock<std::mutex> slock(state_cv_mutex_);
                    if (stop_flag_)
                        break;
                    if (!run_flag_) {
                        has_deadline = false;
                        state_cv_.wait(slock, [this]() { return stop_flag_ || run_flag_; });
                        if (stop_flag_)
                            break;
                    }
                }

                // Pace against absolute monotonic deadlines.
                const auto now = std::chrono::steady_clock::now();
                if (!has_deadline) {
                    next_deadline = now;
                    has_deadline = true;
                } else if (now < next_deadline) {
                    std::unique_lock<std::mutex> slock(state_cv_mutex_);
                    state_cv_.wait_until(slock, next_deadline, [this]() { return stop_flag_ || !run_flag_; });
                    if (stop_flag_)
                        break;
                    if (!run_flag_) {
                        has_deadline = false;
                        continue;
                    }
                }

                IMediaSample* raw_sample = nullptr;
                HRESULT hr = alloc->GetBuffer(&raw_sample, nullptr, nullptr, 0);
                if (FAILED(hr) || !raw_sample) {
                    std::unique_lock<std::mutex> slock(state_cv_mutex_);
                    if (stop_flag_ || hr == VFW_E_NOT_COMMITTED)
                        break;
                    has_deadline = false;
                    state_cv_.wait_for(slock, std::chrono::milliseconds(5), [this]() { return stop_flag_; });
                    if (stop_flag_)
                        break;
                    continue;
                }
                ComReleaseGuard<IMediaSample> sample(raw_sample);

                BYTE* sample_buf = nullptr;
                hr = sample->GetPointer(&sample_buf);
                const long sample_size = sample->GetSize();
                if (FAILED(hr) || !sample_buf || sample_size < params.dst_size) {
                    // Reject invalid or undersized allocator samples without delivering.
                    break;
                }

                bool copied = false;
                if (!hmap) {
                    hmap = ::OpenFileMappingW(FILE_MAP_READ, FALSE, kShmName);
                    if (hmap) {
                        void* hdr_view =
                            ::MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, sizeof(dcapture::VirtualCameraSharedHeader));
                        if (hdr_view) {
                            dcapture::VirtualCameraSharedHeader snap{};
                            uint64_t payload_bytes = 0;
                            uint64_t total_bytes = 0;
                            const bool ok = read_shm_header_snapshot(static_cast<const uint8_t*>(hdr_view), snap)
                                            && validate_shm_header(snap, payload_bytes, total_bytes);
                            ::UnmapViewOfFile(hdr_view);
                            if (ok) {
                                view_size = static_cast<size_t>(total_bytes);
                                view = static_cast<const uint8_t*>(::MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, view_size));
                            }
                        }
                        if (!view)
                            close_shm();
                    }
                }

                if (view) {
                    const auto* hdr = reinterpret_cast<const dcapture::VirtualCameraSharedHeader*>(view);
                    if (atomic_load_u32_acquire(&hdr->active) == 0) {
                        close_shm();
                    } else {
                        bool need_remap = false;
                        for (int attempt = 0; attempt < 3; ++attempt) {
                            const uint64_t seq1 = atomic_load_u64_acquire(&hdr->seq);
                            if ((seq1 & 1u) != 0)
                                continue;

                            dcapture::VirtualCameraSharedHeader snap{};
                            std::memcpy(&snap, view, sizeof(snap));

                            uint64_t payload_bytes = 0;
                            uint64_t total_bytes = 0;
                            if (!validate_shm_header(snap, payload_bytes, total_bytes) || total_bytes > view_size) {
                                need_remap = true;
                                break;
                            }

                            const size_t copy_bytes = static_cast<size_t>(payload_bytes);
                            if (scratch.size() < copy_bytes) {
                                try {
                                    scratch.resize(copy_bytes);
                                } catch (const std::bad_alloc&) {
                                    need_remap = true;
                                    break;
                                }
                            }
                            std::memcpy(scratch.data(), view + sizeof(dcapture::VirtualCameraSharedHeader), copy_bytes);

                            std::atomic_thread_fence(std::memory_order_acquire);
                            const uint64_t seq2 = atomic_load_u64_acquire(&hdr->seq);
                            if (seq1 == seq2 && (seq2 & 1u) == 0) {
                                scale_copy_bottom_up_bgr24(scratch.data(),
                                                           snap.stride,
                                                           snap.width,
                                                           snap.height,
                                                           sample_buf,
                                                           params.dst_stride,
                                                           static_cast<uint32_t>(params.width),
                                                           static_cast<uint32_t>(params.height));
                                copied = true;
                                break;
                            }
                        }
                        if (need_remap)
                            close_shm();
                    }
                }

                if (!copied)
                    std::memset(sample_buf, 0, static_cast<size_t>(params.dst_size));

                // Re-check pause/stop state right before pushing downstream.
                {
                    std::lock_guard<std::mutex> slock(state_cv_mutex_);
                    if (stop_flag_)
                        break;
                    if (!run_flag_) {
                        has_deadline = false;
                        continue;
                    }
                }

                hr = sample->SetActualDataLength(params.dst_size);
                if (FAILED(hr))
                    break;
                REFERENCE_TIME start_ts = stream_ts;
                REFERENCE_TIME end_ts = stream_ts + params.frame_interval;
                stream_ts = end_ts;
                sample->SetTime(&start_ts, &end_ts);
                sample->SetSyncPoint(TRUE);

                const HRESULT recv_hr = mem_in->Receive(sample.get());
                sample.reset();
                if (recv_hr != S_OK) {
                    // Downstream rejected delivery (S_FALSE or error); stop publishing until restart.
                    break;
                }

                next_deadline += frame_period;
                const auto after = std::chrono::steady_clock::now();
                if (next_deadline < after)
                    next_deadline = after;
            }

            close_shm();
        }

        DCaptureVirtualCamFilter* filter_ = nullptr;
        HRESULT init_hr_ = E_FAIL;

        std::mutex mutex_;
        AM_MEDIA_TYPE current_mt_{};
        bool explicit_format_set_ = false;
        bool connecting_ = false;
        bool streaming_active_ = false;
        IPin* connected_pin_ = nullptr;
        IMemInputPin* mem_input_pin_ = nullptr;
        IMemAllocator* allocator_ = nullptr;
        std::thread delivery_thread_;

        std::mutex state_cv_mutex_;
        std::condition_variable state_cv_;
        bool stop_flag_ = false;
        bool run_flag_ = false;
    };

    class DCaptureVirtualCamFilter final : public IBaseFilter, public IAMFilterMiscFlags {
    public:
        DCaptureVirtualCamFilter() : pin_(this) {
            g_dll_refs.fetch_add(1, std::memory_order_relaxed);
        }
        ~DCaptureVirtualCamFilter() {
            pin_.stop_streaming();
            pin_.force_disconnect_on_destroy();
            if (clock_) {
                clock_->Release();
                clock_ = nullptr;
            }
            g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
        }

        [[nodiscard]] HRESULT init_hr() const noexcept { return pin_.init_hr(); }
        [[nodiscard]] bool is_stopped() const noexcept {
            return state_.load(std::memory_order_acquire) == State_Stopped;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv)
                return E_POINTER;
            if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter || riid == IID_IBaseFilter) {
                *ppv = static_cast<IBaseFilter*>(this);
            } else if (riid == IID_IAMFilterMiscFlags) {
                *ppv = static_cast<IAMFilterMiscFlags*>(this);
            } else {
                *ppv = nullptr;
                return E_NOINTERFACE;
            }
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(refs_.fetch_add(1) + 1); }
        ULONG STDMETHODCALLTYPE Release() override {
            const LONG r = refs_.fetch_sub(1) - 1;
            if (r == 0)
                delete this;
            return static_cast<ULONG>(r);
        }

        // IPersist
        HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override {
            if (!pClassID)
                return E_POINTER;
            *pClassID = kClsidDCaptureVirtualCam;
            return S_OK;
        }

        // IMediaFilter
        HRESULT STDMETHODCALLTYPE Stop() override {
            std::lock_guard<std::mutex> lock(transition_mutex_);
            pin_.stop_streaming();
            state_.store(State_Stopped, std::memory_order_release);
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Pause() override {
            std::lock_guard<std::mutex> lock(transition_mutex_);
            const FILTER_STATE cur = state_.load(std::memory_order_acquire);
            if (cur == State_Stopped) {
                const HRESULT hr = pin_.start_streaming(false);
                if (FAILED(hr))
                    return hr;
            } else if (cur == State_Running) {
                pin_.set_running(false);
            }
            state_.store(State_Paused, std::memory_order_release);
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override {
            std::lock_guard<std::mutex> lock(transition_mutex_);
            const FILTER_STATE cur = state_.load(std::memory_order_acquire);
            if (cur == State_Stopped) {
                const HRESULT hr = pin_.start_streaming(true);
                if (FAILED(hr))
                    return hr;
            } else if (cur == State_Paused) {
                pin_.set_running(true);
            }
            state_.store(State_Running, std::memory_order_release);
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override {
            if (!State)
                return E_POINTER;
            const FILTER_STATE cur = state_.load(std::memory_order_acquire);
            *State = cur;
            return cur == State_Paused ? VFW_S_CANT_CUE : S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override {
            if (pClock)
                pClock->AddRef();
            IReferenceClock* old_clock = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                old_clock = clock_;
                clock_ = pClock;
            }
            if (old_clock)
                old_clock->Release();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** pClock) override {
            if (!pClock)
                return E_POINTER;
            std::lock_guard<std::mutex> lock(mutex_);
            *pClock = clock_;
            if (clock_)
                clock_->AddRef();
            return S_OK;
        }

        // IBaseFilter
        HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** ppEnum) override {
            if (!ppEnum)
                return E_POINTER;
            auto* inst = new (std::nothrow) SinglePinEnum(static_cast<IPin*>(&pin_));
            if (!inst) {
                *ppEnum = nullptr;
                return E_OUTOFMEMORY;
            }
            *ppEnum = inst;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override {
            if (!Id || !ppPin)
                return E_POINTER;
            if (std::wcscmp(Id, kPinName) == 0) {
                pin_.AddRef();
                *ppPin = static_cast<IPin*>(&pin_);
                return S_OK;
            }
            *ppPin = nullptr;
            return VFW_E_NOT_FOUND;
        }
        HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* pInfo) override {
            if (!pInfo)
                return E_POINTER;
            std::lock_guard<std::mutex> lock(mutex_);
            std::wcsncpy(pInfo->achName, name_, MAX_FILTER_NAME - 1);
            pInfo->achName[MAX_FILTER_NAME - 1] = L'\0';
            pInfo->pGraph = graph_;
            if (graph_)
                graph_->AddRef();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override {
            std::lock_guard<std::mutex> lock(mutex_);
            graph_ = pGraph; // Non-owning per DirectShow contract
            if (pName) {
                std::wcsncpy(name_, pName, MAX_FILTER_NAME - 1);
                name_[MAX_FILTER_NAME - 1] = L'\0';
            } else {
                std::wcsncpy(name_, kFilterName, MAX_FILTER_NAME - 1);
                name_[MAX_FILTER_NAME - 1] = L'\0';
            }
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR* pVendorInfo) override {
            if (!pVendorInfo)
                return E_POINTER;
            *pVendorInfo = nullptr;
            return E_NOTIMPL;
        }

        // IAMFilterMiscFlags
        ULONG STDMETHODCALLTYPE GetMiscFlags() override { return AM_FILTER_MISC_FLAGS_IS_SOURCE; }

    private:
        std::atomic<LONG> refs_{1};
        std::mutex transition_mutex_;
        std::mutex mutex_;
        std::atomic<FILTER_STATE> state_{State_Stopped};
        IFilterGraph* graph_ = nullptr;
        IReferenceClock* clock_ = nullptr;
        wchar_t name_[MAX_FILTER_NAME] = L"DCapture Virtual Cam";
        DCaptureVirtualCamPin pin_;
    };

    ULONG STDMETHODCALLTYPE DCaptureVirtualCamPin::AddRef() {
        return filter_->AddRef();
    }

    ULONG STDMETHODCALLTYPE DCaptureVirtualCamPin::Release() {
        return filter_->Release();
    }

    bool DCaptureVirtualCamPin::is_filter_stopped() const noexcept {
        return filter_->is_stopped();
    }

    HRESULT STDMETHODCALLTYPE DCaptureVirtualCamPin::QueryPinInfo(PIN_INFO* pInfo) {
        if (!pInfo)
            return E_POINTER;
        pInfo->pFilter = static_cast<IBaseFilter*>(filter_);
        filter_->AddRef();
        pInfo->dir = PINDIR_OUTPUT;
        std::wcsncpy(pInfo->achName, kPinName, MAX_PIN_NAME - 1);
        pInfo->achName[MAX_PIN_NAME - 1] = L'\0';
        return S_OK;
    }

    class DCaptureClassFactory final : public IClassFactory {
    public:
        DCaptureClassFactory() { g_dll_refs.fetch_add(1, std::memory_order_relaxed); }
        ~DCaptureClassFactory() { g_dll_refs.fetch_sub(1, std::memory_order_relaxed); }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv)
                return E_POINTER;
            if (riid == IID_IUnknown || riid == IID_IClassFactory) {
                *ppv = static_cast<IClassFactory*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(refs_.fetch_add(1) + 1); }
        ULONG STDMETHODCALLTYPE Release() override {
            const LONG r = refs_.fetch_sub(1) - 1;
            if (r == 0)
                delete this;
            return static_cast<ULONG>(r);
        }
        HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
            if (!ppv)
                return E_POINTER;
            *ppv = nullptr;
            if (pUnkOuter)
                return CLASS_E_NOAGGREGATION;
            auto* filter = new (std::nothrow) DCaptureVirtualCamFilter();
            if (!filter)
                return E_OUTOFMEMORY;
            if (FAILED(filter->init_hr())) {
                const HRESULT hr = filter->init_hr();
                filter->Release();
                return hr;
            }
            const HRESULT hr = filter->QueryInterface(riid, ppv);
            filter->Release();
            return hr;
        }
        HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
            if (fLock)
                g_dll_refs.fetch_add(1, std::memory_order_relaxed);
            else
                g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
            return S_OK;
        }

    private:
        std::atomic<LONG> refs_{1};
    };

    HRESULT set_reg_sz(HKEY root, const wchar_t* subkey, const wchar_t* value_name, const wchar_t* data) {
        HKEY hkey = nullptr;
        LONG rc = ::RegCreateKeyExW(root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hkey, nullptr);
        if (rc != ERROR_SUCCESS)
            return HRESULT_FROM_WIN32(rc);
        const DWORD bytes = static_cast<DWORD>((std::wcslen(data) + 1) * sizeof(wchar_t));
        rc = ::RegSetValueExW(hkey, value_name, 0, REG_SZ, reinterpret_cast<const BYTE*>(data), bytes);
        ::RegCloseKey(hkey);
        return HRESULT_FROM_WIN32(rc);
    }

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_module = hModule;
        ::DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow(void) {
    return g_dll_refs.load(std::memory_order_acquire) == 0 ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv)
        return E_POINTER;
    *ppv = nullptr;
    if (rclsid != kClsidDCaptureVirtualCam)
        return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new (std::nothrow) DCaptureClassFactory();
    if (!factory)
        return E_OUTOFMEMORY;
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllRegisterServer(void) {
    wchar_t module_path[MAX_PATH] = {};
    const DWORD len = ::GetModuleFileNameW(g_module, module_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return HRESULT_FROM_WIN32(::GetLastError() ? ::GetLastError() : ERROR_INSUFFICIENT_BUFFER);

    const std::wstring clsid_key = std::wstring(L"CLSID\\") + kClsidStr;
    const std::wstring inproc_key = clsid_key + L"\\InprocServer32";

    HRESULT hr = set_reg_sz(HKEY_CLASSES_ROOT, clsid_key.c_str(), nullptr, kFilterName);
    if (FAILED(hr))
        return hr;
    hr = set_reg_sz(HKEY_CLASSES_ROOT, inproc_key.c_str(), nullptr, module_path);
    if (FAILED(hr))
        return hr;
    hr = set_reg_sz(HKEY_CLASSES_ROOT, inproc_key.c_str(), L"ThreadingModel", L"Both");
    if (FAILED(hr))
        return hr;

    const HRESULT init_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IFilterMapper2* mapper = nullptr;
    hr = ::CoCreateInstance(CLSID_FilterMapper2,
                            nullptr,
                            CLSCTX_INPROC_SERVER,
                            IID_IFilterMapper2,
                            reinterpret_cast<void**>(&mapper));
    if (SUCCEEDED(hr) && mapper) {
        const REGPINTYPES pin_types = {&MEDIATYPE_Video, &MEDIASUBTYPE_RGB24};
        REGFILTERPINS2 pin_reg{};
        pin_reg.dwFlags = REG_PINFLAG_B_OUTPUT;
        pin_reg.cInstances = 1;
        pin_reg.nMediaTypes = 1;
        pin_reg.lpMediaType = &pin_types;
        pin_reg.clsPinCategory = &PIN_CATEGORY_CAPTURE;

        REGFILTER2 rf2{};
        rf2.dwVersion = 2;
        rf2.dwMerit = MERIT_DO_NOT_USE;
        rf2.cPins2 = 1;
        rf2.rgPins2 = &pin_reg;

        hr = mapper->RegisterFilter(
            kClsidDCaptureVirtualCam, kFilterName, nullptr, &CLSID_VideoInputDeviceCategory, nullptr, &rf2);
        mapper->Release();
    }
    if (SUCCEEDED(init_hr))
        ::CoUninitialize();
    return hr;
}

STDAPI DllUnregisterServer(void) {
    const HRESULT init_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IFilterMapper2* mapper = nullptr;
    HRESULT hr = ::CoCreateInstance(CLSID_FilterMapper2,
                                    nullptr,
                                    CLSCTX_INPROC_SERVER,
                                    IID_IFilterMapper2,
                                    reinterpret_cast<void**>(&mapper));
    if (SUCCEEDED(hr) && mapper) {
        mapper->UnregisterFilter(&CLSID_VideoInputDeviceCategory, nullptr, kClsidDCaptureVirtualCam);
        mapper->Release();
    }
    if (SUCCEEDED(init_hr))
        ::CoUninitialize();

    const std::wstring clsid_key = std::wstring(L"CLSID\\") + kClsidStr;
    const std::wstring inproc_key = clsid_key + L"\\InprocServer32";
    const LONG rc_inproc = ::RegDeleteKeyW(HKEY_CLASSES_ROOT, inproc_key.c_str());
    const LONG rc_clsid = ::RegDeleteKeyW(HKEY_CLASSES_ROOT, clsid_key.c_str());
    if (rc_inproc != ERROR_SUCCESS && rc_inproc != ERROR_FILE_NOT_FOUND)
        return HRESULT_FROM_WIN32(rc_inproc);
    if (rc_clsid != ERROR_SUCCESS && rc_clsid != ERROR_FILE_NOT_FOUND)
        return HRESULT_FROM_WIN32(rc_clsid);
    return S_OK;
}
