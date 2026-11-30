// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// sample-base's MIDI driver on Ableton Move (drivers/link.h). Two ports:
//   move:surface  the Move's controls and lights. The controls come as the Move's own (read_move(), base
//                 surface/move_surface.h), which melodee-sample's Move layer drives the pages with; nothing comes
//                 in on the port as MIDI. The lights are the Move's own (base surface/move_lights.h,
//                 send_move_lights()): its palette, the pads' fades and the white buttons' brightness, by
//                 melodee-move's move::Lights. An app that asks for none gets the MPC's lights (base
//                 surface/leds.h) put on the Move's instead: the MPC's 16 pads on the left four columns, its
//                 transport and mode buttons on the Move's.
//   move:usb      external USB MIDI, cable 2 of the SPI page: a device on USB-A and a computer on USB-C together.
#include "drivers/hardware_midi.h"
#include "drivers/link.h"
#include "move/lights.h"
#include "move/power.h"
#include "surface/controls.h"
#include "surface/leds.h"
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>

namespace {

MidiPortInfo port(const char* address, const char* name, bool surface) {
    MidiPortInfo p;
    p.address = address; p.card = "move"; p.name = name; p.driver = "ablspi";
    p.input = p.output = true; p.surface = surface;
    return p;
}

void drain(int fd) {
    uint64_t value = 0;
    while (fd >= 0 && ::read(fd, &value, sizeof value) == sizeof value) {}
}

// The Move's pad (0-31) an MPC pad (0-15) shows on: the left four columns, pad 1 bottom left.
uint8_t move_pad_note(unsigned mpc_pad) {
    const unsigned row = mpc_pad / 4, column = mpc_pad % 4;
    return move_surface::pad_note(row * move_surface::pad_columns + column);
}

// The Move's button for an MPC button light, and whether that button's light is RGB; false when the Move has none.
bool move_button_of(SurfaceButton b, move_surface::Button& out) {
    using M = move_surface::Button;
    switch (b) {
    case SurfaceButton::Play: out = M::Play; return true;
    case SurfaceButton::SeqRecord: out = M::Rec; return true;
    case SurfaceButton::SampleRecord: out = M::Sample; return true;
    case SurfaceButton::Mute: out = M::Mute; return true;
    case SurfaceButton::Loop: out = M::Loop; return true;
    case SurfaceButton::Erase: out = M::Delete; return true;
    default: return false;
    }
}

} // namespace

struct HardwareMidi::Port {
    MidiPortInfo info;
    MidiStreamParser parser; // external SysEx, from its pieces
    // The surface's: the Move's lights as last asked for (MoveLights' values) and put on its LEDs.
    move::Lights lights;
    bool own_lights = false; // the app asked for the Move's own: the MPC's are no longer translated
    std::array<uint32_t, 128> note_seen {}, cc_seen {};
};

std::vector<MidiPortInfo> HardwareMidi::enumerate() {
    return {port("move:surface", "Ableton Move", true), port("move:usb", "Move USB MIDI", false)};
}

HardwareMidi::HardwareMidi() {
    for (const auto& info : enumerate()) {
        auto p = std::make_unique<Port>();
        p->info = info;
        ports.push_back(std::move(p));
    }
    wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    list_open();
}

HardwareMidi::~HardwareMidi() {
    if (wake_fd >= 0) ::close(wake_fd);
}

void HardwareMidi::list_open() {
    open.clear();
    for (const auto& p : ports) open.push_back(p->info);
    ++changes;
}

bool HardwareMidi::rescan() { return false; } // the Move's ports never come and go

void HardwareMidi::read(const Receive& receive) {
    auto& link = move_link::Link::get();
    auto& usb = *ports[1];
    move_link::ExternalMidi m;
    while (link.external_in.pop(m))
        for (unsigned n = 0; n < m.size; ++n)
            usb.parser.feed(m.bytes[n], [&](MidiPacket packet) {
                packet.timestamp_ns = m.timestamp_ns;
                receive(usb.info, packet);
            });
}

void HardwareMidi::read_gamepad(const GamepadReceive&) {}
bool HardwareMidi::has_gamepad() const { return false; }

void HardwareMidi::read_move(const MoveReceive& receive) {
    auto& link = move_link::Link::get();
    MoveInput in;
    while (link.controls.pop(in)) receive(in);
}
bool HardwareMidi::has_move() const { return true; }

void HardwareMidi::wait(long long timeout_ns) {
    pollfd fds[2] {{move_link::Link::get().wake_fd(), POLLIN, 0}, {wake_fd, POLLIN, 0}};
    const int ms = int(std::max(0ll, timeout_ns) / 1'000'000);
    ::poll(fds, 2, ms);
    drain(fds[0].fd);
    drain(fds[1].fd);
}

