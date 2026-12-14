# Thunder Spear — Attack on Titan 3 Linux Performance & Port Suite

[![Build & Verify Release](https://img.shields.io/github/actions/workflow/status/Ryuk94/aot3-thunder-spear/build.yml?branch=main&label=Reproducible%20Build%20%26%20PE%20Audit)](../../actions)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/Platform-Linux%20%7C%20SteamOS%20%7C%20Proton-orange.svg)](#hardware--platform-compatibility)
[![Offline Only](https://img.shields.io/badge/Network%20Imports-Zero%20(100%25%20Offline)-brightgreen.svg)](docs/SECURITY_AND_PATCHES.md)

> *"Engineered by the Survey Corps for Tux — built to shatter Katana Engine's toughest armor on Linux and Steam Deck."*

**Thunder Spear** is a ground-up, reverse-engineered **Katana Engine optimization plugin (`aot3_linux_port.dll`)**, **native Linux predictive I/O daemon (`aot3-io-daemon`)**, and **auto-tuning Proton/Vulkan launcher (`aot3-native.sh`)** designed to make **Attack on Titan 3** run faster, smoother, and cleaner on Linux and Steam Deck than on native Windows.

---

## Why We Built This Mod

Out of the box on Linux under Proton + `vkd3d-proton`, **Attack on Titan 3** suffers from five severe engine and translation-layer bottlenecks that no generic Proton launch flag can solve alone:

1. **Black Character Silhouettes, Missing Rooms/Hair, Slowing Load Screens & Exit Hangs**:
   - Reverse engineering `AOT3.exe+0xba8be0..0xba8e4b` revealed a shipping Koei Tecmo Direct3D 12 Copy-Queue spin-wait bug: whenever the Katana streaming thread waits on an external render fence before uploading textures/meshlets, it spins in a tight loop firing **`416,000` back-to-back `pCopyQueue->Signal(fence, ++val)` calls per second** with **zero** intervening `ExecuteCommandLists` work.
   - Under `vkd3d-proton`, every `Signal()` appends a submission struct to `queue->submissions`, and `vkd3d_queue` drains that array one item at a time from index `0` via `memmove` (`d3d12core.dll+0x3fc6c9 -> msvcrt.dll!sse2_memmove`), creating an **$O(N^2)$ L3-cache thrashing spiral** that stalls asset streaming (producing unlit black silhouettes, missing room geometry, and invisible Character Creator hair options), degrades loading screens over long play sessions, and hangs the game on exit.
2. **`26 FPS` CPU Bottleneck on NVIDIA Resizable BAR Systems**:
   - By default, `vkd3d-proton` places Katana Engine's `D3D12_HEAP_TYPE_UPLOAD` constant/descriptor ring (`TS_BINDLESS_UP`) into uncached PCIe BAR1 write-combining memory (`upload_hvv`), pinning `vkd3d_queue` at `97%` CPU and collapsing framerate to `26.3 FPS`.
3. **Black Main Menu Background & Black Cutscenes / Skill Previews**:
   - Proton's `winegstreamer` explicitly forces `MF_SA_D3D11_AWARE = FALSE` on VP9/WebM streams, returning system-RAM buffers. However, `AOT3.exe+0xf15423` unconditionally queries `IID_IMFDXGIBuffer` on every decoded video sample with **zero CPU fallback** — silently dropping `100%` of frames on the main menu (`TM00_01.webm`), story cutscenes, and skill tutorial videos.
4. **3.5+ Million Wine `ReadFile` Syscalls Per Session**:
   - Katana Engine streams `.fdata` (`PDRK0000`) packs via millions of small synchronous and `ReadFileEx` overlapped chunk reads, paying full Win32 → `ntdll` → `wineserver` context-switch overhead on every chunk and triggering case-insensitive directory scans on mixed-case `0x%08X.fdata` opens.
5. **Hardcoded Console-Era CPU Thread Caps**:
   - `AOT3.exe` hardcodes `KIDSTaskScheduler` to `75%` of CPU threads, subtracts `-2` threads from `ResourceLoad`, caps `PsoLoad` at `6` threads, and caps `ProceduralInit` at just `2` threads — leaving modern multi-core Linux CPUs underutilized during scene transitions and heavy combat.

---

## Verified Performance & Stability Benchmarks

Measured live on Linux (CachyOS, Ryzen 5 5600X 6C/12T, NVIDIA GeForce RTX 5070 16 GiB ReBAR, Proton Experimental, Wayland) including a continuous **2 hour 12 minute (`866,490`-frame)** gameplay, cutscene, and Character Creator soak test:

| Metric | Out-of-the-Box Linux / Proton | With Thunder Spear (`v2.3.1`) | Improvement / Result |
| :--- | :--- | :--- | :--- |
| **Average Gameplay Framerate** | `26.3 FPS` (`vkd3d_queue` BAR1 + `Signal` stall) | **`119.95 FPS`** (locked `120 FPS` cap; `145+ FPS` uncapped) | **`4.56×` higher FPS** |
| **1% Low Framerate (P99)** | `18–22 FPS` | **`118.08 FPS`** (`8.34 ms` avg / `8.47 ms` P99 across `866,490` frames) | **Flatline frame pacing** |
| **Cold Boot → Main Menu** | `23.49 s` | **`13.11 s – 13.37 s`** | **`−43% to −44%` faster boot** |
| **Empty Copy-Queue `Signal()` Storm** | `405.6M` Vulkan queue submissions (`O(N^2)` stall) | **`375,262,729` of `405,643,926` (`92.5%`) bypassed in ~15 ns** | **Zero black silhouettes, missing rooms/hair, or exit hangs** |
| **Main Menu & Cutscene Video Playback** | Black screen (`IMFDXGIBuffer` failure) | **`22/22` videos (`12,146` frames) GPU-bridged, `0` errors** | **100% working menus, cutscenes & skill previews** |
| **Wine `ReadFile` Syscalls Eliminated** | `3,516,715` kernel/Wine syscalls | **`3,516,715` reads (`24.1 GiB`) served via zero-syscall `memcpy`** | **Zero Wine I/O syscall overhead** |
| **Katana Engine Thread Utilization** | `75%` Task / `2T` ProcInit / `6T` PSO | **`93%` Task / `12T` Resource / `6–12T` ProcInit / `12–16T` PSO** | **Up to `3×` more loading & decompression threads** |

---

## What It Does (Architecture Overview)

### 1. D3D12 Copy-Queue `Signal()` Storm Elider & L1 Queue Pacer (`src/dxgi_streamline_hook.cpp`)
- Intercepts `ID3D12CommandQueue` (`ExecuteCommandLists`, `Signal`, `Wait`, `UpdateTileMappings`) across Direct, Compute, and Copy queues using a monotonically tagged epoch counter.
- **Empty-Signal Elision**: When Katana's Copy Queue spins firing `Signal(fence, val)` with no new GPU work since the last signal (`epoch == lastSignaledEpoch`) and no pending GPU `Wait`, the plugin updates the `ID3D12Fence` directly on the CPU (`fence->Signal(val)`) in ~15 nanoseconds — eliminating **`92.5%`** of redundant `vkd3d_queue` submissions without altering fence ordering semantics.
- **Bounded Queue Backpressure (`QueuePaceBatchSize=64`)**: Bounds `vkd3d-proton`'s internal submission array to `<= 192` items (`13.8 KiB`), keeping it permanently resident in L1 CPU cache.
- **Passive Streamline-Safe SwapChain & Hybrid Frame Pacer**: Hooks `sl.interposer.dll` / `dxgi.dll` without creating dummy D3D12 devices (preserving 100% DLSS, DLSS Frame Generation, Reflex, FSR, and XeSS compatibility), injects `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`, sets `MaxFrameLatency=1`, paces gameplay at a locked `TargetFPS=120` via hybrid QPC + `_mm_pause`, and boosts to `LoadingTargetFPS=240` during file-open/PSO bursts so Katana's per-frame upload rings drain twice as fast during loading screens.

### 2. CPU→D3D11 `IMFDXGIBuffer` Media Foundation Video Bridge (`src/media_fix.cpp`)
- Hooks `MFReadWrite.dll!MFCreateSourceReaderFromByteStream`, retains `AOT3.exe`'s `IMFDXGIDeviceManager` (`ID3D11Device`), and disables unstable Proton hardware video transforms (`MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS=0`) so `winegstreamer` decodes VP9/WebM cleanly on CPU.
- Wraps `IMFSourceReader` in `DxgiBridgeSourceReader`, converting and uploading decoded `NV12`, `I420`/`IYUV`, `YUY2`, or `BGRA` frames into a 2-slot `D3D11_BIND_SHADER_RESOURCE` texture ring on the game's own D3D11 device via staging `Map`/`CopyResource` and wrapping them in genuine `MFCreateDXGISurfaceBuffer` (`IMFDXGIBuffer`) objects expected by `AOT3.exe`.

### 3. Zero-Syscall `48 GiB` Archive `MMapCache` & O(1) VFS Fast-Path (`src/vfs_mmap_cache.cpp`, `src/vfs_fastpath.cpp`)
- Maps immutable `.fdata`, `.file`, `.arc`, `.rdb`, and `.bin` archives (up to `8 GiB` per file / `48 GiB` virtual address space, with safe unconditional handle eviction) via `CreateFileMappingW` + `MapViewOfFile`, serving synchronous `ReadFile`, overlapped `ReadFile`, and `ReadFileEx` completion callbacks directly via userspace `memcpy`.
- Indexes asset directories at `EarlyLoad` into a zero-allocation FNV-1a hash table to rewrite uppercase/mixed-case `0x%08X.fdata` paths to exact on-disk Linux casing in $O(1)$ and inject `FILE_FLAG_SEQUENTIAL_SCAN` on sequential reads.

### 4. Multi-Core Katana Engine Binary Unlocks & Dynamic 4-Tier CPU Scheduler (`src/engine_patches.cpp`, `src/cpu_topology.cpp`, `src/thread_scheduler.cpp`)
- Applies 8 `siteguard`-verified **in-memory** patches (`AOT3.exe` on disk is never modified) unlocking `KIDSTaskScheduler` (`75% → 93%`), `KIDSTS[s1:ResourceLoad]`, `KIDSTS[s2:PsoLoad]` (`6 → up to 16`), `KIDSTS[s3:ProceduralInit]` (`2 → up to 12`), and `KIDSTS[s67:MeshletReqload]`.
- Automatically detects **AMD X3D Dual-CCD** (pins latency-critical threads to the 3D V-Cache CCD via sysfs `shared_cpu_list`), **Intel Hybrid P+E** (pins render/high-prio workers to P-cores, decompression/cloth to E-cores), **Single-CCD SMT**, or **4-Core Handheld / Steam Deck**, managing all ~257 named Katana threads without starving background decompression workers.

### 5. Native Linux Predictive Page-Cache Sidecar (`daemon/aot3_io_daemon.cpp`)
- Lightweight C++20 native Linux daemon linked to the Windows plugin over `/dev/shm/aot3_linux_ipc.bin`.
- Learns exact `.fdata` load sequences (`~/.cache/aot3/hotset.json`), pre-warms up to `35%` of host RAM (capped at `6 GiB`) in parallel via `posix_fadvise(POSIX_FADV_WILLNEED)` before `WinMain` starts, predictively prefetches upcoming stage archives on scene transitions, and provides a live terminal dashboard (`./build/aot3-io-daemon --watch`).

---

## Hardware & Platform Compatibility

Yes — **every subsystem auto-detects and adapts to the host machine at runtime**:

| Component | Supported Configurations & Auto-Tuning Behavior |
| :--- | :--- |
| **GPUs** | **NVIDIA** (RTX 20/30/40/50 — auto-applies `VKD3D_CONFIG=no_upload_hvv`, NVAPI, DLSS & optional `--dlss-fg`), **AMD RDNA 2/3/4 & Steam Deck** (auto-applies `RADV_PERFTEST=gpl` and Smart Access Memory `upload_hvv`), **Intel Arc** (Mesa ANV 10 GiB shader cache + clean NGX stub disable). |
| **CPUs** | **AMD Dual-CCD / X3D** (`7950X3D`, `9950X3D`), **Single-CCD Ryzen** (`5600X`, `5800X3D`, `7800X3D`, `9800X3D`), **Intel Hybrid P+E** (`12th–15th Gen`, Core Ultra), and **4C/8T Handhelds** (Steam Deck, ROG Ally, Legion Go). |
| **Proton & Steam** | Native Steam, Flatpak Steam, SteamOS Gaming Mode, and standalone `umu-run`. Works with **Proton Experimental** (recommended), **Proton-CachyOS**, and **GE-Proton 10/11**. Auto-uses `/dev/ntsync` on Linux 6.14+ kernels and falls back to `fsync`/`esync` on older kernels. |
| **Mod Loaders & Mods** | Compatible with **AOT3 Mod Loader** (`plugins/aot3_linux_port.dll` via `AOT3Plugin_EarlyLoad`) **and** **Ultimate ASI Loader** (`scripts/aot3_linux_port.asi`), alongside asset/character/movie mods managed via Amethyst or AOT3 Mod Loader. |

---

## Quick-Start Installation

### Prerequisites
You need **one** standard DLL/ASI hook loader in your `Attack on Titan 3` game folder (next to `AOT3.exe`):
- **Recommended**: **AOT3 Mod Loader** (`dinput8.dll`, which supports `plugins/*.dll` and `AOT3Plugin_EarlyLoad` before `WinMain`), **or**
- **Alternative**: **Ultimate ASI Loader** (`x64` `dinput8.dll`, using `./scripts/install.sh --asi`).

### 1. Install From Release Archive (or Build From Source)

**From a GitHub Release archive:**
```bash
tar -xzf Thunder-Spear-AOT3-Linux-v2.3.1.tar.gz
cd Thunder-Spear-AOT3-Linux-v2.3.1
./scripts/install.sh          # For AOT3 Mod Loader (plugins/aot3_linux_port.dll)
# OR:
./scripts/install.sh --asi    # For Ultimate ASI Loader (scripts/aot3_linux_port.asi)
```

**Or build directly from source in ~3 seconds (Arch / CachyOS / Ubuntu / Fedora):**
```bash
git clone https://github.com/Ryuk94/aot3-thunder-spear.git
cd aot3-thunder-spear
make
./scripts/install.sh
```
*(If your game is stored in a custom non-Steam path, prefix with `AOT3_GAME_DIR="/path/to/Attack on Titan 3" ./scripts/install.sh`.)*

---

### 2A. Launching Directly Inside Steam / Steam Deck

Generate the exact hardware-tuned Steam Launch Options for your GPU, CPU, kernel (`ntsync`/`fsync`), and display server:

```bash
./aot3-native.sh --print-steam-launch-options
```

Copy the printed single line into **Steam → Attack on Titan 3 → Properties → Launch Options**.
> **Minimum Steam Launch Option (if configuring manually on Steam Deck / Desktop):**
> Ensure `WINEDLLOVERRIDES="dinput8,version=n,b"` is included so Proton loads your mod loader (`dinput8.dll`). `aot3-native.sh --print-steam-launch-options` includes this plus the GPU-specific `VKD3D_CONFIG` and `GST_PLUGIN_FEATURE_RANK` overrides automatically.

### 2B. Launching via Native Linux Launcher (`aot3-native.sh` + `aot3-io-daemon`)

If `umu-launcher` (`umu-run`) is installed, launching via `./aot3-native.sh` (or the installed **Attack on Titan 3 (Thunder Spear)** desktop shortcut) automatically starts the native Linux `aot3-io-daemon` predictive pre-warmer and preserves your existing Steam prefix and saves:

```bash
./aot3-native.sh                     # Auto-tuned Wayland/X11 + NTSync + aot3-io-daemon
./aot3-native.sh --dlss-fg           # Enable NVIDIA DLSS 3/4 Frame Generation (RTX 40/50)
./aot3-native.sh --hdr               # Enable Wayland HDR output
./aot3-native.sh --gamescope         # Fullscreen Gamescope with Adaptive Sync
./aot3-native.sh --mangohud          # Enable MangoHud overlay
```

Monitor live telemetry in a second terminal while playing:
```bash
./build/aot3-io-daemon --watch
# Or inspect the live JSON summary written inside the game directory:
cat "/path/to/Attack on Titan 3/aot3_linux_port.status.json"
```

---

## Diagnostic & Storage Optimization Utilities

- **System & Hardware Doctor**:
  ```bash
  ./scripts/diagnose_linux.sh
  ```
  Audits CPU governor, `/dev/ntsync`, GPU ReBAR/BAR1 size, Vulkan ICDs, storage filesystem (`btrfs`/`ext4`/`ntfs3`/`fuseblk`), plugin status, and prints your optimal Steam Launch Options.
- **Adaptive NVMe Asset Tiering (`scripts/stage_nvme_assets.sh`)** *(optional — for games installed on slower SATA SSDs/HDDs)*:
  ```bash
  ./scripts/stage_nvme_assets.sh --tier=small     # ~2.3 GiB: shaders + archives + small .fdata
  ./scripts/stage_nvme_assets.sh --tier=ultra     # ~15.8 GiB: + fdata/release/data + <=64 MiB .fdata
  ./scripts/stage_nvme_assets.sh --tier=max-load  # ~98.5 GiB: 100% of fdata/release on NVMe (keeps 21 GiB WebM movies on secondary drive)
  ./scripts/stage_nvme_assets.sh --revert         # Cleanly restores original directory layout
  ```
- **Safe `ntfs-3g` (FUSE) → In-Kernel `ntfs3` Migration (`scripts/migrate_ntfs3.sh`)** *(optional — if running off a shared Windows NTFS partition)*:
  ```bash
  sudo ./scripts/migrate_ntfs3.sh --dry-run
  ```

---

## Configuration (`plugins/aot3_linux_port.ini`)

Every optimization can be tuned or toggled individually in `aot3_linux_port.ini` (located in `plugins/` or `scripts/`):

| Section / Key | Default | Description |
| :--- | :---: | :--- |
| `[FramePacer] TargetFPS` | `120` | Hybrid QPC + spin-wait gameplay FPS cap (`0` = uncapped). |
| `[FramePacer] LoadingTargetFPS` | `240` | Temporary cap during file-open & PSO bursts so per-frame DX12 upload rings drain 2× faster. |
| `[DXGI] EnableQueueBackpressure` | `1` | Elides empty Copy-Queue `Signal()` storms (`92.5%`) and bounds `vkd3d_queue` submissions in L1 cache. |
| `[Media] FixCutsceneBlackScreen` | `1` | Enables the CPU→D3D11 `IMFDXGIBuffer` video bridge for main menu, cutscenes, and skill previews. |
| `[VFS] EnableMmapReadCache` | `1` | Serves `.fdata`/`.file`/`.arc`/`.rdb` reads via zero-syscall `48 GiB` userspace `MapViewOfFile` cache. |
| `[EnginePatches] EnableMultiCoreLoadUnlock` | `1` | Applies the 8 `siteguard`-verified in-memory Katana Engine thread-pool unlocks. |
| `[CPU] EnableThreadScheduler` | `1` | Enables dynamic topology detection (X3D / P+E Hybrid / SMT / Handheld) and 4-tier thread scheduling. |

*(For quick A/B comparison without editing `.ini`, run `./aot3-native.sh --disable-plugin` or export `AOT3_PORT_DISABLE=1`.)*

---

## Security, Trust & Reproducible Builds

- **Zero Network Access**: `aot3_linux_port.dll` links **only** `KERNEL32.dll`, `WINMM.dll`, and the standard C runtime (`api-ms-win-crt-*.dll` / `msvcrt.dll`). Every commit and release is automatically checked in GitHub Actions via `objdump -p` to guarantee zero socket/HTTP imports (`ws2_32`, `wininet`, `winhttp`, `urlmon`).
- **Zero Game File Mutation**: `AOT3.exe` on disk is never modified; all 8 binary patches are applied in memory only after full 8–10 byte `siteguard` verification.
- **Full Technical Audit**: Every single RVA, original byte sequence, replacement byte, and Win32/COM hook is documented in **[`docs/SECURITY_AND_PATCHES.md`](docs/SECURITY_AND_PATCHES.md)**.

### Building From Source
Requires `g++` (C++20) and `x86_64-w64-mingw32-g++` (MinGW-w64 C++17):
```bash
# Arch / CachyOS:  sudo pacman -S gcc mingw-w64-gcc make zip
# Ubuntu / Debian: sudo apt install g++ g++-mingw-w64-x86-64 make zip
make clean && make release
cat dist/SHA256SUMS.txt
```

### Clean Uninstallation
```bash
./scripts/uninstall.sh
```
Removes the plugin DLL/ASI, `.ini`, logs, shared-memory file, and desktop entry cleanly, leaving your game files and saves untouched.

---

## License

Released under the [MIT License](LICENSE). Not affiliated with or endorsed by Koei Tecmo Games.
