// SPDX-License-Identifier: AGPL-3.0-only
// Melodee's MIDI and sync on the Move (src/app/midi.*, docs/MIDI.md): the
// USB-MIDI packets of the device page's cable 2, the out path (what is
// played by hand at once, the clocks, panic, a paced SysEx, a module's
// MIDI), MIDI in (notes, a MIDI track's echo and its loop guard, Remote,
// program change, Thru, MIDI clock and MTC in), the settings and the
// project's MVMO section; ARP and CHORD on a MIDI track and a module track
// (app/note_fx.h). A test binary of its own, beside move-tests.
#include "app/auto_sampler.h"
#include "app/melodee_app.h"
#include "app/midi.h"
#include "app/new_project.h"
#include "app/note_fx.h"
#include "app/pad_layout.h"
#include "app/screen.h"
#include "app/sequencer.h"
#include "app/studio.h"
#include "ui/mockups.h"
#include "melodee/engine/midi_engine.h"
#include "melodee/model/input_config.h"
#include "melodee/model/scales.h"
#include "move/host.h"
#include "move/spi_device.h"
#include "move/spi_protocol.h"
#include "move/display.h"
#include "move/tools.h"
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace move;
namespace mt = melodee::midi_track;

namespace {

int failures = 0, checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; std::cerr << __FILE__ << ':' << __LINE__ << ": " #condition "\n"; } } while (0)

uint32_t packet(std::initializer_list<uint8_t> bytes) {
    std::vector<uint8_t> b(bytes);
    return spi::usb_midi_out_packet(spi::cable_external, b.data(), b.size());
}
uint32_t make(uint8_t cin, uint8_t a, uint8_t b = 0, uint8_t c = 0) { return uint32_t(0x20 | cin) | uint32_t(a) << 8 | uint32_t(b) << 16 | uint32_t(c) << 24; }

void test_packets() {
    CHECK(packet({0x92, 60, 100}) == make(0x9, 0x92, 60, 100));
    CHECK(packet({0xb0, 74, 64}) == make(0xb, 0xb0, 74, 64));
    CHECK(packet({0xc1, 12}) == make(0xc, 0xc1, 12));
    CHECK(packet({0xf8}) == make(0xf, 0xf8));
    CHECK(packet({0xfa}) == make(0xf, 0xfa));
    CHECK(packet({0xf1, 0x35}) == make(0x2, 0xf1, 0x35));
    CHECK(packet({0xf2, 4, 1}) == make(0x3, 0xf2, 4, 1));
    // SysEx in pieces: three going on, then the end with one, two or three.
    CHECK(packet({0xf0, 0x7f, 0x7f}) == make(0x4, 0xf0, 0x7f, 0x7f));
    CHECK(packet({0x01, 0x01, 0x20}) == make(0x4, 0x01, 0x01, 0x20));
    CHECK(packet({0xf7}) == make(0x5, 0xf7));
    CHECK(packet({0x10, 0xf7}) == make(0x6, 0x10, 0xf7));
    CHECK(packet({0x10, 0x11, 0xf7}) == make(0x7, 0x10, 0x11, 0xf7));
    CHECK(packet({0xf0, 0x43, 0xf7}) == make(0x7, 0xf0, 0x43, 0xf7));
    CHECK(packet({0x10, 0x11}) == 0); // a piece cut short is none
    // In: cable 2 keeps system common and SysEx pieces; cable 0 and the heartbeat do not.
    uint8_t page[spi::page_size] {};
    auto put = [&](unsigned slot, uint32_t word) { spi::DisplayServer::store32(page + spi::in_midi + 8 * slot, word); };
    put(0, make(0x2, 0xf1, 0x21));
    put(1, make(0x4, 0xf0, 0x7f, 0x7f));
    put(2, make(0x7, 0x01, 0x02, 0xf7));
    put(3, uint32_t(0x04) | 0xf0u << 8);        // a SysEx piece on cable 0: left out
    put(4, uint32_t(0x22));                      // the heartbeat on cable 2: no status
    put(5, make(0x9, 0x90, 36, 90));
    std::array<spi::MidiIn, spi::midi_in_slots> events;
    unsigned skipped = 0, count = spi::read_midi_in(page, events, skipped);
    CHECK(count == 4 && skipped == 2);
    CHECK(events[0].cable == 2 && events[0].size == 2 && events[0].bytes[0] == 0xf1 && events[0].bytes[1] == 0x21);
    CHECK(events[1].size == 3 && events[1].bytes[0] == 0xf0);
    CHECK(events[2].size == 3 && events[2].bytes[0] == 0x01 && events[2].bytes[2] == 0xf7);
    CHECK(events[3].size == 3 && events[3].bytes[0] == 0x90);
}

// The app against the simulated XMOS: MIDI out goes on cable 2 before the
// lights, MIDI in on cable 2 reaches the app.
class EchoApp : public App {
public:
    void render(const AudioBlock&, AudioBlock&) override {}
    void draw(juce::Graphics&) override {}
    void midi(const ExternalMidi& m) override { std::lock_guard<std::mutex> hold(lock); heard.push_back(m); }
    unsigned midi_out(ExternalMidi* out, unsigned room) override {
        unsigned n = 0;
        while (n < room && sent < 40) { out[n++] = {{0x90, uint8_t(sent), 100}, 3, 0}; ++sent; }
        return n;
    }
    std::mutex lock;
    std::vector<ExternalMidi> heard;
    unsigned sent = 0;
};

void test_spi_cable() {
    auto owned = std::make_unique<FakeSpiDevice>(false, 0, "3:x0x92,60,100;4:x0xf8,0,0;5:0x90,68,100");
    FakeSpiDevice* device = owned.get();
    EchoApp app;
    Session session;
    app.attach(session);
    auto host = make_spi_host(app, session, std::move(owned));
    host->start();
    for (int n = 0; n < 4; ++n) host->leds.push({0x9f, uint8_t(71 + n), colour::white});
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    host->finish(std::chrono::milliseconds(300));
    const auto& seen = device->seen();
    CHECK(seen.external_messages == 40 && session.midi_out.load() == 40);
    CHECK(seen.external.size() == 40 && seen.external[0] == make(0x9, 0x90, 0, 100));
    CHECK(seen.external_at[spi::external_out_slots] > seen.external_at[0]); // 16 an exchange at most
    CHECK(seen.led_messages >= 4); // the lights still get through
    // In: what came on cable 2 reaches midi() on the MIDI thread (the runtime's job; here the host's queue).
    MidiIn message;
    unsigned external = 0, surface = 0;
    while (host->midi_in.pop(message)) (message.external ? external : surface) += 1;
    CHECK(external == 2 && surface == 1);
}

// ---------------------------------------------------------------- the app

struct Rig {
    std::string home;
    std::unique_ptr<app::MelodeeApp> melodee;
    Session session;
    AudioBlock in {}, out {};
    explicit Rig(const std::string& name, bool fresh = true) : home("build/test-midi/" + name) {
        if (fresh) std::filesystem::remove_all(home);
        std::filesystem::create_directories(home);
        melodee = std::make_unique<app::MelodeeApp>("build/test-samples", home, "build/test-no-modules");
        melodee->attach(session);
        melodee->audio_opened(AudioFormat {});
    }
    app::Studio& studio() { return melodee->studio(); }
    // A block rendered and its exchange's MIDI out taken, as the SPI host does.
    std::vector<ExternalMidi> block() {
        out.fill(0);
        melodee->render(in, out);
        std::vector<ExternalMidi> sent(spi::external_out_slots);
        sent.resize(melodee->midi_out(sent.data(), spi::external_out_slots));
        return sent;
    }
    std::vector<ExternalMidi> blocks(int count) {
        std::vector<ExternalMidi> all;
        for (int n = 0; n < count; ++n) { auto sent = block(); all.insert(all.end(), sent.begin(), sent.end()); }
        return all;
    }
    void pump() { Lights lights; melodee->lights(lights, std::chrono::steady_clock::now()); }
    void in_message(std::initializer_list<uint8_t> bytes, uint64_t ns = 0) {
        ExternalMidi m;
        for (uint8_t b : bytes) m.bytes[m.size++] = b;
        m.timestamp_ns = ns;
        melodee->midi(m);
    }
    void midi_track(unsigned t) {
        std::lock_guard<std::mutex> hold(studio().lock);
        studio().new_track(t, app::TrackKind::Midi);
        studio().select(t);
    }
};

unsigned count_of(const std::vector<ExternalMidi>& sent, uint8_t status, int a = -1) {
    unsigned n = 0;
    for (const auto& m : sent) n += m.bytes[0] == status && (a < 0 || m.bytes[1] == a);
    return n;
}

void test_out() {
    Rig rig("out");
    rig.midi_track(2); // channel 3
    rig.pump();
    rig.blocks(2);
    // A pad on the MIDI track: its note goes out with the very next exchange, on the track's channel.
    rig.melodee->audio_event(make_event(0x90, pad_note(0), 100));
    auto sent = rig.block();
    CHECK(count_of(sent, 0x92) == 1);
    rig.melodee->audio_event(make_event(0x80, pad_note(0), 0));
    CHECK(count_of(rig.block(), 0x82) == 1);
    // MIDI clock out: Start, then 24 pulses a quarter (120 BPM: 172 blocks a quarter).
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.config.sync_out = melodee::MidiSync::Clock;
        rig.studio().set_tempo(1200);
    }
    rig.pump();
    rig.blocks(2);
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().play(); }
    auto clocks = rig.blocks(350);
    CHECK(count_of(clocks, 0xfa) == 1);
    unsigned pulses = count_of(clocks, 0xf8);
    CHECK(pulses >= 46 && pulses <= 50);
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().stop(); }
    CHECK(count_of(rig.blocks(4), 0xfc) == 1);
    // MTC out: a full frame (a SysEx in pieces) at Play, then quarter frames, four a frame at 25 fps.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.config.sync_out = melodee::MidiSync::Mtc;
    }
    rig.pump();
    rig.blocks(2);
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().play(); }
    auto mtc = rig.blocks(345); // a second
    CHECK(count_of(mtc, 0xf0) == 1);
    unsigned quarters = count_of(mtc, 0xf1);
    CHECK(quarters >= 95 && quarters <= 101);
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().stop(); }
    rig.blocks(4);
    // Panic: All Sound Off, All Notes Off and bend centre, sixteen channels, 16 an exchange.
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().midi.panic(rig.studio()); }
    auto panic = rig.blocks(4);
    unsigned cc120 = 0, cc123 = 0, bends = 0;
    for (const auto& m : panic) {
        cc120 += (m.bytes[0] & 0xf0) == 0xb0 && m.bytes[1] == 120;
        cc123 += (m.bytes[0] & 0xf0) == 0xb0 && m.bytes[1] == 123;
        bends += (m.bytes[0] & 0xf0) == 0xe0 && m.bytes[1] == 0 && m.bytes[2] == 64;
    }
    CHECK(cc120 == 16 && cc123 == 16 && bends == 16);
    // A Schwung module's MIDI out, from another thread: out with the next exchange.
    const uint8_t from_module[8] {0x09, 0x95, 64, 90, 0x0b, 0xb5, 1, 33};
    std::thread([&] { CHECK(rig.studio().midi.module_send(from_module, 8) == 2); }).join();
    auto module_sent = rig.block();
    CHECK(count_of(module_sent, 0x95, 64) == 1 && count_of(module_sent, 0xb5, 1) == 1);
}

