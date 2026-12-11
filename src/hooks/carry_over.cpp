// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "hooks/carry_over.h"
#include "melodee/model/print.h"
#include "melodee/model/project.h"
#include "melodee/model/project_file.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>

namespace carry {
namespace {

namespace fs = std::filesystem;

constexpr char magic[8] {'M', 'E', 'L', 'O', 'D', 'E', 'E', '1'};
constexpr const char* synth_header = "melodee-move synth 1";
constexpr const char* chops_header = "melodee-move chops 1";
constexpr const char* project_header = "melodee-move project 1";
constexpr const char* midi_header = "melodee-move midi 1";
constexpr const char* settings_header = "melodee-move settings 1";
// The old app's track colours (its ui/track_style.h, track_colours[n].bright): the palette index each track colour
// 1-16 (Track::colour) was kept as in MVPJ's track_colour lines.
constexpr std::array<uint8_t, 16> old_track_palette {15, 3, 18, 8, 7, 21, 14, 1, 16, 23, 12, 20, 11, 25, 47, 4};

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return in ? std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()) : std::string();
}

// A file whole or not at all: written beside, flushed, renamed into place. Empty on success.
std::string write_whole(const fs::path& path, const void* bytes, size_t size) {
    const std::string temporary = path.string() + ".carrying";
    int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return "cannot write " + temporary + ": " + std::strerror(errno);
    const auto* data = static_cast<const uint8_t*>(bytes);
    size_t written = 0;
    while (written < size) {
        ssize_t n = write(fd, data + written, size - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            const int error = errno;
            close(fd);
            unlink(temporary.c_str());
            return "cannot write " + temporary + ": " + std::strerror(error);
        }
        written += size_t(n);
    }
    const bool flushed = fsync(fd) == 0;
    close(fd);
    if (!flushed || rename(temporary.c_str(), path.c_str()) != 0) {
        const int error = errno;
        unlink(temporary.c_str());
        return "cannot write " + path.string() + ": " + std::strerror(error);
    }
    return {};
}

// A copy of `from` at `to`, unless `to` is there already; made beside and renamed into place.
std::string copy_once(const fs::path& from, const fs::path& to) {
    std::error_code e;
    if (fs::exists(to, e)) return {};
    const fs::path temporary = to.string() + ".carrying";
    fs::copy_file(from, temporary, fs::copy_options::overwrite_existing, e);
    if (!e) fs::rename(temporary, to, e);
    if (e) {
        fs::remove(temporary, e);
        return "cannot copy " + from.string() + ": " + e.message();
    }
    return {};
}

std::string json_string(const std::string& text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char escaped[8];
                std::snprintf(escaped, sizeof escaped, "\\u%04x", c);
                out += escaped;
            } else out += char(c);
        }
    }
    return out + '"';
}

bool ends_with(const std::string& text, const std::string& end) {
    return text.size() >= end.size() && std::equal(end.rbegin(), end.rend(), text.rbegin(),
                                                    [](char a, char b) { return std::tolower(unsigned(a)) == std::tolower(unsigned(b)); });
}

// The old app's sections after Melodee's own: tag, then the text.
std::map<std::string, std::string> move_sections(const std::vector<uint8_t>& bytes) {
    std::map<std::string, std::string> out;
    if (bytes.size() < 8 || std::memcmp(bytes.data(), magic, 8)) return out;
    for (size_t at = 8; at + 8 <= bytes.size();) {
        uint32_t size = 0;
        for (int k = 0; k < 4; ++k) size |= uint32_t(bytes[at + 4 + size_t(k)]) << (8 * k);
        if (at + 8 + size > bytes.size()) break;
        const std::string tag(reinterpret_cast<const char*>(bytes.data() + at), 4);
        if (tag == "MVCH" || tag == "MVPJ" || tag == "MVMO") out[tag] = std::string(bytes.begin() + long(at + 8), bytes.begin() + long(at + 8 + size));
        at += 8 + size;
    }
    return out;
}

struct OldChop {
    unsigned slot = 0, mode = 0, count = 0;
    uint32_t from = 0, to = 0;
    int amount = 0;
    std::vector<uint32_t> starts, stops;
};

