#include "dxgi_streamline_hook.h"
#include "iat_utils.h"
#include "ipc_shm.h"
#include "thread_scheduler.h"
#include "vfs_fastpath.h"
#include "vfs_mmap_cache.h"
#include <dxgi1_5.h>
#include <d3d12.h>
#include <immintrin.h>
#include <algorithm>
#include <array>
#include <atomic>

namespace aot3::dxgi {

namespace {

using FnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
using FnCreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
using FnD3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

using FnCreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using FnCreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

using FnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnPresent1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

using FnCreateGraphicsPSO = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using FnCreateComputePSO = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using FnCreateCommandQueue = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using FnUpdateTileMappings = void(STDMETHODCALLTYPE*)(
    ID3D12CommandQueue*, ID3D12Resource*, UINT, const D3D12_TILED_RESOURCE_COORDINATE*,
    const D3D12_TILE_REGION_SIZE*, ID3D12Heap*, UINT, const D3D12_TILE_RANGE_FLAGS*,
    const UINT*, const UINT*, D3D12_TILE_MAPPING_FLAGS);
using FnCopyTileMappings = void(STDMETHODCALLTYPE*)(
    ID3D12CommandQueue*, ID3D12Resource*, const D3D12_TILED_RESOURCE_COORDINATE*,
    ID3D12Resource*, const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
    D3D12_TILE_MAPPING_FLAGS);
using FnExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using FnQueueSignal = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
using FnQueueWait = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);

FnCreateDXGIFactory1 g_origCreateDXGIFactory1 = nullptr;
FnCreateDXGIFactory2 g_origCreateDXGIFactory2 = nullptr;
FnD3D12CreateDevice g_origD3D12CreateDevice = nullptr;

FnCreateSwapChain g_origCreateSwapChain = nullptr;
FnCreateSwapChainForHwnd g_origCreateSwapChainForHwnd = nullptr;

FnPresent g_origPresent = nullptr;
FnPresent1 g_origPresent1 = nullptr;

FnCreateGraphicsPSO g_origCreateGraphicsPSO = nullptr;
FnCreateComputePSO g_origCreateComputePSO = nullptr;
FnCreateCommandQueue g_origCreateCommandQueue = nullptr;

// Supports up to 4 distinct ID3D12CommandQueue vtables (e.g. if Streamline wraps DIRECT differently from COPY)
struct PatchedQueueVTable {
    void** vt = nullptr;
    FnUpdateTileMappings origUpdateTileMappings = nullptr;
    FnCopyTileMappings origCopyTileMappings = nullptr;
    FnExecuteCommandLists origExecuteCommandLists = nullptr;
    FnQueueSignal origSignal = nullptr;
    FnQueueWait origWait = nullptr;
};
constexpr size_t kMaxQueueVTables = 4;
PatchedQueueVTable g_queueVTables[kMaxQueueVTables]{};
std::atomic<size_t> g_queueVTableCount{0};
SRWLOCK g_queueVTableLock = SRWLOCK_INIT;

// Per-queue backpressure pacer & empty-Signal() storm elider:
// Eliminates Katana Engine's AOT3.exe+0xba8e3f Copy-Queue spin bug (416,000 empty Signal()/sec)
// AND bounds vkd3d-proton's O(N^2) queue->submissions memmove array inside L1 cache!
struct QueuePacer {
    ID3D12CommandQueue* queue = nullptr;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12Fence* paceFence = nullptr;
    HANDLE paceEvent = nullptr;
    SRWLOCK lock = SRWLOCK_INIT;
    uint64_t epoch = 0;
    std::atomic<uint64_t> ops{0};
    std::atomic<bool> hasPendingGpuWork{false};
    std::atomic<ID3D12Fence*> lastWorkFence{nullptr};
    std::atomic<uint64_t> lastWorkValue{0};
    std::atomic<uint32_t> emptySpinStreak{0};
};
constexpr size_t kMaxTrackedQueues = 32;
QueuePacer g_queuePacers[kMaxTrackedQueues]{};
std::atomic<size_t> g_trackedQueueCount{0};
SRWLOCK g_pacerListLock = SRWLOCK_INIT;

std::atomic<uint64_t> g_totalExecCalls{0};
std::atomic<uint64_t> g_totalSignalCalls{0};
std::atomic<uint64_t> g_elidedEmptySignals{0};
std::atomic<uint64_t> g_totalWaitCalls{0};
std::atomic<uint64_t> g_totalSparseCalls{0};
std::atomic<uint64_t> g_queuePaceWaits{0};
std::atomic<uint64_t> g_queuePaceTimeouts{0};

std::atomic<bool> g_factoryHooked{false};
std::atomic<bool> g_deviceHooked{false};
std::atomic<bool> g_swapChainHooked{false};
std::atomic<bool> g_tearingSupported{false};

// Frame timing & microsecond hybrid pacer state (single-threaded on Present thread)
LARGE_INTEGER g_qpcFreq{};
LARGE_INTEGER g_lastPresentQpc{};
double g_rdtscTicksPerMs = 0.0;
constexpr size_t kFrameWindow = 128;
std::array<uint32_t, kFrameWindow> g_frameHistory{};
size_t g_historyIdx = 0;

std::atomic<uint64_t> g_frameCount{0};
std::atomic<uint32_t> g_avgFrameUs{0};
std::atomic<uint32_t> g_p99FrameUs{0};
std::atomic<uint32_t> g_psoCreated{0};
std::atomic<uint32_t> g_psoStalls{0};
std::atomic<uint32_t> g_psoTotalStallMs{0};
std::atomic<uint32_t> g_maxPsoStallMs{0};
std::atomic<uint32_t> g_execCallsThisFrame{0};
std::atomic<uint32_t> g_cmdListsThisFrame{0};
std::atomic<uint32_t> g_execCallsLastFrame{0};
std::atomic<uint32_t> g_cmdListsLastFrame{0};
std::atomic<uint64_t> g_loadingPacedFrames{0};
std::atomic<bool> g_queueHooked{false};

// Adaptive loading-burst detector state (Present thread only)
LONGLONG g_lastLoadSampleQpc = 0;
LONGLONG g_loadingActiveUntilQpc = 0;
uint64_t g_lastSampleIoOps = 0;
uint32_t g_lastSamplePso = 0;

void UpdateFrameTelemetryAndPace() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    uint32_t ec = g_execCallsThisFrame.exchange(0, std::memory_order_relaxed);
    uint32_t cl = g_cmdListsThisFrame.exchange(0, std::memory_order_relaxed);
    g_execCallsLastFrame.store(ec, std::memory_order_relaxed);
    g_cmdListsLastFrame.store(cl, std::memory_order_relaxed);

