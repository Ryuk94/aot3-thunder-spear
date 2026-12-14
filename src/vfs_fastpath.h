#pragma once
#include <cstdint>

namespace aot3::vfs {

struct VfsStats {
    uint32_t indexedFiles = 0;
    uint32_t nvmeIndexedFiles = 0;
    uint64_t totalOpens = 0;
    uint64_t caseCanonHits = 0;
    uint64_t nvmeDirectHits = 0;
    uint64_t seqScanInjected = 0;
};

void InitVfsFastPath();
void RunStartupPrefetch();
VfsStats GetStats();

} // namespace aot3::vfs
