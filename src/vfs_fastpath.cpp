#include "vfs_fastpath.h"
#include "vfs_mmap_cache.h"
#include "iat_utils.h"
#include "ipc_shm.h"
#include <unordered_map>
#include <string>
#include <vector>
#include <atomic>
#include <cstring>

namespace aot3::vfs {

namespace {

using FnCreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using FnCreateFileA = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

FnCreateFileW g_origCreateFileW = nullptr;
FnCreateFileA g_origCreateFileA = nullptr;

struct NvmeEntry {
    std::wstring relLower;   // Verified on hash match to prevent any collision
    std::wstring fullWinPath;
};

// Zero-allocation hot-path hash maps (built once at EarlyLoad, read-only thereafter!)
std::unordered_map<uint64_t, NvmeEntry> g_nvmeDirectByHash;
std::unordered_map<uint64_t, std::wstring> g_fdataExactByHash;
std::unordered_map<uint64_t, std::wstring> g_mrExactByHash;
std::wstring g_nvmeRootW;

std::atomic<uint64_t> g_totalOpens{0};
std::atomic<uint64_t> g_caseCanonHits{0};
std::atomic<uint64_t> g_nvmeDirectHits{0};
std::atomic<uint64_t> g_seqScanInjected{0};
uint32_t g_indexedFiles = 0;
uint32_t g_nvmeIndexedFiles = 0;

LARGE_INTEGER g_qpcFreq{};

inline uint64_t Fnv1aLowerW(const wchar_t* s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        wchar_t c = s[i];
        if (c == L'\\') c = L'/';
        else if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
        h ^= static_cast<uint64_t>(c & 0xFFFF);
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring ToLowerW(const wchar_t* s, size_t len) {
    std::wstring out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        wchar_t c = s[i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
        out.push_back(c);
    }
    return out;
}

void IndexDirectory(const std::wstring& fullDir, const wchar_t* requiredExt, std::unordered_map<uint64_t, std::wstring>& table) {
    std::wstring pattern = fullDir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return;

    size_t extLen = requiredExt ? std::wcslen(requiredExt) : 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring exact(fd.cFileName);
        if (extLen > 0) {
            if (exact.size() <= extLen) continue;
            std::wstring tail = ToLowerW(exact.c_str() + exact.size() - extLen, extLen);
            if (tail != requiredExt) continue;
        }
        uint64_t h = Fnv1aLowerW(exact.c_str(), exact.size());
        table.emplace(h, std::move(exact));
        ++g_indexedFiles;
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
}

void IndexNvmeTreeRecursive(const std::wstring& dirWinPath, const std::wstring& relPrefixLower, int depth) {
    if (depth > 5) return;
    std::wstring pattern = dirWinPath + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        std::wstring name(fd.cFileName);
        std::wstring lower = ToLowerW(name.c_str(), name.size());
        std::wstring fullWin = dirWinPath + L"\\" + name;
        std::wstring relLower = relPrefixLower.empty() ? lower : (relPrefixLower + L"/" + lower);

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            IndexNvmeTreeRecursive(fullWin, relLower, depth + 1);
        } else {
            uint64_t h = Fnv1aLowerW(relLower.c_str(), relLower.size());
            g_nvmeDirectByHash.emplace(h, NvmeEntry{std::move(relLower), std::move(fullWin)});
            ++g_nvmeIndexedFiles;
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
}

void InitNvmeDirectCache() {
    wchar_t envVal[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"AOT3_NVME_CACHE", envVal, MAX_PATH);
    std::wstring unixPath;
    if (n > 0 && n < MAX_PATH) {
        unixPath = envVal;
    } else {
        wchar_t homeEnv[MAX_PATH] = {0};
        DWORD hn = GetEnvironmentVariableW(L"HOME", homeEnv, MAX_PATH);
        if (hn > 0 && hn < MAX_PATH) {
            unixPath = std::wstring(homeEnv) + L"/Games/aot3-nvme-cache";
        }
    }
    if (unixPath.empty()) return;

    std::wstring winPath;
    if (unixPath[0] == L'/') {
        winPath = L"Z:";
        for (wchar_t c : unixPath) {
            winPath.push_back(c == L'/' ? L'\\' : c);
        }
    } else {
        winPath = unixPath;
    }
    while (!winPath.empty() && winPath.back() == L'\\') winPath.pop_back();

    DWORD attr = GetFileAttributesW((winPath + L"\\asset").c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return;
    }

    g_nvmeRootW = winPath + L"\\";
    g_nvmeDirectByHash.reserve(4096);
    IndexNvmeTreeRecursive(winPath + L"\\asset", L"asset", 0);

    LogMsg("VFS: Indexed %u NVMe direct-bypass files (zero-alloc FNV-1a) under %ls.",
           g_nvmeIndexedFiles, g_nvmeRootW.c_str());
}

inline DWORD OptimizeFlags(DWORD dwDesiredAccess, DWORD dwFlagsAndAttributes) {
    if (!g_cfg.injectSequentialScan) return dwFlagsAndAttributes;
    const bool isReadOnly = (dwDesiredAccess & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) == 0;
    const bool hasSpecial = (dwFlagsAndAttributes & (FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED)) != 0;
    if (isReadOnly && !hasSpecial && !(dwFlagsAndAttributes & FILE_FLAG_SEQUENTIAL_SCAN)) {
        dwFlagsAndAttributes |= FILE_FLAG_SEQUENTIAL_SCAN;
        uint64_t v = g_seqScanInjected.fetch_add(1, std::memory_order_relaxed) + 1;
        if (auto* shm = ipc::GetShm()) shm->seqScanInjected = v;
    }
    return dwFlagsAndAttributes;
}

// Zero-allocation stack-only asset path resolver (~15 ns hot path!)
bool TryResolveAssetPathW(
    LPCWSTR lpFileName,
    DWORD dwDesiredAccess,
    wchar_t* outBuf,
    size_t outCap,
    char* relOut,
    size_t relCap,
    bool* wasRewritten,
    bool* wasNvmeDirect) {

    *wasRewritten = false;
    *wasNvmeDirect = false;
    relOut[0] = '\0';
    if (!lpFileName || !lpFileName[0]) return false;

    // Locate "asset\" or "asset/" in-place with zero heap allocations
    const wchar_t* assetStart = nullptr;
    for (const wchar_t* p = lpFileName; *p; ++p) {
        if ((p == lpFileName || *(p - 1) == L'\\' || *(p - 1) == L'/') &&
            (p[0] == L'a' || p[0] == L'A') &&
            (p[1] == L's' || p[1] == L'S') &&
            (p[2] == L's' || p[2] == L'S') &&
            (p[3] == L'e' || p[3] == L'E') &&
            (p[4] == L't' || p[4] == L'T') &&
            (p[5] == L'\\' || p[5] == L'/')) {
            assetStart = p;
            break;
        }
    }
    if (!assetStart) return false;

    // Normalize relative path on stack & compute FNV-1a hash in a single pass
    wchar_t relLowerStack[260];
    size_t relLen = 0;
    uint64_t relHash = 14695981039346656037ULL;
    const wchar_t* lastSep = nullptr;

    for (const wchar_t* q = assetStart; *q && relLen + 1 < 260; ++q) {
        wchar_t c = *q;
        if (c == L'\\' || c == L'/') {
            c = L'/';
            lastSep = q;
        } else if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c + (L'a' - L'A'));
        }
        relLowerStack[relLen] = c;
        if (relLen + 1 < relCap) relOut[relLen] = static_cast<char>(c & 0x7F);
        relHash ^= static_cast<uint64_t>(c & 0xFFFF);
        relHash *= 1099511628211ULL;
        ++relLen;
    }
    relLowerStack[relLen] = L'\0';
    relOut[relLen < relCap ? relLen : relCap - 1] = '\0';

