// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "app/pad_layout.h"
#include "melodee/model/project.h"
#include <array>
#include <cstdint>

// A note track's 32 pads as the Move's Keys & Scale lays them out (its
// manual, 9.1; docs/UI.md, "Instruments"), with Melodee's own layouts:
//
// (in the Move's Rows; in two MPC Banks, In-Key and Chromatic run up in
// pad order, app/pad_layout.h)
// - In-Key, in octaves: a row an octave, a column the next note of the key
//   (a scale of more than eight notes cut at the eighth, of fewer going on
//   into the next octave on the same row);
// - In-Key, in 4ths: right the next note of the key, up a row a fourth (as
//   many notes of the key as lie within a fourth);
// - Chromatic: right a semitone, up a fourth;
// - Prog: a chord of the track's progression a pad (model/progression.h),
//   16 a bank, two banks on the 32 pads;
// - Drums: notes from 36 as a kit's pads (model/scales.h drum_key()), 16 a
//   bank, always two MPC 4x4 banks (drum_pad_number() below).
//
// The key and scale are the project's; the mode, the rows and the transpose
// the track's, kept in Melodee's own fields so the MPC opens them: In-Key in
// octaves is Melodee's Scale layout, In-Key in 4ths its Chords layout (on
// the MPC the same notes, the chord's lit), Chromatic, Prog and Drums its
// own. A pad's chord (CHORD on, model/chords.h) and a progression's chords
// are Melodee's, built on the pad's place in the key.
//
// Pure functions of the model: the MIDI thread works the pads out with them
// and hands the audio thread a PadMap (studio.h), so a pad still sounds in
// the cycle it was read.
namespace app {

enum class KeysMode : uint8_t { InKey, Chromatic, Prog, Drums, Count };
const char* keys_mode_name(KeysMode mode); // "IN-KEY", "CHROMATIC", "PROG", "DRUMS"
KeysMode keys_mode(const melodee::Track& track);
bool keys_fourths(const melodee::Track& track); // In-Key in 4ths (Chromatic always is)
void set_keys_mode(melodee::Track& track, KeysMode mode, bool fourths);

constexpr unsigned keys_pads = 32;
constexpr unsigned most_keys = 8; // a chord's notes (Melodee's notes_per_step)

// What one pad plays and how it lights: its notes (none: a Prog pad with no
// chord), whether it is the key's root, in the key at all.
struct PadNotes {
    uint8_t count = 0;
    std::array<uint8_t, most_keys> keys {};
    bool root = false, in_key = false;
};
// `pad` is the physical pad (move::Input's). In the Move's Rows, In-Key and
// Chromatic lay their notes out in rows (octaves or 4ths); in two MPC Banks
// they run up the key, or the semitones, in pad order, 1-16 on the left and
// 17-32 on the right (Kerem's reading (a); pad_layout.h pad_steps()). Prog's
// chords go by the pad's number in either layout; Drums' by its number in
// the banks (drum_pad_number()).
// `shift`: Shift + Plus / Minus, the bottom-left pad that many notes of the
// key up (In-Key; Chromatic a semitone each); not kept in the project.
PadNotes pad_notes(const melodee::Project& project, const melodee::Track& track, unsigned pad, int shift = 0);
// The same with CHORD on (`chord`) or off, whatever the track says.
PadNotes pad_notes(const melodee::Project& project, const melodee::Track& track, unsigned pad, int shift, bool chord);
// The key's notes held as a chord would be stored: lowest first.
// The bank of 16 a Prog's or Drums' pads start at (Plus / Minus, Shift + Plus / Minus).
unsigned keys_bank_count(const melodee::Track& track);

// Drums' pads are two MPC 4x4 banks in either pad layout (Kerem, 2026-11-23,
// on a user's word: a Move kit is played as the drum track's 4x4, and Rows
// spread its 16 over two rows of eight): the left 4x4 the bank of 16 in view
// from its bottom left, the right 4x4 the next 16. 0-31, as logical_pad().
constexpr uint8_t drum_pad_number(uint8_t physical) { return logical_pad(physical, PadLayout::Banks); }
constexpr uint8_t drum_pad_physical(uint8_t number) { return physical_pad(number, PadLayout::Banks); } // for lights

// The light a note track's pad shows, as the Move lights its notes: the
// key's roots in the track's colour, its other notes light grey, the rest
// dark; Prog: a chord dim, the file's root chord bright; Drums: dim, the
// last hit bright. `held`: white.
uint8_t pad_light(const PadNotes& notes, const melodee::Track& track, uint8_t track_colour, uint8_t track_dim, bool held, bool last);

// The audio thread's copy of the selected track's pads: worked out on the
// MIDI thread under the studio's lock, published whole (move::TripleBuffer).
struct PadMap {
    enum class Route : uint8_t { None, Notes, Arp, Repeat };
    int8_t track = -1;
    Route route = Route::None;
    bool full_velocity = false; // Shift + Step 10: every pad at 127
    bool latch = false;         // the arp's hold
    bool chord_hold = false;    // CHORD's hold: a chord sounds on until the next pad
    std::array<PadNotes, keys_pads> pads {};
};
// `own_fx`: a MIDI or a module track, whose ARP and CHORD work on all it plays
// (note_fx.h): its pads send their own notes, not a chord or the arp's keys.
void fill_pad_map(PadMap& map, const melodee::Project& project, unsigned track, int shift, bool full_velocity, bool own_fx = false);

// CHORD on a note that no pad worked out (a step, MIDI in; note_fx.h): the
// chord a pad playing that note would, stacked in the key (In-Key's, or a
// note outside the key as Chromatic's). The key is worked out under the
// studio's lock (chord_key()); chord_keys() is arithmetic alone, for the
// audio thread.
struct ChordKey {
    std::array<uint8_t, 12> degrees {};
    uint8_t count = 1;  // the key's notes an octave
    uint8_t root = 0;   // its root with the track's transpose, 0-11
    uint16_t mask = 1;  // a bit a semitone above the root
    uint8_t type = 1, voicing = 0, invert = 0; // CHORD's (model/chords.h)
};
ChordKey chord_key(const melodee::Project& project, const melodee::Track& track);
unsigned chord_keys(const ChordKey& key, int note, std::array<int, most_keys>& out); // its notes, low to high

// The arp's settings as Melodee's engine takes them (Command::Arp: index 0
// on, 1 mode, 2 rate, 3 octaves, 4 gate), in the order to send them: the
// settings first, on last.
std::array<std::pair<uint16_t, int16_t>, 5> arp_settings(const melodee::Track& track);

} // namespace app