void test_in() {
    Rig rig("in");
    rig.midi_track(2); // channel 3, selected
    rig.pump();
    rig.blocks(2);
    // A note on channel 1 plays the selected MIDI track, which echoes it on its own channel.
    rig.in_message({0x90, 60, 90});
    auto sent = rig.blocks(2);
    CHECK(count_of(sent, 0x92, 60) == 1);
    rig.in_message({0x80, 60, 0});
    CHECK(count_of(rig.blocks(2), 0x82, 60) == 1);
    // SCALE KEYS on an In-Key track, in D major: C4 plays D4, D4 plays E4, C#4 nothing; the key's release ends
    // the note it played.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.scale_keys = true;
        rig.studio().project().root = 2;
        rig.studio().project().scale = 0;
        rig.studio().project().tracks[2].layout = melodee::PadLayout::Scale;
    }
    rig.in_message({0x90, 60, 90});
    rig.in_message({0x90, 61, 90});
    rig.in_message({0x90, 62, 90});
    sent = rig.blocks(2);
    CHECK(count_of(sent, 0x92, 62) == 1 && count_of(sent, 0x92, 64) == 1 && count_of(sent, 0x92, 60) == 0 && count_of(sent, 0x92, 61) == 0);
    rig.in_message({0x80, 60, 0});
    rig.in_message({0x80, 61, 0});
    rig.in_message({0x80, 62, 0});
    sent = rig.blocks(2);
    CHECK(count_of(sent, 0x82, 62) == 1 && count_of(sent, 0x82, 64) == 1 && count_of(sent, 0x82, 61) == 0);
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.scale_keys = false;
        rig.studio().project().root = 0;
    }
    // A CC is echoed as it came (no slot sends CC 20), re-channelled.
    rig.in_message({0xb0, 20, 77});
    CHECK(count_of(rig.blocks(2), 0xb2, 20) == 1);
    // The loop guard: a note on the track's own channel does not go out again.
    rig.in_message({0x92, 62, 90});
    CHECK(count_of(rig.blocks(2), 0x92, 62) == 0);
    rig.in_message({0x82, 62, 0});
    rig.blocks(2);
    // Remote: CC 102 on the Remote channel selects a track and goes no further.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.config.remote_channel = 16;
    }
    rig.in_message({0xbf, 102, 0});
    { std::lock_guard<std::mutex> hold(rig.studio().lock); CHECK(rig.studio().track() == 0); }
    rig.in_message({0xbf, 103, 5}); // pattern 6 on the selected track
    { std::lock_guard<std::mutex> hold(rig.studio().lock); CHECK(rig.studio().project().tracks[0].pattern == 5); }
    // The play and record CCs (melodee-sample's issue 7, a foot pedal): a press plays, or stops while playing; the
    // record CC is Rec's press; a pedal let go does nothing.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.config.play_cc = 85;
        rig.studio().midi.config.record_cc = 86;
    }
    auto playing = [&] {
        rig.blocks(8);
        rig.pump();
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        return rig.studio().playing();
    };
    auto recording = [&] { std::lock_guard<std::mutex> hold(rig.studio().lock); return rig.studio().sequencer().recording(); };
    rig.in_message({0xbf, 85, 127});
    CHECK(playing());
    rig.in_message({0xbf, 85, 0});
    CHECK(playing());
    rig.in_message({0xbf, 86, 127});
    CHECK(recording());
    rig.in_message({0xbf, 86, 0});
    CHECK(recording());
    rig.in_message({0xbf, 86, 127});
    CHECK(!recording());
    rig.in_message({0xbf, 85, 127});
    CHECK(!playing());
    // Program change launches that sequence (once turned on): one that keeps nothing is its column (the selected
    // track and those with notes there); one that keeps patterns puts each track on its own.
    rig.in_message({0xc0, 3});
    { std::lock_guard<std::mutex> hold(rig.studio().lock); CHECK(rig.studio().project().tracks[2].pattern == 0); rig.studio().midi.config.program_change = melodee::program_sequence; }
    rig.in_message({0xc0, 3});
    { std::lock_guard<std::mutex> hold(rig.studio().lock); CHECK(rig.studio().project().tracks[2].pattern == 0 && rig.studio().project().tracks[0].pattern == 3); }
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().project().tracks[2].in_scene[6] = 8; // sequence 7 keeps pattern 8 on track 3
    }
    rig.in_message({0xc0, 6});
    { std::lock_guard<std::mutex> hold(rig.studio().lock); CHECK(rig.studio().project().tracks[2].pattern == 7 && rig.studio().project().scene == 6); }
    // Thru (the kit selected: nothing echoed): what comes in goes out as it came.
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().midi.config.thru = true; }
    rig.in_message({0xb4, 7, 100});
    CHECK(count_of(rig.blocks(1), 0xb4, 7) == 1);
    // A track's own channel (its MIDI IN) plays it whichever is selected.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.config.thru = false;
        rig.studio().project().tracks[2].midi_channel = 9;
    }
    rig.in_message({0x98, 48, 70});
    CHECK(count_of(rig.blocks(2), 0x92, 48) == 1);
    rig.in_message({0x88, 48, 0});
    CHECK(count_of(rig.blocks(2), 0x82, 48) == 1);
    // melodee-midi over the control socket (App::command()): as if from the port; then Panic.
    CHECK(rig.melodee->command("melodee-midi 98 30 46").rfind("in=", 0) == 0);
    CHECK(rig.melodee->command("melodee-midi panic") == "panic");
    CHECK(rig.melodee->command("melodee-midi 30 zz").rfind("usage", 0) == 0);
    auto remote = rig.blocks(6);
    CHECK(count_of(remote, 0x92, 48) == 1);
    CHECK(rig.melodee->status().find("melodee_midi_panics=1") != std::string::npos);
}

