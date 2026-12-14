#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
# Thunder Spear (Attack on Titan 3 Linux) — Clean Uninstaller
# Removes plugin binaries, runtime logs, and desktop shortcut cleanly.
# ============================================================================

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=common_discovery.sh
source "$PROJECT_DIR/scripts/common_discovery.sh"

KEEP_CONFIG=0
for arg in "$@"; do
    case "$arg" in
        --keep-config) KEEP_CONFIG=1 ;;
        --help|-h)
            echo "Usage: $0 [--keep-config]"
            exit 0
            ;;
    esac
done

GAME_DIR="$(aot3_discover_game_dir || printf '%s' "${AOT3_GAME_DIR:-}")"

if [[ -n "$GAME_DIR" && -d "$GAME_DIR" ]]; then
    if pgrep -fi "AOT3\.exe" >/dev/null 2>&1; then
        echo "Error: AOT3.exe is currently running. Close the game before uninstalling." >&2
        exit 1
    fi

    targets=(
        "$GAME_DIR/plugins/aot3_linux_port.dll"
        "$GAME_DIR/scripts/aot3_linux_port.asi"
        "$GAME_DIR/aot3_linux_port.log"
        "$GAME_DIR/aot3_linux_port.status.json"
    )
    if [[ "$KEEP_CONFIG" -eq 0 ]]; then
        targets+=(
            "$GAME_DIR/plugins/aot3_linux_port.ini"
            "$GAME_DIR/scripts/aot3_linux_port.ini"
            "$GAME_DIR/aot3_linux_port.ini"
        )
    fi

    for f in "${targets[@]}"; do
        if [[ -f "$f" ]]; then
            rm -f "$f"
            echo "Removed: $f"
        fi
    done
else
    echo "Warning: Game directory not found (set AOT3_GAME_DIR to remove files from game folder)." >&2
fi

DESKTOP_FILE="${XDG_DATA_HOME:-$HOME/.local/share}/applications/aot3-native.desktop"
if [[ -f "$DESKTOP_FILE" ]]; then
    rm -f "$DESKTOP_FILE"
    echo "Removed desktop entry: $DESKTOP_FILE"
fi

rm -f /dev/shm/aot3_linux_ipc.bin 2>/dev/null || true
echo "Uninstall complete. (If you used scripts/stage_nvme_assets.sh, run './scripts/stage_nvme_assets.sh --revert' first to restore staged folders.)"