// MVCH: `slot from to mode amount count start stop ...` a line.
std::vector<OldChop> old_chops(const std::string& text) {
    std::vector<OldChop> out;
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || line != chops_header) return out;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        OldChop chop;
        if (!(fields >> chop.slot >> chop.from >> chop.to >> chop.mode >> chop.amount >> chop.count)) continue;
        if (chop.count == 0 || chop.count > melodee::max_slices || chop.slot >= melodee::sample_slots) continue;
        bool sound = true;
        for (unsigned n = 0; n < chop.count && sound; ++n) {
            uint32_t start = 0, stop = 0;
            sound = bool(fields >> start >> stop) && (!n || start > chop.starts.back());
            chop.starts.push_back(start);
            chop.stops.push_back(stop);
        }
        if (sound) out.push_back(std::move(chop));
    }
    return out;
}

// A chop as the core's CHOP section (core model/project_file.cpp: before chops were kept in the WAV files, read as
// not yet written, and written into the sample's WAV at the one app's next save): the slot, from, to, mode, amount,
// the count, the last slice's end, then each slice's start.
void append_chop(std::vector<uint8_t>& bytes, const OldChop& chop) {
    std::vector<uint8_t> body;
    auto u8 = [&](unsigned v) { body.push_back(uint8_t(v)); };
    auto u16 = [&](unsigned v) { u8(v & 0xff); u8((v >> 8) & 0xff); };
    auto u32 = [&](uint32_t v) { u16(v & 0xffff); u16(v >> 16); };
    u8(chop.slot);
    u32(chop.from);
    u32(chop.to);
    u8(std::min(chop.mode, unsigned(melodee::ChopMode::Count) - 1));
    u16(unsigned(uint16_t(int16_t(chop.amount))));
    u8(chop.count);
    u32(chop.stops.back());
    for (uint32_t start : chop.starts) u32(start);
    const char tag[4] {'C', 'H', 'O', 'P'};
    bytes.insert(bytes.end(), tag, tag + 4);
    const auto size = uint32_t(body.size());
    for (int k = 0; k < 4; ++k) bytes.push_back(uint8_t(size >> (8 * k)));
    bytes.insert(bytes.end(), body.begin(), body.end());
}

// A name in `folder` that is not taken: "name.wav", else "name 2.wav", "name 3.wav"...
fs::path free_name(const fs::path& folder, const std::string& name) {
    const fs::path base(name);
    std::error_code e;
    fs::path candidate = folder / base;
    for (unsigned n = 2; fs::exists(candidate, e); ++n)
        candidate = folder / (base.stem().string() + " " + std::to_string(n) + base.extension().string());
    return candidate;
}

// The module folder a state names, where the entry's own path is not one: Schwung keeps sound generators and audio
// effects apart.
std::string module_folder(const std::string& given, const std::string& id, bool effect) {
    std::error_code e;
    const fs::path modules = fs::absolute(given, e); // the project names it from anywhere
    for (const char* kind : effect ? std::array<const char*, 2> {"audio_fx", "sound_generators"} : std::array<const char*, 2> {"sound_generators", "audio_fx"}) {
        const fs::path folder = modules / kind / id;
        if (fs::exists(folder / "module.json", e)) return folder.string();
    }
    return (modules / (effect ? "audio_fx" : "sound_generators") / id).string();
}

void give_to(const fs::path& path, uid_t user, gid_t group) {
    std::error_code e;
    if (lchown(path.c_str(), user, group) != 0) return;
    if (!fs::is_directory(path, e) || fs::is_symlink(path, e)) return;
    for (const auto& entry : fs::recursive_directory_iterator(path, e))
        if (lchown(entry.path().c_str(), user, group) != 0) continue;
}

uintmax_t size_of(const fs::path& folder) {
    uintmax_t total = 0;
    std::error_code e;
    for (const auto& entry : fs::recursive_directory_iterator(folder, e))
        if (entry.is_regular_file(e)) total += entry.file_size(e);
    return total;
}

} // namespace

