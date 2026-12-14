#include "vfs_mmap_cache.h"
#include "iat_utils.h"
#include "ipc_shm.h"
#include <unordered_map>
#include <atomic>
#include <cstring>
#include <cwchar>

namespace aot3::mmapcache {

namespace {

constexpr uint64_t kMaxSingleFileBytes = 8192ULL * 1024 * 1024;   // 8 GiB max per archive (covers 5.5 GiB .fdata packs)
constexpr uint64_t kMaxTotalMappedBytes = 49152ULL * 1024 * 1024; // 48 GiB VA budget (0 extra RAM!)

struct MappedEntry {
    HANDLE hMapping = nullptr;
    const uint8_t* view = nullptr;
    uint64_t size = 0;
    std::atomic<uint64_t> cursor{0};
    std::atomic<uint32_t> refCount{1};
    bool isOverlapped = false;
};

using FnReadFile = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using FnReadFileEx = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPOVERLAPPED, LPOVERLAPPED_COMPLETION_ROUTINE);
using FnSetFilePointerEx = BOOL(WINAPI*)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
using FnGetFileSizeEx = BOOL(WINAPI*)(HANDLE, PLARGE_INTEGER);
using FnGetOverlappedResult = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
using FnCloseHandle = BOOL(WINAPI*)(HANDLE);

FnReadFile g_origReadFile = nullptr;
FnReadFileEx g_origReadFileEx = nullptr;
FnSetFilePointerEx g_origSetFilePointerEx = nullptr;
FnGetFileSizeEx g_origGetFileSizeEx = nullptr;
FnGetOverlappedResult g_origGetOverlappedResult = nullptr;
FnCloseHandle g_origCloseHandle = nullptr;

SRWLOCK g_mapLock = SRWLOCK_INIT;
std::unordered_map<HANDLE, MappedEntry*> g_entries;

std::atomic<uint32_t> g_mappedFilesTotal{0};
std::atomic<uint32_t> g_activeViews{0};
std::atomic<uint64_t> g_activeBytes{0};
std::atomic<uint64_t> g_readHits{0};
std::atomic<uint64_t> g_bytesServed{0};
std::atomic<uint64_t> g_seekHits{0};
std::atomic<uint64_t> g_syncReads{0};
std::atomic<uint64_t> g_overlappedReads{0};
std::atomic<uint64_t> g_readFileExCalls{0};

void ReleaseEntry(MappedEntry* e) {
    if (!e) return;
    if (e->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        if (e->view) UnmapViewOfFile(e->view);
        if (e->hMapping && g_origCloseHandle) g_origCloseHandle(e->hMapping);
        else if (e->hMapping) CloseHandle(e->hMapping);
        g_activeViews.fetch_sub(1, std::memory_order_relaxed);
        g_activeBytes.fetch_sub(e->size, std::memory_order_relaxed);
        delete e;
    }
}

MappedEntry* AcquireEntry(HANDLE hFile) {
    if (!hFile || hFile == INVALID_HANDLE_VALUE) return nullptr;
    AcquireSRWLockShared(&g_mapLock);
    auto it = g_entries.find(hFile);
    MappedEntry* e = (it != g_entries.end()) ? it->second : nullptr;
    if (e) e->refCount.fetch_add(1, std::memory_order_relaxed);
    ReleaseSRWLockShared(&g_mapLock);
    return e;
}

bool HasImmutableArchiveExtW(LPCWSTR path) {
    if (!path || !path[0]) return false;
    const wchar_t* dot = std::wcsrchr(path, L'.');
    if (!dot) return false;
    return (_wcsicmp(dot, L".fdata") == 0 ||
            _wcsicmp(dot, L".file") == 0 ||
            _wcsicmp(dot, L".arc") == 0 ||
            _wcsicmp(dot, L".rdb") == 0 ||
            _wcsicmp(dot, L".bin") == 0);
}

BOOL WINAPI HookReadFile(
    HANDLE hFile,
    LPVOID lpBuffer,
    DWORD nNumberOfBytesToRead,
    LPDWORD lpNumberOfBytesRead,
    LPOVERLAPPED lpOverlapped) {

    MappedEntry* e = AcquireEntry(hFile);
    if (!e) {
        return g_origReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    }

    if (!lpBuffer && nNumberOfBytesToRead > 0) {
        ReleaseEntry(e);
        SetLastError(ERROR_INVALID_USER_BUFFER);
        return FALSE;
    }

    uint64_t offset = 0;
    if (lpOverlapped) {
        g_overlappedReads.fetch_add(1, std::memory_order_relaxed);
        offset = (static_cast<uint64_t>(lpOverlapped->OffsetHigh) << 32) |
                 static_cast<uint64_t>(lpOverlapped->Offset);
    } else {
        g_syncReads.fetch_add(1, std::memory_order_relaxed);
        offset = e->cursor.load(std::memory_order_relaxed);
    }

    if (offset >= e->size) {
        if (lpNumberOfBytesRead) *lpNumberOfBytesRead = 0;
        if (lpOverlapped) {
            lpOverlapped->Internal = 0xC0000011UL; // STATUS_END_OF_FILE
            lpOverlapped->InternalHigh = 0;
            if (lpOverlapped->hEvent) SetEvent(lpOverlapped->hEvent);
            ReleaseEntry(e);
            SetLastError(ERROR_HANDLE_EOF);
            return FALSE;
        }
        ReleaseEntry(e);
        return TRUE;
    }

    uint64_t avail = e->size - offset;
    DWORD toRead = static_cast<DWORD>(avail < nNumberOfBytesToRead ? avail : nNumberOfBytesToRead);

    if (toRead > 0) {
        std::memcpy(lpBuffer, e->view + offset, toRead);
    }

    if (lpOverlapped) {
        lpOverlapped->Internal = 0; // STATUS_SUCCESS
        lpOverlapped->InternalHigh = toRead;
        if (lpNumberOfBytesRead) *lpNumberOfBytesRead = toRead;
        if (lpOverlapped->hEvent) SetEvent(lpOverlapped->hEvent);
    } else {
        e->cursor.store(offset + toRead, std::memory_order_relaxed);
        if (lpNumberOfBytesRead) *lpNumberOfBytesRead = toRead;
    }

    uint64_t hits = g_readHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t totalB = g_bytesServed.fetch_add(toRead, std::memory_order_relaxed) + toRead;
    if ((hits & 0x3F) == 0) {
        if (auto* shm = ipc::GetShm()) {
            shm->mmapReadHits = hits;
            shm->mmapBytesServed = totalB;
            shm->mmapActiveViews = g_activeViews.load(std::memory_order_relaxed);
        }
    }

    ReleaseEntry(e);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI HookReadFileEx(
    HANDLE hFile,
    LPVOID lpBuffer,
    DWORD nNumberOfBytesToRead,
    LPOVERLAPPED lpOverlapped,
    LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine) {

    g_readFileExCalls.fetch_add(1, std::memory_order_relaxed);

    MappedEntry* e = AcquireEntry(hFile);
    if (!e || !lpOverlapped || !lpCompletionRoutine) {
        if (e) ReleaseEntry(e);
        return g_origReadFileEx(hFile, lpBuffer, nNumberOfBytesToRead, lpOverlapped, lpCompletionRoutine);
    }

    if (!lpBuffer && nNumberOfBytesToRead > 0) {
        ReleaseEntry(e);
        SetLastError(ERROR_INVALID_USER_BUFFER);
        return FALSE;
    }

    uint64_t offset = (static_cast<uint64_t>(lpOverlapped->OffsetHigh) << 32) |
                      static_cast<uint64_t>(lpOverlapped->Offset);

    DWORD toRead = 0;
    DWORD errCode = 0;
    if (offset >= e->size) {
        errCode = ERROR_HANDLE_EOF;
        lpOverlapped->Internal = 0xC0000011UL; // STATUS_END_OF_FILE
        lpOverlapped->InternalHigh = 0;
    } else {
        uint64_t avail = e->size - offset;
        toRead = static_cast<DWORD>(avail < nNumberOfBytesToRead ? avail : nNumberOfBytesToRead);
        if (toRead > 0) {
            std::memcpy(lpBuffer, e->view + offset, toRead);
        }
        lpOverlapped->Internal = 0; // STATUS_SUCCESS
        lpOverlapped->InternalHigh = toRead;
    }

    uint64_t hits = g_readHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t totalB = g_bytesServed.fetch_add(toRead, std::memory_order_relaxed) + toRead;
    if ((hits & 0x3F) == 0) {
        if (auto* shm = ipc::GetShm()) {
            shm->mmapReadHits = hits;
            shm->mmapBytesServed = totalB;
            shm->mmapActiveViews = g_activeViews.load(std::memory_order_relaxed);
        }
    }

    ReleaseEntry(e);

    // Verified against AOT3.exe 0x140868e60: completion routine simply logs stats & sets atomic done flag!
    // Invoking it directly eliminates kernel ReadFileEx syscalls AND SleepEx(0, TRUE) APC round-trips.
    lpCompletionRoutine(errCode, toRead, lpOverlapped);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI HookSetFilePointerEx(
    HANDLE hFile,
    LARGE_INTEGER liDistanceToMove,
    PLARGE_INTEGER lpNewFilePointer,
    DWORD dwMoveMethod) {

    MappedEntry* e = AcquireEntry(hFile);
    if (!e) {
        return g_origSetFilePointerEx(hFile, liDistanceToMove, lpNewFilePointer, dwMoveMethod);
    }

    int64_t basePos = 0;
    if (dwMoveMethod == FILE_BEGIN) {
        basePos = 0;
    } else if (dwMoveMethod == FILE_CURRENT) {
        basePos = static_cast<int64_t>(e->cursor.load(std::memory_order_relaxed));
    } else if (dwMoveMethod == FILE_END) {
        basePos = static_cast<int64_t>(e->size);
    } else {
        ReleaseEntry(e);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    int64_t newPos = basePos + liDistanceToMove.QuadPart;
    if (newPos < 0) {
        ReleaseEntry(e);
        SetLastError(ERROR_NEGATIVE_SEEK);
        return FALSE;
    }

    e->cursor.store(static_cast<uint64_t>(newPos), std::memory_order_relaxed);
    if (lpNewFilePointer) lpNewFilePointer->QuadPart = newPos;
    g_seekHits.fetch_add(1, std::memory_order_relaxed);

    ReleaseEntry(e);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI HookGetFileSizeEx(HANDLE hFile, PLARGE_INTEGER lpFileSize) {
    MappedEntry* e = AcquireEntry(hFile);
    if (!e) {
        return g_origGetFileSizeEx(hFile, lpFileSize);
    }
    if (lpFileSize) lpFileSize->QuadPart = static_cast<LONGLONG>(e->size);
    ReleaseEntry(e);
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL WINAPI HookGetOverlappedResult(
    HANDLE hFile,
    LPOVERLAPPED lpOverlapped,
    LPDWORD lpNumberOfBytesTransferred,
    BOOL bWait) {

    MappedEntry* e = AcquireEntry(hFile);
    if (e && lpOverlapped && lpOverlapped->Internal == 0) {
        if (lpNumberOfBytesTransferred) {
            *lpNumberOfBytesTransferred = static_cast<DWORD>(lpOverlapped->InternalHigh);
        }
        ReleaseEntry(e);
        return TRUE;
    }
    if (e) ReleaseEntry(e);
    return g_origGetOverlappedResult(hFile, lpOverlapped, lpNumberOfBytesTransferred, bWait);
}

BOOL WINAPI HookCloseHandle(HANDLE hObject) {
    if (hObject && hObject != INVALID_HANDLE_VALUE) {
        MappedEntry* removed = nullptr;
        AcquireSRWLockExclusive(&g_mapLock);
        auto it = g_entries.find(hObject);
        if (it != g_entries.end()) {
            removed = it->second;
            g_entries.erase(it);
        }
        ReleaseSRWLockExclusive(&g_mapLock);
        if (removed) {
            ReleaseEntry(removed);
        }
    }
    return g_origCloseHandle(hObject);
}

} // namespace

void EvictHandle(HANDLE hFile) {
    if (!hFile || hFile == INVALID_HANDLE_VALUE) return;
    MappedEntry* removed = nullptr;
    AcquireSRWLockExclusive(&g_mapLock);
    auto it = g_entries.find(hFile);
    if (it != g_entries.end()) {
        removed = it->second;
        g_entries.erase(it);
    }
    ReleaseSRWLockExclusive(&g_mapLock);
    if (removed) {
        ReleaseEntry(removed);
    }
}

void RegisterReadOnlyHandle(HANDLE hFile, LPCWSTR path, DWORD flagsAndAttrs) {
    // Always evict any stale entry on this HANDLE first (critical if a DLL closed & OS reused it!)
    EvictHandle(hFile);
    if (!g_cfg.enableMmapReadCache || !hFile || hFile == INVALID_HANDLE_VALUE) return;
    if (!HasImmutableArchiveExtW(path)) return;

    LARGE_INTEGER fsz{};
    BOOL szOk = g_origGetFileSizeEx ? g_origGetFileSizeEx(hFile, &fsz) : GetFileSizeEx(hFile, &fsz);
    if (!szOk || fsz.QuadPart <= 0) return;

    uint64_t sz = static_cast<uint64_t>(fsz.QuadPart);
    if (sz > kMaxSingleFileBytes) return;
    if (g_activeBytes.load(std::memory_order_relaxed) + sz > kMaxTotalMappedBytes) return;

    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hMap) return;

    const void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        if (g_origCloseHandle) g_origCloseHandle(hMap);
        else CloseHandle(hMap);
        return;
    }

    auto* entry = new MappedEntry();
    entry->hMapping = hMap;
    entry->view = reinterpret_cast<const uint8_t*>(view);
    entry->size = sz;
    entry->isOverlapped = (flagsAndAttrs & FILE_FLAG_OVERLAPPED) != 0;

    AcquireSRWLockExclusive(&g_mapLock);
    auto prev = g_entries.find(hFile);
    MappedEntry* old = nullptr;
    if (prev != g_entries.end()) {
        old = prev->second;
        prev->second = entry;
    } else {
        g_entries.emplace(hFile, entry);
    }
    ReleaseSRWLockExclusive(&g_mapLock);

    if (old) ReleaseEntry(old);

    g_mappedFilesTotal.fetch_add(1, std::memory_order_relaxed);
    uint32_t av = g_activeViews.fetch_add(1, std::memory_order_relaxed) + 1;
    g_activeBytes.fetch_add(sz, std::memory_order_relaxed);
    if (auto* shm = ipc::GetShm()) {
        shm->mmapActiveViews = av;
    }
}

void InitMmapCache() {
    if (!g_cfg.enableMmapReadCache) return;

    HMODULE hExe = GetModuleHandleW(nullptr);
    int hooked = 0;
    if (PatchIAT(hExe, "KERNEL32.dll", "ReadFile", HookReadFile, &g_origReadFile)) ++hooked;
    if (PatchIAT(hExe, "KERNEL32.dll", "ReadFileEx", HookReadFileEx, &g_origReadFileEx)) ++hooked;
    if (PatchIAT(hExe, "KERNEL32.dll", "SetFilePointerEx", HookSetFilePointerEx, &g_origSetFilePointerEx)) ++hooked;
    if (PatchIAT(hExe, "KERNEL32.dll", "GetFileSizeEx", HookGetFileSizeEx, &g_origGetFileSizeEx)) ++hooked;
    if (PatchIAT(hExe, "KERNEL32.dll", "GetOverlappedResult", HookGetOverlappedResult, &g_origGetOverlappedResult)) ++hooked;
    if (PatchIAT(hExe, "KERNEL32.dll", "CloseHandle", HookCloseHandle, &g_origCloseHandle)) ++hooked;

    LogMsg("MMapCache: Zero-syscall userspace ReadFile cache active (%d/6 KERNEL32 IAT hooks, 48 GiB VA budget).", hooked);
}

void ShutdownMmapCache() {
    AcquireSRWLockExclusive(&g_mapLock);
    std::unordered_map<HANDLE, MappedEntry*> local;
    local.swap(g_entries);
    ReleaseSRWLockExclusive(&g_mapLock);

    for (auto& kv : local) {
        ReleaseEntry(kv.second);
    }
}

MmapStats GetStats() {
    MmapStats s{};
    s.mappedFilesTotal = g_mappedFilesTotal.load(std::memory_order_relaxed);
    s.activeViews = g_activeViews.load(std::memory_order_relaxed);
    s.activeBytes = g_activeBytes.load(std::memory_order_relaxed);
    s.readHits = g_readHits.load(std::memory_order_relaxed);
    s.bytesServed = g_bytesServed.load(std::memory_order_relaxed);
    s.seekHits = g_seekHits.load(std::memory_order_relaxed);
    s.syncReads = g_syncReads.load(std::memory_order_relaxed);
    s.overlappedReads = g_overlappedReads.load(std::memory_order_relaxed);
    s.readFileExCalls = g_readFileExCalls.load(std::memory_order_relaxed);
    return s;
}

} // namespace aot3::mmapcache
