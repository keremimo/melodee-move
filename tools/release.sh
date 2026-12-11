#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Builds a release of melodee-move for Schwung's module catalog from a
# commit, never from the working tree, which other work may be changing:
#
#   tools/release.sh [REF]      REF: a commit or tag, by default HEAD
#
# The version is module/module.json's at REF; release.json (what Schwung
# Manager reads from main) must name it and its asset, and CHANGELOG.md must
# have its section. REF is exported (git archive) into
# build/release/vX.Y.Z/src with the pinned dependencies copied beside it.
# The app is melodee-sample's (docs/ONE_MELODEE.md): a commit of it on its
# origin (MELODEE_SAMPLE_REF, by default origin/main, from the checkout at
# MELODEE_SAMPLE, by default ../melodee-sample) is exported beside it with
# its core/ (ellic-core), base/ (sample-base) and sdk/sample-plugin-sdk at the commits it pins, each
# on its own origin, and its pinned fonts and CLAP headers copied from the
# checkout's build/deps: they are the release's source too (SOURCE.txt in
# the asset). The full check (./build.sh) runs there. Left in
# build/release/vX.Y.Z/:
#
#   melodee-move-module.tar.gz          the asset the catalog downloads
#   melodee-move-module.tar.gz.sha256
#   release.json                        as committed at REF
#   notes.md                            the GitHub release's text
#
# It tags, pushes and publishes nothing: it prints what would.
set -eu
cd "$(dirname "$0")/.."
die() {
    echo "release: $*" >&2
    exit 1
}
REF=${1:-HEAD}
COMMIT=$(git rev-parse --verify --quiet "$REF^{commit}") || die "no commit $REF"
# A string field of a JSON file at the commit, as the Makefile reads one.
field() { git show "$COMMIT:$1" | sed -n "s/.*\"$2\": *\"\([^\"]*\)\".*/\1/p" | head -n 1; }
ID=$(field module/module.json id)
VERSION=$(field module/module.json version)
TAG=v$VERSION
ASSET=$ID-module.tar.gz
URL=$(field release.json download_url)
[ "$(field release.json version)" = "$VERSION" ] || die "release.json is version $(field release.json version), module.json $VERSION"
case $URL in
https://github.com/*/*/releases/download/$TAG/$ASSET) ;;
*) die "release.json's download_url is not $TAG's $ASSET: $URL" ;;
esac
REPO=$(echo "$URL" | cut -d/ -f4-5)
git show "$COMMIT:CHANGELOG.md" | grep -q "^## $VERSION " || die "CHANGELOG.md has no \"## $VERSION\" section"

published() { # published REPOSITORY COMMIT
    git -C "$1" fetch --quiet origin || die "cannot reach $1's origin to see what is there"
    [ -n "$(git -C "$1" branch -r --contains "$2" 2> /dev/null)" ] || die "$1's $2 is not on its origin"
}
# melodee-sample: a commit on its origin, and the core/ and base/ it pins, each on its own origin.
CHECKOUT=$(cd "${MELODEE_SAMPLE:-../melodee-sample}" 2> /dev/null && pwd) || die "no melodee-sample checkout (MELODEE_SAMPLE)"
published "$CHECKOUT" "$(git -C "$CHECKOUT" rev-parse --verify --quiet "${MELODEE_SAMPLE_REF:-origin/main}^{commit}")"
MELODEE_SAMPLE_COMMIT=$(git -C "$CHECKOUT" rev-parse --verify --quiet "${MELODEE_SAMPLE_REF:-origin/main}^{commit}") ||
    die "melodee-sample has no ${MELODEE_SAMPLE_REF:-origin/main}"
ELLIC_CORE_COMMIT=$(git -C "$CHECKOUT" rev-parse --verify --quiet "$MELODEE_SAMPLE_COMMIT:core") || die "melodee-sample has no core/ submodule"
SAMPLE_BASE_COMMIT=$(git -C "$CHECKOUT" rev-parse --verify --quiet "$MELODEE_SAMPLE_COMMIT:base") || die "melodee-sample has no base/ submodule"
published "$CHECKOUT/core" "$ELLIC_CORE_COMMIT"
published "$CHECKOUT/base" "$SAMPLE_BASE_COMMIT"
SDK=sdk/sample-plugin-sdk
SAMPLE_PLUGIN_SDK_COMMIT=$(git -C "$CHECKOUT" rev-parse --verify --quiet "$MELODEE_SAMPLE_COMMIT:$SDK") || die "melodee-sample has no $SDK submodule"
published "$CHECKOUT/$SDK" "$SAMPLE_PLUGIN_SDK_COMMIT"
[ -d "$CHECKOUT/build/deps/fonts" ] && [ -d "$CHECKOUT/build/deps/clap" ] || die "melodee-sample's fonts and CLAP headers are not fetched (its tools/dependencies.py)"
EPOCH=$(git log -1 --format=%ct "$COMMIT")