// MIDI in recorded (guide/midi-and-sync.md): under Seq Record a key writes where it was heard, as long as it was held;
// on Step Edit's ENTRY it writes at the caret, which moves on once the keys go.
void test_recorded() {
    Rig rig("recorded");
    rig.midi_track(2);
    rig.pump();
    rig.blocks(2);
    auto& seq = rig.studio().sequencer();
    auto& studio = rig.studio();
    auto locked = [&](auto&& what) { std::lock_guard<std::mutex> hold(studio.lock); what(); };
    locked([&] {
        seq.workflow.count_in = false;
        seq.record(true); // from stopped: Play, at once
    });
    rig.blocks(8);
    rig.pump();
    locked([&] { CHECK(seq.recording() && studio.playing()); });
    rig.in_message({0x90, 60, 90});
    rig.blocks(40); // about 116 ms held
    rig.in_message({0x80, 60, 0});
    locked([&] {
        const auto& p = seq.pattern(2, seq.number(2));
        CHECK(p.events.size() == 1);
        if (!p.events.empty()) CHECK(p.events[0].key == 60 && p.events[0].velocity == 90 && p.events[0].length > 12);
        seq.record(false);
        studio.stop();
    });
    rig.blocks(2);
    // Not recording: played, not written.
    rig.in_message({0x90, 62, 90});
    rig.in_message({0x80, 62, 0});
    locked([&] {
        CHECK(seq.pattern(2, seq.number(2)).events.size() == 1);
        seq.clear_pattern(2, seq.number(2));
        seq.entry = true;
        seq.caret = 0;
    });
    // ENTRY: a chord at the caret; the caret moves once both keys go.
    rig.in_message({0x90, 64, 100});
    rig.in_message({0x90, 67, 100});
    rig.in_message({0x80, 64, 0});
    locked([&] { CHECK(seq.caret == 0); });
    rig.in_message({0x80, 67, 0});
    locked([&] {
        const auto& p = seq.pattern(2, seq.number(2));
        CHECK(seq.caret == seq.entry_length && p.events.size() == 2);
        for (const auto& e : p.events) CHECK(e.tick == 0);
        seq.entry = false;
    });
}

uint64_t now_ns() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

void test_sync_in() {
    Rig rig("sync");
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.config.sync_in = melodee::MidiSync::Clock;
    }
    rig.pump();
    rig.blocks(2);
    // Start, then pulses 20.833 ms apart: 120 BPM; the transport follows.
    uint64_t at = now_ns();
    rig.in_message({0xfa}, at);
    for (int pulse = 0; pulse < 48; ++pulse) {
        rig.in_message({0xf8}, at + uint64_t(pulse) * 20833333u);
        rig.blocks(1);
    }
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        CHECK(rig.studio().midi.following() && rig.studio().playing());
        unsigned tempo = rig.studio().midi.tempo_in();
        CHECK(tempo >= 1190 && tempo <= 1210);
    }
    rig.in_message({0xfc}, at + 49 * 20833333u);
    rig.blocks(2);
    { std::lock_guard<std::mutex> hold(rig.studio().lock); CHECK(!rig.studio().midi.following() && !rig.studio().playing()); }

    // MTC in at 25 fps: quarter frames 10 ms apart from 0:00:01:00; the song starts once two codes agree.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().midi.config.sync_in = melodee::MidiSync::Mtc;
    }
    rig.pump();
    uint64_t start = now_ns();
    unsigned frame = 25; // one second in
    for (int piece = 0; piece < 64; ++piece) {
        unsigned code = frame + unsigned(piece / 8) * 2, f = code % 25, s = code / 25 % 60;
        uint8_t nibble = 0;
        switch (piece % 8) {
        case 0: nibble = uint8_t(f & 15); break;
        case 1: nibble = uint8_t(f >> 4); break;
        case 2: nibble = uint8_t(s & 15); break;
        case 3: nibble = uint8_t(s >> 4); break;
        case 7: nibble = uint8_t(1 << 1); break; // 25 fps, hour 0
        default: nibble = 0; break;
        }
        rig.in_message({0xf1, uint8_t((piece % 8) << 4 | nibble)}, start + uint64_t(piece) * 10000000u);
        rig.blocks(1);
    }
    { std::lock_guard<std::mutex> hold(rig.studio().lock); CHECK(rig.studio().midi.following_mtc() && rig.studio().playing()); }
}

void test_sysex() {
    Rig rig("sysex");
    rig.midi_track(2);
    std::filesystem::create_directories(rig.home + "/SysEx");
    std::vector<uint8_t> file {0xf0, 0x41, 0x10, 0x16, 0x12, 0x00, 0x00, 0x00, 0x7f, 0xf7, 0x00, 0xf0, 0x43, 0x00, 0xf7};
    { std::ofstream out(rig.home + "/SysEx/JUNO.SYX", std::ios::binary); out.write(reinterpret_cast<const char*>(file.data()), std::streamsize(file.size())); }
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        auto files = rig.studio().midi.sysex_files(rig.studio());
        CHECK(files.size() == 1 && files[0] == "JUNO.SYX");
        std::strcpy(rig.studio().project().tracks[2].midi.sysex, "JUNO.SYX");
        rig.studio().midi.send_sysex(rig.studio(), 2);
    }
    rig.melodee->service();
    // A pad's note played meanwhile waits behind the SysEx: nothing lands inside it.
    rig.melodee->audio_event(make_event(0x90, pad_note(0), 100));
    std::vector<uint8_t> got;
    bool note_inside = false, open = false;
    for (int n = 0; n < 10; ++n)
        for (const auto& m : rig.block()) {
            bool piece = m.bytes[0] == 0xf0 || m.bytes[0] == 0xf7 || m.bytes[0] < 0x80; // a lone F7 ends one
            if (!piece && open) note_inside = true;
            if (piece) {
                for (unsigned k = 0; k < m.size; ++k) { got.push_back(m.bytes[k]); open = m.bytes[k] != 0xf7; }
            }
        }
    std::vector<uint8_t> wanted(file.begin(), file.begin() + 10);
    wanted.insert(wanted.end(), file.begin() + 11, file.end()); // the stray byte between them is left out
    CHECK(got == wanted && !note_inside);
    rig.melodee->service(); // the buffer it sent, freed
    CHECK(rig.melodee->status().find("melodee_midi_sysex=1/") != std::string::npos);
}

