Thunder Spear v2.3.2 (Windows Edition)
========================================

This is the native Windows build of Thunder Spear for Attack on Titan 3.
It automatically detects native Windows and skips Wine/Proton-only workarounds
(such as the Linux IPC daemon, case-insensitive path rewriting, and the Proton
VP9 cutscene bridge), while keeping all Windows-relevant performance upgrades:

- Multi-core Katana Engine thread pool unlocks (75% -> 93% TaskScheduler,
  ResourceLoad, PsoLoad, ProceduralInit, and MeshletReqload)
- Dynamic 4-tier CPU topology scheduler (AMD X3D Dual-CCD, Intel P+E Hybrid,
  standard SMT, and 4-core handhelds)
- Copy-Queue empty-Signal() spin-wait elider (AOT3.exe+0xba8be0)
- Hybrid QPC + spin-wait Frame Pacer (120 FPS gameplay / 240 FPS loading)
- Low-latency SwapChain (ALLOW_TEARING + SetMaximumFrameLatency(1))
- Userspace MapViewOfFile archive read cache

Installation (Windows)
----------------------
1. Make sure you have a mod loader (dinput8.dll) in your Attack on Titan 3
   game folder (next to AOT3.exe):
   - AOT3 Mod Loader (recommended), OR
   - Ultimate ASI Loader (x64 dinput8.dll)

2. Copy the files into your Attack on Titan 3 game folder:
   - If using AOT3 Mod Loader:
     Copy plugins\aot3_linux_port.dll and plugins\aot3_linux_port.ini into:
     <GameFolder>\plugins\
   - If using Ultimate ASI Loader:
     Rename aot3_linux_port.dll to aot3_linux_port.asi and put both files in:
     <GameFolder>\scripts\

3. Launch the game normally through Steam.
   To verify it loaded, check for aot3_linux_port.log in your game folder.

Uninstallation
--------------
Delete aot3_linux_port.dll (or .asi) and aot3_linux_port.ini.
No game files or saves are modified on disk.

Source Code & Security Audit
----------------------------
https://github.com/Ryuk94/aot3-thunder-spear
