// SPDX-License-Identifier: AGPL-3.0-only
// Tests for undo, projects and the system (docs/PARITY.md's "MIDI & sync &
// undo & projects" rows that are this area's): the history alone, then
// through the Move app with the Move's own keys.
#include "app/history.h"
#include "app/new_project.h"
#include "app/melodee_app.h"
#include "move/controls.h"
#include "move/tools.h"
#include "ui/track_style.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

using namespace move;

namespace {

int failures = 0, checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; std::cerr << __FILE__ << ':' << __LINE__ << ": " #condition "\n"; } } while (0)

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void press(App& app, Button button) {
    app.surface(make_event(0xb0, button_cc(button), 127));
    app.surface(make_event(0xb0, button_cc(button), 0));
}
void down(App& app, Button button) { app.surface(make_event(0xb0, button_cc(button), 127)); }
void up(App& app, Button button) { app.surface(make_event(0xb0, button_cc(button), 0)); }
template <class Do> void with(App& app, Button held, Do&& what) { down(app, held); what(); up(app, held); }
void turn_knob(App& app, unsigned knob, int detents) {
    app.surface(make_event(0xb0, uint8_t(knob_first_cc + knob), uint8_t(detents < 0 ? 128 + detents : detents)));
}
void turn_wheel(App& app, int detents) { app.surface(make_event(0xb0, main_knob_cc, uint8_t(detents < 0 ? 128 + detents : detents))); }
void tap_pad(App& app, unsigned pad) {
    app.surface(make_event(0x90, pad_note(pad), 100));
    app.surface(make_event(0x80, pad_note(pad), 0));
}
// Time passing for the gestures: holds come due, a knob left still closes its step.
void later(App& app, std::chrono::milliseconds by) {
    Lights lights;
    app.lights(lights, App::Clock::now() + by);
}

// ---------------------------------------------------------------- the history alone

void test_history() {
    auto project = app::new_project();
    auto bank = std::make_unique<melodee::PatternBank>();
    app::MoveExtras extras;
    project->tracks[0].engine = melodee::EngineKind::Sampler;
    app::Live live {*project, *bank, extras};
    app::History history;
    history.reset(live);
    auto now = app::History::Clock::now();
    CHECK(!history.close(live, "NOTHING", -1, now)); // nothing changed: no step

    // A pad tuned: one step, on track 1, its bytes alone.
    project->tracks[0].pads[4].pitch = 7;
    CHECK(history.close(live, "TUNE A05", -1, now));
    CHECK(history.size() == 1 && history.kept(0).track == 0 && history.kept(0).what == "TUNE A05");
    CHECK(history.kept(0).tracks.test(0) && !history.kept(0).globals);
    size_t bytes = 0;
    for (const auto& range : history.kept(0).project) bytes += range.before.size();
    CHECK(bytes > 0 && bytes <= 64);

    // A mute is no step, and no undo touches it later.
    project->tracks[0].mix.mute = true;
    CHECK(!history.close(live, "MUTE", -1, now, false));
    CHECK(history.size() == 1);

    // The tempo: a global, the tempo alone.
    project->tempo = 1300;
    CHECK(history.close(live, "TEMPO", -1, now));
    CHECK(history.kept(1).globals && history.kept(1).tempo_only && history.kept(1).track == -1);

    // A pattern and a sample slot.
    bank->at[2][5].events.push_back({});
    project->samples.edit(40).path[0] = 'x';
    CHECK(history.close(live, "NOTES", -1, now));
    CHECK(history.kept(2).patterns.size() == 1 && history.kept(2).samples.size() == 1);

    // Undo three times, then redo one.
    CHECK(history.undo(live) && bank->at[2][5].events.empty() && !project->samples[40].path[0]);
    CHECK(history.undo(live) && project->tempo == 1200);
    CHECK(history.undo(live) && project->tracks[0].pads[4].pitch == 0);
    CHECK(project->tracks[0].mix.mute); // the mute stays
    CHECK(!history.undo(live) && history.redos() == 3);
    CHECK(history.redo(live) && project->tracks[0].pads[4].pitch == 7);
    CHECK(!history.close(live, "NONE", -1, now)); // undo and redo leave the baseline as the project is
    // A new step forgets the steps undone.
    project->tracks[3].name[0] = 'Z';
    CHECK(history.close(live, "NAME", -1, now));
    CHECK(history.redos() == 0 && history.size() == 2);

    // Module values: only the keys the screens set, the rest moving with the module.
    live.modules[1].present = true;
    live.modules[1].file.module = "obxd";
    live.modules[1].file.values = {{"cutoff", "0.5"}, {"reso", "0.1"}};
    CHECK(!history.close(live, "LOADED", -1, now, false));
    live.modules[1].file.values = {{"cutoff", "0.7"}, {"reso", "0.3"}};
    live.edited[1] = {"cutoff"};
    CHECK(history.close(live, "CUTOFF", -1, now));
    CHECK(history.kept(2).modules.size() == 1 && history.kept(2).modules[0].keys.size() == 1 && history.kept(2).modules[0].keys[0].before == "0.5");
    CHECK(history.kept(2).track == 1);
    live.edited[1].clear();
    // Another module picked over it: the whole state, both sides.
    live.modules[1].file.module = "surge";
    CHECK(history.close(live, "SYNTH SURGE", -1, now));
    CHECK(history.kept(3).modules[0].whole && history.kept(3).modules[0].before.file.module == "obxd");

    // 512 steps at most, as long as they hold under the budget.
    for (int n = 0; n < int(app::History::depth) + 8; ++n) {
        project->tracks[5].pads[0].level = uint8_t(n);
        history.close(live, "LEVEL", -1, now);
    }
    CHECK(app::History::depth == 512 && history.size() == app::History::depth && history.bytes() < app::History::budget);
    // Every slot a step could bring back.
    std::vector<bool> used(melodee::sample_slots);
    history.slots_in_use(used);
    CHECK(!used[40]); // undone, then forgotten by the steps after
}

// ---------------------------------------------------------------- undo through the app

void test_undo_app() {
    std::string folder = "build/test-samples", loop = folder + "/loop.wav", home = "build/test-home-undo";
    std::filesystem::create_directories(folder);
    std::filesystem::remove_all(home);
    CHECK(write_test_loop(loop));
    app::MelodeeApp melodee(folder, home);
    Session session;
    melodee.attach(session);
    CHECK(melodee.load_now(loop, 0).empty());
    melodee.studio().close_step("LOAD A01"); // as the service thread closes a load
    auto pitch = [&] { return int(melodee.studio().project().tracks[0].pads[0].pitch); };
    auto status = [&] { return melodee.status(); };
    CHECK(has(status(), " undo=1 "));

    // Knob 1's turns are one step, closed by another control.
    turn_knob(melodee, 0, 1);
    turn_knob(melodee, 0, 1);
    turn_knob(melodee, 0, 1);
    CHECK(pitch() == 3);
    press(melodee, Button::Undo); // Undo (a tap) closes the turns' step, then takes it back
    CHECK(pitch() == 0);
    CHECK(has(status(), "undo_last=TUNE_A01"));
    with(melodee, Button::Shift, [&] { press(melodee, Button::Undo); }); // Shift + Undo: redo
    CHECK(pitch() == 3);

    // A knob left still two seconds closes its step: two steps.
    turn_knob(melodee, 1, -10);
    later(melodee, std::chrono::milliseconds(2100));
    turn_knob(melodee, 1, -10);
    press(melodee, Button::Undo);
    CHECK(melodee.studio().project().tracks[0].pads[0].level == 100 - 10);
    press(melodee, Button::Undo);
    CHECK(melodee.studio().project().tracks[0].pads[0].level == 100);

    // Playing a pad is no step; Undo takes back the tune again.
    tap_pad(melodee, 0);
    press(melodee, Button::Undo);
    CHECK(pitch() == 0);

    // Undo held: the list. The wheel moves; push goes there.
    down(melodee, Button::Undo);
    later(melodee, std::chrono::milliseconds(500));
    up(melodee, Button::Undo);
    CHECK(has(status(), "page=undo-list"));
    CHECK(has(status(), "undo_cursor=3")); // three steps undone above the state in hand
    turn_wheel(melodee, -3);                // up to the newest undone (redo all three)
    press(melodee, Button::MainPush);
    CHECK(!has(status(), "page=undo-list"));
    CHECK(pitch() == 3 && melodee.studio().project().tracks[0].pads[0].level == 80);
    CHECK(has(status(), " redo=0 "));

    // Track 2 (a synth with no module yet) deleted, then undone: back as it was.
    auto& studio = melodee.studio();
    CHECK(studio.kind(1) == app::TrackKind::Synth);
    {
        std::lock_guard<std::mutex> guard(studio.lock);
        studio.delete_track(1);
    }
    studio.close_step("DELETE TRACK");
    CHECK(studio.kind(1) == app::TrackKind::Empty);
    press(melodee, Button::Undo);
    CHECK(studio.kind(1) == app::TrackKind::Synth);
    with(melodee, Button::Shift, [&] { press(melodee, Button::Undo); });
    CHECK(studio.kind(1) == app::TrackKind::Empty);
    press(melodee, Button::Undo);

    // The tempo: Shift + Step 5, the wheel; undone as a global.
    with(melodee, Button::Shift, [&] { melodee.surface(make_event(0x90, step_note(4), 127)); melodee.surface(make_event(0x80, step_note(4), 0)); });
    turn_wheel(melodee, 5);
    press(melodee, Button::Back);
    CHECK(studio.tempo() == 1250);
    press(melodee, Button::Undo);
    CHECK(studio.tempo() == 1200);
}

// ---------------------------------------------------------------- projects, Setup, track options

void tap_step(App& app, unsigned step) {
    app.surface(make_event(0x90, step_note(step), 127));
    app.surface(make_event(0x80, step_note(step), 0));
}
void shift_step(App& app, unsigned step) { with(app, Button::Shift, [&] { tap_step(app, step); }); }
unsigned overview_pad(unsigned slot) { return (3 - slot / 8) * 8 + slot % 8; } // the Set Overview's: the top row first

void test_projects() {
    std::string folder = "build/test-samples", loop = folder + "/loop.wav", home = "build/test-home-projects";
    std::filesystem::create_directories(folder);
    std::filesystem::remove_all(home);
    CHECK(write_test_loop(loop));
    app::MelodeeApp melodee(folder, home);
    Session session;
    melodee.attach(session);
    auto status = [&] { return melodee.status(); };
    CHECK(melodee.save_now().empty());
    CHECK(has(status(), " project=Move "));

    // Shift + Step 1: the projects, read by the service thread.
    shift_step(melodee, 0);
    CHECK(has(status(), "page=projects"));
    melodee.service();
    CHECK(has(status(), "overview_items=1 ") && has(status(), "overview_item=Move"));
    // An empty pad, then Back: a new project there.
    tap_pad(melodee, overview_pad(1));
    press(melodee, Button::Back);
    melodee.service();
    CHECK(has(status(), " project=Project_1 ") && has(status(), "page=kit-play"));
    CHECK(std::filesystem::exists(home + "/Projects/Project 1.mldp"));
    CHECK(has(status(), " undo=0 ")); // a project opened: nothing to undo

    // Back to Move: pick it, a track button opens it.
    shift_step(melodee, 0);
    melodee.service();
    CHECK(has(status(), "overview_items=2 ") && has(status(), "overview_item=Project_1"));
    tap_pad(melodee, overview_pad(0));
    press(melodee, Button::Row1);
    melodee.service();
    CHECK(has(status(), " project=Move ") && has(status(), "track=1 "));

    // A project's loops (the Looper's) beside it follow it.
    std::filesystem::create_directories(home + "/Projects/Move Loops");
    { std::ofstream loop_file(home + "/Projects/Move Loops/Loop 1.wav"); loop_file << "x"; }
    // Its options (the wheel's push): Rename, typed the Move's way.
    shift_step(melodee, 0);
    melodee.service();
    press(melodee, Button::MainPush);
    CHECK(has(status(), "page=project-options"));
    // The open project, saved: its own rows, SAVE first, never another project's OPEN ... DELETE.
    CHECK(has(status(), " option_first=SAVE"));
    turn_wheel(melodee, 2); // SAVE, SAVE AS NEW, RENAME
    press(melodee, Button::MainPush);
    CHECK(has(status(), "typing=1"));
    tap_pad(melodee, 24);   // a
    turn_wheel(melodee, 63); // the strip's end: OK
    press(melodee, Button::MainPush);
    CHECK(has(status(), "typing=0"));
    melodee.service();
    CHECK(has(status(), " project=Movea "));
    CHECK(std::filesystem::exists(home + "/Projects/Movea.mldp") && !std::filesystem::exists(home + "/Projects/Move.mldp"));
    CHECK(std::filesystem::exists(home + "/Projects/Movea Loops/Loop 1.wav") && !std::filesystem::exists(home + "/Projects/Move Loops"));

    // Delete + Project 1's pad asks; the pad again deletes it.
    with(melodee, Button::Delete, [&] { tap_pad(melodee, overview_pad(1)); });
    CHECK(has(status(), "page=question"));
    tap_pad(melodee, overview_pad(1));
    melodee.service();
    CHECK(!std::filesystem::exists(home + "/Projects/Project 1.mldp"));
    CHECK(has(status(), "overview_items=1 "));
    // Copy + Movea's pad, then an empty pad: a copy there.
    with(melodee, Button::Copy, [&] { tap_pad(melodee, overview_pad(0)); });
    tap_pad(melodee, overview_pad(5));
    melodee.service();
    CHECK(std::filesystem::exists(home + "/Projects/Movea 2.mldp"));
    CHECK(has(status(), "overview_items=2 "));
    press(melodee, Button::Back); // the copy picked: Back opens it
    melodee.service();
    CHECK(has(status(), " project=Movea_2 "));

    // Load kit: Movea's first kit onto this one's track 1, one undo.
    shift_step(melodee, 0);
    melodee.service();
    press(melodee, Button::Back); // the open one picked: out
    CHECK(melodee.load_now(loop, 0).empty());
    melodee.studio().close_step("LOAD A01");
    {
        std::lock_guard<std::mutex> guard(melodee.studio().lock);
        melodee.studio().ask_projects({});
    }
    melodee.service();
    CHECK(melodee.studio().save_project().empty());
    // A new project, then Movea 2's kit onto it.
    shift_step(melodee, 0);
    melodee.service();
    tap_pad(melodee, overview_pad(9));
    press(melodee, Button::Back);
    melodee.service();
    CHECK(has(status(), " project=Project_1 ") && !melodee.studio().project().tracks[0].pads[0].used());
    {
        std::lock_guard<std::mutex> guard(melodee.studio().lock);
        app::Studio::ProjectJob kit;
        kit.kind = app::Studio::ProjectJob::Kind::LoadKit;
        kit.path = home + "/Projects/Movea 2.mldp";
        melodee.studio().ask_projects(kit);
    }
    melodee.service();
    CHECK(melodee.studio().project().tracks[0].pads[0].used());
    CHECK(has(status(), "samples=1 "));
    press(melodee, Button::Undo);
    CHECK(!melodee.studio().project().tracks[0].pads[0].used());
    CHECK(has(status(), "undo_last=LOAD_KIT"));

    // A project put into the folder from outside (the web page's upload): the projects look again.
    shift_step(melodee, 0);
    melodee.service();
    auto items = [&] { auto line = status(); auto at = line.find("overview_items="); return at == std::string::npos ? -1 : std::atoi(line.c_str() + at + 15); };
    int before = items();
    CHECK(has(status(), "page=projects") && before >= 2);
    std::filesystem::copy_file(home + "/Projects/Movea 2.mldp", home + "/Projects/Uploaded.mldp");
    melodee.service();
    CHECK(items() == before); // nothing said: not read again
    CHECK(melodee.command("melodee-files-changed") == "ok");
    melodee.service();
    CHECK(items() == before + 1);
}

void test_setup_and_tracks() {
    std::string folder = "build/test-samples", loop = folder + "/loop.wav", home = "build/test-home-setup";
    std::filesystem::remove_all(home);
    CHECK(write_test_loop(loop));
    app::MelodeeApp melodee(folder, home);
    Session session;
    melodee.attach(session);
    auto status = [&] { return melodee.status(); };
    auto& studio = melodee.studio();

    // Setup: PADS > RESPONSE, edited with the wheel, kept by a push.
    shift_step(melodee, 1);
    CHECK(has(status(), "page=setup") && has(status(), "setup_level=0"));
    press(melodee, Button::MainPush); // PADS
    CHECK(has(status(), "setup_level=1"));
    press(melodee, Button::MainPush); // RESPONSE: editing
    CHECK(has(status(), "setup_editing=1"));
    turn_wheel(melodee, 1);
    press(melodee, Button::MainPush);
    CHECK(studio.settings.response == 2 && has(status(), "setup_editing=0"));
    turn_wheel(melodee, 1);
    press(melodee, Button::MainPush); // PRESSURE: two values, flipped at once
    CHECK(!studio.settings.pressure);
    press(melodee, Button::Back);
    CHECK(has(status(), "setup_level=0"));
    // Another area's lines (a key=value, a word) kept as they were. (MIDI
    // Config's keys, the pad layout and the Looper's input delay are read and
    // written by Studio itself.)
    melodee.studio().settings_more["other_area"] = "other_area=2";
    melodee.studio().settings_more["other_word"] = "other_word 7";
    melodee.studio().settings_more["full"] = "full 0"; // FEATURES, gone: an old file's line is dropped
    melodee.studio().settings_more["usb_full"] = "usb_full 0"; // USB VOLUME, gone with USB audio: dropped too
    CHECK(melodee.save_now().empty());
    {   // Kept in Move.settings.
        app::MelodeeApp again(folder, home);
        CHECK(again.studio().settings.response == 2 && !again.studio().settings.pressure);
        CHECK(again.studio().settings_more.count("other_area") && again.studio().settings_more.at("other_word") == "other_word 7");
        CHECK(!again.studio().settings_more.count("full") && !again.studio().settings_more.count("usb_full"));
    }
    // WEB PAGE, past PADS, LIGHTS, then move-midi's MIDI and MIDI SYNC where
    // those screens are here: where Melodee's web page is (Kerem, 2026-12-09:
    // Shift + Capture, which showed it, clears what Capture keeps again). No
    // page here (main.cpp's web layer says where): it says so.
    int doors = studio.screen("midi-config") ? 2 : 0;
    CHECK(!studio.web_page);
    turn_wheel(melodee, 2 + doors);
    press(melodee, Button::MainPush);
    CHECK(has(status(), "page=web-page") && has(status(), "webpage_port=0 ") && has(status(), "webpage_code=none"));
    press(melodee, Button::Back);
    CHECK(has(status(), "page=setup") && has(status(), "setup_row=" + std::to_string(2 + doors) + " "));
    // The web layer's: the USB and Wi-Fi addresses, the port, a Wi-Fi browser's code waiting (in the log as
    // waiting, never its digits). The wheel turns nothing; a push or Back is Setup again.
    studio.web_page = [] {
        web::Where at;
        at.usb = "172.16.42.1";
        at.wifi = "192.168.1.23";
        at.port = 8080;
        at.code = "482913";
        at.seconds = 80;
        return at;
    };
    press(melodee, Button::MainPush);
    CHECK(has(status(), "page=web-page") && has(status(), "webpage_port=8080 ") && has(status(), "webpage_usb=172.16.42.1 "));
    CHECK(has(status(), "webpage_wifi=192.168.1.23 ") && has(status(), "webpage_code=waiting") && !has(status(), "482913"));
    turn_wheel(melodee, 1);
    CHECK(has(status(), "page=web-page"));
    press(melodee, Button::MainPush);
    CHECK(has(status(), "page=setup"));
    studio.web_page = nullptr;
    // AUTOSAVE, next (a push turns it off, again on), and USAGE LOG, then
    // ABOUT. No FEATURES: the Move is always Full.
    turn_wheel(melodee, 1);
    press(melodee, Button::MainPush);
    CHECK(!studio.settings.autosave);
    press(melodee, Button::MainPush);
    CHECK(studio.settings.autosave);
    turn_wheel(melodee, 2);
    press(melodee, Button::MainPush);
    CHECK(has(status(), "page=about"));
    press(melodee, Button::Back);
    turn_wheel(melodee, 1);           // BACK TO MOVE
    press(melodee, Button::MainPush);
    CHECK(melodee.finished());
    studio.quit = false;
    press(melodee, Button::Back);

    // Track options: Shift + track button 2, its colour, undone.
    with(melodee, Button::Shift, [&] { press(melodee, Button::Row2); });
    CHECK(has(status(), "page=track-options") && has(status(), "options_track=2"));
    press(melodee, Button::MainPush); // COLOUR: editing
    turn_wheel(melodee, 3);
    press(melodee, Button::MainPush);
    CHECK(studio.project().tracks[1].colour == 3 && studio.colour_of(1).bright == ui::track_colours[2].bright);
    press(melodee, Button::Back);
    press(melodee, Button::Undo);
    CHECK(studio.project().tracks[1].colour == 0 && studio.colour_of(1).bright == ui::track_colour(1).bright);
    // Its name, typed.
    with(melodee, Button::Shift, [&] { press(melodee, Button::Row2); });
    turn_wheel(melodee, 1);
    press(melodee, Button::MainPush); // NAME
    CHECK(has(status(), "typing=1"));
    for (int n = 0; n < 8; ++n) press(melodee, Button::Back); // "SYNTH 2" deleted
    tap_pad(melodee, 24); tap_pad(melodee, 25);              // "ab"
    turn_wheel(melodee, 63);
    press(melodee, Button::MainPush);
    CHECK(std::string(studio.project().tracks[1].name) == "ab");
    press(melodee, Button::Undo);
    CHECK(std::string(studio.project().tracks[1].name) == "SYNTH 2");

    // Moving track 1 (the kit) to 3: trading places with nothing.
    down(melodee, Button::Row1);
    down(melodee, Button::Shift);
    down(melodee, Button::Copy);
    tap_step(melodee, 0);
    tap_step(melodee, 2);
    up(melodee, Button::Copy);
    up(melodee, Button::Shift);
    up(melodee, Button::Row1);
    CHECK(studio.kind(2) == app::TrackKind::Kit && studio.kind(0) == app::TrackKind::Empty);
    press(melodee, Button::Undo);
    CHECK(studio.kind(0) == app::TrackKind::Kit && studio.kind(2) == app::TrackKind::Empty);

    // Delete + knob 1's touch: no motion, so its value back to its start.
    studio.select(0);
    CHECK(melodee.load_now(loop, 0).empty());
    turn_knob(melodee, 0, 5);
    CHECK(studio.project().tracks[0].pads[0].pitch == 5);
    with(melodee, Button::Delete, [&] { melodee.surface(make_event(0x90, 0, 127)); melodee.surface(make_event(0x80, 0, 0)); });
    CHECK(studio.project().tracks[0].pads[0].pitch == 0);
    press(melodee, Button::Undo);
    CHECK(studio.project().tracks[0].pads[0].pitch == 5);

    // The light show on: the pads follow it, not the kit.
    studio.settings.light_show = true;
    studio.settings.show_style = 4; // Levels: silent, every pad dark
    Lights lights;
    melodee.lights(lights, App::Clock::now());
    CHECK(lights.pad_wanted(0) == 0);
    studio.settings.light_show = false;
    melodee.lights(lights, App::Clock::now());
    CHECK(lights.pad_wanted(0) != 0); // A01 holds the loop
}

} // namespace