void test_saved() {
    {
        Rig rig("saved");
        rig.midi_track(2);
        {
            std::lock_guard<std::mutex> hold(rig.studio().lock);
            auto& midi = rig.studio().midi;
            midi.config.in_channel = 5;
            midi.config.sync_out = melodee::MidiSync::Mtc;
            midi.config.remote_channel = 16;
            midi.scale_keys = true;
            midi.track_out[0] = 7;
            CHECK(midi.out_channel(rig.studio(), 0) == 7);
            CHECK(midi.out_channel(rig.studio(), 1) == 1);  // AUTO: MIDI Config's out channel
            CHECK(midi.out_channel(rig.studio(), 2) == 3);  // a MIDI track: its DEVICE channel
            rig.studio().changed();
        }
        CHECK(rig.melodee->save_now().empty());
    }
    Rig again("saved", false);
    std::lock_guard<std::mutex> hold(again.studio().lock);
    const auto& midi = again.studio().midi;
    CHECK(midi.config.in_channel == 5 && midi.config.sync_out == melodee::MidiSync::Mtc && midi.config.remote_channel == 16);
    CHECK(midi.scale_keys);
    CHECK(midi.track_out[0] == 7 && midi.track_out[1] == 0);
    CHECK(midi.config.port == melodee::MidiPort::Usb && !midi.config.cv_out);
}

// ---------------------------------------------------------------- the screens, by hand

// The Move's controls as a hand uses them, through the app and its bindings table.
struct Hand {
    app::MelodeeApp& m;
    void cc(uint8_t number, uint8_t value) { m.surface(make_event(0xb0, number, value)); }
    void press(Button b) { cc(button_cc(b), 127); cc(button_cc(b), 0); }
    void down(Button b) { cc(button_cc(b), 127); }
    void up(Button b) { cc(button_cc(b), 0); }
    void wheel(int steps) { cc(main_knob_cc, uint8_t(steps & 0x7f)); }
    void knob(unsigned n, int steps) { cc(uint8_t(knob_first_cc + n), uint8_t(steps & 0x7f)); }
    void touch(unsigned n, bool on) { m.surface(make_event(on ? 0x90 : 0x80, uint8_t(n), on ? 127 : 0)); }
    void step(unsigned n) { m.surface(make_event(0x90, step_note(n), 127)); m.surface(make_event(0x80, step_note(n), 0)); }
    // Shift twice within 0.3 s locks it (as on the Move): a hand's presses come further apart.
    template <class Do> void shift(Do&& what) {
        std::this_thread::sleep_for(std::chrono::milliseconds(320));
        down(Button::Shift); what(); up(Button::Shift);
    }
};

// The screen as drawn, four times size, for a look beside docs/ui/midi.png.
void snap(app::MelodeeApp& m, const std::string& name) {
    juce::Image image(juce::Image::ARGB, screen_width, screen_height, true);
    {
        juce::Graphics g(image);
        g.fillAll(juce::Colours::black);
        g.setColour(juce::Colours::white);
        m.draw(g);
    }
    auto folder = juce::File::getCurrentWorkingDirectory().getChildFile("build/midi-previews");
    folder.createDirectory();
    ui::mockup::write_png(frame_image(pack(image), 4), folder.getChildFile(juce::String(name) + ".png"));
}

bool has(app::MelodeeApp& m, const std::string& text) { return m.status().find(text) != std::string::npos; }