std::string module_state(const std::string& old_state, bool effect, std::string* module) {
    std::istringstream in(old_state);
    std::string line;
    if (!std::getline(in, line) || line != synth_header) return {};
    std::string values, pages, record, id;
    int preset = -1;
    while (std::getline(in, line)) {
        const auto space = line.find(' ');
        if (space == std::string::npos) continue;
        const std::string word = line.substr(0, space), rest = line.substr(space + 1);
        const auto gap = rest.find(' ');
        if (word == "module") id = rest;
        else if (word == "preset") preset = int(std::strtol(rest.c_str(), nullptr, 10));
        else if (word == "param" && gap != std::string::npos && gap)
            values += (values.empty() ? "" : ",") + json_string(rest.substr(0, gap)) + ":" + json_string(rest.substr(gap + 1));
        else if (word == "page" && gap != std::string::npos && gap) // each page's own JSON text, by its key
            pages += (pages.empty() ? "" : ",") + json_string(rest.substr(0, gap)) + ":" + json_string(rest.substr(gap + 1));
        else if (word == "user_preset") record = rest;
        // track (the one played last) and octave (the bottom-left pad's) were the old synth track's own
    }
    if (module) *module = id;
    std::string out = "{\"values\":{" + values + "}";
    if (!effect && preset >= 0) out += ",\"preset\":" + std::to_string(preset);
    if (!pages.empty()) out += ",\"pages\":" + json_string("{" + pages + "}");
    if (!effect && !record.empty()) out += ",\"record\":" + json_string(record);
    return out + "}";
}

Converted convert_project(const std::vector<uint8_t>& old_bytes, const std::string& chopped, const std::string& modules,
                          const std::function<std::string(const std::string&)>& rebase) {
    Converted out;
    auto project = std::make_unique<melodee::Project>();
    auto patterns = std::make_unique<melodee::PatternBank>();
    auto states = std::make_unique<std::array<std::vector<uint8_t>, melodee::max_plugins>>();
    auto prints = std::make_unique<melodee::PrintTable>();
    if (auto error = melodee::load_project(old_bytes, *project, *patterns, nullptr, states.get(), prints.get()); !error.empty()) {
        out.error = error;
        return out;
    }
    const auto sections = move_sections(old_bytes);

    // Schwung's modules: the old app's text state as the MOVE kind's JSON, the entry at the module's folder.
    for (unsigned e = 0; e < melodee::max_plugins; ++e) {
        auto& ref = project->plugins[e];
        auto& state = (*states)[e];
        if (!ref.used()) continue;
        const std::string path = ref.path;
        const bool effect = path.find("/audio_fx/") != std::string::npos;
        std::string id;
        const std::string json = module_state(std::string(state.begin(), state.end()), effect, &id);
        if (json.empty()) continue; // another host's plug-in: as it is
        state.assign(json.begin(), json.end());
        std::error_code error;
        if (!id.empty() && (path.find('/') == std::string::npos || !fs::exists(fs::path(path) / "module.json", error))) {
            const std::string folder = module_folder(modules, id, effect);
            std::snprintf(ref.path, sizeof ref.path, "%s", folder.c_str());
            if (!fs::exists(fs::path(folder) / "module.json", error))
                out.notes.push_back("the module " + id + " is not installed in Schwung: its track opens silent until it is");
        }
        ++out.modules;
    }

    // Sample paths: the old home's to their copies on the card.
    for (unsigned slot = 0; slot < melodee::sample_slots; ++slot) {
        const auto& ref = project->samples[slot];
        if (!ref.path[0]) continue;
        const std::string now = rebase(ref.path);
        if (now != ref.path) std::snprintf(project->samples.edit(slot).path, sizeof ref.path, "%s", now.c_str());
    }

    // The old track colours, where TCOL gave the track none.
    if (auto found = sections.find("MVPJ"); found != sections.end()) {
        std::istringstream text(found->second);
        std::string line;
        if (std::getline(text, line) && line == project_header)
            while (std::getline(text, line)) {
                std::istringstream fields(line);
                std::string word;
                unsigned track = 0, palette = 0;
                if (!(fields >> word >> track) || word != "track_colour" || !(fields >> palette) || track >= melodee::track_count) continue;
                auto& t = project->tracks[track];
                for (unsigned n = 0; n < old_track_palette.size() && !t.colour; ++n)
                    if (old_track_palette[n] == palette) t.colour = uint8_t(n + 1);
            }
    }
    if (auto found = sections.find("MVMO"); found != sections.end()) {
        std::istringstream text(found->second);
        std::string line;
        unsigned outs = 0;
        if (std::getline(text, line) && line == midi_header)
            while (std::getline(text, line)) outs += line.rfind("out ", 0) == 0;
        if (outs) out.notes.push_back(std::to_string(outs) + " track MIDI OUT channel(s) not carried: set them again in each track's options");
    }

    // The chops, onto copies of their WAVs: the copy in the project, the chop as a section after Melodee's.
    std::vector<uint8_t> chop_sections;
    if (auto found = sections.find("MVCH"); found != sections.end())
        for (const auto& chop : old_chops(found->second)) {
            const std::string path = project->samples[chop.slot].path;
            std::error_code error;
            if (path.empty() || !ends_with(path, ".wav") || !fs::is_regular_file(path, error)) {
                out.notes.push_back("the chop of " + (path.empty() ? std::string("an empty slot") : path) +
                                    " not carried (only a WAV's can be): chop it again");
                continue;
            }
            fs::create_directories(chopped, error);
            const fs::path copy = free_name(chopped, fs::path(path).filename().string());
            if (auto failed = copy_once(path, copy); !failed.empty()) {
                out.notes.push_back(failed);
                continue;
            }
            std::snprintf(project->samples.edit(chop.slot).path, sizeof project->samples[chop.slot].path, "%s", copy.c_str());
            append_chop(chop_sections, chop);
            ++out.chops;
        }
    out.bytes = melodee::save_project(*project, *patterns, states.get(), prints.get());
    out.bytes.insert(out.bytes.end(), chop_sections.begin(), chop_sections.end());
    return out;
}

