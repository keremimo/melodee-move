// SPDX-License-Identifier: AGPL-3.0-only
#include "app/note_fx.h"
#include "app/studio.h"
#include "melodee/engine/midi_engine.h"
#include "melodee/model/midi_track.h"
#include "melodee/model/project.h"
#include <algorithm>
#include <cmath>

namespace app {

using melodee::arp_rate_ticks;
using melodee::arp_ticks_per_quarter;

namespace {

constexpr uint64_t never = ~uint64_t(0);
// A tick falls on the first whole frame at or after it, as the engine host's
// arp ticks at the start of the run its countdown runs out in.
uint64_t whole(double frame) { return frame <= 0 ? 0 : uint64_t(std::ceil(frame)); }

} // namespace

const NoteFxSettings no_note_fx {};

bool same(const NoteFxSettings& a, const NoteFxSettings& b) {
    return a.midi == b.midi && a.chord == b.chord && a.hold == b.hold && a.arp == b.arp && a.latch == b.latch && a.heard == b.heard
        && a.mode == b.mode && a.rate == b.rate && a.octaves == b.octaves && a.gate == b.gate && a.delay == b.delay
        && a.channel == b.channel && a.port == b.port
        && a.key.degrees == b.key.degrees && a.key.count == b.key.count && a.key.root == b.key.root && a.key.mask == b.key.mask
        && a.key.type == b.key.type && a.key.voicing == b.key.voicing && a.key.invert == b.key.invert;
}

void fill_note_fx(NoteFxBoard& board, const melodee::Project& project, uint16_t own_fx, double rate) {
    bool solo = false;
    for (const auto& track : project.tracks) solo = solo || (track.used() && track.mix.solo);
    board.swing = uint8_t(std::clamp<int>(project.swing, 50, 75));
    board.bar = uint16_t(std::max(1u, project.bar_ticks() / melodee::arp_tick_ticks));
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        auto& s = board.tracks[t];
        s = no_note_fx;
        if (!((own_fx >> t) & 1)) continue;
        const auto& track = project.tracks[t];
        s.midi = track.engine == melodee::EngineKind::Midi;
        const KeysMode mode = keys_mode(track);
        s.chord = track.chord && (mode == KeysMode::InKey || mode == KeysMode::Chromatic); // as the pads stack them
        s.hold = track.chord_hold;
        s.arp = track.arp && !track.repeat; // Note Repeat first, as on the pads (PadMap's route)
        s.latch = track.arp_latch;
        s.heard = !track.mix.mute && (!solo || track.mix.solo);
        s.mode = uint8_t(track.arp_mode % unsigned(melodee::ArpMode::Count));
        s.rate = uint8_t(track.arp_rate % melodee::arp_rates);
        s.octaves = uint8_t(std::clamp<unsigned>(track.arp_octaves, 1, 4));
        s.gate = uint8_t(std::clamp<unsigned>(track.arp_gate, 5, 100));
        if (s.midi) { // the engine host's track_delay(): a positive DELAY holds what goes out back
            namespace mt = melodee::midi_track;
            const int ms = track.params[size_t(mt::Delay)];
            s.delay = ms > 0 ? uint32_t(std::lround(ms * rate / 1000.0)) : 0;
            s.channel = uint8_t(std::clamp<int>(track.params[size_t(mt::Channel)], 1, 16));
            s.port = uint8_t(std::clamp<int>(track.params[size_t(mt::Port)], 0, mt::PortCount - 1));
        }
        if (s.chord) s.key = chord_key(project, track);
    }
}

// ---------------------------------------------------------------- the clock

void ArpClock::begin(uint64_t from, unsigned frames, unsigned tempo, double rate, unsigned swing_now, bool running_now, bool restart) {
    start = from;
    end = from + frames;
    length = std::max(1.0, rate * 60.0 / ((tempo ? tempo : 1200) / 10.0) / arp_ticks_per_quarter);
    swing = uint8_t(std::clamp<unsigned>(swing_now, 50, 75));
    running = running_now;
    if (restart) {
        next = 0;
        next_at = double(from);
        started.store(-1, std::memory_order_relaxed);
        return;
    }
    // Behind (the first block, or one not finished): on to the first tick from this block's start.
    if (next_at < double(from)) {
        const double behind = std::floor((double(from) - next_at) / length);
        if (behind > 1) { next += uint32_t(behind - 1); next_at += (behind - 1) * length; }
    }
    while (whole(next_at) < from) { next_at += length; ++next; }
}