void test_screens() {
    Rig rig("screens");
    Hand hand {*rig.melodee};
    auto& studio = rig.studio();
    rig.midi_track(2);
    rig.pump();
    CHECK(has(*rig.melodee, "page=midi-play") && has(*rig.melodee, "midi_page=1"));
    snap(*rig.melodee, "device");
    // Knob 1 on DEVICE: the channel.
    hand.knob(0, -1);
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().params[mt::Channel] == 2); }
    // Shift + the wheel: the next page, PROGRAM; knob 3 the program.
    hand.shift([&] { hand.wheel(1); });
    CHECK(has(*rig.melodee, "midi_page=2"));
    hand.knob(2, 12);
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().params[mt::Program] == 12); }
    std::this_thread::sleep_for(std::chrono::milliseconds(1700)); // the turned knob's moment passes
    snap(*rig.melodee, "program");
    // CC 1-8: knob 1 its value; Shift + knob 1 what it sends.
    hand.shift([&] { hand.wheel(1); });
    CHECK(has(*rig.melodee, "midi_page=3"));
    hand.knob(0, -10);
    hand.shift([&] { hand.knob(0, 1); });
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        CHECK(studio.current().params[mt::slot_value(0)] == 54 && studio.current().params[mt::slot_address(0)] == 75);
    }
    hand.shift([&] { hand.touch(0, true); snap(*rig.melodee, "slot-address"); hand.touch(0, false); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));
    snap(*rig.melodee, "cc");
    // Every page round: PADS to Drums, AUDIO's input, SYSEX.
    for (int n = 0; n < 4; ++n) hand.shift([&] { hand.wheel(1); });
    CHECK(has(*rig.melodee, "midi_page=7"));
    hand.knob(0, 1); // Drums
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        CHECK(studio.current().layout == melodee::PadLayout::Drums);
        studio.current().last_pad = 1;
    }
    hand.knob(1, 2); // A02: 37 + 2
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        CHECK(studio.current().midi.drum_note[1] == 39 && melodee::drum_key(studio.current(), 1) == 39); // what the pads play (Melodee's drum_key)
    }
    // A drum pad by its number in Drums' 4x4 banks (app/keys.h), in Rows as in Banks: the second row's first pad is 5.
    rig.melodee->surface(make_event(0x90, pad_note(8), 100));
    rig.melodee->surface(make_event(0x80, pad_note(8), 0));
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().last_pad == 4); studio.current().last_pad = 1; }
    // And on Banks: the left bank's second pad.
    app::set_pad_layout(app::PadLayout::Banks);
    rig.melodee->surface(make_event(0x90, pad_note(app::physical_pad(1, app::PadLayout::Banks)), 100));
    rig.melodee->surface(make_event(0x80, pad_note(app::physical_pad(1, app::PadLayout::Banks)), 0));
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().last_pad == 1); }
    rig.melodee->surface(make_event(0x90, pad_note(8), 100)); // Banks: the second row's first pad is logical 5
    rig.melodee->surface(make_event(0x80, pad_note(8), 0));
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().last_pad == 4); studio.current().last_pad = 1; }
    app::set_pad_layout(app::PadLayout::Rows);
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));
    snap(*rig.melodee, "pads");
    hand.shift([&] { hand.wheel(1); });
    for (int n = 0; n < 3; ++n) hand.knob(0, 1); // a choice a turn: NONE, L, R, L+R
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().params[mt::AudioIn] == mt::AudioRear); }
    rig.pump();
    hand.shift([&] { hand.wheel(1); });
    CHECK(has(*rig.melodee, "midi_page=9"));
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));
    snap(*rig.melodee, "sysex");
    // ARP and CHORD after the track's own pages, as every note track has them (note_pages.h): knob 1 each on,
    // ARP's knob 3 its rate.
    hand.shift([&] { hand.wheel(1); });
    CHECK(has(*rig.melodee, "midi_page=10"));
    { std::lock_guard<std::mutex> hold(studio.lock); studio.current().repeat = true; } // Note Repeat on: ARP on turns it off
    hand.knob(0, 1);
    hand.knob(2, -2);
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().arp && !studio.current().repeat && studio.current().arp_rate == 2); }
    // One rate: Shift + Step 11 shows ARP's, and leaves it on.
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().repeat_rate == 2); }
    hand.shift([&] { hand.step(10); });
    CHECK(has(*rig.melodee, "repeat_rate=2 ") && has(*rig.melodee, "repeat_style=2"));
    hand.press(Button::Back);
    CHECK(has(*rig.melodee, "midi_page=10"));
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().arp && !studio.current().repeat); }
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));
    snap(*rig.melodee, "arp");
    hand.shift([&] { hand.wheel(1); });
    CHECK(has(*rig.melodee, "midi_page=11"));
    hand.knob(0, 1);
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().chord); }
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));
    snap(*rig.melodee, "chord");
    hand.knob(0, -1);
    hand.shift([&] { hand.wheel(-1); });
    hand.knob(0, -1);
    hand.shift([&] { hand.wheel(-1); }); // SYSEX again, both off
    CHECK(has(*rig.melodee, "midi_page=9"));
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(!studio.current().arp && !studio.current().chord); }
    // INSTRUMENT, the last page (past ARP and CHORD): its row AUTO SAMPLE, the push opens the sheet, its check
    // listening at the track's INPUT (L+R, set above). Back stops the check, Back again leaves; the page back to SYSEX.
    hand.shift([&] { hand.wheel(1); hand.wheel(1); hand.wheel(1); });
    CHECK(has(*rig.melodee, "midi_page=12"));
    snap(*rig.melodee, "instrument");
    hand.press(Button::MainPush);
    CHECK(has(*rig.melodee, "page=auto-sample") && has(*rig.melodee, "auto_input=3"));
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.auto_sampler().plays_outside() && studio.auto_input() == int(melodee::InputSource::Rear)); }
    hand.press(Button::Back);
    CHECK(has(*rig.melodee, "page=auto-sample") && has(*rig.melodee, "auto_sheet=IDLE"));
    hand.press(Button::Back);
    CHECK(has(*rig.melodee, "page=midi-play") && has(*rig.melodee, "midi_page=12"));
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.auto_input() < 0); }
    hand.shift([&] { hand.wheel(-1); hand.wheel(-1); hand.wheel(-1); });
    CHECK(has(*rig.melodee, "midi_page=9"));
    // The wheel to the sound, push: Sounds; the wheel loads as it turns; Shift held: options.
    hand.wheel(1);
    hand.press(Button::MainPush);
    CHECK(has(*rig.melodee, "page=midi-sounds") && has(*rig.melodee, "sounds=1"));
    snap(*rig.melodee, "sounds");
    std::this_thread::sleep_for(std::chrono::milliseconds(320));
    hand.down(Button::Shift);
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    rig.pump();
    hand.up(Button::Shift);
    CHECK(has(*rig.melodee, "sounds_options=1"));
    snap(*rig.melodee, "sound-options");
    hand.press(Button::MainPush); // SAVE SOUND
    CHECK(has(*rig.melodee, "sounds=2") && has(*rig.melodee, "sounds_options=0"));
    CHECK(std::filesystem::exists(rig.home + "/Sounds/MIDI 3 1.mlds"));
    hand.wheel(-1); // MIDI OUT, loaded: the program back to none
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().params[mt::Program] == 0); }
    hand.wheel(1);  // MIDI 3 1, as saved
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.current().params[mt::Program] == 12); }
    hand.press(Button::Back);
    CHECK(has(*rig.melodee, "page=midi-play"));
    // Shift + track button 1 (track 1 of the bank): its options (move-projects'), MIDI IN 5.
    hand.shift([&] { hand.press(Button::Row1); });
    CHECK(has(*rig.melodee, "page=track-options") && has(*rig.melodee, "options_track=1 "));
    hand.wheel(2); // past COLOUR and NAME
    hand.press(Button::MainPush);
    hand.wheel(5);
    snap(*rig.melodee, "track-options");
    hand.press(Button::MainPush);
    hand.wheel(1); // MIDI OUT
    hand.press(Button::MainPush);
    hand.wheel(9);
    hand.press(Button::MainPush);
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        CHECK(studio.project().tracks[0].midi_channel == 5 && studio.midi.track_out[0] == 9 && studio.midi.out_channel(studio, 0) == 9);
    }
    hand.press(Button::Back); // the track that was selected stays so: its Play
    CHECK(has(*rig.melodee, "page=midi-play"));
    // Shift + Step 2: Setup (move-projects'); its MIDI row: MIDI Config. SYNC IN to CLOCK; PANIC.
    hand.shift([&] { hand.step(1); });
    CHECK(has(*rig.melodee, "page=setup"));
    hand.wheel(2); // PADS, LIGHTS, MIDI
    hand.press(Button::MainPush);
    CHECK(has(*rig.melodee, "page=midi-config"));
    snap(*rig.melodee, "config");
    hand.wheel(5); // SYNC IN
    hand.press(Button::MainPush);
    hand.wheel(1);
    snap(*rig.melodee, "config-edit");
    hand.press(Button::MainPush);
    { std::lock_guard<std::mutex> hold(studio.lock); CHECK(studio.midi.config.sync_in == melodee::MidiSync::Clock); }
    hand.wheel(20); // to the end: PANIC
    hand.press(Button::MainPush);
    rig.blocks(4);
    CHECK(has(*rig.melodee, "melodee_midi_panics=1") && has(*rig.melodee, "midi_panicked=1"));
    snap(*rig.melodee, "config-panic");
    hand.press(Button::Back); // the list again
    CHECK(has(*rig.melodee, "page=midi-config") && has(*rig.melodee, "midi_panicked=0"));
    hand.press(Button::Back); // back to Setup, then out
    CHECK(has(*rig.melodee, "page=setup"));
    hand.press(Button::Back);
    CHECK(has(*rig.melodee, "page=midi-play"));
    // Tempo while MIDI clock leads: the tempo heard.
    uint64_t at = now_ns();
    rig.in_message({0xfa}, at);
    for (int pulse = 0; pulse < 30; ++pulse) { rig.in_message({0xf8}, at + uint64_t(pulse) * 20833333u); rig.blocks(1); }
    hand.shift([&] { hand.step(4); });
    CHECK(has(*rig.melodee, "page=tempo"));
    snap(*rig.melodee, "tempo-ext");
}

// What the MIDI path adds to each block on the audio thread: after_render()
// (the engine's events, the queue, the rings) and take() (the next
// exchange's), idle and with the clock going out.
void test_cost() {
    Rig rig("cost");
    rig.pump();
    rig.blocks(4);
    auto& studio = rig.studio();
    auto& host = studio.host();
    std::array<ExternalMidi, 16> out {};
    auto per_block = [&](int blocks) {
        auto start = std::chrono::steady_clock::now();
        for (int n = 0; n < blocks; ++n) { studio.midi.after_render(host); studio.midi.take(out.data(), 16); }
        return double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()) / blocks;
    };
    double idle = per_block(100000);
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        studio.midi.config.sync_out = melodee::MidiSync::Clock;
    }
    rig.pump();
    { std::lock_guard<std::mutex> hold(studio.lock); studio.play(); }
    rig.blocks(2); // Play and Sync Out reach the engine
    CHECK(studio.playing());
    double busy = 0;
    unsigned before = studio.host().midi_dropped();
    for (int n = 0; n < 2000; ++n) { // the engine renders (and emits the clock); only the MIDI path is timed
        rig.out.fill(0);
        studio.host().render(rig.out.data(), audio_frames, 0.8f, rig.in.data());
        busy += per_block(1);
    }
    busy /= 2000;
    CHECK(studio.host().midi_dropped() == before);
    std::cout << "midi path a block: " << int(idle) << " ns idle, " << int(busy) << " ns with MIDI clock out\n";
    CHECK(idle < 5000 && busy < 20000);
}

