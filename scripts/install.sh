#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
# Thunder Spear (Attack on Titan 3 Linux) — Universal Installer
# Supports both AOT3 Mod Loader (plugins/aot3_linux_port.dll, default)
# and Ultimate ASI Loader (scripts/aot3_linux_port.asi via --asi).
# ============================================================================

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=common_discovery.sh
source "$PROJECT_DIR/scripts/common_discovery.sh"

LOADER_MODE="plugin"   # plugin (plugins/*.dll) | asi (scripts/*.asi)
INSTALL_DESKTOP=1

for arg in "$@"; do
    case "$arg" in
        --asi)        LOADER_MODE="asi" ;;
        --plugin)     LOADER_MODE="plugin" ;;
        --no-desktop) INSTALL_DESKTOP=0 ;;
        --help|-h)
            cat <<EOF
Usage: $0 [--plugin | --asi] [--no-desktop]
  --plugin      Install to <GameDir>/plugins/aot3_linux_port.dll (AOT3 Mod Loader, default)
  --asi         Install to <GameDir>/scripts/aot3_linux_port.asi (Ultimate ASI Loader)
  --no-desktop  Skip creating ~/.local/share/applications/aot3-native.desktop
EOF
            exit 0
            ;;
    esac
done

GAME_DIR="$(aot3_discover_game_dir || true)"
if [[ -z "$GAME_DIR" || ! -f "$GAME_DIR/AOT3.exe" ]]; then
    echo "Error: Could not locate AOT3.exe automatically." >&2
    echo "Run with: AOT3_GAME_DIR=\"/path/to/Attack on Titan 3\" $0" >&2
    exit 1
fi

# Locate built plugin (supports both repo layout and release bundle layout)
if [[ -f "$PROJECT_DIR/build/aot3_linux_port.dll" ]]; then
    DLL_SRC="$PROJECT_DIR/build/aot3_linux_port.dll"
elif [[ -f "$PROJECT_DIR/plugins/aot3_linux_port.dll" ]]; then
    DLL_SRC="$PROJECT_DIR/plugins/aot3_linux_port.dll"
else
    echo "Error: aot3_linux_port.dll not found. Run 'make' first (or use a release archive)." >&2
    exit 1
fi

INI_SRC="$PROJECT_DIR/plugins/aot3_linux_port.ini"
chmod +x "$PROJECT_DIR/aot3-native.sh" "$PROJECT_DIR/scripts/"*.sh

if [[ "$LOADER_MODE" == "asi" ]]; then
    TARGET_SUBDIR="$GAME_DIR/scripts"
    BIN_DST="$TARGET_SUBDIR/aot3_linux_port.asi"
    INI_DST="$TARGET_SUBDIR/aot3_linux_port.ini"
    # Prevent duplicate loading if switching from plugins/ to scripts/
    rm -f "$GAME_DIR/plugins/aot3_linux_port.dll"
else
    TARGET_SUBDIR="$GAME_DIR/plugins"
    BIN_DST="$TARGET_SUBDIR/aot3_linux_port.dll"
    INI_DST="$TARGET_SUBDIR/aot3_linux_port.ini"
    # Prevent duplicate loading if switching from scripts/ to plugins/
    rm -f "$GAME_DIR/scripts/aot3_linux_port.asi"
fi

mkdir -p "$TARGET_SUBDIR"
cp -f "$DLL_SRC" "$BIN_DST"
if [[ ! -f "$INI_DST" ]]; then
    cp -f "$INI_SRC" "$INI_DST"
    echo "Installed config: $INI_DST"
else
    echo "Preserved existing config: $INI_DST (reference defaults at $INI_SRC)"
fi
echo "Installed plugin ($LOADER_MODE mode): $BIN_DST"

# Clean up legacy v1 late-loading .asi to prevent duplicate hooks
for legacy in \
    "$GAME_DIR/scripts/aot3_linux_fastload.asi" \
    "$GAME_DIR/scripts/aot3_engine_tweaks.ini"; do
    if [[ -f "$legacy" ]]; then
        rm -f "$legacy"
        echo "Removed legacy v1 file: $legacy"
    fi
done

if [[ ! -f "$GAME_DIR/dinput8.dll" && ! -f "$GAME_DIR/version.dll" ]]; then
    echo ""
    echo "[NOTE] No dinput8.dll / version.dll mod loader detected in $GAME_DIR yet."
    echo "       Install AOT3 Mod Loader (recommended for plugins/*.dll EarlyLoad)"
    echo "       or Ultimate ASI Loader dinput8.dll (use './scripts/install.sh --asi')."
fi

if [[ "$INSTALL_DESKTOP" -eq 1 ]]; then
    DESKTOP_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
    mkdir -p "$DESKTOP_DIR"
    cat > "$DESKTOP_DIR/aot3-native.desktop" <<EOF
[Desktop Entry]
Name=Attack on Titan 3 (Thunder Spear)
Comment=Launch Attack on Titan 3 with Thunder Spear Katana Engine Linux optimizations and predictive I/O
Exec=$PROJECT_DIR/aot3-native.sh
Path=$GAME_DIR
Terminal=false
Type=Application
Categories=Game;
EOF
    echo "Updated desktop shortcut: $DESKTOP_DIR/aot3-native.desktop"
fi
