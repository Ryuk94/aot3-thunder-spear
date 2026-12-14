#pragma once
#include <cstdint>

namespace aot3::ipc {

// Shared binary layout between Windows DLL (Z:\dev\shm\aot3_linux_ipc.bin)
// and native Linux daemon (/dev/shm/aot3_linux_ipc.bin).
static constexpr uint32_t kShmMagic = 0x31435049; // "IPC1"
static constexpr uint32_t kShmVersion = 4;
static constexpr uint32_t kRingCapacity = 512;
static constexpr uint32_t kMaxThreads = 128;
static constexpr uint32_t kMaxSlowFiles = 8;

struct alignas(8) FileEvent {
    uint64_t timestampUs;
    uint32_t openLatencyUs;
    uint8_t wasCanonicalized;
    uint8_t reserved[3];
    char relPath[112];
};

struct alignas(8) SlowFileRecord {
    uint32_t latencyUs;
    uint32_t reserved;
    char relPath[112];
};

struct alignas(8) ThreadRecord {
    uint32_t tid;
    int32_t appliedPriority;
    uint64_t affinityMask;
    char name[48];
};

struct alignas(64) SharedTelemetry {
    uint32_t magic;
    uint32_t version;
    uint32_t gamePid;
    uint32_t daemonPid;

    // CPU topology summary
    uint32_t physicalCores;
    uint32_t logicalCores;
    uint32_t l3GroupCount;
    uint32_t cpuProfileId;
    uint64_t primaryMask;
    uint64_t backgroundMask;
    char cpuProfileName[32];

    // Live frame & PSO metrics
    volatile uint64_t frameCount;
    volatile uint32_t lastFrameUs;
    volatile uint32_t avgFrameUs;
    volatile uint32_t p99FrameUs;
    volatile uint32_t psoCreatedCount;
    volatile uint32_t psoStallCount;
    volatile uint32_t psoTotalStallMs;
    volatile uint32_t maxPsoStallMs;
    volatile uint32_t executeCallsPerFrame;
    volatile uint32_t cmdListsPerFrame;
    volatile uint64_t loadingPacedFrames;

    // VFS & Media metrics
    volatile uint64_t fileOpenCount;
    volatile uint64_t caseCanonHits;
    volatile uint64_t nvmeDirectHits;
    volatile uint64_t seqScanInjected;
    volatile uint64_t daemonPrefetchCount;
    volatile uint64_t mmapReadHits;
    volatile uint64_t mmapBytesServed;
    volatile uint32_t mmapActiveViews;
    volatile uint32_t mfReadersCreated;
    volatile uint32_t mfHwDisabledCount;

    // Slowest observed file opens (for live load-time profiling)
    SlowFileRecord slowFiles[kMaxSlowFiles];

    // Discovered Katana Engine threads (up to 128)
    volatile uint32_t threadCount;
    uint32_t reserved0;
    ThreadRecord threads[kMaxThreads];

    // SPSC Ring Buffer (producer = DLL, consumer = Linux daemon)
    alignas(64) volatile uint32_t ringWriteIdx;
    alignas(64) volatile uint32_t ringReadIdx;
    FileEvent ring[kRingCapacity];
};

#ifdef _WIN32
bool InitIpc();
void ShutdownIpc();
SharedTelemetry* GetShm();
void PushFileEvent(const char* relPath, uint32_t openLatencyUs, bool wasCanonicalized);
void RecordThread(uint32_t tid, const char* name, int32_t priority, uint64_t affinityMask);
#endif

} // namespace aot3::ipc
