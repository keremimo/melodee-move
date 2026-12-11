// SPDX-License-Identifier: AGPL-3.0-only
#include "app/studio.h"
#include "app/exports.h"
#include "app/new_project.h"
#include "app/pad_layout.h"
#include "app/prints.h"
#include "app/sampling.h"
#include "app/screen.h"
#include "app/sequencer.h"
#include "app/seq_edit.h"
#include "app/song_desk.h"
#include "move/memory.h"
#include "melodee/engine/audio_player.h"
#include "app/auto_sampler.h"
#include "app/instruments.h"
#include "app/move_kits.h"
#include "melodee/engine/engine_info.h"
#include "melodee/engine/macros.h"
#include "melodee/engine/render_pool.h"
#include "melodee/model/scales.h"
#include "melodee/shell/follow_tempo.h"
#include "melodee/shell/pad_gap.h"
#include "melodee/shell/project_kits.h"
#include "melodee/shell/mpc_project.h"
#include "melodee/shell/sample_decode.h"
#include "melodee/shell/sample_memory.h"
#include "melodee/shell/stream_holds.h"
#include "app/track_swap.h"
#include <juce_core/juce_core.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>

namespace app {
namespace {

using melodee::Command;
using melodee::EngineKind;
using Type = melodee::Command::Type;
namespace fs = std::filesystem;

constexpr const char* move_user_data = "/data/UserData";
constexpr const char* move_home = "/data/UserData/Melodee";
constexpr const char* move_modules = "/data/UserData/schwung/modules"; // Schwung's own install
constexpr int synth_base_note = 48;                                  // the bottom-left pad at octave 0: C2
constexpr auto autosave_idle = std::chrono::milliseconds(3000); // as Melodee's autosave on the MPC (shell/autosave.h)
constexpr auto autosave_retry = std::chrono::seconds(10);
constexpr auto message_time = std::chrono::milliseconds(1500);
constexpr const char* settings_header = "melodee-move settings 1";

std::string upper(std::string text) {
    for (auto& c : text) c = char(std::toupper(static_cast<unsigned char>(c)));
    return text;
}
template <size_t N> void copy_text(char (&to)[N], const std::string& from) { std::snprintf(to, N, "%s", from.c_str()); }

// A track as a new one of its kind starts: Melodee's own first sound for
// the engine (engine_info.h), and the Move's name and octave.
melodee::Track fresh_track(TrackKind kind, unsigned number) {
    melodee::Track track;
    auto engine = kind == TrackKind::Kit ? EngineKind::Sampler : kind == TrackKind::Synth ? EngineKind::Plugin
                : kind == TrackKind::Keys ? EngineKind::Keygroup : kind == TrackKind::Midi ? EngineKind::Midi
                : kind == TrackKind::Audio ? EngineKind::Audio : EngineKind::None;
    if (engine == EngineKind::None) return track;
    melodee::load_sound(track, engine, 0);
    const char* names[] {"", "KIT", "SYNTH", "KEYS", "MIDI", "AUDIO", "PLUG-IN"};
    copy_text(track.name, std::string(names[unsigned(kind)]) + " " + std::to_string(number + 1));
    // A note track's bottom-left pad C2 (48), as the first scope's synth
    // track; a kit's 16 Pitches as the sample was recorded (Melodee's kit octave).
    track.octave = int8_t(kind == TrackKind::Kit ? melodee::kit_level_octave : 3);
    if (kind == TrackKind::Midi) {
        track.params[melodee::midi_track::Channel] = int16_t(std::clamp<unsigned>(number + 1, 1, 16));
        track.midi_channel = 0;
    }
    return track;
}

// A Schwung module's folder, by its id: the catalog's, or where Schwung
// keeps a synth.
std::string folder_of(const std::string& id, const void* context) {
    const auto& studio = *static_cast<const Studio*>(context);
    for (const auto& info : studio.catalog)
        if (info.id == id) return info.dir;
    return (fs::path(studio.modules_root) / "sound_generators" / id).string();
}

// A project's FILTER, ECHO and SPACE on its Schwung module tracks let go,
// before the engine reads it: the Move's module tracks have no such knobs
// (Kerem, 2026-11-20), so none may sound with no knob to turn it back. A
// plug-in another host plays keeps its own.
void drop_module_macros(melodee::Project& project, const PluginStates& states) {
    for (auto& track : project.tracks) {
        if (track.engine != EngineKind::Plugin) continue;
        SynthFile saved;
        bool ours = track.plugin < melodee::max_plugins && read_synth_state(states[track.plugin], saved);
        if (!ours && track.plugin < melodee::max_plugins && project.plugins[track.plugin].used()) continue;
        for (unsigned slot = 0; slot < melodee::macro_slots; ++slot) track.params[melodee::plugin_track::Macro1 + slot] = 0;
    }
}

// Setup's pad response: a hit's velocity, soft (more of the range from a
// light touch), as it is, hard, or always full. A table read on the audio
// thread: made once, before it starts.
struct Curves {
    std::array<std::array<uint8_t, 128>, 4> by {};
    Curves() {
        for (int v = 0; v < 128; ++v) {
            double x = v / 127.0;
            by[0][size_t(v)] = uint8_t(std::clamp(int(std::lround(127.0 * std::pow(x, 0.6))), 1, 127));
            by[1][size_t(v)] = uint8_t(std::clamp(v, 1, 127));
            by[2][size_t(v)] = uint8_t(std::clamp(int(std::lround(127.0 * std::pow(x, 1.6))), 1, 127));
            by[3][size_t(v)] = 127;
        }
    }
};
const Curves curves;
int velocity_of(uint8_t response, int velocity) { return curves.by[response & 3][size_t(std::clamp(velocity, 0, 127))]; }

} // namespace

const char* kind_name(TrackKind kind) {
    static const char* names[] {"empty", "kit", "synth", "keys", "midi", "audio", "plugin"};
    return names[unsigned(kind) % unsigned(TrackKind::Count)];
}
const char* kind_tag(TrackKind kind) {
    static const char* tags[] {"----", "KIT", "SYN", "KEYS", "MIDI", "AUD", "PLUG"};
    return tags[unsigned(kind) % unsigned(TrackKind::Count)];
}

namespace {

// A long sample's waveform, read from its file a piece at a time: the peak of
// each of the overview's columns.
void overview_from_file(const std::string& path, melodee::Overview& overview) {
    overview.fill(0);
    melodee::WavReader file;
    if (!file.open(path, melodee::stream_most_seconds).empty() || !file.frames()) return;
    constexpr uint32_t piece = 65536;
    std::vector<float> left(piece), right(piece);
    uint64_t total = file.frames(), at = 0;
    while (at < total) {
        uint32_t n = file.read(left.data(), right.data(), piece);
        if (!n) break;
        for (uint32_t k = 0; k < n; ++k) {
            size_t column = size_t((at + k) * overview.size() / total);
            float peak = std::max(std::abs(left[k]), std::abs(right[k]));
            overview[column] = std::max<uint8_t>(overview[column], uint8_t(std::min(255.0f, peak * 255.0f)));
        }
        at += n;
    }
}

} // namespace

std::unique_ptr<Sample> read_sample(const std::string& path, std::string& error, const melodee::SampleCache* cache) {
    using namespace melodee;
    auto sample = std::make_unique<Sample>();
    sample->name = fs::path(path).filename().string();
    sample->path = path;
    sample->data = std::make_unique<SampleData>();
    // A long one, or one memory has no room for, read from storage as it
    // plays (Melodee's SampleLibrary::dispatch, card_copy).
    WavReader wav;
    std::string from = path;
    bool pcm = wav.open(from, stream_most_seconds).empty(), copied = false;
    if (!pcm) {
        AudioReader file;
        if (file.open(path, stream_most_seconds).empty()) {
            const uint64_t bytes = kit_sample_bytes(file.frames(), file.rate());
            const bool lasting = uint64_t(file.frames()) > uint64_t(stream_seconds) * file.rate();
            const bool room = !lasting && memory_for(bytes);
            if (file.decoded() && cache && !cache->folder().empty() && streams_from_card(file.frames(), file.rate(), room)) {
                WavCopy what;
                what.rate = file.rate(); what.frames = file.frames(); what.channels = file.channels();
                what.bits = wav_copy_bits(file.bits(), file.floating());
                what.dither = !file.bits();
                bool made = false;
                std::string copy = cache->wav_copy(path, what, [&](float* left, float* right, uint32_t frames) { return file.read(left, right, frames); }, &made);
                if (made && file.failed()) {
                    std::error_code gone;
                    fs::remove(copy, gone);
                    error = "cannot read it";
                    return nullptr;
                }
                if (!copy.empty()) { from = copy; pcm = copied = wav.open(from, stream_most_seconds).empty(); }
            }
            if (!pcm && !(lasting ? memory_for(bytes) : room)) { error = "memory full"; return nullptr; }
        }
    }
    if (pcm) {
        const bool room = !copied && (uint64_t(wav.frames()) > uint64_t(stream_seconds) * wav.rate() || memory_for(kit_sample_bytes(wav.frames(), wav.rate())));
        auto part = std::make_shared<ZonePart>();
        if ((copied || streams_from_card(wav.frames(), wav.rate(), room)) && read_in_place(from, wav.layout(), *part)) {
            part->frames.store(part->total, std::memory_order_release);
            sample->data->stream = part;
            sample->data->frames = part->total;
            sample->data->rate = wav.rate();
            sample->streamed = true;
            overview_from_file(from, sample->overview);
            return sample; // no hits found in it: Chop cuts it by Regions or Beats
        }
        if (!memory_for(kit_sample_bytes(wav.frames(), wav.rate()))) { error = "memory full"; return nullptr; }
    }
    error = read_audio(path, *sample->data, stream_seconds * 6, nullptr); // WAV, AIFF, FLAC, Ogg, MP3, as Melodee reads them
    if (!error.empty()) return nullptr;
    make_overview(*sample->data, sample->overview);
    auto mono = model_mono(*sample->data);
    sample->hit_count = find_hits_in(mono, sample->hits, sample->beats, &sample->autos);
    sample->root = find_root(mono); // the note it holds: a keygroup of it plays from there
    return sample;
}

std::unique_ptr<Sample> make_sample(const std::string& path, std::unique_ptr<melodee::SampleData> data) {
    auto sample = std::make_unique<Sample>();
    sample->name = fs::path(path).filename().string();
    sample->path = path;
    sample->data = std::move(data);
    melodee::make_overview(*sample->data, sample->overview);
    auto mono = melodee::model_mono(*sample->data);
    sample->hit_count = melodee::find_hits_in(mono, sample->hits, sample->beats, &sample->autos);
    sample->root = melodee::find_root(mono); // the note it holds: a keygroup of it plays from there
    return sample;
}

// ---------------------------------------------------------------- start and end

Studio::Studio(std::string library_folder, std::string home_folder, std::string modules_folder)
    : library(std::move(library_folder)), song(app::new_project()), bank(std::make_unique<melodee::PatternBank>()) {
    seq = std::make_unique<Sequencer>(*this);
    std::error_code error;
    home_path = std::move(home_folder);
    if (home_path.empty()) home_path = fs::is_directory(move_user_data, error) ? move_home : (fs::current_path(error) / "Melodee").string();
    path = (fs::path(home_path) / "Projects" / "Move.mldp").string(); // the first scope's one project, the default
    settings_path = (fs::path(home_path) / "Move.settings").string();
    modules_root = modules_folder.empty() ? move_modules : std::move(modules_folder);
    catalog = scan_modules(modules_root);
    fx_catalog = scan_modules(modules_root, "audio_fx");
    set_instrument_cache((fs::path(home_path) / "Cache" / "Instruments").string());
    pad_went.fill({});
    melodee::dsp::device_rate.store(44100.0f); // the Move's; audio_opened() says if it is not
    sampler_shell = std::make_unique<Sampling>(*this); // before the settings: its words are in Move.settings
    unsigned played = 0;
    read_settings(); // the Move's own: the project to open, the track played last, the metronome, Setup
    {
        std::error_code missing;
        if (!settings.start.empty() && fs::exists(settings.start, missing)) path = settings.start;
        else if (!last_path.empty() && fs::exists(last_path, missing)) path = last_path;
        played = last_track;
    }

    // The project, read before the audio thread starts.
    PluginStates states;
    melodee::PrintTable prints;
    auto failed = read_project_file(path, *song, *bank, states, &move_extras, &prints);
    bool fresh = failed == "missing", migrated = false;
    if (!failed.empty() && !fresh) {
        // Unreadable: kept aside, never written over.
        std::rename(path.c_str(), (path + ".unreadable").c_str());
        std::fprintf(stderr, "melodee-move: %s unreadable (%s), kept as .unreadable\n", path.c_str(), failed.c_str());
        song = app::new_project();
        bank = std::make_unique<melodee::PatternBank>();
        states = {};
        move_extras = {};
        prints = {};
        fresh = true;
        say("PROJECT UNREADABLE");
    }
    if (fresh) {
        // A new project, as the first scope had it: a kit on track 1, a
        // synth (no module yet) on track 2.
        copy_text(song->name, projects::name_of(path));
        song->root = 0;  // C major, In-Key: the Move's own Keys & Scale for a new Set (its manual, 9.1)
        song->scale = 0;
        song->tracks[0] = fresh_track(TrackKind::Kit, 0);
        song->tracks[1] = fresh_track(TrackKind::Synth, 1);
    } else {
        unsigned first_scope = played;
        migrated = migrate(path, *song, states, folder_of, this, first_scope);
        if (migrated) played = first_scope;
    }
    selected = played % melodee::track_count;
    if (!fresh) midi.read_section_of(path); // each track's MIDI OUT
    static Studio* running = nullptr; // the one studio a process runs: its modules' MIDI out goes to its port
    running = this;
    set_external_midi([](const uint8_t* packets, int length) { return running ? running->midi.module_send(packets, length) : 0; });
    drop_module_macros(*song, states);
    setup_modules_from(states, prints);
    setup_fx(states); // Schwung's effects in the chains: loaded by the service thread
    engine = std::make_unique<melodee::EngineHost>();
    engine->set_overload_guard(true); // as Melodee runs on the MPC
    engine->set_parking(true);        // a project rebuilt while the audio thread waits, silent (rebuild())
    cache.set_folder((fs::path(home_path) / "Cache").string());
    engine->streams().start(); // long samples read from storage as they play
    // Render workers (Melodee's, roadmap P2): MELODEE_RENDER_THREADS=N
    // shares each block's tracks and chains among N threads beside the
    // audio thread, at its priority, once a block takes more than 150 us.
    // Off unless asked: the Move's numbers with and without are to be
    // measured on the Move (docs/PARITY.md, mixer & effects).
    // Each worker's stack touched before its first job, as the audio thread's (move/memory.h).
    melodee::set_worker_setup(move::prefault_stack);
    if (const char* workers = std::getenv("MELODEE_RENDER_THREADS"))
        engine->set_render_threads(unsigned(std::clamp(std::atoi(workers), 0, 3)));
    landings = std::make_unique<Landings>(*engine);
    sampler = std::make_unique<AutoSampler>();
    keyed_sent.fill(INT16_MIN);
    engine->load(*song, *bank);
    for (unsigned t = 0; t < melodee::track_count; ++t)
        if (modules[t] && modules[t]->entry != melodee::no_plugin) engine->offer_plugin(modules[t]->entry, &modules[t]->runner);
    pad_response.store(settings.response);
    pad_pressure.store(settings.pressure);
    send_click(true);
    loop_desk = std::make_unique<LoopDesk>(*this);
    loop_desk->set_latency(loop_latency_setting);
    // The Looper follows the project (projects.h's hooks): its playing loops
    // written before another opens, its values kept before every save, and
    // the new one's loops read after.
    closing.push_back([this] { loop_desk->flush(std::chrono::milliseconds(300)); });
    saving.push_back([this] { loop_desk->keep_values(); });
    opened.push_back([this](const std::string&) { loop_desk->reopen(); });
    opened.push_back([this](const std::string&) { sampler_shell->project_opened(); }); // its audio tracks' takes
    opened.push_back([this](const std::string& now) { seq->project_opened(now); });   // Loop Mode's loops, the pages
    opened.push_back([this](const std::string&) { send_repeat_pressure(); });       // Note Repeat's PRESSURE, the file's
    seq->project_opened(path); // the loops Move.settings kept, if they are this project's
    send_repeat_pressure(); // Note Repeat's PRESSURE, as the file has it
    set_module_tempo(song->tempo / 10.0f);
    audio_track.store(int(selected));
    audio_kind.store(int(kind(selected)));
    audio_octave.store(octave(selected));
    refresh_pads();
    engine->watch_taps(kind(selected) == TrackKind::Kit ? int(selected) : -1); // the pads' flare
    publish_pads(); // a note track's pads for the audio thread (app/keys.h)

    // Song, its exports and prints; the song to the engine, as the file has it.
    arranger = std::make_unique<SongDesk>(*this);
    arranger->printer().table() = prints;
    arranger->send_song(false);

    // The screens, one of each, and the track's Play screen shown.
    for (const auto& entry : registered_screens()) {
        auto made = entry.make(*this);
        made->own_id = entry.id;
        screens.push_back(std::move(made));
    }
    home();
    history.reset(live());

    if (migrated) {
        // The first scope's side files folded in: saved whole, then kept aside.
        if (auto saving = write(project_bytes(), settings_text()); saving.empty()) retire_side_files(path);
        else std::fprintf(stderr, "melodee-move: migrating %s: %s\n", path.c_str(), saving.c_str());
    }
}

Studio::~Studio() {
    if (arranger) arranger->stop(); // the print host and the exports' thread, before the engine host goes
    for (auto& module : modules) if (module) module->player.stop();
    for (auto& module : modules_leaving) if (module) module->player.stop();
    set_external_midi(nullptr); // the modules' MIDI out had this studio's port
    std::unique_lock<std::mutex> guard(lock);
    if (!dirty || !settings.autosave) { // AUTOSAVE off: the project left as it was saved; Move.settings still
        if (!settings_dirty) return;
        auto settings_now = settings_text();
        settings_dirty = false;
        guard.unlock();
        write_settings(settings_now);
        return;
    }
    auto bytes = bytes_to_save();
    auto settings = settings_text();
    dirty = false;
    guard.unlock();
    write(std::move(bytes), std::move(settings));
}

// ---------------------------------------------------------------- audio thread

void Studio::forward() {
    melodee::Command command;
    while (commands.pop(command)) {
        // The arps' clock (note_fx.h) starts again where the engine host's does: Play from stopped, Locate playing.
        if (command.type == Type::Play && !engine->playing()) fx_restart = fx_play_sent = true;
        else if (command.type == Type::Locate && engine->playing() && !engine->song_playing()) fx_restart = true;
        engine->send(command); // a full host queue counts it lost (status: dropped)
    }
    // The service thread wants the engine parked (rebuild()): the Park goes
    // behind every command sent before it, from the queue's one producer.
    if (park_asked.load(std::memory_order_acquire) && !park_serial.load(std::memory_order_relaxed)) {
        park_asked.store(false, std::memory_order_relaxed);
        park_serial.store(engine->park(), std::memory_order_release);
    }
}

void Studio::begin_note_fx() {
    note_fx.boards.take();
    const bool playing = engine->playing();
    const bool counting = engine->count_in() != 0;
    bool restart = fx_restart;
    if (playing && !fx_playing) restart = true; // started from elsewhere (MIDI clock or MTC in)
    const bool ended = playing && fx_counting && !counting && !restart; // a count-in ended in the last block
    const auto& board = note_fx.boards.front();
    if (restart) fx_count_end = fx_play_sent ? board.bar : no_count_end; // Play's count-in, if it has one, a bar from here
    fx_restart = false;
    fx_playing = playing || fx_play_sent; // a Play sent now plays from this block on
    fx_play_sent = false;
    fx_counting = counting;
    auto& clock = note_fx.clock;
    clock.begin(engine->blocks_rendered() * move::audio_frames, move::audio_frames, engine->tempo_now(), melodee::dsp::sample_rate(),
                board.swing, playing, restart);
    // The take's first tick: the engine host's arps count from 0 there (engine_host.cpp tick()), so this clock's too,
    // on that tick; a count-in ended before it (the tempo changed), from here.
    if (fx_count_end != no_count_end && !restart) {
        if (!counting && !ended) fx_count_end = no_count_end; // Play without one
        else if (fx_count_end <= clock.next || clock.frame_of(fx_count_end) < clock.end) { clock.count_from(fx_count_end); fx_count_end = no_count_end; }
        else if (ended) { clock.count_from(clock.next); fx_count_end = no_count_end; }
    }
}

void Studio::render(const move::AudioBlock& input, move::AudioBlock& output) {
    forward();
    module_input(input);
    begin_note_fx(); // the module tracks' ARP and CHORD as the engine host renders them, the MIDI tracks' after
    engine->render(output.data(), move::audio_frames, speaker_quiet.load(std::memory_order_relaxed) ? 0.0f : volume.load(std::memory_order_relaxed),
                   input.data()); // Sampling: the speaker quiet while the mic would howl
    // Melodee's transport, for the modules that follow it (sequencer.h): stores only.
    set_module_transport(engine->playing(), engine->ticks() / double(melodee::ticks_per_quarter), audio_beats.load(std::memory_order_relaxed),
                         audio_unit.load(std::memory_order_relaxed));
    midi.after_render(*engine, &note_fx); // what is heard in this block goes out with it
    note_fx.clock.finish();
    loop_desk->meter.process(input, output, loop_desk->measuring.load(std::memory_order_relaxed)); // the Looper's input delay, measured
}

void Studio::audio_opened(const move::AudioFormat& format) {
    engine->set_audio_format(double(format.rate), 0);
    Midi::audio_thread();
    loop_desk->meter.set_rate(format.rate);
}

void Studio::audio_event(const move::SurfaceEvent& event) {
    using Kind = move::Input::Kind;
    forward(); // whatever the screens sent first (a pad's sound set this cycle plays at once)
    const auto& input = event.input;
    if (input.index >= pad_count) return;
    Went& went = pad_went[input.index];
    // The pads as punches or Flex Beat's (mixing.h): the engine's command at
    // once. A note held from before still lets go as a note.
    if ((input.kind == Kind::Pad || input.kind == Kind::PadPressure) && !pads_typing.load(std::memory_order_relaxed)
        && !(went.track >= 0 && !(input.kind == Kind::Pad && input.pressed))
        && !(input.kind == Kind::Pad && input.pressed && pads_quiet.load(std::memory_order_relaxed))
        && mixing::audio_pad(desk.perform, *engine, logical_pad(input.index, pad_layout()), input.kind == Kind::Pad && input.pressed,
                             input.value, input.kind == Kind::PadPressure)) // the punch or Flex pad by its number in the layout
        return;
    if (input.kind == Kind::Pad) {
        // The Looper on top: a loop's row of pads (L1 the top row) acts in
        // the cycle it was read; a clear is held, the MIDI thread's.
        bool looping = loop_desk->pads_shown.load(std::memory_order_relaxed);
        auto layout = pad_layout();
        auto at = LoopDesk::pad_at(logical_pad(uint8_t(input.index), layout), layout);
        if (looping && at.loop >= 0) {
            went = {};
            if (!input.pressed || pads_typing.load(std::memory_order_relaxed) || !loop_desk->pads_free.load(std::memory_order_relaxed)) return;
            using Do = melodee::looper::Do;
            Do what = at.job == LoopDesk::RecordPad ? Do::Primary
                    : at.job == LoopDesk::PlayPad ? (loop_desk->pads_shift.load(std::memory_order_relaxed) ? Do::Now : Do::Toggle)
                    : at.job == LoopDesk::UndoPad ? Do::Undo : Do::Enable;
            if (what != Do::Enable) engine->send({Type::Looper, uint8_t(at.loop), 0, uint16_t(what), 0});
            return;
        }
        if (input.pressed) {
            went = {};
            if (pads_typing.load(std::memory_order_relaxed)) return; // a letter, not a note
            int redirected = pads_track.load(std::memory_order_relaxed); // Sampling: a take of Melodee's own sound, the source plays
            int track = redirected >= 0 ? redirected : audio_track.load(std::memory_order_relaxed);
            auto kind = TrackKind((redirected >= 0 ? pads_kind : audio_kind).load(std::memory_order_relaxed));
            int16_t velocity = int16_t(full_level.load(std::memory_order_relaxed) ? 127
                : std::max(1, velocity_of(pad_response.load(std::memory_order_relaxed), input.value))); // Full Level, else Setup's pad response
            // A note track's pads (app/keys.h): Keys & Scale's notes, a chord, the
            // arp's or Note Repeat's keys, worked out and stamped there, quiet or
            // not. The Looper's right 16 and Sampling's pads on another track
            // play the notes below.
            bool note_track = kind == TrackKind::Synth || kind == TrackKind::Keys || kind == TrackKind::Midi || kind == TrackKind::Plugin;
            if (note_track && redirected < 0 && !(looping && at.track >= 0)) {
                note_pad(input, went, track, velocity, pads_quiet.load(std::memory_order_relaxed));
                return;
            }
            int key = -1;
            int pitch_pad = -1, pitch_semitones = 0; // 16 Pitches: the last pad at a pitch
            if (kind == TrackKind::Kit && redirected >= 0) { // the source kit's pads by their number in the pad layout
                key = int(melodee::sampler_first_note + logical_pad(input.index, pad_layout()));
            } else if (kind == TrackKind::Kit) {
                // The kit's pads: two banks of 16 from the lower in view; with
                // 16 Pitches, the left 16 one bank as the MPC lays it and the
                // right 16 the last pad at its pitches (Melodee's 16 Levels).
                // (The user's pad layout: app/pad_layout.h; 16 Pitches is two MPC banks in either.)
                unsigned bank = unsigned(audio_first.load(std::memory_order_relaxed)); // the first pad in view
                if (audio_slices.load(std::memory_order_relaxed)) { // Chop: the slices on pads 1-32
                    key = int(melodee::sampler_first_note + logical_pad(input.index, pad_layout()));
                } else if (audio_pitches.load(std::memory_order_relaxed)) {
                    unsigned n = logical_pad(input.index, PadLayout::Banks);
                    if (n >= 16) {
                        pitch_semitones = audio_semitones[n - 16].load(std::memory_order_relaxed);
                        pitch_pad = audio_levels_pad.load(std::memory_order_relaxed);
                        key = melodee::pad_note(int(melodee::sampler_first_note) + pitch_pad, pitch_semitones);
                    } else {
                        key = int(melodee::sampler_first_note + (bank + n) % melodee::sampler_pads);
                    }
                } else {
                    key = int(melodee::sampler_first_note + (bank + logical_pad(input.index, pad_layout())) % melodee::sampler_pads);
                }
            } else if (note_track) {
                key = note_for(input.index, (redirected >= 0 ? pads_octave : audio_octave).load(std::memory_order_relaxed));
            }
            if (looping && at.track >= 0) { // the track's 16 on the Looper: a kit's bank of 16, or 16 notes up from C
                pitch_pad = -1;
                key = kind == TrackKind::Kit ? int(melodee::sampler_first_note + unsigned(loop_desk->pads_bank.load(std::memory_order_relaxed)) * 16 + unsigned(at.track))
                    : note_track ? std::clamp(synth_base_note + 12 * audio_octave.load(std::memory_order_relaxed) + at.track, 0, 127) : -1;
            }
            // Stamped for the MIDI thread (Seq Record, a step held + the pad), quiet or not.
            auto& stamp = stamps[input.index];
            stamp.sounded.store(false, std::memory_order_relaxed);
            stamp.track.store(track, std::memory_order_relaxed);
            stamp.key.store(key, std::memory_order_relaxed);
            stamp.keys[0].store(key, std::memory_order_relaxed);
            stamp.count.store(key >= 0 ? 1u : 0u, std::memory_order_relaxed);
            stamp.velocity.store(velocity, std::memory_order_relaxed);
            stamp.position.store(engine->position_of(unsigned(track)), std::memory_order_relaxed);
            stamp.ticks.store(engine->ticks(), std::memory_order_relaxed);
            if (redirected < 0 && pads_quiet.load(std::memory_order_relaxed)) return; // another job (docs/MOVE_CONTROLS.md)
            if (key < 0) return;
            if (pitch_pad >= 0) { // the pad at a pitch: not repeated or arpeggiated
                went = {track, key};
                engine->send({Type::PadNote, uint8_t(track), uint8_t(pitch_semitones + 64), uint16_t(pitch_pad), velocity});
                stamp.sounded.store(true, std::memory_order_release);
                return;
            }
            // Note Repeat or the arp takes the key and plays it on the clock (engine/note_repeat.h).
            int how = audio_repeat.load(std::memory_order_relaxed);
            went = {track, key, how};
            engine->send({how == 1 ? Type::RepeatKey : how >= 2 ? Type::ArpKey : Type::NoteOn, uint8_t(track), 0, uint16_t(key), velocity});
            stamp.sounded.store(true, std::memory_order_release);
        } else if (went.track >= 0 && went.route != PadMap::Route::None) {
            note_pad(input, went, went.track, 0, false); // a note track's keys let go as they went
        } else if (went.track >= 0) {
            if (went.how != 3) // a latched arp keeps the key (Melodee's Context::key())
                engine->send({went.how == 1 ? Type::RepeatKey : went.how == 2 ? Type::ArpKey : Type::NoteOff, uint8_t(went.track), 0,
                              uint16_t(went.key), 0});
            went = {};
        }
    } else if (input.kind == Kind::PadPressure && went.track >= 0 && went.route != PadMap::Route::None) {
        if (pad_pressure.load(std::memory_order_relaxed)) // Setup's PRESSURE
            for (unsigned k = 0; k < went.count; ++k) engine->send({Type::Pressure, uint8_t(went.track), 0, went.keys[k], int16_t(input.value)});
    } else if (input.kind == Kind::PadPressure && went.track >= 0 && went.key < 128 && pad_pressure.load(std::memory_order_relaxed)) {
        // Melodee's sampler takes no pressure; a note track's engine does.
        int redirected = pads_track.load(std::memory_order_relaxed);
        if (TrackKind((redirected >= 0 ? pads_kind : audio_kind).load(std::memory_order_relaxed)) != TrackKind::Kit)
            engine->send({Type::Pressure, uint8_t(went.track), 0, uint16_t(went.key), int16_t(input.value)});
    }
}

// ---------------------------------------------------------------- the model, under `lock`

bool Studio::send(const melodee::Command& command) {
    if (command.type == Type::Pattern && arranger) { // Rec into the song: a launch written as a clip; off (below 0) ends it
        if (command.value < 0) arranger->launched_off(command.track);
        else arranger->launched(command.track, unsigned(command.value));
    }
    if (commands.push(command)) return true;
    say("BUSY, TRY AGAIN");
    return false;
}

void Studio::say(std::string text) {
    message = std::move(text);
    message_until = Clock::now() + message_time;
}

void Studio::changed() {
    dirty = true;
    changed_at = Clock::now();
}

TrackKind Studio::kind(unsigned t) const {
    const auto& track = song->tracks[t % melodee::track_count];
    switch (track.engine) {
    case EngineKind::Sampler: return TrackKind::Kit;
    case EngineKind::Keygroup: return TrackKind::Keys;
    case EngineKind::Midi: return TrackKind::Midi;
    case EngineKind::Audio: return TrackKind::Audio;
    case EngineKind::Plugin: return modules[t % melodee::track_count] ? TrackKind::Synth : TrackKind::Plugin;
    default: return TrackKind::Empty;
    }
}

int Studio::octave(unsigned t) const { return int(song->tracks[t % melodee::track_count].octave) - 3; }

void Studio::set_octave(unsigned t, int value) {
    song->tracks[t % melodee::track_count].octave = int8_t(3 + value);
    if (t == selected) audio_octave.store(value, std::memory_order_relaxed);
    publish_pads();
    changed();
}

int Studio::note_for(unsigned at, int octave_now) const {
    // Rows: right a semitone, up a fourth; Banks: 1-32 up the semitones (pad_layout.h).
    return std::clamp(synth_base_note + 12 * octave_now + pad_steps(uint8_t(at), pad_layout(), 5), 0, 127);
}

void Studio::select(unsigned t, bool keep_screens) {
    t %= melodee::track_count;
    const bool same_kind = kind(t) == kind(selected);
    if (typing) finish_typing(true);
    if (t != selected) {
        selected = t;
        message_until = {}; // the other track's news
        settings_dirty = true; // the track played last is Move.settings', not the project's: no UNSAVED
        settings_at = Clock::now();
    }
    audio_track.store(int(t), std::memory_order_relaxed);
    audio_kind.store(int(kind(t)), std::memory_order_relaxed);
    audio_octave.store(octave(t), std::memory_order_relaxed);
    refresh_pads();
    engine->watch_taps(kind(t) == TrackKind::Kit ? int(t) : -1); // the pads' flare
    publish_pads();
    if (!keep_screens || !same_kind) home(); // another kind: its own Play screen under everything
}

void Studio::apply_track(unsigned t) {
    keyed_sent[t % melodee::track_count] = INT16_MIN; // its keyed root sent again
    auto* pack = new melodee::TrackPack(t, song->tracks[t], bank->at[t]); // freed once the audio thread hands it back
    Command command {Type::TrackLoad, uint8_t(t)};
    command.track_pack = pack;
    if (!send(command)) delete pack;
    if (seq) seq->lanes_again(int(t % melodee::track_count)); // its lanes off, off again
    send_repeat_pressure(int(t % melodee::track_count));
}

ModuleTrack& Studio::make_module_track(unsigned t) {
    modules[t] = std::make_unique<ModuleTrack>();
    modules[t]->runner.use_fx(&note_fx, int(t)); // its track's ARP and CHORD (note_fx.h)
    return *modules[t];
}

void Studio::drop_module_track(unsigned t) {
    auto& module = modules[t];
    if (!module) return;
    if (module->entry != melodee::no_plugin && engine) {
        // Its runner is the audio thread's until it is handed back.
        song->plugins[module->entry] = melodee::PluginRef {};
        engine->offer_plugin(module->entry, nullptr);
        modules_leaving.push_back(std::move(module));
    } else {
        module.reset();
    }
}

bool Studio::new_track(unsigned t, TrackKind made) {
    t %= melodee::track_count;
    if (song->tracks[t].used() || made == TrackKind::Empty || made == TrackKind::Plugin) return false;
    const uint8_t colour = song->tracks[t].colour; // one picked while it was empty stays
    song->tracks[t] = fresh_track(made, t);
    song->tracks[t].colour = colour;
    shifts[t] = 0; // Shift + Plus/Minus is not kept: a new track starts unshifted
    pad_solos[t] = {};
    move_extras.repeat_pressure[t] = 0; // Note Repeat's PRESSURE: the track's, not its place's
    if (made == TrackKind::Synth) make_module_track(t);
    apply_track(t);
    changed();
    return true;
}

void Studio::delete_track(unsigned t) {
    t %= melodee::track_count;
    drop_module_track(t);
    release_chain_fx(song->tracks[t].fx);
    auto mix = song->tracks[t].mix; // its mix strip stays, and its colour, as Melodee's Delete leaves them
    const uint8_t colour = song->tracks[t].colour;
    song->tracks[t] = melodee::Track {};
    song->tracks[t].mix = mix;
    song->tracks[t].colour = colour;
    shifts[t] = 0;
    pad_solos[t] = {};
    move_extras.repeat_pressure[t] = 0; // Note Repeat's PRESSURE goes with it
    mixing::knob_fx_forget(*this, t); // a track made there later starts without Knob FX
    for (auto& pattern : bank->at[t]) pattern = melodee::Pattern {};
    apply_track(t);
    if (t == selected) select(t);
    changed();
}

bool Studio::copy_track(unsigned from, unsigned to) {
    from %= melodee::track_count;
    to %= melodee::track_count;
    if (from == to || !song->tracks[from].used()) return false;
    if (song->tracks[from].engine == EngineKind::Plugin && !modules[from]) return false; // another host's plug-in: its own copy is its host's to make
    drop_module_track(to); // after the refusal: a target refused keeps its module
    shifts[to] = 0;
    pad_solos[to] = {};
    move_extras.repeat_pressure[to] = move_extras.repeat_pressure[from]; // Note Repeat's PRESSURE as the one copied
    auto copy = song->tracks[from];
    copy_text(copy.name, std::string(song->tracks[from].name).substr(0, 20) + "+");
    if (copy.engine == EngineKind::Plugin && modules[from]) {
        // Its own instance of the same module, set as the one copied.
        auto& module = make_module_track(to);
        copy.plugin = melodee::no_plugin;
        module.saved = module_state(from);
        module.job = module.saved.module;
        module.job_restores = true;
    }
    copy.mix = song->tracks[to].mix; // the target keeps its strip, as Melodee's Copy leaves it
    release_chain_fx(song->tracks[to].fx);
    copy_chain_fx(copy.fx); // a Schwung effect: its own instance, as a synth gets
    song->tracks[to] = copy;
    bank->at[to] = bank->at[from];
    apply_track(to);
    if (to == selected) select(to);
    changed();
    return true;
}

ModuleTrack* Studio::module_track(unsigned t) { return modules[t % melodee::track_count].get(); }

void Studio::select_pad(unsigned at) {
    auto& track = current();
    if (at >= melodee::sampler_pads) return;
    // The pad played last is kept with the project, but playing one is no edit: no UNSAVED, no BACK: DISCARDS (the next save takes it).
    if (at != track.last_pad) track.last_pad = uint8_t(at);
    if (track.levels && track.levels_pad != at) { // 16 Pitches play the pad picked
        track.levels_pad = uint8_t(at);
        refresh_pads();
    }
}

int Studio::kit_pad_at(unsigned move_pad) const {
    const auto& track = current();
    unsigned bank = pad_first();
    if (track.levels) { // the left bank the kit, the right one the pitches, MPC style in either layout
        unsigned n = logical_pad(uint8_t(move_pad), PadLayout::Banks);
        return n >= 16 ? -1 : int((bank + n) % melodee::sampler_pads);
    }
    return int((bank + logical_pad(uint8_t(move_pad), pad_layout())) % melodee::sampler_pads);
}

int Studio::move_pad_of(unsigned kit_pad) const {
    for (unsigned at = 0; at < pad_count; ++at)
        if (kit_pad_at(at) == int(kit_pad)) return int(at);
    return -1;
}

void Studio::set_pad_bank(int bank) { set_pad_first(bank * 16 + pad_nudge[selected] % 16); }

unsigned Studio::pad_first() const {
    unsigned first = current().bank * 16u + pad_nudge[selected] % 16u;
    return std::min(first, melodee::sampler_pads - pads_in_view());
}

void Studio::set_pad_first(int first) {
    auto& track = current();
    first = std::clamp(first / 4 * 4, 0, int(melodee::sampler_pads - pads_in_view())); // two banks in view, one with 16 Pitches
    pad_nudge[selected] = uint8_t(first % 16);
    if (track.bank != first / 16) { track.bank = uint8_t(first / 16); changed(); }
    refresh_pads();
}

bool Studio::pitches() const { return kind() == TrackKind::Kit && current().levels; }

void Studio::set_pitches(bool on) {
    if (kind() != TrackKind::Kit) return;
    auto& track = current();
    track.levels = on;
    if (on) {
        track.levels_pad = track.last_pad;
        track.levels_kind = uint8_t(melodee::LevelsKind::Scale); // in key (Kerem, 2026-11-20)
        track.bank = uint8_t(track.last_pad / 16); // the left 16: the last pad's bank
        pad_nudge[selected] = 0;
    } else {
        set_pad_first(int(pad_first()));
    }
    refresh_pads();
    changed();
}

void Studio::set_pitches_octave(int value) {
    auto& track = current();
    track.octave = int8_t(std::clamp(value, melodee::kit_lowest_octave, melodee::kit_highest_octave));
    refresh_pads();
    changed();
}

int Studio::pitch_semitones(unsigned pitch) const {
    return melodee::levels_of(*song, current(), pitch % 16).semitones;
}

void Studio::refresh_pads() {
    const auto& track = current();
    bool kit = kind() == TrackKind::Kit;
    audio_first.store(int(pad_first()), std::memory_order_relaxed);
    audio_levels_pad.store(track.levels_pad % melodee::sampler_pads, std::memory_order_relaxed);
    if (kit && track.levels)
        for (unsigned n = 0; n < 16; ++n) audio_semitones[n].store(std::clamp(pitch_semitones(n), -63, 63), std::memory_order_relaxed);
    audio_pitches.store(kit && track.levels, std::memory_order_relaxed);
}

bool Studio::copy_pad(unsigned t, unsigned from, unsigned to) {
    t %= melodee::track_count;
    auto& track = song->tracks[t];
    if (track.engine != EngineKind::Sampler || from >= melodee::sampler_pads || to >= melodee::sampler_pads || from == to) return false;
    if (!track.pads[from].used()) return false;
    track.pads[to] = track.pads[from];
    track.pad_fx.at[to] = track.pad_fx.at[from];
    track.set_pad_muted(to, track.pad_muted(from));
    melodee::clear_trims(track.zone_trims, to);
    for (const auto trim : track.zone_trims)
        if (trim.used() && trim.pad == from) melodee::set_trim(track.zone_trims, to, trim.zone, trim.slot, trim.tune, trim.level);
    apply_track(t);
    changed();
    return true;
}

bool Studio::delete_pad_notes(unsigned t, unsigned at) {
    t %= melodee::track_count;
    auto& seq = sequencer();
    unsigned n = seq.number(t);
    if (!seq::clear_lane(seq.pattern(t, n), uint8_t(melodee::sampler_first_note + at))) return false;
    seq.sync(t, n); // the played copy, at the track's speed
    return true;
}

Studio::Cleared Studio::clear_pad(unsigned t, unsigned at) {
    t %= melodee::track_count;
    const auto& track = song->tracks[t];
    if (track.engine != EngineKind::Sampler || at >= melodee::sampler_pads) return Cleared::Nothing;
    if (delete_pad_notes(t, at)) return Cleared::Notes;
    return empty_pad(t, at) ? Cleared::Emptied : Cleared::Nothing;
}

bool Studio::empty_pad(unsigned t, unsigned at) {
    t %= melodee::track_count;
    auto& track = song->tracks[t];
    if (track.engine != EngineKind::Sampler || at >= melodee::sampler_pads || !track.pads[at].used()) return false;
    track.pads[at] = melodee::PadSound {};
    track.pad_fx.at[at] = melodee::Chain {{}, melodee::pad_slots};
    track.set_pad_muted(at, false);
    melodee::clear_trims(track.zone_trims, at);
    apply_track(t);
    changed();
    return true;
}

bool Studio::close_pad_gap(unsigned t, unsigned at) {
    t %= melodee::track_count;
    auto& track = song->tracks[t];
    if (track.engine != EngineKind::Sampler || at >= melodee::sampler_pads || track.pads[at].used()) return false;
    if (!melodee::gap_closes(track, at)) return false;
    melodee::close_pad_gap(track, bank->at[t], at);
    melodee::close_pad_gap_names(*song, t, at);
    apply_track(t);
    if (t == selected) refresh_pads();
    changed();
    return true;
}

std::array<bool, melodee::sampler_pads> Studio::sounding() const {
    std::array<bool, melodee::sampler_pads> out {};
    melodee::TrackTaps taps;
    if (!engine->taps(taps) || taps.track != selected) return out;
    for (unsigned n = 0; n < taps.count && n < melodee::TrackTaps::voices; ++n) {
        const auto& voice = taps.voice[n];
        if (voice.pad >= 0 && voice.pad < int(melodee::sampler_pads) && voice.level > 0.05f && !(voice.flags & melodee::tap::Choked)) out[size_t(voice.pad)] = true;
    }
    return out;
}

const Sample* Studio::sample_of(unsigned t, unsigned at) const {
    const auto& track = song->tracks[t % melodee::track_count];
    if (at >= melodee::sampler_pads || !track.pads[at].used() || track.pads[at].sample >= samples.size()) return nullptr;
    const auto& sample = samples[track.pads[at].sample];
    return sample && sample->data ? sample.get() : nullptr; // a file that was missing at load plays nothing
}

void Studio::set_pad(unsigned t, unsigned at, const melodee::PadSound& sound) {
    song->tracks[t].pads[at] = sound;
    sound_pad(t, at, sound);
    changed();
}

void Studio::sound_pad(unsigned t, unsigned at, const melodee::PadSound& sound) {
    Command command {Type::Pad, uint8_t(t), 0, uint16_t(at)};
    command.pad = sound;
    send(command);
}

void Studio::sound_pads(unsigned t) {
    for (unsigned at = 0; at < melodee::sampler_pads; ++at) sound_pad(t, at, song->tracks[t].pads[at]);
}

void Studio::set_kit_param(unsigned t, int param, int value) {
    t %= melodee::track_count;
    if (param < 0 || param >= int(melodee::max_params)) return;
    song->tracks[t].params[size_t(param)] = int16_t(value);
    send({Type::Param, uint8_t(t), 0, uint16_t(param), int16_t(value)});
    if (param == melodee::sampler::Follow && value && song->tracks[t].engine == melodee::EngineKind::Sampler) follow_tempos(t);
    changed();
}

void Studio::follow_tempos(unsigned t) {
    t %= melodee::track_count;
    auto& track = song->tracks[t];
    for (unsigned at = 0; at < melodee::sampler_pads; ++at) {
        const Sample* sample = sample_of(t, at);
        if (!sample) continue;
        auto& pad = track.pads[at];
        const uint32_t frames = sample->data->model_frames(), end = pad.end ? pad.end : frames;
        const uint32_t length = end > pad.start ? end - pad.start : 0;
        if (length < 4410) continue; // a hit, not a loop: it keeps its speed
        pad.own_tempo = melodee::follow_tempo(length, sample->beats.found() ? sample->beats.tempo : 0, song->tempo);
        sound_pad(t, at, pad);
    }
}

void Studio::sync_chops() {
    const melodee::Slices* retired = nullptr;
    while (engine->take_retired_chop(retired)) delete retired;
    unsigned sent = 0;
    const size_t span = std::min<size_t>(song->chops.span(), melodee::sample_slots);
    auto send_chop = [&](unsigned slot, const melodee::Slices* now) {
        Command c {Type::Chop, 0, 0, uint16_t(slot)};
        c.chop = now ? new melodee::Slices(*now) : nullptr;
        if (!send(c)) { delete c.chop; return false; } // the queue full: the rest next pass
        if (now) chops_sent[slot] = *now;
        else chops_sent.erase(slot);
        ++sent;
        return true;
    };
    for (size_t n = 0; n < span && sent < 16; ++n) {
        const auto& chop = song->chops[n];
        const bool used = chop.used() && chop.slices.count;
        auto at = chops_sent.find(unsigned(n));
        if (used && (at == chops_sent.end() || !at->second.same(chop.slices))) { if (!send_chop(unsigned(n), &chop.slices)) return; }
        else if (!used && at != chops_sent.end()) { if (!send_chop(unsigned(n), nullptr)) return; }
    }
    for (auto it = chops_sent.begin(); it != chops_sent.end() && sent < 16;) { // slots past the table's span now
        const unsigned slot = (it++)->first;
        if (slot >= span && !send_chop(slot, nullptr)) return;
    }
}

melodee::SampleChop* Studio::chop_of(unsigned slot) {
    return slot < melodee::sample_slots ? &song->chops.edit(slot) : nullptr;
}

int Studio::add_sample(std::unique_ptr<Sample> sample, std::string& error) {
    // The first slot no file of the project names.
    unsigned slot = 0;
    while (slot < melodee::sample_slots && (song->samples[slot].path[0] || (slot < samples.size() && samples[slot]))) ++slot;
    if (slot >= melodee::sample_slots) { error = "MEMORY FULL"; return -1; }
    if (!engine->offer_sample(slot, sample->data.get())) { error = "BUSY, TRY AGAIN"; return -1; }
    auto& ref = song->samples.edit(slot);
    copy_text(ref.path, sample->path);
    copy_text(ref.name, sample->name);
    ref.frames = sample->data->model_frames();
    ref.streamed = sample->streamed;
    ref.root = sample->root.found() ? int8_t(sample->root.pitch_class) : melodee::root_none;
    if (slot >= samples.size()) samples.resize(slot + 1);
    samples[slot] = std::move(sample);
    changed();
    return int(slot);
}

const melodee::SampleData* Studio::sample_of_slot(unsigned slot) const {
    return slot < samples.size() && samples[slot] ? samples[slot]->data.get() : nullptr;
}

void Studio::pads_play(int t) {
    if (t >= 0) {
        pads_kind.store(int(kind(unsigned(t))), std::memory_order_relaxed);
        pads_octave.store(octave(unsigned(t)), std::memory_order_relaxed);
    }
    pads_track.store(t >= 0 ? t % int(melodee::track_count) : -1, std::memory_order_relaxed);
}

std::string Studio::install(std::unique_ptr<Sample> sample, unsigned t, unsigned at, bool keep, int layer_at) {
    if (song->tracks[t].engine != EngineKind::Sampler) return "NOT A KIT";
    const bool layered = layer_at > 0 && at < melodee::sampler_pads;
    if (sample->instrument && layered) return "NOT ON A LAYER"; // an instrument is the pad's whole sound
    std::string error;
    int slot = add_sample(std::move(sample), error);
    if (slot < 0) return error;
    if (samples[size_t(slot)]->instrument) landings->start(*samples[size_t(slot)]); // its files land, each zone silent till then
    if (layered && song->tracks[t].pads[at].used()) {
        // Onto a layer of the pad (LAYERS): it keeps its tune, level and velocities.
        melodee::PadSound sound = song->tracks[t].pads[at];
        auto& layer = sound.layers[size_t(layer_at - 1) % (melodee::pad_layers - 1)];
        layer.sample = uint16_t(slot);
        layer.start = layer.end = 0;
        set_pad(t, at, sound);
        char text[32];
        std::snprintf(text, sizeof text, "ON %c%02u LAYER %d", 'A' + int(at / 16 % 8), at % 16 + 1, layer_at % 4 + 1);
        say(text);
        return {};
    }
    melodee::PadSound sound;
    if (keep && at < melodee::sampler_pads) { // the pad's values on all of its new sample
        sound = song->tracks[t].pads[at];
        sound.start = sound.end = 0;
        sound.loop_lock = true;
        sound.loop_start = 0;
    }
    sound.sample = uint16_t(slot);
    set_pad(t, at, sound);
    char text[24];
    std::snprintf(text, sizeof text, "ON %c%02u", 'A' + int(at / 16), at % 16 + 1);
    say(text);
    return {};
}

// ---------------------------------------------------------------- transport and tempo

void Studio::play() {
    Command command {Type::Play};
    command.position = seq->take_play_from(); // Continue from the playhead moved by Q (Session's wheel); else the top
    send(command);
}
void Studio::stop() { send({Type::Stop}); }
void Studio::restart() {
    if (!engine->playing()) return;
    Command command {Type::Locate};
    command.position = 0;
    send(command);
}

void Studio::set_tempo(unsigned tenths) {
    song->tempo = uint16_t(std::clamp(tenths, 300u, 3000u));
    send({Type::Tempo, 0, 0, 0, int16_t(song->tempo)});
    set_module_tempo(song->tempo / 10.0f);
    changed();
}

void Studio::set_swing(unsigned percent) {
    song->swing = uint8_t(std::clamp(percent, 50u, 75u));
    send({Type::Swing, 0, 0, 0, int16_t(song->swing)});
    changed();
}

void Studio::set_level(unsigned t, int level) {
    auto& mix = song->tracks[t % melodee::track_count].mix;
    mix.level = uint8_t(std::clamp(level, 0, 127));
    send({Type::Level, uint8_t(t), 0, 0, int16_t(mix.level)});
    changed();
}

void Studio::set_mute(unsigned t, bool on) {
    song->tracks[t % melodee::track_count].mix.mute = on;
    send({Type::Mute, uint8_t(t), 0, 0, int16_t(on)});
    changed();
}

void Studio::set_solo(unsigned t, bool on) {
    song->tracks[t % melodee::track_count].mix.solo = on;
    send({Type::Solo, uint8_t(t), 0, 0, int16_t(on)});
    changed();
}

void Studio::send_click(bool again) {
    bool on = click_on && (!seq || seq->click_wanted());
    if (!again && int(on) == click_sent) return;
    click_sent = int(on);
    send({Type::Click, 0, 0, uint16_t(click_volume), int16_t(on)});
}

void Studio::set_click(bool on, unsigned level) {
    click_on = on;
    click_volume = std::min(level, 100u);
    send_click(true);
    settings_changed(); // Move.settings' click and click_level (AUTOSAVE off too)
}

// ---------------------------------------------------------------- Schwung's modules, under `lock`

void Studio::synth_set(ModuleTrack& track, const std::string& key, const std::string& value) {
    track.player.set(key, value);
    track.set_at[key] = track.player.last_serial();
    if (std::find(track.edited.begin(), track.edited.end(), key) == track.edited.end()) track.edited.push_back(key); // undo compares it
}

std::string Studio::module_get(ModuleTrack& track, const std::string& key) {
    if (!track.module) return {};
    if (!track.player.rendering()) return track.module->get_now(key); // no audio thread: the module is this thread's to ask
    std::string value;
    track.player.get(key, value, std::chrono::milliseconds(20));
    return value;
}

std::optional<std::string> Studio::module_read(ModuleTrack& track, const std::string& key) {
    if (!track.module) return std::string();
    if (!track.player.rendering()) return track.module->get_now(key);
    std::string value;
    if (!track.player.get(key, value, std::chrono::milliseconds(20))) return std::nullopt;
    return value;
}

void Studio::rescan_modules() { catalog = scan_modules(modules_root); }

CanvasPage::Host Studio::canvas_host(unsigned t) {
    CanvasPage::Host host;
    host.get = [this, t](const std::string& key) {
        auto* module = module_track(t);
        if (!module) return std::string();
        auto answer = module_get(*module, key);
        if (ModuleParam* param = module->module && !answer.empty() ? module->module->param(key) : nullptr) param->take(answer); // what a page read, Melodee's too
        return answer;
    };
    host.read = [this, t](const std::string& key) -> std::optional<std::string> {
        auto* module = module_track(t);
        if (!module) return std::string();
        auto answer = module_read(*module, key);
        if (ModuleParam* param = answer && !answer->empty() && module->module ? module->module->param(key) : nullptr) param->take(*answer);
        return answer;
    };
    host.set = [this, t](const std::string& key, const std::string& value) {
        auto* module = module_track(t);
        if (!module) return;
        synth_set(*module, key, value);
        // A whole state with no audio thread to take it (a test, a tool):
        // set here as well, where the reads are made, so the next read is of
        // it (Schwung's My Presets hashes what the module says after a load).
        if (key == "state" && module->module && !module->player.rendering()) module->module->set_now(key, value);
        if (ModuleParam* param = module->module ? module->module->param(key) : nullptr) param->take(value); // the knobs and the save see it too
        // A preset, or a whole state (a user preset loaded, Schwung's My
        // Presets), sets every value: each asked again, to show and save.
        if (module->module && (key == module->module->preset_param || key == "state")) {
            auto& loaded = *module->module;
            if (key == loaded.preset_param) loaded.preset = std::atoi(value.c_str());
            else changed(); // a user preset loaded, heard or put back: the project saved as it ends up
            if (!loaded.preset_name_param.empty()) module->player.ask(loaded.preset_name_param, true);
            for (const auto& param : loaded.params)
                if (param.key != loaded.preset_param) module->player.ask(param.key);
        }
    };
    host.text_entry = [this, t](const std::string& title, const std::string& initial) {
        typing = true;
        typing_done = nullptr; // the page's: Studio::finish_typing() hands it the text
        typing_room = 120;
        typing_strip = 0;
        typed = initial;
        typing_title = title;
        typing_track = int(t);
        typing_canvas = -1; // Studio::start_pages() marks it as its pages'
        pads_typing.store(true);
    };
    host.changed = [this] { changed(); }; // saved three seconds on, with the module (module_state())
    host.open_file = [this](const std::string& file) { // a download: onto the first empty pad of a kit, to play and chop
        for (unsigned kit = 0; kit < melodee::track_count; ++kit) {
            if (song->tracks[kit].engine != EngineKind::Sampler) continue;
            unsigned free_pad = 0;
            while (free_pad < pad_count && song->tracks[kit].pads[free_pad].used()) ++free_pad;
            if (free_pad == pad_count) continue;
            jobs.push_back({file, kit, free_pad});
            char text[24];
            std::snprintf(text, sizeof text, "TO KIT %u %c%02u", kit + 1, 'A' + int(free_pad / 16), free_pad % 16 + 1);
            say(text);
            return;
        }
        say("NO EMPTY KIT PAD");
    };
    return host;
}

// A module's pages by Schwung's own code (schwung_pages.h), started off the
// lock (its imports take their time): what its module.json declares where
// the module does not say (as Schwung's chain host answers), which track and
// place it is (Schwung's slot and component), its drawn pages' state and the
// user preset it is on as the project kept them, and what its trailing pages
// offer: My Presets on a synth's module (its state is read through the
// track's player; an effect's is not readable), Melodee's Auto Sample on an
// instrument's. Null where Melodee finds no Schwung code.
std::unique_ptr<SchwungPages> Studio::start_pages(CanvasPage::Host host, const LoadedModule& module, const std::string& dir,
                                                  const std::vector<std::pair<std::string, std::string>>& kept, const std::string& record,
                                                  PagesTarget target) {
    if (SchwungPages::shared_folder().empty()) return nullptr;
    std::map<std::string, std::string> contract {{"ui_hierarchy", module.declared("ui_hierarchy")}, {"chain_params", module.declared("chain_params")}};
    auto asked = host.read ? host.read : [get = host.get](const std::string& key) { return std::optional<std::string>(get(key)); };
    host.read = [asked, contract](const std::string& key) -> std::optional<std::string> {
        auto answer = asked(key);
        auto declared = contract.find(key);
        if (answer && answer->empty() && declared != contract.end()) return declared->second;
        return answer;
    };
    SchwungPages::Hooks hooks;
    hooks.slot = int(target.track);
    hooks.component = target.fx_entry == melodee::no_plugin ? std::string("synth") : "fx" + std::to_string(fx_position(target) + 1);
    hooks.module_id = module.info().id;
    hooks.module_name = module.info().name;
    hooks.module_abbrev = module.info().abbrev;
    hooks.module_dir = dir;
    hooks.shift = [this] { return shift; };
    hooks.reader = [this] { return screen_reader.load(std::memory_order_relaxed); };
    hooks.presets = target.fx_entry == melodee::no_plugin;
    hooks.instrument = !module.source && target.fx_entry == melodee::no_plugin;
    hooks.preset_record = record;
    hooks.modules = [this, target] { return pages_modules(target); };
    hooks.action = [this, target](const std::string& action) { pages_action(target, action); };
    hooks.changed = [this] { changed(); };
    hooks.pad_block = [this](bool on) { pads_typing.store(on || typing); }; // Schwung's keyboard's pads: letters, not notes
    auto states = juce::DynamicObject::Ptr(new juce::DynamicObject());
    for (const auto& [key, state] : kept) states->setProperty(juce::Identifier(key), juce::String(state)); // each page's own JSON text
    hooks.page_states = kept.empty() ? std::string() : juce::JSON::toString(juce::var(states.get()), true).toStdString();
    std::string failed;
    auto pages = SchwungPages::load(std::move(host), std::move(hooks), failed);
    if (!pages) std::fprintf(stderr, "melodee-move: %s's pages by Schwung's code would not start: %s\n", module.info().id.c_str(), failed.c_str());
    return pages;
}

SchwungPages* Studio::pages_of(PagesTarget target) {
    if (target.fx_entry != melodee::no_plugin) {
        FxModule* fx = fx_module(target.fx_entry);
        return fx ? fx->schwung_pages.get() : nullptr;
    }
    ModuleTrack* track = module_track(target.track);
    return track && track->module ? track->schwung_pages.get() : nullptr;
}

// The modules a Swap from a module's pages may pick, for Schwung's picker:
// the sound generators or the audio effects Melodee finds (read again, as
// Schwung scans at each opening), those it can load (API 2), each with what
// its module.json declares of what Schwung's picker reads.
std::string Studio::pages_modules(PagesTarget target) {
    bool effect = target.fx_entry != melodee::no_plugin;
    if (effect) rescan_fx();
    else rescan_modules();
    auto declared = [](const juce::var& value) { return value.isVoid() || value.isUndefined() ? juce::String() : value.toString(); };
    juce::Array<juce::var> list;
    for (const auto& info : effect ? fx_catalog : catalog) {
        if (info.api != 2) continue;
        auto manifest = juce::JSON::parse(juce::String(info.manifest));
        auto type = manifest["component_type"];
        if (type.isVoid() || type.isUndefined()) type = manifest["capabilities"]["component_type"];
        auto* one = new juce::DynamicObject();
        one->setProperty("id", juce::String(info.id));
        one->setProperty("name", juce::String(info.name));
        one->setProperty("abbrev", declared(manifest["abbrev"]));
        one->setProperty("component_type", declared(type));
        one->setProperty("subcategory", declared(manifest["subcategory"]));
        list.add(juce::var(one));
    }
    return juce::JSON::toString(juce::var(list), true).toStdString();
}

// What a module's trailing pages ask of Melodee. Auto Sample: its sheet over
// the pages, which start over on "Module", its menu open, when they are
// shown again (as Schwung comes back from its own Module screens). Remove
// and Swap: done by the pages screen once Schwung's code has returned
// (screens/module_pages.cpp).
void Studio::pages_action(PagesTarget target, const std::string& action) {
    if (action == "auto_sample") {
        if (target.track != selected) return;
        push("auto-sample");
        if (SchwungPages* pages = pages_of(target)) pages->enter("Module", true);
        return;
    }
    if (action == "remove") { remove_from_pages = target; return; }
    if (action.rfind("swap ", 0) == 0 && action.size() > 5) swap_from_pages = PagesSwap {target, action.substr(5)};
}

// Loaded as Melodee's own lists load them: a synth's on the service thread
// (load_module_now: one undo brings the old one back), an effect in the
// same slot of its chain, a new plug-in entry (load_fx).
Studio::PagesTarget Studio::swap_module(PagesTarget target, const std::string& id) {
    if (target.fx_entry == melodee::no_plugin) {
        if (ModuleTrack* track = module_track(target.track)) {
            track->job = id;
            track->job_restores = false;
        }
        return target;
    }
    unsigned chain = target.track, at = fx_position(target);
    if (chain >= melodee::chain_count || at >= mixing::slots(*this, chain)) return target;
    const auto& was = mixing::slot(*this, chain, at);
    if (was.kind != uint8_t(melodee::EffectKind::Plugin) || uint8_t(was.params[0]) != target.fx_entry) return target; // moved or gone meanwhile
    rescan_fx();
    if (!load_fx(chain, at, id)) return target;
    return {chain, uint8_t(mixing::slot(*this, chain, at).params[0])};
}

void Studio::remove_module(PagesTarget target) {
    if (target.fx_entry != melodee::no_plugin) { // where it is now (it may have moved since its pages started)
        for (unsigned chain = 0; chain < melodee::chain_count; ++chain)
            for (unsigned at = 0; at < mixing::slots(*this, chain); ++at) {
                const auto& slot = mixing::slot(*this, chain, at);
                if (slot.kind != uint8_t(melodee::EffectKind::Plugin) || uint8_t(slot.params[0]) != target.fx_entry) continue;
                mixing::set_effect(*this, chain, at, melodee::EffectKind::None);
                say("REMOVED");
                return;
            }
        return;
    }
    ModuleTrack* track = module_track(target.track);
    if (!track || !track->module) return;
    if (!track->player.set_module(nullptr)) { say("BUSY, TRY AGAIN"); return; }
    std::string name = upper(track->module->info().name);
    track->leaving.push_back(std::move(track->module));
    track->schwung_pages.reset();
    track->saved = {};
    say(("REMOVED " + name).substr(0, 17));
    changed();
    name_step("REMOVE " + name, int(target.track));
    close_step();
}

void Studio::ask_text(std::string title, std::string initial, std::function<void(const std::string&)> done) {
    ask_name(std::move(title), std::move(initial), 120, std::move(done)); // the typing room as before
}

void Studio::ask_name(std::string title, std::string initial, size_t room, std::function<void(const std::string&)> done) {
    typing = true;
    typed = std::move(initial);
    typing_title = std::move(title);
    typing_track = typing_canvas = -1;
    typing_room = room;
    typing_strip = 0;
    typing_done = std::move(done);
    pads_typing.store(true);
}

std::string Studio::samples_folder() const { return (fs::path(home_path) / "Samples").string(); }

void Studio::ask(Question question) {
    asked = std::move(question);
    push("question");
}

ui::TrackColour Studio::colour_of(unsigned t) const {
    t %= melodee::track_count;
    return ui::track_colours[melodee::track_colour_slot(song->tracks[t], t)]; // picked (Track::colour) or its place's
}

bool Studio::move_track(unsigned from, unsigned to) {
    from %= melodee::track_count;
    to %= melodee::track_count;
    if (from == to || !song->tracks[from].used()) return false;
    // Whole, mix strip and colour too, and what names either track by its number follows it (track_swap.h).
    const auto moved = move_swap::swap_tracks(*song, *bank, from, to);
    std::swap(modules[from], modules[to]);             // each module keeps its entry: the track names it
    for (unsigned t : {from, to})                      // and plays that track's ARP and CHORD
        if (modules[t]) modules[t]->runner.set_track(int(t));
    std::swap(shifts[from], shifts[to]);
    std::swap(pad_solos[from], pad_solos[to]);
    std::swap(move_extras.repeat_pressure[from], move_extras.repeat_pressure[to]); // Note Repeat's PRESSURE, the track's
    std::swap(midi.track_out[from], midi.track_out[to]); // its MIDI OUT channel
    seq->tracks_moved(from, to);                       // Loop Mode's loops and the lanes off follow their tracks
    step_moves.push_back({uint8_t(from), uint8_t(to)}); // the step keeps the move: an undo moves all this back (apply_step())
    apply_track(from);
    apply_track(to);
    if (moved.beyond_tracks()) rebuild_wanted = true;  // the song, the Looper, the mix: the engine rebuilt, parked
    if (selected == from || selected == to) select(selected == from ? to : from);
    changed();
    return true;
}

void Studio::finish_typing(bool cancelled) {
    typing = false;
    pads_typing.store(false);
    if (auto done = std::move(typing_done); done) { // the name sheet's, or Melodee's own (Save Sample's name)
        typing_done = nullptr;
        typing_track = typing_canvas = -1;
        if (!cancelled) done(typed);
        return;
    }
    typing_canvas = typing_track = -1;
}

// ---------------------------------------------------------------- undo (history.h)

Live Studio::live() {
    move_extras.track_out = midi.track_out; // the tracks' MIDI OUT, Midi's: compared and restored with the rest
    for (unsigned t = 0; t < melodee::track_count; ++t) // the modules bypassed, their players': the same
        move_extras.bypass[t] = modules[t] && modules[t]->player.bypassed.load() ? 1 : 0;
    Live now {*song, *bank, move_extras};
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        const auto* module = modules[t].get();
        if (!module) continue;
        auto& state = now.modules[t];
        state.present = true;
        bool pending = module->loading || !module->job.empty();
        if (pending && module->job_restores) { // loading as it was saved, copied or undone: that is its state
            state.file = module->saved;
        } else if (pending) {
            state.settled = false; // a module picked: its own step closes once it is in (load_module_now())
        } else if (module->module) {
            state.file.module = module->module->info().id;
            state.file.preset = module->module->preset_param.empty() ? -1 : module->module->preset;
            for (const auto& param : module->module->params)
                if (param.key != module->module->preset_param && !param.trigger()) state.file.values.emplace_back(param.key, param.text());
        } else {
            state.file = module->saved; // missing: named as saved
        }
        state.file.track = t;
        state.file.octave = 0;
        now.edited[t] = module->edited;
    }
    return now;
}

