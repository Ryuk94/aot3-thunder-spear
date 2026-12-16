#include "iat_utils.h"
#include "ipc_shm.h"
#include "cpu_topology.h"
#include "vfs_fastpath.h"
#include "vfs_mmap_cache.h"
#include "thread_scheduler.h"
#include "dxgi_streamline_hook.h"
#include "media_fix.h"
#include "engine_patches.h"
#include <mmsystem.h>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <string>

namespace aot3 {

PluginConfig g_cfg;

namespace {

wchar_t g_gameDir[MAX_PATH] = {0};
CRITICAL_SECTION g_logLock;
bool g_logLockInit = false;
HANDLE g_statusThread = nullptr;
volatile LONG g_shuttingDown = 0;

void ResolveGameDir() {
    wchar_t exePath[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t* slash = std::wcsrchr(exePath, L'\\');
        if (slash) {
            *(slash + 1) = L'\0';
            std::wcsncpy(g_gameDir, exePath, MAX_PATH - 1);
            return;
        }
    }
    std::wcscpy(g_gameDir, L".\\");
}

void ResetLogFile() {
    std::wstring path = std::wstring(g_gameDir) + L"aot3_linux_port.log";
    if (FILE* f = _wfopen(path.c_str(), L"w")) {
        std::fclose(f);
    }
}

std::wstring ResolveConfigIniPath(HMODULE hModule) {
    auto fileExists = [](const std::wstring& p) {
        DWORD attr = GetFileAttributesW(p.c_str());
        return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
    };

    wchar_t modPath[MAX_PATH] = {0};
    if (hModule && GetModuleFileNameW(hModule, modPath, MAX_PATH) > 0) {
        if (wchar_t* slash = std::wcsrchr(modPath, L'\\')) {
            *(slash + 1) = L'\0';
            std::wstring alongside = std::wstring(modPath) + L"aot3_linux_port.ini";
            if (fileExists(alongside)) return alongside;
        }
    }

    const wchar_t* relCandidates[] = {
        L"plugins\\aot3_linux_port.ini",
        L"scripts\\aot3_linux_port.ini",
        L"aot3_linux_port.ini"
    };
    for (const wchar_t* rel : relCandidates) {
        std::wstring candidate = std::wstring(g_gameDir) + rel;
        if (fileExists(candidate)) return candidate;
    }
    return std::wstring(g_gameDir) + L"plugins\\aot3_linux_port.ini";
}

void LoadConfig(HMODULE hModule) {
    std::wstring ini = ResolveConfigIniPath(hModule);

    auto getBool = [&](const wchar_t* sec, const wchar_t* key, int def) {
        return GetPrivateProfileIntW(sec, key, def, ini.c_str()) != 0;
    };
    auto getInt = [&](const wchar_t* sec, const wchar_t* key, int def) {
        return static_cast<int>(GetPrivateProfileIntW(sec, key, def, ini.c_str()));
    };

    g_cfg.enabled = getBool(L"General", L"Enabled", 1);
    wchar_t disableEnv[8]{};
    if (GetEnvironmentVariableW(L"AOT3_PORT_DISABLE", disableEnv, 8) > 0 && disableEnv[0] == L'1') {
        g_cfg.enabled = false;
    }
    g_cfg.highPriorityProcess = getBool(L"General", L"HighPriorityProcess", 1);
    g_cfg.disablePowerThrottling = getBool(L"General", L"DisablePowerThrottling", 1);
    g_cfg.timerResolution1ms = getBool(L"General", L"TimerResolution1ms", 1);
    g_cfg.minWorkingSetMB = getInt(L"General", L"MinWorkingSetMB", -1);

    g_cfg.enableThreadScheduler = getBool(L"CPU", L"EnableThreadScheduler", 1);
    g_cfg.pinHighPrioToPrimary = getBool(L"CPU", L"PinHighPrioToPrimary", 1);
    g_cfg.antiStarveWorkers = getBool(L"CPU", L"AntiStarveWorkers", 1);
    g_cfg.boostFsThreads = getBool(L"CPU", L"BoostFsThreads", 1);

    g_cfg.enableVfsFastPath = getBool(L"VFS", L"EnableVfsFastPath", 1);
    g_cfg.canonicalizeCase = getBool(L"VFS", L"CanonicalizeCase", 1);
    g_cfg.injectSequentialScan = getBool(L"VFS", L"InjectSequentialScan", 1);
    g_cfg.prefetchOnStartup = getBool(L"VFS", L"PrefetchOnStartup", 1);
    g_cfg.enableMmapReadCache = getBool(L"VFS", L"EnableMmapReadCache", 1);

    g_cfg.enableDxgiHook = getBool(L"DXGI", L"EnableDxgiHook", 1);
    g_cfg.forceAllowTearing = getBool(L"DXGI", L"ForceAllowTearing", 1);
    g_cfg.forceVSyncOff = getBool(L"DXGI", L"ForceVSyncOff", 1);
    g_cfg.profilePsoStalls = getBool(L"DXGI", L"ProfilePsoStalls", 1);
    g_cfg.maxFrameLatency = getInt(L"DXGI", L"MaxFrameLatency", 1);
    g_cfg.enableQueueBackpressure = getBool(L"DXGI", L"EnableQueueBackpressure", 1);
    g_cfg.queuePaceBatchSize = getInt(L"DXGI", L"QueuePaceBatchSize", 64);

    g_cfg.targetFps = getInt(L"FramePacer", L"TargetFPS", 120);
    g_cfg.loadingTargetFps = getInt(L"FramePacer", L"LoadingTargetFPS", 240);

    g_cfg.fixCutsceneBlackScreen = getBool(L"Media", L"FixCutsceneBlackScreen", 1);

    g_cfg.enableMultiCoreLoadUnlock = getBool(L"EnginePatches", L"EnableMultiCoreLoadUnlock", 1);
    g_cfg.taskSchedulerCpuPercent = getInt(L"EnginePatches", L"TaskSchedulerCpuPercent", 93);
    g_cfg.psoLoadThreads = getInt(L"EnginePatches", L"PsoLoadThreads", 0);
    g_cfg.proceduralInitThreads = getInt(L"EnginePatches", L"ProceduralInitThreads", 0);

    g_cfg.enableIpc = getBool(L"Telemetry", L"EnableIpc", 1);
    g_cfg.writeStatusJson = getBool(L"Telemetry", L"WriteStatusJson", 1);
}

void DisablePowerThrottling() {
    if (!g_cfg.disablePowerThrottling) return;
    struct PowerThrottlingState {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    };
    using FnSetProcessInformation = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    HMODULE hKernel = GetModuleHandleW(L"kernel32.dll");
    if (!hKernel) return;
    auto fn = reinterpret_cast<FnSetProcessInformation>(
        reinterpret_cast<void*>(GetProcAddress(hKernel, "SetProcessInformation")));
    if (!fn) return;
    PowerThrottlingState state{1, 0x1, 0x0};
    if (fn(GetCurrentProcess(), 4, &state, sizeof(state))) {
        LogMsg("System: Disabled Windows process power throttling.");
    }
}

void ApplyAdaptiveWorkingSet() {
    int targetMB = g_cfg.minWorkingSetMB;
    if (targetMB == 0) return;

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return;
    uint64_t totalRamMB = ms.ullTotalPhys / (1024ULL * 1024ULL);

    if (targetMB < 0) {
        if (totalRamMB >= 24576) targetMB = 2048;
        else if (totalRamMB >= 14336) targetMB = 1024;
        else targetMB = 0; // <14 GiB RAM: let OS manage freely
    }
    if (targetMB <= 0) return;

    SIZE_T minWS = static_cast<SIZE_T>(targetMB) * 1024ULL * 1024ULL;
    SIZE_T maxWS = static_cast<SIZE_T>(totalRamMB / 2) * 1024ULL * 1024ULL;
    if (maxWS <= minWS) maxWS = minWS * 2;

    if (SetProcessWorkingSetSizeEx(GetCurrentProcess(), minWS, maxWS, QUOTA_LIMITS_HARDWS_MIN_DISABLE)) {
        LogMsg("Memory: Adaptive working set set to %d MiB min (host RAM %llu MiB).",
               targetMB, static_cast<unsigned long long>(totalRamMB));
    }
}

void WriteStatusJson() {
    if (!g_cfg.writeStatusJson) return;
    const auto& topo = DetectCpuTopology();
    auto vfsStats = vfs::GetStats();
    auto mmStats = mmapcache::GetStats();
    auto rStats = dxgi::GetStats();
    auto mStats = media::GetStats();
    auto pStats = patches::GetStats();

    std::wstring path = std::wstring(g_gameDir) + L"aot3_linux_port.status.json";
    FILE* f = _wfopen(path.c_str(), L"w");
    if (!f) return;

    double avgFps = rStats.avgFrameUs > 0 ? (1000000.0 / static_cast<double>(rStats.avgFrameUs)) : 0.0;
    double p99Fps = rStats.p99FrameUs > 0 ? (1000000.0 / static_cast<double>(rStats.p99FrameUs)) : 0.0;

    std::fprintf(f,
        "{\n"
        "  \"plugin\": \"Thunder Spear (AOT3)\",\n"
        "  \"version\": \"2.3.2\",\n"
        "  \"early_load\": true,\n"
        "  \"ipc_connected\": %s,\n"
        "  \"engine_patches\": {\n"
        "    \"enabled\": %s,\n"
        "    \"applied\": %u,\n"
        "    \"skipped\": %u,\n"
        "    \"task_scheduler_cpu_pct\": %u,\n"
        "    \"resource_load_unlocked\": %s,\n"
        "    \"pso_load_threads\": %u,\n"
        "    \"procedural_init_threads\": %u,\n"
        "    \"meshlet_threads\": %u\n"
        "  },\n"
        "  \"cpu\": {\n"
        "    \"profile\": \"%s\",\n"
        "    \"physical_cores\": %u,\n"
        "    \"logical_cores\": %u,\n"
        "    \"l3_groups\": %u,\n"
        "    \"primary_mask\": \"0x%llx\",\n"
        "    \"background_mask\": \"0x%llx\",\n"
        "    \"managed_threads\": %u\n"
        "  },\n"
        "  \"vfs\": {\n"
        "    \"indexed_files\": %u,\n"
        "    \"nvme_indexed_files\": %u,\n"
        "    \"total_opens\": %llu,\n"
        "    \"nvme_direct_hits\": %llu,\n"
        "    \"case_canon_hits\": %llu,\n"
        "    \"seq_scan_injected\": %llu,\n"
        "    \"mmap_mapped_total\": %u,\n"
        "    \"mmap_active_views\": %u,\n"
        "    \"mmap_read_hits\": %llu,\n"
        "    \"mmap_bytes_served_mb\": %.1f,\n"
        "    \"mmap_seek_hits\": %llu,\n"
        "    \"mmap_sync_reads\": %llu,\n"
        "    \"mmap_overlapped_reads\": %llu,\n"
        "    \"readfileex_calls\": %llu\n"
        "  },\n"
        "  \"media\": {\n"
        "    \"mf_hooked\": %s,\n"
        "    \"readers_created\": %u,\n"
        "    \"hw_disabled_count\": %u,\n"
        "    \"fallback_count\": %u,\n"
        "    \"bridged_frames\": %llu,\n"
        "    \"bridge_errors\": %u\n"
        "  },\n"
        "  \"render\": {\n"
        "    \"factory_hooked\": %s,\n"
        "    \"device_hooked\": %s,\n"
        "    \"swapchain_hooked\": %s,\n"
        "    \"tearing_supported\": %s,\n"
        "    \"frames\": %llu,\n"
        "    \"avg_fps\": %.1f,\n"
        "    \"p99_low_fps\": %.1f,\n"
        "    \"pso_created\": %u,\n"
        "    \"pso_stalls_ge2ms\": %u,\n"
        "    \"max_pso_stall_ms\": %u,\n"
        "    \"execute_calls_per_frame\": %u,\n"
        "    \"cmd_lists_per_frame\": %u,\n"
        "    \"loading_paced_frames\": %llu,\n"
        "    \"tracked_queues\": %u,\n"
        "    \"total_exec_calls\": %llu,\n"
        "    \"total_signal_calls\": %llu,\n"
        "    \"elided_empty_signals\": %llu,\n"
        "    \"total_wait_calls\": %llu,\n"
        "    \"total_sparse_calls\": %llu,\n"
        "    \"queue_pace_waits\": %llu,\n"
        "    \"queue_pace_timeouts\": %llu\n"
        "  }\n"
        "}\n",
        ipc::GetShm() ? "true" : "false",
        pStats.enabled ? "true" : "false",
        pStats.appliedCount, pStats.skippedCount,
        pStats.taskSchedulerPercent,
        pStats.resourceLoadUnlocked ? "true" : "false",
        pStats.psoLoadThreads, pStats.proceduralInitThreads, pStats.meshletThreads,
        topo.profileName, topo.physicalCores, topo.logicalCores, topo.l3GroupCount,
        static_cast<unsigned long long>(topo.primaryMask),
        static_cast<unsigned long long>(topo.backgroundMask),
        threads::GetManagedThreadCount(),
        vfsStats.indexedFiles,
        vfsStats.nvmeIndexedFiles,
        static_cast<unsigned long long>(vfsStats.totalOpens),
        static_cast<unsigned long long>(vfsStats.nvmeDirectHits),
        static_cast<unsigned long long>(vfsStats.caseCanonHits),
        static_cast<unsigned long long>(vfsStats.seqScanInjected),
        mmStats.mappedFilesTotal,
        mmStats.activeViews,
        static_cast<unsigned long long>(mmStats.readHits),
        mmStats.bytesServed / (1024.0 * 1024.0),
        static_cast<unsigned long long>(mmStats.seekHits),
        static_cast<unsigned long long>(mmStats.syncReads),
        static_cast<unsigned long long>(mmStats.overlappedReads),
        static_cast<unsigned long long>(mmStats.readFileExCalls),
        mStats.mfHooked ? "true" : "false",
        mStats.readersCreated, mStats.hwDisabledCount, mStats.fallbackCount,
        static_cast<unsigned long long>(mStats.bridgedFrames), mStats.bridgeErrors,
        rStats.factoryHooked ? "true" : "false",
        rStats.deviceHooked ? "true" : "false",
        rStats.swapChainHooked ? "true" : "false",
        rStats.tearingSupported ? "true" : "false",
        static_cast<unsigned long long>(rStats.frameCount),
        avgFps, p99Fps,
        rStats.psoCreated, rStats.psoStalls, rStats.maxPsoStallMs,
        rStats.executeCallsLastFrame, rStats.cmdListsLastFrame,
        static_cast<unsigned long long>(rStats.loadingPacedFrames),
        rStats.trackedQueues,
        static_cast<unsigned long long>(rStats.totalExecCalls),
        static_cast<unsigned long long>(rStats.totalSignalCalls),
        static_cast<unsigned long long>(rStats.elidedEmptySignals),
        static_cast<unsigned long long>(rStats.totalWaitCalls),
        static_cast<unsigned long long>(rStats.totalSparseCalls),
        static_cast<unsigned long long>(rStats.queuePaceWaits),
        static_cast<unsigned long long>(rStats.queuePaceTimeouts));

    std::fclose(f);
}

DWORD WINAPI BackgroundWorker(LPVOID) {
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    using FnWineGetVersion = const char* (*)(void);
    auto wineVer = hNtdll ? reinterpret_cast<FnWineGetVersion>(
                                reinterpret_cast<void*>(GetProcAddress(hNtdll, "wine_get_version")))
                          : nullptr;
    if (wineVer) {
        LogMsg("Runtime: Wine/Proton %s detected.", wineVer());
    } else {
        LogMsg("Runtime: Native Windows (or Wine version hidden).");
    }

    if (g_cfg.timerResolution1ms && timeBeginPeriod(1) == TIMERR_NOERROR) {
        LogMsg("System: 1ms high-resolution multimedia timer enabled.");
    }
    if (g_cfg.highPriorityProcess) {
        if (SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS)) {
            LogMsg("System: Process priority set to HIGH_PRIORITY_CLASS.");
        } else if (SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS)) {
            LogMsg("System: Process priority set to ABOVE_NORMAL_PRIORITY_CLASS.");
        }
    }
    DisablePowerThrottling();
    ApplyAdaptiveWorkingSet();
    vfs::RunStartupPrefetch();

