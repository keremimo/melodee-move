// SPDX-License-Identifier: AGPL-3.0-only
// The Move's own transport settings, opened as its manual has them (10.1-10.3):
//
//   Tempo      Shift + Step 5: the BPM large; the jogwheel sets it, Shift +
//              the jogwheel in tenths; its push confirms. Knob 1 sets it too.
//   Metronome  Shift + Step 6 turns it on or off and shows it; the jogwheel
//              sets its level (Melodee's: the Move's manual gives none);
//              push confirms.
//   Groove     Shift + Step 7: the swing as the Move shows it, 0 % straight,
//              100 % triplet sixteenths (Melodee's swing 50 to 66.7 %),
//              above that more; the jogwheel sets it; push confirms.
//
// Back leaves each too. The steps count the bar's beats while the song plays.
#include "app/screens/common.h"
#include "app/sequencer.h"
#include <cmath>

namespace app::screens {
namespace {

// The beats of the bar on the steps, the one now white.
void beat_steps(const Studio& studio, move::Lights& lights) {
    using namespace move;
    unsigned beat_ticks = std::max(1u, studio.project().beat_ticks()), beats = std::min(16u, studio.project().bar_ticks() / beat_ticks);
    int now = studio.playing() ? int(studio.host().ticks() % studio.project().bar_ticks() / beat_ticks) : -1;
    unsigned spacing = std::max(1u, 16u / std::max(beats, 1u));
    for (unsigned step = 0; step < step_count; ++step) {
        bool beat = step % spacing == 0 && step / spacing < beats;
        lights.step(step, !beat ? colour::off : int(step / spacing) == now ? colour::white : colour::light_grey);
    }
    for (auto button : {Button::Left, Button::Right, Button::Up, Button::Down, Button::Loop, Button::Menu}) lights.button(button, 0);
    lights.button(Button::Back, white_dim);
}

// A setting: the jogwheel turns it, its push or Back confirms.
class Setting : public Screen {
public:
    using Screen::Screen;
    bindings::Screen screen_kind() const override { return bindings::Screen::List; }
    bool job(bindings::Job job, const bindings::Use& use) override {
        using bindings::Job;
        switch (job) {
        case Job::ListTurn: case Job::ListTurnFine: turn(use.delta); return true; // Shift: finer, as turn() reads
        case Job::TurnKnob: case Job::TurnKnobFine: if (use.index == 0) turn(use.delta); return true;
        case Job::ListPush: case Job::Back: studio.close(); return true;
        default:
            if (job != Job::Nothing && job == again()) { studio.close(); return true; } // its Shift + Step again, as Workflow's
            return false;
        }
    }
    void lights(move::Lights& lights) override { beat_steps(studio, lights); }

protected:
    virtual void turn(int delta) = 0;
    // The Shift + Step that opened it, which closes it again.
    virtual bindings::Job again() const { return bindings::Job::Nothing; }
    void big(juce::Graphics& g, const std::string& value, const std::string& under) {
        move::draw_text(g, ui::content_x + 4, 4, value, 3);
        move::draw_text(g, ui::content_x + 4, 28, under);
    }
};

class Tempo final : public Setting {
public:
    using Setting::Setting;
    void draw(juce::Graphics& g) override {
        auto signature = studio.project().time_signature();
        ui::rail(g, "TMPO", "", std::to_string(signature.beats) + "/" + std::to_string(signature.unit));
        char bpm[16];
        if (unsigned heard = studio.midi.following() && !studio.midi.following_mtc() ? studio.midi.tempo_in() : 0) {
            // MIDI clock in leads (src/app/midi.h): the tempo heard; the wheel waits.
            std::snprintf(bpm, sizeof bpm, "%u.%u", heard / 10, heard % 10);
            move::draw_text_centred(g, ui::content_x, 10, ui::content_width, bpm, 3);
            move::draw_text_centred(g, ui::content_x, 38, ui::content_width, "MIDI CLOCK IN");
            ui::detail(g, "EXT", bar_beat(studio));
            return;
        }
        std::snprintf(bpm, sizeof bpm, "%u.%u", studio.tempo() / 10, studio.tempo() % 10);
        big(g, bpm, "BPM  TAP STEPS"); // the steps tap it (sequencer.h, Kerem 2026-11-20)
        move::draw_text(g, ui::content_x + 4, 40, "< HALF  DOUBLE >");
        ui::detail(g, "PUSH: OK", bar_beat(studio));
    }
    Knob knob(unsigned which) const override {
        if (which) return {};
        char text[16];
        std::snprintf(text, sizeof text, "%u.%u", studio.tempo() / 10, studio.tempo() % 10);
        return {"TEMPO", text, (studio.tempo() - 300) / 2700.0f};
    }
    std::string knob_owner() const override { return "TMPO"; }
    bool job(bindings::Job job, const bindings::Use& use) override {
        using bindings::Job;
        switch (job) {
        case Job::ToggleStep: case Job::StepLengthTo: // a step, another still held or not: a tap
            studio.sequencer().tap(std::chrono::steady_clock::now());
            studio.name_step("TEMPO");
            return true;
        case Job::Bar: { // < HALF, DOUBLE >: a step of its own, as the wheel's tempo is (Play's Left and Right make none)
            unsigned tempo = studio.tempo();
            studio.close_step(); // what came before is a step of its own
            studio.set_tempo(use.control == bindings::Control::Left ? tempo / 2 : tempo * 2);
            studio.name_step("TEMPO");
            studio.close_step();
            return true;
        }
        default: return Setting::job(job, use);
        }
    }
    void lights(move::Lights& lights) override {
        Setting::lights(lights);
        lights.button(move::Button::Left, move::white_dim);  // < HALF
        lights.button(move::Button::Right, move::white_dim); // DOUBLE >
    }

private:
    bindings::Job again() const override { return bindings::Job::Tempo; }
    void turn(int delta) override {
        if (studio.midi.following() && !studio.midi.following_mtc()) return; // the clock in sets it
        studio.set_tempo(unsigned(std::clamp(int(studio.tempo()) + delta * (studio.shift ? 1 : 10), 300, 3000)));
    }
};

class Metronome final : public Setting {
public:
    using Setting::Setting;
    void draw(juce::Graphics& g) override {
        ui::rail(g, "MET", "", "");
        big(g, studio.click() ? "ON" : "OFF", "METRONOME");
        move::draw_text(g, ui::content_x + 4, 40, "LEVEL " + std::to_string(studio.click_level()));
        ui::detail(g, "PUSH: OK");
    }
    Knob knob(unsigned which) const override {
        if (which) return {};
        return {"CLICK LEVEL", std::to_string(studio.click_level()), studio.click_level() / 100.0f};
    }
    std::string knob_owner() const override { return "MET"; }

private:
    // Shift + Step 6 again: the app turns the click over first (on or off, as each press), then it closes, as Steps 5 and 7.
    bindings::Job again() const override { return bindings::Job::Metronome; }
    void turn(int delta) override { studio.set_click(studio.click(), unsigned(std::clamp(int(studio.click_level()) + delta, 0, 100))); }
};

// The Move's groove, 0 % straight to 100 % triplet sixteenths, as Melodee's
// swing (50 % straight, 66.7 % triplet): 6 % of groove a step of swing.
unsigned groove_of(unsigned swing) { return unsigned(std::lround((int(swing) - 50) * 100.0 / (200.0 / 12.0))); }

class Groove final : public Setting {
public:
    using Setting::Setting;
    void draw(juce::Graphics& g) override {
        ui::rail(g, "GRV", "", "");
        big(g, std::to_string(groove_of(studio.project().swing)) + "%", "GROOVE");
        move::draw_text(g, ui::content_x + 4, 40, "100%: TRIPLETS");
        ui::detail(g, "PUSH: OK");
    }
    Knob knob(unsigned which) const override {
        if (which) return {};
        return {"GROOVE", std::to_string(groove_of(studio.project().swing)) + "%", (studio.project().swing - 50) / 25.0f};
    }
    std::string knob_owner() const override { return "GRV"; }

private:
    bindings::Job again() const override { return bindings::Job::Groove; }
    void turn(int delta) override { studio.set_swing(unsigned(std::clamp(int(studio.project().swing) + delta, 50, 75))); }
};

RegisterScreen tempo("tempo", make<Tempo>, {{bindings::Job::Tempo}});             // Shift + Step 5
RegisterScreen metronome("metronome", make<Metronome>, {{bindings::Job::Metronome}}); // Shift + Step 6 (the app turns it on or off)
RegisterScreen groove("groove", make<Groove>, {{bindings::Job::Groove}});          // Shift + Step 7

} // namespace
} // namespace app::screens