    // 1. Direct NVMe Bypass (zero ntfs-3g FUSE traversal!)
    const bool isReadOnly = (dwDesiredAccess & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) == 0;
    if (isReadOnly && !g_nvmeDirectByHash.empty()) {
        auto it = g_nvmeDirectByHash.find(relHash);
        if (it != g_nvmeDirectByHash.end() &&
            it->second.relLower.size() == relLen &&
            std::wmemcmp(it->second.relLower.c_str(), relLowerStack, relLen) == 0 &&
            it->second.fullWinPath.size() + 1 < outCap) {
            std::wmemcpy(outBuf, it->second.fullWinPath.c_str(), it->second.fullWinPath.size() + 1);
            *wasRewritten = true;
            *wasNvmeDirect = true;
            uint64_t hits = g_nvmeDirectHits.fetch_add(1, std::memory_order_relaxed) + 1;
            if (auto* shm = ipc::GetShm()) shm->nvmeDirectHits = hits;
            return true;
        }
    }

    // 2. Fallback: zero-alloc exact case canonicalization on original drive
    if (!g_cfg.canonicalizeCase || !lastSep || !lastSep[1]) return true;
    const wchar_t* filePart = lastSep + 1;
    size_t fileLen = std::wcslen(filePart);
    uint64_t fileHash = Fnv1aLowerW(filePart, fileLen);

