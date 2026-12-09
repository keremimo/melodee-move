// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "app/keys.h"
#include "melodee/engine/arp.h"
#include "melodee/model/limits.h"
#include "move/queues.h"
#include <array>
#include <atomic>
#include <cstdint>

namespace melodee { struct Project; }

// ARP and CHORD on a MIDI track and on a module track (docs/UI.md,
// "Instruments"; Kerem, 2026-12-09): MIDI effects on the notes the track
// plays as they leave it, whatever played them (its pads, its steps, MIDI
// in), as Schwung's chain puts its MIDI FX before the synth. A MIDI track's
// go out on its DEVICE channel (Midi::after_render()), a module track's into
// the module (SchwungRunner, studio.h), its print's too (prints.cpp, on a
// clock of the print's own).
//
// A keygroup keeps the engine host's arp (engine/arp.h), which only its pads
// and MIDI in reach. This is the same arp (melodee::Arp: its modes, rates,
// octaves, gate and swing) on a clock kept as the engine host keeps its own
// (ArpClock), run where the notes leave the engine host, so a step's notes
// are arpeggiated too. CHORD stacks each note in the key as a pad playing it
// would (keys.h chord_keys()); these tracks' pads send their own notes for
// it (keys.h fill_pad_map()), and Seq Record writes those, not what the
// effects make of them.
//
// Audio thread (and a render worker, for the module track it renders): no
// allocation, no lock, no waiting. The settings come from the MIDI thread
// whole (move::TripleBuffer); the clock from the audio thread a block at a
// time.
namespace app {

// One track's ARP and CHORD as the MIDI thread works them out of the model
// (fill_note_fx()).
struct NoteFxSettings {
    bool midi = false;   // a MIDI track's (Midi::after_render() plays it), else a module track's
    bool chord = false;  // CHORD on, where the pads stack chords (In-Key, Chromatic: not Prog's chords, not Drums)
    bool hold = false;   // CHORD's HOLD: a chord sounds on until the next note
    bool arp = false;    // ARP on, Note Repeat off (Repeat goes first, as on the pads)
    bool latch = false;  // ARP's HOLD: its keys stay until one is struck with none held
    bool heard = true;   // neither muted nor soloed out: the arp starts no note while not
    uint8_t mode = 0, rate = melodee::arp_default_rate, octaves = 1, gate = 60;
    uint32_t delay = 0;  // a MIDI track's DELAY when positive, device frames (the engine host adds it to what goes out)
    uint8_t channel = 1, port = 0; // a MIDI track's DEVICE channel and port: where its arp's notes go
    ChordKey key;        // the key CHORD stacks in
    bool active() const { return chord || arp; }
};
bool same(const NoteFxSettings& a, const NoteFxSettings& b);
extern const NoteFxSettings no_note_fx; // both off

// Every track's, published whole.
struct NoteFxBoard {
    std::array<NoteFxSettings, melodee::track_count> tracks {};
    uint8_t swing = 50; // the project's: the arp's every second straight note late, as the engine host swings its own
    uint16_t bar = 4 * melodee::arp_ticks_per_quarter; // the project's bar in arp ticks: a count-in's length
};
// The board for the project as it is now: `own_fx` a bit for each track whose
// ARP and CHORD these are (a MIDI track, a module track: Studio::note_fx_track()),
// `rate` the device's.
void fill_note_fx(NoteFxBoard& board, const melodee::Project& project, uint16_t own_fx, double rate);

// The arps' clock for one block, as the engine host keeps its own
// (engine_host.cpp arp_tick()): 96 ticks a quarter at the tempo playing; Play
// and Locate start it again, a count-in's end counts from there
// (count_from()); stopped, an arp's first key starts it where it fell when no
// other arp holds any. The audio thread sets it before the engine host
// renders a block (begin()) and moves it on after (finish()); every NoteFx
// reads it in between, on the render workers too.
struct ArpClock {
    uint64_t start = 0, end = 0; // the block's device frames, [start, end)
    uint32_t next = 0;           // the first tick not in an earlier block
    double next_at = 0;          // its frame, not rounded (a tick falls on the first whole frame at or after it)
    double length = 1;           // device frames a tick
    uint8_t swing = 50;
    bool running = false;        // the transport
    mutable std::atomic<uint32_t> holding {0}; // a bit for each track whose arp holds a key now
    mutable std::atomic<int64_t> started {-1}; // stopped, a first key: the frame tick 0 fell on (finish() takes it in)

