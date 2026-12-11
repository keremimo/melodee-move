#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Build Melodee for the Move (linux/arm64) in its build image and check it (tools/check.sh, in the image): melodee-sample's
# own app on the Move's drivers (docs/ONE_MELODEE.md, Makefile).
#
#   ./build.sh         the build, the unit tests, runs of the whole app against a simulated Move (start, sound, the
#                      Move layer's keys, lights, a project made and opened again, the old app's data carried over,
#                      transport and tempo, the sequencer, sampling, Song and its mixdown, MIDI in and out on the USB
#                      port, the web page, Schwung's modules, speech, the power key, the control channel), and the
#                      packages in dist/. Before a merge to main.
#   ./build.sh quick   the build and the unit tests alone. While working.
#
# MELODEE_SAMPLE: the melodee-sample checkout the app is built from (by default ../melodee-sample), with its submodules
# (core/: ellic-core, base/: sample-base) and its pinned fonts and CLAP headers fetched (its tools/dependencies.py). It
# is mounted read-only: nothing is written there.
#
# Compiles go through ccache, its cache on this machine shared by every checkout and worktree (MELODEE_CCACHE, by
# default ~/.cache/melodee-move/ccache; remove it to start over).
set -eu
cd "$(dirname "$0")"
MODE=${1:-full}
case $MODE in
quick | full) ;;
*)
    echo "usage: ./build.sh [quick | full]" >&2
    exit 2
    ;;
esac
MS=$(cd "${MELODEE_SAMPLE:-../melodee-sample}" 2> /dev/null && pwd) || MS=""
[ -n "$MS" ] && [ -f "$MS/core/core.mk" ] && [ -f "$MS/base/src/surface/move_surface.h" ] || {
    echo "Needs a melodee-sample checkout with the Move layer, its core/ and base/ submodules (MELODEE_SAMPLE, by default ../melodee-sample)." >&2
    exit 1
}
python3 tools/dependencies.py
# What the packages say they were built from (SOURCE.txt, tools/bundle.sh): each checkout's commit, "-dirty" when it
# has changes, and the commit's time for the files in the catalog's asset. tools/release.sh passes a release's own.
commit_of() {
    commit=$(git -C "$1" rev-parse HEAD 2> /dev/null) || { echo unknown; return; }
    [ -z "$(git -C "$1" status --porcelain --ignore-submodules=none 2> /dev/null)" ] || commit="$commit-dirty"
    echo "$commit"
}
MELODEE_MOVE_COMMIT=${MELODEE_MOVE_COMMIT:-$(commit_of .)}
MELODEE_SAMPLE_COMMIT=${MELODEE_SAMPLE_COMMIT:-$(commit_of "$MS")}
ELLIC_CORE_COMMIT=${ELLIC_CORE_COMMIT:-$(commit_of "$MS/core")}
SAMPLE_BASE_COMMIT=${SAMPLE_BASE_COMMIT:-$(commit_of "$MS/base")}
SAMPLE_PLUGIN_SDK_COMMIT=${SAMPLE_PLUGIN_SDK_COMMIT:-$(commit_of "$MS/sdk/sample-plugin-sdk")}
MELODEE_MOVE_EPOCH=${MELODEE_MOVE_EPOCH:-$(git log -1 --format=%ct 2> /dev/null || date +%s)}
echo "melodee-sample: $MELODEE_SAMPLE_COMMIT, ellic-core: $ELLIC_CORE_COMMIT, sample-base: $SAMPLE_BASE_COMMIT"
docker build --quiet --platform linux/arm64 -t melodee-move-builder tools > /dev/null
CCACHE=${MELODEE_CCACHE:-$HOME/.cache/melodee-move/ccache}
mkdir -p "$CCACHE"
docker run --rm --platform linux/arm64 -v "$PWD:/work" -v "$MS:/ms:ro" -v "$CCACHE:/ccache" \
    -e MELODEE_MOVE_COMMIT="$MELODEE_MOVE_COMMIT" -e MELODEE_SAMPLE_COMMIT="$MELODEE_SAMPLE_COMMIT" \
    -e ELLIC_CORE_COMMIT="$ELLIC_CORE_COMMIT" -e SAMPLE_BASE_COMMIT="$SAMPLE_BASE_COMMIT" \
    -e SAMPLE_PLUGIN_SDK_COMMIT="$SAMPLE_PLUGIN_SDK_COMMIT" \
    -e MELODEE_MOVE_EPOCH="$MELODEE_MOVE_EPOCH" melodee-move-builder tools/check.sh "$MODE"