bool HardwareMidi::send(const std::string& address, const MidiPacket& packet) {
    if (address != ports[1]->info.address || !packet.size) return false;
    auto& link = move_link::Link::get();
    for (unsigned at = 0; at < packet.size; at += 3) { // in USB-MIDI's pieces of three bytes at most
        move_link::ExternalMidi m;
        m.size = uint8_t(std::min(3u, packet.size - at));
        for (unsigned n = 0; n < m.size; ++n) m.bytes[n] = packet.bytes[at + n];
        if (!link.external_out.push(m)) { ++send_drops; return false; }
    }
    return true;
}

// The app's lights on the Move's LEDs: a colour becomes the palette's nearest (worked out once a change), a white
// light's colour its brightness; move::Lights sends what changed, a pad's fade a frame at a time.
void HardwareMidi::send_move_lights(const MoveLights& want, std::chrono::steady_clock::time_point now) {
    auto& link = move_link::Link::get();
    auto& port = *ports[0];
    auto& lights = port.lights;
    if (!port.own_lights) {
        if (!want.lit() && want.fade_ms() == 0) {
            bool any = false;
            for (unsigned n = 0; n < move_surface::pads && !any; ++n) any = want.pad_at(n) != MoveLights::unset;
            for (unsigned n = 0; n < MoveLights::buttons && !any; ++n) any = want.button_at(move_surface::Button(n)) != MoveLights::unset;
            if (!any) return; // nothing asked for yet: the MPC's lights stay
        }
        port.own_lights = true;
        port.note_seen.fill(MoveLights::unset);
        port.cc_seen.fill(MoveLights::unset);
        lights.set_rgb(true); // the Move's own SPI link carries Ableton's RGB SysEx
    }
    lights.set_pad_fade(want.fade_ms());
    auto colour = [](uint32_t v) {
        const MoveRgb c = MoveLights::unpack(v);
        return move::nearest_colour({c.r, c.g, c.b});
    };
    auto white = [](uint32_t v) {
        const MoveRgb c = MoveLights::unpack(v);
        return uint8_t(std::max({c.r, c.g, c.b}) / 2);
    };
    auto follow = [](std::array<uint32_t, 128>& seen, uint8_t number, uint32_t v) {
        if (v == MoveLights::unset || seen[number] == v) return false;
        seen[number] = v;
        return true;
    };
    for (unsigned n = 0; n < move_surface::pads; ++n)
        if (follow(port.note_seen, move_surface::pad_note(n), want.pad_at(n))) lights.pad(n, colour(want.pad_at(n)));
    for (unsigned n = 0; n < move_surface::steps; ++n) {
        if (follow(port.note_seen, move_surface::step_note(n), want.step_at(n))) lights.step(n, colour(want.step_at(n)));
        if (follow(port.cc_seen, uint8_t(move_surface::step_icon_first_cc + n), want.icon_at(n)))
            lights.step_icon(n, uint8_t(std::min<uint32_t>(want.icon_at(n), 255) / 2));
    }
    for (unsigned n = 0; n < move_surface::knobs; ++n)
        if (follow(port.cc_seen, uint8_t(move_surface::knob_first_cc + n), want.knob_at(n))) lights.knob(n, colour(want.knob_at(n)));
    for (unsigned n = 0; n < MoveLights::buttons; ++n) {
        const auto b = move_surface::Button(n);
        const auto& info = move_surface::buttons[n];
        if (info.led == move_surface::Led::None || !follow(port.cc_seen, info.cc, want.button_at(b))) continue;
        lights.button(move::Button(n), info.led == move_surface::Led::Rgb ? colour(want.button_at(b)) : white(want.button_at(b)));
    }
    auto send = [&](const uint8_t* message) {
        if (link.leds.room() < 2) { ++send_drops; return false; }
        return link.leds.push({message[0], message[1], message[2]});
    };
    lights.update(send, 96);
    lights.update_fades(send, unsigned(link.leds.room() > 8 ? link.leds.room() - 8 : 0), now);
}

