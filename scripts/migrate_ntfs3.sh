#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
# Safe ntfs-3g (fuseblk) -> In-Kernel ntfs3 Migration Helper
# Eliminates userspace FUSE context switches on NTFS game drives (3x-10x faster I/O).
# Handles dirty NTFS volumes via ntfsfix -d and auto-reverts on mount failure.
# ============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=common_discovery.sh
source "$SCRIPT_DIR/scripts/common_discovery.sh"
GAME_DIR="$(aot3_discover_game_dir || printf '%s' "${AOT3_GAME_DIR:-}")"
MOUNT_PT="${AOT3_MOUNT_PT:-}"
DRY_RUN=0
REVERT=0

for arg in "$@"; do
    case "$arg" in
        --dry-run) DRY_RUN=1 ;;
        --revert)  REVERT=1 ;;
        --help|-h)
            echo "Usage: sudo $0 [--dry-run | --revert]"
            exit 0
            ;;
    esac
done

if [[ -n "$GAME_DIR" && -d "$GAME_DIR" ]]; then
    MOUNT_PT=$(df -P "$GAME_DIR" | awk 'NR==2{print $6}')
fi
if [[ -z "$MOUNT_PT" ]]; then
    echo "Error: Could not determine target mount point. Set AOT3_MOUNT_PT=/mnt/your-drive or AOT3_GAME_DIR." >&2
    exit 1
fi
BACKUP="/etc/fstab.aot3-ntfs3.bak"

if [[ "$REVERT" -eq 1 ]]; then
    if [[ ! -f "$BACKUP" ]]; then
        echo "Error: Backup $BACKUP not found." >&2
        exit 1
    fi
    if [[ "$EUID" -ne 0 ]]; then
        echo "Run with sudo to revert /etc/fstab: sudo $0 --revert" >&2
        exit 1
    fi
    cp "$BACKUP" /etc/fstab
    systemctl daemon-reload 2>/dev/null || true
    umount "$MOUNT_PT" 2>/dev/null || true
    mount "$MOUNT_PT"
    echo "Reverted $MOUNT_PT to original /etc/fstab entry."
    df -T "$MOUNT_PT"
    exit 0
fi

# Check current mount state
IS_MOUNTED=0
FS_TYPE=""
if mountpoint -q "$MOUNT_PT" 2>/dev/null; then
    IS_MOUNTED=1
    FS_TYPE=$(df -T "$MOUNT_PT" | awk 'NR==2{print $2}')
fi

if [[ "$IS_MOUNTED" -eq 1 && "$FS_TYPE" == "ntfs3" ]]; then
    echo "Already mounted with in-kernel ntfs3 at $MOUNT_PT! Nothing to do."
    df -T "$MOUNT_PT"
    exit 0
fi

if [[ "$IS_MOUNTED" -eq 1 && "$FS_TYPE" != "fuseblk" ]]; then
    echo "$MOUNT_PT is using '$FS_TYPE' (not ntfs-3g/fuseblk). No migration needed."
    exit 0
fi

if ! grep -qw ntfs3 /proc/filesystems && ! modinfo ntfs3 >/dev/null 2>&1; then
    echo "Error: Kernel does not include the ntfs3 driver." >&2
    exit 1
fi

FSTAB_LINE=$(grep -E "^[^#].*[[:space:]]${MOUNT_PT}[[:space:]]+(ntfs-3g|ntfs3)\b" /etc/fstab | head -n 1 || true)
if [[ -z "$FSTAB_LINE" ]]; then
    echo "Could not find an ntfs-3g or ntfs3 entry for $MOUNT_PT in /etc/fstab." >&2
    exit 1
fi

UUID_OR_DEV=$(awk '{print $1}' <<< "$FSTAB_LINE")
DEV_PATH="$UUID_OR_DEV"
if [[ "$UUID_OR_DEV" == UUID=* ]]; then
    DEV_PATH=$(blkid -U "${UUID_OR_DEV#UUID=}" 2>/dev/null || true)
fi

UID_VAL=$(id -u "${SUDO_USER:-$USER}")
GID_VAL=$(id -g "${SUDO_USER:-$USER}")
NEW_LINE="$UUID_OR_DEV  $MOUNT_PT  ntfs3  uid=$UID_VAL,gid=$GID_VAL,rw,noatime,prealloc,iocharset=utf8,nofail  0 0"

echo "Target mount: $MOUNT_PT (device: ${DEV_PATH:-$UUID_OR_DEV})"
echo "  Current /etc/fstab : $FSTAB_LINE"
echo "  Proposed /etc/fstab: $NEW_LINE"

if [[ "$DRY_RUN" -eq 1 || "$EUID" -ne 0 ]]; then
    echo ""
    echo "[DRY-RUN] No changes made. To apply (ensure AOT3.exe is closed):"
    echo "  sudo $0"
    exit 0
fi

if pgrep -fi "AOT3\.exe" >/dev/null 2>&1; then
    echo "Error: AOT3.exe is running. Close the game before remounting $MOUNT_PT." >&2
    exit 1
fi

cp -n /etc/fstab "$BACKUP"

python3 - "$MOUNT_PT" "$NEW_LINE" <<'PY'
import sys, re
mount_pt, new_line = sys.argv[1], sys.argv[2]
with open("/etc/fstab", "r") as f:
    lines = f.readlines()
out = []
replaced = False
for line in lines:
    if not replaced and re.search(rf"\s+{re.escape(mount_pt)}\s+(ntfs-3g|ntfs3)\b", line) and not line.lstrip().startswith("#"):
        out.append(new_line + "\n")
        replaced = True
    else:
        out.append(line)
assert replaced, "Failed to locate fstab line"
with open("/etc/fstab", "w") as f:
    f.writelines(out)
PY

modprobe ntfs3
systemctl daemon-reload 2>/dev/null || true

if mountpoint -q "$MOUNT_PT" 2>/dev/null; then
    if ! umount "$MOUNT_PT"; then
        echo "Error: Could not unmount $MOUNT_PT (busy). Restoring /etc/fstab backup." >&2
        cp "$BACKUP" /etc/fstab
        systemctl daemon-reload 2>/dev/null || true
        exit 1
    fi
fi

# Try mounting with ntfs3; if dirty flag blocks mount, clear it safely with ntfsfix -d and retry
if ! mount "$MOUNT_PT"; then
    if [[ -n "$DEV_PATH" && -b "$DEV_PATH" ]] && command -v ntfsfix >/dev/null 2>&1; then
        echo "[migrate_ntfs3] Initial ntfs3 mount failed (likely NTFS dirty flag). Running ntfsfix -d $DEV_PATH..."
        ntfsfix -d "$DEV_PATH" || true
        if mount "$MOUNT_PT"; then
            echo "SUCCESS: $MOUNT_PT is now mounted with kernel-space ntfs3!"
            df -T "$MOUNT_PT"
            exit 0
        fi
    fi

    echo "Error: ntfs3 mount failed. Auto-reverting /etc/fstab and remounting with ntfs-3g..." >&2
    cp "$BACKUP" /etc/fstab
    systemctl daemon-reload 2>/dev/null || true
    mount "$MOUNT_PT" || true
    exit 1
fi

echo "SUCCESS: $MOUNT_PT is now mounted with kernel-space ntfs3!"
df -T "$MOUNT_PT"
