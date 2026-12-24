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
#include <cstdint>
#include <cstring>
#include <mutex>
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

    constexpr LONG kDefaultWidth = 720;
    constexpr LONG kDefaultHeight = 576;
    constexpr REFERENCE_TIME kDefaultAvgTimePerFrame = 400000; // 25 fps in 100ns units

    HMODULE g_module = nullptr;
    std::atomic<LONG> g_dll_refs{0};

    [[nodiscard]] DWORD aligned_bgr24_stride(LONG width) noexcept {
        return (static_cast<DWORD>(width) * 3u + 3u) & ~3u;
    }

    void init_rgb24_media_type(AM_MEDIA_TYPE* mt, LONG width, LONG height, REFERENCE_TIME avg_time_per_frame) {
        std::memset(mt, 0, sizeof(*mt));
        mt->majortype = MEDIATYPE_Video;
        mt->subtype = MEDIASUBTYPE_RGB24;
        mt->bFixedSizeSamples = TRUE;
        mt->bTemporalCompression = FALSE;
        mt->formattype = FORMAT_VideoInfo;

        const DWORD stride = aligned_bgr24_stride(width);
        const DWORD image_size = stride * static_cast<DWORD>(height);
        mt->lSampleSize = image_size;

        auto* vih = static_cast<VIDEOINFOHEADER*>(::CoTaskMemAlloc(sizeof(VIDEOINFOHEADER)));
        if (!vih)
            return;
        std::memset(vih, 0, sizeof(VIDEOINFOHEADER));
        vih->rcSource = {0, 0, width, height};
        vih->rcTarget = {0, 0, width, height};
        vih->AvgTimePerFrame = avg_time_per_frame > 0 ? avg_time_per_frame : kDefaultAvgTimePerFrame;
        vih->dwBitRate = static_cast<DWORD>(
            (static_cast<uint64_t>(image_size) * 8ULL * 10000000ULL) / static_cast<uint64_t>(vih->AvgTimePerFrame));
        vih->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        vih->bmiHeader.biWidth = width;
        vih->bmiHeader.biHeight = height; // positive = bottom-up DIB
        vih->bmiHeader.biPlanes = 1;
        vih->bmiHeader.biBitCount = 24;
        vih->bmiHeader.biCompression = BI_RGB;
        vih->bmiHeader.biSizeImage = image_size;

        mt->cbFormat = sizeof(VIDEOINFOHEADER);
        mt->pbFormat = reinterpret_cast<BYTE*>(vih);
    }

    void free_media_type(AM_MEDIA_TYPE& mt) {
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

    HRESULT copy_media_type(AM_MEDIA_TYPE* dst, const AM_MEDIA_TYPE* src) {
        if (!dst || !src)
            return E_POINTER;
        *dst = *src;
        dst->pbFormat = nullptr;
        dst->pUnk = nullptr;
        if (src->cbFormat > 0 && src->pbFormat) {
            dst->pbFormat = static_cast<BYTE*>(::CoTaskMemAlloc(src->cbFormat));
            if (!dst->pbFormat) {
                dst->cbFormat = 0;
                return E_OUTOFMEMORY;
            }
            std::memcpy(dst->pbFormat, src->pbFormat, src->cbFormat);
        }
        if (src->pUnk) {
            src->pUnk->AddRef();
            dst->pUnk = src->pUnk;
        }
        return S_OK;
    }

    AM_MEDIA_TYPE* alloc_media_type_copy(const AM_MEDIA_TYPE& src) {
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
        explicit SingleMediaTypeEnum(const AM_MEDIA_TYPE& mt, ULONG index = 0) : index_(index) {
            copy_media_type(&mt_, &mt);
            g_dll_refs.fetch_add(1, std::memory_order_relaxed);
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
            index_ = std::min<ULONG>(1, index_ + cMediaTypes);
            return index_ < 1 ? S_OK : S_FALSE;
        }
        HRESULT STDMETHODCALLTYPE Reset() override {
            index_ = 0;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Clone(IEnumMediaTypes** ppEnum) override {
            if (!ppEnum)
                return E_POINTER;
            *ppEnum = new SingleMediaTypeEnum(mt_, index_);
            return S_OK;
        }

    private:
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
            index_ = std::min<ULONG>(1, index_ + cPins);
            return index_ < 1 ? S_OK : S_FALSE;
        }
        HRESULT STDMETHODCALLTYPE Reset() override {
            index_ = 0;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Clone(IEnumPins** ppEnum) override {
            if (!ppEnum)
                return E_POINTER;
            *ppEnum = new SinglePinEnum(pin_, index_);
            return S_OK;
        }

    private:
        std::atomic<LONG> refs_{1};
        IPin* pin_ = nullptr;
        ULONG index_ = 0;
    };

    class DCaptureVirtualCamPin final : public IPin, public IAMStreamConfig, public IKsPropertySet {
    public:
        explicit DCaptureVirtualCamPin(DCaptureVirtualCamFilter* filter) : filter_(filter) {
            init_rgb24_media_type(&current_mt_, kDefaultWidth, kDefaultHeight, kDefaultAvgTimePerFrame);
            g_dll_refs.fetch_add(1, std::memory_order_relaxed);
        }
        ~DCaptureVirtualCamPin() {
            stop_streaming();
            disconnect_internal();
            free_media_type(current_mt_);
            g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
        }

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

        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(refs_.fetch_add(1) + 1); }
        ULONG STDMETHODCALLTYPE Release() override {
            const LONG r = refs_.fetch_sub(1) - 1;
            if (r == 0)
                delete this;
            return static_cast<ULONG>(r);
        }

        // IPin
        HRESULT STDMETHODCALLTYPE Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override {
            if (!pReceivePin)
                return E_POINTER;
            std::lock_guard<std::mutex> lock(mutex_);
            if (connected_pin_)
                return VFW_E_ALREADY_CONNECTED;

            if (pmt) {
                if (FAILED(validate_media_type(*pmt)))
                    return VFW_E_TYPE_NOT_ACCEPTED;
                free_media_type(current_mt_);
                copy_media_type(&current_mt_, pmt);
            } else {
                refresh_default_from_shm_locked();
            }

            HRESULT hr = pReceivePin->ReceiveConnection(static_cast<IPin*>(this), &current_mt_);
            if (FAILED(hr))
                return hr;

            IMemInputPin* mem_in = nullptr;
            hr = pReceivePin->QueryInterface(IID_IMemInputPin, reinterpret_cast<void**>(&mem_in));
            if (FAILED(hr) || !mem_in) {
                pReceivePin->Disconnect();
                return VFW_E_NO_TRANSPORT;
            }

            IMemAllocator* alloc = nullptr;
            hr = mem_in->GetAllocator(&alloc);
            if (FAILED(hr) || !alloc) {
                hr = ::CoCreateInstance(CLSID_MemoryAllocator,
                                        nullptr,
                                        CLSCTX_INPROC_SERVER,
                                        IID_IMemAllocator,
                                        reinterpret_cast<void**>(&alloc));
            }
            if (FAILED(hr) || !alloc) {
                mem_in->Release();
                pReceivePin->Disconnect();
                return hr;
            }

            ALLOCATOR_PROPERTIES req{};
            req.cBuffers = 2;
            req.cbBuffer = static_cast<LONG>(current_mt_.lSampleSize);
            req.cbAlign = 1;
            ALLOCATOR_PROPERTIES actual{};
            hr = alloc->SetProperties(&req, &actual);
            if (SUCCEEDED(hr))
                hr = mem_in->NotifyAllocator(alloc, FALSE);
            if (FAILED(hr)) {
                alloc->Release();
                mem_in->Release();
                pReceivePin->Disconnect();
                return hr;
            }

            pReceivePin->AddRef();
            connected_pin_ = pReceivePin;
            mem_input_pin_ = mem_in;
            allocator_ = alloc;
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }

        HRESULT STDMETHODCALLTYPE Disconnect() override {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_pin_)
                return S_FALSE;
            disconnect_internal();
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
            *ppEnum = new SingleMediaTypeEnum(current_mt_);
            return S_OK;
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
            std::lock_guard<std::mutex> lock(mutex_);
            if (connected_pin_)
                return VFW_E_ALREADY_CONNECTED;
            const HRESULT hr = validate_media_type(*pmt);
            if (FAILED(hr))
                return hr;
            free_media_type(current_mt_);
            return copy_media_type(&current_mt_, pmt);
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
            *ppmt = alloc_media_type_copy(current_mt_);
            if (!*ppmt)
                return E_OUTOFMEMORY;

            auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(current_mt_.pbFormat);
            auto* scc = reinterpret_cast<VIDEO_STREAM_CONFIG_CAPS*>(pSCC);
            std::memset(scc, 0, sizeof(*scc));
            scc->guid = FORMAT_VideoInfo;
            scc->VideoStandard = AnalogVideo_None;
            scc->InputSize = {vih->bmiHeader.biWidth, std::abs(vih->bmiHeader.biHeight)};
            scc->MinCroppingSize = {160, 120};
            scc->MaxCroppingSize = {3840, 2160};
            scc->CropGranularityX = 2;
            scc->CropGranularityY = 2;
            scc->MinOutputSize = {160, 120};
            scc->MaxOutputSize = {3840, 2160};
            scc->OutputGranularityX = 2;
            scc->OutputGranularityY = 2;
            scc->MinFrameInterval = 166667; // 60 fps
            scc->MaxFrameInterval = 10000000; // 1 fps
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

        HRESULT start_streaming() {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_pin_ || !allocator_ || !mem_input_pin_)
                return S_OK;
            if (streaming_.load(std::memory_order_acquire))
                return S_OK;
            const HRESULT hr = allocator_->Commit();
            if (FAILED(hr))
                return hr;
            streaming_.store(true, std::memory_order_release);
            delivery_thread_ = std::thread(&DCaptureVirtualCamPin::delivery_loop, this);
            return S_OK;
        }

        void stop_streaming() {
            streaming_.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (allocator_)
                    allocator_->Decommit();
            }
            if (delivery_thread_.joinable())
                delivery_thread_.join();
        }

    private:
        HRESULT validate_media_type(const AM_MEDIA_TYPE& mt) const {
            if (mt.majortype != MEDIATYPE_Video || mt.subtype != MEDIASUBTYPE_RGB24 || mt.formattype != FORMAT_VideoInfo)
                return VFW_E_TYPE_NOT_ACCEPTED;
            if (mt.cbFormat < sizeof(VIDEOINFOHEADER) || !mt.pbFormat)
                return VFW_E_TYPE_NOT_ACCEPTED;
            const auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat);
            if (vih->bmiHeader.biWidth < 2 || vih->bmiHeader.biHeight < 2 || vih->bmiHeader.biBitCount != 24)
                return VFW_E_TYPE_NOT_ACCEPTED;
            return S_OK;
        }

        void refresh_default_from_shm_locked() {
            if (connected_pin_)
                return;
            HANDLE hmap = ::OpenFileMappingW(FILE_MAP_READ, FALSE, kShmName);
            if (!hmap)
                return;
            void* view = ::MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, sizeof(dcapture::VirtualCameraSharedHeader));
            if (view) {
                dcapture::VirtualCameraSharedHeader hdr{};
                std::memcpy(&hdr, view, sizeof(hdr));
                if (hdr.magic == dcapture::kVirtualCameraShmMagic && hdr.version == dcapture::kVirtualCameraShmVersion
                    && hdr.active != 0 && hdr.width >= 2 && hdr.height >= 2 && hdr.width <= 16384 && hdr.height <= 16384) {
                    const REFERENCE_TIME interval = (hdr.fps_num > 0 && hdr.fps_den > 0)
                                                        ? static_cast<REFERENCE_TIME>(
                                                              (10000000ULL * hdr.fps_den) / hdr.fps_num)
                                                        : kDefaultAvgTimePerFrame;
                    free_media_type(current_mt_);
                    init_rgb24_media_type(&current_mt_, static_cast<LONG>(hdr.width), static_cast<LONG>(hdr.height), interval);
                }
                ::UnmapViewOfFile(view);
            }
            ::CloseHandle(hmap);
        }

        void disconnect_internal() {
            if (allocator_) {
                allocator_->Decommit();
                allocator_->Release();
                allocator_ = nullptr;
            }
            if (mem_input_pin_) {
                mem_input_pin_->Release();
                mem_input_pin_ = nullptr;
            }
            if (connected_pin_) {
                connected_pin_->Release();
                connected_pin_ = nullptr;
            }
        }

        void delivery_loop() {
            LONG width = kDefaultWidth;
            LONG height = kDefaultHeight;
            REFERENCE_TIME frame_interval = kDefaultAvgTimePerFrame;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (current_mt_.pbFormat && current_mt_.cbFormat >= sizeof(VIDEOINFOHEADER)) {
                    const auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(current_mt_.pbFormat);
                    width = vih->bmiHeader.biWidth;
                    height = std::abs(vih->bmiHeader.biHeight);
                    if (vih->AvgTimePerFrame > 0)
                        frame_interval = vih->AvgTimePerFrame;
                }
            }
            const DWORD dst_stride = aligned_bgr24_stride(width);
            const DWORD dst_size = dst_stride * static_cast<DWORD>(height);
            const DWORD sleep_ms = std::max<DWORD>(1u, static_cast<DWORD>(frame_interval / 10000));

            HANDLE hmap = nullptr;
            const uint8_t* view = nullptr;
            size_t view_size = 0;
            std::vector<uint8_t> scratch;
            REFERENCE_TIME stream_ts = 0;

            while (streaming_.load(std::memory_order_acquire)) {
                IMediaSample* sample = nullptr;
                HRESULT hr = allocator_->GetBuffer(&sample, nullptr, nullptr, 0);
                if (FAILED(hr) || !sample) {
                    ::Sleep(5);
                    continue;
                }

                BYTE* sample_buf = nullptr;
                hr = sample->GetPointer(&sample_buf);
                if (SUCCEEDED(hr) && sample_buf && static_cast<DWORD>(sample->GetSize()) >= dst_size) {
                    bool copied = false;
                    if (!hmap) {
                        hmap = ::OpenFileMappingW(FILE_MAP_READ, FALSE, kShmName);
                        if (hmap) {
                            void* hdr_view = ::MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, sizeof(dcapture::VirtualCameraSharedHeader));
                            if (hdr_view) {
                                dcapture::VirtualCameraSharedHeader hdr{};
                                std::memcpy(&hdr, hdr_view, sizeof(hdr));
                                ::UnmapViewOfFile(hdr_view);
                                if (hdr.magic == dcapture::kVirtualCameraShmMagic
                                    && hdr.version == dcapture::kVirtualCameraShmVersion && hdr.width >= 2
                                    && hdr.height >= 2 && hdr.width <= 16384 && hdr.height <= 16384
                                    && hdr.stride >= hdr.width * 3u) {
                                    view_size = sizeof(dcapture::VirtualCameraSharedHeader)
                                                + static_cast<size_t>(hdr.stride) * hdr.height;
                                    view = static_cast<const uint8_t*>(::MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, view_size));
                                }
                            }
                            if (!view) {
                                ::CloseHandle(hmap);
                                hmap = nullptr;
                            }
                        }
                    }

                    if (view) {
                        const auto* hdr = reinterpret_cast<const dcapture::VirtualCameraSharedHeader*>(view);
                        const uint32_t active = hdr->active;
                        ::MemoryBarrier();
                        if (active != 0 && hdr->magic == dcapture::kVirtualCameraShmMagic
                            && hdr->version == dcapture::kVirtualCameraShmVersion
                            && hdr->pix_fmt == static_cast<uint32_t>(dcapture::VirtualCameraPixelFormat::Bgr24)) {
                            const size_t expected_size = sizeof(dcapture::VirtualCameraSharedHeader)
                                                         + static_cast<size_t>(hdr->stride) * hdr->height;
                            if (expected_size <= view_size) {
                                for (int attempt = 0; attempt < 3; ++attempt) {
                                    const uint64_t seq1 = hdr->seq;
                                    ::MemoryBarrier();
                                    if ((seq1 & 1u) != 0)
                                        continue;
                                    const size_t payload_bytes = static_cast<size_t>(hdr->stride) * hdr->height;
                                    if (scratch.size() < payload_bytes)
                                        scratch.resize(payload_bytes);
                                    std::memcpy(scratch.data(), view + sizeof(dcapture::VirtualCameraSharedHeader), payload_bytes);
                                    ::MemoryBarrier();
                                    const uint64_t seq2 = hdr->seq;
                                    if (seq1 == seq2 && (seq2 & 1u) == 0) {
                                        scale_copy_bottom_up_bgr24(scratch.data(),
                                                                   hdr->stride,
                                                                   hdr->width,
                                                                   hdr->height,
                                                                   sample_buf,
                                                                   dst_stride,
                                                                   static_cast<uint32_t>(width),
                                                                   static_cast<uint32_t>(height));
                                        copied = true;
                                        break;
                                    }
                                }
                            } else {
                                ::UnmapViewOfFile(view);
                                view = nullptr;
                                ::CloseHandle(hmap);
                                hmap = nullptr;
                            }
                        } else if (active == 0) {
                            ::UnmapViewOfFile(view);
                            view = nullptr;
                            ::CloseHandle(hmap);
                            hmap = nullptr;
                        }
                    }

                    if (!copied)
                        std::memset(sample_buf, 0, dst_size);

                    sample->SetActualDataLength(static_cast<LONG>(dst_size));
                    REFERENCE_TIME start_ts = stream_ts;
                    REFERENCE_TIME end_ts = stream_ts + frame_interval;
                    stream_ts = end_ts;
                    sample->SetTime(&start_ts, &end_ts);
                    sample->SetSyncPoint(TRUE);
                    mem_input_pin_->Receive(sample);
                }

                sample->Release();
                ::Sleep(sleep_ms);
            }

            if (view)
                ::UnmapViewOfFile(view);
            if (hmap)
                ::CloseHandle(hmap);
        }

        std::atomic<LONG> refs_{1};
        DCaptureVirtualCamFilter* filter_ = nullptr;
        std::mutex mutex_;
        AM_MEDIA_TYPE current_mt_{};
        IPin* connected_pin_ = nullptr;
        IMemInputPin* mem_input_pin_ = nullptr;
        IMemAllocator* allocator_ = nullptr;
        std::atomic<bool> streaming_{false};
        std::thread delivery_thread_;
    };

    class DCaptureVirtualCamFilter final : public IBaseFilter, public IAMFilterMiscFlags {
    public:
        DCaptureVirtualCamFilter() : pin_(new DCaptureVirtualCamPin(this)) {
            g_dll_refs.fetch_add(1, std::memory_order_relaxed);
        }
        ~DCaptureVirtualCamFilter() {
            if (pin_) {
                pin_->stop_streaming();
                pin_->Release();
            }
            if (clock_)
                clock_->Release();
            g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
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
            pin_->stop_streaming();
            state_ = State_Stopped;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Pause() override {
            if (state_ == State_Stopped) {
                const HRESULT hr = pin_->start_streaming();
                if (FAILED(hr))
                    return hr;
            }
            state_ = State_Paused;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override {
            if (state_ == State_Stopped) {
                const HRESULT hr = pin_->start_streaming();
                if (FAILED(hr))
                    return hr;
            }
            state_ = State_Running;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override {
            if (!State)
                return E_POINTER;
            *State = state_;
            return state_ == State_Paused ? VFW_S_CANT_CUE : S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override {
            std::lock_guard<std::mutex> lock(mutex_);
            if (clock_)
                clock_->Release();
            clock_ = pClock;
            if (clock_)
                clock_->AddRef();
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
            *ppEnum = new SinglePinEnum(static_cast<IPin*>(pin_));
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override {
            if (!Id || !ppPin)
                return E_POINTER;
            if (std::wcscmp(Id, kPinName) == 0) {
                pin_->AddRef();
                *ppPin = static_cast<IPin*>(pin_);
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
        std::mutex mutex_;
        FILTER_STATE state_ = State_Stopped;
        IFilterGraph* graph_ = nullptr;
        IReferenceClock* clock_ = nullptr;
        wchar_t name_[MAX_FILTER_NAME] = L"DCapture Virtual Cam";
        DCaptureVirtualCamPin* pin_ = nullptr;
    };

    HRESULT STDMETHODCALLTYPE DCaptureVirtualCamPin::QueryPinInfo(PIN_INFO* pInfo) {
        if (!pInfo)
            return E_POINTER;
        pInfo->pFilter = static_cast<IBaseFilter*>(filter_);
        if (filter_)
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
            auto* filter = new DCaptureVirtualCamFilter();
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
    auto* factory = new DCaptureClassFactory();
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllRegisterServer(void) {
    wchar_t module_path[MAX_PATH] = {};
    if (::GetModuleFileNameW(g_module, module_path, MAX_PATH) == 0)
        return HRESULT_FROM_WIN32(::GetLastError());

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
    ::RegDeleteKeyW(HKEY_CLASSES_ROOT, inproc_key.c_str());
    ::RegDeleteKeyW(HKEY_CLASSES_ROOT, clsid_key.c_str());
    return S_OK;
}
