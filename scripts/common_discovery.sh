#!/usr/bin/env bash
# Shared game & Steam library discovery helper for Attack on Titan 3 scripts.

aot3_steam_roots() {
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

aot3_steam_libraries() {
    local libs=()
    while IFS= read -r root; do
        libs+=("$root")
        local vdf="$root/steamapps/libraryfolders.vdf"
        if [[ -f "$vdf" ]]; then
            while IFS= read -r lib; do
                [[ -d "$lib" ]] && libs+=("$lib")
            done < <(grep -oP '"path"\s+"\K[^"]+' "$vdf" 2>/dev/null || true)
        fi
    done < <(aot3_steam_roots)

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

aot3_discover_game_dir() {
    if [[ -n "${AOT3_GAME_DIR:-}" && -f "$AOT3_GAME_DIR/AOT3.exe" ]]; then
        printf '%s\n' "$AOT3_GAME_DIR"
        return 0
    fi
    local candidates=(
        "$PWD"
        "$HOME/Games/Attack on Titan 3"
        "$HOME/Games/A.O.T. 3"
    )
    while IFS= read -r lib; do
        candidates+=(
            "$lib/steamapps/common/Attack on Titan 3"
            "$lib/steamapps/common/A.O.T. 3"
            "$lib/steamapps/common/Attack on Titan 3 Demo"
        )
    done < <(aot3_steam_libraries)

    for c in "${candidates[@]}"; do
        if [[ -f "$c/AOT3.exe" ]]; then
            printf '%s\n' "$c"
            return 0
        fi
    done
    return 1
}
