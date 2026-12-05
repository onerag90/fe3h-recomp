#!/bin/bash
# make smoketest (tools/linux/smoketest.sh [AppImage]): release check of the x86-64 AppImage on this machine, in three
# launches of the AppImage itself (default build/dist/FE3H-Recomp-<version>-linux-x86_64.AppImage):
#   0. setup, as the start screen's Set up does it: this checkout's extracted/ (exefs, romfs) into an empty data folder,
#      and the game code built from it with the bundled generator and compiler (runtime/gamebuild.c)
#   1. start screen: rendered with the game files found
#   2. into the game: booted straight in (--play), the game image taken a few hundred frames later (the title screen /
#      intro movie), so the recompiled game code and the renderer are exercised
# Result: build/smoke/report.txt (PASS / FAIL per check) and the screenshots in build/smoke/shots/.
# Exit status 0 = ready for release.
#
# Uses this checkout's extracted/ (as the folder a player picks) and a data folder of its own; nothing in
# ~/.local/share/fe3hrecomp is used or changed.
set -uo pipefail
cd "$(dirname "$0")/../.."
REPO=$PWD
VERSION=$(sed -n 's/^#define FE3H_VERSION "\(.*\)"/\1/p' runtime/ui/launcher.mm)
APP=$(realpath "${1:-build/dist/FE3H-Recomp-$VERSION-linux-x86_64.AppImage}")
O=$REPO/build/smoke
[ -x "$APP" ] || { echo "smoketest: no AppImage at $APP (make appimage)"; exit 2; }
[ -d extracted/romfs ] || { echo "smoketest: no extracted/ game files in this checkout"; exit 2; }

rm -rf "$O" && mkdir -p "$O/root/build" "$O/shots"
# test runs: a data folder of their own (runtime/paths.h), no sound, the AppImage run without FUSE
export LARECOMP_DATA_ROOT=$O/root LARECOMP_SETTINGS=$O/root/fe3hrecomp.ini \
       LARECOMP_NO_AUDIO=1 APPIMAGE_EXTRACT_AND_RUN=1
FAILS=0
report() {  # PASS|FAIL, text
    printf '%-4s  %s\n' "$1" "$2" | tee -a "$O/report.txt"
    [ "$1" = PASS ] || FAILS=$((FAILS + 1))
}
dark() { python3 -I -c "
import sys
from PIL import Image, ImageStat
print(1 if sum(ImageStat.Stat(Image.open(sys.argv[1]).convert('L')).mean) < 12 else 0)" "$1"; }

# The AppImage runtime starts the game as a child process: each run gets a process group of its own (setsid), so
# stopping it stops the game too.
start_app() {  # VAR=value...: the AppImage in the data folder, with those settings
    (cd "$O/root" && exec env "$@" setsid "$APP" </dev/null >/dev/null 2>&1) &
    APP_PG=$!
}
app_alive() { ps -e -o pgid=,stat= | awk -v g="$APP_PG" '$1 == g && $2 !~ /^Z/ {f = 1} END {exit !f}'; }
stop_app() {
    kill -TERM -- -"$APP_PG" 2>/dev/null
    for i in $(seq 1 20); do app_alive || break; sleep 0.5; done
    app_alive && kill -KILL -- -"$APP_PG" 2>/dev/null
    while app_alive; do sleep 0.5; done
    wait "$APP_PG" 2>/dev/null
}
wait_app() {  # seconds: status 0 = the game ended by itself in time, else it is stopped
    for i in $(seq 1 "$1"); do app_alive || { wait "$APP_PG" 2>/dev/null; return 0; }; sleep 1; done
    stop_app
    return 1
}

# ---- 0. setup (headless: LARECOMP_LAUNCHER_EXTRACT runs the start screen's Set up, logs the result and exits)
t0=$(date +%s)
start_app LARECOMP_LAUNCHER_EXTRACT="$REPO/extracted"
wait_app 2400
mv "$O/root/fe3hrecomp.log" "$O/setup.log" 2>/dev/null
gamelib=fe3hgame.so
if grep -q '^\[cpu\] game code x86-64-v2 ' "$O/setup.log"; then gamelib=fe3hgame-v2.so; fi
if grep -q '\[launcher\] setup: .* -> READY' "$O/setup.log" && [ -f "$O/root/extracted/$gamelib" ] \
   && [ -f "$O/root/extracted/$gamelib.id" ]; then
    report PASS "setup: game files and game code built ($(( $(date +%s) - t0 )) s, $gamelib $(du -m "$O/root/extracted/$gamelib" | cut -f1) MB)"
else
    report FAIL "setup: $(grep -m1 '\[launcher\] setup:' "$O/setup.log" || echo 'no result') (see build/smoke/setup.log)"
fi

# ---- 1. start screen
# (no terminal: the app logs to fe3hrecomp.log in its data folder, runtime/platform/linux.c)
start_app LARECOMP_LAUNCHER_SHOT=150 LARECOMP_SHOT_PATH="$O/shots/00_start_screen.png"
wait_app 90
mv "$O/root/fe3hrecomp.log" "$O/start_screen.log" 2>/dev/null
if [ -f "$O/shots/00_start_screen.png" ] && [ "$(dark "$O/shots/00_start_screen.png")" = 0 ] &&
   ! grep -qE '\*\*\* |FATAL' "$O/start_screen.log"; then
    report PASS "start screen ($(grep -o 'using .*' "$O/start_screen.log" | head -1))"
else
    report FAIL "start screen (see build/smoke/start_screen.log)"
fi

# ---- 2. into the game (no launcher: boots straight in; the shot is the title screen / intro movie)
rm -f "$O/root/build/window.png"
start_app LARECOMP_NO_LAUNCHER=1 LARECOMP_WINDOW_SHOT=900 LARECOMP_EXIT_AFTER_SHOT=1
wait_app 300
mv "$O/root/fe3hrecomp.log" "$O/game.log" 2>/dev/null
cp "$O/root/build/window.png" "$O/shots/01_title.png" 2>/dev/null
if grep '^\[gamelib\]' "$O/game.log" | grep -Fq "/$gamelib ("; then report PASS "game code loaded"; else report FAIL "game code not loaded (see build/smoke/game.log)"; fi
if [ -f "$O/shots/01_title.png" ] && [ "$(dark "$O/shots/01_title.png")" = 0 ]; then report PASS "into the game (title screen)"
else report FAIL "into the game: no (non-black) screenshot"; fi
if grep -qE '\*\*\* |FATAL' "$O/game.log"; then report FAIL "crash: $(grep -m1 -E '\*\*\* |FATAL' "$O/game.log")"
else report PASS "no crash"; fi

echo
[ "$FAILS" -eq 0 ] && echo "READY FOR RELEASE ($O/report.txt)" || echo "NOT READY ($FAILS check(s) failed, see $O/report.txt)"
exit $((FAILS != 0))