// An MPC project (.xpj: gzip around the header lines and the JSON), as melodee-sample's tests/test_mpc_project.py
// writes one: a drum track of `pads` instruments, sequence 2 with two notes on it; a keygroup track (MPC 3) if asked.
std::string instrument_json(const std::string& file, int start, int end, bool one_shot = true, int low = -1, int high = -1, int root = -1) {
    std::string zones = low >= 0 ? ",\"lowNote\":" + std::to_string(low) + ",\"highNote\":" + std::to_string(high) : "";
    std::string rooted = root >= 0 ? ",\"rootNote\":" + std::to_string(root) : "";
    return "{\"coarseTune\":0,\"fineTune\":0,\"monophonic\":true,\"whichMuteGroup\":0,\"loopLock\":true,\"warpEnable\":false,"
           "\"bpmLock\":true,\"synthSection\":{\"ampEnvelope\":{\"Attack\":{\"value0\":0.0},\"Decay\":{\"value0\":0.05},"
           "\"Sustain\":{\"value0\":1.0},\"Release\":{\"value0\":0.0},\"DecayFromEnd\":{\"value0\":true},\"OneShot\":{\"value0\":" +
           std::string(one_shot ? "true" : "false") + "}},\"velocitySensitivity\":1.0,\"filterData\":{\"value0\":{\"filterType\":29,"
           "\"filterCutoff\":1.0,\"filterResonance\":0.0,\"filterEnvelopeAmount\":0.0}}},\"mixable\":{\"volume\":0.7079457640647888,"
           "\"pan\":0.5}" + zones + ",\"layersv\":[{\"active\":true,\"sampleFile\":\"" + file + "\",\"coarseTune\":0,\"fineTune\":0,"
           "\"direction\":0,\"loopMode\":0,\"layerLoopModeOverridesSliceLoopMode\":true" + rooted + ",\"sliceInfo\":{\"Start\":" +
           std::to_string(start) + ",\"End\":" + std::to_string(end) + ",\"LoopStart\":" + std::to_string(start) + ",\"LoopMode\":1}}]}";
}
std::string note_json(int time, int key) {
    return "{\"time\":" + std::to_string(time) + ",\"type\":3,\"muted\":false,\"note\":{\"note\":" + std::to_string(key) +
           ",\"velocity\":1.0,\"length\":240,\"probability\":100}}";
}
bool write_xpj(const std::string& path, bool keygroup) {
    std::string pads = instrument_json("Kick.wav", 10, 90);
    for (int n = 1; n < 128; ++n) pads += "," + instrument_json("", 0, 0);
    std::string map;
    for (int n = 0; n < 128; ++n) map += (n ? "," : "") + std::string("\"value") + std::to_string(n) + "\":" + std::to_string(36 + n);
    std::string tracks = "{\"name\":\"Out 1/2\",\"program\":{\"type\":9}},{\"name\":\"Drum 001\",\"volume\":0.7079,\"mute\":false,"
                         "\"program\":{\"type\":0,\"padNoteMap\":{\"noteForPad\":{" + map + "}},\"mixable\":{\"volume\":1.0,"
                         "\"pan\":0.5,\"mute\":false,\"solo\":false},\"drum\":{\"instruments\":[" + pads + "]}}}";
    std::string clips = "{\"key\":\"Drum 001\",\"value\":{\"eventList\":{\"events\":[" + note_json(0, 36) + "," + note_json(960, 37) + "]}}}";
    if (keygroup) {
        std::string zones = instrument_json("Low.wav", 0, 100, false, 0, 59, 49) + "," + instrument_json("High.wav", 0, 100, false, 60, 127, 73);
        for (int n = 2; n < 128; ++n) zones += "," + instrument_json("", 0, 0);
        tracks += ",{\"name\":\"Keys\",\"program\":{\"type\":1,\"mixable\":{\"volume\":0.7079457640647888,\"pan\":0.5},"
                  "\"keygroup\":{\"numKeygroups\":2},\"drum\":{\"monophonic\":false,\"instruments\":[" + zones + "]}}}";
        clips += ",{\"key\":\"Keys\",\"value\":{\"eventList\":{\"events\":[" + note_json(0, 64) + "," + note_json(480, 52) + "]}}}";
    }
    std::string sequence = "{\"name\":\"Sequence\",\"bpm\":105.0,\"lengthPulses\":7680,\"timeSignatureTrack\":{\"timeSignatures\":"
                           "[{\"beatsPerBar\":4,\"beatLength\":960,\"barStart\":0}]},\"trackClipMaps\":[[" + clips + "]]}";
    std::string json = "{\"data\":{\"version\":28,\"masterTempoEnabled\":false,\"masterTempo\":105.0,\"currentSequence\":1,"
                       "\"tracks\":[" + tracks + "],\"sequences\":[{\"key\":1,\"value\":" + sequence + "}]}}";
    std::string text = "ACVS\n1.3.0.12\nSerialisableProjectData\njson\nLinux\n" + json;
    juce::File file(path);
    file.deleteFile();
    juce::FileOutputStream out(file);
    if (!out.openedOk()) return false;
    {
        juce::GZIPCompressorOutputStream gzip(out, 6, juce::GZIPCompressorOutputStream::windowBitsGZIP);
        gzip.write(text.data(), text.size());
        gzip.flush();
    }
    return true;
}

