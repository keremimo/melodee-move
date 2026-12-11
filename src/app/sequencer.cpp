// SPDX-License-Identifier: AGPL-3.0-only
#include "app/sequencer.h"
#include "app/song_desk.h"
#include "app/screen.h"
#include "app/studio.h"
#include "app/pad_layout.h"
#include "move/display.h"
#include "move/font.h"
#include "ui/seq_widgets.h"
#include "ui/track_style.h"
#include "ui/widgets.h"
#include "melodee/engine/arp.h"
#include "melodee/engine/effect_info.h"
#include "melodee/engine/engine_info.h"
#include "melodee/model/lane_value.h"
#include "melodee/model/generators.h"
#include "melodee/model/pad_params.h"
#include "melodee/model/scales.h"
#include "melodee/model/scene_links.h"
#include "melodee/shell/free_length.h"
#include "melodee/shell/record_place.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>

namespace app {
namespace {

using melodee::Command;
using melodee::Pattern;
using Type = melodee::Command::Type;
using bindings::Job;
constexpr auto lock_linger = std::chrono::milliseconds(900);
constexpr auto tap_window = std::chrono::milliseconds(2000);

uint64_t lane_id(unsigned track, unsigned number, unsigned param, unsigned pad) {
    return uint64_t(track) << 32 | uint64_t(number) << 16 | uint64_t(param) << 8 | pad;
}

std::string number_text(int value) { return std::to_string(value); }

// A kit page's knob by its name, as a lane of the last pad (kit_play's TUNE,
// LEVEL ... and whatever page names its knobs the same).
int pad_lane_named(const std::string& name) {
    using P = melodee::PadParam;
    struct Named { const char* name; P param; };
    static const Named named[] {{"TUNE", P::Pitch}, {"PITCH", P::Pitch}, {"FINE", P::Fine}, {"LEVEL", P::Level}, {"PAN", P::Pan},
                                {"ATTACK", P::Attack}, {"DECAY", P::Decay}, {"SUSTAIN", P::Sustain}, {"RELEASE", P::Release},
                                {"CUTOFF", P::FilterCutoff}, {"RESO", P::FilterResonance}, {"RESONANCE", P::FilterResonance},
                                // kit depth's pad pages, by their full names
                                {"FINE TUNE", P::Fine}, {"OFFSET", P::Offset}, {"SEND A", P::SendA}, {"SEND B", P::SendB},
                                {"SEND C", P::SendC}, {"SEND D", P::SendD}, {"POSITION", P::CloudPosition}, {"SIZE", P::CloudSize},
                                {"DENSITY", P::CloudDensity}, {"SCAN", P::CloudScan}, {"SPREAD", P::CloudSpread}};
    for (const auto& n : named)
        if (name == n.name) return int(melodee::motion_pad_param(n.param));
    return -1;
}

} // namespace

Sequencer::Sequencer(Studio& owner) : studio(owner), ring(std::make_unique<melodee::CaptureRing>()) {
    pad_keys.fill(-1);
    pad_slices.fill(-1);
    pad_tracks.fill(-1);
    loop_sent.fill(-1);
}

Sequencer::~Sequencer() = default;

uint32_t Sequencer::ms_now() const {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count());
}

// ---------------------------------------------------------------- patterns

Pattern& Sequencer::pattern(unsigned track, unsigned n) { return studio.patterns().at[track % melodee::track_count][n % melodee::pattern_count]; }
Pattern& Sequencer::pattern() { return pattern(studio.track(), number(studio.track())); }
unsigned Sequencer::number(unsigned track) const { return studio.project().tracks[track % melodee::track_count].pattern % melodee::pattern_count; }
uint32_t Sequencer::bar_ticks() const { return std::max(1u, studio.project().bar_ticks()); }
bool Sequencer::kit() const { return studio.current().engine == melodee::EngineKind::Sampler; }
int Sequencer::lane_key() const { return kit() ? int(studio.current().step_note()) : -1; }

Pattern Sequencer::copy_for(unsigned track, unsigned n) const {
    const auto& source = studio.patterns().at[track % melodee::track_count][n % melodee::pattern_count];
    Pattern played = melodee::played_pattern(source, studio.project().tracks[track % melodee::track_count].speed);
    if (!lanes_off.empty())
        played.motion.erase(std::remove_if(played.motion.begin(), played.motion.end(),
                                           [&](const melodee::MotionPoint& m) { return lane_off(track, n, m.param, m.pad); }),
                            played.motion.end());
    return played;
}

void Sequencer::sync(unsigned track, unsigned n) {
    send_played(track, n);
    studio.changed();
}

void Sequencer::send_played(unsigned track, unsigned n) {
    Command c {Type::PatternData, uint8_t(track), uint8_t(n)};
    c.data = new Pattern(copy_for(track, n)); // freed once the audio thread hands it back (Studio::take_back)
    if (!studio.send(c)) delete c.data;
}

void Sequencer::lanes_again(int track) {
    uint64_t last = ~uint64_t(0);
    for (const auto& lane : lanes_off) {
        uint64_t pattern_of = lane.first >> 16; // its track and pattern (lane_id())
        unsigned t = unsigned(lane.first >> 32), n = unsigned(pattern_of & 0xffff);
        if ((track >= 0 && t != unsigned(track)) || pattern_of == last) continue; // ordered: one send a pattern
        last = pattern_of;
        if (t < melodee::track_count && n < melodee::pattern_count) send_played(t, n);
    }
}

void Sequencer::tracks_moved(unsigned from, unsigned to) {
    auto swap_track = [&](unsigned t) { return t == from ? to : t == to ? from : t; };
    std::map<unsigned, unsigned> starts;
    for (const auto& [key, packed] : loop_starts)
        starts[swap_track(key / melodee::pattern_count) * melodee::pattern_count + key % melodee::pattern_count] = packed;
    loop_starts.swap(starts);
    std::map<uint64_t, bool> lanes;
    for (const auto& [id, off] : lanes_off)
        lanes[uint64_t(swap_track(unsigned(id >> 32))) << 32 | (id & 0xffffffffu)] = off;
    lanes_off.swap(lanes);
    loop_sent[from % melodee::track_count] = loop_sent[to % melodee::track_count] = -1;
}

void Sequencer::sync_track(unsigned track) {
    for (unsigned n = 0; n < melodee::pattern_count; ++n)
        if (!pattern(track, n).events.empty() || !pattern(track, n).motion.empty() || n == number(track)) sync(track, n);
}

int Sequencer::next_empty(unsigned track, unsigned after) const {
    const auto& bank = studio.patterns().at[track % melodee::track_count];
    for (unsigned k = 1; k <= melodee::pattern_count; ++k) {
        unsigned n = (after + k) % melodee::pattern_count;
        if (bank[n].empty() && bank[n].motion.empty()) return int(n);
    }
    return -1;
}

void Sequencer::launch(unsigned track, unsigned n) {
    track %= melodee::track_count;
    n %= melodee::pattern_count;
    auto& t = studio.project().tracks[track];
    auto& p = pattern(track, n);
    if (studio.playing() && p.is_free()) { // an empty one plays as long as the one playing (Melodee's)
        const auto& now = pattern(track, studio.host().pattern_of(track));
        if (!now.is_free()) { seq::set_length(p, now.length, studio.project().max_length()); sync(track, n); }
    }
    if (t.chained()) {
        t.chain_count = 0;
        studio.send({Type::Chained, uint8_t(track), 0, 0, 0});
    }
    t.pattern = uint8_t(n);
    t.off = false; // a launch ends off (sequence links)
    studio.send({Type::Pattern, uint8_t(track), 0, 0, int16_t(n)});
    if (track == studio.track()) pages[track] = 0;
    if (studio.project().seq_tempo && studio.project().pattern_tempo[n])
        studio.send({Type::SeqTempo, 0, 0, uint16_t(n), 1});
    studio.changed();
}

void Sequencer::chain(unsigned track, const std::vector<uint8_t>& numbers) {
    track %= melodee::track_count;
    if (numbers.size() < 2) { if (!numbers.empty()) launch(track, numbers.front()); return; }
    launch(track, numbers.front());
    auto& t = studio.project().tracks[track];
    t.chain_count = uint8_t(std::min<size_t>(numbers.size(), melodee::max_chain));
    for (unsigned k = 0; k < t.chain_count; ++k) t.chain[k] = numbers[k];
    t.chain_at = 0;
    studio.send({Type::Chained, uint8_t(track), 0, 0, 1});
    studio.changed();
}

uint32_t Sequencer::stopped_tracks() const {
    return studio.playing() && !studio.song_desk().song_playing() ? studio.host().stopped_tracks() : 0;
}

void Sequencer::pick(unsigned track, unsigned n) {
    launch(track, n);
    if (studio.song_desk().song_playing()) return; // the song plays the tracks: nothing is kept
    auto& project = studio.project();
    melodee::keep_pick(project, project.scene, track % melodee::track_count, int(n % melodee::pattern_count), stopped_tracks());
}

void Sequencer::pick_off(unsigned track) {
    track %= melodee::track_count;
    auto& t = studio.project().tracks[track];
    if (t.chained()) {
        t.chain_count = 0;
        studio.send({Type::Chained, uint8_t(track), 0, 0, 0});
    }
    t.off = true;
    studio.send({Type::Pattern, uint8_t(track), 0, 0, int16_t(-1)}); // off from the next bar (stopped: from Play)
    if (!studio.song_desk().song_playing())
        melodee::keep_pick(studio.project(), studio.project().scene, track, melodee::scene_stops, stopped_tracks());
    studio.changed();
}

void Sequencer::capture_scene(unsigned n) {
    melodee::keep_all(studio.project(), n % melodee::pattern_count, stopped_tracks());
    studio.changed();
}

void Sequencer::clear_scene(unsigned n) {
    n %= melodee::pattern_count;
    melodee::forget_scene(studio.project(), n);
    studio.project().scenes[n] = melodee::Scene {};
    studio.changed();
}

