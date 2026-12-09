// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "move/app.h"
#include "web/screens.h"
#include "web/web_page.h"
#include <mutex>
#include <string>

// Melodee's web page around an app (web_page.h): the app runs as it would
// alone, every hook passed on, and this layer adds what the page needs on
// the Move:
//
// - each frame the app draws goes to the page's screen as well;
// - the page's screens over the app's (screens.h): a Wi-Fi browser's code
//   while it waits (Back refuses); PAIRED or REFUSED for a moment after;
// - while a code shows, the buttons and the jogwheel are the sheet's (Back
//   refuses); pads, steps and knobs still play, and releases always reach
//   the app;
// - where the page is, for the app's Setup > WEB PAGE (where_now(), which
//   main.cpp hands to Melodee). Shift + Capture is the app's: it clears
//   what Capture would keep, as on the Move (Kerem, 2026-12-09).
//
// Pads still go straight to the app's audio_event() on the audio thread;
// nothing here is on that path. The page's server has threads of its own.
namespace web {

class WebLayer : public move::App {
public:
    WebLayer(move::App& app, PageOptions options);
    ~WebLayer() override;

    void attach(const move::Session& session) override;
    void render(const move::AudioBlock& input, move::AudioBlock& output) override { inner.render(input, output); }
    void audio_opened(const move::AudioFormat& format) override { inner.audio_opened(format); }
    void audio_event(const move::SurfaceEvent& event) override { inner.audio_event(event); }
    void surface(const move::SurfaceEvent& event) override;                 // MIDI thread
    void midi(const move::ExternalMidi& message) override { inner.midi(message); }
    unsigned midi_out(move::ExternalMidi* messages, unsigned room) override { return inner.midi_out(messages, room); } // audio thread
    void lights(move::Lights& lights, Clock::time_point now) override;      // MIDI thread
    void draw(juce::Graphics& g) override;                                  // screen thread
    bool draw_power(juce::Graphics& g) override;                            // screen thread, mirrored like draw()
    void service() override;                                                // service thread
    void stopping() override { inner.stopping(); }                          // service thread, the run ending
    std::string command(const std::string& line) override { return inner.command(line); } // service thread, the control channel
    bool finished() const override { return inner.finished(); }
    std::string status() const override;

    WebPage& page() { return web; }
    // Where the page is, for Setup > WEB PAGE: the Move's addresses as last
    // looked at (every two seconds), the port, the browsers paired, and the
    // code a Wi-Fi browser waits to type now. Port 0: no page. Any thread.
    Where where_now() const;

private:
    bool sheet_up(Clock::time_point now) const; // a code: the buttons are the sheet's
    move::App& inner;
    WebPage web;
    bool serving = false;
    mutable std::mutex where_lock; // the addresses, from the service thread for where_now()
    Where where;
    Clock::time_point next_look {};
    std::string said; // the addresses last logged
    juce::Image image;
};

} // namespace web
