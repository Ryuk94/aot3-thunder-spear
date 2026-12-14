#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
# Thunder Spear — Attack on Titan 3 Universal Auto-Tuning Linux Launcher
# Works across NVIDIA, AMD RDNA / Steam Deck, Intel Arc, Native & Flatpak Steam,
# Wayland/X11, and single-CCD / X3D / Intel hybrid CPUs.
# ============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Flags
DISPLAY_MODE="auto"   # auto | wayland | x11
USE_HDR=0
USE_GAMESCOPE=0
USE_MANGOHUD=0
USE_DLSS_FG=0
USE_DAEMON=1
PROTON_PREF="auto"    # auto | cachyos | ge | experimental
VKD3D_REBAR="auto"    # auto (no_upload_hvv on NVIDIA, upload_hvv on AMD SAM) | off | on
NO_DESC_HEAP=0        # 0 = default fast VK_EXT_descriptor_heap (120 FPS); 1 = force no_descriptor_heap
NO_NTSYNC=0           # 0 = use /dev/ntsync when available; 1 = fall back to fsync/esync
DISABLE_PLUGIN=0
PRINT_STEAM_OPTS=0
GAME_ARGS=()

for arg in "$@"; do
    case "$arg" in
        --wayland)                  DISPLAY_MODE="wayland" ;;
        --x11)                      DISPLAY_MODE="x11" ;;
        --hdr)                      USE_HDR=1 ;;
        --gamescope)                USE_GAMESCOPE=1 ;;
        --mangohud)                 USE_MANGOHUD=1 ;;
        --dlss-fg)                  USE_DLSS_FG=1 ;;
        --no-daemon)                USE_DAEMON=0 ;;
        --proton=*)                 PROTON_PREF="${arg#--proton=}" ;;
        --vkd3d-rebar=*)            VKD3D_REBAR="${arg#--vkd3d-rebar=}" ;;
        --no-descriptor-heap)       NO_DESC_HEAP=1 ;;
        --no-ntsync)                NO_NTSYNC=1 ;;
        --disable-plugin)           DISABLE_PLUGIN=1 ;;
        --print-steam-launch-options) PRINT_STEAM_OPTS=1 ;;
        --help|-h)
            cat <<EOF
Usage: $0 [options] [-- game args]
  --wayland                    Use Proton native Wayland driver (default on Wayland)
  --x11                        Force XWayland/X11 driver (fallback for Win32 overlays)
  --hdr                        Enable HDR (requires --wayland)
  --dlss-fg                    Enable NVIDIA DLSS 3/4 Frame Generation (RTX 40/50)
  --gamescope                  Launch inside Gamescope (fullscreen + adaptive sync)
  --mangohud                   Enable MangoHud FPS/frametime overlay
  --no-daemon                  Disable native Linux aot3-io-daemon sidecar
  --proton=auto|cachyos|ge|experimental   Select Proton runner
  --vkd3d-rebar=auto|off|on    Control VKD3D upload_hvv (default auto: no_upload_hvv on NVIDIA to prevent vkd3d_queue CPU stalls)
  --no-descriptor-heap         Disable VK_EXT_descriptor_heap on NVIDIA (fallback; lowers CPU FPS)
  --no-ntsync                  Disable NTSync and fall back to fsync/esync (isolation test)
  --disable-plugin             Temporarily disable aot3_linux_port.dll hooks (A/B isolation test)
  --print-steam-launch-options Print optimal Steam Launch Options for this hardware
EOF
            exit 0
            ;;
        *) GAME_ARGS+=("$arg") ;;
    esac
done