void Sequencer::launch_scene(unsigned n) {
    n %= melodee::pattern_count;
    auto& project = studio.project();
    const bool kept = melodee::scene_kept(project, n);
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        auto& track = project.tracks[t];
        if (!track.used()) continue;
        if (!kept) { // nothing kept: the column, as before links
            if (t == studio.track() || !pattern(t, n).empty()) launch(t, n);
            continue;
        }
        const int target = melodee::scene_target(track, n);
        if (target == melodee::scene_plays_on) continue;
        if (target == melodee::scene_stops) {
            if (track.chained()) { track.chain_count = 0; studio.send({Type::Chained, uint8_t(t), 0, 0, 0}); }
            track.off = true;
            studio.send({Type::Pattern, uint8_t(t), 0, 0, int16_t(-1)});
            continue;
        }
        launch(t, unsigned(target));
    }
    project.scene = uint8_t(n);
    studio.changed();
    if (auto tempo = project.scenes[n].tempo) studio.send({Type::SceneTempo, 0, 0, 0, int16_t(tempo)});
    studio.song_desk().scene_launched(n); // jam capture: a marker where it takes over
}

bool Sequencer::copy_pattern(unsigned track, unsigned from, unsigned to_track, unsigned to) {
    if (track == to_track && from == to) return false;
    pattern(to_track, to) = pattern(track, from);
    sync(to_track, to);
    return true;
}

void Sequencer::clear_pattern(unsigned track, unsigned n) {
    auto& p = pattern(track, n);
    p.clear_notes_and_motion();
    p.free = true;
    sync(track, n);
}

// ---------------------------------------------------------------- pages and the loop

// Sixteen steps a page (twelve for a triplet Q), but a bar's where a bar is fewer steps that do not fill
// the page evenly (3/4 or 6/8 at 1/16: twelve, the rest dark): the steps are a bar (UI.md), so pages and
// bars agree, as Left/Right, Loop Mode's bars and Shift + Left/Right count them.
unsigned Sequencer::page_steps() const {
    const auto& p = const_cast<Sequencer*>(this)->pattern();
    const unsigned steps = seq::page_steps(p);
    const uint32_t q = std::max(1u, p.q()), bar = bar_ticks();
    if (bar % q == 0) {
        const unsigned in_bar = bar / q;
        if (in_bar > 0 && in_bar < steps && steps % in_bar != 0) return in_bar;
    }
    return steps;
}

unsigned Sequencer::page() const {
    unsigned t = studio.track();
    if (follow && studio.playing() && steps_down.empty()) {
        int position = studio.host().position_of(t);
        if (position >= 0) {
            auto& p = const_cast<Sequencer*>(this)->pattern();
            // Kept as the page in view: a step pressed now goes there, and stays there while it is held.
            pages[t] = int(unsigned(position) / std::max(1u, p.q()) / page_steps());
            return unsigned(pages[t]);
        }
    }
    // Within the pattern and its spare page, as set_page() keeps it: a length made
    // shorter (Loop held + the wheel, SEQ's LEN) leaves no page past them, kept so (a
    // step on the spare page then makes it a bar longer, the page staying on that bar).
    auto& p = const_cast<Sequencer*>(this)->pattern();
    unsigned steps = page_steps();
    int last = int((p.length + p.q() * steps - 1) / std::max(1u, p.q() * steps));
    pages[t] = std::clamp(pages[t], 0, std::max(0, last));
    return unsigned(pages[t]);
}

void Sequencer::set_page(int to) {
    auto& p = pattern();
    unsigned steps = page_steps();
    int last = int((p.length + p.q() * steps - 1) / (p.q() * steps)); // one page past the end: spare steps
    pages[studio.track()] = std::clamp(to, 0, std::min(last, int(melodee::max_bars * bar_ticks() / (p.q() * steps)) - 1));
    follow = false;
}

unsigned Sequencer::step_of(unsigned index) const { return page() * page_steps() + index; }

unsigned Sequencer::loop_from(unsigned track, unsigned n) const {
    auto at = loop_starts.find(track * melodee::pattern_count + n);
    return at == loop_starts.end() ? 0 : at->second;
}

void Sequencer::set_loop(unsigned from_bar, unsigned to_bar) {
    if (to_bar <= from_bar) std::swap(from_bar, to_bar);
    if (to_bar == from_bar) ++to_bar;
    unsigned t = studio.track(), n = number(t);
    auto& p = pattern();
    uint32_t bar = bar_ticks();
    if (from_bar == 0) {
        loop_starts.erase(t * melodee::pattern_count + n);
        seq::set_length(p, to_bar * bar, studio.project().max_length());
    } else {
        loop_starts[t * melodee::pattern_count + n] = from_bar;
        if (p.length < to_bar * bar) seq::set_length(p, to_bar * bar, studio.project().max_length());
        // The loop's end beyond its start, kept as the length while it loops from a later bar.
        loop_starts[t * melodee::pattern_count + n] = from_bar | (to_bar << 16);
    }
    loop_sent[t] = -1; // tick() sends the editor's loop
    sync(t, n);
}

void Sequencer::loop_bar(unsigned bar) {
    unsigned t = studio.track(), n = number(t);
    bar = std::min<unsigned>(bar, melodee::max_bars - 1);
    loop_starts[t * melodee::pattern_count + n] = bar | ((bar + 1) << 16);
    if (loops_for.empty()) loops_for = studio.project_path();
    loop_sent[t] = -1; // tick() sends the editor's loop
    studio.settings_changed();
}

void Sequencer::loop_off() {
    unsigned t = studio.track(), n = number(t);
    loop_starts.erase(t * melodee::pattern_count + n);
    loop_sent[t] = -1; // tick() sends it off
    studio.settings_changed();
}

// ---------------------------------------------------------------- the keys

std::vector<uint8_t> Sequencer::step_keys() const {
    if (kit()) return {uint8_t(studio.current().step_note())};
    if (!keys_down.empty()) return keys_down;
    return {studio.current().last_note};
}

int Sequencer::step_pitch() const { return kit() && studio.pitches() ? last_pitch : 0; }

bool Sequencer::pitch_pad(unsigned physical) const {
    return kit() && studio.pitches() && logical_pad(physical, PadLayout::Banks) >= 16; // 16 Pitches: two MPC banks in either layout
}

int Sequencer::held_step() const { return steps_down.empty() ? -1 : int(step_of(steps_down.front())); }

void Sequencer::tap(Clock::time_point now) {
    if (!taps.empty() && now - taps.back() > tap_window) taps.clear();
    taps.push_back(now);
    if (taps.size() > 5) taps.erase(taps.begin());
    if (taps.size() < 2) { studio.say("TAP AGAIN"); return; }
    double ms = std::chrono::duration<double, std::milli>(taps.back() - taps.front()).count() / double(taps.size() - 1);
    if (ms <= 0) return;
    studio.set_tempo(unsigned(std::lround(600000.0 / ms)));
}

void Sequencer::fill(bool on) {
    if (fill_on == on) return;
    fill_on = on;
    studio.send({Type::Fill, 0, 0, 0, int16_t(on)});
}

std::string Sequencer::bars_shown() const {
    const auto& p = const_cast<Sequencer*>(this)->pattern();
    const uint64_t page_ticks = uint64_t(std::max(1u, p.q())) * page_steps(), bar = std::max(1u, bar_ticks());
    const uint64_t first = page() * page_ticks / bar + 1, last = ((page() + 1) * page_ticks - 1) / bar + 1;
    return last > first ? "BARS " + std::to_string(first) + "-" + std::to_string(last) : "BAR " + std::to_string(first);
}