    WriteStatusJson();

    // Avoid periodic FUSE writes to gameDir when aot3-io-daemon is already streaming telemetry on NVMe!
    bool wrotePostHook = false;
    while (!InterlockedCompareExchange(&g_shuttingDown, 0, 0)) {
        for (int i = 0; i < 150 && !InterlockedCompareExchange(&g_shuttingDown, 0, 0); ++i) {
            Sleep(100);
        }
        if (InterlockedCompareExchange(&g_shuttingDown, 0, 0)) break;
        if (!wrotePostHook && dxgi::GetStats().swapChainHooked) {
            WriteStatusJson();
            wrotePostHook = true;
        } else {
            // Refresh live JSON summary every 15s (includes queue pacer & video bridge telemetry)
            WriteStatusJson();
        }
    }
    return 0;
}

} // namespace

const wchar_t* GetGameDirW() {
    return g_gameDir;
}

void LogMsg(const char* fmt, ...) {
    if (!g_logLockInit) return;
    EnterCriticalSection(&g_logLock);
    std::wstring path = std::wstring(g_gameDir) + L"aot3_linux_port.log";
    FILE* f = _wfopen(path.c_str(), L"a");
    if (f) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        std::fprintf(f, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list args;
        va_start(args, fmt);
        std::vfprintf(f, fmt, args);
        va_end(args);
        std::fputc('\n', f);
        std::fclose(f);
    }
    LeaveCriticalSection(&g_logLock);
}

} // namespace aot3