std::string settings_lines(const std::string& old_settings, const std::function<std::string(const std::string&)>& rebase,
                           std::vector<std::string>* dropped) {
    std::istringstream in(old_settings);
    std::string line;
    if (!std::getline(in, line) || line != settings_header) return {};
    std::map<std::string, std::string> old;
    std::vector<std::string> order, more;
    while (std::getline(in, line)) {
        const auto space = line.find(' ');
        if (space == std::string::npos) { // another area's key=value, as the old app kept it
            if (line.find('=') != std::string::npos) more.push_back(line);
            continue;
        }
        const std::string word = line.substr(0, space);
        if (!old.count(word)) order.push_back(word);
        old[word] = line.substr(space + 1);
    }
    auto number = [&](const std::string& word) { return int(std::strtol(old[word].c_str(), nullptr, 10)); };
    std::ostringstream out;
    // start= and last= first, as the one app writes them (shell/project_store.cpp)
    if (old.count("start") && !old["start"].empty()) out << "start=" << rebase(old["start"]) << '\n';
    if (old.count("last") && !old["last"].empty()) out << "last=" << rebase(old["last"]) << '\n';
    // The metronome: on, or only while recording (the old Workflow's REC ONLY), or off.
    if (old.count("click")) out << "click=" << (number("click") ? (old.count("seq_click_rec") && number("seq_click_rec") ? 2 : 1) : 0) << '\n';
    // The old count-in was on unless turned off; the one app's is off unless turned on.
    out << "count_in=" << (old.count("seq_count_in") ? number("seq_count_in") != 0 : 1) << '\n';
    // Pad fade: the old 150 / 250 / 400 / 600 ms, the one app's 60 / 100 / 150 / 250 ms.
    if (old.count("pad_fade")) out << "pad_fade=" << (number("pad_fade") == 0 ? 2 : 3) << '\n';
    static const char* const silence[] {"-48", "-60", "-72"};
    static const std::map<std::string, std::string> renamed {
        {"click_level", "click_level"}, {"response", "pad_response"}, {"pressure", "pressure"}, {"pad_lights", "pad_lights"},
        {"usage_log", "usage_log"}, {"autosave", "autosave"}, {"seq_rec_quantize", "rec_quantize"}, {"scale_keys", "scale_keys"},
        {"in_source", "input_source"}, {"in_track", "input_track"}, {"in_post", "input_tap"}, {"in_monitor", "monitor"},
        {"in_length", "rec_length"}, {"recall_grab", "recall_grab"}, {"recall_gap", "recall_gap"}, {"recall_trim", "recall_trim"},
        {"take_auto_end", "auto_end"}, {"take_end_after", "auto_end_after"}, {"browser_preview", "preview"},
        // MIDI Config, the same keys (core model/midi_config.h); its port is the Move's one, below
        {"midi_in_channel", "midi_in_channel"}, {"midi_out_channel", "midi_out_channel"},
        {"pad_midi_in", "pad_midi_in"}, {"pad_midi_out", "pad_midi_out"}, {"midi_sync_in", "midi_sync_in"},
        {"midi_sync_out", "midi_sync_out"}, {"midi_thru", "midi_thru"}, {"program_change", "program_change"},
        {"cv_out", "cv_out"}, {"cv_base", "cv_base"}, {"cv_division", "cv_division"}, {"remote_channel", "remote_channel"},
        {"remote_track_cc", "remote_track_cc"}, {"remote_pattern_cc", "remote_pattern_cc"}, {"remote_scene_cc", "remote_scene_cc"}};
    static const std::map<std::string, std::string> gone {
        {"track", "the track selected"}, {"brightness", "the lights' brightness"},
        {"light_show", "the light show"}, {"show_style", "the light show's style"}, {"pads", "the pad layout (Rows or MPC banks)"},
        {"seq_quantize", "Workflow's quantize"}, {"seq_max_bars", "Workflow's longest pattern"}, {"seq_loop", "Loop Mode's loop"},
        {"loop_latency", "the Looper's input delay"}, {"in_line", "the line input's level"}};
    // MIDI Config's port: the Move has one, USB (cable 2: a computer on USB-C and a device on USB-A together), which
    // the one app takes as its USB port (core shell/midi_route.cpp); the old app had none to pick.
    out << "midi_port=1\n";
    for (const auto& word : order) {
        if (word == "start" || word == "last" || word == "click" || word == "seq_click_rec" || word == "seq_count_in" || word == "pad_fade" ||
            word == "full" || word == "usb_full" || word == "midi_port")
            continue;
        if (auto to = renamed.find(word); to != renamed.end()) out << to->second << '=' << old[word] << '\n';
        else if (word == "in_threshold") out << "threshold=" << number(word) - 96 << '\n';
        else if (word == "in_gain") out << "rec_gain=" << number(word) - 12 << '\n';
        else if (word == "take_silence") out << "silence_db=" << silence[std::clamp(number(word), 0, 2)] << '\n';
        // The main volume: the old app's gain in hundredths, the one app's knob place 0-127 on a square taper
        // (sample-base surface/controls.h), as loud as it was.
        else if (word == "volume")
            out << "main_volume=" << std::lround(std::sqrt(std::clamp(number(word), 0, 100) / 100.0) * 127.0) << '\n';
        else if (auto lost = gone.find(word); lost != gone.end()) { if (dropped) dropped->push_back(lost->second); }
        else if (dropped) dropped->push_back(word);
    }
    for (const auto& kept : more) out << kept << '\n';
    return out.str();
}