bool Sequencer::job(Job job, const bindings::Use& use) {
    auto& p = pattern();
    unsigned t = studio.track(), n = number(t);
    // A short page (a triplet Q's twelve, a 3/4 bar's): the steps past it are dark and edit nothing (not the next page's).
    if (use.control == bindings::Control::Step && unsigned(use.index) >= page_steps() &&
        (job == Job::ToggleStep || job == Job::ClearStep || job == Job::CopyStep || job == Job::NoteOnStep || job == Job::StepLengthTo ||
         job == Job::ClearStepNotes))
        return true;
    int lane = lane_key();
    uint32_t q = p.q();
    auto held_span = [&] { return seq::step_span(p, unsigned(held_step())); };
    auto bar_span = [&] { return seq::bar_span(unsigned(held_step()), bar_ticks()); };
    switch (job) {
    // Steps (11): an empty step pressed gets its note at once, so held, its
    // knobs lock it (the Move's and Push's); a step with notes is cleared by a
    // tap (ClearStep, as it is let go), held it keeps them for its turns.
    case Job::ToggleStep: {
        clear_on_tap = -1;
        unsigned step = step_of(unsigned(use.index));
        if (seq::any_in(p, seq::step_span(p, step), lane)) { clear_on_tap = int(step); return true; }
        if (seq::step_tick(p, step) >= p.length) { // past the end: a spare step lengthens it to its bar (Melodee's)
            uint32_t bar = bar_ticks();
            seq::set_length(p, (seq::step_tick(p, step) / bar + 1) * bar, studio.project().max_length());
        }
        bool added = seq::toggle_step(p, step, lane, step_keys(), 100, step_pitch());
        if (added && p.is_free()) p.free = false;
        sync(t, n);
        return true;
    }
    case Job::ClearStep: { // the step as it was pressed: the page may have followed the playhead on meanwhile
        bool clear = use.tap && clear_on_tap >= 0 && unsigned(clear_on_tap) % page_steps() == unsigned(use.index);
        unsigned step = clear ? unsigned(clear_on_tap) : step_of(unsigned(use.index));
        clear_on_tap = -1;
        if (clear && seq::clear_step(p, step, lane)) sync(t, n);
        return true;
    }
    case Job::ClearStepNotes: { // Delete held + Step: the step's notes go, held or not (Loop Mode's Delete + Step clears a bar)
        unsigned step = step_of(unsigned(use.index));
        clear_on_tap = -1;
        if (seq::clear_step(p, step, lane)) { sync(t, n); studio.say("STEP " + std::to_string(step % page_steps() + 1) + " CLEARED"); }
        else studio.say("STEP IS EMPTY");
        return true;
    }
    case Job::StepVelocity: seq::add_velocity(p, held_span(), lane, use.delta); sync(t, n); return true;
    case Job::StepLength: seq::add_length(p, held_span(), lane, use.delta * std::max<int>(1, int(q) / 10)); sync(t, n); return true;
    case Job::StepLengthTo: {
        unsigned to = step_of(unsigned(use.index));
        if (int(to) <= held_step()) return true;
        seq::length_to(p, held_span(), lane, seq::step_tick(p, to) + q);
        sync(t, n);
        return true;
    }
    case Job::TransposeStep: case Job::TransposeStepOctave: {
        int by = (job == Job::TransposeStepOctave ? 12 : 1) * (use.control == bindings::Control::Plus ? 1 : -1);
        seq::transpose(p, held_span(), lane, by, kit());
        sync(t, n);
        return true;
    }
    case Job::NudgeStep: case Job::NudgeStepFine: case Job::NudgeStepWhole: {
        int sign = use.control == bindings::Control::Right ? 1 : -1;
        int by = job == Job::NudgeStepWhole ? int(q) : job == Job::NudgeStepFine ? int(melodee::ticks_per_quarter / 96) : std::max(1, int(q) / 10); // fine: a 96th of a quarter, as before 960
        seq::nudge(p, held_span(), lane, sign * by);
        sync(t, n);
        return true;
    }
    case Job::StepMotion: lock_turn(unsigned(use.index), use.delta); return true;
    case Job::StepTrig: trig_page = !trig_page; knob_shown = -1; return true;
    case Job::NoteOnStep: {
        int key = studio.stamp(unsigned(use.index)).key.load(std::memory_order_acquire);
        if (key < 0 || held_step() < 0) return true;
        // the steps stay on their lane; 16 Pitches' right 16 put the pad at their pitch, or take that one off
        seq::toggle_key(p, unsigned(held_step()), uint8_t(key & 0xff), 100, pitch_pad(unsigned(use.index)) ? int(int8_t(key >> 8)) : seq::any_pitch);
        sync(t, n);
        return true;
    }
    case Job::QuantizePad: {
        int key = studio.stamp(unsigned(use.index)).key.load(std::memory_order_acquire);
        if (key < 0) return true;
        seq::quantize(p, key, workflow.quantize);
        sync(t, n);
        studio.say("QUANTIZED " + std::to_string(workflow.quantize) + "%");
        return true;
    }
    case Job::ClearPad: {
        int key = studio.stamp(unsigned(use.index)).key.load(std::memory_order_acquire);
        if (key < 0) return true;
        if (seq::clear_lane(p, uint8_t(key))) { sync(t, n); studio.say("NOTES DELETED"); }
        else if (key >= int(melodee::sampler_first_note)) { // the kit pad the key plays (whatever the pad layout)
            studio.set_pad(t, unsigned(key) - melodee::sampler_first_note, melodee::PadSound {});
            studio.say("PAD EMPTIED");
        }
        return true;
    }
    case Job::CopyStep: {
        unsigned step = step_of(unsigned(use.index));
        if (copy_from < 0) { copy_from = int(step); copy_to = int(step); studio.say("STEP COPIED"); return true; }
        if (use.held_step >= 0 && !steps_down.empty() && copy_to == copy_from && step_of(steps_down.front()) == unsigned(copy_from)) {
            copy_to = int(step); // the first held, the last pressed: a range
            studio.say("STEPS COPIED");
            return true;
        }
        int from = std::min(copy_from, copy_to), to = std::max(copy_from, copy_to);
        seq::Span source {seq::step_span(p, unsigned(from)).from, seq::step_span(p, unsigned(to)).to};
        uint32_t shift = seq::step_tick(p, step) - seq::step_tick(p, unsigned(from)) * (step >= unsigned(from) ? 1 : 0);
        if (step < unsigned(from)) { // pasted earlier: as far back
            uint32_t back = seq::step_tick(p, unsigned(from)) - seq::step_tick(p, step);
            seq::Span target {source.from >= back ? source.from - back : 0, source.to - back};
            seq::copy_span(p, source, target, lane);
            sync(t, n);
            studio.say("PASTED");
            return true;
        }
        seq::Span target {source.from + shift, source.to + shift};
        seq::copy_span(p, source, target, lane);
        sync(t, n);
        studio.say("PASTED");
        return true;
    }
    // Patterns (12.3, 12.4, Shift + Steps 14-16).
    case Job::DuplicatePattern: {
        int to = next_empty(t, n);
        if (to < 0) { studio.say("NO EMPTY PATTERN"); return true; }
        copy_pattern(t, n, t, unsigned(to));
        launch(t, unsigned(to));
        studio.say("PATTERN " + std::to_string(to + 1));
        return true;
    }
    case Job::DeleteCurrentPattern:
        clear_pattern(t, n);
        studio.say("PATTERN " + std::to_string(n + 1) + " CLEARED");
        return true;
    case Job::NewPattern: {
        int to = next_empty(t, n);
        if (to < 0) { studio.say("NO EMPTY PATTERN"); return true; }
        launch(t, unsigned(to));
        studio.say("NEW PATTERN " + std::to_string(to + 1));
        return true;
    }
    // Halve and double (Shift + Step 15, Loop held + Left / Right, the SEQ sheet's rows): Loop held for them is no fill.
    case Job::DoubleLoop: fill(false); double_seq(); return true;
    case Job::HalfLoop: fill(false); half_seq(); return true;
    case Job::PatternSpeed: fill(false); half_speed(use.control == bindings::Control::Left); return true;
    case Job::TransposePattern: case Job::TransposePatternOctave: { // Loop held + Plus / Minus: every note, a semitone (long: an octave)
        fill(false);
        int by = (job == Job::TransposePatternOctave ? 12 : 1) * (use.control == bindings::Control::Plus ? 1 : -1);
        seq::transpose(p, {0, UINT32_MAX}, -1, by, kit());
        sync(t, n);
        std::string text = "P" + std::to_string(n + 1) + (by > 0 ? " +" : " ") + std::to_string(by);
        studio.name_step("TRANSPOSE " + text, int(t));
        studio.say("TRANSPOSE " + text);
        return true;
    }
    case Job::Quantize:
        seq::quantize(p, -1, workflow.quantize);
        sync(t, n);
        studio.say("QUANTIZED " + std::to_string(workflow.quantize) + "%");
        return true;
    // Bars (9.5): Left / Right a page, Shift sixteen bars.
    case Job::Bar:
        set_page(int(page()) + (use.control == bindings::Control::Right ? 1 : -1));
        studio.say(bars_shown());
        return true;
    case Job::Bar16: { // sixteen bars, however many pages they are (two bars a page at Q 1/8, half a bar at 1/32)
        const uint64_t page_ticks = uint64_t(q) * page_steps();
        const int pages16 = int(std::max<uint64_t>(1, 16ull * bar_ticks() / std::max<uint64_t>(page_ticks, 1)));
        set_page(int(page()) + (use.control == bindings::Control::Right ? pages16 : -pages16));
        studio.say(bars_shown());
        return true;
    }
    case Job::LoopLength: case Job::LoopLengthFine: {
        fill(false); // Loop held to change the length, not a fill: the one its hold began stops at the first detent
        uint32_t by = job == Job::LoopLengthFine ? melodee::sixteenth_ticks : bar_ticks();
        int64_t length = int64_t(p.length) + int64_t(use.delta) * by;
        if (job == Job::LoopLength) length = (length + by / 2) / by * by;
        seq::set_length(p, uint32_t(std::max<int64_t>(length, by)), studio.project().max_length());
        sync(t, n);
        length_until = Clock::now() + lock_linger;
        return true;
    }
    // Loop Mode's own bars, from a Play screen (the Loop screen has them first).
    case Job::NoteOnBar: {
        int key = studio.stamp(unsigned(use.index)).key.load(std::memory_order_acquire);
        if (key >= 0 && held_step() >= 0) { seq::toggle_key_every_step(p, bar_span(), uint8_t(key), 100); sync(t, n); }
        return true;
    }
    // Recording (14.1) and Capture (14.3).
    case Job::Record: press_record(); return true;
    case Job::Recall:
        if (!capture()) studio.say("NOTHING TO CAPTURE");
        return true;
    case Job::ClearRecall: clear_capture(); studio.say("CAPTURE CLEARED"); return true;
    // Motion lanes (14.2.1-3).
    case Job::DeleteMotion: {
        Lane lane_of;
        // No lane, or no motion on it: not the sequencer's, so the knob's value
        // goes back to its start instead (move-projects' Screen::reset_knob(),
        // Melodee's Erase + pot).
        if (!knob_lane(unsigned(use.index), lane_of)) return false;
        if (!p.clear_lane(lane_of.param, lane_of.pad)) return false;
        sync(t, n);
        studio.say(lane_of.name + " CLEARED");
        return true;
    }
    case Job::ToggleMotion: {
        Lane lane_of;
        if (!knob_lane(unsigned(use.index), lane_of)) { studio.say("NO LANE"); return true; }
        toggle_lane(t, n, lane_of.param, lane_of.pad);
        studio.say(lane_of.name + (lane_off(t, n, lane_of.param, lane_of.pad) ? " OFF" : " ON"));
        return true;
    }
    // The sequencer's screens.
    case Job::LoopMode: studio.open("loop"); return true;
    case Job::ToggleSession: studio.open("session"); return true;
    case Job::PeekSession: studio.push("session"); peek_session = true; return true; // over what was there: let go, back to it
    case Job::Fill: if (studio.playing()) fill(true); return true;
    default: return false;
    }
}

void Sequencer::lock_turn(unsigned knob, int delta) {
    if (held_step() < 0) return;
    auto& p = pattern();
    unsigned t = studio.track(), n = number(t);
    auto span = seq::step_span(p, unsigned(held_step()));
    if (trig_page) {
        if (knob < unsigned(seq::Trig::Count)) seq::set_trig(p, span, lane_key(), seq::Trig(knob), delta);
        knob_shown = int(knob);
        knob_until = Clock::now() + lock_linger;
        sync(t, n);
        return;
    }
    Lane lane;
    if (!knob_lane(knob, lane)) { studio.say("NO LOCK HERE"); return; }
    int value = 0;
    if (!seq::lock_of(p, span, lane.param, lane.pad, value)) value = melodee::lane_own(studio.project(), t, lane.param, lane.pad);
    value = std::clamp(value + delta, std::min(lane.low, lane.high), std::max(lane.low, lane.high));
    if (!seq::any_in(p, span, lane_key())) { studio.say("STEP IS EMPTY"); return; }
    seq::lock(p, span, lane_key(), lane.param, lane.pad, value);
    knob_shown = int(knob);
    knob_until = Clock::now() + lock_linger;
    sync(t, n);
}

