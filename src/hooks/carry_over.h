// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// What Melodee kept on the Move before the switch (docs/ONE_MELODEE.md, phase 5: melodee-move's own app, in
// /data/UserData/Melodee) carried to melodee-sample's app on the Move's card (src/hooks/move_card.cpp), once, on its
// first start. Nothing under the old home is ever written, moved or removed: its projects are read and written anew
// on the card, its other files copied.
//
//   Projects/**.mldp       each one converted (convert_project()) into <card>/Melodee/Projects, its folders beside it
//                          (<p> Loops, <p> Audio, <p> Prints) and .move-pads copied as they are
//   Kits/*.mldp            converted into <card>/Melodee/Projects/Kits, where the one app keeps its kits
//   Samples/               copied into <card>/Melodee/Samples (the browser sees only the card) where there is room
//   Move.settings          as the one app's settings (settings_lines())
//   Starred.txt, Recent.txt, Sounds, Mixdowns, Stems, MIDI, MPC 3, Ableton, SysEx, Progressions, Usage: copied
//
// Paths the projects and lists name under the old home are pointed at their copies on the card, so the card stands
// on its own; samples elsewhere (the Move's own libraries) stay where they are, and load from there.
namespace carry {

struct Report {
    bool done = false; // carried now; false: nothing to carry, or carried before
    unsigned projects = 0, kits = 0, files = 0, modules = 0, chops = 0;
    std::vector<std::string> notes; // what did not come over, or came over changed: a line each
};

// The old home's data into `card`/Melodee, when the old home holds Melodee's (Move.settings or Projects) and the card
// has no Melodee/settings yet; the settings are written last, so a carry cut short is taken up again at the next start
// (whole files only: each written beside and renamed, none written twice). `modules`: Schwung's modules folder, where
// a module track's folder is found again. Running as root (over SSH), what it made is given to the card's owner.
Report carry_over(const std::string& old_home, const std::string& card, const std::string& modules);

// An old project file's bytes as the one app reads them, or `error` with the bytes left empty:
// - a Schwung module's state, the old app's text ("melodee-move synth 1": its module, preset, values, pages' state and
//   user preset record), as the MOVE kind's JSON (module_state()); a module entry without its folder ("schwung", or
//   gone) pointed at <modules>/{sound_generators|audio_fx}/<its id>;
// - each sample's chop (the old app's MVCH section; the one app keeps a chop in the sample's own WAV) carried where
//   the sample is a WAV: the sample copied to `chopped` and the chop given as a section the one app writes into that
//   copy at its next save, never into the original;
// - the old track colours (MVPJ's track_colour) as the tracks' own colours;
// - `rebase` applied to every sample path (the old home's to their copies).
struct Converted {
    std::vector<uint8_t> bytes;
    std::string error;
    unsigned modules = 0, chops = 0;
    std::vector<std::string> notes;
};
Converted convert_project(const std::vector<uint8_t>& old_bytes, const std::string& chopped, const std::string& modules,
                          const std::function<std::string(const std::string&)>& rebase);

// An old Schwung module's state as the MOVE kind keeps it (src/hooks/schwung_modules.cpp: {"values", "preset", "pages",
// "record"}, the latter two JSON texts); empty when `old_state` is not one. `module`: its id, from the state.
std::string module_state(const std::string& old_state, bool effect, std::string* module = nullptr);

// The old Move.settings ("melodee-move settings 1", a `word value` line each) as the one app's settings (`key=value`
// lines, melodee-sample's shell/settings.h and core's model/midi_config.h); `rebase` gives last= and start= their
// projects' copies. What has no place in the one app is named in `dropped`.
std::string settings_lines(const std::string& old_settings, const std::function<std::string(const std::string&)>& rebase,
                           std::vector<std::string>* dropped = nullptr);

} // namespace carry