void ArpClock::finish() {
    // Stopped, an arp's first key started the clock where it fell: from there.
    const int64_t at = started.exchange(-1, std::memory_order_relaxed);
    if (at >= 0) { next = 0; next_at = double(at); }
    if (next_at < double(end)) {
        const double behind = std::floor((double(end) - next_at) / length);
        if (behind > 1) { next += uint32_t(behind - 1); next_at += (behind - 1) * length; }
    }
    while (whole(next_at) < end) { next_at += length; ++next; }
}

void ArpClock::count_from(uint32_t tick) {
    if (tick > next) next_at += double(tick - next) * length;
    next = next > tick ? next - tick : 0;
}

uint64_t ArpClock::frame_of(uint32_t tick) const { return whole(next_at + double(int64_t(tick) - int64_t(next)) * length); }

// ---------------------------------------------------------------- CHORD and ARP

void NoteFx::begin(const ArpClock& c, const NoteFxSettings& s, unsigned t, NoteFxOut& o) {
    clock = &c;
    out = &o;
    track = t % melodee::track_count;
    if (block != c.start) {
        if (block != never && c.start < block) { all_off(c.start); now = c.start; } // the frames counted from the top again
        block = c.start;
        cursor = c.next;
        local = false;
        now = std::max(now, c.start);
    }
    if (same(s, settings)) return;
    const NoteFxSettings was = settings;
    settings = s;
    arp.on = s.arp;
    arp.mode = melodee::ArpMode(s.mode % unsigned(melodee::ArpMode::Count));
    arp.rate = s.rate % melodee::arp_rates;
    arp.octaves = std::clamp<unsigned>(s.octaves, 1, 4);
    arp.gate = std::clamp<unsigned>(s.gate, 5, 100);
    if (was.arp && !s.arp) arp_stop(now);         // as the engine host's arp off: its keys go, its note ends
    else if (was.latch && !s.latch) unlatch();
    if (kept >= 0 && !(s.chord && s.hold && !s.arp)) release(now, kept, false); // the chord kept on by HOLD
}

bool NoteFx::busy() const {
    if (down || kept >= 0 || arp.count || late.key >= 0 || plains[0] || plains[1]) return true;
    for (const auto& o : offs) if (o.key >= 0) return true;
    return false;
}

void NoteFx::set_plain(int key, bool on) {
    const uint64_t bit = uint64_t(1) << (key % 64);
    plains[size_t(key) / 64] = on ? plains[size_t(key) / 64] | bit : plains[size_t(key) / 64] & ~bit;
}

bool NoteFx::note(uint64_t at, int key, int velocity, bool live) {
    if (key < 0 || key > 127 || !out) return false;
    at = std::max(at, now);
    run(at);
    if (velocity <= 0) {
        Input& in = inputs[size_t(key)];
        if (!in.down) return false; // struck before the effects were on: its off as it came
        in.down = false;
        if (down) --down;
        if (settings.chord && settings.hold && !settings.arp && in.count > 1) { // HOLD: it sounds on until the next note
            if (kept >= 0 && kept != key) release(at, kept, live);
            kept = key;
            return true;
        }
        release(at, key, live);
        return true;
    }
    if (kept >= 0) release(at, kept, live); // the chord kept on goes as the next note comes
    if (!settings.active()) return false;
    if (inputs[size_t(key)].down || inputs[size_t(key)].count) release(at, key, live); // struck again before its end
    std::array<int, most_keys> chord {};
    unsigned n = 1;
    chord[0] = key;
    if (settings.chord) n = chord_keys(settings.key, key, chord);
    if (settings.arp && settings.latch && !down) { // a fresh latch: the keys it held go
        arp.clear();
        holds(false);
    }
    Input& in = inputs[size_t(key)];
    in = {};
    in.down = true;
    for (unsigned k = 0; k < n && k < most_keys; ++k) {
        const int note = chord[k];
        bool twice = false;
        for (unsigned j = 0; j < in.count; ++j) twice = twice || in.keys[j] == note;
        if (note >= 0 && note <= 127 && !twice) in.keys[in.count++] = uint8_t(note);
    }
    ++down;
    for (unsigned k = 0; k < in.count; ++k) hold_on(at, in.keys[k], velocity, live);
    return true;
}