    const std::unordered_map<uint64_t, std::wstring>* table = nullptr;
    if (relLen > 20 && std::wmemcmp(relLowerStack, L"asset/fdata/release/", 20) == 0 && !g_fdataExactByHash.empty()) {
        table = &g_fdataExactByHash;
    } else if (relLen > 9 && std::wmemcmp(relLowerStack, L"asset/mr/", 9) == 0 && !g_mrExactByHash.empty()) {
        table = &g_mrExactByHash;
    }
    if (!table) return true;

    auto it = table->find(fileHash);
    if (it != table->end() && it->second.size() == fileLen && std::wcscmp(filePart, it->second.c_str()) != 0) {
        size_t dirLen = static_cast<size_t>(filePart - lpFileName);
        if (dirLen + fileLen + 1 < outCap) {
            std::wmemcpy(outBuf, lpFileName, dirLen);
            std::wmemcpy(outBuf + dirLen, it->second.c_str(), fileLen + 1);
            *wasRewritten = true;
            uint64_t hits = g_caseCanonHits.fetch_add(1, std::memory_order_relaxed) + 1;
            if (auto* shm = ipc::GetShm()) shm->caseCanonHits = hits;
        }
    }
    return true;
}

HANDLE WINAPI HookCreateFileW(
    LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile) {

    uint64_t opens = g_totalOpens.fetch_add(1, std::memory_order_relaxed) + 1;
    if (auto* shm = ipc::GetShm()) shm->fileOpenCount = opens;

    wchar_t resolvedBuf[MAX_PATH * 2];
    char relPath[112];
    bool rewritten = false;
    bool nvmeDirect = false;
    bool isTrackedAsset = TryResolveAssetPathW(
        lpFileName, dwDesiredAccess, resolvedBuf, MAX_PATH * 2,
        relPath, sizeof(relPath), &rewritten, &nvmeDirect);

    LPCWSTR actualPath = rewritten ? resolvedBuf : lpFileName;
    DWORD flags = OptimizeFlags(dwDesiredAccess, dwFlagsAndAttributes);

    LARGE_INTEGER t0{}, t1{};
    if (isTrackedAsset && ipc::GetShm()) {
        QueryPerformanceCounter(&t0);
    }

    HANDLE h = g_origCreateFileW(
        actualPath, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
        dwCreationDisposition, flags, hTemplateFile);

    if (h == INVALID_HANDLE_VALUE && nvmeDirect) {
        h = g_origCreateFileW(
            lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
            dwCreationDisposition, flags, hTemplateFile);
    }

    if (h != INVALID_HANDLE_VALUE && g_cfg.enableMmapReadCache) {
        const bool isReadOnly = (dwDesiredAccess & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) == 0;
        if (isReadOnly) {
            mmapcache::RegisterReadOnlyHandle(h, actualPath, flags);
        } else {
            mmapcache::EvictHandle(h);
        }
    }

    if (isTrackedAsset && h != INVALID_HANDLE_VALUE && ipc::GetShm() && relPath[0]) {
        QueryPerformanceCounter(&t1);
        uint32_t latUs = 0;
        if (g_qpcFreq.QuadPart > 0) {
            latUs = static_cast<uint32_t>(((t1.QuadPart - t0.QuadPart) * 1000000ULL) / g_qpcFreq.QuadPart);
        }
        ipc::PushFileEvent(relPath, latUs, rewritten);
    }
    return h;
}

HANDLE WINAPI HookCreateFileA(
    LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile) {

    uint64_t opens = g_totalOpens.fetch_add(1, std::memory_order_relaxed) + 1;
    if (auto* shm = ipc::GetShm()) shm->fileOpenCount = opens;

    DWORD flags = OptimizeFlags(dwDesiredAccess, dwFlagsAndAttributes);
    HANDLE h = g_origCreateFileA(
        lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
        dwCreationDisposition, flags, hTemplateFile);
    if (h != INVALID_HANDLE_VALUE && g_cfg.enableMmapReadCache) {
        mmapcache::EvictHandle(h);
    }
    return h;
}

void PrefetchFileSequential(const std::wstring& path, size_t maxBytes) {
    HANDLE hFile = g_origCreateFileW
        ? g_origCreateFileW(path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)
        : CreateFileW(path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

    if (hFile == INVALID_HANDLE_VALUE) return;

    const size_t kChunk = 256 * 1024;
    std::vector<char> buf(kChunk);
    size_t total = 0;
    DWORD br = 0;
    while (total < maxBytes && ReadFile(hFile, buf.data(), static_cast<DWORD>(kChunk), &br, nullptr) && br > 0) {
        total += br;
    }
    CloseHandle(hFile);
}

} // namespace

void InitVfsFastPath() {
    if (!g_cfg.enableVfsFastPath) return;

    QueryPerformanceFrequency(&g_qpcFreq);

    std::wstring gameDir = GetGameDirW();
    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);

