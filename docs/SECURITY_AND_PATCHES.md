# Thunder Spear — Security, Transparency & Binary Patch Audit

Because native DLL/ASI game mods run inside the game's process space, Linux gamers rightly expect **complete transparency**. This document details every file touched by **Thunder Spear**, every Win32/COM hook installed, every single byte patched in `AOT3.exe` memory, and how to independently compile and audit the binary from source.

---

## 1. Core Trust & Privacy Guarantees

1. **100% Source-Built, Zero External Dependencies**:
   - The entire project is pure C++17 (`src/`) and C++20 (`daemon/`) using only standard Linux POSIX headers and standard MinGW-w64 Windows SDK headers.
   - No third-party binary `.lib`/`.dll` blobs, no obfuscated code, and no external submodules are downloaded during compilation.
2. **100% Offline — Zero Network Imports**:
   - `aot3_linux_port.dll` and `aot3-io-daemon` contain **zero** networking, telemetry, analytics, or socket code.
   - Our GitHub Actions workflow (`.github/workflows/build.yml`) automatically runs `x86_64-w64-mingw32-objdump -p` on every commit and release to fail the build if `ws2_32.dll`, `wsock32.dll`, `wininet.dll`, `winhttp.dll`, or `urlmon.dll` ever appear in the PE import table.
   - Only `KERNEL32.dll`, `WINMM.dll`, and the standard C runtime (`msvcrt.dll` / `api-ms-win-crt-*.dll`) are linked.
3. **Zero Disk Modification of `AOT3.exe`**:
   - `AOT3.exe` and the game's `.fdata` / `.rdb` archives on disk are **never modified**.
   - All engine thread-pool patches are applied strictly **in RAM** at startup after verifying an 8-to-10-byte `siteguard` instruction signature (`src/engine_patches.cpp`). If Koei Tecmo pushes a game patch that shifts RVAs, mismatched sites are skipped cleanly and logged rather than corrupting memory.
   - Uninstalling (`./scripts/uninstall.sh`) or setting `AOT3_PORT_DISABLE=1` immediately restores 100% stock behavior.

---

## 2. In-Memory `AOT3.exe` Binary Patches (`src/engine_patches.cpp`)

All 8 patch sites can be toggled as a group via `[EnginePatches] EnableMultiCoreLoadUnlock=0` in `aot3_linux_port.ini`.

| Patch Name | RVA (`AOT3.exe+`) | Expected Original Bytes (`siteguard`) | Write Offset | Replacement | Original Instruction → Patched Meaning |
| :--- | :--- | :--- | :---: | :--- | :--- |
| `ResourceLoad_sub2_a` | `0x0845030` | `83 c0 fe 83 f8 01 72 14` | `+2` (1B) | `00` | `add eax, -2` → `add eax, 0` (removes `-2` thread penalty on `KIDSTS[s1:ResourceLoad]`) |
| `ResourceLoad_sub2_b` | `0x0845047` | `83 c0 fe eb 05 b8 01 00` | `+2` (1B) | `00` | `add eax, -2` → `add eax, 0` (secondary branch of `KIDSTS[s1:ResourceLoad]`) |
| `PsoLoad_count` | `0x34a5aa3` | `c7 45 f7 06 00 00 00 48` | `+3` (4B) | `clamp(logical, 6, 16)` | `mov dword ptr [rbp-9], 6` → scales `KIDSTS[s2:PsoLoad]` up to 16 threads |
| `ProceduralInit_cnt` | `0x34a5ade` | `c7 45 f7 02 00 00 00 48` | `+3` (4B) | `clamp(logical/2, 4, 12)` | `mov dword ptr [rbp-9], 2` → scales `KIDSTS[s3:ProceduralInit]` from 2 up to 12 threads |
| `MeshletReqload_cnt` | `0x34a5b19` | `c7 45 f7 0c 00 00 00 41` | `+3` (4B) | `clamp(logical, 12, 16)` | `mov dword ptr [rbp-9], 12` → scales `KIDSTS[s67:MeshletReqload]` on 16T+ CPUs |
| `TaskSched_75pct_A` | `0x34a40f6` | `6b 4d 80 4b b8 1f 85 eb 51 f7` | `+3` (1B) | `0x5d` (`93`) | `imul ecx, [rbp-0x80], 75` → raises `KIDSTaskScheduler` pool cap from `75%` to `93%` |
| `TaskSched_75pct_B` | `0x34b63c9` | `6b 54 24 70 4b b8 1f 85 eb 51` | `+4` (1B) | `0x5d` (`93`) | `imul edx, [rsp+0x70], 75` → raises `KIDSTaskScheduler` pool cap from `75%` to `93%` |
| `TaskSched_75pct_C` | `0x34c5e49` | `6b 54 24 70 4b b8 1f 85 eb 51` | `+4` (1B) | `0x5d` (`93`) | `imul edx, [rsp+0x70], 75` → raises `KIDSTaskScheduler` pool cap from `75%` to `93%` |

---

## 3. IAT & COM Vtable Hooks Inventory

