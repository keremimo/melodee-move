#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 Kerem Kilic (Ellic Studio)
# Melodee on the simulated Move (docs/ONE_MELODEE.md), in the build image after make (tools/check.sh runs it):
# build/melodee-move on the Move's drivers over melodee-move's FakeSpiDevice, driven as a hand would, through the
# runtime's control channel (`ctl move ...`, the Move's controls as the cycle reads them) or a script of the device's
# own (`--audio-output simulated:SCRIPT`: TRANSFER:STATUS,D1,D2 a control, x a USB MIDI message on cable 2, p a power
# report), and read back from its status line.
#
# Each lane has a card of its own (MELODEE_CARD, build/sim/<lane>/card) and a control channel of its own; the lanes run
# side by side, the web page's alone after them (every run tries the same port). A lane's output is in
# build/sim/<lane>.log, shown when the lanes are done.
set -eu
cd "$(dirname "$0")/.."
BIN=build/melodee-move
SIM=build/sim
export MELODEE_SCHWUNG_ROOT="$PWD/build/deps/schwung"
rm -rf "$SIM"
mkdir -p "$SIM"

# ---------------------------------------------------------------- helpers (each lane's own, in its own process)

# run NAME: the lane's folder, its card and a control channel private to this user (the runtime refuses any other),
# not on the mounted tree.
run() {
    LANE=$1
    DIR=$SIM/$1
    CARD=$PWD/$DIR/card
    mkdir -p "$CARD"
    CTL=$(mktemp -d /tmp/melodee-sim.XXXXXX)
    chmod 700 "$CTL"
    RUNS=0
    APP=""
    LOG=""
}
# start [SCRIPT] [SECONDS]: the app on the simulated Move, until READY and its project is in (the boot picture, the
# project loading).
start() {
    RUNS=$((RUNS + 1))
    LOG=$DIR/run$RUNS.log
    MELODEE_CARD=$CARD SAMPLE_BASE_STORAGE=$CARD "$BIN" --audio-output "simulated${1:+:$1}" --runtime-dir "$CTL" \
        --seconds "${2:-60}" > "$LOG" 2>&1 &
    APP=$!
    n=0
    until grep -q '^READY' "$LOG" 2> /dev/null; do
        n=$((n + 1))
        [ $n -lt 600 ] || fail "no READY in 60 s"
        kill -0 "$APP" 2> /dev/null || fail "it stopped before READY"
        sleep 0.1
    done
    expect "the project loaded" melodee_loading=0/0
    sleep 1
}
# The card's settings as Melodee keeps them: MIDI Config's port at USB, the Move's one, on a card that had none.
fresh_card_settings() {
    grep -qx 'midi_port=1' "$CARD/Melodee/settings" || fail "a fresh card's MIDI port is not the Move's USB: $(cat "$CARD/Melodee/settings")"
}
stop() {
    [ -n "$APP" ] || return 0
    kill "$APP" 2> /dev/null || true
    wait "$APP" 2> /dev/null || true
    APP=""
}
fail() {
    echo "check-sim [$LANE]: $*" >&2
    [ -z "$LOG" ] || tail -n 30 "$LOG" >&2
    [ -z "$APP" ] || kill "$APP" 2> /dev/null || true
    exit 1
}
ctl() { "$BIN" --runtime-dir "$CTL" --ctl "$@"; }
status() { ctl status 2> /dev/null | tr ' ' '\n'; }
field() { status | sed -n "s/^$1=//p"; }
# move ARGS...: one of the Move's controls, as the cycle reads it (sample-base's move_surface.h: pad N, step N,
# knob N +-D, wheel +-D, volume +-D, [press|hold|release] BUTTON).
move() { ctl move "$@" > /dev/null || fail "move $* refused"; sleep 0.15; }
shifted() { move hold shift; move "$@"; move release shift; }
# expect WHAT FIELD=VALUE...: every one in the status within EXPECT_SECONDS (3); VALUE an extended regular expression.
expect() {
    what=$1
    shift
    n=0
    while :; do
        s=$(status)
        ok=1
        for f in "$@"; do echo "$s" | grep -qxE "$f" || ok=0; done
        [ $ok = 1 ] && return 0
        n=$((n + 1))
        [ $n -lt $((${EXPECT_SECONDS:-3} * 20)) ] || fail "$what: wanted $* in: $(echo "$s" | grep -E '^melodee_(page|track|move_job|playing|rec|tempo|events|undo_last|loading|song_clips|looper|loop1|render|take|rec_pad|midi_in|midi_out|exit)=' | tr '\n' ' ')"
        sleep 0.05
    done
}
# Melodee's autosave: three seconds after the last change, when nothing plays, records or asks.
autosaved() { sleep 4.5; }
# A project of sixteen kits on four drum sounds, an effect on each track and a bus reverb, 124 BPM (melodee-sample's
# --melodee-test-project), opened at start (settings' last=), MIDI Config's port the Move's (USB), as a Move's card
# starts with it (src/hooks/move_card.cpp).
seed_project() {
    mkdir -p "$CARD/Melodee/Projects" "$CARD/Melodee/Samples"
    "$BIN" --melodee-test-project "$CARD/Melodee/Projects/Test.mldp" "$CARD/Melodee/Samples/Test" > "$DIR/seed.log" 2>&1 ||
        fail "the test project: $(cat "$DIR/seed.log")"
    printf 'last=%s\nmidi_port=1\n' "$CARD/Melodee/Projects/Test.mldp" > "$CARD/Melodee/settings"
}
# lane NAME FUNCTION: FUNCTION in the background, its output in build/sim/NAME.log.
LANES=""
lane() {
    ( set -e; started=$(date +%s); "$2" "$1"; echo "$1: ok in $(( $(date +%s) - started )) s" ) > "$SIM/$1.log" 2>&1 &
    eval "LANE_$1=\$!"
    LANES="$LANES $1"
}
lanes() {
    failed=""
    for name in $LANES; do
        eval "pid=\$LANE_$name"
        if wait "$pid"; then
            cat "$SIM/$name.log"
        else
            failed="$failed $name"
            echo "--- $name FAILED ($SIM/$name.log):"
            tail -n 40 "$SIM/$name.log"
        fi
    done
    LANES=""
    [ -z "$failed" ] || { echo "check-sim: failed:$failed" >&2; exit 1; }
}