    // `tempo` in tenths of a BPM at device rate `rate`; `restart`: tick 0 at the block's first frame.
    void begin(uint64_t from, unsigned frames, unsigned tempo, double rate, unsigned swing, bool running, bool restart);
    // After begin(): `tick` is the take's first after a count-in, where the engine host's arps count from 0 again
    // (engine_host.cpp tick()), so the ticks count from it, on the same frames. A tick in this block, or one passed.
    // This block's ticks before it are skipped: the count-in's last one or two, on no step of any rate (a bar is
    // whole sixteenths, 24 ticks each, and every rate's steps are a multiple of 4 ticks or 6 apart).
    void count_from(uint32_t tick);
    void finish();
    uint64_t frame_of(uint32_t tick) const; // in this block's grid (any tick from `next` on)
};

// What a studio's effects share: the settings and the clock.
struct NoteFxHub {
    move::TripleBuffer<NoteFxBoard> boards; // the MIDI thread's back(), the audio thread's front()
    ArpClock clock;
};

// Where a NoteFx's notes go. `at`: the device frame it falls on; `live`: of a
// note played by hand, so at once.
class NoteFxOut {
public:
    virtual void fx_note(uint64_t at, uint8_t key, uint8_t velocity, bool live) = 0; // velocity 0: let go
    virtual void fx_pressure(uint64_t at, uint8_t key, uint8_t value, bool live) = 0;

protected:
    ~NoteFxOut() = default;
};

// One track's CHORD then ARP. Frames are device frames, each call's not
// before the last's.
class NoteFx {
public:
    // Its first call in each block, with the settings now. A setting changed
    // takes effect: ARP off ends its notes and lets its keys go, its HOLD off
    // lets go the keys no note holds, CHORD's HOLD off the chord it kept.
    void begin(const ArpClock& clock, const NoteFxSettings& settings, unsigned track, NoteFxOut& out);
    // Something to do: on, or still holding or sounding notes it must end.
    bool active() const { return settings.active() || busy(); }
    // A note at `at` (velocity 0: let go) or its pressure. False: not the
    // effects' (off, or a key they did not take): it goes on as it came.
    bool note(uint64_t at, int key, int velocity, bool live);
    bool pressure(uint64_t at, int key, int value, bool live);
    void all_off(uint64_t at); // what it plays ends now, what it holds goes
    void reset();              // the same, sending nothing (a panic sends its own)
    // The arp's notes, and the ends of notes, due before frame `until`.
    void run(uint64_t until);
    uint64_t next_due() const; // the frame of the next of those; ~0 none

private:
    struct Input {
        bool down = false;
        uint8_t count = 0;                     // the notes it holds: itself, or CHORD's
        std::array<uint8_t, most_keys> keys {};
    };
    struct Off { uint64_t at = 0; int key = -1; };
    struct Late { uint64_t at = 0; int key = -1, velocity = 0, from = -1; uint32_t length = 0; };

    bool busy() const;
    bool plain(int key) const { return (plains[size_t(key) / 64] >> (key % 64)) & 1; }
    void set_plain(int key, bool on);
    void release(uint64_t at, int key, bool live);   // an input's notes go
    void hold_on(uint64_t at, int key, int velocity, bool live);
    void hold_off(uint64_t at, int key, bool live);
    void press(uint64_t at, int key, int velocity); // a key into the arp
    void arp_stop(uint64_t at);                     // its keys go, its notes end
    void unlatch();                                 // the keys no input holds go
    void holds(bool now);                           // the clock's `holding` bit
    uint64_t tick_frame(uint32_t tick) const;
    uint64_t next_tick(uint32_t& tick) const;       // the next tick that plays: its frame (~0 none)
    void step(uint64_t at, uint32_t tick);
    void play(uint64_t at, int key, int velocity, int from_key, uint32_t length);
    void end_arp_note(int key, uint64_t at);        // an arp note of that key sounding: its end now

    const ArpClock* clock = nullptr;
    NoteFxOut* out = nullptr;
    NoteFxSettings settings;
    unsigned track = 0;
    uint64_t block = ~uint64_t(0); // the clock's block it last began
    uint64_t now = 0;              // done before this frame
    melodee::Arp arp;
    std::array<Input, 128> inputs {};
    std::array<uint8_t, 128> refs {};    // an output key: how many inputs' notes hold it
    std::array<uint64_t, 2> plains {};   // an output key sounding as held (not the arp's): on, its off owed
    unsigned down = 0;                   // inputs held down
    int kept = -1;                       // CHORD's HOLD: the input whose chord sounds on, let go
    std::array<Off, 8> offs {};          // the arp's notes sounding: their ends
    Late late;                           // a swung arp note still to come
    uint32_t cursor = 0;                 // the first tick not yet looked at
    bool local = false;                  // stopped, its first key started the clock in this block: at `local_at`
    double local_at = 0;
    bool holding = false;
    int played = -1, from = -1;          // the arp's last note and the key it came of (pressure follows it)
};

} // namespace app
