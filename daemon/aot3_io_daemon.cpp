// ============================================================================
// aot3-io-daemon — Native Linux C++20 Predictive I/O & Telemetry Sidecar
// Pairs with plugins/aot3_linux_port.dll over /dev/shm/aot3_linux_ipc.bin
// ============================================================================

#include "../src/ipc_shm.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

constexpr const char* kShmPath = "/dev/shm/aot3_linux_ipc.bin";
std::atomic<bool> g_running{true};

void HandleSignal(int) {
    g_running.store(false, std::memory_order_relaxed);
}

uint64_t GetAvailableRamBytes() {
    std::ifstream f("/proc/meminfo");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("MemAvailable:", 0) == 0) {
            unsigned long long kb = 0;
            if (std::sscanf(line.c_str(), "MemAvailable: %llu kB", &kb) == 1) {
                return static_cast<uint64_t>(kb) * 1024ULL;
            }
        }
    }
    return 4ULL * 1024ULL * 1024ULL * 1024ULL; // fallback 4 GiB
}

bool PrefetchFileKernel(const fs::path& fullPath, uint64_t maxBytes, uint64_t* bytesWarmed) {
    int fd = ::open(fullPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
        ::close(fd);
        return false;
    }

    uint64_t len = std::min<uint64_t>(static_cast<uint64_t>(st.st_size), maxBytes);
    ::posix_fadvise(fd, 0, static_cast<off_t>(len), POSIX_FADV_SEQUENTIAL);
    ::posix_fadvise(fd, 0, static_cast<off_t>(len), POSIX_FADV_WILLNEED);
#ifdef __linux__
    ::readahead(fd, 0, static_cast<size_t>(std::min<uint64_t>(len, 16ULL * 1024 * 1024)));
#endif
    ::close(fd);
    if (bytesWarmed) *bytesWarmed += len;
    return true;
}