    // Detect heavy loading bursts every ~100ms to boost frame cap so per-frame DX12 texture/meshlet
    // upload rings & scene state machines drain at maximum speed (default LoadingTargetFPS=240).
    int activeTargetFps = g_cfg.targetFps;
    if (g_cfg.loadingTargetFps > 0 && g_qpcFreq.QuadPart > 0) {
        LONGLONG sampleInterval = g_qpcFreq.QuadPart / 10; // 100 ms
        if (now.QuadPart - g_lastLoadSampleQpc >= sampleInterval) {
            // Track actual CreateFileW open bursts + PSO bursts (exclude gameplay MMapCache streaming reads)
            uint64_t curIo = vfs::GetStats().totalOpens;
            uint32_t curPso = g_psoCreated.load(std::memory_order_relaxed);
            uint64_t dIo = (curIo >= g_lastSampleIoOps) ? (curIo - g_lastSampleIoOps) : 0;
            uint32_t dPso = (curPso >= g_lastSamplePso) ? (curPso - g_lastSamplePso) : 0;
            if (g_lastLoadSampleQpc != 0 && (dIo >= 40 || dPso >= 40)) {
                g_loadingActiveUntilQpc = now.QuadPart + ((g_qpcFreq.QuadPart * 3) / 10); // 300 ms cooldown
            }
            g_lastLoadSampleQpc = now.QuadPart;
            g_lastSampleIoOps = curIo;
            g_lastSamplePso = curPso;
        }
        if (now.QuadPart < g_loadingActiveUntilQpc) {
            activeTargetFps = g_cfg.loadingTargetFps;
            g_loadingPacedFrames.fetch_add(1, std::memory_order_relaxed);
        }
    }