Report carry_over(const std::string& old_home, const std::string& card, const std::string& modules) {
    Report report;
    std::error_code e;
    const fs::path old(old_home), top = fs::path(card) / "Melodee";
    if (old_home.empty() || card.empty() || !fs::is_directory(old, e)) return report;
    if (!fs::exists(old / "Move.settings", e) && !fs::is_directory(old / "Projects", e)) return report;
    if (fs::exists(top / "settings", e)) return report; // the one app's own, or carried before
    // Never into the old home itself, nor the old home into the card.
    const fs::path a = fs::weakly_canonical(old, e), b = fs::weakly_canonical(card, e);
    const auto inside = [](const fs::path& p, const fs::path& in) {
        auto r = p.lexically_relative(in);
        return !r.empty() && *r.begin() != "..";
    };
    if (inside(b, a) || inside(a, b)) {
        report.notes.push_back("the card " + card + " and the old home " + old_home + " overlap: nothing carried");
        return report;
    }
    fs::create_directories(top / "Projects", e);
    if (e) {
        report.notes.push_back("cannot make " + (top / "Projects").string() + ": " + e.message());
        return report;
    }

    // Samples first, where there is room (three times their size left free), so the projects' paths can point there.
    bool samples_copied = false;
    if (fs::is_directory(old / "Samples", e)) {
        struct statvfs space {};
        const uintmax_t need = size_of(old / "Samples");
        if (statvfs(card.c_str(), &space) == 0 && uintmax_t(space.f_bavail) * space.f_frsize > 3 * need) samples_copied = true;
        else report.notes.push_back("no room to copy the old Samples: the projects play them from " + (old / "Samples").string());
    }
    // A path under the old home, as the card has it.
    std::string prefix = old.lexically_normal().string(); // "/data/UserData/Melodee/", given so, ends in its slash
    if (prefix.empty() || prefix.back() != '/') prefix += '/';
    auto rebase = [&](const std::string& path) {
        if (path.rfind(prefix, 0) != 0) return path;
        const std::string rest = path.substr(prefix.size());
        if (rest.rfind("Samples/", 0) == 0 && !samples_copied) return path;
        return (top / rest).string();
    };

    auto copy_tree = [&](const fs::path& from, const fs::path& to) {
        if (!fs::exists(from, e)) return;
        if (fs::is_regular_file(from, e)) {
            fs::create_directories(to.parent_path(), e);
            if (auto failed = copy_once(from, to); !failed.empty()) report.notes.push_back(failed);
            else ++report.files;
            return;
        }
        for (auto it = fs::recursive_directory_iterator(from, fs::directory_options::skip_permission_denied, e);
             it != fs::recursive_directory_iterator(); it.increment(e)) {
            if (e) break;
            const fs::path rel = it->path().lexically_relative(from), target = to / rel;
            if (it->is_symlink(e)) continue;
            if (it->is_directory(e)) fs::create_directories(target, e);
            else if (it->is_regular_file(e) && !ends_with(it->path().string(), ".writing")) {
                fs::create_directories(target.parent_path(), e);
                if (auto failed = copy_once(it->path(), target); !failed.empty()) report.notes.push_back(failed);
                else ++report.files;
            }
        }
    };
    if (samples_copied) copy_tree(old / "Samples", top / "Samples");

    // A project or kit converted to `to`.
    auto convert = [&](const fs::path& from, const fs::path& to) -> bool {
        if (fs::exists(to, e)) return true;
        const std::string text = read_text(from);
        auto converted = convert_project(std::vector<uint8_t>(text.begin(), text.end()), (top / "Samples" / "Chopped").string(), modules, rebase);
        for (auto& note : converted.notes) report.notes.push_back(from.filename().string() + ": " + note);
        fs::create_directories(to.parent_path(), e);
        if (!converted.error.empty()) { // kept as it was, for a later build to try
            report.notes.push_back(from.string() + " could not be read (" + converted.error + "): copied as it is");
            copy_once(from, to);
            return false;
        }
        if (auto failed = write_whole(to, converted.bytes.data(), converted.bytes.size()); !failed.empty()) {
            report.notes.push_back(failed);
            return false;
        }
        report.modules += converted.modules;
        report.chops += converted.chops;
        return true;
    };
    if (fs::is_directory(old / "Projects", e))
        for (auto it = fs::recursive_directory_iterator(old / "Projects", fs::directory_options::skip_permission_denied, e);
             it != fs::recursive_directory_iterator(); it.increment(e)) {
            if (e) break;
            const fs::path rel = it->path().lexically_relative(old / "Projects"), target = top / "Projects" / rel;
            const std::string name = it->path().filename().string();
            if (it->is_symlink(e)) continue;
            if (it->is_directory(e)) { fs::create_directories(target, e); continue; }
            if (!it->is_regular_file(e) || ends_with(name, ".writing") || ends_with(name, ".migrated") || ends_with(name, ".unreadable")) continue;
            if (ends_with(name, ".chops") || ends_with(name, ".synth")) {
                report.notes.push_back(rel.string() + ": a first build's side file, not carried (open it in the old Melodee once to fold it in)");
                continue;
            }
            if (ends_with(name, ".mldp")) { report.projects += convert(it->path(), target); continue; }
            fs::create_directories(target.parent_path(), e);
            if (auto failed = copy_once(it->path(), target); !failed.empty()) report.notes.push_back(failed);
            else ++report.files;
        }
    // Kits: the one app keeps them in its projects' Kits folder.
    if (fs::is_directory(old / "Kits", e))
        for (const auto& kit : fs::directory_iterator(old / "Kits", e))
            if (kit.is_regular_file(e) && ends_with(kit.path().string(), ".mldp")) report.kits += convert(kit.path(), top / "Projects" / "Kits" / kit.path().filename());
    for (const char* folder : {"Sounds", "Mixdowns", "Stems", "MIDI", "MPC 3", "Ableton", "SysEx", "Progressions", "Usage"})
        copy_tree(old / folder, top / folder);
    // The browser's lists: a path a line, the old home's pointed at their copies.
    for (const char* list : {"Starred.txt", "Recent.txt"}) {
        if (!fs::exists(old / list, e) || fs::exists(top / list, e)) continue;
        std::istringstream in(read_text(old / list));
        std::string line, text;
        while (std::getline(in, line)) text += rebase(line) + '\n';
        if (auto failed = write_whole(top / list, text.data(), text.size()); !failed.empty()) report.notes.push_back(failed);
        else ++report.files;
    }

    // The settings last: they say the carry is done.
    std::vector<std::string> dropped;
    std::string settings = settings_lines(read_text(old / "Move.settings"), rebase, &dropped);
    if (settings.find("last=") == std::string::npos) { // no last project named: the newest carried
        fs::file_time_type newest {};
        fs::path pick;
        for (auto it = fs::recursive_directory_iterator(top / "Projects", e); it != fs::recursive_directory_iterator(); it.increment(e))
            if (!e && it->is_regular_file(e) && ends_with(it->path().string(), ".mldp") && it->path().parent_path() != top / "Projects" / "Kits" &&
                (pick.empty() || it->last_write_time(e) > newest)) {
                newest = it->last_write_time(e);
                pick = it->path();
            }
        if (!pick.empty()) settings = "last=" + pick.string() + "\n" + settings;
    }
    if (!dropped.empty()) {
        std::string list;
        for (const auto& d : dropped) list += (list.empty() ? "" : ", ") + d;
        report.notes.push_back("settings with no place in this Melodee: " + list);
    }
    std::string log = "Carried over from " + old_home + " (melodee-move's own Melodee, before the switch to this one).\n"
                      "Nothing there was changed: it stays as it was until you remove it.\n\n";
    log += std::to_string(report.projects) + " projects, " + std::to_string(report.kits) + " kits, " + std::to_string(report.files) +
           " other files, " + std::to_string(report.modules) + " Schwung module states, " + std::to_string(report.chops) + " chops.\n";
    for (const auto& note : report.notes) log += "- " + note + "\n";
    write_whole(top / "Carried over.txt", log.data(), log.size());
    if (auto failed = write_whole(top / "settings", settings.data(), settings.size()); !failed.empty()) {
        report.notes.push_back(failed);
        return report;
    }
    report.done = true;
    // Run as root (over SSH): the card goes to the owner of the folder it is in, so Melodee can write it again when
    // Schwung starts it as that user.
    if (geteuid() == 0) {
        struct stat owner {};
        if (stat(fs::path(card).parent_path().c_str(), &owner) == 0 && owner.st_uid != 0) give_to(card, owner.st_uid, owner.st_gid);
    }
    return report;
}

} // namespace carry
