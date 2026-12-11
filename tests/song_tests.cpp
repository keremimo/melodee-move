// SPDX-License-Identifier: AGPL-3.0-only
// Song, its exports, print and freeze (docs/PARITY.md's `song & export`
// rows), against the whole app as the Move runs it: the song's model jobs,
// playing from a bar, Rec into the song, the MIDI file both ways, the song
// into a pattern, a mixdown, stems, an MPC 3 project and an Ableton Live
// Set written while the song plays, prints made by the print host and a track frozen, unfrozen and
// opened frozen again. The tests drive the audio thread themselves (render)
// and the service thread (service), as the runtime would.
#include "app/exports.h"
#include "app/new_project.h"
#include "app/melodee_app.h"
#include "app/pad_layout.h"
#include "app/prints.h"
#include "app/project_store.h"
#include "app/sequencer.h"
#include "melodee/shell/mpc_project.h"
#include "app/song_desk.h"
#include "app/wav_out.h"
#include "move/audio.h"
#include "move/controls.h"
#include "move/display.h"
#include "move/lights.h"
#include "move/tools.h"
#include "melodee/engine/engine_info.h"
#include "melodee/engine/midi_engine.h"
#include "melodee/model/project_file.h"
#include "melodee/model/smf.h"
#include "melodee/shell/live_export.h"
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace move;
namespace fs = std::filesystem;

namespace {

int failures = 0, checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; std::cerr << __FILE__ << ':' << __LINE__ << ": " #condition "\n"; } } while (0)

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
int32_t peak_of(const AudioBlock& block) {
    int32_t peak = 0;
    for (auto v : block) peak = std::max(peak, v == INT32_MIN ? INT32_MAX : std::abs(v));
    return peak;
}

// A project as the MPC would leave it: a kit on track 1, A01 the test loop,
// pattern A1 a beat on A01 every quarter of one bar, pattern A2 two bars of
// eighths; a second kit on track 2 with A1.
void write_project(const std::string& home, const std::string& loop) {
    fs::remove_all(home);
    fs::create_directories(home + "/Projects");
    auto project = app::new_project();
    auto patterns = std::make_unique<melodee::PatternBank>();
    std::snprintf(project->name, sizeof project->name, "Tune");
    for (unsigned t = 0; t < 2; ++t) {
        melodee::load_sound(project->tracks[t], melodee::EngineKind::Sampler, 0);
        std::snprintf(project->tracks[t].name, sizeof project->tracks[t].name, t ? "PERC" : "DRUMS");
        project->tracks[t].pads[0].sample = 0;
    }
    auto& ref = project->samples.edit(0);
    std::snprintf(ref.path, sizeof ref.path, "%s", loop.c_str());
    std::snprintf(ref.name, sizeof ref.name, "loop.wav");
    auto add = [&](unsigned t, unsigned p, uint32_t tick) {
        melodee::Event e;
        e.tick = tick;
        e.key = uint8_t(melodee::sampler_first_note);
        e.length = 120;
        patterns->at[t][p].events.push_back(e);
    };
    uint32_t bar = project->bar_ticks();
    patterns->at[0][0].length = bar;
    for (uint32_t q = 0; q < 4; ++q) add(0, 0, q * melodee::ticks_per_quarter);
    patterns->at[0][1].length = 2 * bar;
    for (uint32_t e = 0; e < 16; ++e) add(0, 1, e * melodee::ticks_per_quarter / 2);
    patterns->at[1][0].length = bar;
    add(1, 0, 0);
    app::PluginStates none;
    auto bytes = app::project_file_bytes(*project, *patterns, none);
    app::write_whole(home + "/Projects/Move.mldp", bytes.data(), bytes.size());
}

// The Move's controls as a hand uses them.
void press(App& app, Button button) {
    app.surface(make_event(0xb0, button_cc(button), 127));
    app.surface(make_event(0xb0, button_cc(button), 0));
}
void hold(App& app, Button button, bool down) { app.surface(make_event(0xb0, button_cc(button), down ? 127 : 0)); }
template <class Do> void with(App& app, Button button, Do&& what) {
    hold(app, button, true);
    what();
    hold(app, button, false);
}
void tap_pad(App& app, unsigned pad) {
    app.surface(make_event(0x90, pad_note(pad), 100));
    app.surface(make_event(0x80, pad_note(pad), 0));
}
void tap_step(App& app, unsigned step) {
    app.surface(make_event(0x90, step_note(step), 127));
    app.surface(make_event(0x80, step_note(step), 0));
}
void turn_wheel(App& app, int detents) { app.surface(make_event(0xb0, main_knob_cc, uint8_t(detents < 0 ? 128 + detents : detents))); }
// A button's light as the app sends it now (a white one's brightness, 0 dark).
uint8_t button_light(App& app, Button button) {
    Lights lights;
    app.lights(lights, App::Clock::now());
    uint8_t shown = 0;
    lights.update([&](const uint8_t* message) {
        if (message[0] == (0xb0 | surface_channel) && message[1] == button_cc(button)) shown = message[2];
        return true;
    }, 256);
    return shown;
}
void turn_knob(App& app, unsigned knob, int detents) {
    app.surface(make_event(0x90, uint8_t(knob), 127)); // touched
    app.surface(make_event(0xb0, uint8_t(knob_first_cc + knob), uint8_t(detents < 0 ? 128 + detents : detents)));
    app.surface(make_event(0x80, uint8_t(knob), 0));
}
// The app's screen as it is now, four times size, into build/song-screens/
// (to set beside docs/ui/song.png).
void snap(app::MelodeeApp& app, const std::string& name) {
    juce::Image image(juce::Image::ARGB, move::screen_width, move::screen_height, true);
    {
        juce::Graphics g(image);
        g.fillAll(juce::Colours::black);
        g.setColour(juce::Colours::white);
        app.draw(g);
    }
    fs::create_directories("build/song-screens");
    auto file = juce::File::getCurrentWorkingDirectory().getChildFile(juce::String("build/song-screens/" + name + ".png"));
    file.deleteFile();
    juce::FileOutputStream output(file);
    if (output.openedOk()) juce::PNGImageFormat().writeImageToStream(move::frame_image(move::pack(image), 4), output);
}

// The pad of the Song's lane (0 the bank's first, the top row) and bar (0-7 of the page).
unsigned song_pad(unsigned lane, unsigned bar) { return (3 - lane) * 8 + bar; }

struct Rig {
    app::MelodeeApp app;
    Session session;
    AudioBlock in {}, out {};
    Rig(const std::string& samples, const std::string& home, const std::string& modules = "build/test-no-modules") : app(samples, home, modules) {
        app.attach(session);
        app.audio_opened(AudioFormat {});
        app.service(); // the samples read, the frozen tracks sent
    }
    app::Studio& studio() { return app.studio(); }
    app::SongDesk& desk() { return app.studio().song_desk(); }
    int32_t render(int blocks) {
        int32_t peak = 0;
        for (int b = 0; b < blocks; ++b) { out.fill(0); app.render(in, out); peak = std::max(peak, peak_of(out)); }
        return peak;
    }
    // Rendering and serving until `done` says so, at most `seconds` of audio.
    template <class Done> bool until(Done done, double seconds = 60) {
        int blocks = int(seconds * 44100 / audio_frames);
        for (int b = 0; b < blocks; ++b) {
            render(1);
            if ((b & 7) == 0) app.service();
            if (done()) return true;
            // The other threads' turn: about 20 times real time, so the exports' rings drain as they do on a Move.
            if ((b & 15) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return done();
    }
};

void test_song_model() {
    std::string folder = "build/test-samples", home = "build/test-home-song", loop = folder + "/loop.wav";
    fs::create_directories(folder);
    CHECK(write_test_loop(loop));
    write_project(home, loop);
    Rig rig(folder, home);
    auto& desk = rig.desk();
    std::unique_lock<std::mutex> guard(rig.studio().lock);
    auto& song = desk.song();
    // Place: A1 for 4 bars at bar 1, then A2 at bar 5 for 4.
    desk.next_pattern = 0; desk.next_bars = 4;
    CHECK(desk.place(0, 0));
    desk.next_pattern = 1;
    CHECK(desk.place(0, 4));
    CHECK(song.count == 2 && song.length() == 8);
    CHECK(desk.clip_at(0, 3) == 0 && desk.clip_at(0, 4) == 1 && desk.clip_at(1, 0) < 0);
    CHECK(!desk.place(2, 0)); // an empty track takes no clip
    // Duplicate after itself; the cursor follows.
    CHECK(desk.duplicate(desk.clip_at(0, 4)) && desk.cursor == 8 && desk.clip_at(0, 9) >= 0 && song.length() == 12);
    // Split at bar 10: two clips, 8-10 and 10-12.
    CHECK(desk.split(desk.clip_at(0, 9), 10));
    CHECK(song.clips[size_t(desk.clip_at(0, 9))].bars == 2 && song.clips[size_t(desk.clip_at(0, 10))].bar == 10);
    CHECK(!desk.split(desk.clip_at(0, 10), 10)); // not inside
    // Mute, erase.
    int at = desk.clip_at(0, 10);
    CHECK(desk.toggle_mute(at) && song.clips[size_t(at)].muted);
    CHECK(desk.erase(desk.clip_at(0, 10)) && desk.clip_at(0, 10) < 0 && song.length() == 10);
    // Own pattern: the clip's pattern copied to the first free number.
    at = desk.clip_at(0, 8);
    CHECK(desk.own_pattern(at));
    unsigned own = song.clips[size_t(at)].pattern;
    CHECK(own == 2 && rig.studio().patterns().at[0][2].events.size() == rig.studio().patterns().at[0][1].events.size());
    // Markers: added with ready names, stepped, jumped between; repeat to the next.
    CHECK(!desk.repeat_to_marker(desk.clip_at(0, 4))); // no marker ahead yet
    CHECK(desk.marker(0) && desk.marker(16) && song.marker_count == 2);
    CHECK(std::string(song.markers[0].name) == "INTRO" && std::string(song.markers[1].name) == "VERSE");
    CHECK(desk.marker(16) && std::string(song.markers[1].name) == "CHORUS");
    CHECK(desk.marker_jump(3, 1) == 16 && desk.marker_jump(16, -1) == 0 && desk.marker_jump(16, 1) < 0);
    desk.erase(desk.clip_at(0, 8));
    CHECK(desk.repeat_to_marker(desk.clip_at(0, 4)) && desk.clip_at(0, 15) >= 0 && desk.clip_at(0, 16) < 0);
    // Loop: on the clip's bars, again off; a range from two bars (the steps).
    at = desk.clip_at(0, 4);
    CHECK(desk.loop_clip(at) && song.loop_start == 4 && song.loop_end == 8);
    CHECK(desk.loop_clip(at) && !song.looping());
    CHECK(desk.set_loop(11, 8) && song.loop_start == 8 && song.loop_end == 12);
    CHECK(desk.loop_clip(-1) && !song.looping());
    // Copy to another lane, pattern and length on the knobs.
    CHECK(desk.copy_to(desk.clip_at(0, 0), 1, 2) && desk.clip_at(1, 2) >= 0);
    at = desk.clip_at(1, 2);
    CHECK(desk.set_bars(at, 2) && song.clips[size_t(desk.clip_at(1, 2))].bars == 2);
    CHECK(desk.set_pattern(desk.clip_at(1, 2), 5) && song.clips[size_t(desk.clip_at(1, 2))].pattern == 5);
    // The tempo lane: a point, its shape, taken away under 30 BPM; the clock through it.
    unsigned base = rig.studio().tempo();
    CHECK(desk.tempo_at(4) == base);
    CHECK(desk.set_bar_tempo(4, 1500) && desk.tempo_at(4) == 1500 && desk.tempo_at(3) == base);
    CHECK(desk.set_bar_ramp(4, true) && desk.tempo_at(2) > base && desk.tempo_at(2) < 1500);
    double before = desk.seconds_at(8);
    CHECK(desk.set_bar_tempo(4, 200) && song.tempo.empty() && desk.seconds_at(8) > before);
    CHECK(has(rig.studio().status(), "song_clips=") && has(rig.studio().status(), "song_markers=2")); // under the lock: the studio's own
    // The song into a new pattern: the first number free everywhere.
    std::string said;
    int column = desk.to_pattern(said);
    CHECK(column >= 0 && has(said, "SONG TO"));
    CHECK(column >= 0 && rig.studio().patterns().at[0][size_t(column)].length == 16 * rig.studio().project().bar_ticks());
    guard.unlock();
    // Saved with the project and opened again.
    CHECK(rig.app.save_now().empty());
    Rig again(folder, home);
    std::lock_guard<std::mutex> lock(again.studio().lock);
    CHECK(again.desk().song().count == song.count && again.desk().song().marker_count == 2);
}

void test_song_plays() {
    std::string folder = "build/test-samples", home = "build/test-home-song-play", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home);
    auto& desk = rig.desk();
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        desk.next_pattern = 0; desk.next_bars = 2;
        desk.place(0, 0);
        desk.place(0, 4); // bars 2-3 empty
        desk.play_from(4);
    }
    CHECK(rig.render(4) > 0);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(desk.song_playing() && rig.studio().host().song_bar() == 4 && desk.playhead() >= 4);
        rig.studio().stop();
    }
    int quiet = 0;
    for (int block = 0; block < 8000 && quiet < 200; ++block) quiet = rig.render(1) ? 0 : quiet + 1;
    CHECK(quiet >= 200); // stopped, rung out
    // Rec into the song: a launch while the song plays is written from the next bar and grows.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        desk.erase(desk.clip_at(0, 4));
        desk.play_from(0);
        desk.set_recording(true);
    }
    rig.render(8);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        rig.studio().send({melodee::Command::Type::Pattern, 1, 0, 0, 0}); // track 2 launches A1
        CHECK(desk.clip_at(1, 1) >= 0 && desk.song().clips[size_t(desk.clip_at(1, 1))].bars == 1);
    }
    double bar_seconds = 60.0 / (rig.studio().tempo() / 10.0) * 4;
    CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return rig.studio().host().song_bar() >= 3; }, bar_seconds * 4));
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        int at = desk.clip_at(1, 1);
        CHECK(at >= 0 && desk.song().clips[size_t(at)].bars >= 2); // grown a bar at a time
        desk.set_recording(false);
        at = desk.clip_at(1, 1);
        CHECK(at >= 0 && desk.song().clips[size_t(at)].end() <= rig.studio().host().song_bar() + 1u);
        rig.studio().stop();
    }
    // A track turned off while Rec writes the song (sequence links): its clip ends, and no clip is written for it.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        desk.play_from(0);
        desk.set_recording(true);
    }
    rig.render(8);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        rig.studio().send({melodee::Command::Type::Pattern, 2, 0, 0, 0}); // track 3 launches A1: a clip from bar 2
        CHECK(desk.clip_at(2, 1) >= 0);
        rig.studio().sequencer().pick_off(2);
        for (unsigned n = 0; n < desk.song().count; ++n) CHECK(desk.song().clips[n].pattern != 127);
        desk.set_recording(false);
        rig.studio().stop();
    }
}

