#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
# Thunder Spear (Attack on Titan 3 Linux) — Universal System & Performance Doctor
# ============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=common_discovery.sh
source "$SCRIPT_DIR/scripts/common_discovery.sh"
GAME_DIR="$(aot3_discover_game_dir || printf '%s' "${AOT3_GAME_DIR:-}")"

echo "=================================================================="
echo "  Thunder Spear (Attack on Titan 3) — Linux Hardware & OS Doctor"
echo "=================================================================="

# 1. CPU & Kernel
CPU_MODEL=$(lscpu | awk -F: '/Model name/ && !done{gsub(/^[ \t]+/,"",$2); print $2; done=1}')
PHYS_CORES=$(lscpu -p=CORE | grep -v '^#' | sort -u | wc -l)
LOG_CORES=$(nproc)
KERNEL=$(uname -r)
echo "[CPU]     $CPU_MODEL (${PHYS_CORES}P / ${LOG_CORES}T)"
echo "[Kernel]  $KERNEL"

# 2. RAM
MEM_TOTAL=$(free -h | awk '/Mem:/{print $2}')
MEM_AVAIL=$(free -h | awk '/Mem:/{print $7}')
echo "[RAM]     Total: $MEM_TOTAL | Available: $MEM_AVAIL"

# 3. GPU & Resizable BAR
if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi -L >/dev/null 2>&1; then
    GPU_NAME=$(nvidia-smi --query-gpu=name,driver_version --format=csv,noheader | head -n 1 || true)
    BAR1=$(nvidia-smi -q -d MEMORY 2>/dev/null | awk '/BAR1 Memory Usage/{f=1} f && /Total/ && !done{print $3 " " $4; done=1}')
    echo "[GPU]     NVIDIA $GPU_NAME | BAR1(ReBAR): ${BAR1:-unknown}"
elif lspci 2>/dev/null | grep -qi "VGA.*AMD"; then
    GPU_NAME=$(lspci | grep -i "VGA.*AMD" | head -n 1)
    echo "[GPU]     AMD $GPU_NAME"
elif lspci 2>/dev/null | grep -qi "VGA.*Intel"; then
    GPU_NAME=$(lspci | grep -i "VGA.*Intel" | head -n 1)
    echo "[GPU]     Intel $GPU_NAME"
else
    echo "[GPU]     Unknown / undetected"
fi

# 4. Display, Kernel Sync, & Horizontal OS Audit
echo "[Display] Session=${XDG_SESSION_TYPE:-unknown} Wayland=${WAYLAND_DISPLAY:-none}"
if [[ -e /dev/ntsync ]]; then
    echo "[NTSync]  ACTIVE (/dev/ntsync present — optimal Wine/Proton sync)"
else
    echo "[NTSync]  NOT FOUND (will fall back to fsync/esync)"
fi
GOV=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown)
EPP=$(cat /sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference 2>/dev/null || echo unknown)
SCX=$(cat /sys/kernel/sched_ext/root/ops 2>/dev/null || echo "default-EEVDF")
SPLIT_LOCK=$(sysctl -n kernel.split_lock_mitigate 2>/dev/null || echo unknown)
MAP_COUNT=$(sysctl -n vm.max_map_count 2>/dev/null || echo unknown)
ICD_COUNT=$(ls -1 /usr/share/vulkan/icd.d/*.json 2>/dev/null | wc -l || echo 0)
LAYER_COUNT=$(ls -1 /usr/share/vulkan/implicit_layer.d/*.json 2>/dev/null | wc -l || echo 0)
echo "[Audit]   Governor=$GOV EPP=$EPP Scheduler=$SCX SplitLockMitigate=$SPLIT_LOCK MaxMapCount=$MAP_COUNT"
echo "[Vulkan]  ICDs=$ICD_COUNT ImplicitLayers=$LAYER_COUNT (aot3-native.sh pins vendor ICD & disables unused layers)"
if [[ -d "$HOME/Games/aot3-nvme-cache" && "$(df -T "$HOME/Games/aot3-nvme-cache" | awk 'NR==2{print $2}')" == "btrfs" ]]; then
    BTRFS_COMP=$(btrfs property get "$HOME/Games/aot3-nvme-cache" compression 2>/dev/null | awk -F= '{print $2}' || echo default)
    echo "[NVMe-FS] Btrfs compression on aot3-nvme-cache: ${BTRFS_COMP:-default (recommended: none)}"
fi

# 5. Game Storage & Filesystem Check
if [[ -d "$GAME_DIR" ]]; then
    FS_TYPE=$(df -T "$GAME_DIR" | awk 'NR==2{print $2}')
    FS_DEV=$(df -T "$GAME_DIR" | awk 'NR==2{print $1}')
    echo "[GameDir] $GAME_DIR"
    echo "[Storage] Device=$FS_DEV Filesystem=$FS_TYPE"
    if [[ "$FS_TYPE" == "fuseblk" ]]; then
        echo "  [WARN]  Running on userspace ntfs-3g (fuseblk) — MAJOR load-time bottleneck!"
        if grep -qw ntfs3 /proc/filesystems || modinfo ntfs3 >/dev/null 2>&1; then
            echo "  [FIX]   In-kernel 'ntfs3' IS available! Run: sudo $SCRIPT_DIR/scripts/migrate_ntfs3.sh --dry-run"
        fi
    fi

    # Check NVMe staging status
    for sub in shader archive mr; do
        if [[ -L "$GAME_DIR/asset/$sub" ]]; then
            echo "  [NVMe]  asset/$sub -> $(readlink -f "$GAME_DIR/asset/$sub")"
        else
            echo "  [Disk]  asset/$sub (not NVMe-staged)"
        fi
    done
    if [[ -d "$GAME_DIR/asset/fdata/release" ]]; then
        LINKED_FDATA=$(find "$GAME_DIR/asset/fdata/release" -maxdepth 1 -type l | wc -l)
        TOTAL_FDATA=$(find "$GAME_DIR/asset/fdata/release" -maxdepth 1 -name "*.fdata" | wc -l)
        echo "  [FData] $LINKED_FDATA / $TOTAL_FDATA .fdata files staged on NVMe"
    fi
else
    echo "[GameDir] NOT FOUND at $GAME_DIR"
fi

# 6. Mod Plugin Status
echo ""
echo "[Plugins]"
if [[ -f "$GAME_DIR/plugins/aot3_linux_port.dll" ]]; then
    echo "  OK: plugins/aot3_linux_port.dll installed (AOT3 Mod Loader EarlyLoad)"
elif [[ -f "$GAME_DIR/scripts/aot3_linux_port.asi" ]]; then
    echo "  OK: scripts/aot3_linux_port.asi installed (Ultimate ASI Loader)"
else
    echo "  MISSING: plugin not installed (run ./scripts/install.sh or ./scripts/install.sh --asi)"
fi
if [[ -f "$GAME_DIR/scripts/aot3_linux_fastload.asi" ]]; then
    echo "  WARN: Legacy scripts/aot3_linux_fastload.asi still present (run ./scripts/install.sh to remove)"
fi

# 7. Tailored Steam Launch Options
echo ""
echo "[Recommended Steam Launch Options for This Hardware]"
"$SCRIPT_DIR/aot3-native.sh" --print-steam-launch-options
echo "=================================================================="
