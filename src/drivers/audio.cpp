// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// sample-base's audio driver on Ableton Move (drivers/link.h): the run is the Move's SPI cycle, as
// melodee-move's own runtime runs it (src/move/spi_host.cpp), in the order that gives a pad the shortest way
// to the speaker:
//
//   MIDI out and lights -> exchange (blocks ~2.9 ms) -> screen chunk asked for -> controls to the app on this
//   thread (move_now(): a pad's note into this block) and on to the MIDI thread, MIDI in too -> render() -> audio out
//
// A pad that can only play a note sounds in the block rendered right after it was read, as on melodee-move's own
// app (its App::audio_event()); the MIDI thread still gets it and does the rest (melodee-sample's
// melodee/move/direct_pads.cpp).
#include "drivers/audio.h"
#include "schwung/module_host.h"
#include "drivers/link.h"
#include "hooks/voice.h"
#include "move/memory.h"
#include "move/power.h"
#include "move/realtime.h"
#include "move/spi_device.h"
#include "move/spi_protocol.h"
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <stdexcept>

namespace {

constexpr unsigned fade_in_blocks = 32;          // ~90 ms, so the start makes no click
constexpr uint64_t block_ns = 2902494;           // 128 frames at 44.1 kHz
constexpr uint64_t late_after_ns = block_ns + 400000;
constexpr unsigned failures_before_giving_up = 100;

uint64_t monotonic_ns() {
    timespec t {};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1'000'000'000ull + uint64_t(t.tv_nsec);
}

// Move's own audio priority, on the core its SPI interrupts are pinned to; else the tool's helper gives it
// (melodee-move's src/boot/heal.c), as melodee-move's runtime does.
void become_realtime() {
    cpu_set_t cores;
    CPU_ZERO(&cores);
    CPU_SET(3, &cores);
    if (sysconf(_SC_NPROCESSORS_ONLN) > 3) pthread_setaffinity_np(pthread_self(), sizeof cores, &cores);
    sched_param priority {};
    priority.sched_priority = 70;
    bool realtime = pthread_setschedparam(pthread_self(), SCHED_FIFO, &priority) == 0;
    pthread_setname_np(pthread_self(), "melodee-spi");
    if (!realtime) {
        std::string why;
        realtime = move::realtime_by_helper(why);
        if (!realtime) std::cerr << "melodee: the audio thread is not realtime (" << why << "); expect an occasional late block\n";
    }
}

std::unique_ptr<move::SpiDevice> open_device(const std::string& name) {
    if (name.rfind("simulated", 0) == 0) { // simulated[:SCRIPT]: the build image and the tests
        const std::string script = name.size() > 10 ? name.substr(10) : std::string();
        return std::make_unique<move::FakeSpiDevice>(true, 0, script);
    }
    return move::open_move_device();
}

} // namespace

bool AudioFormat::valid() const { return rate == audio_rate && periods >= audio_min_periods && periods <= audio_max_periods; }

// The Move takes one format: 44.1 kHz, a 128-frame block in each exchange.
AudioDevice::AudioDevice(const std::string& output, const std::string&, AudioFormat format, SpeakerHold*) {
    if (format.rate != audio_rate) throw std::runtime_error("the Move plays at 44100 Hz only");
    opened = AudioFormat {audio_rate, 1};
    device_name = output.rfind("simulated", 0) == 0 ? output : "move";
    static const bool locked = [] { // once: what the audio thread touches never waits for the card (move/memory.h)
        const std::string how = move::lock_memory();
        if (how != "onfault" && how != "all") std::cerr << "melodee: " << how << '\n';
        return true;
    }();
    (void)locked;
}

AudioDevice::~AudioDevice() = default;

std::string AudioDevice::devices_json() { return "[{\"name\":\"move\",\"driver\":\"ablspi\",\"rate\":44100,\"frames\":128}]"; }