# ----------------------------------------------------------------------------
# 1. Auto-discover Steam Libraries, Game Directory & Existing Wine Prefix
# ----------------------------------------------------------------------------
steam_roots() {
    local roots=(
        "$HOME/.local/share/Steam"
        "$HOME/.steam/steam"
        "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"
    )
    local seen=()
    for r in "${roots[@]}"; do
        if [[ -d "$r" ]]; then
            local real
            real="$(readlink -f "$r" 2>/dev/null || printf '%s' "$r")"
            local dup=0
            for s in "${seen[@]:-}"; do
                [[ "$s" == "$real" ]] && dup=1 && break
            done
            if [[ "$dup" -eq 0 ]]; then
                seen+=("$real")
                printf '%s\n' "$real"
            fi
        fi
    done
}

steam_libraries() {
    local libs=()
    while IFS= read -r root; do
        libs+=("$root")
        local vdf="$root/steamapps/libraryfolders.vdf"
        if [[ -f "$vdf" ]]; then
            while IFS= read -r lib; do
                [[ -d "$lib" ]] && libs+=("$lib")
            done < <(grep -oP '"path"\s+"\K[^"]+' "$vdf" 2>/dev/null || true)
        fi
    done < <(steam_roots)

    local seen=()
    for l in "${libs[@]:-}"; do
        local real
        real="$(readlink -f "$l" 2>/dev/null || printf '%s' "$l")"
        local dup=0
        for s in "${seen[@]:-}"; do
            [[ "$s" == "$real" ]] && dup=1 && break
        done
        if [[ "$dup" -eq 0 ]]; then
            seen+=("$real")
            printf '%s\n' "$real"
        fi
    done
}

discover_game_dir() {
    if [[ -n "${AOT3_GAME_DIR:-}" && -f "$AOT3_GAME_DIR/AOT3.exe" ]]; then
        printf '%s\n' "$AOT3_GAME_DIR"
        return 0
    fi
    local candidates=(
        "$PWD"
        "$SCRIPT_DIR"
        "$HOME/Games/Attack on Titan 3"
        "$HOME/Games/A.O.T. 3"
    )
    while IFS= read -r lib; do
        candidates+=(
            "$lib/steamapps/common/Attack on Titan 3"
            "$lib/steamapps/common/A.O.T. 3"
            "$lib/steamapps/common/Attack on Titan 3 Demo"
        )
    done < <(steam_libraries)

    for c in "${candidates[@]}"; do
        if [[ -f "$c/AOT3.exe" ]]; then
            printf '%s\n' "$c"
            return 0
        fi
    done
    return 1
}

GAME_DIR="$(discover_game_dir || true)"
if [[ -z "$GAME_DIR" && "$PRINT_STEAM_OPTS" -eq 0 ]]; then
    echo "Error: Could not find AOT3.exe. Set AOT3_GAME_DIR=\"/path/to/Attack on Titan 3\"" >&2
    exit 1
fi
EXE_PATH="${GAME_DIR:+$GAME_DIR/AOT3.exe}"
CACHE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/aot3"