OUT=build/release/$TAG
echo "release: $ID $VERSION from $(git rev-parse --short "$COMMIT"), melodee-sample $(echo "$MELODEE_SAMPLE_COMMIT" | cut -c1-7), in $OUT"
rm -rf "$OUT"
mkdir -p "$OUT/src/build"
git archive "$COMMIT" | tar -x -C "$OUT/src"
# The pinned downloads (tools/dependencies.py checks them), cloned where the
# file system can.
if [ -d build/deps ]; then
    cp -Rc build/deps "$OUT/src/build/" 2> /dev/null || cp -R build/deps "$OUT/src/build/"
fi
MELODEE_SAMPLE=$(pwd)/$OUT/melodee-sample
mkdir -p "$MELODEE_SAMPLE/core" "$MELODEE_SAMPLE/base" "$MELODEE_SAMPLE/$SDK" "$MELODEE_SAMPLE/build/deps"
git -C "$CHECKOUT" archive "$MELODEE_SAMPLE_COMMIT" | tar -x -C "$MELODEE_SAMPLE"
git -C "$CHECKOUT/core" archive "$ELLIC_CORE_COMMIT" | tar -x -C "$MELODEE_SAMPLE/core"
git -C "$CHECKOUT/base" archive "$SAMPLE_BASE_COMMIT" | tar -x -C "$MELODEE_SAMPLE/base"
git -C "$CHECKOUT/$SDK" archive "$SAMPLE_PLUGIN_SDK_COMMIT" | tar -x -C "$MELODEE_SAMPLE/$SDK"
cp -R "$CHECKOUT/build/deps/fonts" "$CHECKOUT/build/deps/clap" "$MELODEE_SAMPLE/build/deps/"
(cd "$OUT/src" && MELODEE_SAMPLE="$MELODEE_SAMPLE" MELODEE_MOVE_COMMIT="$COMMIT" MELODEE_SAMPLE_COMMIT="$MELODEE_SAMPLE_COMMIT" \
    ELLIC_CORE_COMMIT="$ELLIC_CORE_COMMIT" SAMPLE_BASE_COMMIT="$SAMPLE_BASE_COMMIT" SAMPLE_PLUGIN_SDK_COMMIT="$SAMPLE_PLUGIN_SDK_COMMIT" \
    MELODEE_MOVE_EPOCH="$EPOCH" ./build.sh)

cp "$OUT/src/dist/$ASSET" "$OUT/"
SHA256=$(shasum -a 256 "$OUT/$ASSET" | cut -d' ' -f1)
echo "$SHA256  $ASSET" > "$OUT/$ASSET.sha256"
git show "$COMMIT:release.json" > "$OUT/release.json"
{
    # The version's section, without its heading or the blank lines around it.
    git show "$COMMIT:CHANGELOG.md" | awk -v v="## $VERSION " '
        index($0, v) == 1 { on = 1; next }
        /^## / { on = 0 }
        on && $0 == "" { blank++; next }
        on { if (text && blank) printf "\n"; blank = 0; text = 1; print }'
    cat << EOF

### Install

In Schwung Manager (http://move.local:7700), **Modules**: Melodee, under
Tools. Without the catalog: **Install Custom Module**, From GitHub URL,
\`https://github.com/$REPO\`. Then Tools > Melodee on the Move.

### Source

Free software under the GNU AGPL 3.0. Built from $REPO $(git rev-parse --short "$COMMIT"),
with Melodee's app from keremimo/melodee-sample $(echo "$MELODEE_SAMPLE_COMMIT" | cut -c1-7), its engine and model
from keremimo/ellic-core $(echo "$ELLIC_CORE_COMMIT" | cut -c1-7) and its runtime from keremimo/sample-base
$(echo "$SAMPLE_BASE_COMMIT" | cut -c1-7) (\`SOURCE.txt\` in the asset).

SHA-256 of \`$ASSET\`: \`$SHA256\`
EOF
} > "$OUT/notes.md"

echo "release: $OUT/$ASSET ($(du -k "$OUT/$ASSET" | cut -f1) KB), sha256 $SHA256"
echo "release: to publish, once approved (nothing here was run):"
echo "    git tag -s $TAG $COMMIT -m \"melodee-move $VERSION\""
echo "    git push origin main $TAG"
echo "    gh release create $TAG $OUT/$ASSET --repo $REPO --title \"Melodee $VERSION\" --notes-file $OUT/notes.md"