// Setup (Shift + Step 2) is move-projects': once its screen is here, MIDI
// Config gives up its stand-in Trigger (src/app/screens/midi_config.cpp).
void test_setup_trigger() {
    bool setup = false, stand_in = false;
    for (const auto& entry : app::registered_screens()) {
        if (entry.id == "setup") setup = true;
        if (entry.id == "midi-config")
            for (const auto& when : entry.triggers) stand_in |= when.job == app::bindings::Job::Setup;
    }
    CHECK(!(setup && stand_in));
}

// ---------------------------------------------------------------- ARP and CHORD (app/note_fx.h)

// Where the effects' notes went, frame by frame.
struct FxHeard final : app::NoteFxOut {
    struct Note { uint64_t at; int key, velocity; bool live; };
    std::vector<Note> notes;
    std::array<int, 128> sounding {}; // each key's notes on, less those ended
    void fx_note(uint64_t at, uint8_t key, uint8_t velocity, bool live) override {
        notes.push_back({at, key, velocity, live});
        sounding[key] += velocity ? 1 : -1;
    }
    bool quiet() const { for (int n : sounding) if (n) return false; return true; }
    void fx_pressure(uint64_t, uint8_t, uint8_t, bool) override {}
    std::vector<Note> ons() const { std::vector<Note> v; for (const auto& n : notes) if (n.velocity) v.push_back(n); return v; }
    std::vector<Note> offs() const { std::vector<Note> v; for (const auto& n : notes) if (!n.velocity) v.push_back(n); return v; }
};

// The effects alone, blocks of 128 frames at 44.1 kHz and 120 BPM: an arp
// tick 229.6875 frames, an eighth (1/8, 48 ticks) 11025.
void test_note_fx_frames() {
    constexpr unsigned frames = 128;
    constexpr uint64_t eighth = 11025, gate = 6615; // 60% of it
    app::ArpClock clock;
    app::NoteFx fx;
    FxHeard heard;
    app::NoteFxSettings s;
    s.arp = true;
    s.mode = uint8_t(melodee::ArpMode::Up);
    s.rate = 2; // 1/8
    s.gate = 60;
    unsigned swing = 50;
    uint64_t at = 0;
    bool running = true, restart = true;
    // A block: the clock set, the effects begun, `during` (notes in), the arp run to its end, the clock on.
    auto block = [&](auto&& during) {
        clock.begin(at, frames, 1200, 44100.0, swing, running, restart);
        restart = false;
        fx.begin(clock, s, 2, heard);
        during(at);
        fx.run(at + frames);
        clock.finish();
        at += frames;
    };
    auto blocks = [&](int n) { for (int k = 0; k < n; ++k) block([](uint64_t) {}); };
    auto starts = [&](const std::vector<uint64_t>& want, const std::vector<int>& keys) {
        auto ons = heard.ons();
        bool right = ons.size() == want.size();
        for (size_t k = 0; right && k < want.size(); ++k) right = ons[k].at == want[k] && ons[k].key == keys[k] && !ons[k].live;
        return right;
    };
    // Playing from frame 0, two keys held from its first frame: Up, an eighth each, each ended at 60% of it.
    block([&](uint64_t now) { fx.note(now, 64, 100, false); fx.note(now, 60, 90, false); });
    blocks(400); // to 51328
    CHECK(starts({0, eighth, 2 * eighth, 3 * eighth, 4 * eighth}, {60, 64, 60, 64, 60}));
    auto offs = heard.offs();
    CHECK(offs.size() == 5 && offs[0].at == gate && offs[1].at == eighth + gate && offs[4].at == 4 * eighth + gate);
    CHECK(heard.ons().size() == 5 && heard.ons()[0].velocity == 90 && heard.ons()[1].velocity == 100);
    // Let go: no note more, the one sounding ends when it would have.
    heard.notes.clear();
    block([&](uint64_t now) { fx.note(now, 60, 0, false); fx.note(now, 64, 0, false); });
    blocks(200);
    CHECK(heard.ons().empty() && heard.offs().empty() && heard.quiet()); // the fifth ended at 50715, before
    // The project's swing (60): every second eighth 9.6 ticks late (2205 frames); Play starts the clock again.
    swing = 60;
    restart = true;
    const uint64_t played = at;
    heard.notes.clear();
    block([&](uint64_t now) { fx.note(now, 60, 100, false); });
    blocks(300);
    CHECK(starts({played, played + eighth + 2205, played + 2 * eighth, played + 3 * eighth + 2205}, {60, 60, 60, 60}));
    block([&](uint64_t now) { fx.note(now, 60, 0, false); });
    blocks(100);
    swing = 50;
    // Stopped, a first key mid-block starts the clock where it fell: its note at once, then an eighth on.
    running = false;
    heard.notes.clear();
    const uint64_t struck = at + 40;
    block([&](uint64_t now) { fx.note(now + 40, 62, 80, true); });
    blocks(200);
    CHECK(starts({struck, struck + eighth, struck + 2 * eighth}, {62, 62, 62}));
    // HOLD (latch): let go, it plays on; a key struck with none held starts afresh with that key alone.
    s.latch = true;
    heard.notes.clear();
    block([&](uint64_t now) { fx.note(now, 62, 0, true); });
    blocks(100);
    CHECK(heard.ons().size() == 1 && heard.ons()[0].key == 62); // still going
    heard.notes.clear();
    block([&](uint64_t now) { fx.note(now, 67, 80, true); fx.note(now, 67, 0, true); });
    blocks(200);
    auto latched = heard.ons();
    CHECK(latched.size() >= 2 && latched[0].key == 67 && latched[1].key == 67);
    // ARP off: what it plays ends at once, its keys go.
    s.arp = false;
    s.latch = false;
    block([](uint64_t) {});
    blocks(10);
    CHECK(heard.quiet() && !fx.active());
    // CHORD (C major, a triad): a note of the key stacks the key's thirds; one outside it the major triad above
    // itself. As it came: at once when played by hand.
    auto project = app::new_project();
    project->root = 0;
    project->scale = 0;
    auto& track = project->tracks[1];
    app::set_keys_mode(track, app::KeysMode::InKey, false);
    track.chord_type = 0;
    s.chord = true;
    s.key = app::chord_key(*project, track);
    heard.notes.clear();
    block([&](uint64_t now) { fx.note(now + 5, 62, 100, true); });
    auto chord = heard.ons();
    CHECK(chord.size() == 3 && chord[0].key == 62 && chord[1].key == 65 && chord[2].key == 69 && chord[0].live && chord[0].at == at - frames + 5);
    block([&](uint64_t now) { fx.note(now, 62, 0, true); fx.note(now, 61, 100, true); fx.note(now, 61, 0, true); });
    CHECK(heard.offs().size() == 6 && heard.ons().size() == 6 && heard.ons()[3].key == 61 && heard.ons()[4].key == 65 && heard.ons()[5].key == 68);
    // CHORD's HOLD: a chord let go sounds on until the next note.
    s.hold = true;
    heard.notes.clear();
    block([&](uint64_t now) { fx.note(now, 60, 100, true); fx.note(now, 60, 0, true); });
    CHECK(heard.ons().size() == 3 && heard.offs().empty());
    block([&](uint64_t now) { fx.note(now, 64, 100, true); });
    CHECK(heard.offs().size() == 3 && heard.ons().size() == 6 && heard.ons()[3].key == 64);
    block([&](uint64_t now) { fx.note(now, 64, 0, true); });
    s.hold = false;
    block([](uint64_t) {}); // HOLD off: the chord kept ends
    CHECK(heard.offs().size() == 6);
    // CHORD then ARP: one key, its chord arpeggiated.
    s.arp = true;
    running = true;
    restart = true;
    heard.notes.clear();
    const uint64_t from = at;
    block([&](uint64_t now) { fx.note(now, 60, 100, false); });
    blocks(300);
    CHECK(starts({from, from + eighth, from + 2 * eighth, from + 3 * eighth}, {60, 64, 67, 60}));
    // Muted (or soloed out): it steps on, nothing sounds.
    s.heard = false;
    heard.notes.clear();
    blocks(200);
    CHECK(heard.ons().empty());
    s.heard = true;
    block([&](uint64_t now) { fx.note(now, 60, 0, false); });
    blocks(100);
    CHECK(heard.quiet()); // every note it started, ended
    // Off: a note goes on as it came.
    s = {};
    block([&](uint64_t now) { CHECK(!fx.note(now, 60, 100, false) && !fx.note(now, 60, 0, false)); });
}