void Studio::name_step(std::string what, int track) {
    if (holding_step) return; // the step held keeps its own name (a knob reset under it is part of it)
    step_name = std::move(what);
    step_track = track;
}

// A pad played (or a mute) while a step is held is part of it: the held step
// is still one (not_a_step() would have taken it in without one).
void Studio::not_a_step() {
    if (!holding_step) step_kept = false;
}

bool Studio::hold_step(std::string what, int track) {
    if (holding_step) return false; // one at a time: the one held keeps its name, and its screen lets it go
    close_step(); // what came before is a step of its own
    name_step(std::move(what), track);
    holding_step = true;
    return true;
}

void Studio::release_step() {
    holding_step = false;
    close_step();
}

void Studio::land_step(std::function<void()> work) {
    if (!work) return;
    if (holding_step && sequencer().take_held()) { // a Seq Record take: it splits round what lands, as round an Undo
        release_step(); // the take so far, a step of its own
        work();
        close_step();
        sequencer().hold_take(); // the rest of the take, the next
        return;
    }
    if (holding_step) { steps_waiting.push_back(std::move(work)); return; } // after it (service())
    close_step(); // what came before is a step of its own
    work();
    close_step();
}

bool Studio::close_step(const std::string& fallback, bool keep) {
    if (holding_step) return false;
    std::string what = !step_name.empty() ? step_name : !fallback.empty() ? fallback : "EDIT";
    auto began = Clock::now();
    bool kept = history.close(live(), what, step_track, began, keep && step_kept, step_moves);
    step_moves.clear();
    // What a close costs the MIDI thread (the project compared with the baseline): the status line's step_us.
    step_us = unsigned(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count());
    step_us_peak = std::max(step_us_peak, step_us);
    for (auto& module : modules)
        if (module) module->edited.clear();
    step_name.clear();
    step_track = -1;
    step_kept = true;
    return kept;
}