// MPC Sample and MPC 3 projects open as a copy (Melodee's importer, compiled unchanged): a .mldp beside the .xpj, saved
// soon, the .xpj untouched; its kit's samples from its _[ProjectData] folder, its notes, an MPC 3 keygroup track too.
void test_mpc_projects() {
    std::string folder = "build/test-samples", home = "build/test-home-mpc", projects = home + "/Projects";
    std::filesystem::remove_all(home);
    for (const char* name : {"Song", "Keys"}) {
        std::string data = projects + "/" + name + "_[ProjectData]";
        std::filesystem::create_directories(data);
        CHECK(write_test_loop(data + "/Kick.wav") && write_test_loop(data + "/Low.wav") && write_test_loop(data + "/High.wav"));
    }
    CHECK(write_xpj(projects + "/Song.xpj", false) && write_xpj(projects + "/Keys.xpj", true));
    auto bytes_of = [](const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const std::string song_before = bytes_of(projects + "/Song.xpj");
    app::MelodeeApp melodee(folder, home);
    Session session;
    melodee.attach(session);
    auto& studio = melodee.studio();
    // The MPC Sample's: one drum track.
    CHECK(studio.open_project(projects + "/Song.xpj").empty());
    for (int pass = 0; pass < 20 && !has(melodee.status(), "loading=0"); ++pass) melodee.service();
    melodee.service();
    CHECK(has(melodee.status(), " project=Song ") && has(melodee.status(), "samples=1 "));
    CHECK(studio.project_path() == projects + "/Song.mldp");
    CHECK(studio.kind(0) == app::TrackKind::Kit && studio.project().tracks[0].pads[0].used());
    CHECK(studio.patterns().at[0][1].events.size() == 2 && studio.project().tempo == 1050);
    CHECK(melodee.save_now().empty() && std::filesystem::exists(projects + "/Song.mldp"));
    CHECK(bytes_of(projects + "/Song.xpj") == song_before);
    // An MPC 3 project with a keygroup track: a keygroup track here, its two zones, its notes.
    CHECK(studio.open_project(projects + "/Keys.xpj").empty());
    for (int pass = 0; pass < 20 && !has(melodee.status(), "loading=0"); ++pass) melodee.service();
    melodee.service();
    CHECK(has(melodee.status(), " project=Keys ") && studio.project_path() == projects + "/Keys.mldp");
    CHECK(studio.kind(0) == app::TrackKind::Kit && studio.kind(1) == app::TrackKind::Keys);
    CHECK(studio.patterns().at[1][1].events.size() == 2);
    // Opened again: a second copy beside, the first kept.
    CHECK(studio.open_project(projects + "/Song.xpj").empty());
    melodee.service();
    CHECK(studio.project_path() != projects + "/Song.mldp" && std::filesystem::exists(projects + "/Song.mldp"));
}

// A track's colour (melodee-sample's issue 69): Melodee's own (Track::colour, TCOL), through the file; the MVPJ
// `track_colour T N` lines of older Move builds (N a palette index) read into it, TCOL first.
void test_track_colours() {
    auto project = app::new_project();
    auto bank = std::make_unique<melodee::PatternBank>();
    app::PluginStates states;
    app::MoveExtras extras;
    extras.colour = ui::track_colours[4].bright;
    extras.bypass[3] = 1;          // a module bypassed (Mute + push), kept with the project
    extras.repeat_pressure[5] = 1; // Note Repeat's PRESSURE, kept per track
    project->tracks[5].colour = 7;
    auto bytes = app::project_file_bytes(*project, *bank, states, &extras);
    // An older build's: violet (the third track colour) on track 3, an index no track colour has on track 4, and azure
    // on track 6, which TCOL already holds.
    const std::string old = "melodee-move project 1\ntrack_colour 2 18\ntrack_colour 3 99\ntrack_colour 5 15\n";
    const char tag[4] {'M', 'V', 'P', 'J'};
    bytes.insert(bytes.end(), tag, tag + 4);
    for (int k = 0; k < 4; ++k) bytes.push_back(uint8_t(old.size() >> (8 * k)));
    bytes.insert(bytes.end(), old.begin(), old.end());
    auto read = std::make_unique<melodee::Project>();
    auto read_bank = std::make_unique<melodee::PatternBank>();
    app::MoveExtras read_extras;
    CHECK(app::read_project_bytes(bytes, *read, *read_bank, states, &read_extras).empty());
    CHECK(read->tracks[5].colour == 7 && read->tracks[2].colour == 3 && read->tracks[3].colour == 0 && read->tracks[0].colour == 0);
    CHECK(read_extras.colour == extras.colour);
    CHECK(read_extras.bypass[3] == 1 && read_extras.bypass[2] == 0 && read_extras.repeat_pressure[5] == 1 && read_extras.repeat_pressure[4] == 0);
    // Written again: TCOL alone holds them.
    auto again = app::project_file_bytes(*read, *read_bank, states, &read_extras);
    const std::string line = "track_colour";
    CHECK(std::search(again.begin(), again.end(), line.begin(), line.end()) == again.end());
}

// Setup's AUTOSAVE off (melodee-sample's issue 18): only SAVE writes the project;
// REVERT on the open project's options, pushed twice, reads its file again; a
// new project leaves the changes behind.
void test_autosave_off() {
    std::string folder = "build/test-samples", home = "build/test-home-autosave";
    std::filesystem::remove_all(home);
    app::MelodeeApp melodee(folder, home);
    Session session;
    melodee.attach(session);
    auto status = [&] { return melodee.status(); };
    auto& studio = melodee.studio();
    CHECK(melodee.save_now().empty());
    const std::string file = melodee.project_path();
    auto bytes_of = [](const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const std::string saved = bytes_of(file);
    const unsigned tempo = studio.tempo();
    auto change = [&] {
        std::lock_guard<std::mutex> hold(studio.lock);
        studio.set_tempo(studio.tempo() + 100);
        studio.changed();
    };
    { std::lock_guard<std::mutex> hold(studio.lock); studio.settings.autosave = false; }
    change();
    std::this_thread::sleep_for(std::chrono::milliseconds(3300)); // past the autosave's three seconds
    melodee.service();
    CHECK(has(status(), "unsaved=1") && bytes_of(file) == saved);
    // REVERT, second in the open project's options while it has changes: the first push asks, the second does it.
    shift_step(melodee, 0);
    melodee.service();
    press(melodee, Button::MainPush);
    CHECK(has(status(), "page=project-options"));
    turn_wheel(melodee, 1);
    press(melodee, Button::MainPush);
    CHECK(has(status(), "page=project-options") && studio.tempo() != tempo);
    press(melodee, Button::MainPush);
    melodee.service();
    CHECK(studio.tempo() == tempo && has(status(), "unsaved=0") && has(status(), " project=Move "));
    // A new project from an empty pad: the open one's changes left behind, its file as it was saved.
    change();
    shift_step(melodee, 0);
    melodee.service();
    tap_pad(melodee, overview_pad(1));
    press(melodee, Button::Back); // AUTOSAVE off with changes: asked first (CHANGES LOST: AGAIN), as OPEN's second push
    melodee.service();
    CHECK(has(status(), "page=projects") && has(status(), " project=Move "));
    press(melodee, Button::Back);
    melodee.service();
    CHECK(has(status(), " project=Project_1 ") && bytes_of(file) == saved);
}

int main() {
    test_history();
    test_undo_app();
    test_projects();
    test_setup_and_tracks();
    test_mpc_projects();
    test_track_colours();
    test_autosave_off();
    std::cout << "projects-tests: " << checks - failures << "/" << checks << " checks passed\n";
    return failures ? 1 : 0;
}