void test_midi_file() {
    std::string folder = "build/test-samples", home = "build/test-home-song-midi", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home);
    std::unique_lock<std::mutex> guard(rig.studio().lock);
    auto& desk = rig.desk();
    // No song: each track's pattern once.
    auto bytes = desk.midi_file();
    std::vector<melodee::SmfTrack> tracks;
    std::string why;
    CHECK(!bytes.empty() && melodee::read_smf(bytes, tracks, why));
    CHECK(tracks.size() == 2 && tracks[0].notes.size() == 4 && tracks[0].channel == 10 && tracks[0].notes[0].key == 36);
    // With a song: as it plays.
    desk.next_pattern = 0; desk.next_bars = 3;
    desk.place(0, 0);
    bytes = desk.midi_file();
    tracks.clear();
    CHECK(melodee::read_smf(bytes, tracks, why) && tracks.size() == 1 && tracks[0].notes.size() == 12);
    // Exported into MIDI/, named after the project.
    CHECK(desk.exports().start(app::Exports::Kind::Midi).empty());
    CHECK(fs::exists(home + "/MIDI/Tune.mid"));
    CHECK(desk.exports().start(app::Exports::Kind::Midi).empty() && fs::exists(home + "/MIDI/Tune 2.mid"));
    CHECK(has(rig.studio().status(), "export=MIDI/Tune_2.mid") && has(rig.studio().status(), "export_done=1"));
    // Loaded onto track 2's pattern playing: twelve notes over three bars.
    std::ifstream in(home + "/MIDI/Tune.mid", std::ios::binary);
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(desk.load_midi(file, 1).empty());
    const auto& pattern = rig.studio().patterns().at[1][0];
    CHECK(pattern.events.size() == 12 && pattern.length == 3 * rig.studio().project().bar_ticks());
    CHECK(!desk.load_midi({1, 2, 3}, 1).empty());
    CHECK(desk.load_midi(file, 5) == "PICK A TRACK WITH A SOUND");
}