bool Studio::undo() {
    sequencer().split_take(); // a take recording: what it has so far is the step undone
    close_step();
    auto now = live();
    const bool looper_on = song->looper.on;
    const Step* step = history.undo(now);
    if (!step) return false;
    last_step = step->what;
    apply_step(*step, false, looper_on);
    return true;
}

bool Studio::redo() {
    close_step();
    auto now = live();
    const bool looper_on = song->looper.on;
    const Step* step = history.redo(now);
    if (!step) return false;
    last_step = step->what;
    apply_step(*step, true, looper_on);
    return true;
}

void Studio::apply_step(const Step& step, bool forward, bool looper_on) {
    midi.track_out = move_extras.track_out; // the tracks' MIDI OUT as undone or redone (live())
    // The Looper on or off is no step (LoopDesk::set_on()), but a step's bytes
    // beside it (its quantize, its Then) hold it as it was then: it stays as it
    // is, the baseline too, so neither an undo nor a redo turns it on or off.
    song->looper.on = looper_on;
    history.absorb(*song, &song->looper.on, sizeof song->looper.on);
    // Tracks moved (move_track()): what goes with a track beside the project's
    // bytes, which the history put back (its module, Shift + Plus/Minus, the
    // pads soloed, Loop Mode's loops and lanes off), moved back too, the last
    // move first (or again, in order); the selection follows its track.
    unsigned follow = selected;
    auto move_back = [&](const std::array<uint8_t, 2>& move) {
        const unsigned a = move[0] % melodee::track_count, b = move[1] % melodee::track_count;
        std::swap(modules[a], modules[b]);
        std::swap(shifts[a], shifts[b]);
        std::swap(pad_solos[a], pad_solos[b]);
        seq->tracks_moved(a, b);
        if (follow == a || follow == b) follow = follow == a ? b : a;
    };
    if (forward) for (const auto& move : step.moves) move_back(move);
    else for (auto move = step.moves.rbegin(); move != step.moves.rend(); ++move) move_back(*move);
    if (follow != selected) { // as select() leaves it, the screens kept (its kind is the one shown: below)
        if (typing) finish_typing(true);
        selected = follow;
        message_until = {};
        settings_dirty = true;
        settings_at = Clock::now();
        audio_track.store(int(follow), std::memory_order_relaxed);
        engine->watch_taps(kind(follow) == TrackKind::Kit ? int(follow) : -1);
    }
    auto module_of = [&](unsigned t) -> const Step::Module* {
        for (const auto& change : step.modules)
            if (change.track == t) return &change;
        return nullptr;
    };
    // Each track as it was: its Schwung module track made or let go as its
    // engine now says, then the engine's track made whole again.
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        if (!step.tracks.test(t)) continue;
        const auto& track = song->tracks[t];
        const auto* change = module_of(t);
        const ModuleState* state = change && change->whole ? (forward ? &change->after : &change->before) : nullptr;
        bool synth = track.engine == EngineKind::Plugin && (track.plugin == melodee::no_plugin || !song->plugins[track.plugin].used() || modules[t] || (state && state->present));
        if (!synth && modules[t]) drop_module_track(t);
        if (synth && !modules[t]) make_module_track(t);
        if (auto* module = modules[t].get(); module && module->entry == melodee::no_plugin && track.plugin != melodee::no_plugin) {
            module->entry = track.plugin; // its entry as the project names it again
            engine->offer_plugin(module->entry, &module->runner);
        }
        if (auto* module = modules[t].get(); module && state && state->present) {
            const auto& file = state->file;
            if (file.module.empty()) {
                if (module->module) { drop_module_track(t); make_module_track(t); } // back to waiting for one
            } else if (!module->module || module->module->info().id != file.module) {
                module->saved = file; // that module again, as it was (the service thread loads it)
                module->job = file.module;
                module->job_restores = true;
            } else {
                auto& loaded = *module->module;
                if (file.preset >= 0 && !loaded.preset_param.empty() && file.preset != loaded.preset) {
                    loaded.preset = file.preset;
                    if (auto* param = loaded.param(loaded.preset_param)) param->value = file.preset;
                    synth_set(*module, loaded.preset_param, std::to_string(file.preset));
                    if (!loaded.preset_name_param.empty()) module->player.ask(loaded.preset_name_param, true); // its name, for the screen
                }
                for (const auto& [key, value] : file.values)
                    if (ModuleParam* param = loaded.param(key); param && param->text() != value) {
                        synth_set(*module, key, value);
                        param->take(value);
                    }
            }
        } else if (auto* module = modules[t].get(); module && change && !change->whole && module->module) {
            for (const auto& key : change->keys)
                if (ModuleParam* param = module->module->param(key.key)) {
                    const auto& value = forward ? key.after : key.before;
                    synth_set(*module, key.key, value);
                    param->take(value);
                }
        }
        apply_track(t);
    }
    // The rest of the project: the tempo and swing by their commands; anything
    // else (a bus, the master, the song) by rebuilding the engine, parked.
    if (step.globals) {
        send({Type::Tempo, 0, 0, 0, int16_t(song->tempo)});
        send({Type::Swing, 0, 0, 0, int16_t(song->swing)});
        set_module_tempo(song->tempo / 10.0f);
        if (!step.tempo_only) rebuild_wanted = true;
        if (step.looper) loops().send_values(); // live, the loops kept and the transport going (a rebuild restarts it); not On
    }
    // The selected track as the pads play it, and its Play screen if its kind changed.
    auto was = TrackKind(audio_kind.load(std::memory_order_relaxed));
    audio_kind.store(int(kind(selected)), std::memory_order_relaxed);
    audio_octave.store(octave(selected), std::memory_order_relaxed);
    if (kind(selected) != was) home();
    refresh_pads(); // the pads as the audio thread plays them: 16 Pitches, the bank, the levels pad, as undone or redone
    // The audio tracks' takes as the patterns now have them (a take loaded or recorded over, undone or redone).
    sampling().restore_audio();
    bypass_modules(); // the modules bypassed as undone or redone, their tracks made again above
    send_repeat_pressure();
    for (auto* screen : stack)
        if (screen) screen->undone(); // a screen's copy of what it edits (Chop's slices) read again
    restore_fx(); // a Schwung effect removed and undone: back as it was; one loaded and undone: let go
    // What the modules' remaking changed (an entry let go) is no step.
    history.close(live(), {}, -1, Clock::now(), false);
    for (auto& module : modules)
        if (module) module->edited.clear();
    changed();
}