bool HardwareMidi::send_surface(const MidiPacket& packet) {
    auto& link = move_link::Link::get();
    if (ports[0]->own_lights && packet.size && (packet.bytes[0] == 0xf0 || (packet.bytes[0] & 0xf0) == 0xb0)) return true; // the Move's own lights
    const auto& b = packet.bytes;
    auto light = [&](uint8_t status, uint8_t number, uint8_t value) {
        if (!link.leds.push({uint8_t(status | move_surface::channel), number, value})) ++send_drops;
    };
    // A pad's colour: F0 47 7F 5C 65 00 04 I R G B F7 (base surface/leds.h).
    if (packet.size == 12 && b[0] == 0xf0 && b[4] == 0x65) {
        if (b[7] >= surface_pad_lights) return true; // the fader's light: none on the Move
        const move::Rgb rgb {uint8_t(std::min(255, b[8] * 2)), uint8_t(std::min(255, b[9] * 2)), uint8_t(std::min(255, b[10] * 2))};
        light(0x90, move_pad_note(b[7]), move::nearest_colour(rgb));
        return true;
    }
    // A button's light: CC numbered as the button's note, 0 off, 1 dim, 2 bright, 3-4 red.
    if (packet.size == 3 && (b[0] & 0xf0) == 0xb0) {
        for (unsigned n = 0; n < surface_buttons.size(); ++n) {
            if (surface_buttons[n].number != b[1]) continue;
            move_surface::Button to;
            if (!move_button_of(SurfaceButton(n), to)) return true;
            const auto& info = move_surface::buttons[size_t(to)];
            const uint8_t v = b[2];
            uint8_t value = 0;
            if (info.led == move_surface::Led::Rgb) {
                const bool red = v >= 3 || to == move_surface::Button::Rec || to == move_surface::Button::Sample;
                value = v == 0 ? move::colour::off : red ? move::colour::red : move::colour::green;
            } else {
                value = v == 0 ? 0 : v == 1 || v == 3 ? move::white_dim : move::white_bright;
            }
            light(0xb0, info.cc, value);
            return true;
        }
    }
    return true; // the bank lights and level meters: none on the Move
}

// The power key's answer (drivers/power_button.cpp), whole among the lights: this thread is their one producer, and
// a light's SysEx always goes in whole, so the XMOS reads the answer's three pieces one after another.
void HardwareMidi::flush() {
    auto& link = move_link::Link::get();
    const uint8_t wanted = link.answer_wanted.load(std::memory_order_acquire);
    if (!wanted || link.leds.room() < 4) return;
    const auto& sysex = wanted == 2 ? move::power::answer_yes : move::power::answer_no;
    for (size_t at = 0; at < sysex.size(); at += 3) link.leds.push({sysex[at], sysex[at + 1], sysex[at + 2]});
    (wanted == 2 ? link.answered_yes : link.answered_no).fetch_add(1, std::memory_order_relaxed);
    link.answer_wanted.store(0, std::memory_order_release);
}

bool HardwareMidi::has_surface() const { return true; }

std::string HardwareMidi::json() const {
    std::string out = "{\"ports\":[";
    for (size_t n = 0; n < open.size(); ++n) {
        if (n) out += ',';
        out += "{\"address\":\"" + open[n].address + "\",\"name\":\"" + open[n].name + "\",\"surface\":" +
               (open[n].surface ? "true" : "false") + '}';
    }
    // The Move's lights (check-one): whether the app's own are shown, the LED messages the cycle sent, the pads and
    // steps lit, and Play's colour as asked for.
    const auto& surface = *ports[0];
    unsigned pads = 0, steps = 0;
    for (unsigned n = 0; n < move_surface::pads; ++n) pads += surface.lights.pad_wanted(n) != 0;
    for (unsigned n = 0; n < move_surface::steps; ++n) steps += surface.lights.step_wanted(n) != 0;
    char play[12];
    const uint32_t asked = surface.cc_seen[move_surface::button_cc(move_surface::Button::Play)];
    std::snprintf(play, sizeof play, "%06x", asked == MoveLights::unset ? 0u : asked & 0xffffffu);
    const auto& link = move_link::Link::get();
    out += "],\"move_lights\":{\"own\":" + std::string(surface.own_lights ? "true" : "false") + ",\"leds_sent\":" +
           std::to_string(link.leds_sent.load()) + ",\"pads_lit\":" + std::to_string(pads) + ",\"steps_lit\":" +
           std::to_string(steps) + ",\"play\":\"" + play + "\"},\"power_answers\":{\"no\":" +
           std::to_string(link.answered_no.load()) + ",\"yes\":" + std::to_string(link.answered_yes.load()) + "}";
    out += ",\"module_midi\":{\"sent\":" + std::to_string(link.module_sent.load()) + ",\"dropped\":" + std::to_string(link.module_dropped.load()) + '}';
    return out + ",\"send_drops\":" + std::to_string(send_drops) + '}';
}

MidiPorts HardwareMidi::open_ports() const {
    MidiPorts out;
    out.ports = open;
    out.send_drops = send_drops; out.input_errors = input_errors;
    return out;
}

std::vector<std::string> HardwareMidi::outputs() const { return {ports[1]->info.address}; }