void NoteFx::release(uint64_t at, int key, bool live) {
    Input& in = inputs[size_t(key)];
    if (in.down && down) --down;
    const Input was = in;
    in = {};
    if (kept == key) kept = -1;
    for (unsigned k = 0; k < was.count; ++k) hold_off(at, was.keys[k], live);
}

void NoteFx::hold_on(uint64_t at, int key, int velocity, bool live) {
    if (refs[size_t(key)] < 255) ++refs[size_t(key)];
    if (settings.arp) { press(at, key, velocity); return; }
    if (plain(key)) out->fx_note(at, uint8_t(key), 0, live); // held again: it sounds again
    out->fx_note(at, uint8_t(key), uint8_t(std::clamp(velocity, 1, 127)), live);
    set_plain(key, true);
}

void NoteFx::hold_off(uint64_t at, int key, bool live) {
    if (!refs[size_t(key)] || --refs[size_t(key)]) return; // another input's chord holds it too
    if (settings.arp && !settings.latch) {
        arp.release(key);
        if (!arp.count) arp.position = 0;
        holds(arp.count > 0);
    }
    if (plain(key)) { // sounding as held (it was, before the arp came on)
        out->fx_note(at, uint8_t(key), 0, live);
        set_plain(key, false);
    }
}

void NoteFx::press(uint64_t at, int key, int velocity) {
    // Stopped, with no arp holding a key: the clock starts here, so the first note plays at once.
    if (!arp.count && !clock->running && !(clock->holding.load(std::memory_order_relaxed) & ~(1u << track))) {
        local = true;
        local_at = double(at);
        cursor = 0;
        clock->started.store(int64_t(at), std::memory_order_relaxed);
    }
    arp.press(key, std::clamp(velocity, 1, 127));
    holds(arp.count > 0);
}

void NoteFx::arp_stop(uint64_t at) {
    arp.clear();
    holds(false);
    late.key = -1;
    for (auto& o : offs)
        if (o.key >= 0) {
            const int key = o.key;
            o.key = -1;
            if (out) out->fx_note(at, uint8_t(key), 0, false);
        }
    played = from = -1;
}

void NoteFx::unlatch() {
    std::array<int, 16> gone {};
    unsigned n = 0;
    for (unsigned k = 0; k < arp.count; ++k)
        if (!refs[size_t(arp.order[k] & 0x7f)]) gone[n++] = arp.order[k];
    for (unsigned k = 0; k < n; ++k) arp.release(gone[k]);
    if (!arp.count) arp.position = 0;
    holds(arp.count > 0);
}

void NoteFx::holds(bool now_holding) {
    if (now_holding == holding || !clock) return;
    holding = now_holding;
    const uint32_t bit = 1u << track;
    if (holding) clock->holding.fetch_or(bit, std::memory_order_relaxed);
    else clock->holding.fetch_and(~bit, std::memory_order_relaxed);
}

uint64_t NoteFx::tick_frame(uint32_t tick) const {
    return local ? whole(local_at + double(tick) * clock->length) : clock->frame_of(tick);
}

uint64_t NoteFx::next_tick(uint32_t& tick) const {
    if (!clock || !settings.arp || !arp.count) return never;
    const uint32_t rate = arp_rate_ticks(arp.rate);
    uint32_t at = cursor + (rate - cursor % rate) % rate;
    uint64_t frame = tick_frame(at);
    while (frame < now) { // passed while it held nothing
        at += rate;
        frame = tick_frame(at);
    }
    tick = at;
    return frame;
}

