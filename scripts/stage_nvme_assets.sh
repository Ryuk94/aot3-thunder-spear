#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
# AOT3 Adaptive NVMe Asset Tiering Tool (v1.3.0)
# Moves game data off SATA/NTFS onto NVMe Btrfs/ext4 with clean --revert.
#
# Tiers:
#   --tier=small    (~2.3 GiB)  : shader + archive + 1,021 .fdata <= 16 MiB
#   --tier=ultra    (~15.8 GiB) : shader + archive + 1,186 .fdata <= 64 MiB + fdata/release/data (8.5 GiB)
#   --tier=max-load (~98.5 GiB) : 100% of shader + archive + fdata/release (ALL 1,381 .fdata + system.rdb + data/)
#                                 on NVMe as ONE directory symlink (ZERO ntfs-3g FUSE touched during loading!),
#                                 while moving 21 GiB slow 30fps WebM cutscenes (asset/mr) back to SATA to save NVMe!
#   --tier=full     (~119 GiB)  : max-load + asset/mr on NVMe
# ============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=common_discovery.sh
source "$SCRIPT_DIR/scripts/common_discovery.sh"
GAME_DIR="$(aot3_discover_game_dir || printf '%s' "${AOT3_GAME_DIR:-}")"
if [[ -z "$GAME_DIR" || ! -f "$GAME_DIR/AOT3.exe" ]]; then
    echo "Error: Could not find AOT3.exe. Set AOT3_GAME_DIR=\"/path/to/Attack on Titan 3\"" >&2
    exit 1
fi
NVME_ROOT="${AOT3_NVME_CACHE:-$HOME/Games/aot3-nvme-cache}"
NVME_ASSET="$NVME_ROOT/asset"
BACKUP_ROOT="$GAME_DIR/_aot3_nvme_backups"
MANIFEST="$NVME_ROOT/fdata_stage_manifest.txt"

TIER="ultra"
REVERT=0

for arg in "$@"; do
    case "$arg" in
        --tier=small)    TIER="small" ;;
        --tier=ultra)    TIER="ultra" ;;
        --tier=max-load) TIER="max-load" ;;
        --tier=full)     TIER="full" ;;
        --revert)        REVERT=1 ;;
        --help|-h)
            echo "Usage: $0 [--tier=small|ultra|max-load|full] [--revert]"
            exit 0
            ;;
    esac
done

if pgrep -fi "AOT3\.exe" >/dev/null 2>&1; then
    echo "Error: AOT3.exe is currently running. Close the game first." >&2
    exit 1
fi

revert_mr_to_sata() {
    local target="$GAME_DIR/asset/mr"
    local backup="$GAME_DIR/asset/mr.ntfs-bak"
    if [[ -L "$target" && -d "$backup" ]]; then
        echo "[stage_nvme_assets] Moving 21 GiB WebM cutscenes (asset/mr) back to SATA to free NVMe space..."
        rm "$target"
        mv "$backup" "$target"
        rm -rf "$NVME_ASSET/mr"
        echo "  Freed 21 GiB on NVMe! Free space on $HOME: $(df -h "$HOME" | awk 'NR==2{print $4}')"
    fi
}

if [[ "$REVERT" -eq 1 ]]; then
    echo "[stage_nvme_assets] Reverting all NVMe symlinks..."
    REL_TGT="$GAME_DIR/asset/fdata/release"
    REL_BAK="$BACKUP_ROOT/fdata_release_full"
    if [[ -L "$REL_TGT" && -d "$REL_BAK" ]]; then
        rm "$REL_TGT"
        mv "$REL_BAK" "$REL_TGT"
        echo "  Restored full asset/fdata/release directory"
    fi
    DATA_TGT="$GAME_DIR/asset/fdata/release/data"
    DATA_BAK="$BACKUP_ROOT/fdata_release_data"
    if [[ -L "$DATA_TGT" && -d "$DATA_BAK" ]]; then
        rm "$DATA_TGT"
        mv "$DATA_BAK" "$DATA_TGT"
        echo "  Restored asset/fdata/release/data"
    fi
    if [[ -f "$MANIFEST" ]]; then
        while IFS= read -r fname; do
            [[ -z "$fname" ]] && continue
            src="$GAME_DIR/asset/fdata/release/$fname"
            bak1="$BACKUP_ROOT/fdata_release/$fname"
            bak2="$GAME_DIR/asset/fdata/release/${fname}.ntfs-bak"
            if [[ -L "$src" ]]; then
                if [[ -f "$bak1" ]]; then
                    rm "$src" && mv "$bak1" "$src"
                elif [[ -f "$bak2" ]]; then
                    rm "$src" && mv "$bak2" "$src"
                fi
            fi
        done < "$MANIFEST"
        rm -f "$MANIFEST"
        echo "  Restored staged .fdata files"
    fi
    for dir in shader archive mr; do
        target="$GAME_DIR/asset/$dir"
        backup="$GAME_DIR/asset/${dir}.ntfs-bak"
        if [[ -L "$target" && -d "$backup" ]]; then
            rm "$target"
            mv "$backup" "$target"
            echo "  Restored asset/$dir"
        fi
    done
    echo "Revert complete."
    exit 0