void Sequencer::after(Job job, const bindings::Use& use) {
    // Seq Record: a knob moved while recording is written as Motion where the playhead is (14.2).
    if (!rec || !studio.playing() || studio.host().count_in()) return;
    unsigned t = studio.track();
    Lane lane;
    bool knob = (job == Job::TurnKnob || job == Job::TurnKnobFine) && knob_lane(unsigned(use.index), lane);
    if (job == Job::TrackLevel) { lane.param = melodee::motion_level; lane.pad = 0; knob = true; }
    if (!knob) return;
    int position = studio.host().position_of(t);
    if (position < 0) return;
    auto& p = pattern();
    melodee::MotionPoint m;
    m.tick = melodee::wrap_tick(position, p.length);
    m.param = uint8_t(lane.param);
    m.pad = uint8_t(lane.pad);
    m.value = int16_t(melodee::lane_own(studio.project(), t, lane.param, lane.pad));
    if (p.write_motion(m)) sync(t, number(t));
}

bool Sequencer::knob_lane(unsigned knob, Lane& lane) const {
    unsigned t = studio.track();
    auto* top = studio.top();
    if (!top) return false;
    unsigned param = 0, pad = 0;
    bool found = top->knob_lane(knob, param, pad);
    Knob shown = top->knob(knob);
    if (!found && kit()) { // a kit page's knob by its name: the last pad's value
        int named = pad_lane_named(shown.name);
        if (named >= 0) { param = unsigned(named); pad = studio.current().last_pad; found = true; }
    }
    if (!found) return false;
    lane.param = param;
    lane.pad = pad;
    lane.name = shown.name.empty() ? "LANE" : shown.name;
    if (int which = melodee::pad_param_of(param); which >= 0) {
        auto range = melodee::pad_param_range(melodee::PadParam(which));
        lane.low = range.min;
        lane.high = range.max;
    } else if (param == melodee::motion_pan) {
        lane.low = -50; lane.high = 50; // Mix::pan
    } else if (param >= melodee::motion_send(0) && param <= melodee::motion_send(3)) {
        lane.low = 0; lane.high = 100;  // Mix::sends
    } else if ((param >= melodee::motion_fx_base && param < melodee::motion_pad_base) ||
               (param >= melodee::motion_master_fx_base && param < melodee::motion_return_base)) { // an effect's: its range
        bool master = param >= melodee::motion_master_fx_base;
        unsigned at = param - (master ? melodee::motion_master_fx_base : melodee::motion_fx_base);
        const auto& chain = master ? studio.project().master : studio.project().tracks[t % melodee::track_count].fx;
        const auto& info = melodee::effect_info(melodee::EffectKind(chain.slots[(at / 6) % chain.slots.size()].kind)).params[at % 6];
        lane.low = info.min; lane.high = info.max;
    } else {
        lane.low = 0; lane.high = 127;
    }
    return true;
}

void Sequencer::set_lane(unsigned t, unsigned param, unsigned pad, int value) {
    auto& track = studio.project().tracks[t % melodee::track_count];
    if (int which = melodee::pad_param_of(param); which >= 0) {
        auto sound = track.pads[pad % melodee::sampler_pads];
        melodee::set_pad_param(sound, melodee::PadParam(which), value);
        studio.set_pad(t, pad % melodee::sampler_pads, sound);
    } else if (param == melodee::motion_level) {
        studio.set_level(t, value);
    } else if (param == melodee::motion_pan) {
        track.mix.pan = int8_t(std::clamp(value, -64, 63));
        studio.send({Type::Pan, uint8_t(t), 0, 0, int16_t(track.mix.pan)});
        studio.changed();
    } else if (param < melodee::max_params) {
        track.params[param] = int16_t(value);
        studio.send({Type::Param, uint8_t(t), 0, uint16_t(param), int16_t(value)});
        studio.changed();
    }
}

bool Sequencer::lane_off(unsigned track, unsigned n, unsigned param, unsigned pad) const {
    return lanes_off.count(lane_id(track, n, param, pad)) != 0;
}

void Sequencer::toggle_lane(unsigned track, unsigned n, unsigned param, unsigned pad) {
    auto id = lane_id(track, n, param, pad);
    if (!lanes_off.erase(id)) lanes_off[id] = true;
    send_played(track, n); // what plays, not the pattern: kept in Move.settings with Loop Mode's loops
    if (loops_for.empty()) loops_for = studio.project_path();
    studio.settings_changed();
}

// ---------------------------------------------------------------- Seq Record

bool Sequencer::counting_in() const { return rec && studio.host().count_in() != 0; }

void Sequencer::record(bool on) {
    if (on == rec) return;
    if (on) {
        take_track = studio.track();
        take_number = number(take_track);
        any_written = false;
        if (!studio.playing()) {
            // From stopped: a bar's count-in first (14.1.1), then the take from the top.
            Command play {Type::Play, uint8_t(workflow.count_in ? 1 : 0)};
            play.position = take_play_from(); // from Session's wheel's playhead, as Play would: taken here, not left for the next Play
            studio.send(play);
        }
        rec = true;
        // The take is one undo step, however many notes and turns it holds, until Rec stops it (Melodee's).
        rec_held = studio.hold_step("REC", int(take_track));
        studio.send({Type::SongRecord, 0, 0, 0, 1}); // the engine writes repeats and arp notes as they play
        start_take();
        return;
    }
    end_take();
    rec = false;
    studio.send({Type::SongRecord, 0, 0, 0, 0});
    for (auto& h : held_notes) h.key = -1;
    if (rec_held) { // the take, its free length closed too, as one step
        rec_held = false;
        if (studio.step_held()) studio.release_step();
    }
}

void Sequencer::split_take() {
    if (!rec || !rec_held || !studio.step_held()) return;
    studio.release_step(); // the take so far, a step of its own: Undo takes it out
    rec_held = studio.hold_step("REC", int(take_track)); // the rest of the take, the next
}

void Sequencer::hold_take() {
    if (rec) rec_held = studio.hold_step("REC", int(take_track));
}

void Sequencer::start_take() {
    auto& p = pattern(take_track, take_number);
    take_free = p.is_free();
    take_at = 0;
    if (!take_free) return;
    // Free length: the bar playing and the next, counted from the bar the take begins in.
    uint32_t bar = bar_ticks();
    uint32_t most = workflow.max_bars ? workflow.max_bars * bar : studio.project().max_length();
    p.length = melodee::free_grown(0, bar, most);
    if (studio.playing()) studio.send({Type::Rebase, uint8_t(take_track), uint8_t(take_number), 255, 0});
    sync(take_track, take_number);
}

void Sequencer::grow_take() {
    if (!take_free || !rec) return;
    auto& p = pattern(take_track, take_number);
    int position = studio.host().position_of(take_track);
    if (position < 0) return;
    take_at = position;
    uint32_t bar = bar_ticks();
    uint32_t most = workflow.max_bars ? workflow.max_bars * bar : studio.project().max_length();
    uint32_t want = melodee::free_grown(uint32_t(position), bar, most);
    if (want > p.length) { p.length = want; sync(take_track, take_number); }
}

void Sequencer::end_take() {
    if (!take_free) return;
    take_free = false;
    auto& p = pattern(take_track, take_number);
    if (!any_written || p.events.empty()) { // nothing taken: free again
        p.length = bar_ticks();
        p.free = true;
        sync(take_track, take_number);
        return;
    }
    int position = studio.host().position_of(take_track);
    if (position < 0) position = take_at; // stopped: none now, the last seen (else every take ended by Stop is one bar)
    position = std::max(0, position);
    uint32_t bar = bar_ticks();
    uint32_t most = workflow.max_bars ? workflow.max_bars * bar : studio.project().max_length();
    melodee::free_close(p, melodee::free_end(uint32_t(position), bar, bar / 8, most));
    sync(take_track, take_number);
    studio.say(std::to_string(seq::bars_of(p, bar)) + " BARS");
}

void Sequencer::write_note(int key, int velocity, int position, uint32_t ticks, bool early, int slice) {
    unsigned t = take_track;
    unsigned n = take_number;
    auto& p = pattern(t, n);
    if (position < 0 && !early) return;
    uint32_t heard = early ? 0 : melodee::wrap_tick(position, p.length);
    uint32_t at = early ? 0 : seq::record_tick(p, position, workflow.rec_quantize);
    bool ahead = early || (workflow.rec_quantize && melodee::still_ahead(heard, at, position, p.length));
    melodee::Event e;
    e.tick = at;
    e.length = uint16_t(p.q());
    e.key = uint8_t(key & 0xff);
    e.pitch = int8_t(key >> 8);
    e.velocity = uint8_t(std::clamp(velocity, 1, 127));
    if (slice >= 0) e.slice = uint8_t(slice + 1); // issue 24: a slice hit
    if (!p.add(e)) { studio.say("PATTERN FULL"); return; }
    if (p.free) p.free = take_free; // a take on a fixed pattern keeps it fixed
    any_written = true;
    sync(t, n);
    if (ahead) { Command c {Type::Recorded, uint8_t(t), uint8_t(n), uint16_t(key)}; c.position = at; studio.send(c); }
    for (auto& h : held_notes)
        if (h.key < 0) { h = {key, t, n, at, ticks, slice}; break; }
}

void Sequencer::release_note(int key, uint32_t ticks, int slice) {
    for (auto& h : held_notes) {
        if (h.key != key || h.slice != slice) continue;
        h.key = -1;
        auto& p = pattern(h.track, h.number);
        for (size_t at = p.lower(h.tick); at < p.events.size() && p.events[at].tick == h.tick; ++at)
            if (p.events[at].key == uint8_t(key & 0xff) && p.events[at].slice == uint8_t(slice + 1)) {
                p.events[at].length = melodee::note_ticks(uint64_t(std::max<int64_t>(int64_t(ticks) - int64_t(h.since), 1)));
                sync(h.track, h.number);
                break;
            }
        return;
    }
}