// A WAV file's format and frames, as its header says.
struct WavInfo { unsigned format = 0, channels = 0, rate = 0, bits = 0; uint64_t frames = 0; };
WavInfo wav_info(const std::string& path) {
    WavInfo w;
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (b.size() < 44 || std::memcmp(b.data(), "RIFF", 4)) return w;
    auto u16 = [&](size_t at) { return unsigned(b[at] | b[at + 1] << 8); };
    auto u32 = [&](size_t at) { return uint32_t(b[at] | b[at + 1] << 8 | b[at + 2] << 16 | uint32_t(b[at + 3]) << 24); };
    for (size_t at = 12; at + 8 <= b.size();) {
        uint32_t size = u32(at + 4);
        if (!std::memcmp(&b[at], "fmt ", 4)) { w.format = u16(at + 8); w.channels = u16(at + 10); w.rate = u32(at + 12); w.bits = u16(at + 22); }
        if (!std::memcmp(&b[at], "data", 4) && w.channels && w.bits) w.frames = size / (w.channels * w.bits / 8);
        at += 8 + size + (size & 1);
    }
    return w;
}

// A Live Set's XML: the .als is gzip around it.
std::unique_ptr<juce::XmlElement> live_set(const std::string& file) {
    juce::FileInputStream in(juce::File(juce::String::fromUTF8(file.c_str())));
    if (!in.openedOk()) return nullptr;
    juce::GZIPDecompressorInputStream unpacked(&in, false, juce::GZIPDecompressorInputStream::gzipFormat);
    return juce::parseXML(unpacked.readEntireStreamAsString());
}
// Elements named `tag` anywhere under `root`.
std::vector<juce::XmlElement*> all_of(juce::XmlElement& root, const char* tag) {
    std::vector<juce::XmlElement*> out;
    std::function<void(juce::XmlElement&)> walk = [&](juce::XmlElement& e) {
        for (auto* child : e.getChildIterator()) {
            if (child->hasTagName(tag)) out.push_back(child);
            walk(*child);
        }
    };
    walk(root);
    return out;
}
juce::String value_of(juce::XmlElement* e, const char* path) { // "Name/EffectiveName": the Value of that child
    for (auto part : juce::StringArray::fromTokens(path, "/", "")) e = e ? e->getChildByName(part) : nullptr;
    return e ? e->getStringAttribute("Value") : juce::String();
}

void test_live_numbers() {
    CHECK(melodee::live_time_signature(4, 4) == 201);
    CHECK(melodee::live_time_signature(3, 4) == 200);
    CHECK(melodee::live_time_signature(6, 8) == 302);
    CHECK(melodee::live_time_signature(7, 16) == 402);
}

// The Live Set's pieces, written from a project made here: a kit of layers, a choke group, a muted pad and a pad
// played at other pitches (a track of its own), ratchets, a kit lane of its own length and the project's swing; a
// keygroup track and a MIDI track's program; scenes named and timed; the song with a muted clip, the tempo lane,
// markers and the loop. The set stays in build/test-live/ (to open in Live).
void test_live_set_details() {
    const std::string folder = "build/test-live", loop = fs::absolute("build/test-samples/loop.wav").string();
    fs::remove_all(folder);
    auto project = app::new_project();
    auto bank = std::make_unique<melodee::PatternBank>();
    std::snprintf(project->name, sizeof project->name, "Details");
    project->tempo = 1000;
    project->swing = 60;
    auto& ref = project->samples.edit(0);
    std::snprintf(ref.path, sizeof ref.path, "%s", loop.c_str());
    std::snprintf(ref.name, sizeof ref.name, "loop");
    auto& kit = project->tracks[0];
    melodee::load_sound(kit, melodee::EngineKind::Sampler, 0);
    kit.set_name("DRUMS");
    for (unsigned n = 0; n < 4; ++n) kit.pads[n].sample = 0;
    kit.pads[0].play = melodee::PadPlay::OneShot;
    kit.pads[0].group = 1;
    kit.pads[1].play = melodee::PadPlay::Gate;
    kit.pads[1].group = 1;
    kit.pads[1].high_velocity = 63;
    kit.pads[1].layers[0].sample = 0; // a second layer, the hard hits
    kit.pads[1].layers[0].low = 64;
    kit.pads[1].layers[0].pitch = 12;
    kit.set_pad_muted(2, true);
    kit.mix.level = 80;
    kit.mix.pan = -25;
    auto& keys = project->tracks[1];
    melodee::load_sound(keys, melodee::EngineKind::Keygroup, 0);
    keys.set_name("KEYS");
    keys.pads[0].sample = 0;
    auto& midi = project->tracks[2];
    melodee::load_sound(midi, melodee::EngineKind::Midi, 0);
    midi.set_name("SYNTH OUT");
    midi.params[melodee::midi_track::Program] = 6; // program 5, sent by each clip
    const uint32_t bar = project->bar_ticks(), quarter = melodee::ticks_per_quarter;
    auto note = [&](unsigned t, unsigned p, uint32_t tick, unsigned key, int pitch = 0, unsigned ratchet = 1) {
        melodee::Event e;
        e.tick = tick;
        e.key = uint8_t(key);
        e.length = 120;
        e.pitch = int8_t(pitch);
        e.ratchet = uint8_t(ratchet);
        e.chance = 50;
        bank->at[t][p].events.push_back(e);
        bank->at[t][p].length = bar;
        bank->at[t][p].free = false;
    };
    const unsigned c1 = melodee::sampler_first_note;
    note(0, 0, 0, c1, 0, 3);           // pad 1, three hits
    note(0, 0, quarter, c1 + 1);       // pad 2
    note(0, 0, 2 * quarter, c1 + 3, 5); // pad 4, five semitones up
    bank->at[0][0].lanes.push_back({uint8_t(c1), bar / 2}); // pad 1's lane half the pattern: again on beat 3
    note(0, 16, 0, c1 + 1);            // B1: the seventeenth scene
    note(1, 0, 0, 60);
    note(1, 0, quarter / 4, 64);       // a sixteenth late: swung
    note(2, 0, 0, 48);
    std::snprintf(project->scenes[0].name, sizeof project->scenes[0].name, "INTRO");
    project->scenes[0].tempo = 900;
    auto& song = project->song;
    song.place({0, 0, 0, 2, false});
    song.place({1, 0, 2, 1, true});
    song.tempo.set(2, 1300, false);
    song.tempo.set(4, 1500, true);
    song.loop_start = 0;
    song.loop_end = 2;
    song.step_marker(2);

    melodee::LiveExport report;
    CHECK(melodee::export_live_set(*project, *bank, folder, "Details", report).empty());
    CHECK(report.tracks == 4 && report.scenes == 17 && report.missing == 0 && report.samples == 1);
    auto set = live_set(folder + "/Details Project/Details.als");
    CHECK(set != nullptr);
    if (!set) return;
    auto tracks = all_of(*set, "MidiTrack");
    CHECK(tracks.size() == 4);
    if (tracks.size() != 4) return;
    CHECK(value_of(tracks[0], "Name/EffectiveName") == "DRUMS" && value_of(tracks[1], "Name/EffectiveName") == "DRUMS A04");
    CHECK(value_of(tracks[2], "Name/EffectiveName") == "KEYS" && value_of(tracks[3], "Name/EffectiveName") == "SYNTH OUT");
    // The kit: pads 1-3 (pad 4 went to its own track), on C1, C#1 and D1; 1 and 2 choke each other, 3 is muted.
    auto branches = all_of(*tracks[0], "DrumBranch");
    CHECK(branches.size() == 3);
    if (branches.size() == 3) {
        CHECK(value_of(branches[0], "BranchInfo/ReceivingNote") == "92" && value_of(branches[2], "BranchInfo/ReceivingNote") == "90");
        CHECK(value_of(branches[0], "BranchInfo/ChokeGroup") == "1" && value_of(branches[1], "BranchInfo/ChokeGroup") == "1");
        CHECK(value_of(branches[2], "MixerDevice/Speaker/Manual") == "false" && value_of(branches[0], "MixerDevice/Speaker/Manual") == "true");
        CHECK(value_of(branches[0], "DeviceChain/MidiToAudioDeviceChain/Devices/OriginalSimpler/Globals/PlaybackMode") == "1");
        CHECK(value_of(branches[1], "DeviceChain/MidiToAudioDeviceChain/Devices/OriginalSimpler/Globals/PlaybackMode") == "0");
        auto parts = all_of(*branches[1], "MultiSamplePart"); // its two layers, by velocity, the second an octave up
        CHECK(parts.size() == 2);
        if (parts.size() == 2) {
            CHECK(value_of(parts[0], "VelocityRange/Max") == "63" && value_of(parts[1], "VelocityRange/Min") == "64");
            CHECK(value_of(parts[1], "RootKey") == "48" && value_of(parts[0], "IsActive") == "true");
        }
    }
    CHECK(value_of(tracks[0], "DeviceChain/Mixer/Volume/Manual").getDoubleValue() < 1 && value_of(tracks[0], "DeviceChain/Mixer/Pan/Manual") == "-0.5");
    // A1 on the kit: pad 1's three hits twice (its lane repeats), pad 2 once, swung; a chance of a half.
    auto a1 = all_of(*tracks[0]->getChildByName("DeviceChain")->getChildByName("MainSequencer")->getChildByName("ClipSlotList"), "MidiClip");
    CHECK(a1.size() == 2); // A1 and B1
    if (!a1.empty()) {
        auto events = all_of(*a1[0], "MidiNoteEvent");
        CHECK(events.size() == 7);
        std::set<double> times;
        for (auto* e : events) times.insert(e->getDoubleAttribute("Time"));
        CHECK(times.count(0) && times.count(2) && times.count(1)); // the hits' first, the lane again, pad 2 on beat 2
        CHECK(times.count(0.05)); // the second hit, 40 ticks in, swung 60: 48 ticks
        CHECK(events[0]->getStringAttribute("Probability") == "0.5");
    }
    // The pad played at other pitches: its own Simpler, its notes 60 + their pitch.
    auto pitched = all_of(*tracks[1]->getChildByName("DeviceChain")->getChildByName("MainSequencer")->getChildByName("ClipSlotList"), "MidiNoteEvent");
    CHECK(pitched.size() == 1 && value_of(tracks[1], "DeviceChain/MainSequencer/ClipSlotList/ClipSlot/ClipSlot/Value/MidiClip/Notes/KeyTracks/KeyTrack/MidiKey") == "65");
    // The keygroup track: a Simpler at its root; the second sixteenth under swing 60 is 0.3 beats in (24 ticks, 28.8 played).
    auto keys_notes = all_of(*tracks[2], "MidiNoteEvent");
    CHECK(keys_notes.size() >= 2);
    bool swung_note = false;
    for (auto* e : keys_notes) swung_note = swung_note || std::fabs(e->getDoubleAttribute("Time") - 0.3) < 1e-9;
    CHECK(swung_note);
    CHECK(value_of(tracks[2], "DeviceChain/DeviceChain/Devices/OriginalSimpler/Player/MultiSampleMap/SampleParts/MultiSamplePart/RootKey") == "60");
    // The MIDI track's clips send its program.
    CHECK(value_of(tracks[3], "DeviceChain/MainSequencer/ClipSlotList/ClipSlot/ClipSlot/Value/MidiClip/ProgramChange") == "5");
    // Scenes: A1 named and timed, the rest by their numbers.
    auto scenes = all_of(*set, "Scene");
    CHECK(scenes.size() == 17);
    if (scenes.size() == 17) {
        CHECK(value_of(scenes[0], "Name") == "INTRO" && value_of(scenes[0], "Tempo") == "90" && value_of(scenes[0], "IsTempoEnabled") == "true");
        CHECK(value_of(scenes[16], "Name") == "B1" && value_of(scenes[16], "IsTempoEnabled") == "false");
    }
    // The song: the kit's clip over two bars, the keys' muted; the tempo lane: a step to 130 on bar 3, a ramp to 150 by bar 5.
    auto* kit_timeline = tracks[0]->getChildByName("DeviceChain")->getChildByName("MainSequencer")->getChildByName("ClipTimeable");
    auto arranged = kit_timeline ? all_of(*kit_timeline, "MidiClip") : std::vector<juce::XmlElement*> {};
    CHECK(arranged.size() == 1 && arranged[0]->getStringAttribute("Time") == "0" && value_of(arranged[0], "CurrentEnd") == "8");
    auto* keys_timeline = tracks[2]->getChildByName("DeviceChain")->getChildByName("MainSequencer")->getChildByName("ClipTimeable");
    auto muted = keys_timeline ? all_of(*keys_timeline, "MidiClip") : std::vector<juce::XmlElement*> {};
    CHECK(muted.size() == 1 && muted[0]->getStringAttribute("Time") == "8" && value_of(muted[0], "Disabled") == "true");
    auto tempo = all_of(*set->getChildByName("LiveSet")->getChildByName("MainTrack"), "FloatEvent");
    CHECK(tempo.size() == 4);
    if (tempo.size() == 4) {
        CHECK(tempo[0]->getStringAttribute("Value") == "100" && tempo[1]->getStringAttribute("Time") == "8" && tempo[1]->getStringAttribute("Value") == "100");
        CHECK(tempo[2]->getStringAttribute("Value") == "130" && tempo[3]->getStringAttribute("Time") == "16" && tempo[3]->getStringAttribute("Value") == "150");
    }
    auto* transport = set->getChildByName("LiveSet")->getChildByName("Transport");
    CHECK(transport && value_of(transport, "LoopOn") == "true" && value_of(transport, "LoopLength") == "8");
    auto locators = all_of(*set, "Locator");
    CHECK(locators.size() == 1 && value_of(locators[0], "Name") == "INTRO" && value_of(locators[0], "Time") == "8");
}

