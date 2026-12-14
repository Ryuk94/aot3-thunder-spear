#include "cpu_topology.h"
#include "iat_utils.h"
#include "ipc_shm.h"
#include <vector>
#include <algorithm>
#include <cstring>

namespace aot3 {

namespace {

struct CoreInfo {
    uint64_t mask = 0;
    uint64_t primaryThreadBit = 0;
    uint64_t smtSiblingBits = 0;
    BYTE efficiencyClass = 0;
};

struct L3Group {
    uint64_t mask = 0;
    DWORD cacheSize = 0;
};

uint64_t LowestSetBit(uint64_t x) {
    return x & (~x + 1ULL);
}

uint32_t PopCount64(uint64_t x) {
    uint32_t c = 0;
    while (x) {
        x &= (x - 1ULL);
        ++c;
    }
    return c;
}

CpuTopology g_topo;
bool g_detected = false;

} // namespace

const CpuTopology& DetectCpuTopology() {
    if (g_detected) return g_topo;
    g_detected = true;

    DWORD_PTR procMask = 0, sysMask = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);
    g_topo.fullMask = static_cast<uint64_t>(procMask ? procMask : 0xFFFF);

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    g_topo.logicalCores = si.dwNumberOfProcessors;

    std::vector<CoreInfo> cores;
    std::vector<L3Group> l3Groups;

    // Query RelationProcessorCore
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len > 0) {
        std::vector<BYTE> buf(len);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                &len)) {
            DWORD offset = 0;
            while (offset < len) {
                auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + offset);
                if (info->Relationship == RelationProcessorCore && info->Processor.GroupCount > 0) {
                    uint64_t m = static_cast<uint64_t>(info->Processor.GroupMask[0].Mask) & g_topo.fullMask;
                    if (m != 0) {
                        CoreInfo ci{};
                        ci.mask = m;
                        ci.primaryThreadBit = LowestSetBit(m);
                        ci.smtSiblingBits = m & ~ci.primaryThreadBit;
                        ci.efficiencyClass = info->Processor.EfficiencyClass;
                        cores.push_back(ci);
                    }
                }
                offset += info->Size;
            }
        }
    }

    // Query RelationCache for L3 cache groups (detects Dual-CCD / X3D V-Cache CCD)
    len = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
    if (len > 0) {
        std::vector<BYTE> buf(len);
        if (GetLogicalProcessorInformationEx(
                RelationCache,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                &len)) {
            DWORD offset = 0;
            while (offset < len) {
                auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + offset);
                if (info->Relationship == RelationCache && info->Cache.Level == 3) {
                    uint64_t m = static_cast<uint64_t>(info->Cache.GroupMask.Mask) & g_topo.fullMask;
                    if (m != 0) {
                        bool dup = false;
                        for (const auto& g : l3Groups) {
                            if (g.mask == m) { dup = true; break; }
                        }
                        if (!dup) {
                            l3Groups.push_back({m, info->Cache.CacheSize});
                        }
                    }
                }
                offset += info->Size;
            }
        }
    }

    g_topo.physicalCores = cores.empty() ? std::max(1u, g_topo.logicalCores / 2)
                                         : static_cast<uint32_t>(cores.size());
    g_topo.l3GroupCount = static_cast<uint32_t>(l3Groups.size());

    // Check for Intel Hybrid (distinct EfficiencyClass values across cores)
    BYTE minEff = 255, maxEff = 0;
    for (const auto& c : cores) {
        minEff = std::min(minEff, c.efficiencyClass);
        maxEff = std::max(maxEff, c.efficiencyClass);
    }
    const bool isHybrid = (!cores.empty() && maxEff > minEff);

    if (g_topo.physicalCores <= 4) {
        // Steam Deck / 4-core handheld: keep all threads available to avoid starvation
        g_topo.profile = CpuProfile::Handheld;
        g_topo.profileName = "Handheld/LowCore";
        g_topo.primaryMask = g_topo.fullMask;
        g_topo.backgroundMask = g_topo.fullMask;
    } else if (isHybrid) {
        // Intel 12th-15th Gen / Core Ultra: pin high-prio to P-cores, background to E-cores/SMT
        g_topo.profile = CpuProfile::IntelHybrid;
        g_topo.profileName = "IntelHybrid";
        uint64_t pMask = 0, bgMask = 0;
        for (const auto& c : cores) {
            if (c.efficiencyClass == maxEff) {
                pMask |= c.primaryThreadBit;
                bgMask |= c.smtSiblingBits;
            } else {
                bgMask |= c.mask;
            }
        }
        g_topo.primaryMask = pMask ? pMask : g_topo.fullMask;
        g_topo.backgroundMask = bgMask ? bgMask : g_topo.fullMask;
    } else if (l3Groups.size() >= 2) {
        // AMD Dual-CCD / X3D (e.g. 7950X3D, 9950X3D, 5900X): pick largest L3 CCD (3D V-Cache!)
        g_topo.profile = CpuProfile::DualCCD;
        g_topo.profileName = "DualCCD/X3D";
        auto bestIt = std::max_element(l3Groups.begin(), l3Groups.end(),
            [](const L3Group& a, const L3Group& b) {
                if (a.cacheSize != b.cacheSize) return a.cacheSize < b.cacheSize;
                return PopCount64(a.mask) < PopCount64(b.mask);
            });
        uint64_t bestCcdMask = bestIt->mask;
        uint64_t prim = 0;
        for (const auto& c : cores) {
            if (c.mask & bestCcdMask) {
                prim |= c.primaryThreadBit;
            }
        }
        g_topo.primaryMask = prim ? prim : bestCcdMask;
        uint64_t other = g_topo.fullMask & ~bestCcdMask;
        g_topo.backgroundMask = other ? other : g_topo.fullMask;
    } else {
        // Single-CCD / Uniform SMT (e.g. Ryzen 5 5600X: 6 physical 0-5, 6 SMT 6-11)
        g_topo.profile = CpuProfile::UniformSMT;
        g_topo.profileName = "UniformSMT";
        uint64_t prim = 0, smt = 0;
        for (const auto& c : cores) {
            prim |= c.primaryThreadBit;
            smt |= c.smtSiblingBits;
        }
        g_topo.primaryMask = prim ? prim : g_topo.fullMask;
        g_topo.backgroundMask = smt ? smt : g_topo.fullMask;
    }

    LogMsg("CPU Topology: profile=%s physical=%u logical=%u l3Groups=%u primaryMask=0x%llx bgMask=0x%llx",
           g_topo.profileName, g_topo.physicalCores, g_topo.logicalCores, g_topo.l3GroupCount,
           static_cast<unsigned long long>(g_topo.primaryMask),
           static_cast<unsigned long long>(g_topo.backgroundMask));

    if (auto* shm = ipc::GetShm()) {
        shm->physicalCores = g_topo.physicalCores;
        shm->logicalCores = g_topo.logicalCores;
        shm->l3GroupCount = g_topo.l3GroupCount;
        shm->cpuProfileId = static_cast<uint32_t>(g_topo.profile);
        shm->primaryMask = g_topo.primaryMask;
        shm->backgroundMask = g_topo.backgroundMask;
        std::strncpy(shm->cpuProfileName, g_topo.profileName, sizeof(shm->cpuProfileName) - 1);
    }

    return g_topo;
}

} // namespace aot3