uint64_t NoteFx::next_due() const {
    uint64_t at = late.key >= 0 ? late.at : never;
    for (const auto& o : offs) if (o.key >= 0) at = std::min(at, o.at);
    uint32_t tick = 0;
    return std::min(at, next_tick(tick));
}

void NoteFx::run(uint64_t until) {
    if (!clock || !out) return;
    while (true) {
        Off* off = nullptr;
        for (auto& o : offs) if (o.key >= 0 && (!off || o.at < off->at)) off = &o;
        const uint64_t off_at = off ? off->at : never;
        const uint64_t late_at = late.key >= 0 ? late.at : never;
        uint32_t tick = 0;
        const uint64_t tick_at = next_tick(tick);
        const uint64_t at = std::min({off_at, late_at, tick_at});
        if (at >= until) break;
        if (at > now) now = at;
        if (at == off_at) { // ends first, so a note played again on the same frame sounds
            const int key = off->key;
            off->key = -1;
            out->fx_note(at, uint8_t(key), 0, false);
            continue;
        }
        if (at == late_at) {
            const Late swung = late;
            late.key = -1;
            if (settings.arp) play(at, swung.key, swung.velocity, swung.from, swung.length);
            continue;
        }
        cursor = tick + 1;
        step(at, tick);
    }
    if (until > now) now = until;
}

// One tick of the arp's rate, as the engine host's arp_tick(): its next key, a gate of the step long; every second
// straight note late as the project swings.
void NoteFx::step(uint64_t at, uint32_t tick) {
    int velocity = 0;
    const int key = arp.next(velocity);
    if (key < 0) return;
    velocity = arp.velocity_of(arp.from, velocity);
    const unsigned rate = arp_rate_ticks(arp.rate);
    const uint32_t length = uint32_t(std::max(64.0, clock->length * rate * arp.gate / 100.0));
    const double swung = melodee::arp_swing_ticks(arp.rate, (tick % (4 * arp_ticks_per_quarter)) / rate, clock->swing);
    if (swung > 0) {
        late = {at + uint64_t(clock->length * swung), key, velocity, arp.from, length};
        return;
    }
    play(at, key, velocity, arp.from, length);
}

void NoteFx::end_arp_note(int key, uint64_t at) {
    for (auto& o : offs)
        if (o.key == key) {
            o.key = -1;
            out->fx_note(at, uint8_t(key), 0, false);
        }
}

void NoteFx::play(uint64_t at, int key, int velocity, int from_key, uint32_t length) {
    played = key;
    from = from_key;
    if (!settings.heard || key < 0 || key > 127) return; // muted: it steps on, nothing sounds
    end_arp_note(key, at);
    if (plain(key)) { out->fx_note(at, uint8_t(key), 0, false); set_plain(key, false); }
    out->fx_note(at, uint8_t(key), uint8_t(std::clamp(velocity, 1, 127)), false);
    const float pressure = arp.pressure_of(from_key); // a held pad's pressure, as the engine host's arp_note()
    if (pressure > 0) out->fx_pressure(at, uint8_t(key), uint8_t(std::lround(std::clamp(pressure, 0.0f, 1.0f) * 127.0f)), false);
    Off* slot = nullptr;
    for (auto& o : offs) if (o.key < 0) { slot = &o; break; }
    if (!slot) { // no room: the one ending first ends now
        slot = &offs[0];
        for (auto& o : offs) if (o.at < slot->at) slot = &o;
        out->fx_note(at, uint8_t(slot->key), 0, false);
    }
    *slot = {at + length, key};
}