void test_exports() {
    std::string folder = "build/test-samples", home = "build/test-home-song-export", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home);
    auto& desk = rig.desk();
    auto& exports = desk.exports();
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(exports.start(app::Exports::Kind::Mix16) == "SONG EMPTY");
        desk.next_pattern = 0; desk.next_bars = 1;
        desk.place(0, 0);
        desk.place(1, 0);
        CHECK(exports.start(app::Exports::Kind::Mix16).empty());
        CHECK(exports.busy() && !exports.start(app::Exports::Kind::Mix32).empty());
    }
    // The transport is the mixdown's while it plays the song through: Play leaves it, and says how to stop it.
    press(rig.app, Button::Play);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(exports.rendering() && rig.studio().message == "EXPORT: BACK STOPS");
    }
    // The song plays once through, then its tail, into Mixdowns/Tune.wav.
    CHECK(rig.until([&] { return !exports.busy(); }, 20));
    auto shown = exports.shown();
    CHECK(shown.done && shown.error.empty() && shown.file == "Mixdowns/Tune.wav");
    auto mix = wav_info(home + "/Mixdowns/Tune.wav");
    double bar = 60.0 / (rig.studio().tempo() / 10.0) * 4;
    CHECK(mix.format == 1 && mix.bits == 16 && mix.channels == 2 && mix.rate == 44100);
    CHECK(mix.frames >= uint64_t(bar * 44100 * 0.98) && mix.frames <= uint64_t((bar + 10.5) * 44100));
    CHECK(!fs::exists(home + "/Mixdowns/Tune.wav.part"));
    // Stems: the mix and each track, the same frames, 32-bit float.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(exports.start(app::Exports::Kind::Stems).empty());
    }
    CHECK(rig.until([&] { return !exports.busy(); }, 20));
    auto all = wav_info(home + "/Stems/Tune/Mix.wav"), drums = wav_info(home + "/Stems/Tune/01 DRUMS.wav"), perc = wav_info(home + "/Stems/Tune/02 PERC.wav");
    CHECK(all.format == 3 && all.bits == 32 && all.frames > 0);
    CHECK(drums.frames == all.frames && perc.frames == all.frames && drums.format == 3);
    // Stopped part way (Play, as the Move's Stop): nothing kept.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        desk.next_bars = 8;
        desk.place(0, 0);
        CHECK(exports.start(app::Exports::Kind::Mix32).empty());
    }
    rig.render(100);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        exports.cancel();
    }
    CHECK(rig.until([&] { return !exports.busy(); }, 5));
    CHECK(!exports.shown().done && !fs::exists(home + "/Mixdowns/Tune 2.wav") && !fs::exists(home + "/Mixdowns/Tune 2.wav.part"));
    // The MPC 3 project: its file and its data folder. A slice hit (issue 24) goes onto a free pad of its kit, in
    // the export's copy only: MPC 3 plays no slice of a pad's chop from a note.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        auto& project = rig.studio().project();
        auto& chop = project.chops.edit(project.tracks[0].pads[0].sample);
        chop.slices = {};
        chop.slices.count = 2;
        chop.slices.start[1] = 20000;
        melodee::Event hit;
        hit.tick = 480;
        hit.key = uint8_t(melodee::sampler_first_note);
        hit.slice = 2;
        hit.length = 120;
        rig.studio().patterns().at[0][0].add(hit);
        CHECK(exports.start(app::Exports::Kind::Mpc3).empty());
    }
    for (int wait = 0; wait < 1200 && exports.busy(); ++wait) std::this_thread::sleep_for(std::chrono::milliseconds(50)); // its own thread: no song plays
    CHECK(exports.shown().done && exports.shown().error.empty());
    CHECK(fs::exists(home + "/MPC 3/Tune.xpj") && fs::is_directory(home + "/MPC 3/Tune_[ProjectData]"));
    CHECK(fs::exists(home + "/MPC 3/Tune_[ProjectData]/loop.wav"));
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(!rig.studio().project().tracks[0].pads[1].used()); // the project as it was
        std::ifstream in(home + "/MPC 3/Tune.xpj", std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto back = app::new_project();
        auto bank = std::make_unique<melodee::PatternBank>();
        melodee::MpcImport report;
        CHECK(melodee::import_mpc_project(bytes, home + "/MPC 3/Tune.xpj", *back, *bank, report).empty());
        unsigned laid = 0;
        for (const auto& track : back->tracks)
            if (track.engine == melodee::EngineKind::Sampler && track.pads[0].used() && track.pads[1].used()) ++laid;
        CHECK(laid == 1); // DRUMS' slice on its second pad
        auto& events = rig.studio().patterns().at[0][0].events; // the hit out again, for the Live Set below
        events.erase(std::remove_if(events.begin(), events.end(), [](const melodee::Event& e) { return e.slice != 0; }), events.end());
    }
    // The Live Set: its folder, the set (gzip around Live's XML) and its samples beside it.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        auto& song = rig.studio().project().song;
        song.markers[0] = {};
        song.markers[0].bar = 1;
        std::snprintf(song.markers[0].name, sizeof song.markers[0].name, "VERSE");
        song.marker_count = 1;
        rig.studio().project().tracks[1].mix.sends[2] = 50; // PERC into bus C: a return track
        CHECK(exports.start(app::Exports::Kind::Live).empty());
    }
    for (int wait = 0; wait < 1200 && exports.busy(); ++wait) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(exports.shown().done && exports.shown().error.empty() && exports.shown().file == "Ableton/Tune Project");
    CHECK(has(exports.shown().said, "2 TRACKS"));
    const std::string set_file = home + "/Ableton/Tune Project/Tune.als";
    CHECK(fs::exists(set_file) && fs::exists(home + "/Ableton/Tune Project/Samples/Imported/loop.wav"));
    if (auto set = live_set(set_file)) {
        CHECK(set->hasTagName("Ableton") && set->getStringAttribute("MinorVersion").startsWith("12."));
        auto tracks = all_of(*set, "MidiTrack");
        CHECK(tracks.size() == 2);
        if (tracks.size() == 2) {
            CHECK(value_of(tracks[0], "Name/EffectiveName") == "DRUMS" && value_of(tracks[1], "Name/EffectiveName") == "PERC");
            // A kit: a Drum Rack, pad 1 on C1 (Live keeps 128 - the note), a Simpler of the sample, by its path in the set.
            auto branches = all_of(*tracks[0], "DrumBranch");
            CHECK(branches.size() == 1 && all_of(*tracks[0], "DrumGroupDevice").size() == 1);
            if (!branches.empty()) CHECK(value_of(branches[0], "BranchInfo/ReceivingNote") == "92");
            auto files = all_of(*tracks[0], "FileRef");
            CHECK(!files.empty() && value_of(files[0], "RelativePath") == "Samples/Imported/loop.wav" && value_of(files[0], "RelativePathType") == "1");
            // A1 and A2 in the first two scenes: four quarters on a bar, sixteen eighths on two.
            auto slots = all_of(*tracks[0]->getChildByName("DeviceChain")->getChildByName("MainSequencer"), "MidiClip");
            CHECK(slots.size() >= 2);
            if (slots.size() >= 2) {
                CHECK(value_of(slots[0], "Loop/LoopEnd") == "4" && all_of(*slots[0], "MidiNoteEvent").size() == 4);
                CHECK(value_of(slots[1], "Loop/LoopEnd") == "8" && all_of(*slots[1], "MidiNoteEvent").size() == 16);
                CHECK(value_of(slots[0], "Notes/KeyTracks/KeyTrack/MidiKey") == "36");
            }
            // The song: its clips laid out in Arrangement View.
            auto* timeline = tracks[0]->getChildByName("DeviceChain")->getChildByName("MainSequencer")->getChildByName("ClipTimeable");
            CHECK(timeline && !all_of(*timeline, "MidiClip").empty());
            // Every track's clip slots one a scene.
            auto scenes = all_of(*set, "Scene");
            CHECK(scenes.size() == 2 && value_of(scenes[0], "Name") == "A1");
            for (auto* track : tracks) CHECK(track->getChildByName("DeviceChain")->getChildByName("MainSequencer")->getChildByName("ClipSlotList")->getNumChildElements() == 2);
        }
        auto returns = all_of(*set, "ReturnTrack");
        CHECK(returns.size() == 1 && value_of(returns[0], "Name/EffectiveName") == "Bus C");
        auto* main = set->getChildByName("LiveSet")->getChildByName("MainTrack");
        CHECK(main && value_of(main, "DeviceChain/Mixer/TimeSignature/Manual") == "201");
        CHECK(main && value_of(main, "DeviceChain/Mixer/Tempo/Manual").getDoubleValue() == rig.studio().tempo() / 10.0);
        auto locators = all_of(*set, "Locator");
        CHECK(locators.size() == 1 && value_of(locators[0], "Name") == "VERSE" && value_of(locators[0], "Time") == "4");
    } else {
        CHECK(!"the Live Set reads");
    }
    // Again: numbered past the first.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(exports.start(app::Exports::Kind::Live).empty());
    }
    for (int wait = 0; wait < 1200 && exports.busy(); ++wait) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(fs::exists(home + "/Ableton/Tune 2 Project/Tune 2.als"));
    // Song to pattern from the export list.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(exports.start(app::Exports::Kind::ToPattern).empty() && has(exports.shown().said, "SONG TO"));
    }
}

