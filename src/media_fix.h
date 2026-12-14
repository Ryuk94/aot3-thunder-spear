#pragma once
#include <cstdint>

namespace aot3::media {

struct MediaStats {
    bool mfHooked = false;
    uint32_t readersCreated = 0;
    uint32_t hwDisabledCount = 0;
    uint32_t fallbackCount = 0;
    uint64_t bridgedFrames = 0;
    uint32_t bridgeErrors = 0;
};

void InitMediaFix();
MediaStats GetStats();

} // namespace aot3::media
