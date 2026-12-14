#include "engine_patches.h"
#include "cpu_topology.h"
#include "iat_utils.h"
#include <algorithm>
#include <cstring>

namespace aot3::patches {

namespace {

PatchStats g_stats;

// Verify RVA is inside the executable image and exact original bytes match before patching (siteguard)
bool VerifyAndPatchBytes(
    BYTE* imageBase,
    size_t imageSize,
    uint32_t rva,
    const BYTE* expected,
    size_t expectedLen,
    size_t writeOffset,
    const BYTE* replacement,
    size_t replacementLen,
    const char* siteName) {

    if (static_cast<size_t>(rva) + expectedLen > imageSize) {
        LogMsg("Patch[%s]: RVA 0x%x out of image bounds, skipping safely.", siteName, rva);
        ++g_stats.skippedCount;
        return false;
    }

    BYTE* addr = imageBase + rva;
    if (std::memcmp(addr, expected, expectedLen) != 0) {
        LogMsg("Patch[%s]: Byte signature mismatch at RVA 0x%x (different game build?), skipping safely.", siteName, rva);
        ++g_stats.skippedCount;
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(addr + writeOffset, replacementLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        LogMsg("Patch[%s]: VirtualProtect failed (err=%lu), skipping.", siteName, GetLastError());
        ++g_stats.skippedCount;
        return false;
    }

    std::memcpy(addr + writeOffset, replacement, replacementLen);
    VirtualProtect(addr + writeOffset, replacementLen, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), addr + writeOffset, replacementLen);

    ++g_stats.appliedCount;
    return true;
}

} // namespace

void ApplyMultiCoreEnginePatches() {
    g_stats.enabled = g_cfg.enableMultiCoreLoadUnlock;
    if (!g_cfg.enableMultiCoreLoadUnlock) {
        LogMsg("EnginePatches: Multi-core load unlock disabled in INI.");
        return;
    }

    HMODULE hExe = GetModuleHandleW(nullptr);
    if (!hExe) return;

    auto* base = reinterpret_cast<BYTE*>(hExe);
    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    size_t imageSize = nt->OptionalHeader.SizeOfImage;

    const auto& topo = DetectCpuTopology();
    uint32_t logical = std::max(2u, topo.logicalCores);

    // Dynamic hardware-agnostic thread targets:
    // - PsoLoad: hardcoded 6 -> scale to clamp(logical, 6, 16) (12 on 5600X, 16 on 8C/16T+ / X3D)
    // - ProceduralInit: hardcoded 2 -> scale to clamp(logical/2, 4, 12) (6 on 5600X, 8-12 on high-core CPUs)
    // - MeshletReqload: hardcoded 12 -> scale to clamp(logical, 12, 16)
    uint32_t targetPso = (g_cfg.psoLoadThreads > 0)
        ? static_cast<uint32_t>(g_cfg.psoLoadThreads)
        : std::clamp<uint32_t>(logical, 6u, 16u);
    uint32_t targetProc = (g_cfg.proceduralInitThreads > 0)
        ? static_cast<uint32_t>(g_cfg.proceduralInitThreads)
        : std::clamp<uint32_t>(logical / 2u, 4u, 12u);
    uint32_t targetMesh = std::clamp<uint32_t>(logical, 12u, 16u);

    // 1. Unlock KIDSTS[s1:ResourceLoad] from (logicalCores - 2) -> full logicalCores
    //    0x140845030: 83 c0 fe 83 f8 01 72 14   (add eax, -2) -> add eax, 0
    //    0x140845047: 83 c0 fe eb 05 b8 01 00   (add eax, -2) -> add eax, 0
    {
        const BYTE expA[8] = {0x83, 0xc0, 0xfe, 0x83, 0xf8, 0x01, 0x72, 0x14};
        const BYTE expB[8] = {0x83, 0xc0, 0xfe, 0xeb, 0x05, 0xb8, 0x01, 0x00};
        const BYTE zeroImm[1] = {0x00};
        bool okA = VerifyAndPatchBytes(base, imageSize, 0x0845030, expA, sizeof(expA), 2, zeroImm, 1, "ResourceLoad_sub2_a");
        bool okB = VerifyAndPatchBytes(base, imageSize, 0x0845047, expB, sizeof(expB), 2, zeroImm, 1, "ResourceLoad_sub2_b");
        if (okA && okB) {
            g_stats.resourceLoadUnlocked = true;
            LogMsg("EnginePatches: Unlocked KIDSTS[s1:ResourceLoad] pool (removed -2 thread cap -> %u threads).", logical);
        }
    }

    // 2. Scale KIDSTS[s2:PsoLoad] from hardcoded 6 -> targetPso
    //    0x1434a5aa3: c7 45 f7 06 00 00 00 48   (mov DWORD PTR [rbp-0x9], 6)
    if (targetPso > 6) {
        const BYTE expPso[8] = {0xc7, 0x45, 0xf7, 0x06, 0x00, 0x00, 0x00, 0x48};
        BYTE repl[4];
        std::memcpy(repl, &targetPso, 4);
        if (VerifyAndPatchBytes(base, imageSize, 0x34a5aa3, expPso, sizeof(expPso), 3, repl, 4, "PsoLoad_count")) {
            g_stats.psoLoadThreads = targetPso;
            LogMsg("EnginePatches: Scaled KIDSTS[s2:PsoLoad] from 6 -> %u threads.", targetPso);
        }
    }

    // 3. Scale KIDSTS[s3:ProceduralInit] from hardcoded 2 -> targetProc
    //    0x1434a5ade: c7 45 f7 02 00 00 00 48   (mov DWORD PTR [rbp-0x9], 2)
    if (targetProc > 2) {
        const BYTE expProc[8] = {0xc7, 0x45, 0xf7, 0x02, 0x00, 0x00, 0x00, 0x48};
        BYTE repl[4];
        std::memcpy(repl, &targetProc, 4);
        if (VerifyAndPatchBytes(base, imageSize, 0x34a5ade, expProc, sizeof(expProc), 3, repl, 4, "ProceduralInit_cnt")) {
            g_stats.proceduralInitThreads = targetProc;
            LogMsg("EnginePatches: Scaled KIDSTS[s3:ProceduralInit] from 2 -> %u threads.", targetProc);
        }
    }

    // 4. Scale KIDSTS[s67:MeshletReqload] from hardcoded 12 -> targetMesh (for 16T+ CPUs)
    //    0x1434a5b19: c7 45 f7 0c 00 00 00 41   (mov DWORD PTR [rbp-0x9], 12)
    if (targetMesh > 12) {
        const BYTE expMesh[8] = {0xc7, 0x45, 0xf7, 0x0c, 0x00, 0x00, 0x00, 0x41};
        BYTE repl[4];
        std::memcpy(repl, &targetMesh, 4);
        if (VerifyAndPatchBytes(base, imageSize, 0x34a5b19, expMesh, sizeof(expMesh), 3, repl, 4, "MeshletReqload_cnt")) {
            g_stats.meshletThreads = targetMesh;
            LogMsg("EnginePatches: Scaled KIDSTS[s67:MeshletReqload] from 12 -> %u threads.", targetMesh);
        }
    }

    // 5. Raise KIDSTaskScheduler gameplay/combat/crowd/physics worker cap from hardcoded 75% (0x4b) -> taskSchedulerCpuPercent (default 93%)
    //    TaskSched_75pct_A (0x34a40f6): 6b 4d 80 4b b8 1f 85 eb 51 f7
    //    TaskSched_75pct_B (0x34b63c9): 6b 54 24 70 4b b8 1f 85 eb 51
    //    TaskSched_75pct_C (0x34c5e49): 6b 54 24 70 4b b8 1f 85 eb 51
    uint32_t targetPct = static_cast<uint32_t>(std::clamp(g_cfg.taskSchedulerCpuPercent, 75, 100));
    if (targetPct > 75) {
        const BYTE expA[10] = {0x6b, 0x4d, 0x80, 0x4b, 0xb8, 0x1f, 0x85, 0xeb, 0x51, 0xf7};
        const BYTE expBC[10] = {0x6b, 0x54, 0x24, 0x70, 0x4b, 0xb8, 0x1f, 0x85, 0xeb, 0x51};
        const BYTE pctByte[1] = {static_cast<BYTE>(targetPct)};
        int tsPatched = 0;
        if (VerifyAndPatchBytes(base, imageSize, 0x34a40f6, expA, sizeof(expA), 3, pctByte, 1, "TaskSched_75pct_A")) ++tsPatched;
        if (VerifyAndPatchBytes(base, imageSize, 0x34b63c9, expBC, sizeof(expBC), 4, pctByte, 1, "TaskSched_75pct_B")) ++tsPatched;
        if (VerifyAndPatchBytes(base, imageSize, 0x34c5e49, expBC, sizeof(expBC), 4, pctByte, 1, "TaskSched_75pct_C")) ++tsPatched;
        if (tsPatched > 0) {
            g_stats.taskSchedulerPercent = targetPct;
            uint32_t estThreads = std::max(1u, (logical * targetPct) / 100u);
            LogMsg("EnginePatches: Raised KIDSTaskScheduler gameplay/combat pool from 75%% -> %u%% (~%u threads, %d/3 sites).",
                   targetPct, estThreads, tsPatched);
        }
    }

    LogMsg("EnginePatches: Applied %u multi-core engine patches (%u skipped).",
           g_stats.appliedCount, g_stats.skippedCount);
}

PatchStats GetStats() {
    return g_stats;
}

} // namespace aot3::patches