# ---------------------------------------------------------------- the lanes

# Start, sound, the Move layer and the lights: the app starts on a new card and renders; the metronome (the MPC's
# Shift + Tap Tempo) sounds while the Move's Play plays; the Move's own lights (melodee-sample's melodee/move/
# move_lights.*) go out through the driver's palette, the steps lit, Play green while playing; the Move layer on the
# shell (melodee/move/): Shift + Step 5 opens Tempo, Back leaves, Note/Session to the patterns and back, Row 2 selects
# track 2, a step puts a note, Shift + Step 13 opens Song and a pad there picks a lane; every control the Move prints
# reaches a job (melodee_move_missing); Shift + Back leaves for Ableton's app, the project saved on the way.
basics() {
    run "$1"
    start
    move pad 1
    move wheel +1
    ctl melodee-press shift+tap-tempo > /dev/null || fail "the metronome refused"
    before=$(field sounding_blocks)
    move play
    sleep 2
    after=$(field sounding_blocks)
    [ "${after:-0}" -gt "${before:-0}" ] || fail "no sound while playing with the metronome on"
    expect "Move controls reaching the app" 'move_events=[1-9][0-9]*' 'canvas=128x64.*'
    sleep 1.2 # the driver's report comes once a second
    lights=$(ctl midi)
    echo "$lights" | grep -q '"own":true' || fail "the Move's own lights are not shown: $lights"
    leds=$(echo "$lights" | grep -o '"leds_sent":[0-9]*' | cut -d: -f2)
    [ "${leds:-0}" -gt 40 ] || fail "too few LED messages reached the Move: $lights"
    echo "$lights" | grep -q '"steps_lit":[1-9]' || fail "no steps lit: $lights"
    echo "$lights" | grep -q '"play":"00ff00"' || fail "Play is not green while playing: $lights"
    move play
    shifted step 5
    expect "Shift + Step 5" melodee_page=19 melodee_move_job=Tempo
    move back
    expect "Back" melodee_page=0
    move menu
    expect "Note/Session" melodee_page=6 melodee_move_job=ToggleSession
    move menu
    expect "Note/Session again" melodee_page=0
    move row2
    expect "Row 2" melodee_track=2 melodee_move_job=SelectTrack
    move row1
    expect "Row 1" melodee_track=1
    move step 1
    expect "Step 1" melodee_move_job=ClearStep
    shifted step 13
    expect "Shift + Step 13" melodee_page=7 melodee_move_job=Song
    move pad 19 # the third row from the bottom: the bank's second lane
    expect "a pad on Song" melodee_track=2 melodee_move_job=SongPick
    move back
    ctl screenshot > /dev/null || true
    sleep 0.5
    [ ! -f "$CTL/screen.png" ] || cp "$CTL/screen.png" "$DIR/screen.png"
    echo "$LANE: $(status | grep -E '^(move_events|canvas|xruns|melodee_move_missing|melodee_move_missing_last)=' | tr '\n' ' ')"
    # Shift + Back: back to Ableton's Move app, as the Exit sheet's LEAVE does it: the project saved, then the app ends.
    move pad 2
    move hold shift
    ctl move back > /dev/null || true
    ctl move release shift > /dev/null 2>&1 || true
    n=0
    while kill -0 "$APP" 2> /dev/null; do
        n=$((n + 1))
        [ $n -lt 100 ] || fail "Shift + Back did not leave"
        sleep 0.1
    done
    APP=""
    ls "$CARD/Melodee/Projects/"*.mldp > /dev/null 2>&1 || fail "the project was not saved on the way out: $(ls -R "$CARD")"
    [ -d "$CARD/Melodee" ] || fail "nothing of Melodee's in its storage: $(ls -A "$CARD")"
    fresh_card_settings
}