fi

mkdir -p "$NVME_ASSET" "$BACKUP_ROOT/fdata_release"

# Disable Btrfs transparent compression on the NVMe cache folder: .fdata (PDRK0000) packs are
# already compressed, so skipping zstd avoids wasted CPU overhead on reads and writes!
if [[ "$(df -T "$NVME_ROOT" | awk 'NR==2{print $2}')" == "btrfs" ]]; then
    command -v btrfs >/dev/null 2>&1 && btrfs property set "$NVME_ROOT" compression none 2>/dev/null || true
    command -v chattr >/dev/null 2>&1 && chattr +m "$NVME_ROOT" "$NVME_ASSET" 2>/dev/null || true
fi

stage_dir() {
    local dir="$1"
    local src="$GAME_DIR/asset/$dir"
    local dst="$NVME_ASSET/$dir"
    local bak="$GAME_DIR/asset/${dir}.ntfs-bak"

    if [[ -L "$src" ]]; then
        echo "[stage_nvme_assets] asset/$dir already NVMe-linked -> $(readlink -f "$src")"
        return 0
    fi
    if [[ ! -d "$src" ]]; then
        return 0
    fi
    echo "[stage_nvme_assets] Staging asset/$dir -> $dst..."
    mkdir -p "$dst"
    rsync -a --info=progress2 "$src/" "$dst/"
    mv "$src" "$bak"
    ln -s "$dst" "$src"
}

stage_dir "shader"
stage_dir "archive"

# For --tier=max-load, move 21 GiB slow WebM videos back to SATA so 100% of fdata/release fits on NVMe!
if [[ "$TIER" == "max-load" ]]; then
    revert_mr_to_sata
elif [[ "$TIER" == "full" ]]; then
    stage_dir "mr"
fi

# --tier=max-load or --tier=full: stage 100% of asset/fdata/release (including system.rdb + all 207 huge .fdata!)
if [[ "$TIER" == "max-load" || "$TIER" == "full" ]]; then
    REL_SRC="$GAME_DIR/asset/fdata/release"
    REL_DST="$NVME_ASSET/fdata/release"
    REL_BAK="$BACKUP_ROOT/fdata_release_full"

    if [[ -L "$REL_SRC" ]]; then
        echo "[stage_nvme_assets] asset/fdata/release is ALREADY 100% NVMe-linked -> $(readlink -f "$REL_SRC")"
        exit 0
    fi

    # Check free space on NVMe (require >= 15 GiB remaining after copying remaining real files)
    avail_bytes=$(df -PB1 "$HOME" | awk 'NR==2 {print $4}')
    need_bytes=$(python3 - "$REL_SRC" <<'PY'
import os, sys
d = sys.argv[1]
tot = 0
for name in os.listdir(d):
    p = os.path.join(d, name)
    if os.path.isfile(p) and not os.path.islink(p) and not name.endswith('.ntfs-bak'):
        tot += os.path.getsize(p)
print(tot)
PY
)
    min_remain=$((15 * 1024 * 1024 * 1024))
    if (( avail_bytes - need_bytes < min_remain )); then
        echo "Error: Not enough NVMe free space for --tier=$TIER (need $((need_bytes/1024/1024/1024)) GiB + 15 GiB margin, have $((avail_bytes/1024/1024/1024)) GiB)." >&2
        exit 1
    fi

    mkdir -p "$REL_DST"

    # First ensure data/ is in NVMe REL_DST/data
    if [[ -d "$REL_SRC/data" && ! -L "$REL_SRC/data" ]]; then
        echo "[stage_nvme_assets] Staging asset/fdata/release/data (8.5 GiB) -> NVMe..."
        mkdir -p "$REL_DST/data"
        rsync -a --info=progress2 "$REL_SRC/data/" "$REL_DST/data/"
    fi

    echo "[stage_nvme_assets] Copying ALL remaining .fdata + system.rdb ($((need_bytes/1024/1024/1024)) GiB) to NVMe..."
    # Copy only regular non-symlink, non-.ntfs-bak files (skipping already-staged symlinks!)
    rsync -a --no-links --exclude='*.ntfs-bak' --exclude='data' --info=progress2 "$REL_SRC/" "$REL_DST/"

    echo "[stage_nvme_assets] Switching asset/fdata/release to a SINGLE NVMe directory symlink (zero ntfs-3g FUSE!)..."
    mv "$REL_SRC" "$REL_BAK"
    ln -s "$REL_DST" "$REL_SRC"

    echo "[stage_nvme_assets] MAX-LOAD COMPLETE! 100% of game data loads directly from NVMe!"
    echo "  Free space remaining on $HOME: $(df -h "$HOME" | awk 'NR==2{print $4}')"
    exit 0
