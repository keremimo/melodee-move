// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// The carry-over (src/hooks/carry_over.*): what melodee-move's own app kept on the Move, before the switch, comes over
// to the one app's card. An old home is written here as that app wrote it (build/old-home, which the simulated Move's
// check opens too): its Move.settings, a project in Melodee's file with the old app's own sections after Melodee's
// (MVCH chops, MVPJ colours, MVMO MIDI outs) and its Schwung modules' state in the old text, a kit, a take, a loop
// beside the project, the browser's lists, a cache that must not come. It is carried to a card, and every old file is
// checked to be as it was.
#include "hooks/carry_over.h"
#include "melodee/engine/engine_info.h"
#include "melodee/model/print.h"
#include "melodee/model/project.h"
#include "melodee/model/project_file.h"
#include "melodee/model/sampler.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int failures = 0, checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; std::cerr << __FILE__ << ':' << __LINE__ << ": " #condition "\n"; } } while (0)

std::string text_of(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return in ? std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()) : std::string();
}
void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}
void write_wav(const fs::path& path, unsigned frames) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    auto le = [&](uint32_t v, int n) { for (int k = 0; k < n; ++k) out.put(char((v >> (8 * k)) & 0xff)); };
    out.write("RIFF", 4); le(36 + frames * 4, 4); out.write("WAVEfmt ", 8);
    le(16, 4); le(1, 2); le(2, 2); le(44100, 4); le(44100 * 4, 4); le(4, 2); le(16, 2);
    out.write("data", 4); le(frames * 4, 4);
    for (unsigned n = 0; n < frames; ++n) {
        const auto v = uint16_t(int16_t(std::lround(std::sin(n * 0.05) * 8000)));
        le(v, 2); le(v, 2);
    }
}
void section(std::vector<uint8_t>& bytes, const char (&tag)[5], const std::string& text) {
    bytes.insert(bytes.end(), tag, tag + 4);
    const auto size = uint32_t(text.size());
    for (int k = 0; k < 4; ++k) bytes.push_back(uint8_t(size >> (8 * k)));
    bytes.insert(bytes.end(), text.begin(), text.end());
}
std::map<std::string, std::string> sums(const fs::path& root) {
    std::map<std::string, std::string> out;
    for (const auto& entry : fs::recursive_directory_iterator(root))
        if (entry.is_regular_file()) out[entry.path().lexically_relative(root).string()] = text_of(entry.path());
    return out;
}

constexpr const char* synth_state =
    "melodee-move synth 1\ntrack 1\noctave 0\nmodule fake\npreset 2\nparam cutoff 0.5\nparam table Saw\n"
    "page browse {\"open\":\"Pads\",\"at\":3}\nuser_preset {\"name\":\"Mine\",\"hash\":\"ab12\"}\n";