Unlike intrusive inline detours (such as MinHook trampolines that overwrite `ntdll` / `d3d12` code pages), `aot3_linux_port.dll` uses **Import Address Table (IAT) pointer swaps** on `AOT3.exe` and `sl.interposer.dll`, plus clean COM vtable slots on created D3D12/DXGI/MediaFoundation interfaces:

| Subsystem | Source File | Hooked Functions / Vtable Methods | Purpose | INI Toggle |
| :--- | :--- | :--- | :--- | :--- |
| **Zero-Syscall Archive MMap Cache** | `src/vfs_mmap_cache.cpp` | `CreateFileW/A`, `ReadFile`, `ReadFileEx`, `SetFilePointerEx`, `GetFileSizeEx`, `GetOverlappedResult`, `CloseHandle` | Maps read-only `.fdata`/`.file`/`.arc`/`.rdb`/`.bin` archives into `48 GiB` userspace VA (`MapViewOfFile`) so 3.5M+ reads become `memcpy` without Wine server round-trips. | `[VFS] EnableMmapReadCache` |
| **VFS Fast-Path & Case Resolver** | `src/vfs_fastpath.cpp` | `CreateFileW/A`, `GetFileAttributesW`, `GetFileAttributesExW`, `FindFirstFileW`, `FindFirstFileExW` | O(1) FNV-1a exact-case filename lookup (avoids Wine O(N) case-insensitive directory scans), optional NVMe symlink bypass, and `FILE_FLAG_SEQUENTIAL_SCAN` injection on non-overlapped reads. | `[VFS] EnableVfsFastPath` |
| **Topology-Aware Thread Scheduler** | `src/thread_scheduler.cpp` | `CreateThread`, `SetThreadDescription`, `SetThreadPriority`, `SetThreadAffinityMask`, `SetThreadIdealProcessor` | Classifies Katana Engine's ~257 named threads into 4 tiers across AMD X3D Dual-CCD, Intel P+E Hybrid, Uniform SMT, or Steam Deck 4C/8T topologies. | `[CPU] EnableThreadScheduler` |
| **DXGI / D3D12 / Copy-Queue Pacer** | `src/dxgi_streamline_hook.cpp` | `CreateDXGIFactory1/2`, `D3D12CreateDevice`, `IDXGIFactory2::CreateSwapChainForHwnd`, `IDXGISwapChain::Present/Present1`, `ID3D12Device::CreateCommandQueue` + PSO creators, `ID3D12CommandQueue::ExecuteCommandLists` / `Signal` / `Wait` / `UpdateTileMappings` | Elides Koei Tecmo's `416,000/sec` empty Copy-Queue `Signal()` spin-wait storm (`92.5%` bypassed on CPU), bounds `vkd3d-proton`'s queue submission array inside L1 cache, forces `ALLOW_TEARING`, and runs the `120 FPS` (`240 FPS` loading) hybrid QPC frame pacer. | `[DXGI] EnableDxgiHook`, `EnableQueueBackpressure` |
| **CPU→D3D11 Video Bridge** | `src/media_fix.cpp` | `MFCreateSourceReaderFromByteStream`, `LoadLibraryW/ExW` (catches lazy `mfreadwrite.dll` load), wrapped `IMFSourceReader::ReadSample` | Forces software VP9/WebM decode (`MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS=0`) while uploading decoded `NV12`/`I420`/`YUY2`/`BGRA` frames onto `AOT3.exe`'s D3D11 device wrapped in `IMFDXGIBuffer` (fixes black main menu & cutscenes under Proton). | `[Media] FixCutsceneBlackScreen` |

---

## 4. Local IPC & Files Written

- `<GameDir>/aot3_linux_port.log`: Human-readable startup and hook diagnostic log (reset on each game launch).
- `<GameDir>/aot3_linux_port.status.json`: Live JSON snapshot of FPS, 1% lows, queue signals elided, `MMapCache` bytes served, and video frames bridged (disable via `WriteStatusJson=0`).
- `/dev/shm/aot3_linux_ipc.bin` (`Z:\dev\shm\aot3_linux_ipc.bin` inside Wine): Optional local shared-memory ring buffer connecting `aot3_linux_port.dll` to the native Linux `aot3-io-daemon` prefetcher (`posix_fadvise(POSIX_FADV_WILLNEED)`). Automatically unlinked when `aot3-io-daemon` exits.
- `~/.cache/aot3/hotset.json`: Ordered list of relative `.fdata` asset filenames learned across sessions so `aot3-io-daemon` pre-warms the Linux page cache before `WinMain` even starts.

---

## 5. Independent Verification Commands

Anyone can compile from source and verify the PE import/export headers in under 5 seconds on Linux:

```bash
# 1. Compile from clean source
make clean && make release

# 2. Verify SHA-256 checksums
cat dist/SHA256SUMS.txt

# 3. Inspect every imported DLL (confirm zero network libraries)
x86_64-w64-mingw32-objdump -p build/aot3_linux_port.dll | grep -i "DLL Name:"
# Output:
#   DLL Name: KERNEL32.dll
#   DLL Name: api-ms-win-crt-*.dll (or msvcrt.dll)
#   DLL Name: WINMM.dll
```