bool NoteFx::pressure(uint64_t at, int key, int value, bool live) {
    if (key < 0 || key > 127 || !out) return false;
    const Input& in = inputs[size_t(key)];
    if ((!in.down && kept != key) || !in.count) return false;
    at = std::max(at, now);
    const uint8_t amount = uint8_t(std::clamp(value, 0, 127));
    bool follows = false;
    for (unsigned k = 0; k < in.count; ++k) {
        const int note = in.keys[k];
        if (settings.arp) { // the arp's notes from it hear it (engine host: press_harder())
            arp.press_harder(note, amount / 127.0f);
            follows = follows || melodee::arp_named(from) == note;
        } else if (plain(note)) {
            out->fx_pressure(at, uint8_t(note), amount, live);
        }
    }
    if (follows && played >= 0)
        for (const auto& o : offs)
            if (o.key == played) { out->fx_pressure(at, uint8_t(played), amount, live); break; }
    return true;
}

void NoteFx::all_off(uint64_t at) {
    if (out) {
        for (const auto& o : offs) if (o.key >= 0) out->fx_note(at, uint8_t(o.key), 0, false);
        for (int key = 0; key < 128; ++key) if (plain(key)) out->fx_note(at, uint8_t(key), 0, false);
    }
    reset();
}

void NoteFx::reset() {
    arp.clear();
    holds(false);
    inputs = {};
    refs = {};
    plains = {};
    down = 0;
    kept = -1;
    offs = {};
    late = {};
    played = from = -1;
}

// ---------------------------------------------------------------- a module track's (studio.h)

const NoteFxSettings& SchwungRunner::fx_settings(int t) const {
    if (t < 0 || t >= int(melodee::track_count)) return no_note_fx;
    const auto& s = fx_hub->boards.front().tracks[size_t(t)];
    return s.midi ? no_note_fx : s;
}

bool SchwungRunner::fx_begin() {
    if (!fx_hub) return false;
    const auto& clock = fx_hub->clock;
    if (clock.start != fx_block) {
        fx_block = clock.start;
        fx_at = 0;
    }
    const int t = fx_track.load(std::memory_order_relaxed);
    if (t != fx_was) { // another track's now (two tracks traded places): what it played for the last ends
        fx.all_off(clock.start + fx_at);
        fx_was = t;
    }
    fx.begin(clock, fx_settings(t), unsigned(std::max(t, 0)), *this);
    return fx.active();
}

void SchwungRunner::midi(uint8_t status, uint8_t data1, uint8_t data2) {
    const uint8_t kind = status & 0xf0;
    const bool key = kind == 0x90 || kind == 0x80, touch = kind == 0xa0, all = kind == 0xb0 && (data1 == 123 || data1 == 120);
    if ((key || touch || all) && fx_begin()) {
        const uint64_t at = fx_hub->clock.start + fx_at;
        if (all) fx.all_off(at);
        else if (touch ? fx.pressure(at, data1, data2, false) : fx.note(at, data1, kind == 0x90 ? data2 : 0, false)) return;
    }
    player.midi(status, data1, data2);
}

void SchwungRunner::silence() {
    fx.reset(); // the module's notes cut below: none is owed an end
    player.midi(0xb0, 64, 0);
    player.midi(0xb0, 123, 0);
}

void SchwungRunner::render(float* left, float* right, unsigned frames) {
    rendered += frames;
    if (!fx_begin()) {
        player.render_add(left, right, frames);
        fx_at += frames;
        return;
    }
    // Split where the arp plays or a note ends, so each reaches the module where it falls, as the sequencer's do.
    uint64_t at = fx_hub->clock.start + fx_at;
    const uint64_t end = at + frames;
    unsigned done = 0;
    while (at < end) {
        fx.run(at + 1); // what falls on this frame, before it sounds
        const uint64_t next = std::clamp<uint64_t>(fx.next_due(), at + 1, end);
        player.render_add(left + done, right + done, unsigned(next - at));
        done += unsigned(next - at);
        at = next;
    }
    fx_at += frames;
}

void SchwungRunner::fx_note(uint64_t, uint8_t key, uint8_t velocity, bool) {
    player.midi(velocity ? 0x90 : 0x80, key, velocity);
}

void SchwungRunner::fx_pressure(uint64_t, uint8_t key, uint8_t value, bool) { player.midi(0xa0, key, value); }

} // namespace app
