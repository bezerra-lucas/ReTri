#!/usr/bin/env bash
# Train the Vulkan renderer's PGO profile on the native twin of the PS4 build.
#
# The console target has no libclang_rt.profile in the kit, so the counters come from a Linux build of the same
# runtime/nvn/vulkan sources (plus runtime/nvn/rqueue.c) with the PS4's CPU (-march=btver2) and the PS4's moving
# guest window (DYN_BASE=1). The profile is keyed by the functions' control flow, not by the target: the PS4 build's
# -fprofile-use reads it. Code under #ifdef __ORBIS__ (which the twin doesn't compile) gets no profile and keeps its
# normal -O2; everything the two builds share does.
#
# The run boots straight into the game (--play), renders with the scripted input below and exits by itself once the
# window at FRAMES has been saved, writing the profile on the way out (LARECOMP_EXIT_PROFILE). timeout is a guard.
#
#   ps4/pgo-train.sh                 # build, train, merge into ps4/pgo/render.profdata
#   FRAMES=1800 ps4/pgo-train.sh     # a longer session
#   GAME_FILES=~/Games/extracted ps4/pgo-train.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
cd "$ROOT"

JOBS="${JOBS:-$(nproc)}"
GEN="${GEN:-generated-ps4}"                       # games code for the twin and the console build alike
B="${B:-build/pgo-train}"
GAME_FILES="${GAME_FILES:-$ROOT/extracted}"       # your own extracted game files (exefs/, romfs/)
OUT="${OUT:-$HERE/pgo/render.profdata}"
FRAMES="${FRAMES:-900}"                           # rendered frames in the session: the stop point
MAX_SECONDS="${MAX_SECONDS:-1200}"                # guard only; the shot above is the real stop
# 540 lines: the renderer's CPU work (draws, state, uploads) doesn't change with the pixel count, and llvmpipe's
# fragment work then leaves the session's frames per second high enough to collect counts from a game scene.
WINDOW="${WINDOW:-960x540}"
SCALE="${SCALE:-0.5}"
# the run happens inside $B: everything it reads or writes must be absolute
[[ "$B" = /* ]] || B="$ROOT/$B"
[ -d "$GAME_FILES" ] && GAME_FILES="$(cd "$GAME_FILES" && pwd)"
# Title screen -> PLAY -> new game -> skip the intro: presses A every 2 s, then holds A now and then in game.
INPUT="${INPUT:-0:A:8,120:A:8,240:A:8,360:A:8,480:A:8,600:A:8,720:A:8,840:A:8,960:A:8,1080:A:8,1200:A:8,1320:A:8,1440:A:8,1560:A:8}"

[ -d "$GAME_FILES/exefs" ] || { echo "no game files in $GAME_FILES (GAME_FILES=... or extracted/)" >&2; exit 1; }
[ -d "$GEN/main" ] || make gen GEN="$GEN" GAME=eow DYN_BASE=1 EXTRACTED="$GAME_FILES"

echo "== building the native twin with the renderer instrumented (PGO=generate)"
mkdir -p "$ROOT/build"
make -j"$JOBS" B="$B" GEN="$GEN" GAME=eow DYN_BASE=1 PGO=generate > "$B-build.log" 2>&1 \
    || { grep -E 'error:' "$B-build.log" | head -20; exit 1; }

rm -rf "$B/profraw" "$B/extracted" "$B/pgo-window.png"
mkdir -p "$B/profraw"
ln -s "$GAME_FILES" "$B/extracted"
export LARECOMP_SAVE_DIR="$B/pgo-save"      # a scratch save: the player's is never touched
mkdir -p "$LARECOMP_SAVE_DIR"

echo "== running: --play, $FRAMES frames, input '$INPUT'"
set +e
( cd "$B" && LLVM_PROFILE_FILE="$B/profraw/render-%p.profraw" \
    LARECOMP_NO_AUDIO=1 LARECOMP_NO_MOVIE_AUDIO=1 LARECOMP_NO_UPDATE_CHECK=1 \
    LARECOMP_INPUT="$INPUT" LARECOMP_FPS_LOG=5000 LARECOMP_EXIT_PROFILE=1 \
    LARECOMP_WINDOW="$WINDOW" LARECOMP_SCALE="$SCALE" \
    LARECOMP_WINDOW_SHOT="$FRAMES" LARECOMP_EXIT_AFTER_SHOT=1 \
    LARECOMP_SHOT_PATH="$B/pgo-window.png" \
    timeout --foreground -k 30 "$MAX_SECONDS" ./eowrecomp --play > "$B/pgo-run.log" 2>&1 )
rc=$?
set -e
grep -E '^\[fps\]|error|fatal|game over' "$B/pgo-run.log" | tail -8 || true
if [ "$rc" -ne 0 ]; then
    echo "run ended with $rc (timeout is $MAX_SECONDS s): the profile only has the frames it rendered" >&2
fi
[ -n "$(ls -A "$B/profraw")" ] || { echo "no .profraw written: the run didn't exit cleanly" >&2; exit 1; }

PROFDATA="$(command -v llvm-profdata-21 || command -v llvm-profdata)"
echo "== merging $(ls "$B/profraw" | wc -l) .profraw with $PROFDATA"
"$PROFDATA" merge -o "$OUT" "$B"/profraw/*.profraw
"$PROFDATA" show --all-functions "$OUT" | sed -n '1,6p'
SIZE=$(stat -c %s "$OUT")
echo "profile: $OUT ($SIZE bytes)"
[ "$SIZE" -le 5242880 ] || echo "warning: over 5 MB: keep it in $B and commit only the script" >&2