// The clock as the studio keeps it for the tracks, and a MIDI track's notes
// as they go out (the block they go out with): 120 BPM, blocks of 128
// frames, an eighth 86.1 blocks.
void test_note_fx() {
    Rig rig("note-fx");
    rig.midi_track(2); // channel 3
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        auto& project = rig.studio().project();
        project.root = 0;
        project.scale = 0; // C major
        project.swing = 50;
        rig.studio().set_tempo(1200);
        rig.studio().set_keys(2, app::KeysMode::InKey, false);
        project.tracks[2].chord = true;
        project.tracks[2].chord_type = 0; // a triad of the key
        rig.studio().changed_playing(2);
    }
    rig.pump();
    rig.blocks(2);
    // CHORD: a note in (on channel 1 the selected track's) goes out as its chord on the track's channel, and ends so.
    rig.in_message({0x90, 60, 90});
    auto sent = rig.blocks(2);
    CHECK(count_of(sent, 0x92) == 3 && count_of(sent, 0x92, 60) == 1 && count_of(sent, 0x92, 64) == 1 && count_of(sent, 0x92, 67) == 1);
    rig.in_message({0x80, 60, 0});
    sent = rig.blocks(2);
    CHECK(count_of(sent, 0x82) == 3 && count_of(sent, 0x82, 64) == 1 && count_of(sent, 0x82, 67) == 1);
    // A pad: its own note to the effects, stacked once (not the pads' chord stacked again).
    std::array<int, app::most_keys> chord {};
    unsigned notes = 0;
    int low = 0, third = 0;
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        const auto& project = rig.studio().project();
        const auto& track = project.tracks[2];
        low = app::pad_notes(project, track, 0, 0, false).keys[0];
        third = app::pad_notes(project, track, 2, 0, false).keys[0];
        notes = app::chord_keys(app::chord_key(project, track), low, chord);
    }
    rig.melodee->audio_event(make_event(0x90, pad_note(0), 100));
    sent = rig.blocks(2);
    CHECK(notes == 3 && count_of(sent, 0x92) == notes && low < third);
    for (unsigned k = 0; k < notes; ++k) CHECK(count_of(sent, 0x92, chord[k]) == 1);
    rig.melodee->audio_event(make_event(0x80, pad_note(0), 0));
    CHECK(count_of(rig.blocks(2), 0x82) == notes);
    // ARP, Up, 1/8, gate 60%.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        auto& track = rig.studio().project().tracks[2];
        track.chord = false;
        track.arp = true;
        track.arp_mode = uint8_t(melodee::ArpMode::Up);
        track.arp_rate = 2;
        track.arp_gate = 60;
        track.arp_octaves = 1;
        rig.studio().send_arp(2);
    }
    rig.pump();
    rig.blocks(2);
    struct Out { int block; uint8_t status, key; };
    std::vector<Out> heard;
    int clock = 0;
    auto run = [&](int count) {
        for (int k = 0; k < count; ++k, ++clock)
            for (const auto& m : rig.block()) if ((m.bytes[0] & 0xe0) == 0x80) heard.push_back({clock, m.bytes[0], m.bytes[1]});
    };
    auto of = [&](uint8_t status) { std::vector<Out> v; for (const auto& o : heard) if (o.status == status) v.push_back(o); return v; };
    // Note k an eighth (11025 frames) k times after the first: that many blocks of 128 on, or one more.
    auto on_time = [](int first, int block, int k) { int d = block - first, e = k * 11025 / 128; return d == e || d == e + 1; };
    auto in_time = [&](const std::vector<Out>& on, const std::vector<Out>& off, std::initializer_list<int> keys) {
        bool right = on.size() == keys.size() && off.size() == keys.size();
        int k = 0;
        for (int key : keys) {
            if (!right) break;
            const int held = off[size_t(k)].block - on[size_t(k)].block; // 6615 frames: 51.7 blocks
            right = on[size_t(k)].key == key && on_time(on[0].block, on[size_t(k)].block, k) && off[size_t(k)].key == key && (held == 51 || held == 52);
            ++k;
        }
        return right;
    };
    // Stopped, two pads held: the first note at once, the two in turn an eighth apart; none more once let go.
    rig.melodee->audio_event(make_event(0x90, pad_note(0), 100));
    rig.melodee->audio_event(make_event(0x90, pad_note(2), 100));
    run(300);
    rig.melodee->audio_event(make_event(0x80, pad_note(0), 0));
    rig.melodee->audio_event(make_event(0x80, pad_note(2), 0));
    run(100);
    auto on = of(0x92), off = of(0x82);
    CHECK(!on.empty() && on[0].block <= 1);
    CHECK(in_time(on, off, {low, third, low, third}));
    CHECK(heard.size() == 8); // nothing else went out: not the pads' own notes
    // Steps: the arp takes a step's notes as it takes a pad's, on the clock Play starts. Two notes half a bar long
    // play four eighths from the bar's first frame, then nothing until the bar comes round.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        auto& seqr = rig.studio().sequencer();
        auto& p = seqr.pattern(2, 0);
        p.length = seqr.bar_ticks();
        p.free = false;
        p.events.clear();
        for (uint8_t key : {64, 60}) {
            melodee::Event e;
            e.key = key;
            e.length = seqr.bar_ticks() / 2;
            p.events.push_back(e);
        }
        seqr.sync(2, 0);
    }
    rig.pump();
    rig.blocks(2);
    heard.clear();
    clock = 0;
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().play(); }
    run(400);
    { std::lock_guard<std::mutex> hold(rig.studio().lock); rig.studio().stop(); }
    run(8);
    on = of(0x92);
    off = of(0x82);
    CHECK(!on.empty() && on[0].block <= 1);
    CHECK(in_time(on, off, {60, 64, 60, 64}));
    // The track's channel is where they go: channel 5 now.
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().project().tracks[2].params[mt::Channel] = 5;
        rig.studio().send({melodee::Command::Type::Param, 2, 0, uint16_t(mt::Channel), 5});
    }
    rig.pump();
    rig.blocks(2);
    heard.clear();
    rig.in_message({0x90, 62, 90});
    run(100);
    rig.in_message({0x80, 62, 0});
    run(100);
    auto count = [&](uint8_t status, int key) { unsigned n = 0; for (const auto& o : heard) n += o.status == status && (key < 0 || o.key == key); return n; };
    CHECK(count(0x94, 62) == 2 && count(0x84, 62) == 2 && count(0x92, -1) == 0);
    // Seq Record writes the notes played, not what the arp makes of them (a keygroup's arp writes its own notes).
    auto& seq = rig.studio().sequencer();
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        seq.clear_pattern(2, seq.number(2));
        seq.workflow.count_in = false;
        seq.record(true); // from stopped: Play, at once
    }
    rig.blocks(40);
    rig.pump();
    rig.in_message({0x90, 65, 90});
    rig.blocks(200); // 25600 frames: 1114 ticks
    rig.in_message({0x80, 65, 0});
    rig.blocks(4);
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        const auto& written = seq.pattern(2, seq.number(2)).events;
        CHECK(seq.recording() && written.size() == 1);
        if (!written.empty()) CHECK(written[0].key == 65 && written[0].length > 960);
        seq.record(false);
        rig.studio().stop();
    }
    rig.blocks(4);
}