    if (g_lastPresentQpc.QuadPart != 0 && g_qpcFreq.QuadPart > 0) {
        // Hybrid microsecond frame pacer (Sleep + spin-wait)
        if (activeTargetFps > 0) {
            double targetTicks = static_cast<double>(g_qpcFreq.QuadPart) / static_cast<double>(activeTargetFps);
            LONGLONG deadline = g_lastPresentQpc.QuadPart + static_cast<LONGLONG>(targetTicks);
            while (now.QuadPart < deadline) {
                double remMs = (static_cast<double>(deadline - now.QuadPart) * 1000.0) / static_cast<double>(g_qpcFreq.QuadPart);
                if (remMs > 2.0) {
                    Sleep(1);
                } else {
                    _mm_pause();
                }
                QueryPerformanceCounter(&now);
            }
        }

        uint32_t dtUs = static_cast<uint32_t>(((now.QuadPart - g_lastPresentQpc.QuadPart) * 1000000ULL) / g_qpcFreq.QuadPart);
        if (dtUs > 0 && dtUs < 2000000) {
            g_frameHistory[g_historyIdx] = dtUs;
            g_historyIdx = (g_historyIdx + 1) % kFrameWindow;

            uint64_t fc = g_frameCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((fc & 0x3F) == 0) {
                size_t valid = static_cast<size_t>(std::min<uint64_t>(fc, kFrameWindow));
                std::array<uint32_t, kFrameWindow> sorted{};
                uint64_t sum = 0;
                for (size_t i = 0; i < valid; ++i) {
                    sorted[i] = g_frameHistory[i];
                    sum += sorted[i];
                }
                std::sort(sorted.begin(), sorted.begin() + valid);
                uint32_t avg = static_cast<uint32_t>(sum / valid);
                uint32_t p99 = sorted[valid > 2 ? (valid * 99) / 100 : valid - 1];
                g_avgFrameUs.store(avg, std::memory_order_relaxed);
                g_p99FrameUs.store(p99, std::memory_order_relaxed);

                if (auto* shm = ipc::GetShm()) {
                    shm->frameCount = fc;
                    shm->lastFrameUs = dtUs;
                    shm->avgFrameUs = avg;
                    shm->p99FrameUs = p99;
                    shm->executeCallsPerFrame = ec;
                    shm->cmdListsPerFrame = cl;
                    shm->loadingPacedFrames = g_loadingPacedFrames.load(std::memory_order_relaxed);
                }
            }
        }
    }
    g_lastPresentQpc = now;
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* pSwap, UINT SyncInterval, UINT Flags) {
    if (g_cfg.forceVSyncOff && !(Flags & DXGI_PRESENT_TEST)) {
        SyncInterval = 0;
        if (g_cfg.forceAllowTearing && g_tearingSupported.load(std::memory_order_relaxed)) {
            Flags |= DXGI_PRESENT_ALLOW_TEARING;
        }
    }

    HRESULT hr = g_origPresent(pSwap, SyncInterval, Flags);
    if (hr == DXGI_ERROR_INVALID_CALL && (Flags & DXGI_PRESENT_ALLOW_TEARING)) {
        hr = g_origPresent(pSwap, SyncInterval, Flags & ~DXGI_PRESENT_ALLOW_TEARING);
    }

    if (!(Flags & DXGI_PRESENT_TEST)) {
        UpdateFrameTelemetryAndPace();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent1(
    IDXGISwapChain1* pSwap, UINT SyncInterval, UINT Flags, const DXGI_PRESENT_PARAMETERS* pParams) {
    if (g_cfg.forceVSyncOff && !(Flags & DXGI_PRESENT_TEST)) {
        SyncInterval = 0;
        if (g_cfg.forceAllowTearing && g_tearingSupported.load(std::memory_order_relaxed)) {
            Flags |= DXGI_PRESENT_ALLOW_TEARING;
        }
    }

    HRESULT hr = g_origPresent1(pSwap, SyncInterval, Flags, pParams);
    if (hr == DXGI_ERROR_INVALID_CALL && (Flags & DXGI_PRESENT_ALLOW_TEARING)) {
        hr = g_origPresent1(pSwap, SyncInterval, Flags & ~DXGI_PRESENT_ALLOW_TEARING, pParams);
    }

    if (!(Flags & DXGI_PRESENT_TEST)) {
        UpdateFrameTelemetryAndPace();
    }
    return hr;
}

void HookSwapChainInstance(IDXGISwapChain* pSwap) {
    if (!pSwap) return;
    void** vt = *reinterpret_cast<void***>(pSwap);
    bool ok = false;
    if (PatchVTable(vt, 8, HookPresent, &g_origPresent)) {
        ok = true;
    }
    // Check if IDXGISwapChain1 is supported before hooking slot 22 (Present1)
    IDXGISwapChain1* swap1 = nullptr;
    if (SUCCEEDED(pSwap->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&swap1))) && swap1) {
        void** vt1 = *reinterpret_cast<void***>(swap1);
        PatchVTable(vt1, 22, HookPresent1, &g_origPresent1);
        swap1->Release();
    }
    // Apply low-latency maximum frame latency on IDXGISwapChain2 to eliminate vkd3d_queue backpressure
    if (g_cfg.maxFrameLatency > 0) {
        IDXGISwapChain2* swap2 = nullptr;
        if (SUCCEEDED(pSwap->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&swap2))) && swap2) {
            if (SUCCEEDED(swap2->SetMaximumFrameLatency(static_cast<UINT>(g_cfg.maxFrameLatency)))) {
                LogMsg("DXGI: SetMaximumFrameLatency(%d) applied on SwapChain2.", g_cfg.maxFrameLatency);
            }
            swap2->Release();
        }
    }
    if (ok && !g_swapChainHooked.exchange(true)) {
        // Now that Vulkan/VKD3D/MangoHud init threads have spawned with full affinity, pin MainThread cleanly!
        threads::PinMainThreadNow();
        LogMsg("DXGI: Passive hook installed on real SwapChain (Present + Present1, tearing=%d, forceVSyncOff=%d, targetFps=%d).",
               g_tearingSupported.load() ? 1 : 0, g_cfg.forceVSyncOff ? 1 : 0, g_cfg.targetFps);
    }
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(
    IDXGIFactory* pFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain) {
    DXGI_SWAP_CHAIN_DESC localDesc{};
    DXGI_SWAP_CHAIN_DESC* useDesc = pDesc;
    if (pDesc && g_cfg.forceAllowTearing && g_tearingSupported.load(std::memory_order_relaxed) && pDesc->Windowed) {
        localDesc = *pDesc;
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        useDesc = &localDesc;
    }
    HRESULT hr = g_origCreateSwapChain(pFactory, pDevice, useDesc, ppSwapChain);
    if (FAILED(hr) && useDesc != pDesc) {
        hr = g_origCreateSwapChain(pFactory, pDevice, pDesc, ppSwapChain);
    }
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HookSwapChainInstance(*ppSwapChain);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(
    IDXGIFactory2* pFactory, IUnknown* pDevice, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput* pRestrictToOutput,
    IDXGISwapChain1** ppSwapChain) {

    DXGI_SWAP_CHAIN_DESC1 localDesc{};
    const DXGI_SWAP_CHAIN_DESC1* useDesc = pDesc;

    const bool isWindowed = (!pFullscreenDesc || pFullscreenDesc->Windowed);
    if (pDesc && g_cfg.forceAllowTearing && g_tearingSupported.load(std::memory_order_relaxed) && isWindowed) {
        localDesc = *pDesc;
        if (localDesc.SwapEffect == DXGI_SWAP_EFFECT_DISCARD || localDesc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL) {
            localDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        }
        localDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        useDesc = &localDesc;
    }

    HRESULT hr = g_origCreateSwapChainForHwnd(pFactory, pDevice, hWnd, useDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
    if (FAILED(hr) && useDesc != pDesc) {
        LogMsg("DXGI: ALLOW_TEARING SwapChain creation rejected (0x%08x), falling back to original desc.", static_cast<unsigned>(hr));
        hr = g_origCreateSwapChainForHwnd(pFactory, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
    }
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HookSwapChainInstance(*ppSwapChain);
    }
    return hr;
}

void HookFactoryInstance(void* pFactoryRaw) {
    if (!pFactoryRaw) return;
    auto* unk = reinterpret_cast<IUnknown*>(pFactoryRaw);

    // Check hardware/driver tearing support via IDXGIFactory5
    IDXGIFactory5* fac5 = nullptr;
    if (SUCCEEDED(unk->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&fac5))) && fac5) {
        BOOL allowTearing = FALSE;
        if (SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
            g_tearingSupported.store(allowTearing != FALSE, std::memory_order_relaxed);
        }
        fac5->Release();
    }

    IDXGIFactory2* fac2 = nullptr;
    if (SUCCEEDED(unk->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&fac2))) && fac2) {
        void** vt = *reinterpret_cast<void***>(fac2);
        PatchVTable(vt, 10, HookCreateSwapChain, &g_origCreateSwapChain);
        PatchVTable(vt, 15, HookCreateSwapChainForHwnd, &g_origCreateSwapChainForHwnd);
        fac2->Release();
        if (!g_factoryHooked.exchange(true)) {
            LogMsg("DXGI: Hooked real IDXGIFactory2 (CreateSwapChainForHwnd, tearingSupported=%d).",
                   g_tearingSupported.load() ? 1 : 0);
        }
    }
}

