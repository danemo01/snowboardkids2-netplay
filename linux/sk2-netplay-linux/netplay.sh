#!/bin/sh
# netplay.sh - starts Snowboard Kids 2 in netplay mode (Host a game / Join a game). The Linux twin of NETPLAY.cmd.
#   ./netplay.sh           start (with Linux and Windows players alike: nothing has to be set for mixed games any more)
#   ./netplay.sh --check   only check that everything needed is there; do not start the game
# (--with-windows of the previous package is still accepted and does nothing.)
# The folder may sit in any path (spaces are fine). Everything the game writes stays in the "game" folder next to this file.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P) || { echo "Cannot find my own folder."; exit 2; }
GAME="$HERE/game"
CHECK=0
for a in "$@"; do
  case "$a" in
    --with-windows) ;;
    --check) CHECK=1 ;;
    *) echo "Unknown option: $a   (use --check, or nothing)"; exit 2 ;;
  esac
done
echo "netplay.sh runs from: $HERE"
if [ ! -f "$GAME/SnowboardKids2Recompiled" ]; then
  echo "The game files are missing: $GAME/SnowboardKids2Recompiled was not found. Unpack the whole archive and run netplay.sh from inside it."; exit 2
fi
[ -x "$GAME/SnowboardKids2Recompiled" ] || chmod +x "$GAME/SnowboardKids2Recompiled" 2>/dev/null
if [ -z "$NETPLAY_ALLOW_SECOND" ] && pgrep -x SnowboardKids2R >/dev/null 2>&1; then
  echo "A SnowboardKids2Recompiled is already running: quit it first."; exit 2
fi

# What the program needs from this PC.
LDD=$(ldd "$GAME/SnowboardKids2Recompiled" 2>&1)
if echo "$LDD" | grep -q "GLIBC_[0-9.]*' not found"; then
  echo "This PC's C library (glibc) is too old for this build: it needs glibc 2.38 or newer"
  echo "(Ubuntu 24.04, Linux Mint 22, Debian 13, Fedora 39 or newer; check with: ldd --version)."; exit 2
fi
MISSING=$(echo "$LDD" | awk '/not found/ {print $1}' | sort -u | tr '\n' ' ')
if [ -n "$MISSING" ]; then
  echo "These libraries are missing on this PC: $MISSING"
  echo "The game needs SDL2 (2.26 or newer), GTK 3 and the X11 libraries. Install them, for example:"
  echo "  Ubuntu / Mint / Debian:  sudo apt install libsdl2-2.0-0 libgtk-3-0 libvulkan1 mesa-vulkan-drivers"
  echo "  Fedora:                  sudo dnf install SDL2 gtk3 vulkan-loader mesa-vulkan-drivers"
  echo "  Arch / Manjaro:          sudo pacman -S sdl2 gtk3 vulkan-icd-loader   (plus the Vulkan driver of your graphics card)"
  exit 2
fi
if command -v ldconfig >/dev/null 2>&1 && ! ldconfig -p 2>/dev/null | grep -q "libvulkan\.so\.1"; then
  echo "Warning: no Vulkan loader (libvulkan.so.1) was found. The game draws with Vulkan: install the Vulkan loader and the"
  echo "Vulkan driver of your graphics card (see the README) if the game does not open its window."
fi

# A clean start: nothing left over from other test setups may reach the game.
for v in $(env | sed -n 's/^\(SK2_[A-Za-z0-9_]*\)=.*/\1/p'); do unset "$v"; done

# No mod may be enabled (every player must have the same mods; this package plays without any), and the game keeps its
# files in this folder (portable.txt).
PIN='{
    "enabled_mods": [],
    "latest_game_mode": "",
    "mod_order": [
        "snowboardkids2_nepo_kids",
        "snowboardkids2_quickstart",
        "snowboardkids2_time_trial",
        "snowboardkids2_randomizer",
        "snowboardkids2_mod_template"
    ]
}'
if [ ! -f "$GAME/mods.json" ] || ! grep -q '"enabled_mods": *\[\]' "$GAME/mods.json"; then
  printf '%s\n' "$PIN" > "$GAME/mods.json" || { echo "Cannot write $GAME/mods.json: move this folder to a place where you may write."; exit 2; }
fi
[ -f "$GAME/portable.txt" ] || : > "$GAME/portable.txt" || { echo "Cannot write into $GAME: move this folder to a place where you may write."; exit 2; }
cd "$GAME" || { echo "Cannot enter the game folder $GAME."; exit 2; }
NOROM=0; [ -f "$GAME/snowboardkids2.n64.us.z64" ] || NOROM=1
if [ "$CHECK" = 1 ]; then echo "CHECK: everything is ready; stopping before the game start."; exit 0; fi
if [ "$NOROM" = 1 ]; then
  echo "No ROM is stored in this folder yet. The normal start screen opens: choose \"Select ROM\" and pick your"
  echo "Snowboard Kids 2 ROM, then choose \"Netplay\". Next time netplay.sh goes straight to the Netplay screen."
  exec ./SnowboardKids2Recompiled
fi
echo "Starting. Logs of every netplay session: the newest folder in $GAME/netplay-runs/"
exec ./SnowboardKids2Recompiled --netplay
