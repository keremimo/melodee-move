#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Packs build/melodee-move (melodee-sample's app on the Move's drivers, Makefile) for the Move, in the build image
# (./build.sh, tools/check.sh):
#   dist/melodee-move/              run over SSH with tools/deploy-stock.sh
#   dist/schwung-tool/melodee-move/ a Schwung standalone tool with its boot target (tools/install-schwung-tool.sh)
#   dist/melodee-move-module.tar.gz the same tool as Schwung's module catalog downloads it (tools/release.sh makes a
#                                   release of it; tools/check_package.py)
# The shared libraries Ableton's firmware lacks go in lib/, each with its licence in licenses/lib/; glibc and the
# loader are the Move's own.
set -eu
cd "$(dirname "$0")/.."
MS=${MS:-/ms}
OUT=dist/melodee-move
TOOL=dist/schwung-tool/melodee-move
rm -rf dist
mkdir -p "$OUT/bin" "$OUT/lib" "$OUT/licenses/lib" "$OUT/licenses/fonts" "$TOOL"
cp build/melodee-move "$OUT/bin/"

# The Ubuntu package a file came from, whose copyright file is its licence. Ubuntu 22.04 merged /lib into /usr/lib,
# and dpkg knows each file by one of the two.
package_of() {
    real=$(readlink -f "$1")
    for path in "$1" "$real" "/usr$real" "${real#/usr}"; do
        package=$(dpkg -S "$path" 2> /dev/null | head -n 1 | cut -d: -f1)
        [ -n "$package" ] && { echo "$package"; return 0; }
    done
    echo "bundle: no package owns $1, so there is no licence to ship with it" >&2
    return 1
}
ldd build/melodee-move | awk '$3 ~ /^\// { print $3 }' \
    | grep -vE '/(libc|libm|libdl|libpthread|librt)\.so|/ld-linux' \
    | while read -r library; do
        cp -L "$library" "$OUT/lib/"
        package=$(package_of "$library")
        cp "/usr/share/doc/$package/copyright" "$OUT/licenses/lib/$(basename "$library").txt"
    done
# fontconfig wants a configuration; Melodee draws with the faces it carries.
printf '<?xml version="1.0"?>\n<fontconfig></fontconfig>\n' > "$OUT/lib/fonts.conf"
# The runtime's prompt draws with Liberation Sans, which the Move's firmware lacks: beside the binary (sample-base's
# runtime/screen.cpp looks there first).
FONT=/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf
cp "$FONT" "$OUT/bin/"
cp "/usr/share/doc/$(package_of "$FONT")/copyright" "$OUT/licenses/LiberationSans-LICENSE.txt"