void Sequencer::set_repeat(unsigned t, bool on, unsigned style, unsigned rate) {
    // Style 0 Repeat; 1-5 the arp, Melodee's ArpModes in order (Up, Down, Up-down, Random, Order).
    auto& track = studio.project().tracks[t % melodee::track_count];
    track.repeat = on && style == 0;
    track.arp = on && style > 0;
    track.repeat_rate = uint8_t(rate % melodee::arp_rates);
    track.arp_rate = track.repeat_rate;
    if (style > 0) track.arp_mode = uint8_t(std::min(style - 1, unsigned(melodee::ArpMode::Count) - 1));
    studio.send({Type::Repeat, uint8_t(t), 0, 2, int16_t(track.repeat_rate)});
    studio.send({Type::Repeat, uint8_t(t), 0, 0, int16_t(track.repeat)});
    studio.send({Type::Arp, uint8_t(t), 0, 1, int16_t(track.arp_mode)});
    studio.send({Type::Arp, uint8_t(t), 0, 2, int16_t(track.arp_rate)});
    studio.send({Type::Arp, uint8_t(t), 0, 0, int16_t(track.arp)});
    route_pads();
    studio.changed();
}

void Sequencer::route_pads() {
    const auto& track = studio.current();
    // The audio thread sends the pads' keys to Note Repeat (1), the arp (2), the arp latched (3: no let-go sent,
    // as Melodee's Context::key()), else as notes (0); Repeat before the arp.
    studio.pads_repeat(track.repeat ? 1 : track.arp ? (track.arp_latch ? 3 : 2) : 0);
    // A note track's pads route through its pad map (app/keys.h: Repeat, the arp or its notes), published again.
    studio.publish_pads();
}

// ---------------------------------------------------------------- Capture (Melodee's Recall)

bool Sequencer::can_capture() const { return ring->written > capture_since; }

void Sequencer::clear_capture() { capture_since = ring->written; }

bool Sequencer::capture() {
    if (!can_capture()) return false;
    // What was played since Capture was last cleared, alone.
    auto view = std::make_unique<melodee::CaptureRing>();
    for (uint32_t k = std::max(capture_since, ring->written > melodee::capture_size ? ring->written - melodee::capture_size : 0u); k < ring->written; ++k)
        view->notes[view->written++ % melodee::capture_size] = ring->notes[k % melodee::capture_size];
    melodee::CaptureAsk ask;
    ask.bar = bar_ticks();
    ask.grid = workflow.rec_quantize ? pattern().q() : 1;
    ask.tick_ms = 60000.0 / (studio.tempo() / 10.0) / melodee::ticks_per_quarter;
    ask.now = ms_now();
    ask.ticks = studio.host().ticks();
    auto window = melodee::capture_window(*view, ask);
    if (!window.any) return false;
    guesses.clear();
    if (!window.run) {
        // Played stopped (14.3): three tempos the phrase fits, as one, two or four bars.
        uint32_t first = UINT32_MAX, last = 0;
        for (unsigned k = 0; k < view->count(); ++k) {
            const auto& note = view->newest(k);
            if (note.run) continue;
            first = std::min(first, note.at);
            last = std::max(last, note.at + (note.length ? note.length : 1));
        }
        double phrase = std::max(1.0, double(last) - double(first));
        unsigned quarters = bar_ticks() / melodee::ticks_per_quarter;
        for (unsigned bars : {1u, 2u, 4u, 8u}) {
            double bpm = bars * quarters * 60000.0 / phrase;
            if (bpm >= 60 && bpm <= 200) guesses.push_back({unsigned(std::lround(bpm * 10)), bars});
        }
        std::sort(guesses.begin(), guesses.end(), [&](const TempoGuess& a, const TempoGuess& b) {
            return std::abs(int(a.tenths) - int(studio.tempo())) < std::abs(int(b.tenths) - int(studio.tempo()));
        });
        if (guesses.size() > 3) guesses.resize(3);
    }
    unsigned kept = 0, first_track = studio.track();
    int shown = -1;
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        if (!studio.project().tracks[t].used()) continue;
        Pattern laid;
        if (!melodee::lay_capture(*view, t, window, ask, laid)) continue;
        int to = pattern(t, number(t)).empty() ? int(number(t)) : next_empty(t, number(t));
        if (to < 0) continue;
        pattern(t, unsigned(to)) = laid;
        sync(t, unsigned(to));
        launch(t, unsigned(to));
        if (t == first_track) shown = to;
        ++kept;
    }
    if (!kept) return false;
    clear_capture();
    if (!window.run && !studio.playing()) {
        studio.play(); // Capture from stopped starts the transport (14.3)
        if (!guesses.empty()) {
            studio.set_tempo(guesses.front().tenths);
            studio.open("capture");
        }
    }
    captured = shown;
    if (window.run) captured_until = Clock::now() + std::chrono::milliseconds(1500); // playing: the notes kept, a moment
    else studio.say(shown >= 0 ? "CAPTURED: PATTERN " + std::to_string(shown + 1) : "CAPTURED");
    return true;
}

void Sequencer::take_guess(unsigned which) {
    if (which >= guesses.size()) return;
    studio.set_tempo(guesses[which].tenths);
    // The phrase's bars at that tempo: the pattern as long as the guess says.
    auto& p = pattern();
    seq::set_length(p, guesses[which].bars * bar_ticks(), studio.project().max_length());
    sync(studio.track(), number(studio.track()));
}

// ---------------------------------------------------------------- Melodee's SEQ pages

void Sequencer::half_seq() {
    auto& p = pattern();
    melodee::half_pattern(p);
    p.free = false;
    sync(studio.track(), number(studio.track()));
    studio.say(std::to_string(seq::bars_of(p, bar_ticks())) + " BARS");
}

bool Sequencer::double_seq() {
    auto& p = pattern();
    if (!melodee::double_pattern(p, studio.project().max_length())) { studio.say("128 BARS AT MOST"); return false; }
    p.free = false;
    sync(studio.track(), number(studio.track()));
    studio.say(std::to_string(seq::bars_of(p, bar_ticks())) + " BARS");
    return true;
}

// Half Speed stretches the notes over twice the length, so none falls past
// the end (core's scale_pattern keeps the length); Double Speed squeezes
// them into the first half, then the pattern is that half.
bool Sequencer::half_speed(bool slower) {
    auto& p = pattern();
    if (slower) {
        if (!melodee::double_pattern(p, studio.project().max_length(), false)) { studio.say("128 BARS AT MOST"); return false; }
        melodee::scale_pattern(p, true);
    } else {
        melodee::scale_pattern(p, false);
        melodee::half_pattern(p);
    }
    p.free = false;
    sync(studio.track(), number(studio.track()));
    studio.say(slower ? "HALF SPEED" : "DOUBLE SPEED");
    return true;
}

int Sequencer::vary(unsigned variation, double amount) {
    unsigned t = studio.track(), n = number(t);
    auto v = melodee::Variation(variation % unsigned(melodee::Variation::Count));
    if (kit() && !melodee::variation_on_kit(v)) { studio.say("NOT ON A KIT"); return -1; }
    int to = next_empty(t, n);
    if (to < 0) { studio.say("NO EMPTY PATTERN"); return -1; }
    melodee::VaryPlace place;
    place.kit = kit();
    place.bar = bar_ticks();
    place.beat = studio.project().beat_ticks();
    place.root = studio.project().root % 12;
    place.degree_count = melodee::scale_degrees(studio.project().scale, place.degrees);
    static uint64_t seed = 0x5eed;
    pattern(t, unsigned(to)) = melodee::vary_pattern(pattern(), v, std::clamp(amount, 0.0, 1.0), ++seed, place);
    sync(t, unsigned(to));
    launch(t, unsigned(to));
    studio.say(std::string(melodee::variation_name(v)) + ": P" + std::to_string(to + 1));
    return to;
}

void Sequencer::set_division(int delta) {
    auto& p = pattern();
    int d = std::clamp(int(p.division) + delta, 0, int(melodee::Division::Count) - 1);
    p.division = melodee::Division(d);
    pages[studio.track()] = 0;
    sync(studio.track(), number(studio.track()));
}

void Sequencer::set_signature(int delta) {
    auto& project = studio.project();
    project.signature = uint8_t(std::clamp(int(project.signature) + delta, 0, int(melodee::time_signature_count) - 1));
    auto sig = project.time_signature();
    studio.send({Type::Signature, 0, 0, uint16_t(project.beat_ticks()), int16_t(project.bar_ticks())});
    studio.signature_to_modules(sig.beats, sig.unit);
    studio.changed();
}

void Sequencer::set_speed(int delta) {
    unsigned t = studio.track();
    auto& track = studio.project().tracks[t];
    track.speed = uint8_t(std::clamp(int(track.speed) + delta, 0, int(melodee::speed_count) - 1));
    studio.send({Type::TrackSpeed, uint8_t(t), 0, 0, int16_t(track.speed)});
    sync_track(t); // its patterns come scaled
}

void Sequencer::set_pattern_tempo(int delta) {
    auto& project = studio.project();
    unsigned n = number(studio.track());
    int now = project.pattern_tempo[n] ? int(project.pattern_tempo[n]) : int(project.tempo);
    int to = now + delta * 10;
    project.pattern_tempo[n] = uint16_t(to < 300 ? 0 : std::min(to, 3000));
    studio.send({Type::PatternTempo, 0, 0, uint16_t(n), int16_t(project.pattern_tempo[n])});
    studio.changed();
}

void Sequencer::set_seq_tempo(bool on) {
    studio.project().seq_tempo = on;
    studio.send({Type::SeqTempo, 0, 0, uint16_t(number(studio.track())), int16_t(on)});
    studio.changed();
}

void Sequencer::set_scene_tempo(unsigned n, int delta) {
    auto& scene = studio.project().scenes[n % melodee::pattern_count];
    int now = scene.tempo ? int(scene.tempo) : int(studio.project().tempo);
    int to = now + delta * 10;
    scene.tempo = uint16_t(to < 300 ? 0 : std::min(to, 3000));
    studio.changed();
}

void Sequencer::feel_all() {
    unsigned t = studio.track(), n = number(t);
    const auto feel = pattern().feel;
    unsigned laid = 0;
    for (unsigned k = 0; k < melodee::pattern_count; ++k) {
        if (k == n || pattern(t, k).empty()) continue;
        pattern(t, k).feel = feel;
        sync(t, k);
        ++laid;
    }
    studio.say("FEEL ON " + std::to_string(laid) + " MORE");
}