// Exported so AOT3 Mod Loader v1 loads us inside dinput8.dll's DllMain BEFORE WinMain runs!
extern "C" __declspec(dllexport) int __cdecl AOT3Plugin_EarlyLoad() {
    return 1;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        if (!aot3::g_logLockInit) {
            InitializeCriticalSection(&aot3::g_logLock);
            aot3::g_logLockInit = true;
        }
        aot3::ResolveGameDir();
        aot3::ResetLogFile();
        aot3::LoadConfig(hModule);

        aot3::LogMsg("=== Thunder Spear v2.3.2: AOT3 Performance Mod (EarlyLoad) ===");
        if (!aot3::g_cfg.enabled) {
            aot3::LogMsg("Disabled via aot3_linux_port.ini or AOT3_PORT_DISABLE=1.");
            return TRUE;
        }

        // Detect Wine/Proton vs native Windows so Windows users get zero-config compatibility
        bool isWine = false;
        if (HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll")) {
            isWine = (GetProcAddress(hNtdll, "wine_get_version") != nullptr);
        }
        if (!isWine) {
            aot3::g_cfg.enableIpc = false;
            aot3::g_cfg.canonicalizeCase = false;
            aot3::g_cfg.fixCutsceneBlackScreen = false;
            aot3::LogMsg("Runtime: Native Windows detected — auto-skipping Wine/Proton-only hooks (MediaFix, CaseCanon, Linux IPC).");
        }

        // Order matters: IPC -> Topology -> Multi-Core Engine Patches -> MMap ReadCache -> VFS -> Thread Scheduler -> Media Fix -> DXGI
        if (aot3::g_cfg.enableIpc) {
            aot3::ipc::InitIpc();
        }
        aot3::DetectCpuTopology();
        aot3::patches::ApplyMultiCoreEnginePatches();
        aot3::mmapcache::InitMmapCache();
        aot3::vfs::InitVfsFastPath();
        aot3::threads::InitThreadScheduler();
        if (aot3::g_cfg.fixCutsceneBlackScreen) {
            aot3::media::InitMediaFix();
        }
        aot3::dxgi::InitDxgiStreamlineHooks();
        aot3::WriteStatusJson();

        aot3::g_statusThread = CreateThread(nullptr, 0, aot3::BackgroundWorker, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        InterlockedExchange(&aot3::g_shuttingDown, 1);
        if (aot3::g_statusThread) {
            CloseHandle(aot3::g_statusThread);
            aot3::g_statusThread = nullptr;
        }
        if (aot3::g_cfg.timerResolution1ms) {
            timeEndPeriod(1);
        }
        aot3::WriteStatusJson();
        aot3::mmapcache::ShutdownMmapCache();
        aot3::ipc::ShutdownIpc();
    }
    return TRUE;
}