# Melodee's licence, the additional terms under its section 7 (melodee-sample's NOTICE), and the third parts':
# ellic-core and sample-base (melodee-sample's submodules), JUCE with the VST3 SDK and the LV2 libraries it carries,
# CLAP's headers, QuickJS, Rubik and the faces Settings offers (carried in the binary), and Schwung, whose code is
# adapted in src/schwung/schwung_pages/host.js and src/schwung/schwung_display.cpp.
L=$OUT/licenses
cp LICENSE "$L/LICENSE-AGPL-3.0.txt"
cp "$MS/NOTICE" "$L/NOTICE.txt"
cp THIRD_PARTY.md "$L/THIRD_PARTY.md"
cp "$MS/THIRD_PARTY.md" "$L/THIRD_PARTY-melodee-sample.md"
cp "$MS/core/LICENSE" "$L/ellic-core-LICENSE.txt"
cp "$MS/base/LICENSE" "$L/sample-base-LICENSE.txt"
cp build/deps/JUCE/LICENSE.md "$L/JUCE-LICENSE.md"
HOSTING=build/deps/JUCE/modules/juce_audio_processors_headless/format_types
cp "$HOSTING/VST3_SDK/LICENSE.txt" "$L/VST3-SDK-LICENSE.txt"
for lib in lilv lv2 serd sord sratom; do cp "$HOSTING/LV2_SDK/$lib/COPYING" "$L/LV2-$lib-COPYING.txt"; done
cp build/deps/clap/LICENSE "$L/CLAP-LICENSE.txt"
cp build/deps/quickjs/LICENSE "$L/QuickJS-LICENSE.txt"
cp build/deps/rubik/OFL.txt "$L/Rubik-OFL.txt"
for face in build/deps/fonts/*/OFL.txt; do cp "$face" "$L/fonts/$(basename "$(dirname "$face")")-OFL.txt"; done
cp build/deps/schwung/LICENSE "$L/Schwung-LICENSE.txt"

# Where this build's source is, as the AGPL asks of a program given out: the commits ./build.sh passes in
# (tools/release.sh: a release's, clean), on the repositories release.json's download_url names.
ID=$(sed -n 's/.*"id": *"\([^"]*\)".*/\1/p' module/module.json)
VERSION=$(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' module/module.json)
OWNER=$(sed -n 's|.*"download_url": *"https://github.com/\([^/]*\)/.*|\1|p' release.json)
REPOSITORY=$(sed -n 's|.*"download_url": *"https://github.com/[^/]*/\([^/]*\)/.*|\1|p' release.json)
cat > "$OUT/SOURCE.txt" << EOF
Melodee for Ableton Move $VERSION, by Kerem Kiliç (Ellic Studio).

Free software under the GNU Affero General Public License 3.0 with the
additional terms in licenses/NOTICE.txt (licenses/LICENSE-AGPL-3.0.txt).
This build's source:

  The Move's drivers, Schwung's pieces and the packaging (melodee-move):
  https://github.com/$OWNER/$REPOSITORY/tree/${MELODEE_MOVE_COMMIT:-unknown}
  Melodee's app, its shell and pages (melodee-sample):
  https://github.com/$OWNER/melodee-sample/tree/${MELODEE_SAMPLE_COMMIT:-unknown}
  Melodee's engine and model (ellic-core), compiled unchanged:
  https://github.com/$OWNER/ellic-core/tree/${ELLIC_CORE_COMMIT:-unknown}
  The runtime (sample-base):
  https://github.com/$OWNER/sample-base/tree/${SAMPLE_BASE_COMMIT:-unknown}
  The plug-in screens' kit (sample-plugin-sdk):
  https://github.com/$OWNER/sample-plugin-sdk/tree/${SAMPLE_PLUGIN_SDK_COMMIT:-unknown}

The third parts and their licences: licenses/THIRD_PARTY.md, licenses/.
EOF

cp tools/launcher.sh "$OUT/melodee-move"
cp tools/run-stock.sh "$OUT/run-stock.sh"
cp -R "$OUT/bin" "$OUT/lib" "$OUT/licenses" "$OUT/SOURCE.txt" "$TOOL/"
cp module/module.json module/help.json module/standalone module/boot-entry.sh "$TOOL/"
# Power-on's entry (module/boot-entry.sh) starts again through it.
cp build/unblock-signals "$TOOL/bin/"
# The privileged helper (src/boot/heal.c), which module/standalone stages for Schwung's heal to install as bin/heal.
cp build/realtime-helper "$TOOL/bin/"
chmod 755 "$OUT/melodee-move" "$OUT/run-stock.sh" "$TOOL/standalone" "$TOOL/boot-entry.sh" \
    "$OUT/bin/melodee-move" "$TOOL/bin/melodee-move" "$TOOL/bin/unblock-signals" "$TOOL/bin/realtime-helper"

# The catalog's asset (Schwung's docs/MODULES.md, "Publishing to the Module Catalog"): <id>-module.tar.gz, the tool's
# folder under the module's id, its programs stripped (the dynamic symbols stay: Schwung's modules look up
# schwung_move_info there). Owner, order and times fixed, so a commit packs the same bytes again; ustar, which the
# Move's BusyBox tar reads.
ASSET=dist/$ID-module.tar.gz
STAGE=build/package
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -R "$TOOL" "$STAGE/$ID"
strip "$STAGE/$ID/bin/melodee-move" "$STAGE/$ID/bin/unblock-signals" "$STAGE/$ID/bin/realtime-helper"
nm -D --defined-only "$STAGE/$ID/bin/melodee-move" | grep -q ' schwung_move_info$' \
    || { echo "bundle: the stripped melodee-move lost schwung_move_info" >&2; exit 1; }
tar --sort=name --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' \
    --mtime="@${MELODEE_MOVE_EPOCH:-$(date +%s)}" --format=ustar -C "$STAGE" -cf - "$ID" | gzip -9n > "$ASSET"
python3 tools/check_package.py "$ASSET" "$VERSION"
echo "bundle: $OUT ($(ls "$OUT/lib" | wc -l) libraries), $TOOL, $ASSET ($(du -k "$ASSET" | cut -f1) KB)"