// ---------------------------------------------------------------- the screens

Screen* Studio::top() const { return stack.empty() ? nullptr : stack.back(); }

Screen* Studio::screen(const std::string& id) const {
    for (const auto& made : screens)
        if (made->id() == id) return made.get();
    return nullptr;
}

void Studio::home() {
    while (!stack.empty()) { auto* left = stack.back(); stack.pop_back(); left->leave(); }
    if (auto* play = screen(home_screen(kind()))) { stack.push_back(play); play->enter(); }
}

// Where the hands stay a while: the Move's Session and Loop Mode, Melodee's
// Song, Looper and Mixer. A menu opened over one (Shift + Step 5's tempo,
// Setup, the Mixer's Knob FX, Pad FX and Flex Beat) leaves it under, so its
// Back comes out a level, back to it, as Back from the Move's tempo is
// Session again (docs/UI.md, "Back"); a mode opened takes the place of the
// one there.
static bool is_mode(const Screen& screen) {
    const auto& id = screen.id();
    return id == "session" || id == "song" || id == "loop" || id == "looper" || id == "mixer";
}

void Studio::open(const std::string& id) {
    auto* to = screen(id);
    if (!to) return;
    bool menu = !is_mode(*to);
    while (stack.size() > 1 && !(menu && is_mode(*stack.back()))) { auto* left = stack.back(); stack.pop_back(); left->leave(); }
    stack.push_back(to);
    to->enter();
}

