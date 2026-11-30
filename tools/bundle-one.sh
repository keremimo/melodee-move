#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 Kerem Kilic (Ellic Studio)
# Packs One Melodee (docs/ONE_MELODEE.md: melodee-sample's app on the Move's drivers, build/one/melodee) as a Schwung
# standalone tool beside the shipped Melodee (tools/bundle.sh), in the build image after one.mk (tools/build-one.sh):
#   dist/schwung-tool/melodee-one/   tools/install-schwung-tool.sh --one puts it in Schwung's Tools menu
#   dist/melodee-one-module.tar.gz   the same, as Schwung's catalog would download it
# The layout is the shipped tool's: bin/melodee-move (the new binary, under the name the realtime helper serves, so
# phase 5 can put it in the shipped tool as it is), bin/realtime-helper, lib/ with the libraries Ableton's firmware
# lacks and their licences, the screen prompt's font beside the binary. No boot target until the switch.
set -eu
cd "$(dirname "$0")/.."
TOOL=dist/schwung-tool/melodee-one
rm -rf "$TOOL" dist/melodee-one-module.tar.gz
mkdir -p "$TOOL/bin" "$TOOL/lib" "$TOOL/licenses/lib"
cp build/one/melodee "$TOOL/bin/melodee-move"
cp build/one/realtime-helper "$TOOL/bin/"

package_of() { # the Ubuntu package a file came from, whose copyright file is its licence
    real=$(readlink -f "$1")
    for path in "$1" "$real" "/usr$real" "${real#/usr}"; do
        package=$(dpkg -S "$path" 2> /dev/null | head -n 1 | cut -d: -f1)
        [ -n "$package" ] && { echo "$package"; return 0; }
    done
    echo "bundle-one: no package owns $1, so there is no licence to ship with it" >&2
    return 1
}
ldd build/one/melodee | awk '$3 ~ /^\// { print $3 }' \
    | grep -vE '/(libc|libm|libdl|libpthread|librt)\.so|/ld-linux' \
    | while read -r library; do
        cp -L "$library" "$TOOL/lib/"
        package=$(package_of "$library")
        cp "/usr/share/doc/$package/copyright" "$TOOL/licenses/lib/$(basename "$library").txt"
    done
printf '<?xml version="1.0"?>\n<fontconfig></fontconfig>\n' > "$TOOL/lib/fonts.conf"
# The runtime's prompt draws with Liberation Sans, which the Move's firmware lacks: beside the binary (sample-base's
# runtime/screen.cpp looks there first).
FONT=/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf
cp "$FONT" "$TOOL/bin/"
cp "/usr/share/doc/$(package_of "$FONT")/copyright" "$TOOL/licenses/LiberationSans-LICENSE.txt"
cp LICENSE "$TOOL/licenses/LICENSE-AGPL-3.0.txt"
cp THIRD_PARTY.md "$TOOL/licenses/THIRD_PARTY.md"
cp build/deps/JUCE/LICENSE.md "$TOOL/licenses/JUCE-LICENSE.md"
cp module/one/module.json module/one/standalone "$TOOL/"
chmod 755 "$TOOL/standalone" "$TOOL/bin/melodee-move" "$TOOL/bin/realtime-helper"
cat > "$TOOL/SOURCE.txt" << SOURCE
One Melodee on Ableton Move: melodee-sample's app (${MELODEE_SAMPLE_COMMIT:-unknown}) on melodee-move's drivers
(${MELODEE_MOVE_COMMIT:-unknown}), by Kerem Kiliç (Ellic Studio). Free software under the GNU Affero General Public
License 3.0 (licenses/LICENSE-AGPL-3.0.txt); the third parts and their licences: licenses/.
SOURCE

STAGE=build/package-one
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -R "$TOOL" "$STAGE/melodee-one"
strip "$STAGE/melodee-one/bin/melodee-move" "$STAGE/melodee-one/bin/realtime-helper"
tar --sort=name --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' \
    --mtime="@${MELODEE_MOVE_EPOCH:-$(date +%s)}" --format=ustar -C "$STAGE" -cf - melodee-one | gzip -9n > dist/melodee-one-module.tar.gz
echo "bundle-one: $TOOL ($(ls "$TOOL/lib" | wc -l) libraries), dist/melodee-one-module.tar.gz ($(du -k dist/melodee-one-module.tar.gz | cut -f1) KB)"
