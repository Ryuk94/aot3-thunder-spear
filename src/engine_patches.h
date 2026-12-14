#pragma once
#include <cstdint>

namespace aot3::patches {

struct PatchStats {
    bool enabled = false;
    uint32_t appliedCount = 0;
    uint32_t skippedCount = 0;
    uint32_t taskSchedulerPercent = 75;
    uint32_t psoLoadThreads = 6;
    uint32_t proceduralInitThreads = 2;
    uint32_t meshletThreads = 12;
    bool resourceLoadUnlocked = false;
};

void ApplyMultiCoreEnginePatches();
PatchStats GetStats();

} // namespace aot3::patches
