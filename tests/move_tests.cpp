// SPDX-License-Identifier: AGPL-3.0-only
// Unit tests for the Move's own pieces under the one app (docs/ONE_MELODEE.md): the SPI protocol and the simulated
// device, the lights and their fades, the screen format and the crush, the power key's answers, speech, the hand-off
// queues; and Schwung's pieces (src/schwung/): the module host, a module's pages by Schwung's own screen code, its
// display and canvas.
#include "move/audio.h"
#include "move/controls.h"
#include "move/display.h"
#include "move/lights.h"
#include "move/power.h"
#include "move/queues.h"
#include "move/schwung_tts.h"
#include "move/speech.h"
#include "move/spi_device.h"
#include "move/spi_protocol.h"
#include "schwung/canvas_page.h"
#include "schwung/module_host.h"
#include "schwung/schwung_display.h"
#include "schwung/schwung_pages.h"
#include <juce_core/juce_core.h>
#include <juce_graphics/juce_graphics.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace move;

namespace {

int failures = 0, checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; std::cerr << __FILE__ << ':' << __LINE__ << ": " #condition "\n"; } } while (0)

// Pads fading through the RGB SysEx: whole messages only, eased to the
// colour asked for, quicker up than down, and nothing of it on a way out
// without RGB.
void test_pad_fades() {
    using std::chrono::milliseconds;
    std::vector<std::array<uint8_t, 3>> sent;
    auto collect = [&](const uint8_t* bytes) { sent.push_back({bytes[0], bytes[1], bytes[2]}); return true; };
    // The colours each whole SysEx for `note` set, in order.
    auto frames = [&](uint8_t note) {
        std::vector<Rgb> out;
        for (size_t at = 0; at + Lights::sysex_pieces <= sent.size(); ++at) {
            const auto* p = &sent[at];
            if (p[0] != std::array<uint8_t, 3> {0xf0, 0x00, 0x21} || p[1] != std::array<uint8_t, 3> {0x1d, 0x01, 0x01} ||
                p[2] != std::array<uint8_t, 3> {0x3b, 0x00, note} || p[5][0] != 0xf7) continue;
            out.push_back({uint8_t(p[3][0] | p[3][1] << 7), uint8_t(p[3][2] | p[4][0] << 7), uint8_t(p[4][1] | p[4][2] << 7)});
            at += Lights::sysex_pieces - 1;
        }
        return out;
    };
    auto t0 = std::chrono::steady_clock::time_point {} + std::chrono::hours(1);

    Lights lights;
    lights.set_rgb(true);
    lights.set_pad_fade(100);
    lights.pad(0, colour::white);
    CHECK(lights.update(collect) == 0); // the pad is the fade's, not a note
    CHECK(lights.update_fades(collect, 1000, t0) == Lights::sysex_pieces);
    auto first = frames(pad_note(0));
    CHECK(first.size() == 1 && first[0].r == 0); // from black (nothing shown yet)
    // Up in a quarter of the time (25 ms): white by then, and no more after.
    for (int ms = 1; ms <= 30; ++ms) lights.update_fades(collect, 1000, t0 + milliseconds(ms));
    auto up = frames(pad_note(0));
    CHECK(up.size() >= 2 && up.size() <= 4);
    CHECK(up.back().r == 255 && up.back().g == 255 && up.back().b == 255);
    for (size_t n = 1; n < up.size(); ++n) CHECK(up[n].r >= up[n - 1].r); // only brighter
    sent.clear();
    CHECK(lights.update_fades(collect, 1000, t0 + milliseconds(200)) == 0); // there: quiet
    // Down to off over the whole 100 ms, never brighter on the way.
    lights.pad(0, colour::off);
    for (int ms = 200; ms <= 320; ms += 5) lights.update_fades(collect, 1000, t0 + milliseconds(ms));
    auto down = frames(pad_note(0));
    CHECK(down.size() >= 6);
    CHECK(down.front().r == 255 && down.back().r == 0 && down.back().g == 0 && down.back().b == 0);
    for (size_t n = 1; n < down.size(); ++n) CHECK(down[n].r <= down[n - 1].r);
    for (const auto& piece : sent) CHECK(piece[0] != 0x9f); // never a note on the way
    // No room for a whole SysEx: nothing, rather than half of one.
    sent.clear();
    lights.pad(1, colour::white);
    CHECK(lights.update_fades(collect, Lights::sysex_pieces - 1, t0 + milliseconds(400)) == 0 && sent.empty());
    CHECK(lights.update_fades(collect, Lights::sysex_pieces, t0 + milliseconds(401)) == Lights::sysex_pieces);
    // 117, black but not off: its note, at once.
    sent.clear();
    lights.pad(2, 117);
    lights.update_fades(collect, 1000, t0 + milliseconds(500));
    CHECK(std::count(sent.begin(), sent.end(), std::array<uint8_t, 3> {0x9f, pad_note(2), 117}) == 1);
    CHECK(frames(pad_note(2)).empty());
    // Every index fades, the darker rungs a lower brightness picks too
    // (at MID white is 123, a dim colour its dark rung): none snaps by note.
    {
        Lights mid;
        mid.set_rgb(true);
        mid.set_pad_fade(250);
        mid.set_brightness(1);
        std::vector<std::array<uint8_t, 3>> got;
        auto take = [&](const uint8_t* bytes) { got.push_back({bytes[0], bytes[1], bytes[2]}); return true; };
        for (unsigned index = 1; index < 128; ++index) {
            if (index == 117) continue;
            mid.pad(0, uint8_t(index));
            mid.update_fades(take, 1000, t0 + milliseconds(1000 * index));
        }
        unsigned notes = 0;
        for (const auto& piece : got) notes += piece[0] == 0x9f;
        CHECK(notes == 0 && got.size() >= 126 * Lights::sysex_pieces);
        // Schwung's knob rings: its ambers (knobs 5-8) as whites, none of them off; the rest as they are.
        for (int amber : {70, 69, 4, 3}) {
            const Rgb c = led_rgb(uint8_t(ring_colour(amber)));
            CHECK(c.r && c.r == c.g && c.g == c.b && nearest_colour(c));
        }
        CHECK(ring_colour(0) == 0 && ring_colour(122) == 122 && ring_colour(-1) == -1);
        for (int white : {123, 122}) CHECK(led_rgb(uint8_t(white)).r != 0);
        CHECK(led_rgb(123).r == 0x40 && led_rgb(122).r == 0xcc && led_rgb(0).r == 0 && led_rgb(127).r == 0xff);
    }
    // Fade off again: every pad goes again, by note.
    lights.set_pad_fade(0);
    sent.clear();
    CHECK(lights.update_fades(collect, 1000, t0 + milliseconds(600)) == 0);
    lights.update(collect, 256);
    unsigned pad_notes = 0;
    for (const auto& piece : sent) pad_notes += piece[0] == 0x9f && piece[1] >= pad_note(0) && piece[1] < pad_note(0) + 3;
    CHECK(pad_notes == 3);
    // Without RGB (JACK) the fade setting changes nothing: notes, at once.
    Lights jack;
    jack.set_pad_fade(250);
    jack.pad(0, colour::white);
    sent.clear();
    CHECK(jack.update(collect) == 1 && jack.update_fades(collect, 1000, t0) == 0);
    // The ring says how much it takes.
    SpscRing<int, 8> ring;
    CHECK(ring.room() == 7);
    ring.push(1); ring.push(2);
    CHECK(ring.room() == 5);
    int item; ring.pop(item);
    CHECK(ring.room() == 6);
}

void test_lights() {
    Lights lights;
    std::vector<std::array<uint8_t, 3>> sent;
    auto collect = [&](const uint8_t* bytes) { sent.push_back({bytes[0], bytes[1], bytes[2]}); return true; };
    CHECK(lights.update(collect) == 0); // nothing set, nothing sent
    lights.pad(3, colour::white);
    lights.step(0, colour::orange);
    lights.button(Button::Play, colour::bright_green);
    lights.button(Button::MainPush, 127); // no light: ignored
    lights.step_icon(1, white_bright);    // Setup's icon, under Step 2
    lights.step_icon(16, white_bright);   // no step 17: ignored
    CHECK(lights.update(collect) == 4);
    bool pad_sent = false, step_sent = false, play_sent = false, icon_sent = false;
    for (const auto& message : sent) {
        pad_sent |= message == std::array<uint8_t, 3> {0x9f, 71, colour::white};
        step_sent |= message == std::array<uint8_t, 3> {0x9f, 16, colour::orange};
        play_sent |= message == std::array<uint8_t, 3> {0xbf, 85, colour::bright_green};
        icon_sent |= message == std::array<uint8_t, 3> {0xbf, 17, white_bright};
    }
    CHECK(pad_sent && step_sent && play_sent && icon_sent);
    sent.clear();
    CHECK(lights.update(collect) == 0 && !lights.pending()); // unchanged
    lights.clear_all();
    unsigned total = 0;
    while (lights.pending()) total += lights.update(collect);
    CHECK(total == 256);
    for (const auto& message : sent) CHECK((message[0] == 0x9f || message[0] == 0xbf) && message[2] == 0);
    // A full port stops the pass; the rest go next time.
    lights.pad(0, 5); lights.pad(1, 5);
    unsigned accepted = 0;
    CHECK(lights.update([&](const uint8_t*) { return accepted++ < 1; }) == 1);
    CHECK(lights.pending());
    test_pad_fades();
    CHECK(nearest_colour({255, 0, 0}) == colour::red);
    CHECK(nearest_colour({0, 0, 0}) == colour::off);
    CHECK(nearest_colour({255, 255, 255}) == colour::white);
    CHECK(nearest_colour({1, 1, 1}) != colour::off);
    // Brightness keeps each light's colour: it goes down that colour's own
    // rungs (colour k's dim at 63 + 2k, dark at 64 + 2k; the greys' ramp),
    // or stays as it is where there are none, never to another colour.
    auto shown = [](uint8_t level, uint8_t index, Button button = Button::Count) {
        Lights dim;
        dim.set_brightness(level);
        if (button == Button::Count) dim.pad(0, index);
        else dim.button(button, index);
        uint8_t value = 0;
        dim.update([&](const uint8_t* bytes) { value = bytes[2]; return true; });
        return value;
    };
    CHECK(shown(3, colour::bright_red) == colour::bright_red);
    CHECK(shown(2, colour::bright_red) == 65 && shown(1, colour::bright_red) == 65 && shown(0, colour::bright_red) == 66);
    CHECK(shown(1, colour::orange) == 69 && shown(0, colour::orange) == 70); // the palette's unlisted ones
    CHECK(shown(1, colour::cyan) == 91 && shown(0, colour::cyan) == 92);
    CHECK(shown(1, colour::azure) == 93 && shown(0, colour::azure) == 94);
    CHECK(shown(1, 65) == 66 && shown(0, 66) == 66); // a dim one darker; a dark one as it is
    CHECK(shown(1, colour::white) == 123 && shown(0, colour::white) == colour::dark_grey);
    CHECK(shown(0, colour::light_grey) == colour::dark_grey && shown(0, colour::dark_grey) == colour::dark_grey);
    CHECK(shown(0, colour::green) == colour::green && shown(0, 47) == 47); // no darker version
    CHECK(shown(0, colour::light_grey, Button::Row1) == colour::dark_grey); // a track button dims
    // Play, Rec and Sampling keep their colours, as on the Move.
    CHECK(shown(0, colour::green, Button::Play) == colour::green && shown(1, colour::dark_grey, Button::Play) == colour::dark_grey);
    CHECK(shown(0, colour::red, Button::Rec) == colour::red && shown(0, colour::light_grey, Button::Sample) == colour::light_grey);
    auto rung = [](unsigned from, unsigned to) {
        if (to == from) return true;
        if (from >= 1 && from <= 26) return to == 63 + 2 * from || to == 64 + 2 * from;
        if (from >= 65 && from <= 116 && from % 2) return to == from + 1;
        const unsigned greys[] {120, 122, 118, 123, 124};
        auto at = [&](unsigned index) { return std::find(std::begin(greys), std::end(greys), index) - std::begin(greys); };
        return at(from) < 5 && at(to) < 5 && at(to) > at(from);
    };
    for (uint8_t level = 0; level < 3; ++level)
        for (unsigned n = 1; n < 128; ++n) CHECK(rung(n, shown(level, uint8_t(n))));
}

void test_display() {
    Frame frame {};
    set_pixel(frame, 0, 0, true);
    CHECK(frame[0] == 0x01);
    set_pixel(frame, 127, 63, true);
    CHECK(frame[1023] == 0x80);
    set_pixel(frame, 5, 9, true);
    CHECK(frame[128 + 5] == 0x02 && pixel(frame, 5, 9) && !pixel(frame, 5, 8));
    set_pixel(frame, 200, 9, true); // off screen: ignored
    auto message = display_message(frame);
    CHECK(message.size() == 1032 && std::string(message.begin(), message.begin() + 8) == "MOVEDISP" && message[8] == 0x01);

    juce::Image image(juce::Image::ARGB, screen_width, screen_height, true);
    {
        juce::Graphics g(image);
        g.fillAll(juce::Colours::black);
        g.setColour(juce::Colours::white);
        g.fillRect(10, 20, 1, 1);
        g.setColour(juce::Colour(0xff404040)); // dark grey stays off
        g.fillRect(30, 30, 1, 1);
    }
    auto packed = pack(image);
    CHECK(pixel(packed, 10, 20) && !pixel(packed, 11, 20) && !pixel(packed, 30, 30));

    juce::Image white(juce::Image::RGB, 320, 240, false);
    white.clear(white.getBounds(), juce::Colours::white);
    auto stretched = pack(crush(white, Fit::Stretch));
    int lit = 0;
    for (int y = 0; y < screen_height; ++y) for (int x = 0; x < screen_width; ++x) lit += pixel(stretched, x, y);
    CHECK(lit == screen_width * screen_height);
    auto boxed = pack(crush(white, Fit::Letterbox)); // 85 x 64, from x 21
    CHECK(!pixel(boxed, 0, 0) && !pixel(boxed, 20, 32) && pixel(boxed, 21, 32) && pixel(boxed, 105, 32) && !pixel(boxed, 106, 32));
    juce::Image grey(juce::Image::RGB, 320, 240, false);
    grey.clear(grey.getBounds(), juce::Colour(0xff808080));
    auto dithered = pack(crush(grey, Fit::Stretch, Tone::Dither));
    lit = 0;
    for (int y = 0; y < screen_height; ++y) for (int x = 0; x < screen_width; ++x) lit += pixel(dithered, x, y);
    CHECK(lit > 3500 && lit < 4700); // about half lit
    juce::Image dark(juce::Image::RGB, 320, 240, false);
    dark.clear(dark.getBounds(), juce::Colour(0xff10151b)); // Melodee's background
    auto thresholded = pack(crush(dark, Fit::Stretch));
    lit = 0;
    for (int y = 0; y < screen_height; ++y) for (int x = 0; x < screen_width; ++x) lit += pixel(thresholded, x, y);
    CHECK(lit == 0);

}

void test_reblocker() {
    auto identity = [](const AudioBlock& in, AudioBlock& out) { out = in; };
    for (unsigned period : {128u, 256u, 64u, 200u, 1000u}) {
        auto reblocker = std::make_unique<Reblocker>();
        reblocker->reset(period);
        unsigned expected = period % 128 == 0 ? 0 : 128;
        CHECK(reblocker->latency_frames() == expected);
        std::vector<float> in(period), out_left(period), out_right(period);
        long impulse_at = -1, total = 0;
        for (unsigned call = 0; call < 20; ++call) {
            std::fill(in.begin(), in.end(), 0.0f);
            if (call == 1) in[period / 3] = 0.5f;
            reblocker->process(in.data(), in.data(), out_left.data(), out_right.data(), period, identity);
            for (unsigned n = 0; n < period; ++n)
                if (std::fabs(out_left[n] - 0.5f) < 1e-6f) impulse_at = total + n;
            total += period;
        }
        CHECK(impulse_at == long(period) + long(period / 3) + long(expected));
        CHECK(reblocker->underruns() == 0);
    }
    // Periods that change length every call never run short.
    auto reblocker = std::make_unique<Reblocker>();
    reblocker->reset(100);
    std::mt19937 random(7);
    std::vector<float> buffer(1024);
    for (int call = 0; call < 500; ++call) {
        unsigned period = 1 + random() % 127;
        reblocker->process(buffer.data(), buffer.data(), buffer.data(), buffer.data(), period, identity);
    }
    CHECK(reblocker->underruns() == 0);
    CHECK(to_s32(2.0f) == 2147483647 && to_s32(-2.0f) == -2147483647 && to_s32(0.0f) == 0);
    CHECK(std::fabs(from_s32(to_s32(0.25f)) - 0.25f) < 1e-6f);
}

void test_queues() {
    SpscRing<int, 4> ring;
    CHECK(ring.empty() && ring.push(1) && ring.push(2) && ring.push(3) && !ring.push(4));
    int value = 0;
    CHECK(ring.pop(value) && value == 1 && ring.push(4));
    CHECK(ring.pop(value) && value == 2 && ring.pop(value) && value == 3 && ring.pop(value) && value == 4 && !ring.pop(value));
    TripleBuffer<int> triple;
    CHECK(!triple.take());
    triple.back() = 1; triple.publish();
    triple.back() = 2; triple.publish();
    CHECK(triple.take() && triple.front() == 2 && !triple.take());
    triple.back() = 3; triple.publish();
    CHECK(triple.take() && triple.front() == 3);
}

void put_event(uint8_t* page, unsigned slot, uint8_t header, uint8_t status, uint8_t data1, uint8_t data2, uint32_t timestamp) {
    uint8_t* event = page + spi::in_midi + 8 * slot;
    event[0] = header; event[1] = status; event[2] = data1; event[3] = data2;
    spi::DisplayServer::store32(event + 4, timestamp);
}

void test_spi_protocol() {
    std::vector<uint8_t> page(spi::page_size, 0);
    put_event(page.data(), 0, 0x09, 0x90, 68, 100, 5);
    put_event(page.data(), 1, 0x01, 0x00, 0, 0, 6);  // the XMOS heartbeat: no status byte
    put_event(page.data(), 2, 0x2b, 0xb0, 7, 64, 7);  // cable 2, external
    std::array<spi::MidiIn, spi::midi_in_slots> events;
    unsigned skipped = 0;
    unsigned count = spi::read_midi_in(page.data(), events, skipped);
    CHECK(count == 2 && skipped == 1);
    CHECK(events[0].cable == 0 && events[0].bytes == (std::array<uint8_t, 3> {0x90, 68, 100}) && events[0].size == 3 && events[0].timestamp == 5);
    CHECK(events[1].cable == 2 && events[1].bytes[0] == 0xb0 && events[1].bytes[2] == 64);
    spi::clear_midi_in(page.data());
    CHECK(spi::read_midi_in(page.data(), events, skipped) == 0);

    const uint8_t pad_light[] {0x90, 71, 120};
    uint32_t packet = spi::usb_midi_packet(0, pad_light, 3);
    CHECK(packet == (0x09u | 0x90u << 8 | 71u << 16 | 120u << 24));
    const uint8_t play_light[] {0xb0, 85, 8};
    CHECK((spi::usb_midi_packet(0, play_light, 3) & 0xff) == 0x0b);
    const uint8_t program[] {0xc0, 5};
    CHECK(spi::usb_midi_packet(2, program, 2) == (0x2cu | 0xc0u << 8 | 5u << 16));
    const uint8_t sysex[] {0xf0, 1, 2};
    CHECK(spi::usb_midi_packet(0, sysex, 3) == 0 && spi::usb_midi_packet(0, pad_light, 2) == 0);
    std::memset(page.data(), 0xaa, 80);
    uint32_t packets[] {packet, packet};
    spi::write_midi_out(page.data(), packets, 2);
    CHECK(spi::DisplayServer::load32(page.data() + 4) == packet && spi::DisplayServer::load32(page.data() + 8) == 0
          && spi::DisplayServer::load32(page.data() + 76) == 0);

    for (unsigned n = 0; n < 256; ++n) { page[spi::in_audio + 2 * n] = 0xe8; page[spi::in_audio + 2 * n + 1] = 0x03; } // 1000
    AudioBlock block {};
    spi::read_audio_in(page.data(), block);
    CHECK(block[0] == 1000 * 65536 && block[255] == 1000 * 65536);
    spi::Dither dither;
    block.fill(0);
    spi::write_audio_out(page.data(), block, dither);
    bool silent = true;
    for (unsigned n = 0; n < 512; ++n) silent &= page[spi::out_audio + n] == 0;
    CHECK(silent); // digital silence stays silence: no dither hiss when idle
    block.fill(to_s32(0.5f));
    block[1] = to_s32(1.0f);
    block[2] = to_s32(-1.0f);
    spi::write_audio_out(page.data(), block, dither);
    auto sample = [&](unsigned n) { return int16_t(uint16_t(page[spi::out_audio + 2 * n]) | uint16_t(page[spi::out_audio + 2 * n + 1]) << 8); };
    CHECK(std::abs(sample(0) - 16384) <= 1 && sample(1) == 32767 && sample(2) <= -32767);
    double sum = 0;
    float lowest = 0, highest = 0;
    for (int n = 0; n < 100000; ++n) {
        float noise = dither.next();
        sum += noise; lowest = std::min(lowest, noise); highest = std::max(highest, noise);
    }
    CHECK(std::fabs(sum / 100000) < 0.01 && lowest >= -1.0f && highest <= 1.0f && lowest < -0.9f && highest > 0.9f);

    spi::DisplayServer screen;
    Frame first {}, second {};
    first.fill(0x11); second.fill(0x22);
    std::fill(page.begin(), page.end(), 0);
    CHECK(screen.serve(page.data(), [&] { return first; }) == 0); // nothing asked
    spi::DisplayServer::store32(page.data() + spi::in_display_index, 1);
    CHECK(screen.serve(page.data(), [&] { return first; }) == 1);
    CHECK(spi::DisplayServer::load32(page.data() + spi::out_display_index) == 1 && page[spi::out_display_data] == 0x11
          && page[spi::out_display_data + 171] == 0x11);
    spi::DisplayServer::store32(page.data() + spi::in_display_index, 6);
    std::fill(page.begin() + spi::out_display_data, page.begin() + spi::out_display_data + 172, 0);
    CHECK(screen.serve(page.data(), [&] { return second; }) == 6); // chunk 6 keeps the picture chunk 1 latched
    CHECK(page[spi::out_display_data] == 0x11 && page[spi::out_display_data + 163] == 0x11 && page[spi::out_display_data + 164] == 0);
}

void test_power() {
    // The question, as the runtime keeps it (move/power.h).
    using Answer = PowerQuestion::Answer;
    auto at = std::chrono::steady_clock::now();
    auto press = [](Button button, bool down) {
        Input input;
        input.kind = Input::Kind::Button; input.index = uint8_t(button); input.pressed = down;
        return input;
    };
    PowerQuestion question;
    Answer said = Answer::None;
    CHECK(!question.report(0x22, 100, at) && question.state() == Power::On && question.charge() == 100); // after power-on
    CHECK(!question.take(press(Button::MainPush, true), said, at) && !question.take(press(Button::Back, true), said, at)); // the app's
    CHECK(question.report(0x29, 98, at) && question.state() == Power::Asking && question.charge() == 98);
    CHECK(!question.report(0x29, 97, at) && question.charge() == 97); // the same ask, the charge moved
    Input turn;
    turn.kind = Input::Kind::MainKnob; turn.delta = 1;
    Input touch;
    touch.kind = Input::Kind::Touch; touch.index = uint8_t(touch_main); touch.pressed = true;
    Input pad;
    pad.kind = Input::Kind::Pad; pad.pressed = true;
    CHECK(question.take(turn, said, at) && question.take(touch, said, at) && said == Answer::None);
    CHECK(!question.take(pad, said, at) && !question.take(press(Button::Play, true), said, at)); // still the app's
    CHECK(question.take(press(Button::Back, true), said, at) && said == Answer::No && question.state() == Power::On);
    CHECK(question.take(press(Button::Back, false), said, at) && !question.take(press(Button::Back, false), said, at)); // its release, once
    CHECK(!question.report(0x29, 97, at + std::chrono::milliseconds(100))); // the no's press, not cleared yet
    CHECK(!question.report(0x21, 97, at) && question.report(0x29, 97, at) && question.state() == Power::Asking); // cleared, pressed again
    CHECK(question.report(0x21, 97, at) && question.state() == Power::On); // the XMOS took it back
    CHECK(question.report(0x29, 97, at + std::chrono::seconds(2)));
    CHECK(question.take(press(Button::MainPush, true), said, at) && said == Answer::Yes && question.state() == Power::ShuttingDown);
    CHECK(question.take(press(Button::MainPush, false), said, at) && question.take(press(Button::Back, true), said, at) && said == Answer::None);
    CHECK(!question.report(0x21, 97, at) && question.state() == Power::ShuttingDown); // yes said: it stays

    // The answers, in the lights' three-byte pieces, as the packets Ableton's app sends.
    auto packets = [](const power::Answer& sysex) {
        std::vector<uint32_t> out;
        for (size_t n = 0; n < sysex.size(); n += 3) out.push_back(spi::usb_midi_out_packet(spi::cable_controls, sysex.data() + n, 3));
        return out;
    };
    CHECK(packets(power::answer_no) == (std::vector<uint32_t> {0x2100f004u, 0x01011d04u, 0xf7023907u}));
    CHECK(packets(power::answer_yes) == (std::vector<uint32_t> {0x2100f004u, 0x01011d04u, 0xf7063907u}));

}

int32_t peak_of(const AudioBlock& block) {
    int32_t peak = 0;
    for (int32_t sample : block) peak = std::max(peak, sample == INT32_MIN ? INT32_MAX : std::abs(sample));
    return peak;
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void test_module_pages_shown() {
    // A drawn page a deeper level lists sits with that level, before its
    // knobs (page_first), carrying them; visible_if hides levels, drawn
    // pages and knobs as the gating value moves (Schimera's modes); a
    // string the hierarchy lists is never a knob.
    const std::string root = "build/test-modules-shown";
    const std::string dir = root + "/sound_generators/voice";
    std::filesystem::create_directories(dir);
    std::filesystem::copy_file("build/test-modules/sound_generators/fake/dsp.so", dir + "/dsp.so", std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file("tests/fake_module/page.js", dir + "/page.js", std::filesystem::copy_options::overwrite_existing);
    std::ofstream(dir + "/module.json") << R"({"id": "voice", "name": "Voice", "abbrev": "VOX", "api_version": 2,
      "component_type": "sound_generator", "dsp": "dsp.so", "capabilities": {"midi_in": true,
      "chain_params": [
        {"key": "level", "name": "Level", "type": "float", "min": 0, "max": 1},
        {"key": "wave", "name": "Wave", "type": "enum", "options": ["Sine", "Square"]},
        {"key": "voices", "name": "Voices", "type": "int", "min": 1, "max": 8},
        {"key": "words", "name": "Words", "type": "string"},
        {"key": "pic", "name": "Pic", "type": "canvas", "canvas_script": "page.js", "as_page": true, "page_first": true}],
      "ui_hierarchy": {"levels": {
        "root": {"name": "Voice", "params": [{"level": "a", "label": "A"}, {"level": "b", "label": "B"}]},
        "a": {"name": "A", "knobs": ["level", "words", "voices"],
              "params": [{"key": "pic", "visible_if": {"param": "wave", "equals": "Square"}}, "level", {"key": "words"},
                         {"key": "voices", "visible_if": {"param": "wave", "equals": "Sine"}}]},
        "b": {"name": "B", "knobs": ["wave"], "params": ["wave"], "visible_if": {"param": "wave", "equals": 0}}}}}})";
    auto found = schwung::scan_modules(root);
    CHECK(found.size() == 1);
    if (found.empty()) return;
    std::string error;
    auto loaded = schwung::LoadedModule::load(found[0], error);
    CHECK(loaded && error.empty());
    if (!loaded) return;
    CHECK(!loaded->param("words") && !loaded->param("pic"));
    CHECK(loaded->pages.size() == 3 && loaded->pages[0].canvas == 0 && loaded->pages[0].level == 1 && loaded->pages[1].name == "A"
          && loaded->pages[2].name == "B");
    CHECK((loaded->pages[0].knobs == std::vector<std::string> {"level", "words", "voices"}));
    auto* wave = loaded->param("wave");
    CHECK(wave && wave->value == 1); // Square, as the fake module starts
    CHECK(loaded->page_shown(0) && loaded->page_shown(1) && !loaded->page_shown(2));
    CHECK((loaded->page_knobs(1) == std::vector<std::string> {"level", "words"})); // voices closed up
    if (wave) wave->value = 0;                                                     // Sine
    CHECK(!loaded->page_shown(0) && loaded->page_shown(1) && loaded->page_shown(2));
    CHECK((loaded->page_knobs(1) == std::vector<std::string> {"level", "words", "voices"}));
}

// A Schwung folder of a test's own, MELODEE_SCHWUNG_ROOT while it lives:
// the pinned code linked in (shared, shadow, host), Schwung's files (its
// presets, module lists, settings) the test's alone.
struct OwnSchwung {
    std::string before, root;
    explicit OwnSchwung(const std::string& name) {
        const char* was = std::getenv("MELODEE_SCHWUNG_ROOT");
        before = was ? was : "";
        root = std::filesystem::absolute("build/" + name).string();
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        if (before.empty()) return;
        for (const char* part : {"shared", "shadow", "host"})
            std::filesystem::create_directory_symlink(std::filesystem::absolute(std::filesystem::path(before) / part), std::filesystem::path(root) / part);
        setenv("MELODEE_SCHWUNG_ROOT", root.c_str(), 1);
    }
    ~OwnSchwung() {
        if (before.empty()) unsetenv("MELODEE_SCHWUNG_ROOT");
        else setenv("MELODEE_SCHWUNG_ROOT", before.c_str(), 1);
    }
};

void test_schwung_pages() {
    // A module's pages shown by Schwung's own screen code (schwung_pages.h),
    // run from the pinned Schwung (tools/dependencies.py, MELODEE_SCHWUNG_ROOT
    // from tools/check.sh): the fake module's pages walked with the Move's
    // controls as raw MIDI, Schwung's whole screen drawn (its header band
    // and footer pills where Schwung puts them), Back one layer at a time and
    // out, a trailing page's row back to Melodee, and a page a value outside
    // the pages gates shown on the next entry.
    if (schwung::SchwungPages::shared_folder().empty()) {
        std::cerr << "schwung pages: no Schwung shared code (MELODEE_SCHWUNG_ROOT), skipped\n";
        return;
    }
    struct Run {
        std::unique_ptr<schwung::LoadedModule> module;
        std::unique_ptr<schwung::SchwungPages> pages;
        std::vector<std::string> actions;
        std::map<std::string, std::string> answers; // what the module is made to answer, before its own
        std::string modules = "[]";                 // what a Swap may pick
        bool shift = false;
        juce::Image screen {juce::Image::ARGB, 128, 64, true};
        void frames(int n) {
            for (int k = 0; k < n; ++k) {
                juce::Graphics g(screen);
                pages->frame(g);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        const schwung::SchwungPages::Status& s() const { return pages->status(); }
        void cc(int number, int value) { pages->midi(0xb0, uint8_t(number), uint8_t(value)); frames(1); }
        void press(int number) { pages->midi(0xb0, uint8_t(number), 127); pages->midi(0xb0, uint8_t(number), 0); frames(2); }
        void touch(int knob, bool on) { pages->midi(on ? 0x90 : 0x80, uint8_t(knob), on ? 127 : 0); frames(1); }
        bool wheel() const { return !s().footer.empty() && s().footer[0].second != "PAGE"; }
        // Out of any door, to the first page, then on to the one asked for
        // (by name, or by kind with no name).
        bool to(const std::string& name, const std::string& kind = {}) {
            for (int n = 0; n < 3 && wheel(); ++n) press(51);
            for (int n = 0; n < 24; ++n) cc(14, 127);
            for (int n = 0; n < 24; ++n) {
                if (name.empty() ? s().kind == kind : s().page == name) return true;
                cc(14, 1);
            }
            return false;
        }
        int lit(int x0, int y0, int x1, int y1) const { // Schwung's pixels in a box, both ends in
            int n = 0;
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) n += pages->screen().pixel(x, y);
            return n;
        }
    };
    auto start = [&](const schwung::ModuleInfo& info, Run& run) {
        std::string error;
        run.module = schwung::LoadedModule::load(info, error);
        CHECK(run.module != nullptr);
        if (!run.module) return false;
        auto* m = run.module.get();
        schwung::CanvasPage::Host host;
        host.get = [m, &run](const std::string& key) {
            if (auto made = run.answers.find(key); made != run.answers.end()) return made->second;
            auto answer = m->get_now(key);
            return answer.empty() && (key == "ui_hierarchy" || key == "chain_params") ? m->declared(key) : answer;
        };
        host.set = [m](const std::string& key, const std::string& value) { m->set_now(key, value); };
        host.open_file = [](const std::string&) {};
        schwung::SchwungPages::Hooks hooks;
        hooks.slot = 1;
        hooks.module_id = info.id;
        hooks.module_name = info.name;
        hooks.module_abbrev = info.abbrev;
        hooks.module_dir = info.dir;
        hooks.shift = [&run] { return run.shift; };
        hooks.instrument = true;
        hooks.presets = true;
        hooks.modules = [&run] { return run.modules; };
        hooks.action = [&run](const std::string& action) { run.actions.push_back(action); };
        run.pages = schwung::SchwungPages::load(host, hooks, error);
        CHECK(run.pages != nullptr);
        if (!run.pages) { std::cerr << "schwung pages: " << error << '\n'; return false; }
        run.pages->enter();
        run.frames(15);
        return true;
    };

    auto found = schwung::scan_modules("build/test-modules");
    CHECK(found.size() == 1);
    if (found.empty()) return;
    {
        Run run;
        if (!start(found[0], run)) return;
        // Schwung's grid, on its first page of knobs: the whole screen its
        // own, its header band and footer pills where Schwung draws them.
        CHECK(run.s().view == "parampages" && run.s().kind == "knobs" && !run.pages->left());
        CHECK(run.lit(0, 0, 127, 6) > 20 && run.lit(0, 57, 127, 63) > 20);
        CHECK(run.s().footer.size() >= 2 && run.s().footer[0] == std::make_pair(std::string("JOG"), std::string("PAGE"))
              && run.s().footer[1].second == "MENU");
        // Knob 1 held and turned: written.
        double before = std::atof(run.module->get_now("level").c_str());
        run.touch(0, true);
        for (int n = 0; n < 4; ++n) run.cc(71, 1);
        run.frames(3);
        run.touch(0, false);
        run.frames(2);
        CHECK(std::atof(run.module->get_now("level").c_str()) > before);
        // The click with no knob held: the Sections picker, the wheel its;
        // Back closes it, and Back again leaves the pages.
        run.press(3);
        CHECK(run.s().picker && run.s().footer[0].second == "SECT");
        run.press(51);
        CHECK(!run.s().picker && !run.pages->left());
        run.press(51);
        CHECK(run.pages->left() && run.s().view == "chainedit");
        // In again: a fresh start, Back's answer cleared.
        run.pages->enter();
        run.frames(10);
        CHECK(!run.pages->left() && run.s().view == "parampages");
        // Its presets: a door; in, the wheel loads them; Back out of the door.
        CHECK(run.to("", "preset"));
        CHECK(run.s().footer[1].second == "ENTER");
        run.press(3);
        CHECK(run.s().footer[0].second == "PRST");
        run.cc(14, 1);
        run.frames(3);
        CHECK(run.module->get_now("preset") == "1");
        run.press(51);
        CHECK(run.s().footer[0].second == "PAGE" && !run.pages->left());
        // Schwung's Module page after the module's (no help.json: no Module
        // Help; no Clear Automation), Melodee's Auto Sample last: its row
        // pushed, Melodee asked.
        CHECK(run.to("Module"));
        CHECK(run.s().kind == "menu" && run.s().rows.size() == 4 && run.s().rows[0].first == "Add to List"
              && run.s().rows[1].first == "Swap Module" && run.s().rows[2].first == "Remove Module" && run.s().rows[3].first == "Auto Sample");
        run.press(3);
        for (int n = 0; n < 3; ++n) run.cc(14, 1);
        run.press(3);
        CHECK((run.actions == std::vector<std::string> {"auto_sample"}));
        // Shift + the wheel: a section, not a page (Envelope is one).
        CHECK(run.to("", "knobs"));
        std::string first = run.s().page;
        run.shift = true;
        run.cc(14, 1);
        run.shift = false;
        run.frames(2);
        CHECK(run.s().page == "Envelope" && run.s().page != first);
    }

    // A gate moved from outside the pages (Schimera's Mode, from a preset):
    // while the pages are up Schwung's controller keeps its plan; entered
    // again it starts over, as Schwung's host makes a new one on every
    // entry, and the level the gate opens is there.
    const std::string gated_dir = "build/test-modules-gated/sound_generators/gated";
    std::filesystem::create_directories(gated_dir);
    std::filesystem::copy_file("build/test-modules/sound_generators/fake/dsp.so", gated_dir + "/dsp.so", std::filesystem::copy_options::overwrite_existing);
    std::ofstream(gated_dir + "/module.json") << R"({"id": "gated", "name": "Gated", "abbrev": "GAT", "api_version": 2,
      "component_type": "sound_generator", "dsp": "dsp.so", "capabilities": {"midi_in": true,
      "chain_params": [
        {"key": "level", "name": "Level", "type": "float", "min": 0, "max": 1},
        {"key": "wave", "name": "Wave", "type": "enum", "options": ["Sine", "Square"]},
        {"key": "voices", "name": "Voices", "type": "int", "min": 1, "max": 8}],
      "ui_hierarchy": {"levels": {
        "root": {"name": "Gated", "params": [{"level": "a", "label": "A"}, {"level": "b", "label": "B"}]},
        "a": {"name": "A", "knobs": ["level"], "params": ["level"]},
        "b": {"name": "B", "knobs": ["voices"], "params": ["voices"], "visible_if": {"param": "wave", "equals": 0}}}}}})";
    auto gated = schwung::scan_modules("build/test-modules-gated");
    CHECK(gated.size() == 1);
    if (gated.empty()) return;
    Run g;
    if (!start(gated[0], g)) return;
    CHECK(!g.to("B")); // Square: B is hidden
    g.module->set_now("wave", "0");
    g.frames(8);
    CHECK(!g.to("B"));
    g.pages->enter();
    g.frames(8);
    CHECK(g.to("B"));
    // Starting over on a page by name (back from My Presets after a Load).
    CHECK(g.to("A"));
    g.pages->enter("B", false);
    g.frames(4);
    CHECK(g.s().page == "B");