# Preserve existing Steam / non-Steam compatdata prefix automatically so saves are never lost
discover_prefix() {
    if [[ -n "${AOT3_PREFIX_DIR:-}" ]]; then
        printf '%s\n' "$AOT3_PREFIX_DIR"
        return 0
    fi
    local libs=()
    while IFS= read -r lib; do
        libs+=("$lib")
    done < <(steam_libraries)

    # 1. Official Steam AppID 2916700 (Attack on Titan 3)
    for lib in "${libs[@]:-}"; do
        if [[ -d "$lib/steamapps/compatdata/2916700/pfx" ]]; then
            readlink -f "$lib/steamapps/compatdata/2916700/pfx"
            return 0
        fi
    done

    # 2. Any non-Steam shortcut compatdata containing KoeiTecmo AOT3 saves or AOT3Mods
    for lib in "${libs[@]:-}"; do
        local compat_root="$lib/steamapps/compatdata"
        [[ -d "$compat_root" ]] || continue
        for pfx in "$compat_root"/*/pfx; do
            [[ -d "$pfx" ]] || continue
            if [[ -d "$pfx/drive_c/users/steamuser/AppData/Local/KoeiTecmo/AOT3" ]] || \
               [[ -d "$pfx/drive_c/users/steamuser/Documents/KoeiTecmo/AOT3" ]] || \
               [[ -d "$pfx/drive_c/users/steamuser/AppData/Roaming/AOT3Mods" ]] || \
               [[ -d "$pfx/drive_c/users/steamuser/AppData/Local/AOT3Mods" ]]; then
                readlink -f "$pfx"
                return 0
            fi
        done
        local found
        found=$(find "$compat_root" -maxdepth 6 -name "AOT3Mods" 2>/dev/null | head -n 1 || true)
        if [[ -n "$found" ]]; then
            readlink -f "${found%/drive_c/*}"
            return 0
        fi
    done

    # 3. Official Demo AppID 4517540 or standalone prefix directories
    for lib in "${libs[@]:-}"; do
        if [[ -d "$lib/steamapps/compatdata/4517540/pfx" ]]; then
            readlink -f "$lib/steamapps/compatdata/4517540/pfx"
            return 0
        fi
    done
    if [[ -d "$HOME/Games/Prefixes/AoT3/drive_c" ]]; then
        printf '%s\n' "$HOME/Games/Prefixes/AoT3"
        return 0
    fi
    printf '%s\n' "$HOME/Games/Prefixes/aot3-native"
}

PREFIX_DIR="$(discover_prefix)"

# ----------------------------------------------------------------------------
# 2. Auto-detect Proton Runner (Native Steam, Flatpak Steam, Custom compatibilitytools.d)
# ----------------------------------------------------------------------------
discover_proton() {
    if [[ -n "${AOT3_PROTON_DIR:-}" && -d "$AOT3_PROTON_DIR" ]]; then
        printf '%s\n' "$AOT3_PROTON_DIR"
        return 0
    fi
    local candidates=()
    while IFS= read -r root; do
        local ct="$root/compatibilitytools.d"
        local sc="$root/steamapps/common"
        case "$PROTON_PREF" in
            cachyos)
                candidates+=("$ct/Proton-CachyOS Latest" "$ct"/proton-cachyos*)
                ;;
            ge)
                candidates+=("$ct"/GE-Proton11* "$ct"/GE-Proton10*)
                ;;
            experimental)
                candidates+=("$sc/Proton - Experimental")
                ;;
            auto|*)
                candidates+=(
                    "$sc/Proton - Experimental"
                    "$ct/Proton-CachyOS Latest"
                    "$ct"/GE-Proton11*
                    "$sc/Proton 11.0"
                    "$sc/Proton 10.0"
                )
                ;;
        esac
    done < <(steam_roots)

    for p in "${candidates[@]:-}"; do
        if [[ -d "$p" && -f "$p/proton" ]]; then
            printf '%s\n' "$p"
            return 0
        fi
    done

    while IFS= read -r root; do
        for p in "$root/steamapps/common"/Proton* "$root/compatibilitytools.d"/*Proton*; do
            if [[ -d "$p" && -f "$p/proton" ]]; then
                printf '%s\n' "$p"
                return 0
            fi
        done
    done < <(steam_roots)
    return 1
}

PROTON_DIR="$(discover_proton || true)"

# ----------------------------------------------------------------------------
# 3. Auto-detect Hardware (CPU, GPU Vendor, Resizable BAR, NTSync, Wayland)
# ----------------------------------------------------------------------------
PHYS_CORES=$(lscpu -p=CORE 2>/dev/null | grep -v '^#' | sort -u | wc -l || nproc)
LOG_CORES=$(nproc 2>/dev/null || echo "$PHYS_CORES")
VKD3D_THREADS=$(( LOG_CORES > 12 ? 12 : (LOG_CORES < 4 ? 4 : LOG_CORES) ))

GPU_VENDOR="unknown"
HAS_REBAR=0

if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi -L >/dev/null 2>&1; then
    GPU_VENDOR="nvidia"
    BAR1_MIB=$(nvidia-smi -q -d MEMORY 2>/dev/null | awk '/BAR1 Memory Usage/{f=1} f && /Total/ && !done{print $3; done=1}' || echo 0)
    if [[ "${BAR1_MIB:-0}" =~ ^[0-9]+$ ]] && (( BAR1_MIB >= 4096 )); then
        HAS_REBAR=1
    fi
elif grep -qi "0x1002" /sys/class/drm/card*/device/vendor 2>/dev/null; then
    GPU_VENDOR="amd"
    # Check AMD Smart Access Memory / ReBAR (VRAM visible >= 4 GiB)
    for vis in /sys/class/drm/card*/device/mem_info_vis_vram_total; do
        if [[ -r "$vis" ]]; then
            vbytes=$(cat "$vis" 2>/dev/null || echo 0)
            if (( vbytes >= 4294967296 )); then HAS_REBAR=1; fi
        fi
    done
elif grep -qi "0x8086" /sys/class/drm/card*/device/vendor 2>/dev/null; then
    GPU_VENDOR="intel"
fi

HAS_NTSYNC=0
[[ -e /dev/ntsync ]] && HAS_NTSYNC=1

USE_WAYLAND=0
if [[ "$DISPLAY_MODE" == "wayland" ]] || [[ "$DISPLAY_MODE" == "auto" && -n "${WAYLAND_DISPLAY:-}" ]]; then
    USE_WAYLAND=1
fi

# ----------------------------------------------------------------------------
# 4. Build Optimal Environment Variables for Detected Hardware
# ----------------------------------------------------------------------------
ENV_LIST=()
ENV_LIST+=("PROTON_LOG=0")
ENV_LIST+=("WINEDEBUG=-all")
ENV_LIST+=("WINE_LARGE_ADDRESS_AWARE=1")
ENV_LIST+=("STAGING_SHARED_MEMORY=1")
ENV_LIST+=("VKD3D_WORKER_THREAD_COUNT=$VKD3D_THREADS")
ENV_LIST+=("VKD3D_SHADER_CACHE_PATH=$CACHE_DIR/vkd3d")
ENV_LIST+=("VKD3D_DEBUG=err")
ENV_LIST+=("VKD3D_LOG_FILE=$CACHE_DIR/vkd3d_errors.log")
ENV_LIST+=("DXVK_STATE_CACHE_PATH=$CACHE_DIR/dxvk")
ENV_LIST+=("PROTON_LOCAL_SHADER_CACHE=1")
# Universal VP9/WebM cutscene black-screen fix across all GPUs (forces reliable software decode in winegstreamer)
ENV_LIST+=("GST_PLUGIN_FEATURE_RANK=nvvp9dec:NONE,vulkanvp9dec:NONE,vaapivp9dec:NONE,vaapidecodebin:NONE,nvav1dec:NONE,nvh264dec:NONE,nvh265dec:NONE,avdec_vp9:MAX,vp9dec:PRIMARY")

if [[ "$HAS_NTSYNC" -eq 1 && "$NO_NTSYNC" -eq 0 ]]; then
    ENV_LIST+=("PROTON_USE_NTSYNC=1")
else
    ENV_LIST+=("PROTON_NO_NTSYNC=1")
    ENV_LIST+=("WINEFSYNC=1")
    ENV_LIST+=("WINEESYNC=1")
fi

# VKD3D-Proton UPLOAD heap policy:
# On NVIDIA GPUs, no_upload_hvv avoids putting DX12 UPLOAD heaps (Katana's TS_BINDLESS_UP) into uncached PCIe BAR1 WC memory.
if [[ "$GPU_VENDOR" == "nvidia" ]]; then
    if [[ "$VKD3D_REBAR" == "on" ]]; then
        VKD3D_CFG="upload_hvv"
    else
        VKD3D_CFG="no_upload_hvv"
    fi
    [[ "$NO_DESC_HEAP" -eq 1 ]] && VKD3D_CFG="${VKD3D_CFG},no_descriptor_heap"
    ENV_LIST+=("VKD3D_CONFIG=$VKD3D_CFG")
    ENV_LIST+=("DXVK_CONFIG=dxvk.enableDescriptorHeap=False")
elif [[ "$VKD3D_REBAR" == "off" ]]; then
    ENV_LIST+=("VKD3D_CONFIG=no_upload_hvv")
elif [[ "$VKD3D_REBAR" == "on" ]] || [[ "$VKD3D_REBAR" == "auto" && "$GPU_VENDOR" == "amd" && "$HAS_REBAR" -eq 1 ]]; then
    ENV_LIST+=("VKD3D_CONFIG=upload_hvv")
fi

if [[ "$USE_WAYLAND" -eq 1 ]]; then
    ENV_LIST+=("PROTON_ENABLE_WAYLAND=1")
    if [[ "$USE_HDR" -eq 1 ]]; then
        ENV_LIST+=("PROTON_ENABLE_HDR=1")
    fi
fi

# Disable unused implicit Vulkan layers to cut init & per-frame overhead
ENV_LIST+=("ENABLE_VKBASALT=0")
ENV_LIST+=("DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1=1")
ENV_LIST+=("MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1")
if [[ "$USE_GAMESCOPE" -eq 0 ]]; then
    ENV_LIST+=("ENABLE_GAMESCOPE_WSI=0")
fi

# GPU-specific tuning, Vulkan ICD pinning & DLL overrides
if [[ "$GPU_VENDOR" == "nvidia" ]]; then
    if [[ -f /usr/share/vulkan/icd.d/nvidia_icd.json ]]; then
        ENV_LIST+=("VK_DRIVER_FILES=/usr/share/vulkan/icd.d/nvidia_icd.json")
    fi
    ENV_LIST+=("PROTON_ENABLE_NVAPI=1")
    ENV_LIST+=("PROTON_HIDE_NVIDIA_GPU=0")
    ENV_LIST+=("PROTON_ENABLE_NGX_UPDATER=1")
    ENV_LIST+=("__GL_THREADED_OPTIMIZATIONS=1")
    ENV_LIST+=("__GL_SHADER_DISK_CACHE=1")
    ENV_LIST+=("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP=1")
    ENV_LIST+=("__GL_SHADER_DISK_CACHE_SIZE=10737418240")
    ENV_LIST+=("__GL_SHADER_DISK_CACHE_PATH=$CACHE_DIR/gl")
    ENV_LIST+=("DISABLE_LAYER_NV_OPTIMUS_1=1")
    if [[ "$USE_DLSS_FG" -eq 1 ]]; then
        DLL_OVERRIDES="dinput8,version,nvngx,nvngx_dlss,nvngx_dlssg,sl.interposer,sl.common,sl.dlss,sl.dlss_g,sl.pcl,sl.reflex=n,b"
    else
        DLL_OVERRIDES="dinput8,version,nvngx,nvngx_dlss,sl.interposer,sl.common,sl.dlss,sl.pcl,sl.reflex=n,b;sl.dlss_g,nvngx_dlssg=d"
    fi
elif [[ "$GPU_VENDOR" == "amd" ]]; then
    if [[ -f /usr/share/vulkan/icd.d/radeon_icd.json ]]; then
        ENV_LIST+=("VK_DRIVER_FILES=/usr/share/vulkan/icd.d/radeon_icd.json")
    fi
    ENV_LIST+=("RADV_PERFTEST=gpl")
    ENV_LIST+=("MESA_SHADER_CACHE_MAX_SIZE=10G")
    ENV_LIST+=("MESA_SHADER_CACHE_DIR=$CACHE_DIR/mesa")
    DLL_OVERRIDES="dinput8,version=n,b;nvngx,nvngx_dlss,nvngx_dlssg,sl.dlss,sl.dlss_g=d"
elif [[ "$GPU_VENDOR" == "intel" ]]; then
    if [[ -f /usr/share/vulkan/icd.d/intel_icd.json ]]; then
        ENV_LIST+=("VK_DRIVER_FILES=/usr/share/vulkan/icd.d/intel_icd.json")
    fi
    ENV_LIST+=("MESA_SHADER_CACHE_MAX_SIZE=10G")
    ENV_LIST+=("MESA_SHADER_CACHE_DIR=$CACHE_DIR/mesa")
    DLL_OVERRIDES="dinput8,version=n,b;nvngx,nvngx_dlss,nvngx_dlssg,sl.dlss,sl.dlss_g=d"
else
    DLL_OVERRIDES="dinput8,version=n,b"
fi

# Expose game mount and external NVMe/mod symlinks inside Pressure Vessel (/dev/shm is auto-shared)
GAME_MOUNT=""
if [[ -n "$GAME_DIR" && -d "$GAME_DIR" ]]; then
    GAME_MOUNT=$(df -P "$GAME_DIR" | awk 'NR==2{print $6}')
fi
PV_RW_PATHS=()
if [[ -n "$GAME_MOUNT" && "$GAME_MOUNT" != "/" && "$GAME_MOUNT" != "/home" && "$GAME_MOUNT" != "$HOME" ]]; then
    PV_RW_PATHS+=("$GAME_MOUNT")
fi
PV_RW_STR=$(IFS=:; echo "${PV_RW_PATHS[*]}")
if [[ -n "$PV_RW_STR" ]]; then
    ENV_LIST+=("PRESSURE_VESSEL_FILESYSTEMS_RW=$PV_RW_STR")
fi

PV_RO_PATHS=()
[[ -d "$HOME/Games/_Mods" ]] && PV_RO_PATHS+=("$HOME/Games/_Mods")
if [[ -d "$HOME/Games/aot3-nvme-cache" ]]; then
    PV_RO_PATHS+=("$HOME/Games/aot3-nvme-cache")
    if [[ -n "$GAME_DIR" && "$GAME_DIR" != "$HOME"* ]]; then
        ENV_LIST+=("AOT3_NVME_CACHE=$HOME/Games/aot3-nvme-cache")
    fi
fi
# If asset/mr is symlinked to a secondary drive mount, expose that mount read-only inside Pressure Vessel
if [[ -n "$GAME_DIR" && -L "$GAME_DIR/asset/mr" ]]; then
    MR_REAL=$(readlink -f "$GAME_DIR/asset/mr" 2>/dev/null || true)
    if [[ -n "$MR_REAL" && -d "$MR_REAL" ]]; then
        MR_MOUNT=$(df -P "$MR_REAL" | awk 'NR==2{print $6}')
        if [[ -n "$MR_MOUNT" && "$MR_MOUNT" != "/" && "$MR_MOUNT" != "$HOME" && "$MR_MOUNT" != "$GAME_MOUNT" ]]; then
            PV_RO_PATHS+=("$MR_MOUNT")
        fi
    fi
fi
PV_RO_STR=$(IFS=:; echo "${PV_RO_PATHS[*]}")
if [[ -n "$PV_RO_STR" ]]; then
    ENV_LIST+=("PRESSURE_VESSEL_FILESYSTEMS_RO=$PV_RO_STR")
fi

COMPAT_MOUNTS=()
[[ -n "$PV_RW_STR" ]] && COMPAT_MOUNTS+=("$PV_RW_STR")
[[ -n "$PV_RO_STR" ]] && COMPAT_MOUNTS+=("$PV_RO_STR")
COMPAT_STR=$(IFS=:; echo "${COMPAT_MOUNTS[*]}")
if [[ -n "$COMPAT_STR" ]]; then
    ENV_LIST+=("STEAM_COMPAT_MOUNTS=$COMPAT_STR")
fi

# Print Steam Launch Options mode (for users launching directly inside Steam / Steam Deck)
if [[ "$PRINT_STEAM_OPTS" -eq 1 ]]; then
    WRAP_PREFIX=""
    if command -v game-performance >/dev/null 2>&1; then
        WRAP_PREFIX="game-performance "
    elif command -v gamemoderun >/dev/null 2>&1; then
        WRAP_PREFIX="gamemoderun "
    fi
    printf '%s ' "${ENV_LIST[@]}"
    printf 'WINEDLLOVERRIDES="%s" %s%%command%%\n' "$DLL_OVERRIDES" "$WRAP_PREFIX"
    exit 0
fi

if [[ -z "$PROTON_DIR" ]]; then
    echo "Error: No Proton installation found. Set AOT3_PROTON_DIR." >&2
    exit 1
fi

mkdir -p "$CACHE_DIR/vkd3d" "$CACHE_DIR/dxvk" "$CACHE_DIR/gl" "$CACHE_DIR/mesa" "$PREFIX_DIR"

# Export computed env vars
for kv in "${ENV_LIST[@]}"; do
    export "${kv?}"
done
export WINEDLLOVERRIDES="$DLL_OVERRIDES"
export GAMEID="umu-aot3"
export STORE="none"
export PROTONPATH="$PROTON_DIR"
export WINEPREFIX="$PREFIX_DIR"

if [[ "$DISABLE_PLUGIN" -eq 1 ]]; then
    export AOT3_PORT_DISABLE=1
fi
if [[ "$USE_MANGOHUD" -eq 1 ]]; then
    export MANGOHUD=1
else
    export MANGOHUD=0
fi

# ----------------------------------------------------------------------------
# 5. Start Native Linux aot3-io-daemon (Predictive Prefetch + Telemetry)
# ----------------------------------------------------------------------------
DAEMON_BIN=""
if [[ -x "$SCRIPT_DIR/build/aot3-io-daemon" ]]; then
    DAEMON_BIN="$SCRIPT_DIR/build/aot3-io-daemon"
elif [[ -x "$SCRIPT_DIR/bin/aot3-io-daemon" ]]; then
    DAEMON_BIN="$SCRIPT_DIR/bin/aot3-io-daemon"
fi

DAEMON_PID=""
cleanup() {
    if [[ -n "$DAEMON_PID" ]]; then
        kill -TERM "$DAEMON_PID" 2>/dev/null || true
        wait "$DAEMON_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

if [[ "$USE_DAEMON" -eq 1 && -n "$DAEMON_BIN" ]]; then
    "$DAEMON_BIN" --game-dir "$GAME_DIR" --cache-dir "$CACHE_DIR" &
    DAEMON_PID=$!
    # Brief pause so /dev/shm/aot3_linux_ipc.bin is ready before AOT3.exe EarlyLoad runs
    sleep 0.15
fi

echo "[thunder-spear] Hardware: GPU=$GPU_VENDOR ReBAR=$HAS_REBAR Cores=$PHYS_CORES NTSync=$HAS_NTSYNC Wayland=$USE_WAYLAND"
echo "[thunder-spear] Proton  : $PROTON_DIR"
echo "[thunder-spear] Prefix  : $PREFIX_DIR"
echo "[thunder-spear] GameDir : $GAME_DIR"

cd "$GAME_DIR"

CMD=(umu-run "$EXE_PATH" "${GAME_ARGS[@]}")
if [[ "$USE_GAMESCOPE" -eq 1 ]] && command -v gamescope >/dev/null 2>&1; then
    GS_OPTS=(-f --adaptive-sync)
    [[ "$USE_HDR" -eq 1 ]] && GS_OPTS+=(--hdr-enabled)
    CMD=(gamescope "${GS_OPTS[@]}" -- "${CMD[@]}")
fi

if command -v game-performance >/dev/null 2>&1; then
    game-performance "${CMD[@]}"
elif command -v gamemoderun >/dev/null 2>&1; then
    gamemoderun "${CMD[@]}"
else
    "${CMD[@]}"
fi
