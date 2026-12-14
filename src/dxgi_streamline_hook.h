#pragma once
#include <cstdint>

namespace aot3::dxgi {

struct RenderStats {
    bool factoryHooked = false;
    bool deviceHooked = false;
    bool swapChainHooked = false;
    bool tearingSupported = false;
    uint64_t frameCount = 0;
    uint32_t avgFrameUs = 0;
    uint32_t p99FrameUs = 0;
    uint32_t psoCreated = 0;
    uint32_t psoStalls = 0;
    uint32_t maxPsoStallMs = 0;
    uint32_t executeCallsLastFrame = 0;
    uint32_t cmdListsLastFrame = 0;
    uint64_t loadingPacedFrames = 0;
    uint32_t trackedQueues = 0;
    uint64_t totalExecCalls = 0;
    uint64_t totalSignalCalls = 0;
    uint64_t elidedEmptySignals = 0;
    uint64_t totalWaitCalls = 0;
    uint64_t totalSparseCalls = 0;
    uint64_t queuePaceWaits = 0;
    uint64_t queuePaceTimeouts = 0;
};

void InitDxgiStreamlineHooks();
RenderStats GetStats();

} // namespace aot3::dxgi