void test_print_and_freeze() {
    std::string folder = "build/test-samples", home = "build/test-home-song-print", loop = folder + "/loop.wav";
    write_project(home, loop);
    std::string prints_folder = home + "/Projects/Move Prints";
    {
        Rig rig(folder, home);
        auto& printer = rig.desk().printer();
        {
            std::lock_guard<std::mutex> guard(rig.studio().lock);
            CHECK(printer.printable(0) && !printer.printable(5));
            CHECK(printer.with_notes(0)[0] == 3);
            app::Printer::Job job;
            job.track = 0;
            job.patterns = {0, 1};
            job.freeze = true;
            CHECK(printer.start(job).empty());
            CHECK(!printer.start(job).empty()); // one at a time
        }
        CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return printer.frozen(0); }, 30));
        {
            std::lock_guard<std::mutex> guard(rig.studio().lock);
            auto p = printer.progress();
            CHECK(p.is_done(0) && p.is_done(1) && p.error.empty());
            CHECK(printer.table().find(0, 0) && printer.table().find(0, 1) && printer.table().freeze[0].plays(1));
            CHECK(has(rig.studio().status(), "frozen=1") && has(rig.studio().status(), "printed=2"));
        }
        auto a1 = wav_info(prints_folder + "/" + melodee::print_file_name(0, 0));
        CHECK(a1.format == 3 && a1.bits == 32 && a1.channels == 2 && a1.frames > 0);
        // The frozen track plays its print: Play sounds, as before.
        rig.render(20);
        CHECK((rig.studio().host().frozen_tracks() & 1) != 0);
        {
            std::lock_guard<std::mutex> guard(rig.studio().lock);
            rig.studio().play();
        }
        CHECK(rig.render(80) > to_s32(0.02f));
        CHECK((rig.studio().host().printing_tracks() & 1) != 0); // the print plays, not the engine
        {
            std::lock_guard<std::mutex> guard(rig.studio().lock);
            rig.studio().stop();
            // Printed again with nothing changed: both unchanged, none made.
            app::Printer::Job job;
            job.track = 0;
            job.patterns = {0, 1};
            job.freeze = false;
            CHECK(printer.start(job).empty());
        }
        CHECK(rig.until([&] { return !printer.busy(); }, 10));
        rig.app.service();
        CHECK(has(rig.app.status(), "printed=2 print_skipped=2"));
        // busy() holds from start() until the job's results are in, never false while the print thread takes the job:
        // watched as closely as a core can, each time.
        for (int round = 0; round < 40; ++round) {
            {
                std::lock_guard<std::mutex> guard(rig.studio().lock);
                app::Printer::Job job;
                job.track = 0;
                job.patterns = {0, 1};
                job.freeze = false;
                CHECK(printer.start(job).empty());
            }
            auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (printer.busy() && std::chrono::steady_clock::now() < give_up) {}
            auto p = printer.progress();
            CHECK(!printer.busy() && !p.busy && p.through == 2 && p.error.empty());
        }
        rig.app.service();
        CHECK(has(rig.app.status(), "printed=2 print_skipped=82"));
        CHECK(rig.app.save_now().empty());
    }
    {   // Opened again: frozen as it was, its prints read and playing.
        Rig rig(folder, home);
        rig.render(20);
        rig.app.service();
        auto& printer = rig.desk().printer();
        std::unique_lock<std::mutex> guard(rig.studio().lock);
        CHECK(printer.frozen(0) && printer.table().records.size() == 2);
        guard.unlock();
        rig.render(4);
        CHECK((rig.studio().host().frozen_tracks() & 1) != 0);
        guard.lock();
        // melodee-unfreeze: live again at once, the prints kept.
        CHECK(printer.command("melodee-unfreeze", "1") == "unfrozen 1" && !printer.frozen(0));
        CHECK(printer.command("melodee-freeze", "status") == "frozen");
        CHECK(printer.command("melodee-print", "0") == "no track 0");
        CHECK(printer.command("melodee-freeze", "1 A1 cut") == "freezing 1");
        guard.unlock();
        CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return printer.frozen(0); }, 30));
        guard.lock();
        CHECK(printer.table().freeze[0].plays(0) && !printer.table().freeze[0].plays(1) && printer.table().freeze[0].tail == melodee::PrintTail::Cut);
        CHECK(fs::exists(prints_folder + "/" + melodee::print_file_name(0, 1))); // kept from before
    }
}