// The old home, as melodee-move's own app left it.
void write_old_home(const fs::path& old, const std::string& modules) {
    fs::remove_all(old);
    const fs::path take = old / "Samples/Recorded/TAKE 1.wav";
    write_wav(take, 8000);
    write_wav(old / "Projects/Move Loops/Loop 1.wav", 4000);
    auto project = std::make_unique<melodee::Project>();
    auto patterns = std::make_unique<melodee::PatternBank>();
    auto& sample = project->samples.edit(0);
    std::snprintf(sample.path, sizeof sample.path, "%s", take.string().c_str());
    std::snprintf(sample.name, sizeof sample.name, "TAKE 1");
    melodee::load_sound(project->tracks[0], melodee::EngineKind::Sampler, 0);
    project->tracks[0].pads[0].sample = 0;
    for (unsigned step = 0; step < 16; step += 4) {
        melodee::Step hit;
        hit.notes[0] = {uint8_t(melodee::sampler_first_note), 100};
        patterns->at[0][0].set_step(step, hit);
    }
    // Two of Schwung's modules: one at its folder, one where the old app's effects wrote only "schwung".
    std::array<std::vector<uint8_t>, melodee::max_plugins> states {};
    auto& a = project->plugins[0];
    std::snprintf(a.path, sizeof a.path, "%s/sound_generators/fake", modules.c_str());
    std::snprintf(a.name, sizeof a.name, "Fake Synth");
    states[0].assign(synth_state, synth_state + std::strlen(synth_state));
    auto& b = project->plugins[1];
    std::snprintf(b.path, sizeof b.path, "schwung");
    std::snprintf(b.name, sizeof b.name, "Fake Synth");
    const std::string second = "melodee-move synth 1\ntrack 2\noctave 1\nmodule fake\nparam cutoff 0.25\n";
    states[1].assign(second.begin(), second.end());
    for (unsigned t : {1u, 2u}) {
        project->tracks[t].engine = melodee::EngineKind::Plugin;
        project->tracks[t].plugin = uint8_t(t - 1);
    }
    project->tempo = 1180;
    auto bytes = melodee::save_project(*project, *patterns, &states);
    section(bytes, "MVCH", "melodee-move chops 1\n0 0 8000 0 0 4 0 2000 2000 4000 4000 6000 6000 8000\n");
    section(bytes, "MVPJ", "melodee-move project 1\ncolour 23\ntrack_colour 3 18\n");
    section(bytes, "MVMO", "melodee-move midi 1\nout 1 5\n");
    fs::create_directories(old / "Projects");
    fs::create_directories(old / "Kits");
    std::ofstream(old / "Projects/Move.mldp", std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    std::ofstream(old / "Kits/Kit One.mldp", std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    write(old / "Projects/.move-pads", "0\tMove.mldp\n");
    write(old / "Projects/Move.mldp.chops.migrated", "melodee-move chops 1\n");
    write(old / "Move.settings",
          "melodee-move settings 1\ntrack 3\nclick 1\nclick_level 70\nvolume 1\nresponse 1\npressure 1\npad_lights 0\npad_fade 1\n"
          "brightness 2\nlight_show 0\nshow_style 1\nusage_log 0\nautosave 1\nlast " + (old / "Projects/Move.mldp").string() + "\n"
          "pads 1\nseq_quantize 100\nseq_count_in 1\nseq_rec_quantize 1\nseq_max_bars 0\nseq_click_rec 1\nmidi_port 1\nmidi_in_channel 0\n"
          "midi_out_channel 1\npad_midi_in 1\npad_midi_out 0\nmidi_sync_in 0\nmidi_sync_out 2\nmidi_thru 0\nscale_keys 0\nloop_latency 128\n"
          "in_source 8\nin_track 1\nin_post 1\nin_monitor 1\nin_threshold 0\nin_length 0\nin_gain 12\nin_line 3\nrecall_grab 0\n"
          "recall_gap 1\nrecall_trim 1\ntake_auto_end 1\ntake_end_after 2\ntake_silence 1\nbrowser_preview 1\n");
    write(old / "Starred.txt", "/data/CoreLibrary/Samples/Drums/Kick/Kick Impact.aif\n" + take.string() + "\n");
    write(old / "Recent.txt", take.string() + "\n");
    write(old / "Usage/usage-1795216042.txt", "Play 3\n");
    write(old / "Cache/peaks.bin", "not carried");
}

void test_module_state() {
    std::string module;
    const auto json = carry::module_state(synth_state, false, &module);
    CHECK(module == "fake");
    CHECK(json == "{\"values\":{\"cutoff\":\"0.5\",\"table\":\"Saw\"},\"preset\":2,"
                  "\"pages\":\"{\\\"browse\\\":\\\"{\\\\\\\"open\\\\\\\":\\\\\\\"Pads\\\\\\\",\\\\\\\"at\\\\\\\":3}\\\"}\","
                  "\"record\":\"{\\\"name\\\":\\\"Mine\\\",\\\"hash\\\":\\\"ab12\\\"}\"}");
    // An effect keeps neither preset nor record; another host's state is not one.
    CHECK(carry::module_state(synth_state, true).find("preset") == std::string::npos);
    CHECK(carry::module_state("key=value\n", false).empty());
}

void test_settings() {
    std::vector<std::string> dropped;
    const auto text = carry::settings_lines(
        "melodee-move settings 1\nclick 1\nseq_click_rec 0\npad_fade 0\nin_threshold 90\nin_gain 18\ntake_silence 2\nvolume 80\n"
        "last /old/Projects/A.mldp\nsomething=kept\n",
        [](const std::string& p) { return p.rfind("/old/", 0) == 0 ? "/card/Melodee/" + p.substr(5) : p; }, &dropped);
    auto has = [&](const std::string& line) { return text.find(line + "\n") != std::string::npos; };
    CHECK(text.rfind("last=/card/Melodee/Projects/A.mldp\n", 0) == 0);
    CHECK(has("click=1") && has("pad_fade=2") && has("threshold=-6") && has("rec_gain=6") && has("silence_db=-72"));
    CHECK(has("count_in=1") && has("something=kept"));
    CHECK(text.find("volume") == std::string::npos && dropped.size() == 1 && dropped[0] == "the main volume");
    CHECK(carry::settings_lines("not the old app's\n", [](const std::string& p) { return p; }).empty());
}

void test_carry_over() {
    const fs::path old = fs::absolute("build/old-home"), card = fs::absolute("build/carry-card");
    const std::string modules = fs::absolute("build/test-modules").string();
    write_old_home(old, modules);
    const auto before = sums(old);
    fs::remove_all(card);
    fs::create_directories(card);
    const auto report = carry::carry_over(old.string(), card.string(), modules);
    for (const auto& note : report.notes) std::cout << "carry-tests: note: " << note << '\n';
    CHECK(report.done && report.projects == 1 && report.kits == 1 && report.modules == 4 && report.chops == 2);
    CHECK(!carry::carry_over(old.string(), card.string(), modules).done); // once
    CHECK(sums(old) == before);                                            // the old home as it was
    const fs::path top = card / "Melodee";
    // The project, converted: its kit, its pattern, the chop on a copy of the take, the modules' states, the colour.
    auto project = std::make_unique<melodee::Project>();
    auto patterns = std::make_unique<melodee::PatternBank>();
    std::array<std::vector<uint8_t>, melodee::max_plugins> states {};
    const std::string bytes = text_of(top / "Projects/Move.mldp");
    CHECK(melodee::load_project(std::vector<uint8_t>(bytes.begin(), bytes.end()), *project, *patterns, nullptr, &states).empty());
    CHECK(project->tempo == 1180 && project->tracks[0].engine == melodee::EngineKind::Sampler && project->tracks[0].pads[0].sample == 0);
    CHECK(patterns->at[0][0].events.size() == 4);
    const std::string sample = project->samples[0].path;
    CHECK(sample == (top / "Samples/Chopped/TAKE 1.wav").string() && fs::is_regular_file(sample));
    CHECK(project->chops[0].slices.count == 4 && project->chops[0].unwritten && project->chops[0].slices.start[2] == 4000 &&
          project->chops[0].slices.stop[3] == 8000);
    const std::string a(states[0].begin(), states[0].end()), b(states[1].begin(), states[1].end());
    CHECK(a.rfind("{\"values\":{\"cutoff\":\"0.5\"", 0) == 0 && a.find("\"preset\":2") != std::string::npos);
    CHECK(b == "{\"values\":{\"cutoff\":\"0.25\"}}");
    CHECK(std::string(project->plugins[1].path) == modules + "/sound_generators/fake");
    CHECK(project->tracks[3].colour == 3); // the old palette's violet, track colour 3
    // Beside it: its loop and .move-pads; the old app's leftovers not.
    CHECK(fs::is_regular_file(top / "Projects/Move Loops/Loop 1.wav") && text_of(top / "Projects/.move-pads") == "0\tMove.mldp\n");
    CHECK(!fs::exists(top / "Projects/Move.mldp.chops.migrated") && !fs::exists(top / "Cache"));
    CHECK(fs::is_regular_file(top / "Projects/Kits/Kit One.mldp"));
    // Samples copied, the lists pointed at the copies, Usage kept.
    CHECK(fs::is_regular_file(top / "Samples/Recorded/TAKE 1.wav"));
    CHECK(text_of(top / "Starred.txt") == "/data/CoreLibrary/Samples/Drums/Kick/Kick Impact.aif\n" + (top / "Samples/Recorded/TAKE 1.wav").string() + "\n");
    CHECK(fs::is_regular_file(top / "Usage/usage-1795216042.txt"));
    // The settings, last: the project's copy to open, the metronome on while recording only, MIDI Config kept.
    const std::string settings = text_of(top / "settings");
    CHECK(settings.rfind("last=" + (top / "Projects/Move.mldp").string() + "\n", 0) == 0);
    CHECK(settings.find("\nclick=2\n") != std::string::npos && settings.find("\nmidi_sync_out=2\n") != std::string::npos);
    CHECK(settings.find("\npad_fade=3\n") != std::string::npos && settings.find("\nsilence_db=-60\n") != std::string::npos);
    const std::string log = text_of(top / "Carried over.txt");
    CHECK(log.find("1 projects") != std::string::npos && log.find("MIDI OUT") != std::string::npos && log.find("pad layout") != std::string::npos);
}

} // namespace

int main() {
    test_module_state();
    test_settings();
    test_carry_over();
    std::cout << "carry-tests: " << checks - failures << " of " << checks << " checks passed\n";
    return failures ? 1 : 0;
}