std::string Studio::mode() const { return stack.size() > 1 && is_mode(*stack[1]) ? stack[1]->id() : std::string(); }

void Studio::push(const std::string& id) {
    auto* to = screen(id);
    if (!to) return;
    stack.push_back(to);
    to->enter();
}

void Studio::close() {
    if (stack.size() <= 1) return;
    auto* left = stack.back();
    stack.pop_back();
    left->leave();
}

void Studio::drop(const std::string& id) {
    for (size_t at = stack.size(); at-- > 1;) // never the Play screen at the bottom
        if (stack[at]->id() == id) {
            auto* left = stack[at];
            stack.erase(stack.begin() + std::ptrdiff_t(at));
            left->leave();
            return;
        }
}

// ---------------------------------------------------------------- service thread

std::string Studio::settings_text() const {
    std::ostringstream out;
    out << settings_header << '\n' << "track " << selected << '\n' << "click " << int(click_on) << '\n' << "click_level " << click_volume << '\n'
        << "volume " << std::lround(volume.load() * 100.0f) << '\n' << "response " << unsigned(settings.response) << '\n' << "pressure " << int(settings.pressure) << '\n'
        << "pad_lights " << unsigned(settings.pad_lights) << '\n' << "pad_fade " << unsigned(settings.pad_fade) << '\n'
        << "brightness " << unsigned(settings.brightness) << '\n' << "light_show " << int(settings.light_show) << '\n'
        << "show_style " << unsigned(settings.show_style) << '\n'
        << "usage_log " << int(settings.usage_log) << '\n' << "autosave " << int(settings.autosave) << '\n' << "last " << path << '\n';
    if (!settings.start.empty()) out << "start " << settings.start << '\n';
    // The other areas' own: the pad layout, the sequencer's, MIDI Config, the Looper's input delay.
    out << "pads " << int(pad_layout() == PadLayout::Banks) << '\n';
    out << seq->settings_text();
    midi.write_settings(out);
    out << "loop_latency " << (loop_desk ? loop_desk->latency() : loop_latency_setting) << '\n';
    out << sampler_shell->settings_text(); // Sampling's: Input Config, its settings, the starred and recent
    // The lines of other areas, as they were, unless one was written above.
    std::string text = out.str();
    for (const auto& [word, line] : settings_more)
        if (text.find('\n' + word + ' ') == std::string::npos && text.find('\n' + word + '=') == std::string::npos) text += line + '\n';
    return text;
}

void Studio::read_settings() {
    set_pad_layout(PadLayout::Rows); // unless the file says Banks
    std::ifstream in(settings_path);
    std::string line;
    if (!std::getline(in, line) || line != settings_header) return;
    while (std::getline(in, line)) {
        if (seq->setting_line(line)) continue; // the sequencer's (Workflow, Loop Mode's loops)
        auto space = line.find(' ');
        if (space == std::string::npos) { // another area's (key=value): kept as it is
            if (auto equals = line.find('='); equals != std::string::npos) settings_more[line.substr(0, equals)] = line;
            continue;
        }
        std::string word = line.substr(0, space), rest = line.substr(space + 1);
        unsigned value = unsigned(std::strtoul(rest.c_str(), nullptr, 10));
        if (word == "track") last_track = value % melodee::track_count;
        else if (word == "click") click_on = value != 0;
        else if (word == "click_level") click_volume = std::min(value, 100u);
        else if (word == "volume") volume = float(std::min(value, 100u)) / 100.0f;
        else if (word == "response") settings.response = uint8_t(std::min(value, 3u));
        else if (word == "pressure") settings.pressure = value != 0;
        else if (word == "pad_lights") settings.pad_lights = uint8_t(std::min(value, 2u));
        else if (word == "pad_fade") settings.pad_fade = uint8_t(std::min(value, 3u));
        else if (word == "brightness") settings.brightness = uint8_t(std::min(value, 3u));
        else if (word == "light_show") settings.light_show = value != 0;
        else if (word == "show_style") settings.show_style = uint8_t(std::min(value, 4u));
        else if (word == "full") continue; // FEATURES, Basic or Full, is gone: the Move is always Full
        else if (word == "usage_log") settings.usage_log = value != 0;
        else if (word == "autosave") settings.autosave = value != 0;
        else if (word == "usb_full") continue; // USB VOLUME went with USB audio (2026-11-21)
        else if (word == "last") last_path = rest;
        else if (word == "start") settings.start = rest;
        else if (word == "pads") set_pad_layout(value ? PadLayout::Banks : PadLayout::Rows);
        else if (word == "loop_latency") loop_latency_setting = int(std::min(value, 48000u));
        else if (midi.read_setting(word, int(value))) continue; // MIDI Config's keys
        else if (sampler_shell->setting(word, value)) continue; // Sampling's
        else settings_more[word] = line; // another area's: kept as it is
    }
}

void Studio::volume_changed() {
    settings_dirty = true;
    settings_at = Clock::now();
}

void Studio::settings_changed() {
    pad_response.store(settings.response, std::memory_order_relaxed);
    pad_pressure.store(settings.pressure, std::memory_order_relaxed);
    settings_dirty = true; // Move.settings' alone: the project stays as saved (AUTOSAVE off too)
    settings_at = Clock::now();
}

SynthFile Studio::module_state(unsigned t) const {
    SynthFile file;
    const auto* track = modules[t % melodee::track_count].get();
    file.track = t;
    file.octave = octave(t);
    if (!track) return file;
    if (!track->module) { // a module that would not load this time stays named, for when it is back
        file.module = track->saved.module;
        file.preset = track->saved.preset;
        file.values = track->saved.values;
        file.pages = track->saved.pages;
        file.user_preset = track->saved.user_preset;
        return file;
    }
    const auto& module = *track->module;
    auto is_page = [&](const std::string& key) {
        return std::any_of(module.canvases.begin(), module.canvases.end(), [&](const ModuleCanvas& canvas) { return canvas.key == key; });
    };
    file.module = module.info().id;
    file.preset = module.preset_param.empty() ? -1 : module.preset;
    for (const auto& param : module.params) // not a page's own key: it is a page, not a value
        if (param.key != module.preset_param && !param.trigger() && !is_page(param.key)) file.values.emplace_back(param.key, param.text());
    if (track->schwung_pages) { // its drawn pages' state as Schwung's code keeps it, a page each
        auto states = juce::JSON::parse(juce::String(track->schwung_pages->page_states()));
        if (auto* object = states.getDynamicObject())
            for (const auto& property : object->getProperties())
                if (auto text = property.value.toString().toStdString(); text != "{}" && !text.empty())
                    file.pages.emplace_back(property.name.toString().toStdString(), text);
        file.user_preset = track->schwung_pages->preset_record(); // the user preset it is on (Schwung's My Presets)
    }
    return file;
}

std::vector<uint8_t> Studio::bytes_to_save() {
    for (const auto& hook : saving) if (hook) hook(); // what other areas keep in the project first (the Looper's values)
    return project_bytes();
}

PluginStates Studio::plugin_states() const {
    // Each Schwung track's module, as its PLUG entry's state.
    PluginStates states;
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        const auto* module = modules[t].get();
        if (!module || module->entry == melodee::no_plugin) continue;
        states[module->entry] = synth_state(module_state(t));
    }
    fx_states(states); // and each Schwung effect's in the chains
    return states;
}

std::vector<uint8_t> Studio::project_bytes() const {
    const auto* prints = arranger ? &arranger->printer().table() : nullptr;
    auto bytes = project_file_bytes(*song, *bank, plugin_states(), &move_extras, prints);
    midi.append_section(bytes); // each track's MIDI OUT
    return bytes;
}

std::string Studio::write(std::vector<uint8_t> bytes, std::string settings) {
    std::error_code error;
    auto projects = fs::path(path).parent_path();
    fs::create_directories(projects, error);
    give_to_owner_of(home_path, move_user_data);
    give_to_owner_of(projects.string(), move_user_data);
    auto failed = write_whole(path, bytes.data(), bytes.size());
    if (failed.empty()) failed = write_whole(settings_path, settings.data(), settings.size());
    if (failed.empty())
        for (const auto& file : {path, settings_path}) give_to_owner_of(file, move_user_data);
    return failed;
}

std::string Studio::write_settings(const std::string& text) {
    std::error_code error;
    fs::create_directories(home_path, error);
    give_to_owner_of(home_path, move_user_data);
    auto failed = write_whole(settings_path, text.data(), text.size());
    if (failed.empty()) give_to_owner_of(settings_path, move_user_data);
    return failed;
}

std::string Studio::save_now() {
    std::unique_lock<std::mutex> guard(lock);
    auto bytes = bytes_to_save();
    auto settings = settings_text();
    dirty = false;
    settings_dirty = false;
    guard.unlock();
    auto error = write(std::move(bytes), std::move(settings));
    guard.lock();
    if (error.empty()) ++saves;
    else dirty = true;
    return error;
}

unsigned Studio::read_missing_samples() {
    std::vector<std::pair<unsigned, std::string>> wanted;
    {
        std::lock_guard<std::mutex> guard(lock);
        for (size_t slot = 0; slot < melodee::sample_slots; ++slot)
            if (song->samples[slot].path[0] && (slot >= samples.size() || !samples[slot])) wanted.emplace_back(unsigned(slot), song->samples[slot].path);
        opening_samples = unsigned(wanted.size());
        opening_samples_done = 0;
    }
    // Every sample read again, outside the lock; a file that has gone keeps
    // its place (and its pads), silent, so saving again keeps it too.
    unsigned missing = 0;
    for (const auto& [slot, file] : wanted) {
        {
            std::lock_guard<std::mutex> guard(lock);
            opening_file = fs::path(file).filename().string();
        }
        std::string failed;
        auto sample = read_any_sample(file, failed, &cache); // a sample, or an instrument (app/instruments.h)
        std::lock_guard<std::mutex> guard(lock);
        ++opening_samples_done;
        if (!sample) { ++missing; continue; }
        if (!engine->offer_sample(slot, sample->data.get())) { ++missing; continue; }
        if (song->samples[slot].frames != sample->data->model_frames()) {
            song->samples.edit(slot).frames = sample->data->model_frames();
            history.settle_sample(slot, song->samples[slot]); // read, not edited: no step
        }
        if (song->samples[slot].streamed != sample->streamed) {
            song->samples.edit(slot).streamed = sample->streamed;
            history.settle_sample(slot, song->samples[slot]); // read, not edited: no step
        }
        if (song->samples[slot].root == melodee::root_unread) { // the note it holds, found as it is read
            song->samples.edit(slot).root = sample->instrument || !sample->root.found() ? melodee::root_none : int8_t(sample->root.pitch_class);
            history.settle_sample(slot, song->samples[slot]); // read, not edited: no step
        }
        if (slot >= samples.size()) samples.resize(slot + 1);
        samples[slot] = std::move(sample);
        if (samples[slot]->instrument) landings->start(*samples[slot]);
    }
    return missing;
}

