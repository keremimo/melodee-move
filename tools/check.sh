#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# The build and its checks, inside the build image (./build.sh runs it, with melodee-sample at /ms, ccache's cache at
# /ccache).
#
# quick: the build and the unit tests. full (the default): then the runs of the whole app against a simulated Move
# (tools/check-sim.sh) and the packages in dist/ (tools/bundle.sh).
#
# What does not share a folder runs side by side, in lanes; a lane's output is in build/check/<lane>.log, shown when
# the lanes are done; a lane that fails shows its last lines and fails the whole.
set -eu
cd "$(dirname "$0")/.."
MODE=${1:-full}
MS=${MS:-/ms}
START=$(date +%s)
phase() { echo "== $1 ($(( $(date +%s) - START )) s)"; }

# A module's pages are Schwung's own screen code's (src/schwung/schwung_pages.h): every run here, the tests and the
# simulated Move, uses the release the Move runs, fetched by tools/dependencies.py into a folder laid out as the
# Move's /data/UserData/schwung (shared/, shadow/, host/font.png).
export MELODEE_SCHWUNG_ROOT="$PWD/build/deps/schwung"
JOBS=$(nproc)
VERSION=$(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' module/module.json)
phase "make -j$JOBS (melodee-sample at $MS)"
if command -v ccache > /dev/null 2>&1 && [ -d /ccache ]; then
    export CCACHE_DIR=/ccache CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-8G}" CCACHE_SLOPPINESS=time_macros,include_file_mtime,include_file_ctime
    ccache --zero-stats > /dev/null
    make -j"$JOBS" MS="$MS" MELODEE_VERSION="$VERSION" CXX="ccache g++" CC="ccache gcc"
    ccache --show-stats | grep -E 'Hits|Misses|Cache size' || true
else
    make -j"$JOBS" MS="$MS" MELODEE_VERSION="$VERSION"
fi

mkdir -p build/check
rm -f build/check/*.log
LANES=""
# lane NAME COMMAND...: COMMAND in the background, under set -e, its output in build/check/NAME.log.
lane() {
    name=$1
    shift
    ( lane_name=$name; started=$(date +%s); set -e; "$@"; echo "$lane_name: done in $(( $(date +%s) - started )) s" ) > "build/check/$name.log" 2>&1 &
    eval "LANE_$name=\$!"
    LANES="$LANES $name"
}
# Waits for the lanes started since the last call, shows their output, and fails if one did.
lanes() {
    failed=""
    for name in $LANES; do
        eval "pid=\$LANE_$name"
        if wait "$pid"; then
            cat "build/check/$name.log"
        else
            failed="$failed $name"
            echo "--- $name FAILED (build/check/$name.log):"
            tail -n 40 "build/check/$name.log"
        fi
    done
    LANES=""
    if [ -n "$failed" ]; then
        echo "failed:$failed" >&2
        exit 1
    fi
}

phase "unit tests"
lane move_tests build/move-tests
lane carry_tests build/carry-tests
lane boot_entry sh tests/boot_entry_test.sh
lane heal sh tests/heal_test.sh
lanes
if [ "$MODE" = quick ]; then
    phase "quick: done"
    exit 0
fi

phase "simulated Move, packages"
lane sim tools/check-sim.sh
lane packages tools/bundle.sh
lanes
phase "done"
