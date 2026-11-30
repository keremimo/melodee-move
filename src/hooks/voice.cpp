// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// melodee-sample's device voice (its shell/voice.h) on Ableton Move: Schwung's screen reader, through its sidecar
// schwung-tts (move/speech.h: eSpeak NG with the user's voice, speed and volume), set before the app starts. The
// screen reader's text is melodee-sample's (shell/screen_reader.h); what the sidecar says is mixed into the Move's
// output by the SPI cycle (drivers/audio.cpp, move_speech().mix()). It speaks only while the user's screen reader is
// on, as Schwung saved it; a Move without Schwung's sidecar (or the simulated one) has none.
#include "hooks/voice.h"
#include "melodee/shell/voice.h"
#include <atomic>
#include <iostream>

namespace {

move::Speech speech;
bool started = false;
std::atomic<bool> reader_on {false};

// One thread asks (the app's screen thread): the sidecar started the first time.
bool enabled() {
    if (!started) {
        started = true;
        if (speech.start()) std::cerr << "melodee: speech through Schwung's screen reader (schwung-tts)\n";
    }
    const bool on = speech.enabled();
    reader_on.store(on, std::memory_order_relaxed);
    return on;
}
bool say(const std::string& text) { return speech.say(text); }
const char* state() { return speech.state(); }
unsigned said() { return speech.said(); }

const bool set = [] {
    melodee::Voice voice;
    voice.enabled = enabled;
    voice.say = say;
    voice.state = state;
    voice.said = said;
    voice.quit_hint = "Power, then Leave Melodee, goes back to Move.";
    melodee::set_device_voice(voice);
    return true;
}();

} // namespace

move::Speech& move_speech() { return speech; }
bool move_reader_on() { return reader_on.load(std::memory_order_relaxed); }