fi

# Standard --tier=small / --tier=ultra path
MIN_FREE_KB=$((35 * 1024 * 1024))
avail_kb=$(df -Pk "$HOME" | awk 'NR==2 {print $4}')
if (( avail_kb < MIN_FREE_KB )); then
    echo "Error: Less than 35 GiB free on $HOME ($((avail_kb / 1024 / 1024)) GiB available)." >&2
    exit 1
fi

if [[ "$TIER" == "ultra" ]]; then
    DATA_SRC="$GAME_DIR/asset/fdata/release/data"
    DATA_DST="$NVME_ASSET/fdata/release/data"
    DATA_BAK="$BACKUP_ROOT/fdata_release_data"
    if [[ -L "$DATA_SRC" ]]; then
        echo "[stage_nvme_assets] asset/fdata/release/data already NVMe-linked -> $(readlink -f "$DATA_SRC")"
    elif [[ -d "$DATA_SRC" ]]; then
        echo "[stage_nvme_assets] Staging asset/fdata/release/data (8.5 GiB) -> NVMe..."
        mkdir -p "$DATA_DST"
        rsync -a --info=progress2 "$DATA_SRC/" "$DATA_DST/"
        mv "$DATA_SRC" "$DATA_BAK"
        ln -s "$DATA_DST" "$DATA_SRC"
    fi
fi

MAX_FDATA_MB=64
[[ "$TIER" == "small" ]] && MAX_FDATA_MB=16
MAX_FDATA_BYTES=$((MAX_FDATA_MB * 1024 * 1024))

FDATA_SRC="$GAME_DIR/asset/fdata/release"
FDATA_DST="$NVME_ASSET/fdata/release"
FDATA_BAK_DIR="$BACKUP_ROOT/fdata_release"
mkdir -p "$FDATA_DST" "$FDATA_BAK_DIR"

python3 - "$FDATA_SRC" "$FDATA_DST" "$FDATA_BAK_DIR" "$MANIFEST" "$MAX_FDATA_BYTES" <<'PY'
import os, sys, shutil
src_dir, dst_dir, bak_dir, manifest_path, max_bytes = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5])
staged = set()
if os.path.exists(manifest_path):
    with open(manifest_path, "r") as f:
        staged = {line.strip() for line in f if line.strip()}
copied = already = cleaned_baks = total_bytes = 0
for name in sorted(os.listdir(src_dir)):
    if name.endswith(".fdata.ntfs-bak"):
        os.rename(os.path.join(src_dir, name), os.path.join(bak_dir, name[:-len(".ntfs-bak")]))
        cleaned_baks += 1
        continue
    if not name.endswith(".fdata"):
        continue
    src, dst, bak = os.path.join(src_dir, name), os.path.join(dst_dir, name), os.path.join(bak_dir, name)
    if os.path.islink(src):
        staged.add(name); already += 1; continue
    if not os.path.isfile(src): continue
    sz = os.path.getsize(src)
    if sz > max_bytes: continue
    shutil.copy2(src, dst); os.rename(src, bak); os.symlink(dst, src)
    staged.add(name); copied += 1; total_bytes += sz
with open(manifest_path, "w") as f:
    for name in sorted(staged): f.write(name + "\n")
print(f"  Staged {copied} new .fdata ({total_bytes / (1024*1024):.1f} MiB), {already} already on NVMe, relocated {cleaned_baks} .ntfs-bak backups.")
PY

echo "[stage_nvme_assets] Done! Free space remaining on $HOME: $(df -h "$HOME" | awk 'NR==2{print $4}')"