    InitNvmeDirectCache();

    g_fdataExactByHash.reserve(2048);
    g_mrExactByHash.reserve(512);
    IndexDirectory(gameDir + L"asset\\fdata\\release", L".fdata", g_fdataExactByHash);
    IndexDirectory(gameDir + L"asset\\mr", L".webm", g_mrExactByHash);

    QueryPerformanceCounter(&t1);
    double ms = g_qpcFreq.QuadPart > 0
        ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0) / static_cast<double>(g_qpcFreq.QuadPart)
        : 0.0;

    LogMsg("VFS: Indexed %u game assets + %u NVMe direct-bypass files (zero-alloc) in %.2f ms.",
           g_indexedFiles, g_nvmeIndexedFiles, ms);

    HMODULE hExe = GetModuleHandleW(nullptr);
    if (PatchIAT(hExe, "KERNEL32.dll", "CreateFileW", HookCreateFileW, &g_origCreateFileW)) {
        LogMsg("VFS: Hooked KERNEL32.dll!CreateFileW (zero-alloc NVMe bypass + case-canonical + SEQUENTIAL_SCAN).");
    }
    if (PatchIAT(hExe, "KERNEL32.dll", "CreateFileA", HookCreateFileA, &g_origCreateFileA)) {
        LogMsg("VFS: Hooked KERNEL32.dll!CreateFileA (SEQUENTIAL_SCAN).");
    }
}

void RunStartupPrefetch() {
    if (!g_cfg.prefetchOnStartup) return;
    if (ipc::GetShm() != nullptr) {
        LogMsg("VFS: Native Linux aot3-io-daemon active — delegating bulk page-cache warmup to daemon.");
        return;
    }

    std::wstring gameDir = GetGameDirW();
    PrefetchFileSequential(gameDir + L"vkd3d-proton.cache", 64ULL * 1024 * 1024);
    PrefetchFileSequential(gameDir + L"AOT3.exe", 96ULL * 1024 * 1024);
    PrefetchFileSequential(gameDir + L"asset\\fdata\\release\\system.rdb", 8ULL * 1024 * 1024);
    LogMsg("VFS: Standalone startup prefetch complete.");
}

VfsStats GetStats() {
    VfsStats s{};
    s.indexedFiles = g_indexedFiles;
    s.nvmeIndexedFiles = g_nvmeIndexedFiles;
    s.totalOpens = g_totalOpens.load(std::memory_order_relaxed);
    s.caseCanonHits = g_caseCanonHits.load(std::memory_order_relaxed);
    s.nvmeDirectHits = g_nvmeDirectHits.load(std::memory_order_relaxed);
    s.seqScanInjected = g_seqScanInjected.load(std::memory_order_relaxed);
    return s;
}

} // namespace aot3::vfs
