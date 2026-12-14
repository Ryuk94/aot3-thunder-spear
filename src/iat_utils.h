#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace aot3 {

void LogMsg(const char* fmt, ...);
const wchar_t* GetGameDirW();

struct PluginConfig {
    // [General]
    bool enabled = true;
    bool highPriorityProcess = true;
    bool disablePowerThrottling = true;
    bool timerResolution1ms = true;
    int minWorkingSetMB = -1; // -1 = auto (scaled to system RAM)

    // [CPU]
    bool enableThreadScheduler = true;
    bool pinHighPrioToPrimary = true;
    bool antiStarveWorkers = true;
    bool boostFsThreads = true;

    // [VFS]
    bool enableVfsFastPath = true;
    bool canonicalizeCase = true;
    bool injectSequentialScan = true;
    bool prefetchOnStartup = true;
    bool enableMmapReadCache = true;  // Zero-syscall userspace MapViewOfFile cache (8 GiB/file, 48 GiB VA, unconditional handle eviction)

    // [DXGI]
    bool enableDxgiHook = true;
    bool forceAllowTearing = true;
    bool forceVSyncOff = true;
    bool profilePsoStalls = true;
    int maxFrameLatency = 1;          // 1 = lowest input latency & prevents vkd3d_queue backpressure (0 = game default)
    bool enableQueueBackpressure = true; // Prevents vkd3d-proton O(N^2) submission-array memmove death spiral (black silhouettes / missing models / exit hangs)
    int queuePaceBatchSize = 64;      // Pacing epoch batch size (caps vkd3d_queue submissions <= 3x batch in L1 cache)

    // [FramePacer]
    int targetFps = 120;        // 0 = uncapped; >0 = hybrid QPC+spin-wait frame pacer
    int loadingTargetFps = 240; // 0 = disabled; >0 = boost loading frame cap (e.g. 240) to drain per-frame DX12 upload rings faster

    // [Media]
    bool fixCutsceneBlackScreen = true;

    // [EnginePatches]
    bool enableMultiCoreLoadUnlock = true;
    int taskSchedulerCpuPercent = 93; // Raises Katana's hardcoded 75% KIDSTaskScheduler cap (75..100)
    int psoLoadThreads = 0;           // 0 = auto: clamp(logicalCores, 6, 16)
    int proceduralInitThreads = 0;    // 0 = auto: clamp(logicalCores / 2, 4, 12)

    // [Telemetry]
    bool enableIpc = true;
    bool writeStatusJson = true;
};

extern PluginConfig g_cfg;

template <typename FnPtr>
inline bool PatchIAT(HMODULE hModule, const char* targetDll, const char* funcName, FnPtr hookFn, FnPtr* origOut) {
    if (!hModule || !targetDll || !funcName || !hookFn) return false;

    auto* base = reinterpret_cast<BYTE*>(hModule);
    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

    auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    auto& importDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (importDir.VirtualAddress == 0 || importDir.Size == 0) return false;

    auto* desc = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + importDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dllName, targetDll) != 0) continue;

        auto* origThunk = reinterpret_cast<PIMAGE_THUNK_DATA>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iatThunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + desc->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto* importByName = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(
                base + origThunk->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(importByName->Name), funcName) != 0) continue;

            DWORD oldProtect = 0;
            if (!VirtualProtect(&iatThunk->u1.Function, sizeof(ULONG_PTR), PAGE_READWRITE, &oldProtect)) {
                return false;
            }
            if (origOut && !*origOut) {
                *origOut = reinterpret_cast<FnPtr>(reinterpret_cast<void*>(iatThunk->u1.Function));
            }
            iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(reinterpret_cast<void*>(hookFn));
            VirtualProtect(&iatThunk->u1.Function, sizeof(ULONG_PTR), oldProtect, &oldProtect);
            FlushInstructionCache(GetCurrentProcess(), &iatThunk->u1.Function, sizeof(ULONG_PTR));
            return true;
        }
    }
    return false;
}

template <typename FnPtr>
inline bool PatchVTable(void** vtable, size_t index, FnPtr hookFn, FnPtr* origOut) {
    if (!vtable || !vtable[index] || !hookFn) return false;
    void* current = vtable[index];
    if (current == reinterpret_cast<void*>(hookFn)) {
        return true; // Already hooked
    }
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        return false;
    }
    if (origOut && !*origOut) {
        *origOut = reinterpret_cast<FnPtr>(current);
    }
    vtable[index] = reinterpret_cast<void*>(hookFn);
    VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), &vtable[index], sizeof(void*));
    return true;
}

} // namespace aot3
