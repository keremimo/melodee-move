// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include "move/display.h"
#include "move/queues.h"
#include "surface/midi.h"
#include "surface/move_surface.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace move {
class SpiDevice;
}

// melodee-sample on the Move (docs/ONE_MELODEE.md): the Move's drivers behind sample-base's headers. One
// thread owns /dev/ablspi0.0 and runs its whole cycle: sample-base's audio thread (drivers/audio.cpp here,
// AudioDevice::run()), as melodee-move's own runtime runs it (src/move/spi_host.cpp). What the cycle carries
// besides the audio goes to and from the other drivers through this link:
//
//   the Move's controls       cycle -> MIDI thread (HardwareMidi::read_move())
//   external MIDI in          cycle -> MIDI thread (HardwareMidi::read(), the port move:usb, cable 2)
//   external MIDI out         MIDI thread -> cycle (HardwareMidi::send())
//   lights                    MIDI thread -> cycle (HardwareMidi::send_surface(): the MPC's lights, on the Move's)
//   the screen                screen thread -> cycle (Display::present(), a 1024-byte frame, latched per screen)
//   the power key             cycle -> control thread (PowerButton::poll(): the XMOS's reports, cable 14), and the
//                             app's answer control thread -> MIDI thread (answer_wanted) -> cycle, whole, among the
//                             lights (drivers/power_button.cpp)
//
// Each queue has one producer and one consumer, and none ever waits.
namespace move_link {

struct ExternalMidi {
    std::array<uint8_t, 3> bytes {};
    uint8_t size = 0;
    uint64_t timestamp_ns = 0;
};

struct Link {
    static Link& get();

    // The device the cycle uses: "move" (/dev/ablspi0.0), or "simulated[:SCRIPT]" (melodee-move's FakeSpiDevice:
    // the build image's runs and the tests), from sample-base's --audio-output.
    std::string device = "move";

    move::SpscRing<MoveInput, 1024> controls;        // cycle -> MIDI thread
    move::SpscRing<ExternalMidi, 512> external_in;   // cycle -> MIDI thread
    move::SpscRing<ExternalMidi, 512> external_out;  // MIDI thread -> cycle
    // Schwung modules' MIDI out (src/hooks/schwung_modules.cpp, midi_send_external), on cable 2 with Melodee's own:
    // a queue for each thread that plays modules (the audio thread, its render workers: each its own, never waiting),
    // and one for any other thread (one at a time, the hook's lock).
    static constexpr unsigned module_threads = 8;
    std::array<move::SpscRing<ExternalMidi, 256>, module_threads> module_out; // a playing thread -> cycle
    std::atomic<unsigned> module_out_taken {0};                                 // queues handed to playing threads
    move::SpscRing<ExternalMidi, 256> module_other_out;                         // a module's own thread -> cycle
    std::atomic<uint64_t> module_queued {0}, module_sent {0}, module_dropped {0}; // queued: by the modules, sent: by the cycle
    move::SpscRing<std::array<uint8_t, 3>, 1024> leds; // MIDI thread -> cycle: a light (note or CC, channel 16), or a piece of an LED SysEx
    move::TripleBuffer<move::Frame> screen;          // screen thread -> cycle
    move::SpscRing<std::array<uint8_t, 2>, 64> power_in; // cycle -> control thread: the XMOS's state flags and charge
    std::atomic<uint8_t> answer_wanted {0};          // control thread -> MIDI thread: 1 no, 2 yes, to the XMOS
    std::atomic<uint32_t> answered_no {0}, answered_yes {0}; // answers put among the lights, whole
    std::atomic<uint64_t> frames_served {0}, leds_sent {0}, external_sent {0}, dropped_in {0};
    std::atomic<bool> cycling {false};         // the cycle runs

    // The MIDI thread's wake: the cycle writes it when something came in for that thread (an eventfd).
    int wake_fd() const { return wake; }
    void wake_midi();

private:
    Link();
    int wake = -1;
};

} // namespace move_link