# A kit (the test project): a pad plays its sample; Shift + the wheel's push opens Sample Options, its push Chop, the
# push To Pads and again places them (one undo step); the pad pages (Shift + turn), knob 1 there; Plus and Minus the
# kit's banks; Shift + Step 8 16 Pitches on and off; Copy held with a pad then another copies it.
kit() {
    run "$1"
    seed_project
    start
    move pad 2
    expect "a pad" melodee_move_job=PlayPad melodee_last_pad=2 melodee_pad_name=Test_Snare
    shifted wheel-push
    expect "Shift + push" melodee_move_job=SampleOptions
    move wheel-push
    expect "Chop" melodee_page=16
    move wheel-push
    expect "To Pads" melodee_move_job=ToPads
    move wheel-push
    expect "placed" melodee_page=0 melodee_undo_last=Slices_to_pads
    move up
    expect "Plus: the next bank" melodee_move_job=PadBank melodee_bank=B
    move down
    expect "Minus: back" melodee_bank=A
    shifted step 8
    expect "16 Pitches" melodee_move_job=SixteenPitches
    shifted step 8
    move hold copy
    move pad 1
    move pad 32
    move release copy
    expect "Copy + pad, pad" melodee_move_job=CopyPad
    echo "$LANE: $(status | grep -E '^melodee_(undo_last|pad_slots)=' | tr '\n' ' ')"
    stop
}

# A project kept and opened again: a change (knob 1 on the first pad's TRIM), the autosave three seconds on, the app
# stopped and started again: the same project, the change in it, nothing to load.
restore() {
    run "$1"
    seed_project
    start
    move pad 1
    start_before=$(field melodee_pad_start)
    move knob 1 +4
    expect "knob 1 moved the start" "melodee_pad_start=[0-9]+"
    changed=$(field melodee_pad_start)
    [ "$changed" != "$start_before" ] || fail "knob 1 did not move the first pad's start ($start_before)"
    autosaved
    stop
    grep -q "^last=.*/Test.mldp" "$CARD/Melodee/settings" || fail "the project is not the one to open: $(cat "$CARD/Melodee/settings")"
    start
    move pad 1
    expect "the change kept" "melodee_pad_start=$changed" melodee_pad_name=Test_Kick melodee_tempo=1240
    stop
}

