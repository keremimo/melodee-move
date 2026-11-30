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
# The Move's own lights (melodee-sample's melodee/move/move_lights.*) through the driver's palette: shown, sent, the
# steps lit, Play green while playing (the driver's report comes once a second).
sleep 1.2
lights=$(ctl midi)
echo "$lights" | grep -q '"own":true' || fail "the Move's own lights are not shown: $lights"
leds=$(echo "$lights" | grep -o '"leds_sent":[0-9]*' | cut -d: -f2)
[ "${leds:-0}" -gt 40 ] || fail "too few LED messages reached the Move: $lights"
echo "$lights" | grep -q '"steps_lit":[1-9]' || fail "no steps lit: $lights"
echo "$lights" | grep -q '"play":"00ff00"' || fail "Play is not green while playing: $lights"
echo "$status" | grep -q 'canvas=128x64' || fail "not the Move's canvas: $status"
# The Move layer on the shell (melodee-sample's melodee/move/): Shift + Step 5 opens Tempo, Back leaves it,
# Note/Session switches to the patterns and back, Row 2 selects track 2, a step puts a note.
ctl move play > /dev/null
expect() { # expect WHAT FIELD...: each `field=value` in the status within 2 s
    what=$1; shift
    n=0
    while :; do
        s=$(ctl status); ok=1
        for f in "$@"; do echo "$s" | grep -q " $f " || ok=0; done
        [ $ok = 1 ] && return 0
        n=$((n + 1)); [ $n -lt 40 ] || fail "$what: wanted $* in: $(echo "$s" | tr ' ' '\n' | grep -E 'melodee_(page|track|move)')"
        sleep 0.05
    done
}
ctl move hold shift > /dev/null; ctl move step 5 > /dev/null; ctl move release shift > /dev/null
expect "Shift + Step 5" melodee_page=19 melodee_move_job=Tempo
ctl move back > /dev/null
expect "Back" melodee_page=0
ctl move menu > /dev/null
expect "Note/Session" melodee_page=6 melodee_move_job=ToggleSession
ctl move menu > /dev/null
expect "Note/Session again" melodee_page=0
ctl move row2 > /dev/null
expect "Row 2" melodee_track=2 melodee_move_job=SelectTrack
ctl move row1 > /dev/null
expect "Row 1" melodee_track=1
ctl move step 1 > /dev/null
expect "Step 1" melodee_move_job=ClearStep
# Song (Shift + Step 13): a pad picks a lane and a bar; Back leaves.
ctl move hold shift > /dev/null; ctl move step 13 > /dev/null; ctl move release shift > /dev/null
expect "Shift + Step 13" melodee_page=7 melodee_move_job=Song
ctl move pad 19 > /dev/null # the third row from the bottom: the bank's second lane
expect "a pad on Song" melodee_track=2 melodee_move_job=SongPick
ctl move back > /dev/null
moves=$(ctl status | tr ' ' '\n' | grep -E '^melodee_move_(missing|missing_last)=' | tr '\n' ' ')
ctl screenshot > /dev/null || true
sleep 0.5
[ -f "$CTL/screen.png" ] && cp "$CTL/screen.png" build/one-screen.png
ctl move play > /dev/null || true
kill "$app" 2> /dev/null || true
wait "$app" 2> /dev/null || true
[ -d "$MELODEE_CARD/Melodee" ] || fail "nothing of Melodee's in its storage: $(ls -A "$MELODEE_CARD")"

# Schwung's modules as a plug-in kind (src/hooks/schwung_modules.cpp, melodee-sample's plugin/plugin_kinds.h): the
# stand-in synth and effect opened as the rack opens a plug-in, a note played, a tone through the effect; their own
# pages by Schwung's screen code (the release the Move runs, build/deps/schwung, as /data/UserData/schwung) drawn at
# the Move's 128 x 64, the jog and the click taken (the synth's picture moved by them, its knob 1 moving its value),
# Back up to the top and out (the effect, which has no presets and declares no ui_hierarchy, gets its chain_params'
# grid, so its knob 1 moves its gain too); the synth's fourth preset picked and named as it names it; each one's
# values kept (a project saved) and given to a second one opened the same way (the project opened again), every
# value the same. The synth, asked to echo its notes (FAKE_MODULE_ECHO), says the rack's play head reached it (123
# BPM, the clock running) and its notes went out to the Move's MIDI.
export MELODEE_SCHWUNG_ROOT="$PWD/build/deps/schwung"
[ -f "$MELODEE_SCHWUNG_ROOT/shared/param_pages/page_controller.mjs" ] || fail "no Schwung shared code in $MELODEE_SCHWUNG_ROOT"
pages=""
for module in sound_generators/fake audio_fx/fake-fx; do
    said=$(FAKE_MODULE_ECHO=1 MELODEE_SCHWUNG_MODULES=build/one/modules build/one/melodee --melodee-plugin-open "build/one/modules/$module" 2>&1) ||
        fail "the Schwung module $module did not play or keep its values: $said"
    echo "$said" | grep -q 'kind=MOVE' || fail "$module is not of the Move's kind: $said"
    moved=1 # the synth: its click opens Schwung's Sections picker
    [ "$module" = sound_generators/fake ] || moved='[01]' # the effect's one page: its click opens nothing
    echo "$said" | grep -q "screen=128x64 lit=[1-9][0-9]* inputs=2 moved=$moved knob=moved left=[1-8] " || fail "$module's pages: $said"
    echo "$said" | grep -q 'state=same' || fail "$module's values did not come back: $said"
    [ "$module" = sound_generators/fake ] && { echo "$said" | grep -q 'report=bpm=123,clock=2,midi_out=[1-9]' || fail "the rack's play head or the synth's MIDI out: $said"; }
    pages="$pages $(echo "$said" | grep -o 'name=[^ ]*' | head -n 1) $(echo "$said" | grep -o 'screen=[^ ]* lit=[0-9]*')"
