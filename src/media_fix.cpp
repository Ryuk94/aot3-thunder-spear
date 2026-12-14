#include "media_fix.h"
#include "iat_utils.h"
#include "ipc_shm.h"
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace aot3::media {

namespace {

// Explicit GUID definitions to avoid link library mismatches across MinGW versions.
static const GUID kIID_IUnknown = {
    0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};
static const GUID kIID_IMFSourceReader = {
    0x70ae66f2, 0xc809, 0x4e4f, {0x89, 0x15, 0xbd, 0xcb, 0x40, 0x6b, 0x79, 0x93}
};
static const GUID kIID_IMFDXGIDeviceManager = {
    0xeb533d5d, 0x2db6, 0x40f8, {0x97, 0xa9, 0x49, 0x46, 0x92, 0x01, 0x4f, 0x07}
};
static const GUID kIID_IMFDXGIBuffer = {
    0xe7174cfa, 0x1c9e, 0x48b1, {0x88, 0x66, 0x62, 0x62, 0x26, 0xbf, 0xc2, 0x58}
};
static const GUID kIID_IMFMediaBuffer = {
    0x045fa593, 0x8799, 0x42b8, {0xbc, 0x8d, 0x89, 0x68, 0xc6, 0x45, 0x35, 0x07}
};
static const GUID kIID_IMF2DBuffer = {
    0x7dc9d5f9, 0x9ed9, 0x44ec, {0x9b, 0xbf, 0x06, 0x00, 0xbb, 0x58, 0x9f, 0xbb}
};
static const GUID kIID_ID3D11Device = {
    0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}
};
static const GUID kIID_ID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}
};