void Sequencer::set_groove_from(int delta) {
    unsigned t = studio.track(), n = number(t);
    auto& feel = pattern().feel;
    // The grooves to take: this track's other patterns with notes, then none.
    std::vector<uint16_t> from {0};
    for (unsigned k = 0; k < melodee::pattern_count; ++k)
        if (k != n && !pattern(t, k).empty()) from.push_back(melodee::groove_source(t, k));
    auto at = std::find(from.begin(), from.end(), feel.groove_from);
    int index = at == from.end() ? 0 : int(at - from.begin());
    index = std::clamp(index + delta, 0, int(from.size()) - 1);
    feel.groove_from = from[size_t(index)];
    feel.groove_offsets.clear();
    feel.groove_levels.clear();
    if (feel.groove_from) melodee::groove_of(pattern(melodee::groove_track(feel.groove_from), melodee::groove_pattern(feel.groove_from)), feel);
    sync(t, n);
}

void Sequencer::follow_column() {
    unsigned n = number(studio.track());
    const auto follow = pattern().follow;
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        if (!studio.project().tracks[t].used() || pattern(t, n).empty()) continue;
        pattern(t, n).follow = follow;
        sync(t, n);
    }
    studio.say("FOLLOW ON THE COLUMN");
}

void Sequencer::lay_euclid(unsigned hits, unsigned steps, unsigned rotate) {
    if (!kit()) return;
    auto& p = pattern();
    if (!melodee::lay_euclid(p, studio.current().step_note(), hits, steps, rotate)) { studio.say("PATTERN FULL"); return; }
    p.free = false;
    sync(studio.track(), number(studio.track()));
}

void Sequencer::set_lane_steps(int delta) {
    if (!kit()) return;
    auto& p = pattern();
    uint8_t key = studio.current().step_note();
    unsigned steps = p.own_lane(key) ? p.lane_length(key) / p.q() : p.steps();
    int to = std::clamp(int(steps) + delta, 1, int(p.steps()));
    p.set_lane_length(key, unsigned(to) >= p.steps() ? 0 : uint32_t(to) * p.q());
    sync(studio.track(), number(studio.track()));
}

std::vector<Sequencer::Lane> Sequencer::lanes_of(unsigned t) const {
    std::vector<Lane> lanes;
    const auto& track = studio.project().tracks[t % melodee::track_count];
    if (track.engine == melodee::EngineKind::Sampler) {
        using P = melodee::PadParam;
        const struct { P param; const char* name; } pad_lanes[] {{P::Pitch, "TUNE"}, {P::Level, "LEVEL"}, {P::Pan, "PAN"}, {P::FilterCutoff, "CUTOFF"},
                                                                  {P::FilterResonance, "RESO"}, {P::Attack, "ATTACK"}, {P::Decay, "DECAY"}};
        for (const auto& lane : pad_lanes) {
            auto range = melodee::pad_param_range(lane.param);
            lanes.push_back({melodee::motion_pad_param(lane.param), track.last_pad, range.min, range.max, lane.name});
        }
    }
    lanes.push_back({melodee::motion_level, 0, 0, 127, "LEVEL"});
    lanes.push_back({melodee::motion_pan, 0, -64, 63, "PAN"});
    return lanes;
}

void Sequencer::send_modulator(unsigned n) {
    n %= melodee::modulator_count;
    auto& m = studio.project().modulators[n];
    studio.send(melodee::pack_modulator(n, m));
    for (unsigned i = 0; i < melodee::modulator_targets; ++i) {
        auto target = m.targets[i];
        if (target.used()) target.own = int16_t(melodee::lane_own(studio.project(), target.track, target.param, target.pad));
        studio.send(melodee::pack_mod_target(n, i, target));
    }
    studio.changed();
}

void Sequencer::turn_macro(unsigned n, int delta) {
    auto& macro = studio.project().macros[n % melodee::macro_count];
    macro.value = uint8_t(std::clamp(int(macro.value) + delta, 0, 127));
    for (const auto& target : macro.targets)
        if (target.used()) set_lane(target.track, target.param, target.pad, melodee::Macro::at(target, macro.value));
    studio.changed();
}

void Sequencer::entry_rest() {
    caret = std::min<unsigned>(caret + entry_length, pattern().steps() - 1 + entry_length);
}

void Sequencer::entry_erase() {
    auto& p = pattern();
    if (caret == 0) return;
    caret = caret >= entry_length ? caret - entry_length : 0;
    seq::clear_span(p, seq::step_span(p, caret), -1);
    sync(studio.track(), number(studio.track()));
}

int Sequencer::slices_target() const {
    const unsigned track = studio.track();
    const auto& patterns = studio.patterns().at[track % melodee::track_count];
    auto blank = [&](unsigned n) {
        const auto& x = patterns[n];
        return x.empty() && x.motion.empty() && x.punches.empty() && x.euclids.empty();
    };
    unsigned target = number(track) % melodee::pattern_count;
    if (blank(target)) return int(target);
    for (target = 0; target < melodee::pattern_count; ++target)
        if (blank(target)) return int(target);
    return -1;
}

void Sequencer::slices_to_pattern(unsigned target, const melodee::Pattern& made) {
    record(false); // a take ends first (as Melodee's: Undo would otherwise take the slices' pattern with the take)
    const unsigned track = studio.track();
    target %= melodee::pattern_count;
    auto& p = pattern(track, target);
    p.length = made.length;
    p.events = made.events;
    p.free = false;
    sync(track, target);
    if (target != number(track)) launch(track, target);
}

void Sequencer::move_playhead(int steps) {
    auto& p = pattern();
    unsigned t = studio.track();
    if (studio.playing()) {
        int position = std::max(0, studio.host().position_of(t));
        int64_t to = (int64_t(position) / p.q() + steps) * p.q();
        to = ((to % int64_t(p.length)) + int64_t(p.length)) % int64_t(p.length);
        Command c {Type::Locate};
        c.position = uint32_t(to);
        studio.send(c);
        return;
    }
    int64_t to = int64_t(play_from) + int64_t(steps) * p.q();
    play_from = uint32_t(std::clamp<int64_t>(to, 0, int64_t(p.length) - 1));
}

uint32_t Sequencer::take_play_from() {
    uint32_t from = play_from;
    play_from = 0;
    return from;
}

// ---------------------------------------------------------------- what comes in

void Sequencer::input(const move::SurfaceEvent& event) {
    using Kind = move::Input::Kind;
    const auto& in = event.input;
    if (in.kind == Kind::Step) {
        if (in.pressed) {
            if (steps_down.empty()) page(); // the page followed until now, kept for the step (page())
            if (std::find(steps_down.begin(), steps_down.end(), unsigned(in.index)) == steps_down.end()) steps_down.push_back(in.index);
        } else {
            steps_down.erase(std::remove(steps_down.begin(), steps_down.end(), unsigned(in.index)), steps_down.end());
            if (steps_down.empty()) { trig_page = false; knob_shown = -1; }
        }
        return;
    }
    if (in.kind == Kind::Button) {
        auto button = move::Button(in.index);
        if (button == move::Button::Copy) {
            copy_down = in.pressed;
            if (!in.pressed) copy_from = copy_to = -1;
        }
        if (button == move::Button::Loop && !in.pressed) fill(false);
        if (button == move::Button::Menu && !in.pressed && peek_session) { // the peek over, whatever came between
            peek_session = false;
            studio.drop("session"); // on top or under a menu opened meanwhile (Tempo, PRINT): gone, back to before
        }
        return;
    }
    if (in.kind != Kind::Pad || in.index >= move::pad_count) return;
    const auto& stamp = studio.stamp(in.index);
    if (in.pressed) {
        if (!stamp.sounded.load(std::memory_order_acquire)) { pad_keys[in.index] = -1; return; }
        int key = stamp.key.load(std::memory_order_relaxed), t = stamp.track.load(std::memory_order_relaxed);
        int velocity = stamp.velocity.load(std::memory_order_relaxed), position = stamp.position.load(std::memory_order_relaxed);
        uint32_t ticks = stamp.ticks.load(std::memory_order_relaxed);
        // Every key the pad played (a chord pad stamps several), the first as `key`.
        auto& chord = pad_chords[in.index];
        chord.clear();
        unsigned count = std::min<unsigned>(stamp.count.load(std::memory_order_relaxed), Studio::PadStamp::most);
        for (unsigned k = 0; k < count; ++k) chord.push_back(stamp.keys[k].load(std::memory_order_relaxed));
        if (chord.empty() && key >= 0) chord.push_back(key);
        pad_keys[in.index] = key;
        pad_tracks[in.index] = t;
        if (t == int(studio.track()) && kit() && studio.pitches()) last_pitch = pitch_pad(in.index) ? int(int8_t(key >> 8)) : 0;
        if (t == int(studio.track()) && !kit()) {
            for (int k : chord)
                if (std::find(keys_down.begin(), keys_down.end(), uint8_t(k)) == keys_down.end()) keys_down.push_back(uint8_t(k));
            studio.current().last_note = uint8_t(key & 0x7f);
        }
        for (int k : chord) ring->press(unsigned(t), k, velocity, ms_now(), studio.playing() ? run : 0, ticks);
        if (entry && t == int(studio.track())) { // step entry (Melodee's Step Edit PLAY): written at the caret
            entry_write(chord, velocity);
            entry_written = true;
            return;
        }
        const auto& track = studio.project().tracks[unsigned(t) % melodee::track_count];
        // The engine writes what Note Repeat and a keygroup's arp play; a MIDI or module track's ARP plays what is
        // written (note_fx.h), so its pads are written as they are.
        bool repeats = track.repeat || (track.arp && !studio.note_fx_track(unsigned(t)));
        pad_slices[in.index] = -1;
        if (rec && !repeats && unsigned(t) == take_track && studio.playing()) {
            bool early = studio.host().count_in() != 0;
            if (early && studio.host().count_in_ticks() > melodee::sixteenth_ticks) return; // counting in: not yet
            // Chop open (issue 24): the engine's pad plays a slice; written as a slice hit, the chopped kit pad's note
            // with its slice, the kit left as it is.
            const auto& hits = studio.chop_hits;
            const int at = key - int(melodee::sampler_first_note);
            if (hits.track == t && hits.pad >= 0 && at >= 0 && at < int(move::pad_count)) {
                pad_slices[in.index] = int(hits.first) + at;
                write_note(int(melodee::sampler_first_note) + hits.pad, velocity, position, ticks, early, pad_slices[in.index]);
                return;
            }
            for (int k : chord) write_note(k, velocity, position, ticks, early);
        }
        return;
    }
    int key = pad_keys[in.index], t = pad_tracks[in.index];
    pad_keys[in.index] = -1;
    if (key < 0) return;
    auto chord = std::move(pad_chords[in.index]);
    pad_chords[in.index].clear();
    if (chord.empty()) chord.push_back(key);
    for (int k : chord) keys_down.erase(std::remove(keys_down.begin(), keys_down.end(), uint8_t(k)), keys_down.end());
    if (entry && entry_written && std::all_of(pad_keys.begin(), pad_keys.end(), [](int k) { return k < 0; })) {
        entry_written = false; // the chord let go: the caret moves on
        caret += entry_length;
    }
    const int slice = pad_slices[in.index];
    pad_slices[in.index] = -1;
    for (int k : chord) {
        ring->release(unsigned(t), k, ms_now(), studio.host().ticks());
        if (rec && slice < 0) release_note(k, studio.host().ticks());
    }
    if (rec && slice >= 0 && studio.chop_hits.pad >= 0)
        release_note(int(melodee::sampler_first_note) + studio.chop_hits.pad, studio.host().ticks(), slice);
}