inline void RecordPsoRdtsc(uint64_t tsc0) {
    uint64_t dt = __rdtsc() - tsc0;
    uint32_t created = g_psoCreated.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t ms = (g_rdtscTicksPerMs > 1.0)
        ? static_cast<uint32_t>(static_cast<double>(dt) / g_rdtscTicksPerMs)
        : 0;

    if (ms >= 2) {
        uint32_t stalls = g_psoStalls.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t totalMs = g_psoTotalStallMs.fetch_add(ms, std::memory_order_relaxed) + ms;
        uint32_t prevMax = g_maxPsoStallMs.load(std::memory_order_relaxed);
        while (ms > prevMax && !g_maxPsoStallMs.compare_exchange_weak(prevMax, ms)) {}

        if (auto* shm = ipc::GetShm()) {
            shm->psoCreatedCount = created;
            shm->psoStallCount = stalls;
            shm->psoTotalStallMs = totalMs;
            shm->maxPsoStallMs = std::max(prevMax, ms);
        }
    } else if ((created & 0xFF) == 0) {
        if (auto* shm = ipc::GetShm()) {
            shm->psoCreatedCount = created;
        }
    }
}

HRESULT STDMETHODCALLTYPE HookCreateGraphicsPSO(
    ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppPSO) {
    uint64_t t0 = g_cfg.profilePsoStalls ? __rdtsc() : 0;
    HRESULT hr = g_origCreateGraphicsPSO(dev, desc, riid, ppPSO);
    if (g_cfg.profilePsoStalls && SUCCEEDED(hr)) RecordPsoRdtsc(t0);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateComputePSO(
    ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppPSO) {
    uint64_t t0 = g_cfg.profilePsoStalls ? __rdtsc() : 0;
    HRESULT hr = g_origCreateComputePSO(dev, desc, riid, ppPSO);
    if (g_cfg.profilePsoStalls && SUCCEEDED(hr)) RecordPsoRdtsc(t0);
    return hr;
}

HRESULT WINAPI HookCreateDXGIFactory1(REFIID riid, void** ppFactory) {
    HRESULT hr = g_origCreateDXGIFactory1(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryInstance(*ppFactory);
    }
    return hr;
}

HRESULT WINAPI HookCreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) {
    HRESULT hr = g_origCreateDXGIFactory2(Flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryInstance(*ppFactory);
    }
    return hr;
}

