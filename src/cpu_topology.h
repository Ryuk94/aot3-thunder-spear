#pragma once
#include <cstdint>

namespace aot3 {

enum class CpuProfile : uint32_t {
    Unknown = 0,
    UniformSMT = 1,   // e.g. Ryzen 5 5600X (6C/12T single CCX/CCD)
    DualCCD = 2,      // e.g. Ryzen 9 7950X3D / 9950X3D / 5900X
    IntelHybrid = 3,  // e.g. Intel 12th-15th Gen P+E cores
    Handheld = 4      // <= 4 physical cores (e.g. Steam Deck)
};

struct CpuTopology {
    CpuProfile profile = CpuProfile::Unknown;
    uint32_t physicalCores = 0;
    uint32_t logicalCores = 0;
    uint32_t l3GroupCount = 0;
    uint64_t fullMask = 0;
    uint64_t primaryMask = 0;    // Main / Render / HighPrio workers
    uint64_t backgroundMask = 0; // LowPrio / SoftBody / Overflow workers
    const char* profileName = "Unknown";
};

const CpuTopology& DetectCpuTopology();

} // namespace aot3