    // The screens the grid hands a cell to, Schwung's own (shadow_ui.js's,
    // written again in host.js): a three-option enum's option list, a
    // string's keyboard.
    const std::string handoff_dir = "build/test-modules-handoff/sound_generators/handoff";
    std::filesystem::create_directories(handoff_dir);
    std::filesystem::copy_file("build/test-modules/sound_generators/fake/dsp.so", handoff_dir + "/dsp.so", std::filesystem::copy_options::overwrite_existing);
    std::ofstream(handoff_dir + "/module.json") << R"({"id": "handoff", "name": "Handoff", "abbrev": "HND", "api_version": 2,
      "component_type": "sound_generator", "dsp": "dsp.so", "capabilities": {"midi_in": true,
      "chain_params": [
        {"key": "table", "name": "Table", "type": "enum", "options": ["Sine", "Saw", "Organ"]},
        {"key": "searched", "name": "Searched", "type": "string"},
        {"key": "level", "name": "Level", "type": "float", "min": 0, "max": 1, "step": 0.01},
        {"key": "scope", "name": "Scope", "type": "canvas", "canvas_script": "scope.js"}],
      "ui_hierarchy": {"levels": {
        "root": {"name": "Handoff", "knobs": ["table", "searched", "level", "scope"], "params": ["table", "searched", "level", "scope"]}}}}})";
    // A drawn editor of the module's own, dived into from its cell (not a
    // page): the whole screen its, the wheel its onMidi's.
    std::ofstream(handoff_dir + "/scope.js") << R"(globalThis.canvas_overlay = {
  draw(ctx) { ctx.fillRect(0, 0, 20, 20, 1); ctx.print(30, 2, 'SCOPE', 1); },
  onMidi(ctx, msg) { if (msg.data[1] === 14) ctx.setParam('level', msg.data[2] < 64 ? '0.7' : '0.2'); },
};
)";
    auto handoff = schwung::scan_modules("build/test-modules-handoff");
    CHECK(handoff.size() == 1);
    if (handoff.empty()) return;
    {
        Run h;
        if (!start(handoff[0], h)) return;
        CHECK(h.s().view == "parampages" && h.s().kind == "knobs");
        const std::string page = h.s().page;
        // Table's knob held and the push: the option list, on the value set,
        // the grid's header band; nothing written while it moves, the wheel
        // one an option, a knob six detents one.
        h.touch(0, true);
        h.press(3);
        h.touch(0, false);
        CHECK(h.s().view == "enumpick" && h.s().title == "Table" && h.s().index == 0 && h.s().rows.size() == 3
              && h.s().rows[0].second == "*");
        CHECK(h.lit(0, 0, 127, 7) > 20);
        h.cc(14, 1);
        h.cc(14, 1);
        CHECK(h.s().index == 2 && h.module->get_now("table") == "0");
        for (int n = 0; n < 6; ++n) h.cc(72, 127);
        CHECK(h.s().index == 1);
        h.press(3); // set: back on the grid, on its page
        CHECK(h.s().view == "parampages" && h.s().page == page && h.module->get_now("table") == "1");
        // Back is a true cancel.
        h.touch(0, true);
        h.press(3);
        h.touch(0, false);
        CHECK(h.s().view == "enumpick" && h.s().index == 1);
        h.cc(14, 1);
        h.press(51);
        CHECK(h.s().view == "parampages" && h.module->get_now("table") == "1");
        // Searched's: Schwung's keyboard over its list editor, the value
        // given; the knob under a hand still turns its parameter; OK writes
        // it, and a new grid is back on the page it left.
        h.touch(1, true);
        h.press(3);
        h.touch(1, false);
        CHECK(h.s().typing && h.s().view == "hierarch" && h.s().text.empty());
        CHECK(h.lit(0, 12, 127, 12) > 120); // the keyboard's rule under its title
        h.cc(14, 1);
        h.cc(14, 1);
        h.press(3); // c
        CHECK(h.s().text == "c");
        double level = std::atof(h.module->get_now("level").c_str());
        h.touch(2, true);
        for (int n = 0; n < 4; ++n) h.cc(73, 1);
        h.frames(3);
        h.touch(2, false);
        CHECK(std::atof(h.module->get_now("level").c_str()) > level && h.s().typing);
        h.cc(14, 63); // to OK, the last
        h.press(3);
        CHECK(!h.s().typing && h.s().view == "parampages" && h.s().page == page && h.module->get_now("searched") == "c");
        // Back on the keyboard: nothing written.
        h.touch(1, true);
        h.press(3);
        h.touch(1, false);
        CHECK(h.s().typing && h.s().text == "c");
        h.cc(14, 1);
        h.press(3); // "cb"
        CHECK(h.s().text == "cb");
        h.press(51);
        CHECK(!h.s().typing && h.s().view == "parampages" && h.module->get_now("searched") == "c");
        // Scope's: the module's own editor, the whole screen; the wheel its;
        // the push (it is not enterable) back to the grid, on its page.
        h.touch(3, true);
        h.press(3);
        h.touch(3, false);
        CHECK(h.s().view == "canvas" && h.lit(0, 0, 19, 19) == 400);
        h.cc(14, 1);
        CHECK(h.module->get_now("level") == "0.7" && h.s().view == "canvas");
        h.press(3);
        CHECK(h.s().view == "parampages" && h.s().page == page);
        // Back too.
        h.touch(3, true);
        h.press(3);
        h.touch(3, false);
        CHECK(h.s().view == "canvas");
        h.press(51);
        CHECK(h.s().view == "parampages" && h.s().page == page);
    }

    // A file's cell: held and pushed, Schwung's file browser (folders
    // first, the filter's files); turned, the files in the set one's folder,
    // letting go loads the one it is on.
    const std::string files_root = std::filesystem::absolute("build/test-browse").string();
    std::filesystem::create_directories(files_root + "/kit");
    for (const char* name : {"a.wav", "b.wav", "notes.txt"}) std::ofstream(files_root + "/" + name) << "x";
    const std::string files_dir = "build/test-modules-files/sound_generators/files";
    std::filesystem::create_directories(files_dir);
    std::filesystem::copy_file("build/test-modules/sound_generators/fake/dsp.so", files_dir + "/dsp.so", std::filesystem::copy_options::overwrite_existing);
    std::ofstream(files_dir + "/module.json") << R"({"id": "files", "name": "Files", "abbrev": "FIL", "api_version": 2,
      "component_type": "sound_generator", "dsp": "dsp.so", "capabilities": {"midi_in": true,
      "chain_params": [
        {"key": "searched", "name": "Sample", "type": "filepath", "root": ")" + files_root + R"(", "filter": [".wav"]},
        {"key": "level", "name": "Level", "type": "float", "min": 0, "max": 1, "step": 0.01}],
      "ui_hierarchy": {"levels": {"root": {"name": "Files", "knobs": ["searched", "level"], "params": ["searched", "level"]}}}}})";
    auto files = schwung::scan_modules("build/test-modules-files");
    CHECK(files.size() == 1);
    if (files.empty()) return;
    {
        Run f;
        if (!start(files[0], f)) return;
        f.touch(0, true);
        f.press(3);
        f.touch(0, false);
        CHECK(f.s().view == "filepathbrowser" && f.s().title == "Sample" && f.s().rows.size() == 3 && f.s().rows[0].first == "[kit]"
              && f.s().rows[1].first == "a.wav" && f.s().rows[2].first == "b.wav");
        f.cc(14, 1);
        f.press(3);
        CHECK(f.s().view == "parampages" && f.module->get_now("searched") == files_root + "/a.wav");
        f.touch(0, true);
        f.cc(71, 1);
        CHECK(f.s().view == "fileflat" && f.s().title == "test-browse" && f.s().rows.size() == 2 && f.s().index == 0
              && f.s().rows[0].second == "*");
        for (int n = 0; n < 6; ++n) f.cc(71, 1);
        CHECK(f.s().index == 1 && f.module->get_now("searched") == files_root + "/a.wav");
        f.touch(0, false);
        CHECK(f.s().view == "parampages" && f.module->get_now("searched") == files_root + "/b.wav");
        // Back in the browser: nothing chosen.
        f.touch(0, true);
        f.press(3);
        f.touch(0, false);
        CHECK(f.s().view == "filepathbrowser" && f.s().index == 2);
        f.press(51);
        CHECK(f.s().view == "parampages" && f.module->get_now("searched") == files_root + "/b.wav");
    }

    // A module that declares no ui_hierarchy, while it says it is loading:
    // Schwung's "Loading..." screen, asked again on its cadence; loaded, it
    // has none: Schwung's preset browser; Back out.
    const std::string plain_dir = "build/test-modules-plain/sound_generators/plain";
    std::filesystem::create_directories(plain_dir);
    std::filesystem::copy_file("build/test-modules/sound_generators/fake/dsp.so", plain_dir + "/dsp.so", std::filesystem::copy_options::overwrite_existing);
    std::ofstream(plain_dir + "/module.json") << R"({"id": "plain", "name": "Plain", "abbrev": "PLN", "api_version": 2,
      "component_type": "sound_generator", "dsp": "dsp.so", "capabilities": {"midi_in": true,
      "chain_params": [{"key": "level", "name": "Level", "type": "float", "min": 0, "max": 1}]}})";
    auto plain = schwung::scan_modules("build/test-modules-plain");
    CHECK(plain.size() == 1);
    if (plain.empty()) return;
    {
        Run p;
        p.answers["is_loading"] = "1";
        if (!start(plain[0], p)) return;
        CHECK(p.s().view == "comploading" && p.lit(0, 0, 127, 9) > 10);
        p.answers.clear();
        for (int n = 0; n < 120 && p.s().view == "comploading"; ++n) p.frames(1);
        CHECK(p.s().view == "compedit" && !p.pages->left());
        p.press(51);
        CHECK(p.pages->left() && p.s().view == "chainedit");
    }

    // The Module page's screens, Schwung's own (shadow_ui.js's, written
    // again in host.js), Schwung's files in a folder of the test's: Module
    // Help (help.json's topics; Back off them, Module with its menu open),
    // Add to List (Schwung's module_lists.json), the module picker (Melodee's
    // modules of the kind; Back: My Presets, its menu open; another module
    // asked of Melodee over Schwung's loading screen), None and Remove
    // Module (asked of Melodee, no question).
    {
        OwnSchwung own("test-schwung-trailing");
        const std::string helped_root = "build/test-modules-help", helped_dir = helped_root + "/sound_generators/helped";
        std::filesystem::remove_all(helped_root);
        std::filesystem::create_directories(helped_dir);
        std::filesystem::copy("build/test-modules/sound_generators/fake", helped_dir, std::filesystem::copy_options::recursive);
        {
            std::ifstream in(helped_dir + "/module.json");
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            text.replace(text.find("\"fake\""), 6, "\"helped\"");
            text.replace(text.find("Fake Synth"), 10, "Helped");
            std::ofstream(helped_dir + "/module.json") << text;
        }
        std::ofstream(helped_dir + "/help.json") << R"({"title": "Helped", "children": [
          {"title": "Overview", "lines": ["A stand-in module", "for the tests"]},
          {"title": "Controls", "children": [{"title": "Knobs", "lines": ["Turn them"]}]}]})";
        auto helped = schwung::scan_modules(helped_root);
        CHECK(helped.size() == 1);
        if (helped.empty()) return;
        Run t;
        t.modules = R"([{"id": "helped", "name": "Helped", "abbrev": "HLP", "component_type": "sound_generator", "subcategory": ""},
                        {"id": "other", "name": "Another", "abbrev": "", "component_type": "sound_generator", "subcategory": ""},
                        {"id": "fx-one", "name": "An Effect", "abbrev": "", "component_type": "audio_fx", "subcategory": ""}])";
        if (!start(helped[0], t)) return;
        auto module_rows = [&] {
            std::vector<std::string> labels;
            for (const auto& row : t.s().rows) labels.push_back(row.first);
            return labels;
        };
        CHECK(t.to("Module"));
        CHECK((module_rows() == std::vector<std::string> {"Module Help", "Add to List", "Swap Module", "Remove Module", "Auto Sample"}));
        // Module Help.
        t.press(3);
        t.press(3);
        CHECK(t.s().view == "globalsettings" && t.s().title == "Help: Helped" && t.s().rows.size() == 2 && t.s().rows[1].first == "Controls");
        CHECK(t.lit(0, 0, 127, 9) > 10 && t.lit(0, 56, 127, 63) > 10); // its header and its "Back: Helped"
        t.press(3); // Overview: its text
        CHECK(t.s().view == "globalsettings" && t.s().title == "Overview" && t.s().rows.empty());
        t.press(51);
        t.cc(14, 1);
        t.press(3); // Controls: a list of its own
        CHECK(t.s().title == "Controls" && t.s().rows.size() == 1 && t.s().rows[0].first == "Knobs");
        t.press(51);
        t.press(51);
        CHECK(t.s().view == "parampages" && t.s().page == "Module" && t.wheel() && !t.pages->left());
        // Add to List: Favorites ticked, Schwung's file written; Back: the
        // Module page, its menu open, the row counting the list.
        t.cc(14, 1);
        t.press(3);
        CHECK(t.s().view == "modulelists" && t.s().rows.size() == 3 && t.s().rows[0] == std::make_pair(std::string("Favorites"), std::string())
              && t.s().rows[2].first == "Edit Lists...");
        t.press(3);
        CHECK(t.s().rows[0].second == "*");
        {
            std::ifstream in(own.root + "/module_lists.json");
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            CHECK(has(text, "\"Favorites\"") && has(text, "\"helped\""));
        }
        t.press(51);
        CHECK(t.s().view == "parampages" && t.s().page == "Module" && t.wheel() && t.s().rows.size() == 5
              && t.s().rows[1] == std::make_pair(std::string("Add to List"), std::string("1")));
        // Swap Module (a new grid: its menu on the first row): the picker,
        // on the module loaded.
        t.cc(14, 1);
        t.cc(14, 1);
        t.press(3);
        CHECK(t.s().view == "compselect" && t.s().title == "S2 > Synth" && t.s().rows.size() == 5 && t.s().index == 4);
        CHECK(t.s().rows.size() == 5 && t.s().rows[0] == std::make_pair(std::string("List"), std::string("All"))
              && t.s().rows[1] == std::make_pair(std::string("Sort"), std::string("A-Z")) && t.s().rows[2].first == "None"
              && t.s().rows[3].first == "Another" && t.s().rows[4] == std::make_pair(std::string("Helped"), std::string("*")));
        CHECK(t.lit(0, 0, 127, 7) > 10);
        t.press(51); // Back: the grid again, on My Presets, its menu open
        CHECK(t.s().view == "parampages" && t.s().page == "My Presets" && t.wheel() && t.actions.empty());
        // Another: asked of Melodee, Schwung's loading screen up until the
        // new module's pages are in (Back: out to the Device View).
        CHECK(t.to("Module"));
        t.press(3);
        t.cc(14, 1);
        t.cc(14, 1);
        t.press(3);
        CHECK(t.s().view == "compselect");
        t.cc(14, 127);
        t.press(3);
        t.frames(3);
        CHECK(t.s().view == "comploading" && (t.actions == std::vector<std::string> {"swap other"}) && t.lit(0, 0, 127, 9) > 10);
        t.frames(10);
        CHECK(t.s().view == "comploading" && !t.pages->left());
        t.press(51);
        CHECK(t.pages->left());
        // None: removed, asked of Melodee; and so does Remove Module's row.
        t.pages->enter();
        t.frames(10);
        CHECK(t.to("Module"));
        t.press(3);
        t.cc(14, 1);
        t.cc(14, 1);
        t.press(3);
        t.cc(14, 127);
        t.cc(14, 127);
        CHECK(t.s().view == "compselect" && t.s().index == 2);
        t.press(3);
        CHECK(t.actions.back() == "remove" && t.pages->left());
        t.pages->enter();
        t.frames(10);
        CHECK(t.to("Module"));
        t.press(3);
        for (int n = 0; n < 3; ++n) t.cc(14, 1);
        t.press(3);
        CHECK(t.actions.size() == 3 && t.actions.back() == "remove" && t.pages->left());
    }
}

