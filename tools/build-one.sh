#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 Kerem Kilic (Ellic Studio)
# One Melodee on the Move (docs/ONE_MELODEE.md): melodee-sample's own app on the Move's drivers, built in this
# repository's image (one.mk, build/one/melodee), then run on the simulated Move (tools/check-one.sh) and packed as a
# Schwung tool beside the shipped Melodee (tools/bundle-one.sh, dist/schwung-tool/melodee-one).
#
#   tools/build-one.sh     MELODEE_SAMPLE: the melodee-sample checkout (by default ../melodee-sample)
set -eu
cd "$(dirname "$0")/.."
MS=$(cd "${MELODEE_SAMPLE:-../melodee-sample}" && pwd)
[ -f "$MS/core/core.mk" ] && [ -f "$MS/base/src/surface/move_surface.h" ] || {
    echo "Needs a melodee-sample checkout with the Move layer at $MS (or set MELODEE_SAMPLE)." >&2
    exit 1
}
echo "melodee-sample: $(git -C "$MS" describe --always --dirty 2>/dev/null || echo unknown)"
python3 tools/dependencies.py
docker build --quiet --platform linux/arm64 -t melodee-move-builder tools > /dev/null
CCACHE=${MELODEE_CCACHE:-$HOME/.cache/melodee-move/ccache}
mkdir -p "$CCACHE"
docker run --rm --platform linux/arm64 -v "$PWD:/work" -v "$MS:/ms" -v "$CCACHE:/ccache" \
    -e CCACHE_DIR=/ccache -e CCACHE_MAXSIZE=8G \
    -e MELODEE_SAMPLE_COMMIT="$(git -C "$MS" rev-parse --short HEAD 2>/dev/null || echo unknown)" \
    -e MELODEE_MOVE_COMMIT="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)" melodee-move-builder \
    sh -c 'make -k -f one.mk -j"$(nproc)" MS=/ms CXX="ccache g++" CC="ccache gcc" && tools/check-one.sh && tools/bundle-one.sh'
