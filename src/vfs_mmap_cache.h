#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>

namespace aot3::mmapcache {

struct MmapStats {
    uint32_t mappedFilesTotal = 0;
    uint32_t activeViews = 0;
    uint64_t activeBytes = 0;
    uint64_t readHits = 0;
    uint64_t bytesServed = 0;
    uint64_t seekHits = 0;
    uint64_t syncReads = 0;
    uint64_t overlappedReads = 0;
    uint64_t readFileExCalls = 0;
};

void InitMmapCache();
void ShutdownMmapCache();
void EvictHandle(HANDLE hFile);
void RegisterReadOnlyHandle(HANDLE hFile, LPCWSTR path, DWORD flagsAndAttrs);
MmapStats GetStats();

} // namespace aot3::mmapcache
