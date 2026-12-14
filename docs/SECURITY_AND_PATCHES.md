# Thunder Spear: Security & Binary Patch Audit

> [!NOTE]
> Thunder Spear was vibe-coded with an AI coding agent during live debugging sessions. Because native DLL mods run inside the game process, this page lists every file written, every API hook, and every byte patched in memory so you can audit the behavior directly against the source files in `src/` and `daemon/`.

---

## 1. Basic Guarantees

1. **Built from plain C++ source with zero external dependencies**
   - Everything in `src/` (C++17) and `daemon/` (C++20) compiles against standard Linux POSIX headers and standard MinGW-w64 Windows SDK headers.
   - No third-party `.lib` or `.dll` blobs are bundled or fetched at build time.
2. **100% offline (zero network imports)**
   - Neither `aot3_linux_port.dll` nor `aot3-io-daemon` contains any socket, HTTP, or telemetry code.
   - `.github/workflows/build.yml` runs `x86_64-w64-mingw32-objdump -p` on every push and fails the build if `ws2_32.dll`, `wsock32.dll`, `wininet.dll`, `winhttp.dll`, or `urlmon.dll` ever show up in the PE import table.
   - Only `KERNEL32.dll`, `WINMM.dll`, and the standard C runtime (`msvcrt.dll` or `api-ms-win-crt-*.dll`) are linked.
3. **Game files on disk are never modified**
   - `AOT3.exe` and `.fdata` / `.rdb` archives are never patched on disk.
   - The 8 thread-pool patches in `src/engine_patches.cpp` happen strictly in RAM at startup after checking an 8-to-10-byte original instruction signature (`siteguard`). If a future game update changes `AOT3.exe`, mismatched addresses are skipped and logged instead of writing to the wrong address.
   - Running `./scripts/uninstall.sh` or exporting `AOT3_PORT_DISABLE=1` restores stock behavior immediately.

---

## 2. In-Memory `AOT3.exe` Patches (`src/engine_patches.cpp`)

All 8 sites can be disabled together by setting `[EnginePatches] EnableMultiCoreLoadUnlock=0` in `aot3_linux_port.ini`.

| Patch Name | RVA (`AOT3.exe+`) | Expected Original Bytes | Offset | Replacement | What Changes |
| :--- | :--- | :--- | :---: | :--- | :--- |
| `ResourceLoad_sub2_a` | `0x0845030` | `83 c0 fe 83 f8 01 72 14` | `+2` (1B) | `00` | `add eax, -2` -> `add eax, 0` (removes `-2` thread cap on `KIDSTS[s1:ResourceLoad]`) |
| `ResourceLoad_sub2_b` | `0x0845047` | `83 c0 fe eb 05 b8 01 00` | `+2` (1B) | `00` | `add eax, -2` -> `add eax, 0` (second branch of `KIDSTS[s1:ResourceLoad]`) |
| `PsoLoad_count` | `0x34a5aa3` | `c7 45 f7 06 00 00 00 48` | `+3` (4B) | `clamp(logical, 6, 16)` | `mov dword ptr [rbp-9], 6` -> scales `KIDSTS[s2:PsoLoad]` up to 16 threads |
| `ProceduralInit_cnt` | `0x34a5ade` | `c7 45 f7 02 00 00 00 48` | `+3` (4B) | `clamp(logical/2, 4, 12)` | `mov dword ptr [rbp-9], 2` -> scales `KIDSTS[s3:ProceduralInit]` from 2 up to 12 threads |
| `MeshletReqload_cnt` | `0x34a5b19` | `c7 45 f7 0c 00 00 00 41` | `+3` (4B) | `clamp(logical, 12, 16)` | `mov dword ptr [rbp-9], 12` -> scales `KIDSTS[s67:MeshletReqload]` on 16T+ CPUs |
| `TaskSched_75pct_A` | `0x34a40f6` | `6b 4d 80 4b b8 1f 85 eb 51 f7` | `+3` (1B) | `0x5d` (`93`) | `imul ecx, [rbp-0x80], 75` -> raises `KIDSTaskScheduler` cap from 75% to 93% |
| `TaskSched_75pct_B` | `0x34b63c9` | `6b 54 24 70 4b b8 1f 85 eb 51` | `+4` (1B) | `0x5d` (`93`) | `imul edx, [rsp+0x70], 75` -> raises `KIDSTaskScheduler` cap from 75% to 93% |
| `TaskSched_75pct_C` | `0x34c5e49` | `6b 54 24 70 4b b8 1f 85 eb 51` | `+4` (1B) | `0x5d` (`93`) | `imul edx, [rsp+0x70], 75` -> raises `KIDSTaskScheduler` cap from 75% to 93% |