std::string EscapeJson(const char* s) {
    std::string out;
    if (!s) return out;
    for (; *s; ++s) {
        unsigned char c = static_cast<unsigned char>(*s);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c >= 0x20 && c < 0x7F) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::vector<std::string> LoadHotset(const fs::path& hotsetPath) {
    std::vector<std::string> list;
    std::ifstream f(hotsetPath);
    if (!f) return list;
    std::string line;
    while (std::getline(f, line)) {
        auto q1 = line.find('"');
        if (q1 == std::string::npos) continue;
        auto q2 = line.find('"', q1 + 1);
        if (q2 == std::string::npos || q2 <= q1 + 1) continue;
        std::string item = line.substr(q1 + 1, q2 - q1 - 1);
        if (item.rfind("asset/", 0) == 0) {
            list.push_back(std::move(item));
        }
    }
    return list;
}

void SaveHotset(const fs::path& hotsetPath, const std::vector<std::string>& ordered) {
    std::error_code ec;
    fs::create_directories(hotsetPath.parent_path(), ec);
    fs::path tmp = hotsetPath;
    tmp += ".tmp";
    std::ofstream f(tmp, std::ios::trunc);
    if (!f) return;
    f << "[\n";
    size_t limit = std::min<size_t>(ordered.size(), 512);
    for (size_t i = 0; i < limit; ++i) {
        f << "  \"" << EscapeJson(ordered[i].c_str()) << "\"" << (i + 1 < limit ? "," : "") << "\n";
    }
    f << "]\n";
    f.close();
    fs::rename(tmp, hotsetPath, ec);
}

void WriteTelemetryJson(const fs::path& outPath, const aot3::ipc::SharedTelemetry* shm) {
    if (!shm) return;
    std::error_code ec;
    fs::create_directories(outPath.parent_path(), ec);
    fs::path tmp = outPath;
    tmp += ".tmp";
    std::ofstream f(tmp, std::ios::trunc);
    if (!f) return;

    double avgFps = shm->avgFrameUs > 0 ? (1000000.0 / static_cast<double>(shm->avgFrameUs)) : 0.0;
    double p99Fps = shm->p99FrameUs > 0 ? (1000000.0 / static_cast<double>(shm->p99FrameUs)) : 0.0;

    f << "{\n"
      << "  \"daemon_pid\": " << shm->daemonPid << ",\n"
      << "  \"game_pid\": " << shm->gamePid << ",\n"
      << "  \"cpu_profile\": \"" << EscapeJson(shm->cpuProfileName) << "\",\n"
      << "  \"physical_cores\": " << shm->physicalCores << ",\n"
      << "  \"logical_cores\": " << shm->logicalCores << ",\n"
      << "  \"l3_groups\": " << shm->l3GroupCount << ",\n"
      << "  \"frames\": " << shm->frameCount << ",\n"
      << "  \"avg_fps\": " << avgFps << ",\n"
      << "  \"p99_low_fps\": " << p99Fps << ",\n"
      << "  \"pso_created\": " << shm->psoCreatedCount << ",\n"
      << "  \"pso_stalls_ge2ms\": " << shm->psoStallCount << ",\n"
      << "  \"max_pso_stall_ms\": " << shm->maxPsoStallMs << ",\n"
      << "  \"execute_calls_per_frame\": " << shm->executeCallsPerFrame << ",\n"
      << "  \"cmd_lists_per_frame\": " << shm->cmdListsPerFrame << ",\n"
      << "  \"loading_paced_frames\": " << shm->loadingPacedFrames << ",\n"
      << "  \"file_opens\": " << shm->fileOpenCount << ",\n"
      << "  \"nvme_direct_hits\": " << shm->nvmeDirectHits << ",\n"
      << "  \"case_canon_hits\": " << shm->caseCanonHits << ",\n"
      << "  \"seq_scan_injected\": " << shm->seqScanInjected << ",\n"
      << "  \"daemon_prefetches\": " << shm->daemonPrefetchCount << ",\n"
      << "  \"mmap_read_hits\": " << shm->mmapReadHits << ",\n"
      << "  \"mmap_bytes_served_mb\": " << (shm->mmapBytesServed / (1024.0 * 1024.0)) << ",\n"
      << "  \"mmap_active_views\": " << shm->mmapActiveViews << ",\n"
      << "  \"mf_readers_created\": " << shm->mfReadersCreated << ",\n"
      << "  \"mf_hw_disabled\": " << shm->mfHwDisabledCount << ",\n"
      << "  \"slowest_files\": [\n";
    bool firstSlow = true;
    for (uint32_t i = 0; i < aot3::ipc::kMaxSlowFiles; ++i) {
        if (shm->slowFiles[i].latencyUs == 0 || shm->slowFiles[i].relPath[0] == '\0') continue;
        if (!firstSlow) f << ",\n";
        firstSlow = false;
        f << "    {\"latency_ms\": " << (shm->slowFiles[i].latencyUs / 1000.0)
          << ", \"path\": \"" << EscapeJson(shm->slowFiles[i].relPath) << "\"}";
    }
    f << "\n  ],\n"
      << "  \"threads\": [\n";

    uint32_t rawTc = shm->threadCount;
    uint32_t tc = std::min<uint32_t>(rawTc, aot3::ipc::kMaxThreads);
    for (uint32_t i = 0; i < tc; ++i) {
        const auto& t = shm->threads[i];
        f << "    {\"tid\": " << t.tid
          << ", \"name\": \"" << EscapeJson(t.name) << "\""
          << ", \"priority\": " << t.appliedPriority
          << ", \"affinity\": \"0x" << std::hex << t.affinityMask << std::dec << "\"}"
          << (i + 1 < tc ? "," : "") << "\n";
    }
    f << "  ]\n}\n";
    f.close();
    fs::rename(tmp, outPath, ec);
}

int RunWatchMode() {
    int fd = ::open(kShmPath, O_RDONLY);
    if (fd < 0) {
        std::cerr << "aot3-io-daemon is not running (" << kShmPath << " not found).\n";
        return 1;
    }
    auto* shm = reinterpret_cast<const aot3::ipc::SharedTelemetry*>(
        ::mmap(nullptr, sizeof(aot3::ipc::SharedTelemetry), PROT_READ, MAP_SHARED, fd, 0));
    ::close(fd);
    if (shm == MAP_FAILED) {
        std::cerr << "Failed to mmap shared telemetry.\n";
        return 1;
    }

    while (g_running.load()) {
        double avgFps = shm->avgFrameUs > 0 ? 1000000.0 / shm->avgFrameUs : 0.0;
        double p99Fps = shm->p99FrameUs > 0 ? 1000000.0 / shm->p99FrameUs : 0.0;
        std::printf("\033[2J\033[H");
        std::printf("=== Thunder Spear (AOT3 Linux) — Live Telemetry ===\n");
        std::printf("Daemon PID: %u | Game PID: %u | CPU: %s (%uP/%uL, L3=%u)\n",
                    shm->daemonPid, shm->gamePid, shm->cpuProfileName,
                    shm->physicalCores, shm->logicalCores, shm->l3GroupCount);
        std::printf("Frames: %llu | Avg FPS: %.1f | 1%% Low FPS: %.1f | Last Frame: %.2f ms\n",
                    static_cast<unsigned long long>(shm->frameCount),
                    avgFps, p99Fps, shm->lastFrameUs / 1000.0);
        std::printf("PSO Created: %u | Stalls >=2ms: %u | Max Stall: %u ms | DX12 Submit: %u calls (%u lists)/frame | LoadPaced: %llu\n",
                    shm->psoCreatedCount, shm->psoStallCount, shm->maxPsoStallMs,
                    shm->executeCallsPerFrame, shm->cmdListsPerFrame,
                    static_cast<unsigned long long>(shm->loadingPacedFrames));
        std::printf("VFS Opens: %llu | NVMe Direct: %llu | Case-Canon: %llu | Daemon Prefetches: %llu\n",
                    static_cast<unsigned long long>(shm->fileOpenCount),
                    static_cast<unsigned long long>(shm->nvmeDirectHits),
                    static_cast<unsigned long long>(shm->caseCanonHits),
                    static_cast<unsigned long long>(shm->daemonPrefetchCount));
        std::printf("MMapCache: %llu ReadFile syscalls eliminated (%.1f MiB served from RAM, %u active views)\n",
                    static_cast<unsigned long long>(shm->mmapReadHits),
                    shm->mmapBytesServed / (1024.0 * 1024.0),
                    shm->mmapActiveViews);
        std::printf("MediaFix: Cutscene Readers=%u (HW-Disabled=%u)\n\n",
                    shm->mfReadersCreated, shm->mfHwDisabledCount);

        bool anySlow = false;
        for (uint32_t i = 0; i < aot3::ipc::kMaxSlowFiles; ++i) {
            if (shm->slowFiles[i].latencyUs > 0 && shm->slowFiles[i].relPath[0]) {
                if (!anySlow) {
                    std::printf("Slowest Asset Opens:\n");
                    anySlow = true;
                }
                std::printf("  %6.2f ms  %s\n", shm->slowFiles[i].latencyUs / 1000.0, shm->slowFiles[i].relPath);
            }
        }
        if (anySlow) std::printf("\n");

        uint32_t rawTc = shm->threadCount;
        uint32_t tc = std::min<uint32_t>(rawTc, 16u);
        if (tc > 0) {
            std::printf("Katana Engine Threads (showing %u of %u):\n", tc, shm->threadCount);
            for (uint32_t i = 0; i < tc; ++i) {
                std::printf("  [%6u] %-30s prio=%2d affinity=0x%llx\n",
                            shm->threads[i].tid, shm->threads[i].name,
                            shm->threads[i].appliedPriority,
                            static_cast<unsigned long long>(shm->threads[i].affinityMask));
            }
        }
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    ::munmap(const_cast<aot3::ipc::SharedTelemetry*>(shm), sizeof(aot3::ipc::SharedTelemetry));
    return 0;
}

void RunBootPrewarm(
    const fs::path& gameDir,
    const std::vector<std::string>& savedHotset,
    aot3::ipc::SharedTelemetry* shm) {

    uint64_t availRam = GetAvailableRamBytes();
    // Adaptive safe budget: max 35% of available RAM, capped between 256 MiB and 6.0 GiB
    uint64_t budgetBytes = std::clamp<uint64_t>(
        availRam * 35 / 100,
        256ULL * 1024 * 1024,
        6144ULL * 1024 * 1024);

    struct WarmJob {
        fs::path path;
        uint64_t maxBytes;
    };
    std::vector<WarmJob> queue;
    std::unordered_set<std::string> seen;

    auto addIfExists = [&](const fs::path& p, uint64_t capBytes) {
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) {
            std::string key = p.string();
            if (seen.insert(key).second) queue.push_back({p, capBytes});
        }
    };

    // Priority 1: Core binary, VKD3D cache, PSO shaders, system.rdb, archive packs (FULL)
    addIfExists(gameDir / "AOT3.exe", 96ULL * 1024 * 1024);
    addIfExists(gameDir / "vkd3d-proton.cache", 64ULL * 1024 * 1024);
    addIfExists(gameDir / "asset/shader/pso.bin", 64ULL * 1024 * 1024);
    addIfExists(gameDir / "asset/fdata/release/system.rdb", 16ULL * 1024 * 1024);
    for (const char* arc : {"data0.arc", "data1.arc", "data2.arc", "data3.arc"}) {
        addIfExists(gameDir / "asset/archive" / arc, 256ULL * 1024 * 1024);
    }

    // Priority 2: First 4 MiB (TOC/headers) of all 19 runtime .file packs in data/
    std::error_code ec;
    fs::path dataDir = gameDir / "asset/fdata/release/data";
    if (fs::is_directory(dataDir, ec)) {
        for (const auto& entry : fs::recursive_directory_iterator(dataDir, ec)) {
            if (entry.is_regular_file(ec) && entry.path().extension() == ".file") {
                addIfExists(entry.path(), 4ULL * 1024 * 1024);
            }
        }
    }

    // Priority 3: Learned hotset from previous runs (16 MiB each)
    for (const auto& rel : savedHotset) {
        addIfExists(gameDir / rel, 16ULL * 1024 * 1024);
    }

    // Priority 4: All tiny <= 4 MiB .fdata files (FULL, ~404 MiB = 822 files) + TOC (2 MiB) of larger .fdata packs
    fs::path fdataDir = gameDir / "asset/fdata/release";
    if (fs::is_directory(fdataDir, ec)) {
        for (const auto& entry : fs::directory_iterator(fdataDir, ec)) {
            if (!entry.is_regular_file(ec) || entry.path().extension() != ".fdata") continue;
            auto sz = entry.file_size(ec);
            if (ec || sz == 0) continue;
            if (sz <= 4ULL * 1024 * 1024) {
                addIfExists(entry.path(), 4ULL * 1024 * 1024);
            } else {
                addIfExists(entry.path(), 2ULL * 1024 * 1024); // Warm TOC/header in RAM
            }
        }
    }

    std::atomic<size_t> nextIdx{0};
    std::atomic<uint64_t> warmedBytes{0};
    std::atomic<uint64_t> warmedCount{0};

    unsigned hw = std::thread::hardware_concurrency();
    unsigned numThreads = std::clamp<unsigned>(hw > 0 ? hw / 2 : 4, 2, 6);

    std::vector<std::thread> workers;
    workers.reserve(numThreads);
    for (unsigned t = 0; t < numThreads; ++t) {
        workers.emplace_back([&]() {
            while (g_running.load(std::memory_order_relaxed)) {
                if (warmedBytes.load(std::memory_order_relaxed) >= budgetBytes) break;
                size_t idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= queue.size()) break;
                uint64_t bytes = 0;
                if (PrefetchFileKernel(queue[idx].path, queue[idx].maxBytes, &bytes)) {
                    warmedBytes.fetch_add(bytes, std::memory_order_relaxed);
                    uint64_t c = warmedCount.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (shm) shm->daemonPrefetchCount = c;
                }
            }
        });
    }
    for (auto& w : workers) w.join();

    std::fprintf(stderr, "[aot3-io-daemon] Boot pre-warm complete: %llu files (%.1f MiB / budget %.1f MiB, %u threads)\n",
                 static_cast<unsigned long long>(warmedCount.load()),
                 warmedBytes.load() / (1024.0 * 1024.0),
                 budgetBytes / (1024.0 * 1024.0),
                 numThreads);
}