// Another project opened while a print runs: the print is called off, what it made is dropped (it is the last
// project's), and the samples it reads stay in memory until it is done with them.
void test_open_while_printing() {
    std::string folder = "build/test-samples", home = "build/test-home-song-print-open", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home);
    auto& printer = rig.desk().printer();
    printer.hold(true); // a long print: it waits before its first block
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        app::Printer::Job job;
        job.track = 0;
        job.patterns = {0, 1};
        job.freeze = true;
        CHECK(printer.start(job).empty());
    }
    CHECK(rig.until([&] { return printer.progress().pattern == 0; }, 10));
    CHECK(rig.studio().open_project(home + "/Projects/Other.mldp", true).empty());
    CHECK(rig.until([&] { return has(rig.app.status(), "samples_printing=1"); }, 5)); // the engine let it go; kept
    CHECK(printer.busy());
    printer.hold(false);
    CHECK(rig.until([&] { return !printer.busy(); }, 10));
    rig.app.service();
    auto status = rig.app.status();
    CHECK(has(status, "samples_printing=0") && has(status, "project=Other"));
    CHECK(has(status, "printed=0 print_skipped=0") && has(status, "frozen=0"));
    std::lock_guard<std::mutex> guard(rig.studio().lock);
    CHECK(printer.table().records.empty() && !printer.frozen(0) && printer.progress().error == "called off");
}

void test_wav_out() {
    std::string path = "build/test-wav-out.wav";
    {
        app::WavOut wav;
        CHECK(wav.open(path, 44100, 32, 2, 4096));
        std::vector<float> frames {0.5f, -0.5f, 0.25f, -0.25f};
        CHECK(wav.add(frames.data(), 2) && wav.close());
    }
    std::vector<float> back;
    unsigned rate = 0, channels = 0;
    CHECK(app::read_float_wav(path, back, rate, channels) && rate == 44100 && channels == 2 && back.size() == 4 && back[3] == -0.25f);
    CHECK(fs::file_size(path) == 4096 + 16);
    {   // 24-bit, dithered: within a step of the value, both ways.
        app::WavOut wav;
        CHECK(wav.open(path, 48000, 24, 1));
        std::vector<float> frames(1000, 0.5f);
        CHECK(wav.add(frames.data(), frames.size()) && wav.close());
    }
    auto info = wav_info(path);
    CHECK(info.format == 1 && info.bits == 24 && info.frames == 1000 && info.rate == 48000);
}

// A synth track (a Schwung module, the tests' stand-in) printed by its own
// instance of the module in the print host; a deep freeze lets the live
// module go once the print plays, and unfreezing thaws it back as it was.
void test_synth_freeze() {
    std::string folder = "build/test-samples", home = "build/test-home-song-synth", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home, "build/test-modules");
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(rig.studio().new_track(2, app::TrackKind::Synth));
    }
    CHECK(rig.studio().load_module_now(2, "fake").empty());
    auto& printer = rig.desk().printer();
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        auto& pattern = rig.studio().patterns().at[2][0];
        pattern.length = rig.studio().project().bar_ticks();
        melodee::Event e;
        e.key = 60;
        e.length = 480;
        e.velocity = 110;
        pattern.events.push_back(e);
        rig.desk().sync_pattern(2, 0);
        CHECK(printer.printable(2));
        app::Printer::Job job;
        job.track = 2;
        job.deep = true;
        CHECK(printer.start(job).empty());
    }
    CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return printer.frozen(2); }, 60));
    auto a1 = wav_info(home + "/Projects/Move Prints/" + melodee::print_file_name(2, 0));
    CHECK(a1.format == 3 && a1.frames > 0);
    {   // The print is the module's sound: not silent.
        std::vector<float> frames;
        unsigned rate = 0, channels = 0;
        CHECK(app::read_float_wav(home + "/Projects/Move Prints/" + melodee::print_file_name(2, 0), frames, rate, channels));
        float loudest = 0;
        for (float f : frames) loudest = std::max(loudest, std::fabs(f));
        CHECK(loudest > 0.01f);
    }
    // Deep: the module let go once the print plays and the engine sleeps.
    CHECK(rig.until([&] {
        std::lock_guard<std::mutex> g(rig.studio().lock);
        auto* module = rig.studio().module_track(2);
        return module && !module->module;
    }, 60));
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(printer.deep(2) && has(rig.studio().status(), "deep=1"));
        CHECK(rig.studio().module_track(2)->saved.module == "fake");
        CHECK(printer.unfreeze(2).empty() && printer.thawing(2));
    }
    // Thawed: the module loads again, then the track plays live.
    CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return !printer.frozen(2); }, 200));
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        auto* module = rig.studio().module_track(2);
        CHECK(module && module->module && module->module->info().id == "fake");
        // MPC 3: the synth track goes as its prints, made first (A1's unchanged: kept).
        CHECK(rig.desk().exports().start(app::Exports::Kind::Mpc3).empty());
        // Busy till the service thread has its prints, but written from copies on its own thread: no render.
        CHECK(rig.desk().exports().busy() && !rig.desk().exports().rendering());
    }
    // So the transport stays the hands': Play plays, and stops.
    press(rig.app, Button::Play);
    rig.render(4);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(rig.studio().playing() && rig.desk().exports().busy() && rig.studio().message != "EXPORT: BACK STOPS");
    }
    press(rig.app, Button::Play);
    rig.render(4);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(!rig.studio().playing());
    }
    for (int wait = 0; wait < 1500 && rig.desk().exports().busy(); ++wait) {
        rig.render(8);
        rig.app.service();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    auto shown = rig.desk().exports().shown();
    CHECK(shown.done && shown.error.empty() && fs::exists(home + "/MPC 3/Tune.xpj"));
    CHECK(has(rig.app.status(), "print_skipped=1"));
    // Live: the synth track's notes on a MIDI track, its prints on an audio track beside it.
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(rig.desk().exports().start(app::Exports::Kind::Live).empty());
    }
    for (int wait = 0; wait < 1500 && rig.desk().exports().busy(); ++wait) {
        rig.render(8);
        rig.app.service();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    shown = rig.desk().exports().shown();
    CHECK(shown.done && shown.error.empty());
    if (auto set = live_set(home + "/Ableton/Tune Project/Tune.als")) {
        auto audio = all_of(*set, "AudioTrack");
        CHECK(audio.size() == 1);
        if (!audio.empty()) {
            CHECK(value_of(audio[0], "Name/EffectiveName").endsWith(" Print"));
            auto clips = all_of(*audio[0], "AudioClip");
            CHECK(!clips.empty() && value_of(clips[0], "IsWarped") == "true");
            auto files = all_of(*audio[0], "FileRef");
            CHECK(!files.empty() && fs::exists(home + "/Ableton/Tune Project/" + value_of(files[0], "RelativePath").toStdString()));
        }
        unsigned synth_notes = 0;
        for (auto* track : all_of(*set, "MidiTrack"))
            if (all_of(*track, "DrumGroupDevice").empty()) synth_notes += unsigned(all_of(*track, "MidiNoteEvent").size());
        CHECK(synth_notes >= 1);
    } else {
        CHECK(!"the Live Set with a synth reads");
    }
}