void Sequencer::entry_write(const std::vector<int>& keys, int velocity) {
    auto& p = pattern();
    for (int k : keys) {
        melodee::Event e;
        e.tick = seq::step_tick(p, caret);
        e.length = uint16_t(std::min<uint32_t>(entry_length * p.q(), 65535));
        e.key = uint8_t(k & 0xff);
        e.pitch = int8_t(k >> 8);
        e.velocity = uint8_t(entry_velocity ? entry_velocity : std::clamp(velocity, 1, 127));
        e.chance = entry_chance;
        if (e.tick >= p.length) seq::set_length(p, (e.tick / bar_ticks() + 1) * bar_ticks(), studio.project().max_length());
        p.add(e);
    }
    p.free = false;
    sync(studio.track(), number(studio.track()));
}

void Sequencer::midi_key(unsigned t, int key, int velocity, bool down) {
    t %= melodee::track_count;
    if (key < 0 || key > 127) return;
    auto& held = midi_held[t];
    const uint32_t ticks = studio.host().ticks();
    if (!down) {
        if (!held[size_t(key)]) return;
        held[size_t(key)] = false;
        ring->release(t, key, ms_now(), ticks);
        if (rec) release_note(key, ticks);
        if (entry && midi_entry_written && held.none()) { // the chord let go: the caret moves on
            midi_entry_written = false;
            caret += entry_length;
        }
        return;
    }
    held[size_t(key)] = true;
    ring->press(t, key, velocity, ms_now(), studio.playing() ? run : 0, ticks);
    if (entry && t == studio.track()) {
        entry_write({key}, velocity);
        midi_entry_written = true;
        return;
    }
    const auto& track = studio.project().tracks[t];
    if (rec && !(track.repeat || (track.arp && !studio.note_fx_track(t))) && t == take_track && studio.playing()) { // the engine writes what it repeats
        bool early = studio.host().count_in() != 0;
        if (early && studio.host().count_in_ticks() > melodee::sixteenth_ticks) return; // counting in: not yet
        write_note(key, velocity, studio.host().position_of(t), ticks, early); // heard within the block it came in
    }
}

// ---------------------------------------------------------------- every lights() call

void Sequencer::tick(Clock::time_point now) {
    (void)now;
    bool playing = studio.playing();
    // A rebuild's reload stops the engine as it plays and starts it again (Studio::rebuild(): an undo outside the
    // tracks): no Stop of the hands, so the transport is as it was till it plays again (Rec, Song's Rec stay on).
    // Asked every tick, so it ends as soon as the engine plays again.
    const bool rebuilding = studio.rebuilding();
    if (playing != was_playing && !(was_playing && rebuilding)) {
        // The transport started or stopped: Capture starts afresh (14.3), Seq Record ends with Stop (14.1).
        clear_capture();
        if (playing) { ++run; follow = true; }
        else {
            if (rec) record(false);
            fill(false);
            if (studio.song_desk().recording()) studio.song_desk().set_recording(false); // Song's Rec too, wherever Stop was
        }
        was_playing = playing;
    }
    if (studio.track() != last_track) {
        // Another track: Seq Record stops, playback goes on (14.1); Capture starts afresh (14.3); the pads
        // repeat on the track they play.
        last_track = studio.track();
        if (rec) record(false);
        clear_capture();
        route_pads();
        keys_down.clear();
    }
    grow_take();
    // Repeats and arp notes the engine played while recording, written (Melodee's take_arp_notes).
    melodee::EngineHost::ArpWritten written;
    while (studio.host().take_arp_written(written)) {
        if (!rec) continue;
        auto& p = pattern(written.track, written.pattern);
        melodee::Event e;
        e.tick = written.tick % std::max<uint32_t>(p.length, 1);
        e.length = written.length;
        e.key = uint8_t(written.key & 0xff);
        e.pitch = int8_t(written.key >> 8);
        e.velocity = written.velocity;
        if (p.add(e)) { any_written = true; sync(written.track, written.pattern); }
    }
    // The metronome on Rec only (Workflow): on while recording.
    studio.send_click();
    // Pattern chains (Melodee's CHAN): the next queued in the last bar of the one playing.
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        auto& track = studio.project().tracks[t];
        if (!track.chained() || !playing) continue;
        unsigned now_playing = studio.host().pattern_of(t);
        uint8_t next = track.chain_ahead(1);
        if (now_playing == track.chain_ahead(1) && now_playing != track.chain_ahead(0)) track.chain_at = uint8_t((track.chain_at + 1) % track.chain_count);
        const auto& p = pattern(t, now_playing);
        if (melodee::chain_due(studio.host().position_of(t), p.length, bar_ticks()) && track.pattern != next) {
            track.pattern = next;
            studio.send({Type::Pattern, uint8_t(t), 0, 0, int16_t(next)});
        }
    }
    // Loop Mode's loop from a later bar: the editor's loop for the pattern playing.
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        unsigned n = studio.host().pattern_of(t);
        unsigned packed = loop_from(t, n);
        int want = int(packed);
        if (loop_sent[t] == want) continue;
        loop_sent[t] = want;
        uint32_t bar = bar_ticks(), from = (packed & 0xffff) * bar, to = (packed >> 16) * bar;
        uint32_t span = packed ? to - std::min(to, from) : 0;
        Command c {Type::EditLoop, uint8_t(t), 0, uint16_t(span & 0xffff), int16_t(uint16_t(span >> 16))};
        c.position = packed ? from : 0;
        studio.send(c);
    }
}

// ---------------------------------------------------------------- lights

void Sequencer::transport_lights(move::Lights& lights, Clock::time_point now) {
    using namespace move;
    bool blink = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() / 250 % 2;
    // Rec (14.1): dim when it can record, flashing through the count-in, red recording.
    lights.button(Button::Rec, counting_in() ? (blink ? colour::red : colour::off) : rec ? colour::red : colour::dark_grey);
    // On Song, Capture lays the jam: lit while there is one.
    const bool song = studio.top() && studio.top()->screen_kind() == bindings::Screen::Song;
    lights.button(Button::Capture, (song ? studio.song_desk().jam_bars() > 0 : can_capture()) ? white_bright : 0);
}

void Sequencer::lights(move::Lights& lights, Clock::time_point now) {
    using namespace move;
    lights_steps(lights, now);
    lights.button(Button::Loop, white_dim);
    lights.button(Button::Menu, white_dim);
    lights.button(Button::Copy, white_dim);
    lights.button(Button::Delete, white_dim);
    auto& p = pattern();
    unsigned pages_used = std::max(1u, (p.length + p.q() * page_steps() - 1) / (p.q() * page_steps()));
    lights.button(Button::Left, page() > 0 ? white_dim : 0);
    lights.button(Button::Right, page() + 1 <= pages_used ? white_dim : 0);
}

void Sequencer::lights_steps(move::Lights& lights, Clock::time_point) {
    using namespace move;
    auto& p = pattern();
    unsigned steps = page_steps(), first = page() * steps;
    int lane = lane_key();
    auto colour = studio.colour_of(studio.track());
    int position = studio.playing() ? studio.host().position_of(studio.track()) : -1;
    int playing_step = position >= 0 ? int(unsigned(position) / std::max(1u, p.q())) : -1;
    // A held step's locks: red from it to where they end (14.2.4).
    uint32_t lock_from = 0, lock_to = 0;
    if (held_step() >= 0) {
        auto span = seq::step_span(p, unsigned(held_step()));
        for (size_t k = p.motion_lower(span.from); k < p.motion.size() && p.motion[k].tick < span.to; ++k)
            if (p.motion[k].lock()) { lock_from = p.motion[k].tick; lock_to = std::max(lock_to, p.motion[k].tick + p.motion[k].hold); }
    }
    // An editor's loop from a later bar (Loop Mode): the steps it leaves out grey, as past the end.
    unsigned packed = loop_from(studio.track(), number(studio.track()));
    uint32_t loop_start = (packed & 0xffff) * bar_ticks(), loop_end = packed ? (packed >> 16) * bar_ticks() : p.length;
    // Notes held over later steps: those steps brighter (9.5).
    for (unsigned s = 0; s < step_count; ++s) {
        if (s >= steps) { lights.step(s, colour::off); continue; }
        unsigned step = first + s;
        auto span = seq::step_span(p, step);
        uint32_t at = seq::step_tick(p, step);
        bool notes = seq::any_in(p, span, lane);
        bool covered = false;
        if (!notes)
            for (size_t k = 0; k < p.events.size() && p.events[k].tick < at; ++k)
                if ((lane < 0 || p.events[k].key == unsigned(lane)) && p.events[k].tick + p.events[k].length > at) { covered = true; break; }
        bool out = at >= p.length || at < loop_start || at >= loop_end;
        uint8_t shown = out ? (notes ? colour::light_grey : colour::dark_grey) : notes ? colour::white : covered ? colour.bright : colour.dim;
        if (lock_to > lock_from && at >= lock_from && at < lock_to) shown = colour::red;
        if (int(step) == playing_step) shown = colour::green;
        lights.step(s, shown);
    }
}

// ---------------------------------------------------------------- the screen

