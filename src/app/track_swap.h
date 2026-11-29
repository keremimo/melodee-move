// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include "melodee/model/project.h"
#include <utility>
#include <vector>

// A copy of melodee-sample's swap_tracks() (src/melodee/shell/track_swap.h), as it is there, for Melodee's
// Move here (Studio::move_track) until the Move runs melodee-sample's own shell (docs/ONE_MELODEE.md), when
// this file goes. A track moves whole, and what names a track by its number follows it: the song's clips and
// punches, the punches kept in patterns, the modulators' and macros' lanes, the Looper's sources, Knob FX,
// the compressor's key and the keyed Compressors and Gates in every chain and strip.
namespace move_swap {

using namespace melodee;

constexpr unsigned swapped(unsigned t, unsigned a, unsigned b) { return t == a ? b : t == b ? a : t; }

// What a swap changed besides the two tracks themselves.
struct SwapChanges {
    bool song = false, punches = false, knob = false, key = false, fx_keys = false;
    uint8_t loops = 0, mods = 0;
    std::vector<std::pair<uint8_t, uint8_t>> kept;
    bool beyond_tracks() const { return song || punches || knob || key || fx_keys || loops || mods || !kept.empty(); }
};
static_assert(modulator_count <= 8, "a bit a modulator in SwapChanges::mods");

inline SwapChanges swap_tracks(Project& project, PatternBank& patterns, unsigned a, unsigned b) {
    SwapChanges out;
    a %= track_count; b %= track_count;
    if (a == b) return out;
    std::swap(project.tracks[a], project.tracks[b]);
    std::swap(patterns.at[a], patterns.at[b]);
    auto& song = project.song;
    for (unsigned n = 0; n < song.count; ++n) {
        auto& clip = song.clips[n];
        unsigned t = swapped(clip.track, a, b);
        if (t != clip.track) { clip.track = uint8_t(t); out.song = true; }
    }
    for (unsigned n = 0; n < song.punch_count; ++n) {
        auto& punch = song.punches[n];
        if (punch.target >= track_count) continue; // the master
        unsigned t = swapped(punch.target, a, b);
        if (t != punch.target) { punch.target = uint8_t(t); out.punches = true; }
    }
    for (unsigned t = 0; t < track_count; ++t) // pad-fx C: a punch kept in a pattern, on one of the two
        for (unsigned n = 0; n < pattern_count; ++n) {
            bool moved = false;
            for (auto& punch : patterns.at[t][n].punches) {
                if (punch.target >= track_count) continue; // the master
                unsigned to = swapped(punch.target, a, b);
                if (to != punch.target) { punch.target = uint8_t(to); moved = true; }
            }
            if (moved && t != a && t != b) out.kept.push_back({uint8_t(t), uint8_t(n)}); // the two go to the audio thread whole
        }
    for (unsigned m = 0; m < modulator_count; ++m) { // roadmap P4: an LFO's or follower's lanes, and a follower's source
        auto& mod = project.modulators[m];
        bool moved = false;
        if (mod.source < track_count && swapped(mod.source, a, b) != mod.source) { mod.source = uint8_t(swapped(mod.source, a, b)); moved = true; }
        for (auto& g : mod.targets)
            if (g.used() && swapped(g.track, a, b) != g.track) { g.track = uint8_t(swapped(g.track, a, b)); moved = true; }
        if (moved) out.mods = uint8_t(out.mods | 1u << m);
    }
    for (auto& macro : project.macros) // and a macro's lanes (the shell turns them: nothing to send)
        for (auto& g : macro.targets)
            if (g.used()) g.track = uint8_t(swapped(g.track, a, b));
    for (unsigned l = 0; l < loop_tracks; ++l) {
        auto& source = project.looper.loops[l].source;
        if (!looper::source_is_track(source)) continue;
        unsigned t = swapped(source - 1u, a, b);
        if (t != source - 1u) { source = looper::source_track(t); out.loops = uint8_t(out.loops | 1u << l); }
    }
    auto& k = project.knob_fx;
    if (k.track_on(a) != k.track_on(b)) {
        bool on_a = k.track_on(a);
        k.set_track(a, k.track_on(b)); k.set_track(b, on_a);
        out.knob = true;
    }
    if (k.pads[a] != k.pads[b]) { std::swap(k.pads[a], k.pads[b]); out.knob = true; }
    unsigned key = swapped(project.compressor.key, a, b);
    if (key != project.compressor.key) { project.compressor.key = uint8_t(key); out.key = true; }
    for (unsigned n = 0; n < mix_chain_count; ++n) // roadmap P4: a keyed Compressor or Gate follows its key track, in every chain
        for (auto& s : project.chain(n).slots)
            if (fx_key_is_track(s.key)) {
                unsigned t = swapped(s.key - 1u, a, b);
                if (t != s.key - 1u) { s.key = fx_key_track(t); out.fx_keys = true; }
            }
    for (unsigned n = 0; n < strip_channels; ++n) { // and a mixer strip's compressor (model/strip.h comp_key)
        auto& s = project.strip(n);
        if (!fx_key_is_track(s.comp_key)) continue;
        unsigned t = swapped(s.comp_key - 1u, a, b);
        if (t != s.comp_key - 1u) { s.comp_key = uint8_t(fx_key_track(t)); out.fx_keys = true; }
    }
    return out;
}

} // namespace move_swap
