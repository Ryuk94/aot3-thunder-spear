<p align="center">
  <img src="docs/banner.jpg" alt="Thunder Spear Banner" width="100%" />
</p>

# Thunder Spear (AIO Performance Mod for Windows & Linux/Steam Deck)

[![Build & Verify Release](https://img.shields.io/github/actions/workflow/status/Ryuk94/aot3-thunder-spear/build.yml?branch=main&label=Build%20%26%20PE%20Audit)](../../actions)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/Platform-Linux%20%7C%20SteamOS%20%7C%20Windows-orange.svg)](#compatibility)
[![Offline Only](https://img.shields.io/badge/Network%20Imports-Zero-brightgreen.svg)](docs/SECURITY_AND_PATCHES.md)

> [!IMPORTANT]
> **Disclaimer: This project is vibe-coded.**
> It was built iteratively with an AI coding agent while debugging real gameplay sessions using `perf`, `objdump`, Wine/Proton logs, and `vkd3d-proton` traces. Because you should never blindly trust a random DLL from the internet (especially an AI-assisted one), no precompiled binaries are checked into this repo, every memory patch and API hook is documented byte-for-byte in [docs/SECURITY_AND_PATCHES.md](docs/SECURITY_AND_PATCHES.md), and GitHub Actions compiles the release DLL from source and checks `objdump -p` to verify it imports zero networking libraries. Read the code, build it yourself with `make` if you prefer, and use at your own risk.

Thunder Spear is a native performance plugin (`aot3_linux_port.dll`), an optional Linux page-cache prefetcher (`aot3-io-daemon`), and a Proton wrapper script (`aot3-native.sh`) that fixes the major graphical bugs, slow load times, and severe framerate drops in **Attack on Titan 3** on Linux and Steam Deck.

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## Why I Made This

Out of the box under Proton and `vkd3d-proton`, Attack on Titan 3 has a nasty mix of engine bugs and Wine/DX12 translation issues that launch options alone cannot fix:

1. **Black character silhouettes, missing rooms/hair, slowing load times, and exit hangs**
   In `AOT3.exe+0xba8be0..0xba8e4b`, Koei Tecmo's streaming thread has a D3D12 Copy-Queue spin-wait bug. While waiting on a render fence before uploading textures and meshlets, it loops firing roughly 416,000 empty `pCopyQueue->Signal(fence, ++val)` calls per second with zero GPU commands in between. Under `vkd3d-proton`, every `Signal()` appends to an internal queue array that `vkd3d_queue` drains from index 0 with `memmove`. Once the queue backs up, CPU cache thrashing stalls asset uploads (causing black silhouettes, missing room geometry, and invisible hair choices in the character creator), makes loading screens slower the longer you play, and hangs the process when quitting.

2. **Inconsistent framerates, rough 1% lows, and NVIDIA ReBAR `upload_hvv` pitfalls**
   Depending on the scene and streaming load, stock Proton framerates bounce around (often hovering between 60 and ~100 FPS with 1% lows dropping into the 30 to 58 FPS range during asset loads). On top of that, enabling `upload_hvv` on NVIDIA GPUs with Resizable BAR puts Katana Engine's `D3D12_HEAP_TYPE_UPLOAD` ring (`TS_BINDLESS_UP`) into uncached PCIe BAR1 memory and tanks `vkd3d_queue` performance, whereas AMD RADV with Smart Access Memory benefits from it.

3. **Black main menu background and broken cutscenes**
   Proton's `winegstreamer` sets `MF_SA_D3D11_AWARE = FALSE` on VP9/WebM streams and outputs CPU buffers. `AOT3.exe+0xf15423` expects a D3D11 surface (`IID_IMFDXGIBuffer`) and has no CPU fallback, so it drops every video frame on the title screen (`TM00_01.webm`), story cutscenes, and skill previews.

4. **Millions of small Wine `ReadFile` syscalls**
   The engine streams `.fdata` archives through millions of small synchronous and `ReadFileEx` chunk reads, paying Wine syscall overhead every time and triggering slow directory scans when opening mixed-case `0x%08X.fdata` filenames.

5. **Hardcoded thread limits**
   `AOT3.exe` caps its main task scheduler at 75% of logical cores, subtracts 2 threads from resource loading, caps PSO compilation at 6 threads, and caps procedural init at 2 threads.

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## Measured Results

Tested on CachyOS (Ryzen 5 5600X 6C/12T, RTX 5070 with ReBAR, Proton Experimental, Wayland), including a continuous 2 hour 12 minute gameplay session (866,490 frames) covering missions, cutscenes, and character creation:

| Metric | Stock / Unpatched Proton | With Thunder Spear (`v2.3.1`) | Notes |
| :### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

--- | :### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

--- | :### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

--- | :### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

--- |
| **Gameplay FPS & Frame Pacing** | Variable (~60 to 104 FPS depending on scene/cap) | **119.95 FPS avg** | Locked 120 FPS cap (145+ FPS uncapped) |
| **1% Low FPS (Stutter / Dips)** | ~30 to 58 FPS (with deeper streaming hitches) | **118.08 FPS** | 8.34 ms avg / 8.47 ms P99 across 866,490 frames |
| **Cold Boot to Menu** | 23.49 s | **13.11 to 13.37 s** | ~43% faster startup |
| **Long-Session Load Screens** | Degrades over time as `vkd3d_queue` backs up | **Stays fast across 2+ hr sessions** | Queue backlog kept bounded (`<= 192` items) |
| **Copy-Queue `Signal()` Calls** | 405.6M Vulkan queue ops | **375.2M bypassed on CPU (92.5%)** | Fixes black silhouettes, missing models/hair, and exit hangs |
| **Main Menu & Cutscenes** | Black screen | **22/22 videos working (12,146 frames)** | 0 bridge errors across 1080p and 540p WebM clips |
| **Archive `ReadFile` Calls** | 3.52M Wine syscalls | **3.52M served from RAM (`24.1 GiB`)** | Handled via userspace `MapViewOfFile` (`memcpy`) |
| **Engine Worker Threads** | 75% Task / 2T Proc / 6T PSO | **93% Task / 6-12T Proc / 12-16T PSO** | Scales automatically to your CPU core count |

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## What Each Part Does

- **Copy-Queue `Signal()` Elider & Queue Pacer (`src/dxgi_streamline_hook.cpp`)**
  Tracks work epochs on D3D12 command queues. When the game fires repeated `Signal()` calls with no new GPU work since the last signal, the plugin signals the fence directly on the CPU instead of flooding `vkd3d_queue`, and caps in-flight queue submissions (`QueuePaceBatchSize=64`) so `vkd3d-proton`'s queue stays small. Also hooks swapchain creation through `sl.interposer.dll` / `dxgi.dll` (keeping DLSS, Frame Gen, Reflex, FSR, and XeSS intact), enables tearing, and runs a 120 FPS frame pacer that boosts to 240 FPS during loading bursts so per-frame upload rings drain faster.

- **CPU-to-D3D11 Video Bridge (`src/media_fix.cpp`)**
  Hooks `MFCreateSourceReaderFromByteStream`, turns off broken hardware transforms (`MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS=0`) so `winegstreamer` decodes VP9 reliably on CPU, and uploads decoded `NV12` / `I420` / `YUY2` / `BGRA` frames onto `AOT3.exe`'s own D3D11 device wrapped in `MFCreateDXGISurfaceBuffer` (`IMFDXGIBuffer`).

- **Userspace Archive MMap Cache & VFS Fast-Path (`src/vfs_mmap_cache.cpp`, `src/vfs_fastpath.cpp`)**
  Maps read-only `.fdata`, `.file`, `.arc`, `.rdb`, and `.bin` archives into a 48 GiB virtual address budget (`MapViewOfFile`) so `ReadFile` and `ReadFileEx` calls turn into plain memory copies. Also builds an in-memory hash table of asset filenames at startup to fix path casing in O(1) without Wine directory scans.

- **In-Memory Thread Pool Patches & CPU Topology Scheduler (`src/engine_patches.cpp`, `src/cpu_topology.cpp`, `src/thread_scheduler.cpp`)**
  Patches 8 verified instruction sites in memory (`AOT3.exe` on disk is never altered) to raise Katana's loading and gameplay worker pools. Detects AMD X3D Dual-CCD, Intel P+E Hybrid, standard single-CCD SMT, and 4-core handhelds (Steam Deck) to assign thread affinities without starving background decompression threads.

- **Linux Predictive Page-Cache Sidecar (`daemon/aot3_io_daemon.cpp`)**
  Optional native Linux helper started by `aot3-native.sh`. Talks to the plugin over `/dev/shm/aot3_linux_ipc.bin`, remembers which `.fdata` files the game loads (`~/.cache/aot3/hotset.json`), pre-warms them into the Linux kernel page cache with `posix_fadvise` on boot, and offers a live terminal view (`./build/aot3-io-daemon --watch`).

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## Compatibility

Everything detects your hardware and Steam layout at runtime (no hardcoded paths or core counts):

- **GPUs**:
  - **NVIDIA (RTX 20/30/40/50)**: Forces `VKD3D_CONFIG=no_upload_hvv` so DX12 upload heaps never hit uncached BAR1 memory, enables NVAPI/DLSS, and supports `--dlss-fg`.
  - **AMD (RDNA 2/3/4 & Steam Deck)**: Enables `RADV_PERFTEST=gpl` and keeps `upload_hvv` active when Smart Access Memory / ReBAR is available.
  - **Intel Arc**: Configures a 10 GiB Mesa shader cache and disables NVIDIA NGX stubs cleanly.
- **CPUs**: AMD single-CCD and Dual-CCD X3D, Intel Hybrid P+E, and 4C/8T handhelds.
- **Steam & Proton**: Native Steam, Flatpak Steam, SteamOS Gaming Mode, and standalone `umu-run`. Tested primarily on **Proton Experimental** (recommended), **Proton-CachyOS**, and **GE-Proton**. Uses `/dev/ntsync` automatically on Linux 6.14+ kernels and falls back to `fsync`/`esync` otherwise.
- **Mod Loaders**: Works with **AOT3 Mod Loader** (`plugins/aot3_linux_port.dll`) and **Ultimate ASI Loader** (`scripts/aot3_linux_port.asi`), alongside regular asset mods installed through Amethyst or AOT3 Mod Loader.

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## Installation

### 1. Prerequisite: Install a DLL/ASI Loader
You need one loader `dinput8.dll` in your `Attack on Titan 3` folder (next to `AOT3.exe`):
- **AOT3 Mod Loader** (recommended, loads `plugins/*.dll` early before `WinMain`), or
- **Ultimate ASI Loader** (x64 `dinput8.dll`, use `./scripts/install.sh --asi`).

### 2. Install Thunder Spear

From a release archive:
```bash
tar -xzf Thunder-Spear-AOT3-Linux-v2.3.1.tar.gz
cd Thunder-Spear-AOT3-Linux-v2.3.1
./scripts/install.sh          # For AOT3 Mod Loader (plugins/aot3_linux_port.dll)
# OR:
./scripts/install.sh --asi    # For Ultimate ASI Loader (scripts/aot3_linux_port.asi)
```

Or build from source (takes ~3 seconds):
```bash
git clone https://github.com/Ryuk94/aot3-thunder-spear.git
cd aot3-thunder-spear
make
./scripts/install.sh
```
*(If your game is in a custom non-Steam folder, run `AOT3_GAME_DIR="/path/to/Attack on Titan 3" ./scripts/install.sh`.)*

### 3A. Running Through Steam or Steam Deck
Print the recommended Steam Launch Options for your hardware:
```bash
./aot3-native.sh --print-steam-launch-options
```
Paste that output into **Steam -> Attack on Titan 3 -> Properties -> Launch Options**.

*(At minimum, Proton always needs `WINEDLLOVERRIDES="dinput8,version=n,b"` to load `dinput8.dll`. The command above includes that plus the right `VKD3D_CONFIG` and GStreamer VP9 settings for your GPU.)*

### 3B. Running Standalone via `aot3-native.sh`
If you have `umu-launcher` (`umu-run`) installed, running `./aot3-native.sh` (or the installed desktop shortcut) also launches `aot3-io-daemon` in the background and reuses your existing Steam prefix and saves:

```bash
./aot3-native.sh               # Auto-detected Wayland/X11 + NTSync + I/O daemon
./aot3-native.sh --dlss-fg     # Enable NVIDIA DLSS Frame Generation (RTX 40/50)
./aot3-native.sh --hdr         # Enable Wayland HDR
./aot3-native.sh --gamescope   # Run inside Gamescope with Adaptive Sync
./aot3-native.sh --mangohud    # Enable MangoHud overlay
```

To watch live stats while playing:
```bash
./build/aot3-io-daemon --watch
```

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## Extra Scripts

- `./scripts/diagnose_linux.sh`: Checks your CPU governor, `/dev/ntsync`, ReBAR/BAR1, Vulkan ICDs, storage filesystem, and plugin install status.
- `./scripts/stage_nvme_assets.sh`: Optional helper if your game lives on a slower SATA drive and you want to symlink hot `.fdata` archives onto an NVMe SSD (`--tier=small`, `--tier=ultra`, `--tier=max-load`, or `--revert`).
- `sudo ./scripts/migrate_ntfs3.sh --dry-run`: Optional helper if your game is on a shared Windows NTFS partition still mounted with slow FUSE `ntfs-3g` instead of the kernel `ntfs3` driver.
- `./scripts/uninstall.sh`: Removes the plugin, config, logs, `/dev/shm` file, and desktop shortcut.

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## Configuration (`aot3_linux_port.ini`)

Every feature can be adjusted or turned off in `plugins/aot3_linux_port.ini` (or `scripts/aot3_linux_port.ini`):

| Key | Default | What it controls |
| :### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

--- | :### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---: | :### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

--- |
| `[FramePacer] TargetFPS` | `120` | Gameplay framerate cap (`0` = uncapped). |
| `[FramePacer] LoadingTargetFPS` | `240` | Temporary cap during file/PSO bursts so DX12 upload rings drain faster. |
| `[DXGI] EnableQueueBackpressure` | `1` | Elides empty Copy-Queue `Signal()` loops and paces `vkd3d_queue` submissions. |
| `[Media] FixCutsceneBlackScreen` | `1` | CPU-to-D3D11 `IMFDXGIBuffer` bridge for main menu and cutscene videos. |
| `[VFS] EnableMmapReadCache` | `1` | Serves `.fdata`/`.file`/`.arc`/`.rdb` reads from a 48 GiB `MapViewOfFile` cache. |
| `[EnginePatches] EnableMultiCoreLoadUnlock` | `1` | Applies the 8 in-memory thread pool patches. |
| `[CPU] EnableThreadScheduler` | `1` | Enables CPU topology detection and 4-tier thread affinity scheduling. |

To quickly test vanilla behavior without editing the INI, pass `./aot3-native.sh --disable-plugin` or set `AOT3_PORT_DISABLE=1`.

### 3C. Running on Windows (`Thunder-Spear-AOT3-Windows-v2.3.2.zip`)

`aot3_linux_port.dll` automatically detects native Windows at startup and skips Wine/Proton-only hooks (`MediaFix`, `CanonicalizeCase`, and `/dev/shm` IPC), while keeping all multi-core thread pool unlocks, CPU topology scheduling, Copy-Queue `Signal()` elision, `MapViewOfFile` read caching, and the 120 FPS frame pacer:

1. Install **AOT3 Mod Loader** (`dinput8.dll`) or **Ultimate ASI Loader** (`x64` `dinput8.dll`) next to `AOT3.exe`.
2. Extract `Thunder-Spear-AOT3-Windows-v2.3.2.zip` and copy `plugins\aot3_linux_port.dll` and `plugins\aot3_linux_port.ini` into `<GameFolder>\plugins\` (or rename the DLL to `aot3_linux_port.asi` in `<GameFolder>\scripts\` for Ultimate ASI Loader).
3. Launch the game normally through Steam.

---

## Building & Verifying From Source

Requires `g++` (C++20) and `x86_64-w64-mingw32-g++` (MinGW-w64 C++17):

```bash
# Arch / CachyOS:  sudo pacman -S gcc mingw-w64-gcc make
# Ubuntu / Debian: sudo apt install g++ g++-mingw-w64-x86-64 make
make clean && make release
cat dist/SHA256SUMS.txt
```

See [docs/SECURITY_AND_PATCHES.md](docs/SECURITY_AND_PATCHES.md) for the full list of memory patch RVAs, expected bytes, hooked functions, and `objdump` verification steps.

## License

[MIT License](LICENSE). Unofficial community mod, not affiliated with Koei Tecmo Games.