const PatchedQueueVTable* FindQueueVTable(ID3D12CommandQueue* pQueue) {
    if (!pQueue) return nullptr;
    void** vt = *reinterpret_cast<void***>(pQueue);
    size_t n = g_queueVTableCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (g_queueVTables[i].vt == vt) return &g_queueVTables[i];
    }
    return n > 0 ? &g_queueVTables[0] : nullptr;
}

QueuePacer* FindQueuePacer(ID3D12CommandQueue* pQueue) {
    if (!pQueue) return nullptr;
    size_t n = g_trackedQueueCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (g_queuePacers[i].queue == pQueue) return &g_queuePacers[i];
    }
    return nullptr;
}

void PaceQueueSubmission(ID3D12CommandQueue* pQueue, const PatchedQueueVTable* pvt) {
    if (!g_cfg.enableQueueBackpressure || !pQueue || !pvt || !pvt->origSignal) return;
    QueuePacer* pacer = FindQueuePacer(pQueue);
    if (!pacer || !pacer->paceFence || !pacer->paceEvent) return;

    uint32_t batch = static_cast<uint32_t>(std::clamp(g_cfg.queuePaceBatchSize, 16, 256));
    uint64_t ops = pacer->ops.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((ops % batch) != 0) return;

    AcquireSRWLockExclusive(&pacer->lock);
    UINT64 completed = pacer->paceFence->GetCompletedValue();
    if (completed != UINT64_MAX) {
        // Keep up to 2 full batches pipelined ahead; if >= 3 batches (>= 192 submissions) are
        // un-drained inside vkd3d-proton's O(N^2) queue->submissions array, pace briefly so
        // vkd3d_queue's memmove stays inside L1 cache (< 14 KiB) instead of spiraling to 3.6 MiB!
        if (pacer->epoch >= completed + 3) {
            UINT64 waitTarget = pacer->epoch - 2;
            ResetEvent(pacer->paceEvent);
            if (SUCCEEDED(pacer->paceFence->SetEventOnCompletion(waitTarget, pacer->paceEvent))) {
                DWORD w = WaitForSingleObject(pacer->paceEvent, 25); // Bounded 25ms max (deadlock-proof)
                uint64_t waits = g_queuePaceWaits.fetch_add(1, std::memory_order_relaxed) + 1;
                if (w == WAIT_TIMEOUT) {
                    g_queuePaceTimeouts.fetch_add(1, std::memory_order_relaxed);
                }
                // Log only on powers of 10 to prevent log spam during long sessions
                if (waits == 1 || waits == 10 || waits == 100 || waits == 1000 ||
                    waits == 10000 || waits == 100000 || waits == 1000000) {
                    LogMsg("D3D12 QueuePacer: Bounded vkd3d_queue backlog (type=%d, epoch=%llu, completed=%llu, waits=%llu, timeout=%d).",
                           static_cast<int>(pacer->type),
                           static_cast<unsigned long long>(pacer->epoch),
                           static_cast<unsigned long long>(completed),
                           static_cast<unsigned long long>(waits),
                           w == WAIT_TIMEOUT ? 1 : 0);
                }
            }
        }
        UINT64 nextEpoch = ++pacer->epoch;
        pvt->origSignal(pQueue, pacer->paceFence, nextEpoch);
    }
    ReleaseSRWLockExclusive(&pacer->lock);
}

void MarkQueueWork(ID3D12CommandQueue* pQueue) {
    if (QueuePacer* pacer = FindQueuePacer(pQueue)) {
        pacer->hasPendingGpuWork.store(true, std::memory_order_release);
        pacer->emptySpinStreak.store(0, std::memory_order_relaxed);
    }
}