void AudioDevice::run(std::atomic<bool>& running, std::atomic<bool>& failed, AudioStats& stats, Render render, void* context,
                      const std::atomic<bool>* reopen) {
    auto& link = move_link::Link::get();
    std::unique_ptr<move::SpiDevice> device;
    try { device = open_device(device_name); }
    catch (const std::exception& error) {
        std::cerr << "melodee: " << error.what() << '\n';
        failed.store(true); running.store(false);
        return;
    }
    stats.rate.store(audio_rate); stats.periods.store(opened.periods);
    move::prefault_stack();
    become_realtime();
    uint8_t* page = device->page();
    { // A MIDI system reset on the controls' cable ends the surface's power-on light show.
        const uint32_t reset = 0xff00u | 0x0fu;
        move::spi::write_midi_out(page, &reset, 1);
        device->transfer();
        move::spi::write_midi_out(page, nullptr, 0);
    }
    link.cycling.store(true);

    std::array<move::spi::MidiIn, move::spi::midi_in_slots> events;
    std::array<uint32_t, move::spi::midi_out_slots> packets {};
    AudioBlock input {}, output {};
    move::spi::Dither dither;
    move::spi::DisplayServer screen;
    move::Frame newest {};
    unsigned failures = 0, faded = 0;
    uint64_t last_transfer = 0;

    while (running.load(std::memory_order_relaxed) && !(reopen && reopen->load(std::memory_order_relaxed))) {
        // MIDI out first (cable 2: USB-A and USB-C), then lights, 20 a cycle in all, on the controls' channel 1.
        unsigned count = 0;
        move_link::ExternalMidi out;
        while (count < move::spi::external_out_slots && link.external_out.pop(out))
            if (uint32_t packet = move::spi::usb_midi_out_packet(move::spi::cable_external, out.bytes.data(), out.size)) packets[count++] = packet;
        const unsigned own_count = count;
        auto modules_out = [&](move::SpscRing<move_link::ExternalMidi, 256>& modules) { // Schwung modules' (midi_send_external)
            while (count < move::spi::external_out_slots && modules.pop(out))
                if (uint32_t packet = move::spi::usb_midi_out_packet(move::spi::cable_external, out.bytes.data(), out.size)) packets[count++] = packet;
        };
        for (auto& modules : link.module_out) modules_out(modules);
        modules_out(link.module_other_out);
        link.module_sent.fetch_add(count - own_count, std::memory_order_relaxed);
        const unsigned midi_count = count;
        std::array<uint8_t, 3> led;
        while (count < move::spi::midi_out_slots && link.leds.pop(led)) {
            uint32_t packet;
            if (led[0] >= 0x80 && led[0] < 0xf0) {
                const uint8_t bytes[3] {uint8_t(led[0] & 0xf0), led[1], led[2]};
                packet = move::spi::usb_midi_packet(move::spi::cable_controls, bytes, 3);
            } else {
                packet = move::spi::usb_midi_out_packet(move::spi::cable_controls, led.data(), led[0] == 0xf7 ? 1 : 3);
            }
            if (packet) packets[count++] = packet;
        }
        move::spi::write_midi_out(page, packets.data(), count);
        link.external_sent.fetch_add(midi_count, std::memory_order_relaxed);
        link.leds_sent.fetch_add(count - midi_count, std::memory_order_relaxed);

        if (!device->transfer()) {
            if (++failures > failures_before_giving_up) break;
            continue;
        }
        failures = 0;
        const uint64_t began = monotonic_ns();
        if (last_transfer && began - last_transfer > late_after_ns) stats.xruns.fetch_add(1, std::memory_order_relaxed);
        last_transfer = began;

        // The screen chunk the XMOS asked for, from one latched picture.
        if (link.screen.take()) newest = link.screen.front();
        if (screen.serve(page, [&] { return newest; }) == move::spi::display_chunks) link.frames_served.fetch_add(1, std::memory_order_relaxed);

        // The controls and external MIDI to the MIDI thread.
        unsigned skipped = 0;
        const unsigned received = move::spi::read_midi_in(page, events, skipped);
        bool arrived = false;
        for (unsigned n = 0; n < received; ++n) {
            const auto& e = events[n];
            if (e.cable == move::spi::cable_controls) {
                const MoveInput in = decode_move(e.bytes.data(), e.size, began);
                if (in.kind == MoveInput::Kind::None) continue;
                move_now(in); // the app in this cycle: a pad sounds in the block rendered below (App::move_now())
                if (link.controls.push(in)) arrived = true;
                else link.dropped_in.fetch_add(1, std::memory_order_relaxed);
            } else if (e.cable == move::spi::cable_external) {
                move_link::ExternalMidi m;
                m.bytes = e.bytes; m.size = e.size; m.timestamp_ns = began;
                if (link.external_in.push(m)) arrived = true;
                else link.dropped_in.fetch_add(1, std::memory_order_relaxed);
            } else if (e.cable == move::spi::cable_power && e.bytes[0] == move::power::report_status) { // drivers/power_button.cpp
                if (!link.power_in.push({e.bytes[1], e.bytes[2]})) link.dropped_in.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (received || skipped) move::spi::clear_midi_in(page);
        if (arrived) link.wake_midi();

        // Render, and send it with the next exchange. The input also where a Schwung module reads it (its mapped
        // page: an effect or a synth that takes the line in or the microphone), before any module renders.
        move::spi::read_audio_in(page, input);
        schwung::module_input(input);
        output.fill(0);
        render(context, input, output);
        if (faded < fade_in_blocks) {
            for (auto& sample : output) sample = int32_t(int64_t(sample) * faded / fade_in_blocks);
            ++faded;
        }
        move_speech().mix(output); // Schwung's screen reader, while it speaks (hooks/voice.cpp)
        move::spi::write_audio_out(page, output, dither);

        int32_t in_peak = 0, out_peak = 0;
        bool sounding = false;
        for (unsigned n = 0; n < input.size(); ++n) {
            in_peak = std::max(in_peak, input[n] == INT32_MIN ? INT32_MAX : std::abs(input[n]));
            out_peak = std::max(out_peak, output[n] == INT32_MIN ? INT32_MAX : std::abs(output[n]));
            sounding = sounding || output[n];
        }
        stats.frames.fetch_add(audio_frames, std::memory_order_relaxed);
        stats.capture_frames.fetch_add(audio_frames, std::memory_order_relaxed);
        if (sounding) stats.sounding_blocks.fetch_add(1, std::memory_order_relaxed);
        stats.input_peak.store(float(in_peak) / 2147483648.0f, std::memory_order_relaxed);
        stats.peak.store(float(out_peak) / 2147483648.0f, std::memory_order_relaxed);
        stats.capture_active.store(true, std::memory_order_relaxed);
    }
    link.cycling.store(false);
    if (failures > failures_before_giving_up) {
        std::cerr << "melodee: the Move's device stopped answering\n";
        failed.store(true); running.store(false);
        return;
    }
    // Silence and no lights in the last exchange.
    std::fill(page, page + move::spi::in_midi, uint8_t(0));
    device->transfer();
}