// Play with a count-in (Seq Record's from stopped): a MIDI track's arp counts
// from the take's first tick, as a keygroup's does (engine_host.cpp tick()).
// In 5/8 the bar is no whole number of quarters: a quarter-note arp held
// through it plays on that tick, not a quarter from the count-in's start.
void test_note_fx_count_in() {
    Rig rig("note-fx-count-in");
    rig.midi_track(2); // channel 3
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        auto& project = rig.studio().project();
        project.swing = 50;
        rig.studio().set_tempo(1200);
        rig.studio().sequencer().set_signature(10 - int(project.signature)); // 5/8: 240 arp ticks
        CHECK(project.time_signature().beats == 5 && project.time_signature().unit == 8);
        auto& track = project.tracks[2];
        track.arp = true;
        track.arp_mode = uint8_t(melodee::ArpMode::Up);
        track.arp_rate = 0; // 1/4: 96 ticks, 22050 frames
        track.arp_gate = 50;
        track.arp_octaves = 1;
        rig.studio().send_arp(2);
    }
    rig.pump();
    rig.blocks(2);
    rig.in_message({0x90, 60, 90}); // held from before Play
    rig.blocks(10);
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().send({melodee::Command::Type::Play, 1}); // a bar's count-in first
    }
    std::vector<int> ons;
    for (int b = 0; b < 700; ++b)
        for (const auto& m : rig.block()) if (m.bytes[0] == 0x92) ons.push_back(b);
    // From Play's block: the count-in's quarters (0, 96 and 192 ticks), the take's first (240: 55125 frames, block
    // 430) and a quarter on (336: block 602), not 288 and 384 (blocks 516 and 688).
    const bool right = ons.size() == 5 && ons[0] == 0 && ons[1] == 172 && ons[2] == 344 && ons[3] == 430 && ons[4] == 602;
    CHECK(right);
    if (!right) {
        std::cerr << "  the arp's notes in blocks:";
        for (int b : ons) std::cerr << ' ' << b;
        std::cerr << '\n';
    }
    rig.in_message({0x80, 60, 0});
    {
        std::lock_guard<std::mutex> hold(rig.studio().lock);
        rig.studio().stop();
    }
    rig.blocks(4);
}

// A module track: its notes reach the module as the effects make them (the
// stand-in module logs each note on and off it is sent).
void test_note_fx_module() {
    const std::string home = "build/test-midi/note-fx-module";
    std::filesystem::remove_all(home);
    std::filesystem::create_directories(home + "/Projects");
    app::MelodeeApp melodee("build/test-samples", home, "build/test-modules");
    Session session;
    melodee.attach(session);
    melodee.audio_opened(AudioFormat {});
    CHECK(melodee.restore_now().empty());
    auto& studio = melodee.studio();
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        studio.select(1); // a new project's synth track
    }
    CHECK(melodee.load_module_now("fake").empty());
    AudioBlock in {}, out {};
    auto render = [&](int count) { for (int k = 0; k < count; ++k) { out.fill(0); melodee.render(in, out); } };
    // The module's answer, asked as the screen asks (the audio thread answers between renders).
    auto heard = [&] {
        auto asked = std::async(std::launch::async, [&] { return melodee.ask_module("heard"); });
        while (asked.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) render(1);
        return asked.get();
    };
    auto forget = [&] {
        {
            std::lock_guard<std::mutex> hold(studio.lock);
            studio.module_track(1)->player.set("heard", "");
        }
        render(2);
    };
    render(4);
    std::array<int, app::most_keys> chord {};
    unsigned notes = 0;
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        auto& project = studio.project();
        project.root = 0;
        project.scale = 0;
        project.swing = 50;
        studio.set_tempo(1200);
        studio.set_keys(1, app::KeysMode::InKey, false);
        auto& track = project.tracks[1];
        track.chord = true;
        track.chord_type = 0;
        studio.changed_playing(1);
        notes = app::chord_keys(app::chord_key(project, track), app::pad_notes(project, track, 0, 0, false).keys[0], chord);
    }
    render(2);
    // CHORD: a pad's chord, as it sounds on a keygroup, made of the pad's own note on its way into the module.
    forget();
    melodee.audio_event(make_event(0x90, pad_note(0), 100));
    render(4);
    melodee.audio_event(make_event(0x80, pad_note(0), 0));
    render(4);
    std::string want;
    for (unsigned k = 0; k < notes; ++k) want += (k ? " +" : "+") + std::to_string(chord[k]);
    for (unsigned k = 0; k < notes; ++k) want += " -" + std::to_string(chord[k]);
    CHECK(notes == 3 && heard() == want);
    // ARP on its steps: two notes half a bar long, Up, 1/8 from Play: four eighths, each ended before the next.
    {
        std::lock_guard<std::mutex> hold(studio.lock);
        auto& track = studio.project().tracks[1];
        track.chord = false;
        track.arp = true;
        track.arp_mode = uint8_t(melodee::ArpMode::Up);
        track.arp_rate = 2;
        track.arp_gate = 60;
        studio.send_arp(1);
        auto& seqr = studio.sequencer();
        auto& p = seqr.pattern(1, 0);
        p.length = seqr.bar_ticks();
        p.free = false;
        p.events.clear();
        for (uint8_t key : {64, 60}) {
            melodee::Event e;
            e.key = key;
            e.length = seqr.bar_ticks() / 2;
            p.events.push_back(e);
        }
        seqr.sync(1, 0);
    }
    render(2);
    forget();
    { std::lock_guard<std::mutex> hold(studio.lock); studio.play(); }
    render(400);
    { std::lock_guard<std::mutex> hold(studio.lock); studio.stop(); }
    render(4);
    CHECK(heard() == "+60 -60 +64 -64 +60 -60 +64 -64");
}

} // namespace

int main() {
    std::filesystem::create_directories("build/test-midi");
    std::filesystem::create_directories("build/test-samples");
    std::filesystem::create_directories("build/test-no-modules");
    test_packets();
    test_spi_cable();
    test_out();
    test_in();
    test_recorded();
    test_sync_in();
    test_sysex();
    test_saved();
    test_screens();
    test_setup_trigger();
    test_note_fx_frames();
    test_note_fx();
    test_note_fx_count_in();
    test_note_fx_module();
    test_cost();
    std::cout << "midi-tests: " << checks - failures << '/' << checks << " checks passed\n";
    return failures ? 1 : 0;
}