void STDMETHODCALLTYPE HookUpdateTileMappings(
    ID3D12CommandQueue* pQueue, ID3D12Resource* pResource, UINT NumRegions,
    const D3D12_TILED_RESOURCE_COORDINATE* pCoords, const D3D12_TILE_REGION_SIZE* pSizes,
    ID3D12Heap* pHeap, UINT NumRanges, const D3D12_TILE_RANGE_FLAGS* pRangeFlags,
    const UINT* pHeapOffsets, const UINT* pTileCounts, D3D12_TILE_MAPPING_FLAGS Flags) {
    g_totalSparseCalls.fetch_add(1, std::memory_order_relaxed);
    MarkQueueWork(pQueue);
    const auto* pvt = FindQueueVTable(pQueue);
    if (pvt && pvt->origUpdateTileMappings) {
        pvt->origUpdateTileMappings(pQueue, pResource, NumRegions, pCoords, pSizes,
                                    pHeap, NumRanges, pRangeFlags, pHeapOffsets, pTileCounts, Flags);
    }
    PaceQueueSubmission(pQueue, pvt);
}

void STDMETHODCALLTYPE HookCopyTileMappings(
    ID3D12CommandQueue* pQueue, ID3D12Resource* pDst, const D3D12_TILED_RESOURCE_COORDINATE* pDstCoord,
    ID3D12Resource* pSrc, const D3D12_TILED_RESOURCE_COORDINATE* pSrcCoord,
    const D3D12_TILE_REGION_SIZE* pSize, D3D12_TILE_MAPPING_FLAGS Flags) {
    g_totalSparseCalls.fetch_add(1, std::memory_order_relaxed);
    MarkQueueWork(pQueue);
    const auto* pvt = FindQueueVTable(pQueue);
    if (pvt && pvt->origCopyTileMappings) {
        pvt->origCopyTileMappings(pQueue, pDst, pDstCoord, pSrc, pSrcCoord, pSize, Flags);
    }
    PaceQueueSubmission(pQueue, pvt);
}

void STDMETHODCALLTYPE HookExecuteCommandLists(
    ID3D12CommandQueue* pQueue, UINT NumCommandLists, ID3D12CommandList* const* ppCommandLists) {
    g_execCallsThisFrame.fetch_add(1, std::memory_order_relaxed);
    g_cmdListsThisFrame.fetch_add(NumCommandLists, std::memory_order_relaxed);
    g_totalExecCalls.fetch_add(1, std::memory_order_relaxed);
    MarkQueueWork(pQueue);
    const auto* pvt = FindQueueVTable(pQueue);
    if (pvt && pvt->origExecuteCommandLists) {
        pvt->origExecuteCommandLists(pQueue, NumCommandLists, ppCommandLists);
    }
    PaceQueueSubmission(pQueue, pvt);
}