// The pad layouts (pad_layout.h): PRINT's patterns are numbered pads, so
// they follow Rows or Banks; Song's lanes and bars are where the pads lie,
// as Session's grid, so they stay physical in both (Kerem, 2026-11-20).
void test_pad_layouts() {
    std::string folder = "build/test-samples", home = "build/test-home-song-pads", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home);
    auto& app = rig.app;
    auto status = [&] { return app.status(); };
    {   // A9 has notes too: pattern 8.
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        auto& pattern = rig.studio().patterns().at[0][8];
        pattern.length = rig.studio().project().bar_ticks();
        melodee::Event e;
        e.key = uint8_t(melodee::sampler_first_note);
        e.length = 120;
        pattern.events.push_back(e);
        rig.desk().sync_pattern(0, 8);
    }
    app::set_pad_layout(app::PadLayout::Banks);
    hold(app, Button::Row1, true);
    press(app, Button::Sample);
    hold(app, Button::Row1, false);
    CHECK(has(status(), "page=print") && has(status(), "print_chosen=3")); // A1, A2, A9
    // Banks: pad 9 (A9) is the left bank's third row, first column: physical 16.
    tap_pad(app, 16);
    CHECK(has(status(), "print_chosen=2"));
    tap_pad(app, 16);
    CHECK(has(status(), "print_chosen=3"));
    // Rows: physical 16 is pad 17 (no notes); A9 is physical 8, the second row's first.
    app::set_pad_layout(app::PadLayout::Rows);
    tap_pad(app, 16);
    CHECK(has(status(), "print_chosen=3"));
    tap_pad(app, 8);
    CHECK(has(status(), "print_chosen=2"));
    press(app, Button::Back);
    // Song in Banks: the top row is still the bank's first lane, the third pad its third bar.
    app::set_pad_layout(app::PadLayout::Banks);
    with(app, Button::Shift, [&] { tap_step(app, 12); });
    tap_pad(app, song_pad(1, 2));
    CHECK(has(status(), "page=song ") && has(status(), "track=2 ") && has(status(), "song_cursor=3"));
    tap_pad(app, song_pad(0, 6));
    CHECK(has(status(), "track=1 ") && has(status(), "song_cursor=7"));
    app::set_pad_layout(app::PadLayout::Rows);
}

// A synth track's ARP plays in its print as it plays live (app/note_fx.h, on
// the print's own clock): a step an eighth long, arpeggiated at 1/16 with a
// gate of half, prints as two notes a sixteenth apart, a silence between.
void test_synth_print_arp() {
    std::string folder = "build/test-samples", home = "build/test-home-song-synth-arp", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home, "build/test-modules");
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(rig.studio().new_track(2, app::TrackKind::Synth));
    }
    CHECK(rig.studio().load_module_now(2, "fake").empty());
    auto& printer = rig.desk().printer();
    unsigned tempo = 1200;
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        auto& project = rig.studio().project();
        project.swing = 50;
        auto& track = project.tracks[2];
        track.arp = true;
        track.arp_mode = uint8_t(melodee::ArpMode::Up);
        track.arp_rate = 4; // 1/16
        track.arp_gate = 50;
        rig.studio().send_arp(2);
        auto& pattern = rig.studio().patterns().at[2][0];
        pattern.length = project.bar_ticks();
        pattern.events.clear();
        melodee::Event e;
        e.key = 60;
        e.length = 480; // an eighth
        e.velocity = 110;
        pattern.events.push_back(e);
        rig.desk().sync_pattern(2, 0);
        tempo = rig.studio().tempo();
        app::Printer::Job job;
        job.track = 2;
        job.patterns = {0};
        CHECK(printer.start(job).empty());
    }
    CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return printer.frozen(2); }, 60));
    std::vector<float> frames;
    unsigned rate = 0, channels = 0;
    CHECK(app::read_float_wav(home + "/Projects/Move Prints/" + melodee::print_file_name(2, 0), frames, rate, channels));
    const size_t count = channels ? frames.size() / channels : 0;
    auto loud = [&](size_t f) { return std::fabs(frames[f * channels]) > 0.01f; };
    // The first loud frame, the first quiet one after it, the next loud one.
    size_t on = 0;
    while (on < count && !loud(on)) ++on;
    size_t off = on;
    while (off < count && loud(off)) ++off;
    size_t again = off;
    while (again < count && !loud(again)) ++again;
    const double sixteenth = 240 * double(rate) * 60.0 / (tempo / 10.0) / melodee::ticks_per_quarter;
    CHECK(rate > 0 && again < count);
    // A module hears its notes a block of 128 at a time (SynthPlayer): each edge on that grid, the first in the
    // first block. Without the arp the note would sound on, an eighth long.
    CHECK(on < 128 && std::fabs(double(off - on) - sixteenth / 2) <= 128 && std::fabs(double(again - on) - sixteenth) <= 128);
}