# Transport, tempo and the sequencer (the test project, track 2): Play; Shift + Step 5 the tempo, the wheel two on, its
# push confirms (one undo step); Shift + Step 6 the metronome (kept in settings); steps 1, 5, 9 and 13 put; Play and
# Rec record at once while playing, a pad hit twice is written.
transport() {
    run "$1"
    seed_project
    start
    move play
    expect "Play" melodee_playing=1 'melodee_ticks=[1-9][0-9]*'
    shifted step 5
    expect "Tempo" melodee_page=19
    move wheel +2
    move wheel-push
    expect "the tempo set" melodee_tempo=1242 melodee_undo_last=Tempo
    shifted step 6
    expect "the metronome" melodee_move_job=Metronome
    grep -qx 'click=1' "$CARD/Melodee/settings" || fail "the metronome is not kept: $(grep click "$CARD/Melodee/settings")"
    move back
    move play
    expect "Stop" melodee_playing=0
    move row2
    expect "Row 2" melodee_track=2
    before=$(field melodee_events)
    for step in 1 5 9 13; do move step $step; done
    after=$(field melodee_events)
    [ "$after" -eq $((before + 4)) ] || fail "four steps put $before -> $after notes"
    move play
    move rec
    expect "recording while playing" melodee_playing=1 melodee_rec=2
    move pad 1
    sleep 0.5
    move pad 1
    sleep 0.3
    written=$(field melodee_events)
    [ "$written" -gt "$after" ] || fail "the pads were not written: $after -> $written"
    move play
    expect "a take" melodee_undo_last=Take
    stop
}

# Song (Shift + Step 13): a pad picks a lane and a bar, the wheel's push places the pattern there, Play plays the song.
song() {
    run "$1"
    seed_project
    start
    shifted step 13
    expect "Song" melodee_page=7
    move pad 25
    expect "a lane and a bar" melodee_move_job=SongPick
    move wheel-push
    expect "a clip placed" melodee_song_clips=1 melodee_undo_last=Song
    move play
    expect "the song plays" melodee_playing=1 melodee_move_job=PlaySong
    move play
    expect "stopped" melodee_playing=0
    stop
}

# The Looper (Shift + Step 12): its push turns it on.
looper() {
    run "$1"
    seed_project
    start
    shifted step 12
    expect "the Looper" melodee_page=42
    move wheel-push
    expect "on" melodee_looper=on
    stop
}

# Projects and Setup: Shift + Step 1 the Set Overview; an empty pad, then Back makes a new project there and opens it;
# Shift + Step 2 Setup.
projects() {
    run "$1"
    seed_project
    start
    shifted step 1
    expect "the Set Overview" melodee_page=52 melodee_move_job=Projects
    move pad 26
    expect "an empty pad" melodee_move_job=SelectProject
    move back
    EXPECT_SECONDS=6 expect "a new project" melodee_page=0 melodee_events=0 melodee_tempo=1200 melodee_loading=0/0
    shifted step 2
    expect "Setup" melodee_page=27 melodee_move_job=Setup
    stop
}

# MIDI on the Move's USB port (cable 2), once Melodee is up (transfers 3000-3100, about 9 s in): a note, its release
# and a CC in, the first track's pad played by the note.
midi() {
    run "$1"
    seed_project
    start '3000:x0x90,36,100;3030:x0x80,36,0;3100:x0xb0,7,100'
    EXPECT_SECONDS=10 expect "three in" melodee_midi_in=3
    stop
}

# The busy mix (the test project: sixteen kits, an effect on every track, a bus reverb) playing five seconds: nothing
# dropped; the render's load and the late blocks reported.
busy() {
    run "$1"
    seed_project
    start
    move play
    sleep 5
    expect "still playing" melodee_playing=1 melodee_dropped=0
    echo "$LANE: $(status | grep -E '^(xruns|melodee_render_load|melodee_render_threads|melodee_dropped|melodee_stream_underruns)=' | tr '\n' ' ')"
    stop
}

