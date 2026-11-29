#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 Kerem Kilic (Ellic Studio)
# One Melodee (docs/ONE_MELODEE.md), in the build image after one.mk: build/one/melodee on the simulated Move
# (the Move's drivers on melodee-move's FakeSpiDevice), its storage in build/one-card. It must start, render,
# take the Move's controls (the runtime's `move` command, as a press would come) and show its screen.
set -eu
cd "$(dirname "$0")/.."
RUN=build/one-run
# The control channel's folder, private to this user (the runtime refuses any other): not on the mounted tree.
CTL=$(mktemp -d /tmp/melodee-one.XXXXXX)
chmod 700 "$CTL"
export MELODEE_CARD="$(pwd)/build/one-card" SAMPLE_BASE_STORAGE="$(pwd)/build/one-card"
rm -rf "$RUN" "$MELODEE_CARD"
mkdir -p "$RUN" "$MELODEE_CARD"
build/one/melodee --audio-output simulated --runtime-dir "$CTL" --seconds 30 > "$RUN/log" 2>&1 &
app=$!
ctl() { build/one/melodee --runtime-dir "$CTL" --ctl "$@"; }
fail() { echo "check-one: $*" >&2; tail -n 40 "$RUN/log" >&2; kill "$app" 2> /dev/null || true; exit 1; }
n=0
until grep -q '^READY' "$RUN/log"; do
    n=$((n + 1)); [ $n -lt 300 ] || fail "no READY in 30 s"
    kill -0 "$app" 2> /dev/null || fail "it stopped before READY"
    sleep 0.1
done
sleep 3 # the boot animation, the project loading
ctl move pad 1 > /dev/null || fail "move pad 1 refused"
ctl move wheel +1 > /dev/null || fail "move wheel refused"
# Sound out of the Move's driver: the metronome (MPC's Shift + Tap Tempo), played by the Move's Play.
ctl melodee-press shift+tap-tempo > /dev/null || fail "the metronome refused"
before=$(ctl status | grep -o 'sounding_blocks=[0-9]*' | cut -d= -f2)
ctl move play > /dev/null || fail "move play refused"
sleep 2
status=$(ctl status)
after=$(echo "$status" | grep -o 'sounding_blocks=[0-9]*' | cut -d= -f2)
[ "${after:-0}" -gt "${before:-0}" ] || fail "no sound while playing with the metronome on: $status"
echo "$status" | grep -q 'move_events=[1-9]' || fail "no Move controls reached the app: $status"
echo "$status" | grep -q 'canvas=128x64' || fail "not the Move's canvas: $status"
ctl screenshot > /dev/null || true
sleep 0.5
[ -f "$CTL/screen.png" ] && cp "$CTL/screen.png" build/one-screen.png
ctl move play > /dev/null || true
kill "$app" 2> /dev/null || true
wait "$app" 2> /dev/null || true
[ -d "$MELODEE_CARD/Melodee" ] || fail "nothing of Melodee's in its storage: $(ls -A "$MELODEE_CARD")"
grep -i 'error\|exception' "$RUN/log" | grep -v 'no error' | head -n 5 || true
echo "check-one: ok ($(echo "$status" | grep -o 'move_events=[0-9]*') $(echo "$status" | grep -o 'canvas=[^ ]*') sounding_blocks $before -> $after)"