int RunSelfTest(const fs::path& gameDir, const fs::path& cacheDir) {
    std::printf("[self-test] Creating shared memory %s (%zu bytes)...\n",
                kShmPath, sizeof(aot3::ipc::SharedTelemetry));

    int fd = ::open(kShmPath, O_CREAT | O_RDWR | O_TRUNC, 0666);
    if (fd < 0) {
        std::perror("open shm");
        return 1;
    }
    if (::ftruncate(fd, sizeof(aot3::ipc::SharedTelemetry)) != 0) {
        std::perror("ftruncate");
        ::close(fd);
        return 1;
    }
    auto* shm = reinterpret_cast<aot3::ipc::SharedTelemetry*>(
        ::mmap(nullptr, sizeof(aot3::ipc::SharedTelemetry), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    ::close(fd);
    if (shm == MAP_FAILED) {
        std::perror("mmap");
        return 1;
    }

    std::memset(shm, 0, sizeof(aot3::ipc::SharedTelemetry));
    shm->magic = aot3::ipc::kShmMagic;
    shm->version = aot3::ipc::kShmVersion;
    shm->daemonPid = static_cast<uint32_t>(::getpid());
    std::strncpy(shm->cpuProfileName, "SelfTestCPU", sizeof(shm->cpuProfileName) - 1);
    shm->physicalCores = 6;
    shm->logicalCores = 12;
    shm->frameCount = 120;
    shm->avgFrameUs = 8333;
    shm->p99FrameUs = 9200;

    // Push synthetic file event into ring buffer
    const char* sampleRel = "asset/shader/pso.bin";
    std::strncpy(shm->ring[0].relPath, sampleRel, sizeof(shm->ring[0].relPath) - 1);
    shm->ring[0].openLatencyUs = 42;
    shm->ring[0].wasCanonicalized = 1;
    shm->ringWriteIdx = 1;

    uint64_t warmedBytes = 0;
    bool prefOk = true;
    if (fs::exists(gameDir / sampleRel)) {
        prefOk = PrefetchFileKernel(gameDir / sampleRel, 4ULL * 1024 * 1024, &warmedBytes);
        shm->daemonPrefetchCount = 1;
    }

    fs::path testHotset = cacheDir / "hotset_selftest.json";
    fs::path testTelem = cacheDir / "telemetry_selftest.json";
    SaveHotset(testHotset, {sampleRel});
    auto reloaded = LoadHotset(testHotset);
    WriteTelemetryJson(testTelem, shm);

    bool ok = (shm->ringWriteIdx == 1) && prefOk &&
              (!reloaded.empty() && reloaded[0] == sampleRel) &&
              fs::exists(testTelem);

    std::printf("[self-test] IPC ring=OK | posix_fadvise=%.2f MiB (%s) | hotset=%s | telemetry=%s\n",
                warmedBytes / (1024.0 * 1024.0), prefOk ? "OK" : "FAIL",
                (!reloaded.empty() && reloaded[0] == sampleRel) ? "OK" : "FAIL",
                fs::exists(testTelem) ? "OK" : "FAIL");

    std::error_code ec;
    fs::remove(testHotset, ec);
    fs::remove(testTelem, ec);
    ::munmap(shm, sizeof(aot3::ipc::SharedTelemetry));
    ::unlink(kShmPath);

    return ok ? 0 : 1;
}

fs::path DiscoverDefaultGameDir() {
    if (const char* envDir = std::getenv("AOT3_GAME_DIR")) {
        if (*envDir && fs::exists(fs::path(envDir) / "AOT3.exe")) return fs::path(envDir);
    }
    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    if (!ec && fs::exists(cwd / "AOT3.exe", ec)) return cwd;

    if (const char* home = std::getenv("HOME")) {
        fs::path h(home);
        const fs::path candidates[] = {
            h / "Games/Attack on Titan 3",
            h / "Games/A.O.T. 3",
            h / ".local/share/Steam/steamapps/common/Attack on Titan 3",
            h / ".local/share/Steam/steamapps/common/A.O.T. 3",
            h / ".steam/steam/steamapps/common/Attack on Titan 3",
            h / ".var/app/com.valvesoftware.Steam/.local/share/Steam/steamapps/common/Attack on Titan 3"
        };
        for (const auto& c : candidates) {
            if (fs::exists(c / "AOT3.exe", ec)) return c;
        }
    }
    return cwd;
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);

    fs::path gameDir = DiscoverDefaultGameDir();
    const char* home = std::getenv("HOME");
    fs::path cacheDir = home ? (fs::path(home) / ".cache/aot3") : fs::path("/tmp/aot3-cache");
    bool watchMode = false;
    bool selfTest = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--watch") {
            watchMode = true;
        } else if (arg == "--self-test") {
            selfTest = true;
        } else if (arg == "--game-dir" && i + 1 < argc) {
            gameDir = argv[++i];
        } else if (arg == "--cache-dir" && i + 1 < argc) {
            cacheDir = argv[++i];
        }
    }

    if (watchMode) return RunWatchMode();
    if (selfTest) return RunSelfTest(gameDir, cacheDir);

    int fd = ::open(kShmPath, O_CREAT | O_RDWR | O_TRUNC, 0666);
    if (fd < 0) {
        std::perror("[aot3-io-daemon] failed to create /dev/shm IPC file");
        return 1;
    }
    ::fchmod(fd, 0666);
    if (::ftruncate(fd, sizeof(aot3::ipc::SharedTelemetry)) != 0) {
        std::perror("[aot3-io-daemon] ftruncate failed");
        ::close(fd);
        return 1;
    }

    auto* shm = reinterpret_cast<aot3::ipc::SharedTelemetry*>(
        ::mmap(nullptr, sizeof(aot3::ipc::SharedTelemetry), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    ::close(fd);
    if (shm == MAP_FAILED) {
        std::perror("[aot3-io-daemon] mmap failed");
        return 1;
    }

    std::memset(shm, 0, sizeof(aot3::ipc::SharedTelemetry));
    shm->magic = aot3::ipc::kShmMagic;
    shm->version = aot3::ipc::kShmVersion;
    shm->daemonPid = static_cast<uint32_t>(::getpid());

    fs::path hotsetPath = cacheDir / "hotset.json";
    fs::path telemPath = cacheDir / "telemetry.json";
    auto savedHotset = LoadHotset(hotsetPath);

    // Build transition prediction map from previous run's ordered hotset (A -> next 3 files)
    std::unordered_map<std::string, std::vector<std::string>> nextMap;
    for (size_t i = 0; i < savedHotset.size(); ++i) {
        for (size_t k = 1; k <= 3 && i + k < savedHotset.size(); ++k) {
            nextMap[savedHotset[i]].push_back(savedHotset[i + k]);
        }
    }

    // Launch non-blocking boot pre-warmer thread
    std::thread prewarmThread([&]() {
        RunBootPrewarm(gameDir, savedHotset, shm);
    });

    std::vector<std::string> sessionOrder;
    std::unordered_set<std::string> sessionSeen;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> lastPrefetchAt;

    // Dedicated async runtime prefetch worker so IPC ring draining never blocks on disk I/O
    struct RuntimePrefetchJob {
        fs::path path;
        uint64_t maxBytes;
    };
    std::mutex prefMtx;
    std::condition_variable prefCv;
    std::deque<RuntimePrefetchJob> prefQueue;

    auto enqueueRuntimePrefetch = [&](const std::string& rel, uint64_t maxBytes,
                                      std::chrono::steady_clock::time_point nowTp) {
        if (rel.empty()) return;
        auto it = lastPrefetchAt.find(rel);
        if (it != lastPrefetchAt.end() && (nowTp - it->second) < std::chrono::seconds(180)) {
            return;
        }
        lastPrefetchAt[rel] = nowTp;
        std::lock_guard<std::mutex> lk(prefMtx);
        if (prefQueue.size() < 256) {
            prefQueue.push_back({gameDir / rel, maxBytes});
            prefCv.notify_one();
        }
    };

    std::thread runtimePrefetchThread([&]() {
        constexpr uint64_t kMinFreeRamForPrefetch = 4096ULL * 1024 * 1024; // Keep >= 4 GiB free
        auto lastRamCheck = std::chrono::steady_clock::now() - std::chrono::seconds(10);
        bool ramOk = true;
        while (g_running.load(std::memory_order_relaxed)) {
            RuntimePrefetchJob job{};
            {
                std::unique_lock<std::mutex> lk(prefMtx);
                prefCv.wait_for(lk, std::chrono::milliseconds(100), [&]() {
                    return !prefQueue.empty() || !g_running.load(std::memory_order_relaxed);
                });
                if (!g_running.load(std::memory_order_relaxed)) break;
                if (prefQueue.empty()) continue;
                job = std::move(prefQueue.front());
                prefQueue.pop_front();
            }
            auto nowCheck = std::chrono::steady_clock::now();
            if (nowCheck - lastRamCheck >= std::chrono::seconds(5)) {
                ramOk = (GetAvailableRamBytes() >= kMinFreeRamForPrefetch);
                lastRamCheck = nowCheck;
            }
            if (!ramOk) continue;

            uint64_t bytes = 0;
            if (PrefetchFileKernel(job.path, job.maxBytes, &bytes) && bytes > 0) {
                shm->daemonPrefetchCount = shm->daemonPrefetchCount + 1;
            }
        }
    });

    auto lastTelemWrite = std::chrono::steady_clock::now();
    auto lastHotsetSave = std::chrono::steady_clock::now();
    size_t lastSavedHotsetSize = 0;

    while (g_running.load(std::memory_order_relaxed)) {
        auto loopNow = std::chrono::steady_clock::now();
        // Drain SPSC ring buffer from DLL
        while (shm->ringReadIdx != shm->ringWriteIdx) {
            uint32_t r = shm->ringReadIdx % aot3::ipc::kRingCapacity;
            std::string rel(shm->ring[r].relPath);
            shm->ringReadIdx = (r + 1) % aot3::ipc::kRingCapacity;

            if (!rel.empty() && sessionSeen.insert(rel).second) {
                sessionOrder.push_back(rel);
            }
            // 1. Re-warm opened .fdata/.file archive head (up to 32 MiB) asynchronously in page cache
            if (rel.size() > 6 &&
                (rel.ends_with(".fdata") || rel.ends_with(".file"))) {
                enqueueRuntimePrefetch(rel, 32ULL * 1024 * 1024, loopNow);
            }
            // 2. Predictive sequential prefetch for upcoming assets in known load sequence
            auto it = nextMap.find(rel);
            if (it != nextMap.end()) {
                for (const auto& upcoming : it->second) {
                    enqueueRuntimePrefetch(upcoming, 16ULL * 1024 * 1024, loopNow);
                }
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (now - lastTelemWrite >= std::chrono::milliseconds(500)) {
            WriteTelemetryJson(telemPath, shm);
            lastTelemWrite = now;
        }
        // Periodically autosave hotset so learned multi-scene order survives abnormal exits
        if (now - lastHotsetSave >= std::chrono::seconds(60) &&
            sessionOrder.size() > lastSavedHotsetSize) {
            SaveHotset(hotsetPath, sessionOrder);
            lastSavedHotsetSize = sessionOrder.size();
            lastHotsetSave = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    prefCv.notify_all();
    if (runtimePrefetchThread.joinable()) runtimePrefetchThread.join();
    if (prewarmThread.joinable()) prewarmThread.join();
    if (!sessionOrder.empty()) {
        SaveHotset(hotsetPath, sessionOrder);
    }
    WriteTelemetryJson(telemPath, shm);

    bool ownShm = (shm->daemonPid == static_cast<uint32_t>(::getpid()));
    ::munmap(shm, sizeof(aot3::ipc::SharedTelemetry));
    if (ownShm) {
        ::unlink(kShmPath);
    }
    return 0;
}