# Schwung's modules as a plug-in kind (src/hooks/schwung_modules.cpp, melodee-sample's plugin/plugin_kinds.h): the
# stand-in synth and effect opened as the rack opens a plug-in, a note played, a tone through the effect; their own
# pages by Schwung's screen code (the release the Move runs, build/deps/schwung, as /data/UserData/schwung) drawn at
# the Move's 128 x 64, the jog and the click taken (the synth's picture moved by them, its knob 1 moving its value),
# Back up to the top and out (the effect, which has no presets and declares no ui_hierarchy, gets its chain_params'
# grid, so its knob 1 moves its gain too); the synth's fourth preset picked and named as it names it; each one's
# values kept (a project saved) and given to a second one opened the same way (the project opened again), every
# value the same. The synth, asked to echo its notes (FAKE_MODULE_ECHO), says the rack's play head reached it (123
# BPM, the clock running) and its notes went out to the Move's MIDI. A source (as Webstream: "midi_in": false),
# rendered ahead on a thread of its own, is heard through the blocks it made.
modules() {
    run "$1"
    [ -f "$MELODEE_SCHWUNG_ROOT/shared/param_pages/page_controller.mjs" ] || fail "no Schwung shared code in $MELODEE_SCHWUNG_ROOT"
    pages=""
    for module in sound_generators/fake audio_fx/fake-fx; do
        said=$(FAKE_MODULE_ECHO=1 MELODEE_SCHWUNG_MODULES=build/test-modules "$BIN" --melodee-plugin-open "build/test-modules/$module" 2>&1) ||
            fail "the Schwung module $module did not play or keep its values: $said"
        echo "$said" | grep -q 'kind=MOVE' || fail "$module is not of the Move's kind: $said"
        moved=1 # the synth: its click opens Schwung's Sections picker
        [ "$module" = sound_generators/fake ] || moved='[01]' # the effect's one page: its click opens nothing
        echo "$said" | grep -q "screen=128x64 lit=[1-9][0-9]* inputs=2 moved=$moved knob=moved left=[1-8] " || fail "$module's pages: $said"
        echo "$said" | grep -q 'state=same' || fail "$module's values did not come back: $said"
        if [ "$module" = sound_generators/fake ]; then
            echo "$said" | grep -q 'report=bpm=123,clock=2,midi_out=[1-9]' || fail "the rack's play head or the synth's MIDI out: $said"
        fi
        pages="$pages $(echo "$said" | grep -o 'name=[^ ]*' | head -n 1) $(echo "$said" | grep -o 'screen=[^ ]* lit=[0-9]*')"
    done
    synth=$(MELODEE_SCHWUNG_MODULES=build/test-modules "$BIN" --melodee-plugin-open build/test-modules/sound_generators/fake 2>&1)
    echo "$synth" | grep -q 'program=3:Fake_3 ' || fail "the stand-in synth's fourth preset: $synth"
    source=$(MELODEE_SCHWUNG_MODULES=build/test-sources "$BIN" --melodee-plugin-open build/test-sources/sound_generators/fake-source 2>&1) ||
        fail "the stand-in source did not play or keep its values: $source"
    echo "$source" | grep -q 'peak=0\.[0-9]*[1-9]' || fail "the stand-in source was not heard: $source"
    echo "$LANE: pages, preset, values kept ($pages)"
}