// Media Foundation attribute & format GUIDs
static const GUID kMF_SOURCE_READER_D3D_MANAGER = {
    0xec822da2, 0xe1e9, 0x4b29, {0xa0, 0xd8, 0x56, 0x3c, 0x71, 0x9f, 0x52, 0x69}
};
static const GUID kMF_READWRITE_ENABLE_HARDWARE_TRANSFORMS = {
    0xa634a91c, 0x822b, 0x41b9, {0xa4, 0x94, 0x4d, 0xe4, 0x64, 0x36, 0x12, 0xb0}
};
static const GUID kMF_MT_MAJOR_TYPE = {
    0x48eba18e, 0xf8c9, 0x4687, {0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f}
};
static const GUID kMF_MT_SUBTYPE = {
    0xf7e34c9a, 0x42e8, 0x4714, {0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5}
};
static const GUID kMF_MT_FRAME_SIZE = {
    0x1652c33d, 0xd6b2, 0x4012, {0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d}
};
static const GUID kMF_MT_DEFAULT_STRIDE = {
    0x644b4e48, 0x1e02, 0x4516, {0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6}
};
static const GUID kMFMediaType_Video = {
    0x73646976, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID kMFVideoFormat_NV12 = {
    0x3231564e, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID kMFVideoFormat_I420 = {
    0x30323449, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID kMFVideoFormat_IYUV = {
    0x56555949, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID kMFVideoFormat_YUY2 = {
    0x32595559, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID kMFVideoFormat_RGB32 = {
    0x00000016, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID kMFVideoFormat_ARGB32 = {
    0x00000015, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

static inline bool GuidEq(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

using FnMFCreateSourceReaderFromByteStream = HRESULT(STDAPICALLTYPE*)(
    IMFByteStream*, IMFAttributes*, IMFSourceReader**);
using FnMFCreateAttributes = HRESULT(STDAPICALLTYPE*)(IMFAttributes**, UINT32);
using FnMFCreateDXGISurfaceBuffer = HRESULT(STDAPICALLTYPE*)(
    REFIID, IUnknown*, UINT, BOOL, IMFMediaBuffer**);

FnMFCreateSourceReaderFromByteStream g_origCreateReader = nullptr;
FnMFCreateAttributes g_fnCreateAttributes = nullptr;
FnMFCreateDXGISurfaceBuffer g_fnCreateDxgiSurfaceBuffer = nullptr;

std::atomic<bool> g_mfHooked{false};
std::atomic<uint32_t> g_readersCreated{0};
std::atomic<uint32_t> g_hwDisabledCount{0};
std::atomic<uint32_t> g_fallbackCount{0};
std::atomic<uint64_t> g_bridgedFrames{0};
std::atomic<uint32_t> g_bridgeErrors{0};

// Minimal fallback COM wrapper implementing IMFMediaBuffer + IMFDXGIBuffer in case
// MFCreateDXGISurfaceBuffer is unavailable or rejects a texture format.
class FallbackDxgiBuffer final : public IMFMediaBuffer, public IMFDXGIBuffer {
public:
    FallbackDxgiBuffer(ID3D11Texture2D* tex, UINT subres, DWORD len)
        : m_tex(tex), m_subres(subres), m_len(len) {
        if (m_tex) m_tex->AddRef();
    }

    ~FallbackDxgiBuffer() {
        if (m_tex) m_tex->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (GuidEq(riid, kIID_IUnknown) || GuidEq(riid, kIID_IMFMediaBuffer)) {
            *ppv = static_cast<IMFMediaBuffer*>(this);
            AddRef();
            return S_OK;
        }
        if (GuidEq(riid, kIID_IMFDXGIBuffer)) {
            *ppv = static_cast<IMFDXGIBuffer*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IMFMediaBuffer
    HRESULT STDMETHODCALLTYPE Lock(BYTE**, DWORD*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Unlock() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCurrentLength(DWORD* pcbCurrentLength) override {
        if (!pcbCurrentLength) return E_POINTER;
        *pcbCurrentLength = m_len;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentLength(DWORD cbCurrentLength) override {
        m_len = cbCurrentLength;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMaxLength(DWORD* pcbMaxLength) override {
        if (!pcbMaxLength) return E_POINTER;
        *pcbMaxLength = m_len;
        return S_OK;
    }

    // IMFDXGIBuffer
    HRESULT STDMETHODCALLTYPE GetResource(REFIID riid, LPVOID* ppvObject) override {
        if (!m_tex || !ppvObject) return E_POINTER;
        return m_tex->QueryInterface(riid, ppvObject);
    }
    HRESULT STDMETHODCALLTYPE GetSubresourceIndex(UINT* puSubresource) override {
        if (!puSubresource) return E_POINTER;
        *puSubresource = m_subres;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetUnknown(REFIID, REFIID, LPVOID* ppvObject) override {
        if (ppvObject) *ppvObject = nullptr;
        return MF_E_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE SetUnknown(REFIID, IUnknown*) override {
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG> m_ref{1};
    ID3D11Texture2D* m_tex = nullptr;
    UINT m_subres = 0;
    DWORD m_len = 0;
};

struct StreamMeta {
    bool known = false;
    bool isVideo = false;
    bool isI420 = false;
    UINT width = 0;
    UINT height = 0;
    INT32 defaultStride = 0;
    DXGI_FORMAT dxgiFmt = DXGI_FORMAT_UNKNOWN;
};

// Wraps IMFSourceReader so CPU NV12/I420/BGRA frames decoded by Proton's winegstreamer
// (which sets MF_SA_D3D11_AWARE=FALSE) are uploaded into D3D11 textures on AOT3's own
// IMFDXGIDeviceManager and exposed as genuine IMFDXGIBuffers for VideoProcessorBlt.
class DxgiBridgeSourceReader final : public IMFSourceReader {
public:
    DxgiBridgeSourceReader(IMFSourceReader* inner, IMFDXGIDeviceManager* mgr, uint32_t readerId)
        : m_inner(inner), m_mgr(mgr), m_readerId(readerId) {
        if (m_inner) m_inner->AddRef();
        if (m_mgr) m_mgr->AddRef();
    }

    ~DxgiBridgeSourceReader() {
        ReleaseTextures();
        if (m_mgr && m_hDev) {
            m_mgr->CloseDeviceHandle(m_hDev);
            m_hDev = nullptr;
        }
        if (m_mgr) m_mgr->Release();
        if (m_inner) m_inner->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (GuidEq(riid, kIID_IUnknown) || GuidEq(riid, kIID_IMFSourceReader)) {
            *ppv = static_cast<IMFSourceReader*>(this);
            AddRef();
            return S_OK;
        }
        return m_inner->QueryInterface(riid, ppv);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return m_ref.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE GetStreamSelection(DWORD dwStreamIndex, BOOL* pfSelected) override {
        return m_inner->GetStreamSelection(dwStreamIndex, pfSelected);
    }

    HRESULT STDMETHODCALLTYPE SetStreamSelection(DWORD dwStreamIndex, BOOL fSelected) override {
        return m_inner->SetStreamSelection(dwStreamIndex, fSelected);
    }

    HRESULT STDMETHODCALLTYPE GetNativeMediaType(DWORD dwStreamIndex, DWORD dwMediaTypeIndex,
                                                 IMFMediaType** ppMediaType) override {
        return m_inner->GetNativeMediaType(dwStreamIndex, dwMediaTypeIndex, ppMediaType);
    }

    HRESULT STDMETHODCALLTYPE GetCurrentMediaType(DWORD dwStreamIndex, IMFMediaType** ppMediaType) override {
        return m_inner->GetCurrentMediaType(dwStreamIndex, ppMediaType);
    }

    HRESULT STDMETHODCALLTYPE SetCurrentMediaType(DWORD dwStreamIndex, DWORD* pdwReserved,
                                                  IMFMediaType* pMediaType) override {
        HRESULT hr = m_inner->SetCurrentMediaType(dwStreamIndex, pdwReserved, pMediaType);
        if (SUCCEEDED(hr)) {
            std::lock_guard<std::mutex> lock(m_mtx);
            InvalidateStreamCache(dwStreamIndex);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE SetCurrentPosition(REFGUID guidTimeFormat, REFPROPVARIANT varPosition) override {
        return m_inner->SetCurrentPosition(guidTimeFormat, varPosition);
    }

    HRESULT STDMETHODCALLTYPE Flush(DWORD dwStreamIndex) override {
        return m_inner->Flush(dwStreamIndex);
    }

    HRESULT STDMETHODCALLTYPE GetServiceForStream(DWORD dwStreamIndex, REFGUID guidService,
                                                  REFIID riid, LPVOID* ppvObject) override {
        return m_inner->GetServiceForStream(dwStreamIndex, guidService, riid, ppvObject);
    }

    HRESULT STDMETHODCALLTYPE GetPresentationAttribute(DWORD dwStreamIndex, REFGUID guidAttribute,
                                                       PROPVARIANT* pvarAttribute) override {
        return m_inner->GetPresentationAttribute(dwStreamIndex, guidAttribute, pvarAttribute);
    }

    HRESULT STDMETHODCALLTYPE ReadSample(DWORD dwStreamIndex,
                                         DWORD dwControlFlags,
                                         DWORD* pdwActualStreamIndex,
                                         DWORD* pdwStreamFlags,
                                         LONGLONG* pllTimestamp,
                                         IMFSample** ppSample) override {
        DWORD localActualIdx = dwStreamIndex;
        DWORD localFlags = 0;
        HRESULT hr = m_inner->ReadSample(dwStreamIndex, dwControlFlags,
                                         &localActualIdx, &localFlags,
                                         pllTimestamp, ppSample);
        if (pdwActualStreamIndex) *pdwActualStreamIndex = localActualIdx;
        if (pdwStreamFlags) *pdwStreamFlags = localFlags;

        if (FAILED(hr) || !ppSample || !*ppSample) {
            return hr;
        }

        if (localFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            std::lock_guard<std::mutex> lock(m_mtx);
            InvalidateStreamCache(localActualIdx);
        }

        BridgeSampleToDxgi(localActualIdx, *ppSample);
        return hr;
    }

private:
    static constexpr size_t kMaxCachedStreams = 8;
    static constexpr size_t kRingSize = 2;

    void InvalidateStreamCache(DWORD streamIdx) {
        if (streamIdx < kMaxCachedStreams) {
            m_streams[streamIdx].known = false;
        } else {
            for (auto& s : m_streams) s.known = false;
        }
    }

    void ReleaseTextures() {
        for (auto& t : m_gpuTex) {
            if (t) { t->Release(); t = nullptr; }
        }
        if (m_stagingTex) {
            m_stagingTex->Release();
            m_stagingTex = nullptr;
        }
        m_texW = 0;
        m_texH = 0;
        m_texFmt = DXGI_FORMAT_UNKNOWN;
        m_bindFlagsUsed = 0;
    }

    bool QueryStreamMetaLocked(DWORD streamIdx, StreamMeta& out) {
        if (streamIdx < kMaxCachedStreams && m_streams[streamIdx].known) {
            out = m_streams[streamIdx];
            return true;
        }

        IMFMediaType* pType = nullptr;
        if (FAILED(m_inner->GetCurrentMediaType(streamIdx, &pType)) || !pType) {
            return false;
        }

        StreamMeta meta{};
        meta.known = true;
        GUID major{};
        if (SUCCEEDED(pType->GetGUID(kMF_MT_MAJOR_TYPE, &major)) && GuidEq(major, kMFMediaType_Video)) {
            meta.isVideo = true;
            UINT64 frameSize = 0;
            if (SUCCEEDED(pType->GetUINT64(kMF_MT_FRAME_SIZE, &frameSize))) {
                meta.width = static_cast<UINT>(frameSize >> 32);
                meta.height = static_cast<UINT>(frameSize & 0xFFFFFFFFu);
            }
            UINT32 rawStride = 0;
            if (SUCCEEDED(pType->GetUINT32(kMF_MT_DEFAULT_STRIDE, &rawStride))) {
                meta.defaultStride = static_cast<INT32>(rawStride);
            }
            GUID sub{};
            if (SUCCEEDED(pType->GetGUID(kMF_MT_SUBTYPE, &sub))) {
                if (GuidEq(sub, kMFVideoFormat_NV12)) {
                    meta.dxgiFmt = DXGI_FORMAT_NV12;
                } else if (GuidEq(sub, kMFVideoFormat_I420) || GuidEq(sub, kMFVideoFormat_IYUV)) {
                    meta.dxgiFmt = DXGI_FORMAT_NV12;
                    meta.isI420 = true;
                } else if (GuidEq(sub, kMFVideoFormat_RGB32) || GuidEq(sub, kMFVideoFormat_ARGB32)) {
                    meta.dxgiFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
                } else if (GuidEq(sub, kMFVideoFormat_YUY2)) {
                    meta.dxgiFmt = DXGI_FORMAT_YUY2;
                }
            }
        }
        pType->Release();

        if (streamIdx < kMaxCachedStreams) {
            m_streams[streamIdx] = meta;
        }
        out = meta;
        return true;
    }

    bool EnsureTexturesLocked(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt) {
        if (fmt == DXGI_FORMAT_NV12) {
            w &= ~1u;
            h &= ~1u;
        }
        if (w == 0 || h == 0) return false;
        if (m_gpuTex[0] && m_texW == w && m_texH == h && m_texFmt == fmt) {
            return true;
        }

        ReleaseTextures();

        // Try bind flags in order of D3D11 VideoProcessor compatibility on DXVK & Windows.
        const UINT candidates[] = {
            D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE,
            D3D11_BIND_SHADER_RESOURCE,
            D3D11_BIND_DECODER,
            0u
        };

        HRESULT lastHr = E_FAIL;
        for (UINT bindFlags : candidates) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = w;
            desc.Height = h;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = fmt;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = bindFlags;

            ID3D11Texture2D* t0 = nullptr;
            ID3D11Texture2D* t1 = nullptr;
            lastHr = dev->CreateTexture2D(&desc, nullptr, &t0);
            if (SUCCEEDED(lastHr)) {
                lastHr = dev->CreateTexture2D(&desc, nullptr, &t1);
            }
            if (SUCCEEDED(lastHr) && t0 && t1) {
                m_gpuTex[0] = t0;
                m_gpuTex[1] = t1;
                m_bindFlagsUsed = bindFlags;
                break;
            }
            if (t0) t0->Release();
            if (t1) t1->Release();
        }

        if (!m_gpuTex[0]) {
            LogErrorOnce("CreateTexture2D(DEFAULT, %ux%u, fmt=%u) failed hr=0x%08x",
                         w, h, static_cast<unsigned>(fmt), static_cast<unsigned>(lastHr));
            return false;
        }

        // Optional staging texture for fast Map(WRITE) + CopyResource upload
        D3D11_TEXTURE2D_DESC stDesc{};
        stDesc.Width = w;
        stDesc.Height = h;
        stDesc.MipLevels = 1;
        stDesc.ArraySize = 1;
        stDesc.Format = fmt;
        stDesc.SampleDesc.Count = 1;
        stDesc.Usage = D3D11_USAGE_STAGING;
        stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        stDesc.BindFlags = 0;
        dev->CreateTexture2D(&stDesc, nullptr, &m_stagingTex);

        m_texW = w;
        m_texH = h;
        m_texFmt = fmt;
        return true;
    }

    static void CopyVideoPlanes(uint8_t* dst, UINT dstPitch,
                                const uint8_t* src, LONG srcPitch, DWORD srcLen,
                                UINT w, UINT h, DXGI_FORMAT fmt, bool isI420) {
        UINT absSrcPitch = srcPitch < 0 ? static_cast<UINT>(-srcPitch) : static_cast<UINT>(srcPitch);
        const uint8_t* srcEnd = src + srcLen;

        if (fmt == DXGI_FORMAT_NV12) {
            if (absSrcPitch == 0) absSrcPitch = w;
            // Y plane: h rows of w bytes
            for (UINT y = 0; y < h; ++y) {
                UINT srcRowIdx = (srcPitch < 0) ? (h - 1 - y) : y;
                const uint8_t* sRow = src + static_cast<size_t>(srcRowIdx) * absSrcPitch;
                if (sRow + w > srcEnd) break;
                std::memcpy(dst + static_cast<size_t>(y) * dstPitch, sRow, w);
            }
            // UV plane: h/2 rows of w bytes
            UINT uvH = h / 2;
            uint8_t* dstUV = dst + static_cast<size_t>(h) * dstPitch;
            if (!isI420) {
                const uint8_t* srcUV = src + static_cast<size_t>(h) * absSrcPitch;
                for (UINT y = 0; y < uvH; ++y) {
                    const uint8_t* sRow = srcUV + static_cast<size_t>(y) * absSrcPitch;
                    if (sRow + w > srcEnd) break;
                    std::memcpy(dstUV + static_cast<size_t>(y) * dstPitch, sRow, w);
                }
            } else {
                // Convert planar I420 (Y, U, V) -> semi-planar NV12 (Y, interleaved UV)
                UINT uvW = w / 2;
                UINT uvSrcPitch = absSrcPitch / 2;
                const uint8_t* srcU = src + static_cast<size_t>(h) * absSrcPitch;
                const uint8_t* srcV = srcU + static_cast<size_t>(uvH) * uvSrcPitch;
                for (UINT y = 0; y < uvH; ++y) {
                    const uint8_t* uRow = srcU + static_cast<size_t>(y) * uvSrcPitch;
                    const uint8_t* vRow = srcV + static_cast<size_t>(y) * uvSrcPitch;
                    if (uRow + uvW > srcEnd || vRow + uvW > srcEnd) break;
                    uint8_t* dRow = dstUV + static_cast<size_t>(y) * dstPitch;
                    for (UINT x = 0; x < uvW; ++x) {
                        dRow[x * 2 + 0] = uRow[x];
                        dRow[x * 2 + 1] = vRow[x];
                    }
                }
            }
        } else {
            UINT rowBytes = (fmt == DXGI_FORMAT_B8G8R8A8_UNORM) ? (w * 4) : (w * 2);
            if (absSrcPitch == 0) absSrcPitch = rowBytes;
            UINT copyBytes = std::min(rowBytes, std::min(dstPitch, absSrcPitch));
            for (UINT y = 0; y < h; ++y) {
                UINT srcRowIdx = (srcPitch < 0) ? (h - 1 - y) : y;
                const uint8_t* sRow = src + static_cast<size_t>(srcRowIdx) * absSrcPitch;
                if (sRow + copyBytes > srcEnd) break;
                std::memcpy(dst + static_cast<size_t>(y) * dstPitch, sRow, copyBytes);
            }
        }
    }

    void BridgeSampleToDxgi(DWORD streamIdx, IMFSample* pSample) {
        IMFMediaBuffer* pBuf = nullptr;
        if (FAILED(pSample->GetBufferByIndex(0, &pBuf)) || !pBuf) {
            return;
        }

        // If the runtime ALREADY produced an IMFDXGIBuffer (Windows or future Proton), pass through untouched.
        IMFDXGIBuffer* existingDxgi = nullptr;
        if (SUCCEEDED(pBuf->QueryInterface(kIID_IMFDXGIBuffer, reinterpret_cast<void**>(&existingDxgi))) && existingDxgi) {
            existingDxgi->Release();
            pBuf->Release();
            return;
        }

        std::lock_guard<std::mutex> lock(m_mtx);

        StreamMeta meta{};
        if (!QueryStreamMetaLocked(streamIdx, meta) || !meta.isVideo ||
            meta.dxgiFmt == DXGI_FORMAT_UNKNOWN || meta.width == 0 || meta.height == 0) {
            pBuf->Release();
            return;
        }

        // Lock CPU buffer (prefer IMF2DBuffer for exact pitch, fall back to IMFMediaBuffer::Lock)
        IMF2DBuffer* p2d = nullptr;
        BYTE* srcPtr = nullptr;
        LONG srcPitch = meta.defaultStride;
        DWORD srcCurLen = 0;
        bool locked2d = false;

        if (SUCCEEDED(pBuf->QueryInterface(kIID_IMF2DBuffer, reinterpret_cast<void**>(&p2d))) && p2d) {
            if (SUCCEEDED(p2d->Lock2D(&srcPtr, &srcPitch)) && srcPtr) {
                locked2d = true;
                DWORD contLen = 0;
                if (SUCCEEDED(p2d->GetContiguousLength(&contLen)) && contLen > 0) {
                    srcCurLen = contLen;
                } else {
                    UINT absP = srcPitch < 0 ? static_cast<UINT>(-srcPitch) : static_cast<UINT>(srcPitch);
                    srcCurLen = (meta.dxgiFmt == DXGI_FORMAT_NV12) ? (absP * (meta.height + meta.height / 2))
                                                                   : (absP * meta.height);
                }
            } else {
                p2d->Release();
                p2d = nullptr;
            }
        }

        if (!locked2d) {
            DWORD maxLen = 0;
            if (FAILED(pBuf->Lock(&srcPtr, &maxLen, &srcCurLen)) || !srcPtr) {
                pBuf->Release();
                return;
            }
            if (srcPitch == 0) {
                srcPitch = (meta.dxgiFmt == DXGI_FORMAT_NV12) ? static_cast<LONG>(meta.width)
                         : (meta.dxgiFmt == DXGI_FORMAT_B8G8R8A8_UNORM) ? static_cast<LONG>(meta.width * 4)
                         : static_cast<LONG>(meta.width * 2);
            }
        }

        auto unlockSrc = [&]() {
            if (locked2d && p2d) {
                p2d->Unlock2D();
                p2d->Release();
            } else {
                pBuf->Unlock();
            }
            pBuf->Release();
        };

        // Acquire ID3D11Device via IMFDXGIDeviceManager
        if (!m_hDev) {
            HRESULT hrOpen = m_mgr->OpenDeviceHandle(&m_hDev);
            if (FAILED(hrOpen) || !m_hDev) {
                LogErrorOnce("OpenDeviceHandle failed hr=0x%08x", static_cast<unsigned>(hrOpen));
                unlockSrc();
                return;
            }
        }

        ID3D11Device* dev = nullptr;
        HRESULT hrLock = m_mgr->LockDevice(m_hDev, kIID_ID3D11Device, reinterpret_cast<void**>(&dev), TRUE);
        if (hrLock == MF_E_DXGI_NEW_VIDEO_DEVICE) {
            ReleaseTextures();
            m_mgr->CloseDeviceHandle(m_hDev);
            m_hDev = nullptr;
            if (SUCCEEDED(m_mgr->OpenDeviceHandle(&m_hDev)) && m_hDev) {
                hrLock = m_mgr->LockDevice(m_hDev, kIID_ID3D11Device, reinterpret_cast<void**>(&dev), TRUE);
            }
        }
        if (FAILED(hrLock) || !dev) {
            LogErrorOnce("LockDevice(ID3D11Device) failed hr=0x%08x", static_cast<unsigned>(hrLock));
            unlockSrc();
            return;
        }

        bool uploaded = false;
        const char* uploadMode = "none";
        UINT dstPitchLogged = 0;
        ID3D11Texture2D* targetTex = nullptr;

        if (EnsureTexturesLocked(dev, meta.width, meta.height, meta.dxgiFmt)) {
            targetTex = m_gpuTex[m_ringIdx];
            m_ringIdx = (m_ringIdx + 1) % kRingSize;

            ID3D11DeviceContext* ctx = nullptr;
            dev->GetImmediateContext(&ctx);
            if (ctx) {
                if (m_stagingTex) {
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    HRESULT hrMap = ctx->Map(m_stagingTex, 0, D3D11_MAP_WRITE, 0, &mapped);
                    if (SUCCEEDED(hrMap) && mapped.pData) {
                        CopyVideoPlanes(static_cast<uint8_t*>(mapped.pData), mapped.RowPitch,
                                        srcPtr, srcPitch, srcCurLen,
                                        m_texW, m_texH, m_texFmt, meta.isI420);
                        ctx->Unmap(m_stagingTex, 0);
                        ctx->CopyResource(targetTex, m_stagingTex);
                        dstPitchLogged = mapped.RowPitch;
                        uploadMode = "staging+CopyResource";
                        uploaded = true;
                    }
                }
                if (!uploaded) {
                    UINT tightPitch = (m_texFmt == DXGI_FORMAT_NV12) ? m_texW
                                    : (m_texFmt == DXGI_FORMAT_B8G8R8A8_UNORM) ? (m_texW * 4)
                                    : (m_texW * 2);
                    size_t tightRows = (m_texFmt == DXGI_FORMAT_NV12) ? (m_texH + m_texH / 2) : m_texH;
                    m_packBuf.resize(static_cast<size_t>(tightPitch) * tightRows);
                    CopyVideoPlanes(m_packBuf.data(), tightPitch,
                                    srcPtr, srcPitch, srcCurLen,
                                    m_texW, m_texH, m_texFmt, meta.isI420);
                    ctx->UpdateSubresource(targetTex, 0, nullptr, m_packBuf.data(), tightPitch, 0);
                    dstPitchLogged = tightPitch;
                    uploadMode = "UpdateSubresource";
                    uploaded = true;
                }
                ctx->Release();
            }
        }

        // Wrap uploaded ID3D11Texture2D into an IMFDXGIBuffer (keep ref before releasing device lock)
        IMFMediaBuffer* dxgiBuf = nullptr;
        const char* wrapperName = "none";
        if (uploaded && targetTex) {
            if (g_fnCreateDxgiSurfaceBuffer) {
                HRESULT hrWrap = g_fnCreateDxgiSurfaceBuffer(kIID_ID3D11Texture2D, targetTex, 0, FALSE, &dxgiBuf);
                if (SUCCEEDED(hrWrap) && dxgiBuf) {
                    wrapperName = "MFCreateDXGISurfaceBuffer";
                }
            }
            if (!dxgiBuf) {
                dxgiBuf = new FallbackDxgiBuffer(targetTex, 0, srcCurLen);
                wrapperName = "FallbackDxgiBuffer";
            }
            if (dxgiBuf) {
                dxgiBuf->SetCurrentLength(srcCurLen);
            }
        }

        dev->Release();
        m_mgr->UnlockDevice(m_hDev, FALSE);
        unlockSrc();

        if (dxgiBuf) {
            pSample->RemoveAllBuffers();
            pSample->AddBuffer(dxgiBuf);
            dxgiBuf->Release();

            uint64_t total = g_bridgedFrames.fetch_add(1, std::memory_order_relaxed) + 1;
            if (!m_loggedFirstFrame) {
                m_loggedFirstFrame = true;
                LogMsg("MediaFix: Reader #%u bridged CPU->DXGI video frame #%llu (%ux%u fmt=%u i420=%d srcPitch=%ld dstPitch=%u bind=0x%x via %s + %s).",
                       m_readerId, static_cast<unsigned long long>(total),
                       m_texW, m_texH, static_cast<unsigned>(m_texFmt), meta.isI420 ? 1 : 0,
                       static_cast<long>(srcPitch), dstPitchLogged, m_bindFlagsUsed,
                       uploadMode, wrapperName);
            }
        }
    }

    template <typename... Args>
    void LogErrorOnce(const char* fmt, Args... args) {
        g_bridgeErrors.fetch_add(1, std::memory_order_relaxed);
        if (!m_loggedError) {
            m_loggedError = true;
            char msg[256];
            std::snprintf(msg, sizeof(msg), fmt, args...);
            LogMsg("MediaFix: Reader #%u DXGI bridge error: %s", m_readerId, msg);
        }
    }

    std::atomic<ULONG> m_ref{1};
    IMFSourceReader* m_inner = nullptr;
    IMFDXGIDeviceManager* m_mgr = nullptr;
    HANDLE m_hDev = nullptr;
    uint32_t m_readerId = 0;

    std::mutex m_mtx;
    StreamMeta m_streams[kMaxCachedStreams]{};
    ID3D11Texture2D* m_gpuTex[kRingSize]{};
    ID3D11Texture2D* m_stagingTex = nullptr;
    UINT m_texW = 0;
    UINT m_texH = 0;
    DXGI_FORMAT m_texFmt = DXGI_FORMAT_UNKNOWN;
    UINT m_bindFlagsUsed = 0;
    size_t m_ringIdx = 0;
    std::vector<uint8_t> m_packBuf;
    bool m_loggedFirstFrame = false;
    bool m_loggedError = false;
};

HRESULT STDAPICALLTYPE HookMFCreateSourceReaderFromByteStream(
    IMFByteStream* pByteStream,
    IMFAttributes* pAttributes,
    IMFSourceReader** ppSourceReader) {

    if (!g_cfg.fixCutsceneBlackScreen) {
        return g_origCreateReader(pByteStream, pAttributes, ppSourceReader);
    }

    // Extract the game's IMFDXGIDeviceManager (if provided) so we can upload software-decoded
    // NV12 frames onto the game's exact ID3D11Device for VideoProcessorBlt.
    IMFDXGIDeviceManager* pDxgiMgr = nullptr;
    if (pAttributes) {
        pAttributes->GetUnknown(kMF_SOURCE_READER_D3D_MANAGER,
                                kIID_IMFDXGIDeviceManager,
                                reinterpret_cast<void**>(&pDxgiMgr));
    }

    // Keep MF_SOURCE_READER_D3D_MANAGER intact, and disable broken Wine hardware MFT transforms
    // so winegstreamer cleanly software-decodes VP9 via avdec_vp9/vp9dec.
    IMFAttributes* safeAttrs = nullptr;
    HRESULT hr = E_FAIL;
    bool usedSafeAttrs = false;

    if (g_fnCreateAttributes && SUCCEEDED(g_fnCreateAttributes(&safeAttrs, 8)) && safeAttrs) {
        if (pAttributes) {
            pAttributes->CopyAllItems(safeAttrs);
        }
        safeAttrs->SetUINT32(kMF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, 0);
        hr = g_origCreateReader(pByteStream, safeAttrs, ppSourceReader);
        safeAttrs->Release();
        usedSafeAttrs = SUCCEEDED(hr);
    }

    if (FAILED(hr)) {
        g_fallbackCount.fetch_add(1, std::memory_order_relaxed);
        LogMsg("MediaFix: Software-transform SourceReader returned 0x%08x, falling back to original attributes.",
               static_cast<unsigned>(hr));
        hr = g_origCreateReader(pByteStream, pAttributes, ppSourceReader);
    }

    if (SUCCEEDED(hr) && ppSourceReader && *ppSourceReader) {
        uint32_t c = g_readersCreated.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t hwd = usedSafeAttrs ? (g_hwDisabledCount.fetch_add(1, std::memory_order_relaxed) + 1)
                                     : g_hwDisabledCount.load(std::memory_order_relaxed);
        if (auto* shm = ipc::GetShm()) {
            shm->mfReadersCreated = c;
            shm->mfHwDisabledCount = hwd;
        }

        if (pDxgiMgr) {
            IMFSourceReader* inner = *ppSourceReader;
            auto* bridged = new DxgiBridgeSourceReader(inner, pDxgiMgr, c);
            inner->Release(); // DxgiBridgeSourceReader holds its own AddRef
            *ppSourceReader = bridged;
            if (c <= 16) {
                LogMsg("MediaFix: SourceReader #%u wrapped with CPU->D3D11 IMFDXGIBuffer video bridge (hr=0x%08x).",
                       c, static_cast<unsigned>(hr));
            }
        } else if (c <= 16) {
            LogMsg("MediaFix: SourceReader #%u created without D3D manager (hr=0x%08x).",
                   c, static_cast<unsigned>(hr));
        }
    }

    if (pDxgiMgr) pDxgiMgr->Release();
    return hr;
}

} // namespace

void InitMediaFix() {
    if (!g_cfg.fixCutsceneBlackScreen) return;

    HMODULE hMfPlat = GetModuleHandleW(L"MFPlat.DLL");
    if (!hMfPlat) hMfPlat = LoadLibraryW(L"MFPlat.DLL");
    if (hMfPlat) {
        g_fnCreateAttributes = reinterpret_cast<FnMFCreateAttributes>(
            reinterpret_cast<void*>(GetProcAddress(hMfPlat, "MFCreateAttributes")));
        g_fnCreateDxgiSurfaceBuffer = reinterpret_cast<FnMFCreateDXGISurfaceBuffer>(
            reinterpret_cast<void*>(GetProcAddress(hMfPlat, "MFCreateDXGISurfaceBuffer")));
    }

    HMODULE hExe = GetModuleHandleW(nullptr);
    if (PatchIAT(hExe, "MFReadWrite.dll", "MFCreateSourceReaderFromByteStream",
                 HookMFCreateSourceReaderFromByteStream, &g_origCreateReader)) {
        g_mfHooked.store(true, std::memory_order_relaxed);
        LogMsg("MediaFix: Hooked MFReadWrite.dll!MFCreateSourceReaderFromByteStream (CPU->D3D11 IMFDXGIBuffer bridge, MFCreateDXGISurfaceBuffer=%d).",
               g_fnCreateDxgiSurfaceBuffer ? 1 : 0);
    }
}

MediaStats GetStats() {
    MediaStats s{};
    s.mfHooked = g_mfHooked.load(std::memory_order_relaxed);
    s.readersCreated = g_readersCreated.load(std::memory_order_relaxed);
    s.hwDisabledCount = g_hwDisabledCount.load(std::memory_order_relaxed);
    s.fallbackCount = g_fallbackCount.load(std::memory_order_relaxed);
    s.bridgedFrames = g_bridgedFrames.load(std::memory_order_relaxed);
    s.bridgeErrors = g_bridgeErrors.load(std::memory_order_relaxed);
    return s;
}

} // namespace aot3::media