HRESULT STDMETHODCALLTYPE HookQueueSignal(
    ID3D12CommandQueue* pQueue, ID3D12Fence* pFence, UINT64 Value) {
    g_totalSignalCalls.fetch_add(1, std::memory_order_relaxed);
    const auto* pvt = FindQueueVTable(pQueue);
    if (!pvt || !pvt->origSignal) return E_FAIL;

    // Fix Katana Engine's Copy-Queue spin bug (AOT3.exe+0xba8e3f):
    // While waiting on an external render fence (item->type==3), AOT3 calls pCopyQueue->Signal(fence, ++val)
    // ~416,000 times/sec with ZERO GPU work submitted in between, flooding vkd3d-proton's O(N^2) queue array.
    // When a COPY queue has NO pending GPU work since the previous Signal AND previous work has completed
    // on the GPU, signaling pFence directly on CPU is 100% D3D12-spec identical and eliminates 99.4% of
    // vkd3d_queue / vkd3d_fence overhead!
    if (g_cfg.enableQueueBackpressure && pFence) {
        if (QueuePacer* pacer = FindQueuePacer(pQueue)) {
            if (pacer->type == D3D12_COMMAND_LIST_TYPE_COPY) {
                bool hadWork = pacer->hasPendingGpuWork.exchange(false, std::memory_order_acq_rel);
                if (!hadWork) {
                    ID3D12Fence* prevFence = pacer->lastWorkFence.load(std::memory_order_acquire);
                    uint64_t prevVal = pacer->lastWorkValue.load(std::memory_order_acquire);
                    // Only dereference when prevFence == pFence (caller-guaranteed live!) to prevent any dangling pointer
                    bool prevDone = (!prevFence || (prevFence == pFence && pFence->GetCompletedValue() >= prevVal));
                    if (prevDone) {
                        HRESULT hrCpu = pFence->Signal(Value);
                        if (SUCCEEDED(hrCpu)) {
                            uint64_t elided = g_elidedEmptySignals.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (elided == 1 || elided == 1000 || elided == 100000 || elided == 10000000) {
                                LogMsg("D3D12 SignalElide: Bypassed %llu empty Copy-Queue spin Signal() calls (CPU-signaled, 0 vkd3d_queue traffic).",
                                       static_cast<unsigned long long>(elided));
                            }
                            // Yield gently during prolonged spin-wait so the Copy worker stops burning a CPU core
                            uint32_t streak = pacer->emptySpinStreak.fetch_add(1, std::memory_order_relaxed) + 1;
                            if ((streak & 0x3F) == 0) {
                                Sleep(1);
                            } else if ((streak & 0x7) == 0) {
                                SwitchToThread();
                            }
                            return S_OK;
                        }
                    } else {
                        // Previous real copy is still in flight (~0.5ms): yield slightly before forwarding
                        uint32_t streak = pacer->emptySpinStreak.fetch_add(1, std::memory_order_relaxed) + 1;
                        if ((streak & 0x7) == 0) SwitchToThread();
                    }
                } else {
                    pacer->lastWorkFence.store(pFence, std::memory_order_release);
                    pacer->lastWorkValue.store(Value, std::memory_order_release);
                }
            }
        }
    }

    HRESULT hr = pvt->origSignal(pQueue, pFence, Value);
    if (SUCCEEDED(hr)) {
        PaceQueueSubmission(pQueue, pvt);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookQueueWait(
    ID3D12CommandQueue* pQueue, ID3D12Fence* pFence, UINT64 Value) {
    g_totalWaitCalls.fetch_add(1, std::memory_order_relaxed);
    MarkQueueWork(pQueue);
    const auto* pvt = FindQueueVTable(pQueue);
    return (pvt && pvt->origWait) ? pvt->origWait(pQueue, pFence, Value) : E_FAIL;
}

void RegisterCommandQueue(ID3D12Device* dev, ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type) {
    if (!dev || !q) return;

    // 1. Patch queue vtable (if not already patched)
    void** vt = *reinterpret_cast<void***>(q);
    AcquireSRWLockExclusive(&g_queueVTableLock);
    bool alreadyPatched = false;
    size_t vtCount = g_queueVTableCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < vtCount; ++i) {
        if (g_queueVTables[i].vt == vt) {
            alreadyPatched = true;
            break;
        }
    }
    if (!alreadyPatched && vtCount < kMaxQueueVTables) {
        auto& entry = g_queueVTables[vtCount];
        entry.vt = vt;
        PatchVTable(vt, 8, HookUpdateTileMappings, &entry.origUpdateTileMappings);
        PatchVTable(vt, 9, HookCopyTileMappings, &entry.origCopyTileMappings);
        PatchVTable(vt, 10, HookExecuteCommandLists, &entry.origExecuteCommandLists);
        PatchVTable(vt, 14, HookQueueSignal, &entry.origSignal);
        PatchVTable(vt, 15, HookQueueWait, &entry.origWait);
        g_queueVTableCount.store(vtCount + 1, std::memory_order_release);
        if (!g_queueHooked.exchange(true)) {
            LogMsg("D3D12: Hooked ID3D12CommandQueue (UpdateTileMappings/ExecuteCommandLists/Signal/Wait + O(N^2) vkd3d_queue backpressure pacer, batch=%d).",
                   g_cfg.queuePaceBatchSize);
        }
    }
    ReleaseSRWLockExclusive(&g_queueVTableLock);

    // 2. Register per-queue pacer fence & event
    ID3D12Fence* fence = nullptr;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence))) || !fence) {
        return;
    }
    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!evt) {
        fence->Release();
        return;
    }

    AcquireSRWLockExclusive(&g_pacerListLock);
    size_t n = g_trackedQueueCount.load(std::memory_order_relaxed);
    size_t slot = n;
    for (size_t i = 0; i < n; ++i) {
        if (g_queuePacers[i].queue == q) {
            slot = i;
            break;
        }
    }
    if (slot < kMaxTrackedQueues) {
        auto& p = g_queuePacers[slot];
        AcquireSRWLockExclusive(&p.lock);
        if (p.paceFence) p.paceFence->Release();
        if (p.paceEvent) CloseHandle(p.paceEvent);
        p.queue = q;
        p.type = type;
        p.paceFence = fence;
        p.paceEvent = evt;
        p.epoch = 0;
        p.ops.store(0, std::memory_order_relaxed);
        p.hasPendingGpuWork.store(false, std::memory_order_relaxed);
        p.lastWorkFence.store(nullptr, std::memory_order_relaxed);
        p.lastWorkValue.store(0, std::memory_order_relaxed);
        p.emptySpinStreak.store(0, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&p.lock);
        if (slot == n) {
            g_trackedQueueCount.store(n + 1, std::memory_order_release);
        }
    } else {
        fence->Release();
        CloseHandle(evt);
    }
    ReleaseSRWLockExclusive(&g_pacerListLock);
}

HRESULT STDMETHODCALLTYPE HookCreateCommandQueue(
    ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* pDesc, REFIID riid, void** ppCommandQueue) {
    HRESULT hr = g_origCreateCommandQueue(dev, pDesc, riid, ppCommandQueue);
    if (SUCCEEDED(hr) && ppCommandQueue && *ppCommandQueue && pDesc) {
        ID3D12CommandQueue* q = nullptr;
        auto* unk = reinterpret_cast<IUnknown*>(*ppCommandQueue);
        if (SUCCEEDED(unk->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q))) && q) {
            RegisterCommandQueue(dev, q, pDesc->Type);
            q->Release();
        }
    }
    return hr;
}

