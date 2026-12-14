#pragma once
#include <cstdint>

namespace aot3::threads {

void InitThreadScheduler();
void PinMainThreadNow();
uint32_t GetManagedThreadCount();

} // namespace aot3::threads