std::string Studio::restore() {
    {
        std::lock_guard<std::mutex> guard(lock);
        if (restored) return {};
        restored = true;
        opening_synths = opening_synths_done = 0;
        for (const auto& module : modules) opening_synths += module && !module->job.empty() && module->job_restores;
    }
    unsigned missing = read_missing_samples();
    bool any = false;
    {
        std::lock_guard<std::mutex> guard(lock);
        any = opening_samples > 0;
    }
    // The modules, each as it was saved.
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        SynthFile saved;
        {
            std::lock_guard<std::mutex> guard(lock);
            if (!modules[t] || modules[t]->job.empty() || !modules[t]->job_restores) continue;
            saved = modules[t]->saved;
            modules[t]->job.clear();
            modules[t]->job_restores = false;
        }
        {
            std::lock_guard<std::mutex> guard(lock);
            opening_file = upper(saved.module);
        }
        auto failed = load_module_now(t, saved.module, &saved);
        std::lock_guard<std::mutex> guard(lock);
        ++opening_synths_done;
        if (!failed.empty()) say(upper(saved.module + " MISSING").substr(0, 16));
    }
    std::lock_guard<std::mutex> guard(lock);
    opening = false; // the Loading sheet down
    if (missing) say(std::to_string(missing) + " FILES MISSING");
    else if (any) say("PROJECT LOADED");
    // A MIDI track's SysEx, sent as the project loads (its ON LOAD).
    for (unsigned t = 0; t < melodee::track_count; ++t)
        if (song->tracks[t].engine == EngineKind::Midi && song->tracks[t].params[melodee::midi_track::SysexOnLoad] && song->tracks[t].midi.sysex[0])
            midi.send_sysex(*this, t);
    history.reset(live()); // the project as opened: no step undoes the opening
    return {};
}

// ---------------------------------------------------------------- the engine rebuilt, parked

Studio::Parked Studio::park_engine() {
    // The audio thread parks the engine at its next block, behind every
    // command sent before (forward()); with no audio thread (a test, a tool)
    // there is nothing to wait for.
    uint64_t blocks = engine->blocks_rendered();
    park_serial.store(0, std::memory_order_relaxed);
    park_asked.store(true, std::memory_order_release);
    auto began = Clock::now();
    while (Clock::now() - began < std::chrono::seconds(2)) {
        uint32_t serial = park_serial.load(std::memory_order_acquire);
        if (serial && engine->parked(serial)) return {Parked::Yes, serial};
        if (!serial && Clock::now() - began > std::chrono::milliseconds(60) && engine->blocks_rendered() == blocks) {
            park_asked.store(false, std::memory_order_relaxed);
            if (!park_serial.load(std::memory_order_acquire)) return {Parked::NoAudio, 0};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    park_asked.store(false, std::memory_order_relaxed);
    if (uint32_t serial = park_serial.load(std::memory_order_acquire)) engine->resume(serial); // called off
    return {Parked::Failed, 0};
}

std::string Studio::rebuild() {
    std::unique_ptr<melodee::ProjectPack> pack;
    bool was_playing = false, song_was = false;
    unsigned song_at = 0;
    {
        std::lock_guard<std::mutex> guard(lock);
        rebuild_wanted = false;
        pack = std::make_unique<melodee::ProjectPack>(*song, *bank); // allocates: here, never on the audio thread
        was_playing = engine->playing();
        song_was = was_playing && arranger && arranger->song_playing();
        song_at = engine->song_bar();
        // Its reload stops the transport, which goes on below: till then no Stop of the hands (rebuilding()).
        rebuild_playing = was_playing;
        rebuild_resumed = {};
    }
    auto parked = park_engine();
    if (parked.result == Parked::Failed) {
        std::lock_guard<std::mutex> guard(lock);
        rebuild_wanted = true; // tried again on the next pass
        rebuild_playing = false; // nothing stopped
        return "busy";
    }
    engine->reload(*pack, true); // the same project: its loops stay (as Melodee's reformat); the audio thread waits, silent
    if (parked.result == Parked::Yes) engine->resume(parked.serial);
    ++rebuilds;
    pack.reset(); // the patterns played before, freed here
    arranger->printer().opened(); // reload let the frozen tracks' prints go: read and sent again
    std::lock_guard<std::mutex> guard(lock);
    send_click(true);
    seq->lanes_again(); // the lanes off, off again
    send_repeat_pressure();
    // Reload stops the transport: it goes on, the song from its bar (an undo of a song edit as it plays), else from the top.
    if (song_was) arranger->play_from(song_at);
    else if (was_playing) play();
    if (rebuild_playing) { // rebuilding() till the engine plays from that Play
        rebuild_blocks = engine->blocks_rendered();
        rebuild_resumed = Clock::now();
    }
    return {};
}

bool Studio::rebuilding() {
    if (!rebuild_playing || rebuild_resumed == Clock::time_point {}) return rebuild_playing;
    // Over once the engine has taken the Play sent and said so: a block that took it has ended. A block takes what
    // was sent before it (forward()) and counts itself after, so one counted as the count was read may not have
    // taken it, and the next has ended once a third begins. Or a second on (no audio thread). What the transport
    // does from there is the hands'.
    if (engine->blocks_rendered() > rebuild_blocks + 2 || Clock::now() - rebuild_resumed > std::chrono::seconds(1)) rebuild_playing = false;
    return rebuild_playing;
}

void Studio::take_back() {
    const melodee::TrackPack* track_pack = nullptr;
    while (engine->take_done_track(track_pack)) delete track_pack;
    const melodee::ProjectPack* project_pack = nullptr;
    while (engine->take_done_pack(project_pack)) delete project_pack;
    melodee::Pattern* pattern = nullptr;
    while (engine->take_retired_pattern(pattern)) delete pattern;
    const melodee::SampleData* sample = nullptr;
    std::vector<std::unique_ptr<Sample>> let_go;
    // The print host reads the samples of the project it was started in (Printer::start), so none goes while it runs.
    const bool printing = arranger && arranger->printer().busy();
    while (engine->take_retired(sample)) { // the samples are the studio's, kept for the run; another project's go now
        sampler_shell->retired(sample); // a preview's goes
        std::lock_guard<std::mutex> guard(lock);
        auto at = std::find_if(samples_leaving.begin(), samples_leaving.end(), [sample](const auto& s) { return s && s->data.get() == sample; });
        if (at == samples_leaving.end()) continue;
        (printing ? samples_printing : let_go).push_back(std::move(*at));
        samples_leaving.erase(at);
    }
    if (!printing && !samples_printing.empty()) {
        std::lock_guard<std::mutex> guard(lock);
        for (auto& kept : samples_printing) let_go.push_back(std::move(kept));
        samples_printing.clear();
    }
    let_go.clear(); // freed outside the lock
    melodee::AudioPack* audio_pack = nullptr;
    while (engine->take_done_audio(audio_pack)) delete audio_pack; // an audio track's takes, replaced (the takes' frames are Sampling's)
    melodee::MidiOutEvent out;
    while (engine->take_midi(out)) {} // MIDI out: not yet on the Move
    // A Schwung track's runner, handed back: its track can go now.
    std::vector<std::unique_ptr<ModuleTrack>> gone;
    std::vector<std::unique_ptr<FxModule>> gone_fx;
    {
        std::lock_guard<std::mutex> guard(lock);
        melodee::PluginRunner* runner = nullptr;
        while (engine->take_retired_plugin(runner)) {
            if (auto effect = take_back_fx(runner)) { gone_fx.push_back(std::move(effect)); continue; }
            auto at = std::find_if(modules_leaving.begin(), modules_leaving.end(), [runner](const auto& m) { return &m->runner == runner; });
            if (at == modules_leaving.end()) continue;
            gone.push_back(std::move(*at));
            modules_leaving.erase(at);
        }
    }
    gone.clear(); // its thread stopped and its modules destroyed, outside the lock
    gone_fx.clear();
}

void Studio::take_answers() {
    std::lock_guard<std::mutex> guard(lock);
    for (auto& track : modules) {
        if (!track) continue;
        // A call that held the audio thread up: logged, with what it was.
        SynthPlayer::Slow slow;
        while (track->player.slow(slow)) {
            ++slow_calls;
            slowest_us = std::max(slowest_us, slow.us);
            std::fprintf(stderr, "melodee-move: slow synth call: %s %s took %.1f ms\n", track->module ? track->module->info().id.c_str() : "-",
                         slow.what, slow.us / 1000.0);
        }
        SynthPlayer::Answer answer;
        while (track->player.answer(answer)) {
            if (!track->module) continue;
            std::string key = answer.key, value = answer.value;
            // Asked before a later set of the same key: the module has the newer value.
            if (auto set = track->set_at.find(key); set != track->set_at.end() && answer.serial < set->second) continue;
            auto& module = *track->module;
            if (key == module.preset_name_param) module.preset_name = value;
            else if (key == module.preset_count_param) module.preset_count = std::atoi(value.c_str());
            else if (auto* param = module.param(key)) {
                param->take(value);
                if (key == module.preset_param) module.preset = int(param->value);
            }
        }
        track->player.send_asks(); // what waited for room, now the answers are taken
    }
}

void Studio::destroy_retired() {
    std::vector<std::unique_ptr<LoadedModule>> gone;
    {
        std::lock_guard<std::mutex> guard(lock);
        for (auto& track : modules) {
            if (!track) continue;
            while (LoadedModule* old = track->player.retired()) {
                auto at = std::find_if(track->leaving.begin(), track->leaving.end(), [old](const auto& held) { return held.get() == old; });
                if (at == track->leaving.end()) continue;
                gone.push_back(std::move(*at));
                track->leaving.erase(at);
            }
        }
    }
    gone.clear(); // destroy_instance(), outside the lock
}

void Studio::service() {
    if (!cache_tidied) { cache_tidied = true; cache.tidy(); } // before any copy of this run: Melodee's 4 GB, 30 days
    if (!restored) {
        restore();
        arranger->printer().opened(); // the frozen tracks' prints read and sent (also each project opened)
    }
    hold_streams();
    sampler_shell->service(); // a take drained into its file, Audio Recall copied out
    take_back();
    loop_desk->service(); // the Looper's memory and fits, its files, commits
    take_answers();
    destroy_retired();
    {
        std::lock_guard<std::mutex> guard(lock);
        arranger->tick();             // Rec into the song: the clips written grow with the bar
        arranger->printer().tick();   // prints in, freezes sent, packs freed, deep freezes and thaws
        if (!holding_step && !steps_waiting.empty()) { // what landed while a step was held: each a step of its own now
            auto waiting = std::move(steps_waiting);
            steps_waiting.clear();
            for (auto& work : waiting) land_step(std::move(work));
        }
    }
    // A module asked for (a track's job).
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        std::string wanted;
        SynthFile saved;
        bool with_saved = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            if (!modules[t] || modules[t]->job.empty()) continue;
            wanted.swap(modules[t]->job);
            with_saved = modules[t]->job_restores; // a copied track: set as the one copied
            modules[t]->job_restores = false;
            saved = modules[t]->saved;
        }
        auto failed = load_module_now(t, wanted, with_saved ? &saved : nullptr);
        std::lock_guard<std::mutex> guard(lock);
        if (!failed.empty()) say(upper(failed).substr(0, 16));
    }
    service_fx();
    std::vector<Job> todo;
    {
        std::lock_guard<std::mutex> guard(lock);
        todo.swap(jobs);
        loading = !todo.empty();
    }
    for (const auto& job : todo) {
        bool keys = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            keys = song->tracks[job.track % melodee::track_count].engine == EngineKind::Keygroup;
        }
        std::string error;
        // A keygroup's sound, or an instrument onto a kit pad (its zones: ZONES, TRIM's place): Melodee's readers.
        auto sample = keys || instrument_file(job.path) ? read_any_sample(job.path, error, &cache) : read_sample(job.path, error, &cache);
        std::lock_guard<std::mutex> guard(lock);
        if (!sample) { say(upper(error).substr(0, 16)); continue; }
        auto failed = keys ? install_keys(std::move(sample), job.track) : install(std::move(sample), job.track, job.pad, job.keep, job.layer);
        if (!failed.empty()) { say(failed); continue; }
        char label[8];
        std::snprintf(label, sizeof label, "%c%02u", 'A' + int(job.pad / 16), job.pad % 16 + 1);
        name_step(keys ? std::string("LOAD INSTRUMENT") : std::string("LOAD ") + label, int(job.track)); // a sample loaded is a step of its own
        close_step();
    }
    run_file_jobs();
    // The files a kit or bank loaded names, each read once (as restore() reads a project's).
    std::vector<std::pair<unsigned, std::string>> wanted;
    {
        std::lock_guard<std::mutex> guard(lock);
        for (unsigned slot : slots_wanted)
            if (song->samples[slot].used() && !song->samples[slot].instrument()) wanted.emplace_back(slot, song->samples[slot].path);
        slots_wanted.clear();
    }
    for (const auto& [slot, file] : wanted) {
        std::string failed;
        auto sample = read_sample(file, failed, &cache);
        std::lock_guard<std::mutex> guard(lock);
        if (!sample) { if (failed == "memory full") say("MEMORY FULL"); continue; }
        if (!engine->offer_sample(slot, sample->data.get())) continue;
        auto& ref = song->samples.edit(slot);
        ref.frames = sample->data->model_frames();
        ref.streamed = sample->streamed;
        history.settle_sample(slot, song->samples[slot]); // read, not edited: no step
        if (slot >= samples.size()) samples.resize(slot + 1);
        samples[slot] = std::move(sample);
    }
    midi.service(*this); // SysEx files read for the audio thread, the sent ones freed
    bool rebuild_now = false;
    std::vector<ProjectJob> asked;
    {
        std::lock_guard<std::mutex> guard(lock);
        rebuild_now = rebuild_wanted && !(arranger && arranger->exports().busy()); // a mixdown plays the song through: after it
        asked.swap(project_jobs);
    }
    if (rebuild_now) rebuild();
    for (const auto& job : asked) run_project_job(job);
    auto_sample_tick(); // a program the auto sampler made goes onto its track
    std::unique_lock<std::mutex> guard(lock);
    loading = false;
    landings->reap();
    sync_keyed_roots();
    sync_chops();
    // Autosave: three seconds after the last change, as on the MPC; AUTOSAVE
    // off, only SAVE writes the project, and Move.settings goes alone.
    auto now = Clock::now();
    if (dirty && settings.autosave && now - changed_at >= autosave_idle && now >= retry_at) {
        auto bytes = bytes_to_save();
        auto settings = settings_text();
        dirty = false;
        settings_dirty = false; // written with it
        guard.unlock();
        auto error = write(std::move(bytes), std::move(settings));
        guard.lock();
        if (error.empty()) ++saves;
        else { dirty = true; retry_at = now + autosave_retry; say("NOT SAVED"); }
    } else if (settings_dirty && (!dirty || !settings.autosave) && !opening && now - settings_at >= autosave_idle && now >= retry_at) {
        // Move.settings alone (the main volume): the project as its file.
        auto settings = settings_text();
        settings_dirty = false;
        guard.unlock();
        auto error = write_settings(settings);
        guard.lock();
        if (!error.empty()) { settings_dirty = true; retry_at = now + autosave_retry; }
    }
}

namespace {

// Frames [start, end) of a sample (the project's 44.1 kHz frames) as a WAV at
// the sample's own rate, 24-bit, undithered: from memory, or a piece at a time
// from its file when it is read from storage as it plays. Service thread.
std::string write_region(const Sample& sample, uint32_t start, uint32_t end, const std::string& path) {
    const auto& data = *sample.data;
    uint32_t from = data.own(start), to = data.own(end ? end : data.model_frames());
    if (to <= from) return "nothing to write";
    std::error_code error;
    fs::create_directories(fs::path(path).parent_path(), error);
    melodee::WavStream out;
    out.set_dither(false);
    if (!out.open(path, data.rate, 24)) return "cannot write";
    constexpr uint32_t piece = 16384;
    std::vector<float> left(piece), right(piece), frames(piece * 2);
    melodee::WavReader file;
    bool from_file = data.left.empty();
    if (from_file && (!file.open(sample.path, melodee::stream_most_seconds).empty() || !file.seek(from))) return "unreadable";
    for (uint32_t at = from; at < to;) {
        uint32_t n = std::min(piece, to - at);
        if (from_file) {
            n = file.read(left.data(), right.data(), n);
            if (!n) break;
        } else {
            for (uint32_t k = 0; k < n; ++k) {
                left[k] = data.left[at + k];
                right[k] = data.right.empty() ? data.left[at + k] : data.right[at + k];
            }
        }
        for (uint32_t k = 0; k < n; ++k) { frames[2 * k] = left[k]; frames[2 * k + 1] = right[k]; }
        if (!out.add(frames.data(), n)) return "cannot write";
        at += n;
    }
    return out.close() ? std::string() : "cannot write";
}

} // namespace

void Studio::hold_streams() {
    // What each long sample's pads need held (Melodee's SampleLibrary::holds_service()).
    std::vector<std::pair<const melodee::SampleData*, std::vector<melodee::HeldRange>>> wanted;
    {
        std::lock_guard<std::mutex> guard(lock);
        bool any = false;
        for (const auto& sample : samples) any |= sample && sample->streamed;
        if (!any) return;
        auto holds = melodee::stream_holds(*song);
        for (size_t slot = 0; slot < samples.size(); ++slot) {
            const auto& sample = samples[slot];
            if (!sample || !sample->streamed || !sample->data->stream) continue;
            auto found = std::find_if(holds.begin(), holds.end(), [slot](const auto& h) { return h.first == slot; });
            wanted.emplace_back(sample->data.get(), found == holds.end() ? std::vector<melodee::HeldRange> {} : found->second);
        }
    }
    // The samples are kept for the run, and `held` is this thread's: no lock while the file is read.
    for (const auto& [data, ranges] : wanted) {
        melodee::ZonePart& part = *data->stream;
        const uint32_t head = melodee::stream_head_frames(part.rate);
        std::vector<uint32_t> want;
        for (const auto& range : ranges) {
            uint32_t from = data->own(range.from), to = data->own(range.to);
            if (range.back) from = std::min(from, to > head ? to - head : 0);
            else to = std::max(to, from + head);
            to = std::min(to, part.total);
            for (uint32_t c = from / melodee::stream_chunk; from < to && c <= (to - 1) / melodee::stream_chunk; ++c) want.push_back(c);
        }
        std::sort(want.begin(), want.end());
        want.erase(std::unique(want.begin(), want.end()), want.end());
        auto& held = data->held;
        for (size_t i = 0; i < held.size();) {
            if (std::binary_search(want.begin(), want.end(), held[i])) { ++i; continue; }
            engine->streams().let_go(part, held[i]);
            held.erase(held.begin() + std::ptrdiff_t(i));
        }
        for (uint32_t c : want)
            if (!std::binary_search(held.begin(), held.end(), c) && engine->streams().hold_chunk(part, c))
                held.insert(std::lower_bound(held.begin(), held.end(), c), c);
    }
}

