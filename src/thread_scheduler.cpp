#include "thread_scheduler.h"
#include "cpu_topology.h"
#include "iat_utils.h"
#include "ipc_shm.h"
#include <atomic>
#include <cstring>
#include <cwchar>

namespace aot3::threads {

namespace {

using FnSetThreadPriority = BOOL(WINAPI*)(HANDLE, int);
using FnSetThreadDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
using FnSetThreadSelectedCpuSets = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);

FnSetThreadPriority g_origSetThreadPriority = nullptr;
FnSetThreadDescription g_origSetThreadDescription = nullptr;
FnSetThreadSelectedCpuSets g_origSetThreadSelectedCpuSets = nullptr;

std::atomic<uint32_t> g_managedThreads{0};
std::atomic<bool> g_mainPinned{false};
HANDLE g_mainThreadHandle = nullptr;
DWORD g_mainThreadId = 0;

bool ContainsI(const char* haystack, const char* needle) {
    if (!haystack || !needle) return false;
    size_t nlen = std::strlen(needle);
    if (nlen == 0) return true;
    for (const char* p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0') {
            char a = p[i];
            char b = needle[i];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
            if (a != b) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

BOOL WINAPI HookSetThreadPriority(HANDLE hThread, int nPriority) {
    if (g_cfg.antiStarveWorkers &&
        nPriority < THREAD_PRIORITY_NORMAL && nPriority >= THREAD_PRIORITY_IDLE) {
        nPriority = THREAD_PRIORITY_NORMAL;
    }
    return g_origSetThreadPriority(hThread, nPriority);
}

BOOL WINAPI HookSetThreadSelectedCpuSets(HANDLE hThread, const ULONG* cpuSetIds, ULONG cpuSetIdCount) {
    // Allow our topology engine to control affinity cleanly rather than hardcoded Windows CPU sets
    if (g_cfg.pinHighPrioToPrimary) {
        const auto& topo = DetectCpuTopology();
        if (topo.profile == CpuProfile::DualCCD || topo.profile == CpuProfile::IntelHybrid) {
            return TRUE; // Handled via SetThreadAffinityMask in HookSetThreadDescription
        }
    }
    return g_origSetThreadSelectedCpuSets(hThread, cpuSetIds, cpuSetIdCount);
}

HRESULT WINAPI HookSetThreadDescription(HANDLE hThread, PCWSTR lpThreadDescription) {
    HRESULT hr = g_origSetThreadDescription(hThread, lpThreadDescription);
    if (!lpThreadDescription || !lpThreadDescription[0]) return hr;

    char name[64]{};
    WideCharToMultiByte(CP_UTF8, 0, lpThreadDescription, -1, name, sizeof(name) - 1, nullptr, nullptr);

    const auto& topo = DetectCpuTopology();
    DWORD tid = GetThreadId(hThread);
    int appliedPrio = GetThreadPriority(hThread);
    uint64_t appliedMask = topo.fullMask;

    // Do not downgrade time-critical dispatcher threads (e.g. SynergisticDispatcherTask at prio 15)
    if (ContainsI(name, "SynergisticDispatcher")) {
        appliedMask = topo.fullMask;
    } else if (ContainsI(name, "ExecuteCommandLists") ||
               ContainsI(name, "TS_BINDLESS_UP") ||
               ContainsI(name, "HighPrio") ||
               ContainsI(name, "Render") ||
               ContainsI(name, "Main")) {
        // Tier 1: Critical render submission, bindless upload, & high-prio engine workers -> physical cores
        appliedPrio = THREAD_PRIORITY_ABOVE_NORMAL;
        if (g_origSetThreadPriority) g_origSetThreadPriority(hThread, appliedPrio);
        if (g_cfg.pinHighPrioToPrimary && topo.primaryMask != 0 && topo.primaryMask != topo.fullMask) {
            appliedMask = topo.primaryMask;
            SetThreadAffinityMask(hThread, static_cast<DWORD_PTR>(appliedMask));
        }
    } else if (g_cfg.boostFsThreads && (
               ContainsI(name, "KtglFsThread") ||
               ContainsI(name, "ODILFileRead") ||
               ContainsI(name, "KIDS_STM_ReqMap") ||
               ContainsI(name, "KIDSResourceScheduler") ||
               ContainsI(name, "ResourceLoad") ||
               ContainsI(name, "PsoLoad") ||
               ContainsI(name, "MeshletReqload") ||
               ContainsI(name, "ResourceLoader") ||
               ContainsI(name, "BackLoadTask") ||
               ContainsI(name, "LoadResource"))) {
        // Tier 2: All Katana streaming, asset decompression, PSO, meshlet, and cutscene loader pools
        appliedPrio = THREAD_PRIORITY_ABOVE_NORMAL;
        if (g_origSetThreadPriority) g_origSetThreadPriority(hThread, appliedPrio);
        appliedMask = topo.fullMask;
        SetThreadAffinityMask(hThread, static_cast<DWORD_PTR>(appliedMask));
    } else if (ContainsI(name, "LowPrio") ||
               ContainsI(name, "SoftBody") ||
               ContainsI(name, "Cloth") ||
               ContainsI(name, "OceanThread") ||
               ContainsI(name, "SaveDataThread") ||
               ContainsI(name, "UnitHeaderThread")) {
        // Tier 3: Background simulation / save / softbody workers -> anti-starved on SMT siblings / E-cores
        if (g_cfg.antiStarveWorkers && appliedPrio < THREAD_PRIORITY_NORMAL) {
            appliedPrio = THREAD_PRIORITY_NORMAL;
            if (g_origSetThreadPriority) g_origSetThreadPriority(hThread, appliedPrio);
        }
        if (g_cfg.pinHighPrioToPrimary && topo.backgroundMask != 0 && topo.profile != CpuProfile::Handheld) {
            appliedMask = topo.backgroundMask;
            SetThreadAffinityMask(hThread, static_cast<DWORD_PTR>(appliedMask));
        }
    } else if (ContainsI(name, "DefaultWorker") || ContainsI(name, "KIDSTaskScheduler")) {
        if (g_cfg.antiStarveWorkers && appliedPrio < THREAD_PRIORITY_NORMAL) {
            appliedPrio = THREAD_PRIORITY_NORMAL;
            if (g_origSetThreadPriority) g_origSetThreadPriority(hThread, appliedPrio);
        }
    }

    uint32_t count = g_managedThreads.fetch_add(1, std::memory_order_relaxed) + 1;
    ipc::RecordThread(tid, name, appliedPrio, appliedMask);

    if (count <= 32) {
        LogMsg("Thread[%u] '%s': prio=%d affinity=0x%llx",
               tid, name, appliedPrio, static_cast<unsigned long long>(appliedMask));
    }

    return hr;
}

} // namespace

void PinMainThreadNow() {
    if (g_mainPinned.exchange(true)) return;
    if (!g_cfg.enableThreadScheduler || !g_cfg.pinHighPrioToPrimary) return;
    const auto& topo = DetectCpuTopology();
    if (g_mainThreadHandle && topo.primaryMask != 0 && topo.primaryMask != topo.fullMask) {
        SetThreadAffinityMask(g_mainThreadHandle, static_cast<DWORD_PTR>(topo.primaryMask));
        SetThreadPriority(g_mainThreadHandle, THREAD_PRIORITY_ABOVE_NORMAL);
        ipc::RecordThread(g_mainThreadId, "AOT3_MainThread", THREAD_PRIORITY_ABOVE_NORMAL, topo.primaryMask);
        LogMsg("Threads: Deferred pin applied to AOT3_MainThread (tid=%u, mask=0x%llx) — driver/overlay threads stay unrestricted.",
               g_mainThreadId, static_cast<unsigned long long>(topo.primaryMask));
    }
}

void InitThreadScheduler() {
    if (!g_cfg.enableThreadScheduler) return;

    DetectCpuTopology();
    // Save real handle to main thread, but defer pinning until CreateSwapChainForHwnd so
    // MangoHud / vkd3d / driver threads spawned during init don't inherit a restricted mask!
    g_mainThreadId = GetCurrentThreadId();
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                    &g_mainThreadHandle, THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, 0);

    HMODULE hExe = GetModuleHandleW(nullptr);
    if (PatchIAT(hExe, "KERNEL32.dll", "SetThreadPriority", HookSetThreadPriority, &g_origSetThreadPriority)) {
        LogMsg("Threads: Hooked KERNEL32.dll!SetThreadPriority (anti-starvation).");
    }
    if (PatchIAT(hExe, "KERNEL32.dll", "SetThreadDescription", HookSetThreadDescription, &g_origSetThreadDescription)) {
        LogMsg("Threads: Hooked KERNEL32.dll!SetThreadDescription (Katana named-thread scheduler).");
    }
    if (PatchIAT(hExe, "KERNEL32.dll", "SetThreadSelectedCpuSets", HookSetThreadSelectedCpuSets, &g_origSetThreadSelectedCpuSets)) {
        LogMsg("Threads: Hooked KERNEL32.dll!SetThreadSelectedCpuSets.");
    }
}

uint32_t GetManagedThreadCount() {
    return g_managedThreads.load(std::memory_order_relaxed);
}

} // namespace aot3::threads