// Song, EXPORT and PRINT driven by the Move's own controls, through the
// bindings table (docs/MOVE_CONTROLS.md, "Song", "Print and freeze").
void test_song_screens() {
    std::string folder = "build/test-samples", home = "build/test-home-song-keys", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home);
    auto& app = rig.app;
    auto status = [&] { return app.status(); };
    // Shift + Step 13: Song; again: back.
    with(app, Button::Shift, [&] { tap_step(app, 12); });
    CHECK(has(status(), "page=song "));
    with(app, Button::Shift, [&] { tap_step(app, 12); });
    CHECK(has(status(), "page=kit-play"));
    with(app, Button::Shift, [&] { tap_step(app, 12); });
    // A pad: the lane and the bar; the wheel's push places A1 for four bars there.
    tap_pad(app, song_pad(0, 2));
    CHECK(has(status(), "song_cursor=3"));
    press(app, Button::MainPush);
    CHECK(has(status(), "song_clips=1"));
    CHECK(rig.render(1) == 0); // the pads on Song are the song, not sounds
    // Copy: duplicated after itself, the cursor on it; Delete: gone again.
    press(app, Button::Copy);
    CHECK(has(status(), "song_clips=2") && has(status(), "song_cursor=7"));
    press(app, Button::Delete);
    CHECK(has(status(), "song_clips=1"));
    // The wheel back onto the clip; Loop: the brace on its bars.
    turn_wheel(app, -4);
    CHECK(has(status(), "song_cursor=3"));
    press(app, Button::Loop);
    CHECK(has(status(), "song_loop=2-6"));
    // Shift + push: a marker.
    with(app, Button::Shift, [&] { press(app, Button::MainPush); });
    CHECK(has(status(), "song_markers=1"));
    snap(app, "song-marker");
    // Shift + turn: the marker's name either way, round the list; off a marker, nothing.
    auto marker_name = [&] {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        const auto& song = rig.desk().song();
        int at = song.marker_at(rig.desk().cursor);
        return at < 0 ? std::string() : std::string(song.markers[size_t(at)].name);
    };
    CHECK(marker_name() == "INTRO");
    with(app, Button::Shift, [&] { turn_wheel(app, 1); });
    CHECK(marker_name() == "VERSE" && has(status(), "job=SongMarkerName"));
    with(app, Button::Shift, [&] { turn_wheel(app, -2); });
    CHECK(marker_name() == "OUTRO" && has(status(), "song_markers=1"));
    with(app, Button::Shift, [&] { turn_wheel(app, 1); });
    CHECK(marker_name() == "INTRO");
    // Knob 2: the clip's length; knob 1 its pattern.
    turn_knob(app, 1, 2);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(rig.desk().song().clips[size_t(rig.desk().clip_here(0))].bars == 6);
    }
    turn_knob(app, 0, 1);
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(rig.desk().song().clips[size_t(rig.desk().clip_here(0))].pattern == 1);
    }
    // Mute held + the clip's pad: muted.
    with(app, Button::Mute, [&] { tap_pad(app, song_pad(0, 2)); });
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(rig.desk().song().clips[size_t(rig.desk().clip_here(0))].muted);
        CHECK(!rig.studio().current().mix.mute); // not the track
    }
    // Copy held + the clip's pad, then lane 2's bar 1: a copy there.
    with(app, Button::Copy, [&] { tap_pad(app, song_pad(0, 2)); tap_pad(app, song_pad(1, 0)); });
    CHECK(has(status(), "song_clips=2"));
    // Delete held + that pad: gone.
    with(app, Button::Delete, [&] { tap_pad(app, song_pad(1, 0)); });
    CHECK(has(status(), "song_clips=1"));
    // A step held and another: the loop from the first bar to the second.
    app.surface(make_event(0x90, step_note(0), 127));
    tap_step(app, 3);
    app.surface(make_event(0x80, step_note(0), 0));
    CHECK(has(status(), "song_loop=0-4"));
    tap_step(app, 9);
    CHECK(has(status(), "song_cursor=10"));
    // Shift + Left: back to the marker; Left / Right a page of eight.
    with(app, Button::Shift, [&] { press(app, Button::Left); });
    CHECK(has(status(), "song_cursor=3"));
    // Delete held + push: the marker under the cursor gone; the clip stays.
    with(app, Button::Delete, [&] { press(app, Button::MainPush); });
    CHECK(has(status(), "song_markers=0") && has(status(), "song_clips=1") && has(status(), "job=SongMarkerRemove"));
    press(app, Button::Right);
    CHECK(has(status(), "song_cursor=11"));
    // Plus and Minus: the bank of four lanes, as Session's rows (Minus the four below), each lit where it moves.
    CHECK(button_light(app, Button::Up) == 0 && button_light(app, Button::Down) == white_dim); // the first four: none above
    press(app, Button::Down);
    CHECK(has(status(), "track=5 "));
    CHECK(button_light(app, Button::Up) == white_dim && button_light(app, Button::Down) == white_dim);
    press(app, Button::Down);
    press(app, Button::Down);
    CHECK(has(status(), "track=13 "));
    CHECK(button_light(app, Button::Up) == white_dim && button_light(app, Button::Down) == 0); // the last four: none below
    press(app, Button::Down); // nothing below: it stays
    CHECK(has(status(), "track=13 "));
    press(app, Button::Up);
    press(app, Button::Up);
    press(app, Button::Up);
    CHECK(has(status(), "track=1 "));
    press(app, Button::Up); // nothing above: it stays
    CHECK(has(status(), "track=1 ") && has(status(), "page=song "));
    // A track button held + a step: that track picked, Song staying (its lane).
    hold(app, Button::Row1, true);
    tap_step(app, 1);
    hold(app, Button::Row1, false);
    CHECK(has(status(), "track=2 ") && has(status(), "page=song "));
    hold(app, Button::Row1, true);
    tap_step(app, 0);
    hold(app, Button::Row1, false);
    CHECK(has(status(), "track=1 ") && has(status(), "page=song "));
    // The wheel's push on a clip: its jobs; the seventh unmutes it.
    turn_wheel(app, -8);
    press(app, Button::MainPush);
    CHECK(has(status(), "page=song-clip"));
    snap(app, "clip-sheet");
    turn_wheel(app, 6);
    press(app, Button::MainPush);
    CHECK(has(status(), "page=song "));
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        CHECK(!rig.desk().song().clips[size_t(rig.desk().clip_here(0))].muted);
    }
    // Play: the song from the cursor; again: stopped.
    std::this_thread::sleep_for(std::chrono::milliseconds(700)); // the touched knob let go
    snap(app, "song");
    press(app, Button::Play);
    rig.render(4);
    CHECK(has(status(), "song_playing=1 song_bar=3"));
    snap(app, "song-playing");
    press(app, Button::Play);
    rig.render(2);
    CHECK(has(status(), "playing=0"));
    // Rec on Song: the song plays, launches written.
    press(app, Button::Rec);
    rig.render(2);
    CHECK(has(status(), "song_playing=1") && has(status(), "song_rec=1"));
    press(app, Button::Rec);
    press(app, Button::Play);
    rig.render(2);
    // Sampling on Song: EXPORT; a 16-bit mixdown, then where it went.
    press(app, Button::Sample);
    CHECK(has(status(), "page=song-export"));
    snap(app, "export");
    turn_wheel(app, 2);
    press(app, Button::MainPush);
    rig.render(200);
    snap(app, "exporting");
    CHECK(rig.until([&] { return !rig.desk().exports().busy(); }, 30));
    CHECK(has(status(), "export=Mixdowns/Tune.wav") && has(status(), "export_done=1"));
    CHECK(wav_info(home + "/Mixdowns/Tune.wav").bits == 16);
    snap(app, "exported");
    press(app, Button::MainPush);
    CHECK(has(status(), "page=song "));
    press(app, Button::Back);
    CHECK(has(status(), "page=kit-play"));
    // A track button held + Sampling: PRINT for track 2 (the second button).
    hold(app, Button::Row2, true);
    press(app, Button::Sample);
    hold(app, Button::Row2, false);
    CHECK(has(status(), "page=print") && has(status(), "print_sheet=2") && has(status(), "track=2 "));
    // Left / Right the patterns' bank, as Plus / Minus.
    press(app, Button::Right);
    CHECK(has(status(), "print_bank=2"));
    press(app, Button::Left);
    CHECK(has(status(), "print_bank=1"));
    snap(app, "print");
    press(app, Button::MainPush); // FREEZE
    snap(app, "printing");
    CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return rig.desk().printer().frozen(1); }, 30));
    rig.render(4);
    CHECK(has(status(), "frozen=1"));
    press(app, Button::Back);
    CHECK(has(status(), "page=kit-play"));
    snap(app, "frozen");
    // A knob on the frozen track asks first; push: live again.
    turn_knob(app, 0, 3);
    CHECK(has(status(), "page=unfreeze"));
    snap(app, "unfreeze");
    press(app, Button::MainPush);
    CHECK(has(status(), "frozen=0") && has(status(), "page=kit-play"));
    // Note/Session held + Sampling, from the patterns grid (Melodee's Seq held + Sample Record): PRINT for the selected
    // track, its patterns on the pads; Note/Session let go leaves it open.
    hold(app, Button::Menu, true);
    press(app, Button::Sample);
    hold(app, Button::Menu, false);
    CHECK(has(status(), "page=print") && has(status(), "print_sheet=2") && has(status(), "track=2 "));
    press(app, Button::Back);
    CHECK(has(status(), "page=kit-play"));
}

} // namespace

// Jam capture (melodee-sample's, after Melodee FM-1's jam to song): the bars played outside Song are logged; Capture on
// Song lays them after the song's end, a clip for each run of a pattern, a marker where a sequence took over.
void test_jam_capture() {
    std::string folder = "build/test-samples", home = "build/test-home-song-jam", loop = folder + "/loop.wav";
    write_project(home, loop);
    Rig rig(folder, home);
    auto& app = rig.app;
    auto& desk = rig.desk();
    auto status = [&] { return app.status(); };
    {
        std::lock_guard<std::mutex> guard(rig.studio().lock);
        desk.next_pattern = 0; desk.next_bars = 2;
        desk.place(0, 0); // the song: two bars
        rig.studio().select(0);
        rig.studio().sequencer().launch_scene(1); // track 1's B1 (A2), track 2 plays on its A1
        rig.studio().play();
    }
    const uint32_t bar = rig.studio().project().bar_ticks();
    double bar_seconds = 60.0 / (rig.studio().tempo() / 10.0) * 4;
    CHECK(rig.until([&] { std::lock_guard<std::mutex> g(rig.studio().lock); return rig.studio().host().ticks() >= 3 * bar; }, bar_seconds * 5));
    { std::lock_guard<std::mutex> guard(rig.studio().lock); rig.studio().stop(); }
    rig.render(4);
    app.service();
    CHECK(desk.jam_bars() >= 3);
    with(app, Button::Shift, [&] { tap_step(app, 12); });
    CHECK(has(status(), "page=song ") && has(status(), "jam="));
    press(app, Button::Capture);
    std::lock_guard<std::mutex> guard(rig.studio().lock);
    const auto& song = desk.song();
    int first = desk.clip_at(0, 2), second = desk.clip_at(1, 2);
    CHECK(first >= 0 && song.clips[size_t(first)].pattern == 1 && song.clips[size_t(first)].bars >= 3);
    CHECK(second >= 0 && song.clips[size_t(second)].pattern == 0);
    CHECK(song.marker_count == 1 && song.markers[0].bar == 2 && std::string(song.markers[0].name) == "SEQ 2");
    CHECK(desk.cursor == 2);
}

int main() {
    std::cerr << "test_wav_out\n";
    test_wav_out();
    std::cerr << "test_song_model\n";
    test_song_model();
    std::cerr << "test_song_plays\n";
    test_song_plays();
    std::cerr << "test_jam_capture\n";
    test_jam_capture();
    std::cerr << "test_midi_file\n";
    test_midi_file();
    std::cerr << "test_live_numbers\n";
    test_live_numbers();
    std::cerr << "test_live_set_details\n";
    test_live_set_details();
    std::cerr << "test_exports\n";
    test_exports();
    std::cerr << "test_print_and_freeze\n";
    test_print_and_freeze();
    std::cerr << "test_open_while_printing\n";
    test_open_while_printing();
    std::cerr << "test_synth_freeze\n";
    test_synth_freeze();
    std::cerr << "test_synth_print_arp\n";
    test_synth_print_arp();
    std::cerr << "test_song_screens\n";
    test_song_screens();
    std::cerr << "test_pad_layouts\n";
    test_pad_layouts();
    std::cout << "song-tests: " << checks - failures << " of " << checks << " checks passed\n";
    return failures ? 1 : 0;
}