int Studio::slot_for(const melodee::SampleRef& ref) {
    if (!ref.used()) return -1;
    for (unsigned slot = 0; slot < melodee::sample_slots; ++slot)
        if (song->samples[slot].used() && std::strcmp(song->samples[slot].path, ref.path) == 0) return int(slot);
    for (unsigned slot = 0; slot < melodee::sample_slots; ++slot) {
        if (song->samples[slot].used() || (slot < samples.size() && samples[slot])) continue;
        auto& made = song->samples.edit(slot);
        made = melodee::SampleRef {};
        copy_text(made.path, ref.path);
        copy_text(made.name, ref.name);
        made.root = ref.root;
        slots_wanted.push_back(slot);
        return int(slot);
    }
    return -1;
}

std::string Studio::load_program(const melodee::Project& program, int from_bank, unsigned into_bank) {
    if (kind() != TrackKind::Kit) return "NOT A KIT";
    auto& into = song->tracks[selected];
    auto slots = [this](const melodee::SampleRef& ref) { return slot_for(ref); };
    auto done = from_bank < 0 ? melodee::import_kit(program, 0, into, slots)
                              : melodee::import_kit_bank(program, 0, unsigned(from_bank), into_bank % melodee::sampler_banks, into, slots);
    apply_track(selected);
    refresh_pads();
    changed();
    unsigned silent = 0; // pads of more than four layers: an instrument, played by the instruments' loading
    for (const auto& pad : into.pads) silent += pad.used() && song->samples[pad.sample % melodee::sample_slots].instrument();
    std::string pads = std::to_string(done.pads) + " PADS";
    if (silent) say(pads + ", " + std::to_string(silent) + " SILENT");
    else if (done.missing) say(pads + ", " + std::to_string(done.missing) + " MISSING");
    else say(pads + " LOADED");
    return {};
}

std::string Studio::load_bank_file(const std::string& file, unsigned into_bank) {
    if (kind() != TrackKind::Kit) return "NOT A KIT";
    std::ifstream in(file, std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    melodee::BankFile bank_file;
    if (bytes.empty() || !melodee::load_bank(bytes, bank_file)) return "NOT A BANK";
    auto& into = song->tracks[selected];
    auto done = melodee::import_bank(bank_file, into_bank % melodee::sampler_banks, into, [this](const melodee::SampleRef& ref) { return slot_for(ref); });
    apply_track(selected);
    refresh_pads();
    changed();
    say("BANK " + std::string(1, char('A' + into_bank % 8)) + ": " + std::to_string(done.pads) + " PADS");
    return {};
}

std::string Studio::load_move_kit(const std::string& file, unsigned into_bank) {
    if (kind() != TrackKind::Kit) return "NOT A KIT";
    auto program = app::new_project();
    unsigned missing = 0;
    if (auto failed = melodee::import_drum_rack_preset(file, move_libraries(), *program, missing); !failed.empty()) return failed;
    // The rack's sixteen pads as a bank file has them (Melodee's bank_of()), so they replace the bank's whole.
    auto bank_file = melodee::bank_of(*program, 0, 0, program->tracks[0].name);
    auto& into = song->tracks[selected];
    auto done = melodee::import_bank(bank_file, into_bank % melodee::sampler_banks, into, [this](const melodee::SampleRef& ref) { return slot_for(ref); });
    apply_track(selected);
    refresh_pads();
    changed();
    missing += done.missing;
    std::string pads = "BANK " + std::string(1, char('A' + into_bank % 8)) + ": " + std::to_string(done.pads) + " PADS";
    say(missing ? std::to_string(done.pads) + " PADS, " + std::to_string(missing) + " MISSING" : pads);
    return {};
}

std::string Studio::save_bank_file(unsigned which, const std::string& name) {
    auto bank_file = melodee::bank_of(*song, selected, which % melodee::sampler_banks, name.c_str());
    auto bytes = melodee::save_bank(bank_file);
    auto folder = fs::path(samples_folder()) / "Banks";
    std::error_code error;
    fs::create_directories(folder, error);
    auto failed = write_whole((folder / (name + ".mldb")).string(), bytes.data(), bytes.size());
    if (failed.empty()) say(("SAVED " + upper(name)).substr(0, 16));
    return failed;
}

std::string Studio::kits_folder() const { return (fs::path(home_path) / "Kits").string(); }

std::string Studio::save_kit_file(const std::string& name) {
    if (kind() != TrackKind::Kit) return "NOT A KIT";
    const auto& from = song->tracks[selected];
    auto kit = app::new_project();
    kit->tracks[0] = from; // the first kit there is the one LOAD KIT takes
    copy_text(kit->tracks[0].name, name);
    copy_text(kit->name, name);
    kit->tempo = song->tempo; // what Warp and Follow fit the pads to
    kit->root = song->root;   // and 16 Pitches' key
    kit->scale = song->scale;
    auto keep = [&](unsigned slot) { // each file in the slot it has here, so the pads need no renumbering
        if (slot >= melodee::sample_slots || !song->samples[slot].path[0]) return;
        kit->samples.edit(slot) = song->samples[slot];
        if (song->chops[slot].used()) kit->chops.edit(slot) = song->chops[slot];
    };
    for (const auto& pad : from.pads) {
        if (!pad.used()) continue;
        keep(pad.sample);
        for (const auto& layer : pad.layers)
            if (layer.used()) keep(layer.sample);
    }
    auto patterns = std::make_unique<melodee::PatternBank>();
    PluginStates states;
    auto bytes = project_file_bytes(*kit, *patterns, states);
    auto folder = fs::path(kits_folder());
    std::error_code error;
    fs::create_directories(folder, error);
    auto failed = write_whole((folder / (name + ".mldp")).string(), bytes.data(), bytes.size());
    if (failed.empty()) say(("SAVED KIT " + upper(name)).substr(0, 16));
    return failed;
}

void Studio::run_file_jobs() {
    std::vector<FileJob> todo;
    {
        std::lock_guard<std::mutex> guard(lock);
        todo.swap(file_jobs);
    }
    for (auto& job : todo) {
        const Sample* sample = nullptr;
        uint32_t start = 0, end = 0;
        {
            std::lock_guard<std::mutex> guard(lock);
            const auto& sound = song->tracks[job.track % melodee::track_count].pads[job.pad % melodee::sampler_pads];
            const auto layer = sound.layer(unsigned(job.layer));
            if (layer.used() && layer.sample < samples.size()) sample = samples[layer.sample].get(); // kept for the run
            start = layer.start;
            end = layer.end;
        }
        if (!sample || !sample->data) { std::lock_guard<std::mutex> guard(lock); say("NOTHING TO WRITE"); continue; }
        auto failed = write_region(*sample, start, end, job.path);
        if (!failed.empty()) { std::lock_guard<std::mutex> guard(lock); say(upper(failed).substr(0, 16)); continue; }
        if (!job.trim) {
            std::lock_guard<std::mutex> guard(lock);
            say(("SAVED " + upper(fs::path(job.path).stem().string())).substr(0, 16));
            continue;
        }
        std::string error;
        auto trimmed = read_sample(job.path, error, &cache);
        std::lock_guard<std::mutex> guard(lock);
        if (!trimmed) { say(upper(error).substr(0, 16)); continue; }
        if (auto failed_install = install(std::move(trimmed), job.track, job.pad, true); !failed_install.empty()) say(failed_install);
        else say("TRIMMED");
    }
}

void Studio::stopping() {
    bool autosave = false;
    {
        std::lock_guard<std::mutex> guard(lock);
        autosave = settings.autosave;
    }
    if (autosave) loop_desk->flush(std::chrono::milliseconds(300)); // a loop being written is waited for, a moment (AUTOSAVE off: as saved)
    bool unsaved = false;
    std::string settings_now; // the main volume turned and not written yet
    {
        std::lock_guard<std::mutex> guard(lock);
        unsaved = dirty && settings.autosave; // AUTOSAVE off: left as it was saved
        if (!unsaved && settings_dirty) { settings_now = settings_text(); settings_dirty = false; }
    }
    if (unsaved) save_now();
    else if (!settings_now.empty()) write_settings(settings_now);
}

void Studio::loop_pads(bool shown, bool free) {
    loop_desk->pads_shown.store(shown, std::memory_order_relaxed);
    loop_desk->pads_free.store(free, std::memory_order_relaxed);
    loop_desk->pads_shift.store(shift, std::memory_order_relaxed);
    loop_desk->pads_bank.store(int(current().last_pad / 16), std::memory_order_relaxed); // the last pad's bank, A-H
}

std::string Studio::load_now(const std::string& file, unsigned at) {
    std::string error;
    auto sample = read_sample(file, error, &cache);
    std::lock_guard<std::mutex> guard(lock);
    if (!sample) return error.empty() ? "unreadable" : error;
    return install(std::move(sample), selected, at);
}

uint8_t Studio::free_plugin_entry() const {
    for (unsigned entry = 0; entry < melodee::max_plugins; ++entry) {
        if (song->plugins[entry].used()) continue;
        bool taken = false;
        for (const auto& module : modules) taken |= module && module->entry == entry;
        for (const auto& module : modules_leaving) taken |= module && module->entry == entry;
        taken |= fx[entry] != nullptr;
        for (const auto& effect : fx_leaving) taken |= effect && effect->entry == entry;
        if (!taken) return uint8_t(entry);
    }
    return melodee::no_plugin;
}

std::string Studio::load_module_now(unsigned t, const std::string& id, const SynthFile* saved) {
    ModuleInfo info;
    {
        std::lock_guard<std::mutex> guard(lock);
        if (!modules[t]) return "not a synth track";
        auto found = std::find_if(catalog.begin(), catalog.end(), [&](const ModuleInfo& choice) { return choice.id == id; });
        if (found == catalog.end()) return "no module " + id;
        info = *found;
        modules[t]->loading = true;
    }
    // Opened, created and set before it plays, outside the lock: a module
    // may take its time (Surge reads its patches).
    std::string error;
    auto loaded = LoadedModule::load(info, error);
    auto is_page = [&](const std::string& key) {
        return loaded && std::any_of(loaded->canvases.begin(), loaded->canvases.end(), [&](const ModuleCanvas& canvas) { return canvas.key == key; });
    };
    if (loaded && saved && saved->module == id) {
        // A bank (an items list's choice) first, then the preset in it, then
        // each parameter.
        for (const auto& [key, value] : saved->values)
            if (ModuleParam* param = loaded->param(key); param && param->selector) {
                loaded->set_now(key, value);
                param->take(value);
            }
        if (saved->preset >= 0 && !loaded->preset_param.empty()) {
            loaded->set_now(loaded->preset_param, std::to_string(saved->preset));
            loaded->preset = saved->preset;
            for (auto& param : loaded->params) param.take(loaded->get_now(param.key));
        }
        for (const auto& [key, value] : saved->values) // not a page's own key (an older save has `param browse 0`)
            if (ModuleParam* param = loaded->param(key); param && key != loaded->preset_param && !param->selector && !is_page(key)) {
                loaded->set_now(key, value);
                param->take(value);
            }
        if (!loaded->preset_name_param.empty()) loaded->preset_name = loaded->get_now(loaded->preset_name_param);
    }
    // Its pages and menus as Schwung's own code has them, where the Move has
    // it (schwung_pages.h, screens/module_pages.cpp).
    std::unique_ptr<SchwungPages> schwung_pages;
    if (loaded)
        schwung_pages = start_pages(canvas_host(t), *loaded, info.dir, saved && saved->module == id ? saved->pages : std::vector<std::pair<std::string, std::string>> {},
                                    saved && saved->module == id ? saved->user_preset : std::string(), PagesTarget {t, melodee::no_plugin});
    std::unique_lock<std::mutex> guard(lock);
    auto* track = modules[t].get();
    if (!track) return "track gone"; // deleted meanwhile: `loaded` destroyed here, never played
    track->loading = false;
    if (!loaded) return error.empty() ? "would not load" : error;
    // Its first module: an entry of the project's plug-ins, the runner offered.
    if (track->entry == melodee::no_plugin) {
        uint8_t entry = free_plugin_entry();
        if (entry == melodee::no_plugin) return "too many plug-ins";
        track->entry = entry;
        song->tracks[t].plugin = entry;
        engine->offer_plugin(entry, &track->runner);
        send({Type::TrackPlugin, uint8_t(t), 0, 0, int16_t(entry)});
    }
    if (!track->player.set_module(loaded.get())) {
        guard.unlock();
        return "busy, try again";
    }
    auto& ref = song->plugins[track->entry];
    copy_text(ref.path, info.dir);
    copy_text(ref.name, info.name);
    if (track->module) track->leaving.push_back(std::move(track->module));
    track->module = std::move(loaded);
    track->schwung_pages.swap(schwung_pages); // the module before's pages end with this function, outside the lock
    if (typing && typing_track == int(t)) { typing = false; pads_typing.store(false); typing_canvas = typing_track = -1; }
    track->set_at.clear();
    track->player.drop_asks(); // the module before's keys
    track->saved = {};
    if (!saved) {
        // To play it; but a swap from the module's pages stays on them: the
        // new module's are shown (screens/module_pages.cpp).
        bool on_pages = top() == screen("module-pages") && pages_target == PagesTarget {t, melodee::no_plugin};
        if (t == selected && stack.size() > 1 && !on_pages) home();
        say(upper(info.name).substr(0, 16));
        changed();
        name_step("SYNTH " + upper(info.name), int(t)); // a module picked is a step of its own (one undo brings the old one back)
        close_step();
    } else {
        history.settle(t, live().modules[t]); // back as a step left it: no step of its own
    }
    return {};
}

// ---------------------------------------------------------------- projects

std::string Studio::projects_root() const { return (fs::path(home_path) / "Projects").string(); }

std::string Studio::project_name() const { return projects::name_of(path); }

void Studio::ask_projects(ProjectJob job) { project_jobs.push_back(std::move(job)); }

void Studio::files_changed() {
    ++file_changes;
    if (listings) ask_projects({}); // the projects' folder read again, if one was ever read
}

void Studio::setup_modules_from(const PluginStates& states, const melodee::PrintTable& prints) {
    // Schwung's modules: each PLUGIN track whose entry holds a module's
    // state, and each PLUGIN track with none yet (a synth track waiting for
    // one). Any other plug-in is another host's to play.
    for (unsigned t = 0; t < melodee::track_count; ++t) {
        const auto& track = song->tracks[t];
        if (track.engine != EngineKind::Plugin) continue;
        SynthFile saved;
        bool ours = track.plugin < melodee::max_plugins && read_synth_state(states[track.plugin], saved);
        if (!ours && track.plugin < melodee::max_plugins && song->plugins[track.plugin].used()) continue;
        auto& module = make_module_track(t);
        if (ours) {
            module.entry = track.plugin;
            module.saved = saved;
            // A deep-frozen track's module stays unloaded, its state kept, until it thaws.
            module.job = prints.freeze[t].state == melodee::FreezeState::Deep ? std::string() : saved.module;
            module.job_restores = !module.job.empty();
        }
    }
    bypass_modules(); // as the file has them (MoveExtras, read before this)
}

void Studio::send_repeat_pressure(int track) {
    for (unsigned t = 0; t < melodee::track_count; ++t)
        if (track < 0 || int(t) == track) send({Type::Repeat, uint8_t(t), 0, 5, int16_t(move_extras.repeat_pressure[t] != 0)});
}

void Studio::bypass_modules() {
    for (unsigned t = 0; t < melodee::track_count; ++t)
        if (modules[t]) modules[t]->player.bypassed.store(move_extras.bypass[t] != 0);
}

void Studio::free_unused_slots() {
    // Melodee's save: a slot no pad plays and no undo or redo could bring
    // back is emptied, its chop with it; nothing is deleted from storage.
    std::vector<bool> used(melodee::sample_slots);
    for (const auto& track : song->tracks)
        for (const auto& pad : track.pads) {
            if (pad.used() && pad.sample < used.size()) used[pad.sample] = true;
            for (const auto& layer : pad.layers)
                if (layer.used() && layer.sample < used.size()) used[layer.sample] = true;
        }
    history.slots_in_use(used);
    unsigned freed = 0;
    for (size_t slot = 0; slot < song->samples.span(); ++slot) {
        if (used[slot] || !song->samples[slot].path[0]) continue;
        if (slot < samples.size() && samples[slot]) {
            if (!engine->offer_sample(unsigned(slot), nullptr)) continue; // the engine's still: next save
            samples_leaving.push_back(std::move(samples[slot]));
        }
        song->samples.edit(slot) = {};
        if (song->chops[slot].used()) song->chops.edit(slot) = {};
        ++freed;
    }
    if (freed) history.close(live(), {}, -1, Clock::now(), false); // no step: no pad plays them
}

std::string Studio::save_project(const std::string& as) {
    std::unique_lock<std::mutex> guard(lock);
    if (!as.empty()) path = as;
    free_unused_slots();
    auto bytes = bytes_to_save();
    auto settings = settings_text();
    dirty = false;
    std::string file = path;
    guard.unlock();
    auto error = write(std::move(bytes), std::move(settings));
    guard.lock();
    if (error.empty()) ++saves;
    else dirty = true;
    return error;
}

std::string Studio::open_project(const std::string& file, bool fresh, bool save_first) {
    // Other areas' last writes into it, while the audio thread still runs (the Looper's playing loops):
    // only where it is saved as it goes (AUTOSAVE off, or REVERT: its loops' files too as they were saved).
    bool writes = false;
    {
        std::lock_guard<std::mutex> guard(lock);
        writes = save_first && settings.autosave;
    }
    if (writes)
        for (const auto& hook : closing) if (hook) hook();
    // What is open now, saved first (AUTOSAVE off, or REVERT: left as it was saved).
    {
        std::unique_lock<std::mutex> guard(lock);
        if (dirty && save_first && settings.autosave) {
            auto bytes = bytes_to_save();
            auto settings_now = settings_text();
            dirty = false;
            guard.unlock();
            if (auto failed = write(std::move(bytes), std::move(settings_now)); !failed.empty()) {
                guard.lock();
                dirty = true;
                say("NOT SAVED");
                return failed;
            }
        }
    }
    // The next one read, outside the lock.
    auto next = app::new_project();
    auto next_bank = std::make_unique<melodee::PatternBank>();
    PluginStates states;
    MoveExtras next_extras;
    melodee::PrintTable next_prints; // its prints and frozen tracks (PRNT, FRZN)
    std::string next_path = file;
    bool copy = false;
    if (fresh) {
        copy_text(next->name, projects::name_of(file));
        next->root = 0;  // C major, In-Key: the Move's own Keys & Scale for a new Set (its manual, 9.1)
        next->scale = 0;
        next->tracks[0] = fresh_track(TrackKind::Kit, 0);
        next->tracks[1] = fresh_track(TrackKind::Synth, 1);
    } else if (melodee::is_mpc_project(file)) {
        // An MPC project opens as a copy: a .mldp beside it, not saved yet.
        std::ifstream in(file, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        melodee::MpcImport report;
        auto failed = melodee::import_mpc_project(bytes, file, *next, *next_bank, report);
        if (!failed.empty()) return failed;
        auto folder = fs::path(file).parent_path().string();
        next_path = projects::path_for(folder, projects::free_name(folder, projects::name_of(file)));
        copy_text(next->name, projects::name_of(next_path));
        copy = true;
    } else if (auto failed = read_project_file(file, *next, *next_bank, states, &next_extras, &next_prints); !failed.empty()) {
        return failed;
    }
    drop_module_macros(*next, states);
    auto pack = std::make_unique<melodee::ProjectPack>(*next, *next_bank); // allocates: here, never on the audio thread
    {
        std::lock_guard<std::mutex> guard(lock);
        opening = true;
        opening_name = projects::name_of(next_path);
        opening_file.clear();
        opening_samples = opening_samples_done = opening_synths = opening_synths_done = 0;
    }
    // The sound fades out and the audio thread waits while the project is built.
    auto parked = park_engine();
    if (parked.result == Parked::Failed) {
        std::lock_guard<std::mutex> guard(lock);
        opening = false;
        say("BUSY, TRY AGAIN");
        return "busy";
    }
    {
        std::lock_guard<std::mutex> guard(lock);
        if (typing) finish_typing(true);
        for (unsigned t = 0; t < melodee::track_count; ++t) drop_module_track(t);
        for (unsigned entry = 0; entry < melodee::max_plugins; ++entry) fx_released(uint8_t(entry)); // its Schwung effects too
        // The last project's samples, let go once the audio thread hands them back.
        for (size_t slot = 0; slot < samples.size(); ++slot) {
            if (!samples[slot]) continue;
            engine->offer_sample(unsigned(slot), nullptr);
            samples_leaving.push_back(std::move(samples[slot]));
        }
        samples.clear();
        song.swap(next);
        bank.swap(next_bank);
        move_extras = next_extras;
        engine->reload(*pack, false); // parked: this thread's to do (the last one's prints let go)
        arranger->printer().closing();             // a print under way is the last project's: called off, dropped
        arranger->printer().table() = next_prints; // its frozen tracks' prints read and sent after restore()
        setup_modules_from(states, next_prints);
        setup_fx(states); // its Schwung effects, loaded by the service thread
        for (unsigned t = 0; t < melodee::track_count; ++t)
            if (modules[t] && modules[t]->entry != melodee::no_plugin) engine->offer_plugin(modules[t]->entry, &modules[t]->runner);
        path = next_path;
        settings_dirty = true; // Move.settings' last: this one opens at the next start
        settings_at = Clock::now();
        midi.read_section_of(path); // its tracks' MIDI OUT (none in a new one or a copy: AUTO)
        shifts.fill(0); // the last project's Shift + Plus/Minus is not this one's
        pad_solos.fill({});
        selected = 0;
        stack.clear(); // without their leave(): a step held open by one (a colour turning, STORE CHORD) ends here,
        holding_step = false; // and what waited for it (a take, a commit) was the project before's
        steps_waiting.clear();
        step_name.clear();
        step_track = -1;
        step_kept = true;
        step_moves.clear();
        select(0);
        send_click(true);
        set_module_tempo(song->tempo / 10.0f);
        restored = false; // the service thread reads its samples and modules next, the Loading sheet up
        history.reset(live());
        dirty = copy || fresh; // an import or a new one saved soon; a project opened is as its file
        changed_at = Clock::now();
        if (parked.result == Parked::Yes) engine->resume(parked.serial); // the sound fades back in
        ++rebuilds;
        for (const auto& hook : opened) if (hook) hook(path); // other areas' resets (the Looper's loops)
    }
    pack.reset(); // the last project's patterns, freed here
    next.reset();
    next_bank.reset();
    return {};
}

std::string Studio::load_kit(const std::string& file) {
    auto other = app::new_project();
    auto other_bank = std::make_unique<melodee::PatternBank>();
    PluginStates states;
    if (melodee::is_mpc_project(file)) {
        std::ifstream in(file, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        melodee::MpcImport report;
        if (auto failed = melodee::import_mpc_project(bytes, file, *other, *other_bank, report); !failed.empty()) return failed;
    } else if (auto failed = read_project_file(file, *other, *other_bank, states); !failed.empty()) {
        return failed;
    }
    const melodee::Track* kit = nullptr;
    for (const auto& track : other->tracks)
        if (track.engine == EngineKind::Sampler) { kit = &track; break; }
    if (!kit) return "NO KIT THERE";
    {
        std::lock_guard<std::mutex> guard(lock);
        unsigned t = selected;
        if (song->tracks[t].used() && song->tracks[t].engine != EngineKind::Sampler) return "NOT A KIT TRACK";
        // Its samples into this project's free slots, each once.
        std::map<unsigned, unsigned> slot_of;
        unsigned next_free = 0;
        auto free_slot = [&]() -> int {
            while (next_free < melodee::sample_slots && (song->samples[next_free].path[0] || (next_free < samples.size() && samples[next_free]))) ++next_free;
            return next_free < melodee::sample_slots ? int(next_free++) : -1;
        };
        melodee::Track copy = *kit;
        for (auto& pad : copy.pads) {
            if (!pad.used()) continue;
            auto mapped = slot_of.find(pad.sample);
            if (mapped == slot_of.end()) {
                int slot = free_slot();
                if (slot < 0) return "MEMORY FULL";
                song->samples.edit(unsigned(slot)) = other->samples[pad.sample];
                if (other->chops[pad.sample].used()) song->chops.edit(unsigned(slot)) = other->chops[pad.sample];
                mapped = slot_of.emplace(pad.sample, unsigned(slot)).first;
            }
            pad.sample = uint16_t(mapped->second);
            for (auto& layer : pad.layers) // a pad's other layers: each its own slot too
                if (layer.used()) {
                    auto layered = slot_of.find(layer.sample);
                    if (layered == slot_of.end()) {
                        int slot = free_slot();
                        if (slot < 0) { layer = {}; continue; }
                        song->samples.edit(unsigned(slot)) = other->samples[layer.sample];
                        layered = slot_of.emplace(layer.sample, unsigned(slot)).first;
                    }
                    layer.sample = uint16_t(layered->second);
                }
        }
        copy.mix = song->tracks[t].mix;       // the track keeps its strip
        copy.colour = song->tracks[t].colour; // and its colour
        copy_text(copy.name, std::string(kit->name));
        const bool was_kit = song->tracks[t].engine == EngineKind::Sampler;
        release_chain_fx(song->tracks[t].fx); // the kit whole, its effects too: the track's own let go,
        import_chain_fx(copy.fx, states);     // the file's its own instances here
        song->tracks[t] = copy;
        apply_track(t);
        select(t, was_kit); // a kit already: the screen it was asked from stays (the browser); an empty track: the kit's Play
        name_step("LOAD KIT", int(t)); // one undo brings the track back as it was
        close_step();
        changed();
    }
    unsigned missing = read_missing_samples();
    std::lock_guard<std::mutex> guard(lock);
    say(missing ? std::to_string(missing) + " FILES MISSING" : "KIT LOADED");
    return {};
}

void Studio::run_project_job(const ProjectJob& job) {
    using Kind = ProjectJob::Kind;
    std::string failed, made;
    auto folder_path = [&] {
        std::lock_guard<std::mutex> guard(lock);
        return listing_folder.empty() ? projects_root() : projects_root() + "/" + listing_folder;
    };
    auto save_if_changed = [&] {
        bool unsaved = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            unsaved = dirty && settings.autosave; // AUTOSAVE off: only SAVE writes it
        }
        if (unsaved) save_now();
    };
    // A copy of the open project is of it as it is now, not of the file before its last edits (autosave's wait).
    if (job.kind == Kind::Duplicate || job.kind == Kind::Copy) save_if_changed();
    switch (job.kind) {
    case Kind::List: break;
    case Kind::Open: {
        bool already = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            already = job.path == path;
        }
        if (!already) failed = open_project(job.path);
        std::lock_guard<std::mutex> guard(lock);
        if (failed.empty() && job.track >= 0) select(unsigned(job.track));
        if (failed.empty() && job.play && !already && job.track < 0) open("projects"); // the overview's Play: it stays
        if (failed.empty() && job.play && !engine->playing()) play();
        break;
    }
    case Kind::New: {
        auto folder = folder_path();
        auto file = projects::path_for(folder, projects::free_name(folder, "Project"));
        failed = open_project(file, true);
        if (failed.empty()) {
            if (job.pad >= 0) projects::keep_pad(folder, fs::path(file).filename().string(), job.pad);
            failed = save_project();
            std::lock_guard<std::mutex> guard(lock);
            if (job.track >= 0) select(unsigned(job.track));
        }
        break;
    }
    case Kind::Save: failed = save_project(); break;
    case Kind::Revert: { // the open project's file read again, its changes left behind
        std::string open;
        {
            std::lock_guard<std::mutex> guard(lock);
            open = path;
        }
        failed = open_project(open, false, false);
        if (failed.empty()) say("REVERTED TO SAVED");
        break;
    }
    case Kind::SaveAs: {
        if (!job.name.empty() && !projects::good_name(job.name)) { failed = "NOT A NAME"; break; } // as Rename's
        auto folder = folder_path();
        auto file = projects::path_for(folder, projects::free_name(folder, job.name.empty() ? project_name() : job.name));
        failed = save_project(file);
        if (failed.empty()) projects::keep_pad(folder, fs::path(file).filename().string(), projects::free_pad(folder));
        break;
    }
    case Kind::Rename: {
        bool open_one = false, open_inside = false; // the open project, or a folder holding it
        {
            std::lock_guard<std::mutex> guard(lock);
            open_one = job.path == path;
            open_inside = !open_one && path.size() > job.path.size() && path.compare(0, job.path.size(), job.path) == 0 && path[job.path.size()] == '/';
        }
        failed = projects::rename(job.path, job.name, made);
        if (failed.empty() && (open_one || open_inside)) {
            std::lock_guard<std::mutex> guard(lock);
            if (open_one) {
                path = made; // the open project follows its file
                copy_text(song->name, job.name);
                changed();
            } else {
                path = made + path.substr(job.path.size()); // and its folder (its loops went with it)
            }
            settings_dirty = true; // Move.settings' last follows it, AUTOSAVE off too
            settings_at = Clock::now();
        }
        break;
    }
    case Kind::Duplicate: failed = projects::duplicate(job.path, made); break;
    case Kind::Delete: {
        bool open_one = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            open_one = job.path == path;
        }
        failed = open_one ? "IT IS OPEN" : projects::remove(job.path);
        break;
    }
    case Kind::MoveTo: {
        bool open_one = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            open_one = job.path == path;
        }
        failed = projects::move_to(job.path, job.name, made);
        if (failed.empty() && open_one) {
            std::lock_guard<std::mutex> guard(lock);
            path = made;
            settings_dirty = true; // Move.settings' last follows it
            settings_at = Clock::now();
        }
        break;
    }
    case Kind::NewFolder: {
        failed = projects::new_folder(folder_path(), made);
        if (failed.empty() && job.pad >= 0) projects::keep_pad(folder_path(), fs::path(made).filename().string(), job.pad);
        break;
    }
    case Kind::LoadKit: failed = load_kit(job.path); break;
    case Kind::Copy: { // onto a pad: a copy of the project there, what was there gone (asked first)
        auto folder = folder_path(); // the folder in view, which may not be the copied one's
        failed = projects::duplicate(job.path, made, folder);
        if (failed.empty() && !job.name.empty()) failed = projects::remove(job.name); // replaced once the copy is there
        if (failed.empty() && job.pad >= 0) projects::keep_pad(folder, fs::path(made).filename().string(), job.pad);
        break;
    }
    case Kind::Colour: {
        bool open_one = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            open_one = job.path == path;
            if (open_one) { move_extras.colour = job.colour; name_step("COLOUR"); close_step(); changed(); }
        }
        if (!open_one) { // another project's file: read, coloured, written whole
            auto other = app::new_project();
            auto other_bank = std::make_unique<melodee::PatternBank>();
            PluginStates states;
            MoveExtras extras_there;
            melodee::PrintTable prints_there; // its prints and frozen tracks (PRNT, FRZN), kept
            failed = read_project_file(job.path, *other, *other_bank, states, &extras_there, &prints_there);
            if (failed.empty()) {
                extras_there.colour = job.colour;
                auto bytes = project_file_bytes(*other, *other_bank, states, &extras_there, &prints_there);
                Midi::carry_section(job.path, bytes); // its tracks' MIDI OUT (MVMO), as project_bytes() writes it
                failed = write_whole(job.path, bytes.data(), bytes.size());
            }
        }
        break;
    }
    }
    // A project opened: its samples and modules read now, the Loading sheet up meanwhile.
    if (job.kind == Kind::Open || job.kind == Kind::New || job.kind == Kind::Revert) restore();
    // Saved before the folder is read, so the open one shows as it is.
    if (job.kind != Kind::List && job.kind != Kind::Open && job.kind != Kind::New && job.kind != Kind::Save && job.kind != Kind::Revert)
        save_if_changed();
    std::string relative;
    {
        std::lock_guard<std::mutex> guard(lock);
        relative = listing_folder;
    }
    auto read = projects::read_folder(projects_root(), relative);
    std::lock_guard<std::mutex> guard(lock);
    listing = std::move(read);
    ++listings;
    project_message = failed.empty() ? std::string() : upper(failed).substr(0, 16);
    if (!failed.empty()) say(project_message);
}