done
synth=$(MELODEE_SCHWUNG_MODULES=build/one/modules build/one/melodee --melodee-plugin-open build/one/modules/sound_generators/fake 2>&1)
echo "$synth" | grep -q 'program=3:Fake_3 ' || fail "the stand-in synth's fourth preset: $synth"
# A source (as Webstream: "midi_in": false), rendered ahead on a thread of its own: heard through the blocks it made.
source=$(MELODEE_SCHWUNG_MODULES=build/one/modules build/one/melodee --melodee-plugin-open build/one/modules/sound_generators/fake-source 2>&1) ||
    fail "the stand-in source did not play or keep its values: $source"
echo "$source" | grep -q 'peak=0\.[0-9]*[1-9]' || fail "the stand-in source was not heard: $source"

# The power key (src/drivers/power_button.cpp): the simulated XMOS asks "shut down?" (cable 14, transfer 2500,
# ~7 s in), the Exit sheet opens asking so; Back stays, and the XMOS is told no; it drops the question (transfer
# 4000) and asks again (6000), and the push says yes: the project saved, the XMOS told yes, the Move asked to shut
# down (no com.ableton.system here: the app leaves, as it would for Ableton's app to ask again).
# First a pad's way to the sound (melodee-sample's melodee/move/direct_pads.cpp): Row 2 and pad 1, read in the simulated
# cycle (transfers 2000-2300), reach the app on the audio thread before that cycle's render (App::move_now()), then the
# Move layer on the MIDI thread. The track is empty, so nothing goes to the engine (the sound itself, a kit pad heard
# in the block after it was read and its MIDI thread's NoteOn dropped, is melodee-sample's --melodee-move-jobs check).
script="2000:0xbf,42,127;2010:0xbf,42,0;2200:0x9f,68,100;2300:0x8f,68,0;3000:p0x08,80;4500:p0x00,80;6500:p0x08,79"
# With a stand-in for Schwung's screen reader (tests/fake_tts): what melodee-sample's ScreenReader says goes to said.txt.
MELODEE_TTS_SIDECAR=build/one/fake-tts MELODEE_TTS_SEGMENT=/melodee-one-check FAKE_TTS_LOG="$RUN/said.txt" \
    build/one/melodee --audio-output "simulated:$script" --runtime-dir "$CTL" --seconds 40 > "$RUN/power-log" 2>&1 &
app=$!
fail() { echo "check-one: $*" >&2; tail -n 40 "$RUN/power-log" >&2; kill "$app" 2> /dev/null || true; exit 1; }
wait_for() { # wait_for WHAT PATTERN SECONDS: the status line shows PATTERN
    n=0
    until ctl status 2> /dev/null | grep -q "$2"; do
        n=$((n + 1)); [ $n -lt $(($3 * 10)) ] || fail "$1: no $2 in $(ctl status 2> /dev/null | tr ' ' '\n' | grep -E 'melodee_(page|exit)')"
        kill -0 "$app" 2> /dev/null || fail "$1: it stopped"
        sleep 0.1
    done
}
wait_for "the cycle's controls on the audio thread" 'melodee_move_now=[4-9]' 15
ctl status | grep -q 'melodee_track=2 ' || fail "Row 2 did not select track 2: $(ctl status | grep -o 'melodee_track=[0-9]*')"
ctl status | grep -q 'melodee_move_direct=0/0' || fail "an empty track's pad went to the engine: $(ctl status | grep -o 'melodee_move_direct=[^ ]*')"
wait_for "the XMOS's question" 'melodee_exit=1' 20
sleep 0.8 # the screen reader's moment of stillness
grep -q 'Shut down' "$RUN/said.txt" 2> /dev/null || fail "the screen reader did not say the question: $(cat "$RUN/said.txt" 2> /dev/null)"
grep -q 'Melodee\.' "$RUN/said.txt" || fail "the screen reader did not greet: $(cat "$RUN/said.txt")"
ctl move back > /dev/null
wait_for "Back on the question" 'melodee_exit=0' 3
sleep 1.2
answers=$(ctl midi | grep -o '"power_answers":{[^}]*}')
echo "$answers" | grep -q '"no":1' || fail "Back did not tell the XMOS no: $answers"
wait_for "the XMOS asking again" 'melodee_exit=1' 20
ctl move wheel-push > /dev/null
n=0
while kill -0 "$app" 2> /dev/null; do
    n=$((n + 1)); [ $n -lt 100 ] || fail "the push on the question did not shut down"
    sleep 0.1
done
grep -q 'not turned off: no /usr/bin/dbus-send' "$RUN/power-log" || fail "no shutdown asked for after yes"
grep -i 'error\|exception' "$RUN/log" | grep -v 'no error' | head -n 5 || true
echo "check-one: ok (lights; pads on the audio thread; Schwung modules: pages, preset, values kept ($pages); speech; power: sheet, no, yes; $(echo "$status" | grep -o 'move_events=[0-9]*') $(echo "$status" | grep -o 'canvas=[^ ]*') sounding_blocks $before -> $after; $moves)"