# The power key (src/drivers/power_button.cpp) and the screen reader's voice (src/hooks/voice.*, through a stand-in for
# Schwung's schwung-tts, tests/fake_tts): first a pad's way to the sound (melodee-sample's melodee/move/direct_pads.cpp):
# Row 2 and pad 1, read in the simulated cycle (transfers 2000-2300), reach the app on the audio thread before that
# cycle's render (App::move_now()), then the Move layer on the MIDI thread; the track is empty, so nothing goes to the
# engine (the sound itself is melodee-sample's --melodee-move-jobs check). Then the simulated XMOS asks "shut down?"
# (cable 14, transfer 2500, ~7 s in), the Exit sheet opens asking so and the reader says it; Back stays, and the XMOS
# is told no; it drops the question (transfer 4000) and asks again (6000), and the push says yes: the project saved,
# the XMOS told yes, the Move asked to shut down (no com.ableton.system here: the app leaves, as it would for Ableton's
# app to ask again).
power() {
    run "$1"
    export MELODEE_TTS_SIDECAR=build/fake-tts MELODEE_TTS_SEGMENT=/melodee-sim-check FAKE_TTS_LOG="$PWD/$DIR/said.txt"
    start "2000:0xbf,42,127;2010:0xbf,42,0;2200:0x9f,68,100;2300:0x8f,68,0;3000:p0x08,80;4500:p0x00,80;6500:p0x08,79" 40
    wait_for() { # wait_for WHAT PATTERN SECONDS: the status line shows PATTERN
        n=0
        until ctl status 2> /dev/null | grep -q "$2"; do
            n=$((n + 1))
            [ $n -lt $(($3 * 10)) ] || fail "$1: no $2 in $(status | grep -E '^melodee_(page|exit)=' | tr '\n' ' ')"
            kill -0 "$APP" 2> /dev/null || fail "$1: it stopped"
            sleep 0.1
        done
    }
    wait_for "the cycle's controls on the audio thread" 'melodee_move_now=[4-9]' 15
    field melodee_track | grep -qx 2 || fail "Row 2 did not select track 2"
    field melodee_move_direct | grep -qx '0/0' || fail "an empty track's pad went to the engine: $(field melodee_move_direct)"
    wait_for "the XMOS's question" 'melodee_exit=1' 20
    sleep 0.8 # the screen reader's moment of stillness
    grep -q 'Shut down' "$DIR/said.txt" 2> /dev/null || fail "the screen reader did not say the question: $(cat "$DIR/said.txt" 2> /dev/null)"
    grep -q 'Melodee\.' "$DIR/said.txt" || fail "the screen reader did not greet: $(cat "$DIR/said.txt")"
    ctl move back > /dev/null
    wait_for "Back on the question" 'melodee_exit=0' 3
    sleep 1.2
    answers=$(ctl midi | grep -o '"power_answers":{[^}]*}')
    echo "$answers" | grep -q '"no":1' || fail "Back did not tell the XMOS no: $answers"
    wait_for "the XMOS asking again" 'melodee_exit=1' 20
    ctl move wheel-push > /dev/null
    n=0
    while kill -0 "$APP" 2> /dev/null; do
        n=$((n + 1))
        [ $n -lt 100 ] || fail "the push on the question did not shut down"
        sleep 0.1
    done
    APP=""
    grep -q 'not turned off: no /usr/bin/dbus-send' "$LOG" || fail "no shutdown asked for after yes"
    ls "$CARD/Melodee/Projects/"*.mldp > /dev/null 2>&1 || fail "the project was not saved before the shutdown"
    echo "$LANE: said $(wc -l < "$DIR/said.txt") lines; power answers $answers"
}

# The old app's data carried over (src/hooks/carry_over.*, move_card.cpp): a copy of the old home build/carry-tests
# wrote as melodee-move's own app kept /data/UserData/Melodee (its Move.settings, a project with a chopped take and two
# of Schwung's modules in the old app's state, a kit, a loop, the lists) beside an empty card; the first start carries
# it and opens that project (its kit's pattern, its tempo, the stand-in synth playing on its tracks with its values),
# and every old file is as it was.
carry() {
    run "$1"
    OLD=$PWD/build/old-home
    [ -d "$OLD" ] || fail "no old home: build/carry-tests writes it"
    (cd "$OLD" && find . -type f -exec cksum {} + | sort) > "$DIR/old.sums"
    export MELODEE_OLD_HOME="$OLD" MELODEE_SCHWUNG_MODULES=build/test-modules
    start
    expect "the old project opened" melodee_track=1 melodee_events=4 melodee_tempo=1180 melodee_pad_name=TAKE_1
    grep -q 'carried over from' "$LOG" || fail "no carry-over said"
    plugins=$(field melodee_plugins)
    echo "$plugins" | grep -q '^0:ready:.*,1:ready:' || fail "the old module tracks did not open: $plugins"
    move pad 1
    autosaved
    stop
    grep -q "^last=$CARD/Melodee/Projects/Move.mldp" "$CARD/Melodee/settings" || fail "the carried project is not the one to open: $(grep last= "$CARD/Melodee/settings")"
    fresh_card_settings
    (cd "$OLD" && find . -type f -exec cksum {} + | sort) > "$DIR/old.after"
    cmp -s "$DIR/old.sums" "$DIR/old.after" || fail "the old app's files changed: $(diff "$DIR/old.sums" "$DIR/old.after")"
    echo "$LANE: $(ls "$CARD/Melodee/Projects" | tr '\n' ' '); $plugins"
}

# The web page (melodee-sample's melodee/web/) of a run alone: its status names this run's card; a folder made and
# listed; Melodee's own folder refused to delete.
web() {
    run "$1"
    start
    python3 -I tests/web_check.py "$CARD" || fail "the web page"
    stop
}

lane basics basics
lane kit kit
lane restore restore
lane transport transport
lane song song
lane looper looper
lane projects projects
lane midi midi
lane busy busy
lane modules modules
lane power power
lane carry carry
lanes
lane web web
lanes