bool Sequencer::draw(juce::Graphics& g) {
    auto now = Clock::now();
    if (held_step() < 0) {
        auto& p = pattern();
        uint32_t bar = bar_ticks();
        std::string number = std::to_string(this->number(studio.track()) + 1);
        if (now < length_until) { // Loop held + the wheel (12.1)
            unsigned bars = seq::bars_of(p, bar);
            uint32_t rest = p.length % bar;
            std::string value = std::to_string(p.length / bar) + (rest ? "." + std::to_string(rest / melodee::sixteenth_ticks) : "") + (bars == 1 && !rest ? " BAR" : " BARS");
            ui::rail(g, "LOOP", std::to_string(bars), "BARS");
            ui::big_parameter(g, ui::content(4, 44), "PATTERN " + number + " LENGTH", value, float(p.length) / float(16 * bar));
            ui::detail(g, "SHIFT: 1/16S");
            return true;
        }
        if (counting_in()) { // Rec from stopped (14.1.1): the count-in's beat
            unsigned beats = std::max(1u, bar / std::max(1u, studio.project().beat_ticks()));
            ui::rail(g, "REC", "", "CNT");
            g.setColour(juce::Colours::black);
            ui::dot(g, 12, 32, 6);
            g.setColour(juce::Colours::white);
            ui::seq::count_in(g, ui::content(0, 52), std::max(1u, studio.host().count_in()), beats);
            ui::detail(g, "PATTERN " + number, "1 BAR");
            return true;
        }
        if (rec && take_free && studio.track() == take_track) { // a free take growing
            ui::rail(g, "REC", std::to_string(seq::bars_of(p, bar)), "BARS");
            ui::seq::title(g, "PATTERN " + number, "FREE");
            ui::seq::Bars bars;
            bars.count = seq::bars_of(p, bar);
            bars.loop_to = bars.count;
            bars.selected = -1;
            int position = studio.host().position_of(studio.track());
            bars.playing = position < 0 ? -1 : int(unsigned(position) / bar);
            for (unsigned k = 0; k < 16; ++k) bars.notes[k] = uint8_t(std::min<size_t>(seq::notes_in(p, seq::bar_span(k, bar)).size(), 255));
            ui::seq::bar_blocks(g, ui::content(13, 38), bars);
            unsigned ticks = position < 0 ? 0 : unsigned(position);
            ui::detail(g, "REC: ENDS BAR", std::to_string(ticks / bar + 1) + "." + std::to_string(ticks % bar / std::max(1u, studio.project().beat_ticks()) + 1));
            return true;
        }
        if (now < captured_until && captured >= 0) { // Capture while playing (14.3): the notes kept
            const auto& kept = pattern(studio.track(), unsigned(captured));
            std::vector<ui::seq::RollNote> notes;
            int low = 127, high = 0;
            for (const auto& e : kept.events) { notes.push_back({e.tick, e.length, e.key, false}); low = std::min(low, int(e.key)); high = std::max(high, int(e.key)); }
            if (low > high) { low = 36; high = 47; }
            if (high - low < 11) high = low + 11;
            ui::rail(g, "CAP", std::to_string(seq::bars_of(kept, bar)), "BARS");
            ui::seq::roll(g, ui::content(1, 50), notes, 0, kept.length, low, high, -1, -1, bar);
            ui::detail(g, "TO PATTERN " + std::to_string(captured + 1), std::to_string(kept.events.size()));
            return true;
        }
        return false;
    }
    auto& p = pattern();
    unsigned step = unsigned(held_step());
    auto span = seq::step_span(p, step);
    int lane = lane_key();
    auto held = seq::held(p, span, lane, seq::step_tick(p, step));
    std::string bar = "B" + std::to_string(seq::step_tick(p, step) / bar_ticks() + 1);
    std::string number = std::to_string(step % page_steps() + 1);
    std::string what = kit() ? screens_pad_name() : std::string();
    if (!kit()) {
        for (uint8_t key : held.keys) {
            static const char* names[] {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
            what += std::string(what.empty() ? "" : " ") + names[key % 12] + std::to_string(key / 12 - 2);
        }
        if (what.empty()) what = "NOTE";
    }
    if (knob_shown >= 0 && Clock::now() < knob_until && !trig_page) {
        Lane lane_of;
        if (knob_lane(unsigned(knob_shown), lane_of)) {
            int value = 0;
            if (!seq::lock_of(p, span, lane_of.param, lane_of.pad, value)) value = melodee::lane_own(studio.project(), studio.track(), lane_of.param, lane_of.pad);
            ui::rail(g, "LOCK", number, kit() ? what.substr(0, 3) : bar);
            float fraction = float(value - lane_of.low) / float(std::max(1, lane_of.high - lane_of.low));
            ui::big_parameter(g, ui::content(4, 44), lane_of.name + " ON STEP " + number, number_text(value), fraction);
            ui::detail(g, "DELETE+TOUCH: CLR");
            return true;
        }
    }
    if (trig_page) {
        ui::rail(g, "TRIG", number, bar);
        ui::seq::title(g, what, "TRIG");
        std::array<std::string, 8> names {"CHN", "CND", "RTC", "RMP", "PIT", "ACC", "SLD", "TIE"}, values;
        char text[16];
        for (unsigned k = 0; k < 8; ++k) values[k] = held.any ? seq::trig_value(held, seq::Trig(k), text, sizeof text) : "-";
        if (!kit()) names[4] = "";
        ui::seq::value_cells(g, ui::content(11, 40), names, values, now < knob_until ? knob_shown : -1);
        ui::detail(g, "PUSH: LOCKS");
        return true;
    }
    ui::rail(g, "STEP", number, bar);
    ui::seq::StepCard card;
    card.what = what;
    card.empty = !held.any;
    if (held.any) {
        char text[16];
        card.velocity = held.velocity;
        std::snprintf(text, sizeof text, "%.2f", double(held.length) / double(p.q()));
        card.length = text;
        std::snprintf(text, sizeof text, "%+.2f", double(held.offset) / double(p.q()));
        card.nudge = text[1] == '0' ? std::string(1, text[0]) + (text + 2) : text; // "+.10"
        if (held.flags & melodee::step_accent) card.marks.push_back("ACC");
        if (held.condition) card.marks.push_back(melodee::trig_name(held.condition));
        if (held.ratchet > 1) card.marks.push_back("R" + std::to_string(held.ratchet));
        if (held.chance < 100) card.marks.push_back(std::to_string(held.chance) + "%");
        if (held.flags & melodee::step_slide) card.marks.push_back("SLD");
        if (held.flags & melodee::step_tie) card.marks.push_back("TIE");
    }
    ui::seq::step_card(g, ui::content(0, 52), card);
    unsigned locks = seq::locks_in(p, span);
    ui::detail(g, held.any ? "PUSH: TRIG" : "WHEEL: LENGTH", locks ? std::to_string(locks) + " LCK" : "");
    return true;
}

std::string Sequencer::screens_pad_name() const {
    unsigned pad = studio.current().last_pad;
    char label[8];
    std::snprintf(label, sizeof label, "%c%02u", 'A' + int(pad / 16), pad % 16 + 1);
    std::string name = label;
    if (const Sample* sample = studio.sample_of_pad()) {
        std::string file = sample->name.substr(0, sample->name.rfind('.'));
        for (auto& c : file) c = char(std::toupper(static_cast<unsigned char>(c)));
        name += " " + file;
    }
    return name;
}

// ---------------------------------------------------------------- settings and status

std::string Sequencer::settings_text() const {
    std::ostringstream out;
    out << "seq_quantize " << workflow.quantize << '\n' << "seq_count_in " << int(workflow.count_in) << '\n'
        << "seq_rec_quantize " << int(workflow.rec_quantize) << '\n' << "seq_max_bars " << workflow.max_bars << '\n'
        << "seq_click_rec " << int(workflow.click_rec_only) << '\n';
    if (!loop_starts.empty() || !lanes_off.empty()) out << "seq_loops_for " << studio.project_path() << '\n'; // the open project's
    for (const auto& [key, packed] : loop_starts) out << "seq_loop " << key << ' ' << packed << '\n';
    for (const auto& lane : lanes_off) out << "seq_lane_off " << lane.first << '\n'; // Mute + a knob's touch: its motion not played
    return out.str();
}

// Loop Mode's loops and the pages in view are a project's: another one opened
// starts without them, and the ones Move.settings kept come back only on the
// project they were set in.
void Sequencer::project_opened(const std::string& path) {
    if (path != loops_for) { loop_starts.clear(); lanes_off.clear(); } // another project's: none of them its
    loops_for = path;
    lanes_again(); // the engine has its bank as saved, every lane on
    loop_sent.fill(-1);
    pages.fill(0);
    rec_held = false; // the studio let every held step go with the project before
}

bool Sequencer::setting_line(const std::string& line) {
    if (line.rfind("seq_loops_for ", 0) == 0) { loops_for = line.substr(14); return true; }
    if (line.rfind("seq_lane_off ", 0) == 0) { // 64 bits (lane_id())
        uint64_t id = 0;
        std::istringstream lane(line.substr(13));
        if (lane >> id) lanes_off[id] = true;
        return true;
    }
    std::istringstream fields(line);
    std::string word;
    unsigned value = 0, more = 0;
    if (!(fields >> word >> value) || word.rfind("seq_", 0) != 0) return false;
    if (word == "seq_quantize") workflow.quantize = std::min(value, 100u);
    else if (word == "seq_count_in") workflow.count_in = value != 0;
    else if (word == "seq_rec_quantize") workflow.rec_quantize = value != 0;
    else if (word == "seq_max_bars") workflow.max_bars = std::min(value, melodee::max_bars);
    else if (word == "seq_click_rec") workflow.click_rec_only = value != 0;
    else if (word == "seq_loop" && (fields >> more) && value < melodee::track_count * melodee::pattern_count && (more & 0xffff))
        loop_starts[value] = more;
    return true;
}

std::string Sequencer::status() const {
    const auto& p = const_cast<Sequencer*>(this)->pattern();
    char text[256];
    std::snprintf(text, sizeof text, " seq_pattern=%u seq_bars=%u seq_notes=%zu seq_page=%u rec=%d count_in=%d capture=%u held_step=%d fill=%d click_heard=%d",
                  number(studio.track()) + 1, seq::bars_of(p, bar_ticks()), p.events.size(), page() + 1, int(rec), int(counting_in()),
                  unsigned(ring->written - capture_since), held_step(), int(fill_on), int(studio.click() && click_wanted()));
    return text;
}

} // namespace app