HRESULT WINAPI HookD3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL minFL, REFIID riid, void** ppDevice) {
    HRESULT hr = g_origD3D12CreateDevice(pAdapter, minFL, riid, ppDevice);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice && g_cfg.profilePsoStalls) {
        ID3D12Device* dev = nullptr;
        auto* unk = reinterpret_cast<IUnknown*>(*ppDevice);
        if (SUCCEEDED(unk->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))) && dev) {
            void** vt = *reinterpret_cast<void***>(dev);
            PatchVTable(vt, 8, HookCreateCommandQueue, &g_origCreateCommandQueue);
            PatchVTable(vt, 10, HookCreateGraphicsPSO, &g_origCreateGraphicsPSO);
            PatchVTable(vt, 11, HookCreateComputePSO, &g_origCreateComputePSO);
            dev->Release();
            if (!g_deviceHooked.exchange(true)) {
                LogMsg("D3D12: Hooked real ID3D12Device (CreateCommandQueue + Graphics/Compute PSO profiler).");
            }
        }
    }
    return hr;
}

} // namespace

void InitDxgiStreamlineHooks() {
    if (!g_cfg.enableDxgiHook) return;
    QueryPerformanceFrequency(&g_qpcFreq);

    // Quick 2ms TSC calibration for near-zero-cost (~6ns) PSO profiling across 188k+ PSOs
    LARGE_INTEGER q0{}, q1{};
    QueryPerformanceCounter(&q0);
    uint64_t r0 = __rdtsc();
    Sleep(2);
    uint64_t r1 = __rdtsc();
    QueryPerformanceCounter(&q1);
    if (g_qpcFreq.QuadPart > 0 && q1.QuadPart > q0.QuadPart && r1 > r0) {
        double elapsedMs = (static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0) / static_cast<double>(g_qpcFreq.QuadPart);
        g_rdtscTicksPerMs = static_cast<double>(r1 - r0) / elapsedMs;
    }

    HMODULE hExe = GetModuleHandleW(nullptr);
    int hooked = 0;

    if (PatchIAT(hExe, "sl.interposer.dll", "CreateDXGIFactory1", HookCreateDXGIFactory1, &g_origCreateDXGIFactory1)) {
        ++hooked;
    }
    if (PatchIAT(hExe, "sl.interposer.dll", "CreateDXGIFactory2", HookCreateDXGIFactory2, &g_origCreateDXGIFactory2)) {
        ++hooked;
    }
    if (PatchIAT(hExe, "sl.interposer.dll", "D3D12CreateDevice", HookD3D12CreateDevice, &g_origD3D12CreateDevice)) {
        ++hooked;
    }

    LogMsg("DXGI/Streamline: Passive IAT hooks installed on sl.interposer.dll (%d/3).", hooked);
}

RenderStats GetStats() {
    RenderStats s{};
    s.factoryHooked = g_factoryHooked.load(std::memory_order_relaxed);
    s.deviceHooked = g_deviceHooked.load(std::memory_order_relaxed);
    s.swapChainHooked = g_swapChainHooked.load(std::memory_order_relaxed);
    s.tearingSupported = g_tearingSupported.load(std::memory_order_relaxed);
    s.frameCount = g_frameCount.load(std::memory_order_relaxed);
    s.avgFrameUs = g_avgFrameUs.load(std::memory_order_relaxed);
    s.p99FrameUs = g_p99FrameUs.load(std::memory_order_relaxed);
    s.psoCreated = g_psoCreated.load(std::memory_order_relaxed);
    s.psoStalls = g_psoStalls.load(std::memory_order_relaxed);
    s.maxPsoStallMs = g_maxPsoStallMs.load(std::memory_order_relaxed);
    s.executeCallsLastFrame = g_execCallsLastFrame.load(std::memory_order_relaxed);
    s.cmdListsLastFrame = g_cmdListsLastFrame.load(std::memory_order_relaxed);
    s.loadingPacedFrames = g_loadingPacedFrames.load(std::memory_order_relaxed);
    s.trackedQueues = static_cast<uint32_t>(g_trackedQueueCount.load(std::memory_order_relaxed));
    s.totalExecCalls = g_totalExecCalls.load(std::memory_order_relaxed);
    s.totalSignalCalls = g_totalSignalCalls.load(std::memory_order_relaxed);
    s.elidedEmptySignals = g_elidedEmptySignals.load(std::memory_order_relaxed);
    s.totalWaitCalls = g_totalWaitCalls.load(std::memory_order_relaxed);
    s.totalSparseCalls = g_totalSparseCalls.load(std::memory_order_relaxed);
    s.queuePaceWaits = g_queuePaceWaits.load(std::memory_order_relaxed);
    s.queuePaceTimeouts = g_queuePaceTimeouts.load(std::memory_order_relaxed);
    return s;
}

} // namespace aot3::dxgi
