#include "ipc_shm.h"
#include "iat_utils.h"
#include <cstdio>
#include <cstring>

namespace aot3::ipc {

namespace {
HANDLE g_hFile = INVALID_HANDLE_VALUE;
HANDLE g_hMap = nullptr;
SharedTelemetry* g_shm = nullptr;
CRITICAL_SECTION g_ringLock;
bool g_lockInit = false;

uint64_t NowMicros() {
    static LARGE_INTEGER freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (freq.QuadPart <= 0) return 0;
    return static_cast<uint64_t>((now.QuadPart * 1000000ULL) / freq.QuadPart);
}
} // namespace

bool InitIpc() {
    if (!g_cfg.enableIpc) return false;
    if (!g_lockInit) {
        InitializeCriticalSection(&g_ringLock);
        g_lockInit = true;
    }

    // Wine exposes Linux /dev/shm at Z:\dev\shm
    const wchar_t* shmPath = L"Z:\\dev\\shm\\aot3_linux_ipc.bin";
    g_hFile = CreateFileW(
        shmPath,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (g_hFile == INVALID_HANDLE_VALUE) {
        LogMsg("IPC: Linux sidecar daemon not active (standalone Steam mode).");
        return false;
    }

    g_hMap = CreateFileMappingW(
        g_hFile, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(SharedTelemetry)), nullptr);
    if (!g_hMap) {
        CloseHandle(g_hFile);
        g_hFile = INVALID_HANDLE_VALUE;
        return false;
    }

    g_shm = reinterpret_cast<SharedTelemetry*>(
        MapViewOfFile(g_hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedTelemetry)));
    if (!g_shm) {
        CloseHandle(g_hMap);
        CloseHandle(g_hFile);
        g_hMap = nullptr;
        g_hFile = INVALID_HANDLE_VALUE;
        return false;
    }

    if (g_shm->magic != kShmMagic || g_shm->version != kShmVersion) {
        LogMsg("IPC: Shared memory version mismatch (got magic 0x%08x), disabling IPC.", g_shm->magic);
        ShutdownIpc();
        return false;
    }

    g_shm->gamePid = GetCurrentProcessId();
    LogMsg("IPC: Connected to native Linux aot3-io-daemon (daemon PID %u).", g_shm->daemonPid);
    return true;
}

void ShutdownIpc() {
    if (g_shm) {
        UnmapViewOfFile(g_shm);
        g_shm = nullptr;
    }
    if (g_hMap) {
        CloseHandle(g_hMap);
        g_hMap = nullptr;
    }
    if (g_hFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hFile);
        g_hFile = INVALID_HANDLE_VALUE;
    }
}

SharedTelemetry* GetShm() {
    return g_shm;
}

void PushFileEvent(const char* relPath, uint32_t openLatencyUs, bool wasCanonicalized) {
    if (!g_shm || !relPath) return;
    EnterCriticalSection(&g_ringLock);
    uint32_t w = g_shm->ringWriteIdx;
    uint32_t next = (w + 1) % kRingCapacity;
    if (next != g_shm->ringReadIdx) {
        FileEvent& ev = g_shm->ring[w];
        ev.timestampUs = NowMicros();
        ev.openLatencyUs = openLatencyUs;
        ev.wasCanonicalized = wasCanonicalized ? 1 : 0;
        ev.reserved[0] = ev.reserved[1] = ev.reserved[2] = 0;
        std::strncpy(ev.relPath, relPath, sizeof(ev.relPath) - 1);
        ev.relPath[sizeof(ev.relPath) - 1] = '\0';
        MemoryBarrier();
        g_shm->ringWriteIdx = next;
    }
    // Track top slowest file opens (> 500 us) in shared telemetry for live bottleneck diagnosis
    if (openLatencyUs >= 500) {
        int worstIdx = -1;
        uint32_t minLat = openLatencyUs;
        for (int i = 0; i < static_cast<int>(kMaxSlowFiles); ++i) {
            if (std::strcmp(g_shm->slowFiles[i].relPath, relPath) == 0) {
                if (openLatencyUs > g_shm->slowFiles[i].latencyUs) {
                    g_shm->slowFiles[i].latencyUs = openLatencyUs;
                }
                worstIdx = -2;
                break;
            }
            if (g_shm->slowFiles[i].latencyUs < minLat) {
                minLat = g_shm->slowFiles[i].latencyUs;
                worstIdx = i;
            }
        }
        if (worstIdx >= 0) {
            g_shm->slowFiles[worstIdx].latencyUs = openLatencyUs;
            std::strncpy(g_shm->slowFiles[worstIdx].relPath, relPath, sizeof(g_shm->slowFiles[worstIdx].relPath) - 1);
            g_shm->slowFiles[worstIdx].relPath[sizeof(g_shm->slowFiles[worstIdx].relPath) - 1] = '\0';
        }
    }
    LeaveCriticalSection(&g_ringLock);
}

void RecordThread(uint32_t tid, const char* name, int32_t priority, uint64_t affinityMask) {
    if (!g_shm || !name) return;
    EnterCriticalSection(&g_ringLock);
    uint32_t count = g_shm->threadCount;
    for (uint32_t i = 0; i < count && i < kMaxThreads; ++i) {
        if (g_shm->threads[i].tid == tid) {
            g_shm->threads[i].appliedPriority = priority;
            g_shm->threads[i].affinityMask = affinityMask;
            std::strncpy(g_shm->threads[i].name, name, sizeof(g_shm->threads[i].name) - 1);
            g_shm->threads[i].name[sizeof(g_shm->threads[i].name) - 1] = '\0';
            LeaveCriticalSection(&g_ringLock);
            return;
        }
    }
    if (count < kMaxThreads) {
        ThreadRecord& rec = g_shm->threads[count];
        rec.tid = tid;
        rec.appliedPriority = priority;
        rec.affinityMask = affinityMask;
        std::strncpy(rec.name, name, sizeof(rec.name) - 1);
        rec.name[sizeof(rec.name) - 1] = '\0';
        MemoryBarrier();
        g_shm->threadCount = count + 1;
    }
    LeaveCriticalSection(&g_ringLock);
}

} // namespace aot3::ipc