std::string Studio::status() const {
    unsigned used = 0, loaded = 0, tracks = 0;
    const auto& track = current();
    for (unsigned at = 0; at < melodee::sampler_pads; ++at) used += track.pads[at].used();
    unsigned streamed = 0;
    for (const auto& sample : samples) { loaded += sample && sample->data; streamed += sample && sample->streamed; }
    for (const auto& each : song->tracks) tracks += each.used();
    const auto* module = modules[selected].get();
    char text[512];
    std::snprintf(text, sizeof text,
                  "page=%s track=%u kind=%s tracks=%u pad=%c%02u samples=%u pads=%u loading=%d saves=%u unsaved=%d synth=%s octave=%d "
                  "typing=%d playing=%d tick=%u tempo=%.1f click=%d swing=%u mute=%d solo=%d slow_calls=%u slowest_ms=%.1f stream_late=%u dropped=%u "
                  "streamed=%u pager_late=%u",
                  top() ? top()->id().c_str() : "-", selected + 1, kind_name(kind()), tracks, 'A' + int(pad() / 16), pad() % 16 + 1, loaded, used,
                  int(loading), saves, int(dirty), module && module->module ? module->module->info().id.c_str() : "-", octave(selected), int(typing),
                  int(engine->playing()), engine->ticks(), song->tempo / 10.0, int(click_on), unsigned(song->swing), int(track.mix.mute),
                  int(track.mix.solo), slow_calls, slowest_us / 1000.0,
                  module ? module->player.stream_late() : 0u, engine->dropped(), streamed, engine->streams().underruns());
    std::string line = text;
    // The mix and its effects: slots in use on every chain, Schwung's
    // effects loaded, and their calls that held the audio thread 1 ms or more.
    unsigned effects = 0, schwung_fx = 0, fx_slow = 0;
    for (unsigned n = 0; n < melodee::chain_count; ++n) effects += song->chain(n).count();
    for (const auto& effect : fx)
        if (effect) { schwung_fx += effect->module != nullptr; fx_slow += effect->runner.slow_calls(); }
    std::snprintf(text, sizeof text, " effects=%u schwung_fx=%u fx_slow=%u render_threads=%u load=%.2f", effects, schwung_fx, fx_slow,
                  engine->render_threads(), double(engine->render_load()));
    line += text;
    line += loop_desk->status();
    line += " undo=" + std::to_string(history.size()) + " redo=" + std::to_string(history.redos()) + " rebuilds=" + std::to_string(rebuilds) +
            " step_us=" + std::to_string(step_us) + "/" + std::to_string(step_us_peak);
    std::string name = project_name();
    std::replace(name.begin(), name.end(), ' ', '_');
    line += " project=" + name + " opening=" + std::to_string(int(opening)) + " listings=" + std::to_string(listings) +
            " samples_printing=" + std::to_string(samples_printing.size());
    if (!last_step.empty()) {
        std::string step = last_step;
        std::replace(step.begin(), step.end(), ' ', '_');
        line += " undo_last=" + step;
    }
    line += arranger->status();
    line += sampler_shell->status();
    line += instruments_status();
    for (const auto& screen : screens) line += screen->status();
    line += seq->status();
    line += midi.status();
    return line;
}

} // namespace app