---

## 3. IAT & COM Vtable Hooks

Instead of inline code detours that overwrite `ntdll` or `d3d12` instructions, `aot3_linux_port.dll` swaps Import Address Table (IAT) pointers on `AOT3.exe` / `sl.interposer.dll` and wraps COM vtable methods on created D3D12, DXGI, and Media Foundation objects:

| Module | Source File | Hooked Functions / Methods | Purpose | INI Toggle |
| :--- | :--- | :--- | :--- | :--- |
| **Archive MMap Cache** | `src/vfs_mmap_cache.cpp` | `CreateFileW/A`, `ReadFile`, `ReadFileEx`, `SetFilePointerEx`, `GetFileSizeEx`, `GetOverlappedResult`, `CloseHandle` | Maps read-only `.fdata`/`.file`/`.arc`/`.rdb`/`.bin` files into a 48 GiB `MapViewOfFile` cache so reads become `memcpy` in userspace. | `[VFS] EnableMmapReadCache` |
| **VFS Fast-Path** | `src/vfs_fastpath.cpp` | `CreateFileW/A`, `GetFileAttributesW/ExW`, `FindFirstFileW/ExW` | O(1) hash lookup for exact filename casing (avoids slow Wine directory scans) and sequential read hints. | `[VFS] EnableVfsFastPath` |
| **Thread Scheduler** | `src/thread_scheduler.cpp` | `CreateThread`, `SetThreadDescription`, `SetThreadPriority`, `SetThreadAffinityMask`, `SetThreadIdealProcessor` | Assigns Katana's ~257 named threads across 4 tiers based on detected CPU topology (X3D, P+E Hybrid, SMT, Handheld). | `[CPU] EnableThreadScheduler` |
| **DXGI / D3D12 / Queue Pacer** | `src/dxgi_streamline_hook.cpp` | `CreateDXGIFactory1/2`, `D3D12CreateDevice`, `CreateSwapChainForHwnd`, `Present/Present1`, `CreateCommandQueue` + PSO creators, `ID3D12CommandQueue::ExecuteCommandLists` / `Signal` / `Wait` / `UpdateTileMappings` | Bypass redundant Copy-Queue `Signal()` spin loops on CPU, keep `vkd3d_queue` backlog small, enable tearing, and pace frames at 120 FPS (240 FPS while loading). | `[DXGI] EnableDxgiHook`, `EnableQueueBackpressure` |
| **Video Bridge** | `src/media_fix.cpp` | `MFCreateSourceReaderFromByteStream`, `LoadLibraryW/ExW`, `IMFSourceReader::ReadSample` | Forces software VP9 decode and uploads decoded frames onto `AOT3.exe`'s D3D11 device wrapped in `IMFDXGIBuffer`. | `[Media] FixCutsceneBlackScreen` |

---

## 4. Local Files Written at Runtime

- `<GameDir>/aot3_linux_port.log`: Startup and hook log, reset on each launch.
- `<GameDir>/aot3_linux_port.status.json`: Local JSON snapshot of FPS, queue stats, `MMapCache` hits, and video frames bridged (disable with `WriteStatusJson=0`).
- `/dev/shm/aot3_linux_ipc.bin`: Optional local shared-memory ring buffer used when `aot3-io-daemon` is running; unlinked on daemon exit.
- `~/.cache/aot3/hotset.json`: List of relative `.fdata` asset paths learned across runs for boot page-cache pre-warming.

---

## 5. Verify Imports Yourself

```bash
make clean && make release
cat dist/SHA256SUMS.txt

x86_64-w64-mingw32-objdump -p build/aot3_linux_port.dll | grep -i "DLL Name:"
# Expected output:
#   DLL Name: KERNEL32.dll
#   DLL Name: api-ms-win-crt-*.dll (or msvcrt.dll)
#   DLL Name: WINMM.dll
```