void test_schwung_modules() {
    // Schwung's module API, against the tests' stand-in module
    // (tests/fake_module, built into build/test-modules by the Makefile).
    using Kind = schwung::ModuleParam::Kind;
    const std::string root = "build/test-modules";
    auto found = schwung::scan_modules(root);
    CHECK(found.size() == 1);
    if (found.empty()) return;
    const auto& info = found[0];
    CHECK(info.id == "fake" && info.name == "Fake Synth" && info.abbrev == "FAKE" && info.api == 2);
    CHECK(info.dsp == root + "/sound_generators/fake/dsp.so");
    std::string error;
    auto loaded = schwung::LoadedModule::load(info, error);
    CHECK(loaded && error.empty());
    if (!loaded) { std::cerr << "fake module: " << error << '\n'; return; }
    // Its parameters: chain_params' four (a file path is no knob), attack,
    // described in its menu instead, and the table chosen from a list, first;
    // its page, which root's menu lists as Webstream's does, no value.
    CHECK(loaded->params.size() == 7 && !loaded->param("sample") && !loaded->param("") && !loaded->param("browse"));
    CHECK(loaded->params.front().key == "table" && loaded->params.front().selector);
    // Its menu: root, then the levels root links to.
    CHECK(loaded->levels.size() == 3 && loaded->levels[0].name == "Fake" && loaded->levels[1].id == "env" && loaded->levels[2].id == "tables");
    CHECK(loaded->levels[0].items.size() == 5 && loaded->levels[0].items[2].kind == schwung::MenuItem::Kind::Level
          && loaded->levels[0].items[2].label == "Envelope");
    CHECK(loaded->levels[2].items_param == "table_list" && loaded->levels[2].navigate_to == "root");
    // Its knob pages: an empty knob kept in its place, the preset list no
    // knob (it has the jogwheel), a level without knobs no page.
    CHECK(loaded->pages.size() == 3 && loaded->pages[0].name == "Fake" && loaded->pages[1].name == "Envelope" && loaded->pages[1].level == 1);
    CHECK((loaded->pages[0].knobs == std::vector<std::string> {"level", "wave", "", "voices"}));
    // Its own page, drawn by its script, last (it does not ask to be first),
    // with root's knobs.
    CHECK(loaded->canvases.size() == 1 && loaded->canvases[0].as_page && loaded->canvases[0].enterable
          && loaded->canvases[0].script == info.dir + "/page.js" && loaded->canvases[0].extra_keys == std::vector<std::string> {"level"});
    CHECK(loaded->pages[2].canvas == 0 && loaded->pages[2].name == "Browse" && loaded->pages[2].knobs == loaded->pages[0].knobs);
    // An action, not a value.
    auto* go = loaded->param("go");
    CHECK(go && go->trigger() && go->shown() == "PUSH" && !loaded->param("level")->trigger());
    // Each value as the module reports it once created.
    auto* attack = loaded->param("attack");
    CHECK(attack && attack->short_name == "ATK" && attack->label == "Attack" && attack->max == 2 && std::abs(attack->value - 0.1) < 1e-6);
    auto* wave = loaded->param("wave");
    CHECK(wave && wave->label == "Waveform");
    CHECK(wave && wave->kind == Kind::Enum && wave->value == 1 && wave->shown() == "Square" && wave->text() == "1");
    if (wave) {
        wave->turn(-1, false);
        CHECK(wave->text() == "0" && wave->shown() == "Sine");
        wave->turn(-5, false);
        CHECK(wave->value == 0);
        wave->take("Square"); // an answer by name
        CHECK(wave->value == 1);
    }
    auto* level = loaded->param("level");
    CHECK(level && std::abs(level->value - 0.5) < 1e-6);
    if (level) {
        level->turn(10, false);
        CHECK(std::abs(level->value - 0.6) < 1e-9 && level->text() == "0.6" && level->shown() == "60%");
        level->turn(1, true); // Shift: a tenth of a step
        CHECK(std::abs(level->value - 0.601) < 1e-9);
    }
    auto* voices = loaded->param("voices");
    CHECK(voices && voices->kind == Kind::Int && voices->value == 4);
    if (voices) { voices->turn(10, false); CHECK(voices->value == 8); }
    CHECK(loaded->preset_param == "preset" && loaded->preset_count == 10 && loaded->preset_name == "Fake 0");
    auto* preset = loaded->param("preset");
    CHECK(preset && preset->max == 9); // its max_param, preset_count, less one
    // What the host tells it of the tempo, through get_bpm() and through
    // schwung_move_info(), which it finds in the process.
    schwung::set_module_tempo(97.0f);
    CHECK(loaded->get_now("bpm") == "97" && loaded->get_now("tempo") == "97");
    schwung::set_module_tempo(120.0f);

    // Played as the audio thread plays it: notes, pressure, a parameter set
    // and reads answered on the next block.
    schwung::SynthPlayer player;
    CHECK(player.set_module(loaded.get()));
    AudioBlock in {}, out {};
    out.fill(0);
    player.render(in, out, 1.0f);
    CHECK(player.live() && peak_of(out) == 0);
    player.note_on(60, 127);
    out.fill(0);
    player.render(in, out, 1.0f);
    int32_t loud = peak_of(out);
    CHECK(loud > to_s32(0.1f));
    player.pressure(60, 127);
    player.ask("pressure");
    player.ask("note");
    out.fill(0);
    player.render(in, out, 1.0f);
    CHECK(peak_of(out) > loud);
    schwung::SynthPlayer::Answer answer;
    CHECK(player.answer(answer) && std::string(answer.key) == "pressure" && std::string(answer.value) == "127");
    CHECK(player.answer(answer) && std::string(answer.key) == "note" && std::string(answer.value) == "60");
    player.set("level", "0.25");
    player.ask("level");
    player.note_off(60);
    out.fill(0);
    player.render(in, out, 1.0f);
    CHECK(peak_of(out) == 0);
    CHECK(player.answer(answer) && std::string(answer.key) == "level" && std::string(answer.value) == "0.25");
    // More asks than the queues hold at once (a preset change asks Surge for
    // some 300 values): none dropped, each answered as room is made. The
    // preset's name, asked first, comes back among the first, not after them all.
    {
        for (int n = 0; n < 300; ++n) player.ask("value" + std::to_string(n));
        player.ask("value200"); // still waiting: asked once
        player.ask("preset_name", true);
        CHECK(player.waiting_asks() > 0);
        int answers = 0, name_at = -1;
        std::string name;
        for (int block = 0; block < 400 && (player.waiting_asks() || answers < 301); ++block) {
            player.render(in, out, 1.0f);
            while (player.answer(answer)) {
                if (std::string(answer.key) == "preset_name") { name = answer.value; name_at = answers; }
                ++answers;
            }
            player.send_asks(); // as the service does
        }
        CHECK(answers == 301 && !player.waiting_asks());
        CHECK(name == "Fake 0" && name_at >= 0 && name_at < 80);
        // A module replaced: its keys still waiting are forgotten.
        for (int n = 0; n < 100; ++n) player.ask("value" + std::to_string(n));
        CHECK(player.waiting_asks() > 0);
        player.drop_asks();
        CHECK(!player.waiting_asks());
        for (int block = 0; block < 40; ++block) {
            player.render(in, out, 1.0f);
            while (player.answer(answer)) {}
        }
    }
    // A call that holds the audio thread up is reported, with what it was.
    schwung::SynthPlayer::Slow slow;
    CHECK(!player.slow(slow)); // nothing slow so far
    player.set("stall", "3");
    player.render(in, out, 1.0f);
    CHECK(player.slow(slow) && std::string(slow.what) == "set stall=3" && slow.us >= 3000);
    // A source (a stream, no MIDI) plays on the player's own thread, ahead:
    // a stall of its holds that thread up, never the audio thread.
    {
        schwung::SynthPlayer streaming;
        loaded->source = true;
        CHECK(streaming.set_module(loaded.get()));
        streaming.note_on(60, 127); // to its thread, in order
        int32_t heard = 0;
        for (int block = 0; block < 60; ++block) {
            out.fill(0);
            streaming.render(in, out, 1.0f);
            heard = std::max(heard, peak_of(out));
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        CHECK(heard > to_s32(0.05f)); // level 0.25, set above
        streaming.set("stall", "80"); // its thread waits 80 ms, past its 35 ms lead
        double slowest_ms = 0;
        // Until its lead has run out (a slow machine may take longer to get there).
        for (int block = 0; block < 30 || (block < 300 && !streaming.stream_late()); ++block) {
            auto begun = std::chrono::steady_clock::now();
            out.fill(0);
            streaming.render(in, out, 1.0f);
            slowest_ms = std::max(slowest_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begun).count());
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        CHECK(slowest_ms < 5);             // the audio thread was never held
        CHECK(streaming.stream_late() > 0); // and the stream ran dry for a moment instead
        schwung::SynthPlayer::Slow stalled;
        bool reported = false;
        bool small_reported = false;
        while (streaming.slow(stalled)) {
            reported |= std::string(stalled.what) == "set stall=80";
            small_reported |= stalled.us < schwung::SynthPlayer::source_slow_us;
        }
        CHECK(reported && !small_reported); // ahead of time, only a stall that eats into the lead
        // Let go: its thread hands the commands back, and the module.
        CHECK(streaming.set_module(nullptr));
        schwung::LoadedModule* back = nullptr;
        for (int tries = 0; tries < 100 && !back; ++tries) {
            streaming.render(in, out, 1.0f);
            back = streaming.retired();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(back == loaded.get());
        streaming.note_off(60);
        loaded->source = false;
    }
    loaded->api->on_midi(loaded->instance, std::array<uint8_t, 3> {0x80, 60, 0}.data(), 3, 0);

    // Let go: handed back, to be destroyed off the audio thread.
    CHECK(!player.retired());
    CHECK(player.set_module(nullptr));
    player.render(in, out, 1.0f);
    CHECK(!player.live() && player.retired() == loaded.get());
}

void test_schwung_display() {
    // Schwung's screen, rule by rule as its js_display.c has them
    // (schwung_display.h), then the same through the JS globals Schwung's
    // own screen code calls.
    using schwung::SchwungDisplay;
    auto lit = [](const SchwungDisplay& d) {
        std::vector<std::pair<int, int>> on;
        for (int y = 0; y < SchwungDisplay::height; ++y)
            for (int x = 0; x < SchwungDisplay::width; ++x)
                if (d.pixel(x, y)) on.emplace_back(x, y);
        return on;
    };
    using Points = std::vector<std::pair<int, int>>;
    SchwungDisplay d;
    // A line's pixels depend on the end it starts from.
    d.draw_line(0, 0, 2, 1, 1);
    CHECK((lit(d) == Points {{0, 0}, {1, 0}, {2, 1}}));
    d.clear();
    d.draw_line(2, 1, 0, 0, 1);
    CHECK((lit(d) == Points {{0, 0}, {1, 1}, {2, 1}}));
    d.clear();
    d.draw_line(5, 9, 5, 7, 1); // a vertical run, both ends in
    CHECK((lit(d) == Points {{5, 7}, {5, 8}, {5, 9}}));
    d.clear();
    d.draw_line(3, 3, 3, 3, 7); // any colour but 0 is white; a point is one pixel
    CHECK((lit(d) == Points {{3, 3}}));
    // Rectangles: nothing for a size <= 0; clipped at the edges.
    d.clear();
    d.fill_rect(0, 0, 0, 5, 1);
    d.fill_rect(0, 0, 5, -1, 1);
    d.draw_rect(0, 0, -2, 2, 1);
    CHECK(lit(d).empty());
    d.fill_rect(126, 62, 5, 5, 1);
    CHECK((lit(d) == Points {{126, 62}, {127, 62}, {126, 63}, {127, 63}}));
    d.clear();
    d.draw_rect(1, 1, 3, 3, 1);
    CHECK(lit(d).size() == 8 && !d.pixel(2, 2));
    // Circles: a point at r 0, a plus at r 1; the outline is one pixel per
    // row and per column, unioned; an arc runs clockwise from twelve o'clock.
    d.clear();
    d.fill_circle(10, 10, 0, 1);
    CHECK((lit(d) == Points {{10, 10}}));
    d.clear();
    d.fill_circle(10, 10, 1, 1);
    CHECK((lit(d) == Points {{10, 9}, {9, 10}, {10, 10}, {11, 10}, {10, 11}}));
    d.clear();
    d.draw_circle(20, 20, 4, 1);
    CHECK(d.pixel(20, 16) && d.pixel(24, 20) && d.pixel(20, 24) && d.pixel(16, 20) && !d.pixel(20, 20));
    d.clear();
    d.draw_arc(20, 20, 4, 0, 90, 1); // twelve to three o'clock
    CHECK(d.pixel(20, 16) && d.pixel(24, 20) && !d.pixel(16, 20) && !d.pixel(20, 24));
    d.clear();
    d.draw_arc(20, 20, 4, 450, 90, 1); // 450 is 90: three to six o'clock
    CHECK(d.pixel(24, 20) && d.pixel(20, 24) && !d.pixel(20, 16) && !d.pixel(16, 20));
    d.clear();
    d.draw_arc(20, 20, 4, 0, 0, 1);
    CHECK(lit(d).empty());

    // The font: Schwung's own (the Move's, or its table of it in the tests'
    // copy, tools/dependencies.py).
    if (!std::filesystem::exists(SchwungDisplay::root() + "/host/font.png")) {
        std::cerr << "schwung display: no Schwung font (MELODEE_SCHWUNG_ROOT), text skipped\n";
        return;
    }
    CHECK(d.text_width("Hi") == 10);    // H 5 + 1, i 3 + 1
    CHECK(d.text_width("\xc2\xb0") == 5); // UTF-8's lead byte has no glyph (1), then ° (3 + 1)
    CHECK(d.text_width("\xc3\xa4") == 2); // ä never draws
    CHECK(d.font_height() == 7);
    d.clear();
    d.print(4, 2, "!", 1); // trimmed to its ink, drawn from y down
    CHECK((lit(d) == Points {{4, 2}, {4, 3}, {4, 4}, {4, 5}, {4, 6}, {4, 8}}));
    d.fill_rect(0, 20, 20, 9, 1);
    d.print(1, 21, "!", 0); // only the ink is written: black on white
    CHECK(!d.pixel(1, 21) && d.pixel(2, 21) && d.pixel(0, 21));
    auto packed = d.packed(); // Schwung's packed screen: a byte a column of 8 rows
    CHECK(packed[4] == ((1 << 2) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 6)) && packed[128 + 4] == 1);

    // The globals, as Schwung's bindings answer: too few arguments draw
    // nothing (fill_rect needs five, print four); the line and circles
    // default to white; text_width counts as above.
    std::vector<std::string> sets;
    schwung::CanvasPage::Host host;
    host.get = [](const std::string&) { return std::string(); };
    host.set = [&](const std::string& key, const std::string& value) { sets.push_back(key + "=" + value); };
    std::string error;
    auto page = schwung::CanvasPage::load_source(R"(
        globalThis.canvas_overlay = { drawPage(ctx) {
            clear_screen();
            fill_rect(0, 0, 4, 4);
            fill_rect(0, 10, 2, 2, 1);
            print(10, 0, "A");
            print(10, 10, "A", 1);
            draw_line(30, 0, 30, 2);
            fill_circle(40, 5, 0);
            draw_arc(50, 10, 2, 0, 90);
            set_pixel(60, 0);
            set_pixel(60, 1, 1);
            ctx.setParam("width", String(text_width("Hi")));
            ctx.setParam("names", [fill_rect.name, print.name, draw_line.name].join());
            ctx.setParam("fonts", String(set_font("/no/such.png")) + "," + get_font_height());
        } };)", "globals.js", host, error);
    CHECK(page && error.empty());
    if (!page) { std::cerr << "globals.js: " << error << '\n'; return; }
    juce::Image screen(juce::Image::ARGB, 128, 64, true);
    {
        juce::Graphics g(screen);
        schwung::CanvasPage::Frame frame;
        frame.clear = false;
        page->draw(g, {}, frame);
    }
    const auto& on = page->screen();
    CHECK(!on.pixel(0, 0) && on.pixel(0, 10) && on.pixel(1, 11));       // four arguments: nothing
    CHECK(!on.pixel(12, 0) && on.pixel(12, 10));                        // three: nothing
    CHECK(on.pixel(30, 0) && on.pixel(30, 2) && on.pixel(40, 5));       // white by default
    CHECK(on.pixel(50, 8) && on.pixel(52, 10) && !on.pixel(48, 10));    // its quarter
    CHECK(!on.pixel(60, 0) && on.pixel(60, 1));                         // set_pixel needs three
    CHECK((sets == std::vector<std::string> {"width=10", "names=fill_rect,print,draw_line", "fonts=false,7"}));
}

void test_canvas_page() {
    // A module's own page script, hosted as Schwung hosts it.
    struct Calls { std::vector<std::string> sets; std::string title, initial, opened; int changed = 0; } calls;
    schwung::CanvasPage::Host host;
    host.get = [](const std::string& key) { return key == "level" ? std::string("0.42") : std::string(); };
    host.set = [&](const std::string& key, const std::string& value) { calls.sets.push_back(key + "=" + value); };
    host.text_entry = [&](const std::string& title, const std::string& initial) { calls.title = title; calls.initial = initial; };
    host.open_file = [&](const std::string& path) { calls.opened = path; };
    host.changed = [&] { ++calls.changed; };
    std::string error;
    auto page = schwung::CanvasPage::load("tests/fake_module/page.js", host, error);
    CHECK(page && error.empty());
    if (!page) { std::cerr << "page.js: " << error << '\n'; return; }
    juce::Image screen(juce::Image::ARGB, 128, 64, true);
    {
        juce::Graphics g(screen);
        page->draw(g, {{"level", "0.5"}});
    }
    CHECK(page->pixel(0, 0) && page->pixel(9, 9) && !page->pixel(10, 10)); // its block
    CHECK(page->pixel(50, 30) && !page->pixel(42, 30));                     // the value it was given, not asked for
    CHECK(page->pixel(1, 41));                                              // QuickJS's std module, imported
    CHECK(screen.getPixelAt(0, 0).getBrightness() > 0.5f && screen.getPixelAt(64, 50).getBrightness() < 0.5f);
    page->midi(0xb0, 14, 1);
    page->midi(0xb0, 3, 127);
    CHECK((calls.sets == std::vector<std::string> {"level=0.9"}) && calls.title == "Search" && calls.initial == "ab");
    page->text_entered("drums", false);
    page->text_entered("ignored", true);
    CHECK(calls.sets.size() == 2 && calls.sets[1] == "searched=drums");
    CHECK(page->back());  // a level up
    CHECK(!page->back()); // at its top
    CHECK(calls.changed == 6); // each gesture, not the draw
    // What the page keeps in ctx.state goes with the module and comes back
    // onto a new page: here a level down, as it was left.
    page->midi(0xb0, 3, 127);
    auto kept = page->saved_state();
    CHECK(kept.find("\"depth\":1") != std::string::npos);
    auto again = schwung::CanvasPage::load("tests/fake_module/page.js", host, error);
    CHECK(again != nullptr);
    if (again) {
        CHECK(again->saved_state().empty()); // nothing kept yet
        again->restore_state("not json");
        again->restore_state("[1, 2]");
        again->restore_state(kept);
        CHECK(again->back() && !again->back());
        CHECK(again->saved_state() == "{\"depth\":0}");
    }
    // A script that throws is reported and not called again; one that does
    // not parse, or sets no page, is refused.
    std::filesystem::create_directories("build/test-pages");
    std::ofstream("build/test-pages/throws.js") << "let n = 0; globalThis.canvas_overlay = { drawPage(ctx) { n++; ctx.setParam('n', String(n)); throw new Error('boom'); } };\n";
    std::ofstream("build/test-pages/broken.js") << "globalThis.canvas_overlay = { drawPage( };\n";
    std::ofstream("build/test-pages/none.js") << "const x = 1;\n";
    calls.sets.clear();
    auto throws = schwung::CanvasPage::load("build/test-pages/throws.js", host, error);
    CHECK(throws != nullptr);
    if (throws) {
        juce::Graphics g(screen);
        throws->draw(g, {});
        throws->draw(g, {});
        CHECK((calls.sets == std::vector<std::string> {"n=1"}));
    }
    CHECK(!schwung::CanvasPage::load("build/test-pages/broken.js", host, error) && !error.empty());
    CHECK(!schwung::CanvasPage::load("build/test-pages/none.js", host, error) && has(error, "canvas_overlay"));
    CHECK(!schwung::CanvasPage::load("build/test-pages/missing.js", host, error));
    // What a draw is told, as Schwung's shadow UI tells it: one script draws
    // several pages and tells them apart by the key (Schimera's four), lays
    // itself out from ctx.width and ctx.height, and is given its knobs.
    std::ofstream("build/test-pages/frame.js")
        << "globalThis.canvas_overlay = { drawPage(ctx, o) {\n"
           "  if (o.key !== 'shape') return;\n"
           "  ctx.setParam('seen', [o.key, o.width, o.height, ctx.width, ctx.height, o.keys.join('|'), o.values.jaw, o.base.jaw, o.touched].join(','));\n"
           "  ctx.setPixel(ctx.width - 1, ctx.height - 1, 1);\n"
           "} };\n";
    calls.sets.clear();
    auto framed = schwung::CanvasPage::load("build/test-pages/frame.js", host, error);
    CHECK(framed != nullptr);
    if (framed) {
        juce::Graphics g(screen);
        schwung::CanvasPage::Frame frame;
        frame.key = "line";
        framed->draw(g, {}, frame);
        CHECK(calls.sets.empty() && !framed->pixel(127, 63)); // another page's key: it draws nothing
        frame.key = "shape";
        frame.keys = {"jaw", "lips"};
        frame.height = 47;
        framed->draw(g, {{"jaw", "0.25"}}, frame);
        CHECK((calls.sets == std::vector<std::string> {"seen=shape,128,47,128,47,jaw|lips,0.25,0.25,-1"}));
        CHECK(framed->pixel(127, 46) && !framed->pixel(127, 63));
    }
}


// The speech client (src/move/speech.*) against Schwung's contract
// (move/schwung_tts.h), the sidecar's part played here: nothing before the
// user's settings, the request seqlocked, the old utterance's audio dropped
// until the sidecar acts on the new one, then mixed in, saturating.
void test_speech() {
    namespace tts = move::schwung_tts;
    std::string segment = "/melodee-tests-tts-" + std::to_string(getpid());
    {
        move::Speech none;
        CHECK(!none.start("/nonexistent/schwung-tts", segment));
        CHECK(std::string(none.state()) == "none");
    }
    move::Speech speech;
    CHECK(speech.start("/bin/true", segment)); // a sidecar that ends at once: its part is played below
    int fd = shm_open(segment.c_str(), O_RDWR, 0);
    CHECK(fd >= 0);
    if (fd < 0) return;
    auto* s = static_cast<tts::Shared*>(mmap(nullptr, sizeof(tts::Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    close(fd);
    CHECK(s->magic == tts::magic && s->version == tts::version);
    CHECK(!speech.ready() && !speech.say("early"));
    // The sidecar's state: the user's settings, screen reader on.
    s->state = tts::Settings {1, 70, tts::engine_espeak, 1.0f, 110.0f};
    __atomic_store_n(&s->state_seq, 1u, __ATOMIC_RELEASE);
    CHECK(speech.enabled() && std::string(speech.state()) == "on");
    // Audio of an utterance before: in the ring when the new one is asked for.
    for (uint32_t n = 0; n < 256; ++n) s->ring[n] = 500;
    __atomic_store_n(&s->audio_write, 256u, __ATOMIC_RELEASE);
    CHECK(speech.say("Tempo."));
    CHECK(s->speak_count == 1 && std::string(s->text) == "Tempo." && s->req_seq % 2 == 0 && s->want.volume == 70);
    move::AudioBlock out {};
    speech.mix(out);
    CHECK(std::all_of(out.begin(), out.end(), [](int32_t v) { return v == 0; }));
    // The sidecar acts on it: the new audio from where the ring stands.
    s->discard_until = s->audio_write;
    for (uint32_t n = 0; n < 256; ++n) s->ring[(256 + n) & (tts::ring_samples - 1)] = 1000;
    __atomic_store_n(&s->audio_write, 512u, __ATOMIC_RELEASE);
    __atomic_store_n(&s->speak_ack, 1u, __ATOMIC_RELEASE);
    out.fill(0);
    out[0] = INT32_MAX - 10;
    speech.mix(out);
    CHECK(out[0] == INT32_MAX && out[1] == (1000 << 16) && out[255] == (1000 << 16));
    CHECK(speech.mixed() == 128 && s->audio_read == 512);
    // Off in Schwung's settings: nothing said.
    s->state.enabled = 0;
    __atomic_store_n(&s->state_seq, 2u, __ATOMIC_RELEASE);
    CHECK(!speech.enabled() && !speech.say("nothing"));
    speech.stop();
    munmap(s, sizeof(tts::Shared));
    shm_unlink(segment.c_str());
}

} // namespace

int main() {
    test_lights();
    test_display();
    test_reblocker();
    test_queues();
    test_spi_protocol();
    test_power();
    test_schwung_modules();
    test_module_pages_shown();
    test_schwung_display();
    test_schwung_pages();
    test_canvas_page();
    test_speech();
    std::cout << "move-tests: " << checks - failures << " of " << checks << " checks passed\n";
    return failures ? 1 : 0;
}
