// SPDX-License-Identifier: AGPL-3.0-only
#include "app/melodee_app.h"
#include <cmath>
#include "app/exports.h"
#include "app/pad_layout.h"
#include "app/prints.h"
#include "app/sampling.h"
#include "app/screen.h"
#include "app/sequencer.h"
#include "app/song_desk.h"
#include "ui/song_view.h"
#include "app/screens/common.h"
#include "move/display.h"
#include "move/font.h"
#include "ui/track_style.h"
#include "ui/system_draw.h"
#include "ui/widgets.h"
#include "melodee/engine/engine_info.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <filesystem>

namespace app {
namespace {

constexpr auto touch_linger = std::chrono::milliseconds(600);
constexpr auto hold_shown = bindings::Gestures::hold_time; // a track button held this long shows the sixteen (the Move's hold)
constexpr auto volume_linger = std::chrono::milliseconds(1200);

constexpr auto turn_linger = std::chrono::milliseconds(1200);
constexpr auto gesture_quiet = std::chrono::milliseconds(2000); // a control left this long: its next turn is a new undo step (Melodee's)

// Jobs whose change to the project is no undo step, as Melodee leaves them
// out (MELODEE.md, Undo): playing and picking pads, mutes and solos, the
// octave and bank in view, the pattern launched, the transport.
bool no_step(bindings::Job job) {
    using bindings::Job;
    switch (job) {
    case Job::PlayPad: case Job::PlayNote: case Job::PlayPitch: case Job::Aftertouch: case Job::SelectPadQuietly: case Job::PlaySlice:
    case Job::MuteSelected: case Job::MuteTrack: case Job::SoloTrack: case Job::MuteStep: case Job::SoloStep: case Job::MutePad: case Job::SoloPad:
    case Job::Octave: case Job::PadBank:
    case Job::PitchesOctave: case Job::ScaleStep: case Job::TrackBank: case Job::LaunchPattern: case Job::SelectBar: case Job::Bar:
    case Job::Bar16: case Job::PatternPage: case Job::PlayStop: case Job::Restart: case Job::SelectTrack: case Job::PickTrack:
    case Job::Focus: case Job::Page: case Job::PreviewProject: case Job::SelectProject:
    case Job::RecordPad: case Job::RecordPadUp: // a take's pad picked; the take is a step of its own as it lands (SAMPLE)
        return true;
    default: return false;
    }
}

// The jobs of Play's rows that still reach the Play screen and the pattern
// from a screen over Play that leaves them (a menu, a sheet, the browser, the
// Looper, the Mixer's screens, a module's pages): the pads still play and the
// bank or octave in view moves with them ("Pads never wait"), Loop goes to
// Loop Mode and held fills, Mute mutes the track. Play's steps, its Copy and
// Delete, its pushes and the wheel's pages would edit what is not on screen
// (a pattern cleared under the Looper, a module removed from the Mixer), so
// they stop at the screen on top.
bool passes_under(bindings::Job job) {
    using bindings::Job;
    switch (job) {
    case Job::PlayPad: case Job::PlayNote: case Job::PlayPitch: case Job::Aftertouch: case Job::SelectPadQuietly: case Job::PadLevel:
    case Job::Octave: case Job::PadBank: case Job::PitchesOctave: case Job::ScaleStep:
    case Job::LoopMode: case Job::Fill: case Job::MuteSelected:
        return true;
    default: return false;
    }
}

// A job's name as a step's: "ToPadsPlace" as "TO PADS PLACE".
std::string spoken(const char* name) {
    std::string text;
    for (const char* c = name; *c; ++c) {
        if (std::isupper(static_cast<unsigned char>(*c)) && !text.empty()) text += ' ';
        text += char(std::toupper(static_cast<unsigned char>(*c)));
    }
    return text;
}

// Typing, for a module's page: the pads a keyboard, top row first ('\b'
// backspace), the steps digits and marks.
constexpr const char* step_keys = "1234567890()/:,!";
// The pad map's keyboard (pad_layout.h): the physical pad's key in the layout chosen.
char key_for_pad(unsigned pad) { return typing_key(uint8_t(pad), pad_layout()); }
// The Move's own typing (Kerem's decision): the wheel walks this strip, its
// push types the one in the box; SPACE, DEL and OK end it.
const std::vector<std::string>& strip() {
    static const std::vector<std::string> keys = [] {
        std::vector<std::string> made;
        for (char c : std::string("abcdefghijklmnopqrstuvwxyz0123456789-_.'&()!")) made.push_back(std::string(1, c));
        for (const char* key : {"SP", "DL", "OK"}) made.push_back(key);
        return made;
    }();
    return keys;
}

std::string upper(std::string text) {
    for (auto& c : text) c = char(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

constexpr move::Button track_buttons[4] {move::Button::Row1, move::Button::Row2, move::Button::Row3, move::Button::Row4};
// The Move's icons under the steps that stay lit while on: Step 6's
// metronome, Step 7's groove.
constexpr unsigned metronome_icon = 5, groove_icon = 6;
int track_button(move::Button button) {
    for (int n = 0; n < 4; ++n)
        if (track_buttons[n] == button) return n;
    return -1;
}

} // namespace

MelodeeApp::MelodeeApp(std::string library, std::string home, std::string modules)
    : own(std::make_unique<Studio>(std::move(library), std::move(home), std::move(modules))) {
    started_unix = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    own->machine.version = __DATE__; // the build's day
}

MelodeeApp::~MelodeeApp() = default; // the studio saves what is not saved yet

// ---------------------------------------------------------------- audio thread

void MelodeeApp::render(const move::AudioBlock& input, move::AudioBlock& output) {
    own->render(input, output);
    speech.mix(output);
}
void MelodeeApp::audio_opened(const move::AudioFormat& format) { own->audio_opened(format); }
void MelodeeApp::audio_event(const move::SurfaceEvent& event) { own->audio_event(event); }

// ---------------------------------------------------------------- MIDI thread

Screen* MelodeeApp::tracks() const { return own->screen("tracks"); }

unsigned MelodeeApp::held_track() const {
    for (unsigned row = 0; row < 4; ++row)
        if (rows_down.test(row)) return ui::bank_of(own->track()) * ui::tracks_a_bank + row;
    return own->track();
}

bindings::Where MelodeeApp::where() const {
    using bindings::Screen;
    using bindings::Track;
    const auto& studio = *own;
    bindings::Where at;
    if (studio.typing) at.screen = Screen::Typing;
    else if (auto* top = studio.top()) at.screen = top->screen_kind();
    switch (studio.kind()) {
    case TrackKind::Kit: at.track = studio.pitches() ? Track::Pitches : Track::Kit; break;
    case TrackKind::Synth: case TrackKind::Keys: case TrackKind::Midi: case TrackKind::Plugin: at.track = Track::Synth; break;
    case TrackKind::Audio: at.track = Track::Audio; break;
    default: at.track = Track::Any; break;
    }
    return at;
}

bool MelodeeApp::trigger(bindings::Job job) {
    auto& studio = *own;
    for (const auto& entry : registered_screens())
        for (const auto& when : entry.triggers) {
            if (when.job != job) continue;
            if (when.kinds && !(when.kinds & kind_bit(studio.kind()))) continue;
            // A menu of its own already open under the one on top (Setup under MIDI Config, ABOUT or LAYOUT):
            // its Shift + Step again closes it, and what is over it, as on it.
            for (size_t at = 0; at + 1 < studio.stack.size(); ++at) {
                Screen* under = studio.stack[at];
                if (!under || under->id() != entry.id || under->screen_kind() != bindings::Screen::List) continue;
                while (studio.top() && studio.top() != under) studio.close();
                studio.close();
                return true;
            }
            studio.open(entry.id);
            return true;
        }
    return false;
}

void MelodeeApp::type(char c) {
    auto& studio = *own;
    if (c == '\b') { if (!studio.typed.empty()) studio.typed.pop_back(); return; }
    if (studio.typed.size() >= studio.typing_room) return;
    studio.typed += studio.shift ? char(std::toupper(static_cast<unsigned char>(c))) : c;
}

bool MelodeeApp::track_asked() const {
    const Screen* top = own->top();
    return top && (top->id() == "copy-track" || top->id() == "delete-track");
}

// Copy held + a track button, then another: that track copied there (onto a used one, asked first); Delete held + a
// track button: that track deleted, asked first. The sixteen tracks' own jobs (screens/tracks.cpp), as Copy or Delete
// held + a step does them; the button asked about again (or the push) says yes.
bool MelodeeApp::track_by_button(bindings::Job job, unsigned track) {
    using bindings::Job;
    auto& studio = *own;
    Screen* sixteen = tracks();
    if (!sixteen) return true;
    bindings::Use use;
    use.control = bindings::Control::Step;
    use.index = int(track);
    if (track_asked()) { sixteen->job(Job::PickTrack, use); button_copy = -1; return true; }
    if (job == Job::ClearTrack) { sixteen->job(Job::ClearTrack, use); return true; }
    if (job != Job::CopyTrack) return true;
    if (button_copy < 0) { // the track to copy, then where it goes
        if (studio.kind(track) == TrackKind::Empty) { studio.say("EMPTY TRACK"); return true; }
        button_copy = int(track);
        studio.say("COPY TRACK " + std::to_string(track + 1) + " TO?");
        return true;
    }
    if (int(track) == button_copy) return true;
    bindings::Use from = use;
    from.index = button_copy;
    button_copy = -1;
    sixteen->job(Job::CopyTrack, from); // the sixteen's copy: the first, then the second (asks when it has something)
    sixteen->job(Job::CopyTrack, use);
    return true;
}

// The jobs that are the same on every screen.
bool MelodeeApp::global(bindings::Job job, const bindings::Use& use) {
    using bindings::Job;
    auto& studio = *own;
    unsigned bank = ui::bank_of(studio.track()) * ui::tracks_a_bank;
    switch (job) {
    // The track buttons: a tap selects, held the sixteen (drawn), a step picks.
    case Job::SelectTrack:
        // A track's question on top (Copy or Delete held + a track button): the button asked about says yes, another no.
        if (track_asked()) return track_by_button(Job::PickTrack, bank + unsigned(use.index));
        // The overview's: a track button opens the project picked (the Move enters Note Mode with the Set). The
        // Mixer's: the track selected, the Mixer staying (Kerem, 2026-12-09).
        if (auto* top = studio.top(); top && (top->screen_kind() == bindings::Screen::Overview || top->screen_kind() == bindings::Screen::Mixer) &&
                                      top->job(job, use))
            return true;
        studio.select(bank + unsigned(use.index));
        return true;
    case Job::TrackOptions: { // over the screen it was asked from (Knob FX, Pad FX, Flex stay under it: Back comes back to them)
        Screen* top = studio.top();
        const bool again = top && top->id() == "track-options";
        if (again) top->leave(); // another track's asked for: the one in hand left as it was
        else studio.drop("track-options"); // one under a sheet (the undo list): left as it was, its turn's step let go
        studio.options_track = bank + unsigned(use.index);
        if (again) top->enter();
        // A screen holding its step open below (STORE CHORD waiting for a pad): let go first, as a menu opens over the mode.
        else if (studio.step_held() && !studio.sequencer().take_held()) studio.open("track-options"); // a Seq Record take is no screen's: stacked as ever
        else studio.push("track-options");
        return true;
    }
    case Job::PeekTrack: return true;
    case Job::PickTrack: case Job::CopyTrack: case Job::ClearTrack: case Job::MoveTrack:
        if (use.control == bindings::Control::TrackButton) return track_by_button(job, bank + unsigned(use.index));
        if (!holding()) return false; // the sixteen latched: the screen's
        if (auto* sixteen = tracks()) sixteen->job(job, use);
        return true;
    case Job::TrackLevel: {
        unsigned t = held_track();
        studio.set_level(t, int(studio.project().tracks[t].mix.level) + use.delta);
        volume_track = t;
        volume_loop = -1;
        volume_until = Clock::now() + volume_linger;
        return true;
    }
    case Job::LoopLevel: { // the Looper: a track button is a loop, L1 on top
        unsigned loop = 0;
        while (loop + 1 < 4 && !rows_down.test(loop)) ++loop;
        studio.loops().set_level(loop, int(studio.loops().mix(loop).level) + use.delta);
        volume_loop = int(loop);
        volume_until = Clock::now() + volume_linger;
        return true;
    }
    case Job::MuteSelected: studio.set_mute(studio.track(), !studio.current().mix.mute); return true;
    case Job::MuteTrack: {
        unsigned t = bank + unsigned(use.index);
        studio.set_mute(t, !studio.project().tracks[t].mix.mute);
        return true;
    }
    case Job::SoloTrack: {
        unsigned t = bank + unsigned(use.index);
        studio.set_solo(t, !studio.project().tracks[t].mix.solo);
        return true;
    }
    case Job::TracksOverview: studio.open("tracks"); return true;
    // A track by its step (the Mixer, the sixteen tracks): Mute held mutes it, Shift + Mute solos it. On the Mixer's
    // submixes a step is a submix: the Mixer takes it (screens/mixer.cpp).
    case Job::MuteStep: case Job::SoloStep: {
        if (Screen* top = studio.top(); top && top->screen_kind() == bindings::Screen::Mixer && top->job(job, use)) return true;
        unsigned t = unsigned(use.index) % melodee::track_count;
        if (job == Job::MuteStep) studio.set_mute(t, !studio.project().tracks[t].mix.mute);
        else studio.set_solo(t, !studio.project().tracks[t].mix.solo);
        return true;
    }
    case Job::UnmuteAll: // the solos first, if any; then every mute
        if (mixing::lift_solos(studio)) studio.say("SOLOS OFF");
        else { mixing::unmute_all(studio); studio.say("UNMUTED"); }
        return true;
    case Job::ShowMeter: meter_until = Clock::time_point::max(); return true;
    case Job::Print: // a track button held + Sampling: its PRINT opens, over the mode it was asked from (Session, Song)
        if (holding() && held_track() != studio.track()) studio.select(held_track(), true);
        return false;
    // Transport and volume.
    case Job::PlayStop:
        if (studio.playing()) { studio.stop(); studio.sampling().stop(); } // stops a recording too, as on the Move
        else studio.play();
        return true;
    case Job::Restart: studio.restart(); return true; // the Move's retrigger: every playing pattern from its top
    case Job::MainVolume:
        studio.volume = std::clamp(studio.volume.load() + use.delta * 0.01f, 0.0f, 1.0f);
        studio.volume_changed(); // kept in Move.settings, back on the next start
        if (meter_until != Clock::time_point::max()) meter_until = Clock::now() + turn_linger; // the Move's meter as it turns
        return true;
    case Job::Metronome: studio.set_click(!studio.click(), studio.click_level()); return false; // and its screen opens
    // Knobs: a touch or a turn shows the knob large; the turn is the screen's.
    case Job::ShowKnob: touched = use.index; touched_until = Clock::time_point::max(); return true;
    case Job::TurnKnob: case Job::TurnKnobFine:
        if (touched != use.index || touched_until != Clock::time_point::max()) {
            touched = use.index;
            touched_until = Clock::now() + turn_linger;
        }
        return false;
    // Melodee's instruments on the Move's own keys (docs/UI.md, "Instruments").
    case Job::FullVelocity:
        studio.set_full_velocity(!studio.full_velocity());
        studio.say(studio.full_velocity() ? "FULL VELOCITY ON" : "FULL VELOCITY OFF");
        return true;
    case Job::ScaleStep: {
        auto kind = studio.kind();
        if (kind != TrackKind::Synth && kind != TrackKind::Keys && kind != TrackKind::Midi && kind != TrackKind::Plugin) return false;
        if (keys_mode(studio.current()) == KeysMode::Prog) { // a progression's next or previous 16 chords
            auto& track = studio.current();
            track.bank = uint8_t(std::clamp(int(track.bank) + (use.control == bindings::Control::Plus ? 1 : -1), 0, int(keys_bank_count(track)) - 1));
            studio.publish_pads();
            studio.changed();
            studio.say("CHORDS " + std::to_string(16 * track.bank + 1) + "-" + std::to_string(16 * track.bank + 32));
            return true;
        }
        // Drums: the pads are drums, not the key's notes; a shift would change nothing seen (and the next layout's pads).
        if (keys_mode(studio.current()) == KeysMode::Drums) { studio.say("DRUMS: NO KEY STEP"); return true; }
        int shift = studio.key_shift(studio.track()) + (use.control == bindings::Control::Plus ? 1 : -1);
        studio.set_key_shift(studio.track(), shift);
        auto notes = pad_notes(studio.project(), studio.current(), 0, shift);
        studio.say(notes.count ? "LOWEST " + screens::note_name(notes.keys[0]) : "KEY STEP");
        return true;
    }
    case Job::BackToPlay: studio.home(); return true;
    // Undo, as on the Move; held, Melodee's undo list.
    case Job::Undo: studio.say(studio.undo() ? "UNDO " + studio.last_step : "NOTHING TO UNDO"); return true;
    case Job::Redo: studio.say(studio.redo() ? "REDO " + studio.last_step : "NOTHING TO REDO"); return true;
    case Job::UndoList:
        if (!studio.history.can_undo() && !studio.history.can_redo()) studio.say("NOTHING TO UNDO");
        else if (!studio.top() || studio.top()->id() != "undo-list") studio.push("undo-list");
        return true;
    case Job::Quit: return true; // the runtime's (Shift + Back never arrives)
    case Job::ShiftSteps: return true; // lights() shows them
    case Job::ShiftLock: studio.say(gestures.shift_locked() ? "SHIFT LOCKED" : "SHIFT"); return true;
    // Typing, for a module's page that asked: the pads and steps a keyboard.
    case Job::TypeKey: type(key_for_pad(unsigned(use.index))); return true;
    case Job::TypeDigit: type(step_keys[use.index]); return true;
    case Job::TypeBackspace: type('\b'); return true;
    case Job::TypeTurn: { // round: left from the first character is OK
        const int keys = int(strip().size());
        studio.typing_strip = ((studio.typing_strip + use.delta) % keys + keys) % keys;
        return true;
    }
    case Job::TypeDone: { // the strip's key in the box; OK finishes
        const auto& key = strip()[size_t(std::clamp(studio.typing_strip, 0, int(strip().size()) - 1))];
        if (key == "OK") studio.finish_typing(false);
        else if (key == "DL") type('\b');
        else if (key == "SP") type(' ');
        else type(key[0]);
        return true;
    }
    case Job::TypeCancel: studio.finish_typing(true); return true;
    case Job::Uppercase: return true; // type() reads Shift
    default: return false;
    }
}

std::string MelodeeApp::step_name(bindings::Job job, const bindings::Use& use) const {
    using bindings::Job;
    const auto& studio = *own;
    Screen* top = studio.top();
    switch (job) {
    case Job::TurnKnob: case Job::TurnKnobFine:
        if (top) {
            auto shown = top->knob(unsigned(use.index));
            if (!shown.name.empty()) return shown.name + (top->knob_owner().empty() ? "" : " " + top->knob_owner());
        }
        return "KNOB " + std::to_string(use.index + 1);
    case Job::TrackLevel: return "LEVEL T" + std::to_string(held_track() + 1);
    case Job::BrowseTurn: return "PRESET";
    case Job::BrowsePush: return "LOAD";
    case Job::CopyTrack: return "COPY TRACK";
    case Job::ClearTrack: return "DELETE TRACK";
    case Job::ToPadsPlace: return "TO PADS";
    case Job::ListTurn: case Job::ListTurnFine: case Job::ListPush: case Job::ChopAmount:
        return top ? spoken(top->id().c_str()) : "EDIT";
    default: return spoken(bindings::job_name(job));
    }
}

void MelodeeApp::close_gesture() {
    if (!gesture_open) return;
    gesture_open = false;
    own->close_step(gesture_name);
}

void MelodeeApp::act(const bindings::Use& use) {
    using bindings::Control;
    using bindings::Gesture;
    auto& studio = *own;
    const auto at = where();
    const bindings::Binding* row = bindings::find(at, use);
    // A row of Play's reached from a screen over Play (Loop Mode is Play's pattern, shown by bars).
    const bool over_play = row && row->screen == bindings::Screen::Play && at.screen != bindings::Screen::Play &&
                           at.screen != bindings::Screen::Loop && bindings::under(at.screen) == bindings::Screen::Play;
    // Undo steps: a turn goes on while the same control turns; any other use
    // of a control closes the open one first (a pad's pressure is no use).
    bool turn = use.gesture == Gesture::Turn && use.control != Control::PadPressure;
    if (use.control != Control::PadPressure && gesture_open && !(turn && gesture_control == use.control && gesture_index == use.index))
        close_gesture();
    auto job = row ? row->job : bindings::Job::Nothing;
    // A question (Screen::asks()): the wheel's push is its yes whatever is still held from
    // asking (Delete + push is RemoveEffect's otherwise, the question's no); and the pad asked
    // about, pressed again where nothing else names it (Delete held on a synth, an empty track).
    if (Screen* asking = studio.top(); asking && asking->asks() && use.gesture == Gesture::Press &&
        (use.control == Control::WheelPush || (job == bindings::Job::Nothing && use.control == Control::Pad && asking->id() == "question" &&
                                               studio.asked.pad >= 0 && use.index == studio.asked.pad)))
        job = bindings::Job::ListPush;
    if (job == bindings::Job::Nothing) return;
    last_job = job;
    std::string name = (turn && gesture_open) || job == bindings::Job::Undo || job == bindings::Job::Redo ? std::string() : step_name(job, use);
    if (studio.opening && job != bindings::Job::MainVolume) return; // a project opening: presses wait (the Loading sheet)
    // A mixdown or stems play the song through and its tail: the transport is the export's until it is done (EXPORT's Back stops it).
    // An MPC 3 project or a Live Set is written from copies on its own thread: the transport stays the hands'.
    if ((job == bindings::Job::PlayStop || job == bindings::Job::Restart || job == bindings::Job::PlaySong || job == bindings::Job::RestartSong) &&
        studio.song_desk().exports().rendering()) {
        studio.say("EXPORT: BACK STOPS");
        return;
    }
    // A frozen track's sound, notes or menus: "Unfreeze track N?" first (prints.h).
    // Wherever the track is edited: its Play screen, its pad pages, Loop Mode (its pattern by bars).
    if (Screen* top = studio.top(); top && (top->screen_kind() == bindings::Screen::Play || top->screen_kind() == bindings::Screen::Loop) &&
                                    changes_print(job) && studio.song_desk().printer().asks(studio.track())) {
        studio.push("unfreeze");
        return;
    }
    Screen* shown = studio.top();
    [&] {
        if (global(job, use)) return;
        Screen* top = studio.top();
        if (top && top->job(job, use)) return;
        if (over_play && !passes_under(job)) return; // what the screen on top leaves of Play's, edits nothing hidden
        // A knob the screen on top does not show (a menu, the browser, the Overview) turns nothing hidden under it:
        // the knobs are the screen's eight (Loop Mode's are Play's, its pattern's).
        bool knob = job == bindings::Job::TurnKnob || job == bindings::Job::TurnKnobFine || job == bindings::Job::SecondParameter ||
                    job == bindings::Job::DeleteMotion || job == bindings::Job::ToggleMotion;
        if (knob && top && top->screen_kind() != bindings::Screen::Play && top->screen_kind() != bindings::Screen::Loop &&
            top->knob(unsigned(use.index)).name.empty())
            return;
        // The track's Play screen under the one on top keeps what that one leaves.
        if (auto* play = studio.screen(home_screen(studio.kind())); play && play != top && play->job(job, use)) return;
        // Then the sequencer (sequencer.h): the steps, bars and patterns, Rec, Capture.
        if (studio.sequencer().job(job, use)) return;
        if (trigger(job)) return;
        // Delete + a knob's touch with no motion to delete: Melodee's Erase + pot, the value back to its start.
        // Play's knob only where the screen on top shows none of its own there (TRIM's knob 1 is START, not Play's TUNE).
        if (job == bindings::Job::DeleteMotion && top) {
            if (top->reset_knob(unsigned(use.index))) studio.name_step("RESET " + top->knob(unsigned(use.index)).name);
            else if (auto* play = studio.screen(home_screen(studio.kind()));
                     play && play != top && top->knob(unsigned(use.index)).name.empty() && play->reset_knob(unsigned(use.index)))
                studio.name_step("RESET " + play->knob(unsigned(use.index)).name);
        }
    }();
    // A step whose press changed the screen (a track's question answered, a sheet
    // opened) is spent: its let-go taps nothing on the screen now on top, where
    // Play's Step would toggle a step. A step has no hold, so nothing else is lost.
    if (use.control == Control::Step && use.gesture == Gesture::Press && studio.top() != shown) gestures.spend(use.control, use.index);
    studio.sequencer().after(job, use); // a knob moved while recording, written
    if (no_step(job)) studio.not_a_step();
    if (studio.settings.usage_log && use.control != Control::PadPressure) { // what the hands do, no names (Setup's usage log)
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        usage += std::to_string(ms) + ' ' + (studio.top() ? studio.top()->id() : std::string("-")) + ' ' + bindings::job_name(job) + '\n';
    }
    if (use.control == Control::PadPressure) return;
    if (turn) {
        if (!gesture_open) { gesture_open = true; gesture_control = use.control; gesture_index = use.index; gesture_name = name; }
        gesture_at = Clock::now();
        return;
    }
    studio.close_step(name);
}

// A locked Shift leaves a kit's pads playing on its Play screen (Shift + a pad
// by hand still picks quietly) and Chop's slices playing (Shift + a pad by
// hand still splits); typing's capitals and the rest keep it.
static bool lock_spares_pads(const bindings::Where& at) {
    if (at.screen == bindings::Screen::Chop) return true;
    return at.screen == bindings::Screen::Play && (at.track == bindings::Track::Kit || at.track == bindings::Track::Pitches);
}

void MelodeeApp::settle() {
    auto& studio = *own;
    studio.shift = (gestures.held() & bindings::held::shift) != 0;
    auto at = where();
    gestures.lock_spares_pads(lock_spares_pads(at));
    // On the Looper the left 16 pads are the loops' rows (the audio thread's,
    // through loop_pads()); whether the rest sound is a right-16 pad's row.
    bool looping = at.screen == bindings::Screen::Looper;
    uint16_t held = gestures.held(bindings::Control::Pad);
    studio.loop_pads(looping, (held & ~(bindings::held::shift | bindings::held::pad)) == 0);
    studio.quiet_pads(!bindings::pad_sounds(at, held, looping ? 4 : 0) || (studio.top() && studio.top()->keeps_pads()));
    if (studio.pitches()) studio.refresh_pads(); // 16 Pitches follow the project's key, wherever it was set
}

void MelodeeApp::surface(const move::SurfaceEvent& event) {
    using Kind = move::Input::Kind;
    const auto& input = event.input;
    std::lock_guard<std::mutex> guard(own->lock);
    auto& studio = *own;
    auto now = Clock::now();
    // The jack: what the input carries (the mic or the line in) and where the sound goes (src/app/sampling.h).
    if (input.kind == Kind::AudioInSense) { studio.sampling().sense_input(input.value); return; }
    if (input.kind == Kind::AudioOutSense) { studio.sampling().sense_output(input.value); return; }
    // What the app and the screens show of controls held.
    if (input.kind == Kind::Button)
        if (int row = track_button(move::Button(input.index)); row >= 0) {
            if (input.pressed) {
                if (!holding()) {
                    held_at = now;
                    if (auto* sixteen = tracks()) sixteen->enter();
                }
                rows_down.set(size_t(row));
            } else rows_down.reset(size_t(row));
        }
    if (input.kind == Kind::Touch && !input.pressed && touched == int(input.index) && input.index < move::knob_count)
        touched_until = now + touch_linger;
    if (input.kind == Kind::Touch && !input.pressed && input.index == move::touch_master && meter_until == Clock::time_point::max())
        meter_until = now + touch_linger;
    if (input.kind == Kind::Button && move::Button(input.index) == move::Button::Copy && !input.pressed) button_copy = -1;
    for (auto* shown : std::vector<Screen*>(studio.stack)) shown->input(input);
    if (holding())
        if (auto* sixteen = tracks()) sixteen->input(input);
    if (!studio.typing) studio.sequencer().input(event); // pads into Seq Record and Capture, steps held
    // Then the jobs.
    studio.shift = (gestures.held() & bindings::held::shift) != 0;
    gestures.lock_spares_pads(lock_spares_pads(where()));
    for (const auto& use : gestures.feed(input, now)) act(use);
    settle();
}

// MIDI from the Move's port (USB-A and USB-C): Melodee's MIDI in (midi.h).
void MelodeeApp::midi(const move::ExternalMidi& message) {
    std::lock_guard<std::mutex> guard(own->lock);
    own->midi.receive(*own, message);
}

unsigned MelodeeApp::midi_out(move::ExternalMidi* out, unsigned room) { return own->midi.take(out, room); }

void MelodeeApp::lights(move::Lights& lights, Clock::time_point now) {
    using namespace move;
    std::lock_guard<std::mutex> guard(own->lock);
    auto& studio = *own;
    studio.midi.pump(studio, now); // MIDI Config and the tracks' channels to the engine
    // How the Move is doing, for Setup's About: the audio cycle's share over the last second.
    if (now - machine_at >= std::chrono::seconds(1)) {
        const auto& run = session();
        uint64_t calls = run.process_calls.load(), ns = run.process_ns.load();
        double period_ns = run.rate ? 1e9 * run.period / run.rate : 2902000.0;
        if (calls > machine_calls) studio.machine.cpu_percent = float(100.0 * double(ns - machine_ns) / double(calls - machine_calls) / period_ns);
        studio.machine.peak_us = unsigned(run.process_ns_peak.load() / 1000);
        studio.machine.late = unsigned(run.xruns.load());
        machine_calls = calls;
        machine_ns = ns;
        machine_at = now;
    }
    // Holds that came due (a track button, Undo, Back held).
    for (const auto& use : gestures.tick(now)) act(use);
    studio.pads_held = session().held_pads.load(std::memory_order_relaxed); // for the pads' lights
    if (gesture_open && now - gesture_at >= gesture_quiet) close_gesture(); // a knob left still: its turns are one step
    studio.loops().tick(now); // a clear pad held long enough, the Looper's refusals, its loops kept
    settle();
    studio.sequencer().tick(now);
    studio.publish_pads(); // the pads as the model has them now, for the audio thread (app/keys.h)
    // The track buttons: the selected track's bank, each its colour, the selected one bright.
    // Soloed blue, as on the Move; muted grey.
    unsigned first = ui::bank_of(studio.track()) * ui::tracks_a_bank;
    for (unsigned n = 0; n < 4; ++n) {
        unsigned t = first + n;
        auto colour = studio.colour_of(t); // its own (track options) or its place's
        const auto& mix = studio.project().tracks[t].mix;
        bool selected = t == studio.track();
        uint8_t shown = studio.kind(t) == TrackKind::Empty ? (selected ? colour::dark_grey : colour::off)
                      : mix.solo ? colour::blue : mix.mute ? (selected ? colour::light_grey : colour::dark_grey)
                      : selected ? colour.bright : colour.dim;
        lights.button(track_buttons[n], shown);
    }
    lights.button(Button::Mute, studio.current().mix.mute ? white_bright : white_dim);
    lights.button(Button::Play, studio.playing() ? colour::green : colour::dark_grey);
    // Shift: bright while held; locked (a double press), blinking.
    const bool shift_blink = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() / 300 % 2;
    lights.button(Button::Shift, gestures.shift_locked() ? (shift_blink ? white_bright : white_dim) : studio.shift ? white_bright : white_dim);
    // Copy and Delete lit where they do something, as the white buttons are: a row of the screen in view that taps
    // them or holds them with a pad, a step or the wheel's push (Play's, over Play, only where they reach it, or
    // where the screen on top does that job itself).
    const auto here = where();
    const bool over_play = here.screen != bindings::Screen::Play && here.screen != bindings::Screen::Loop &&
                           bindings::under(here.screen) == bindings::Screen::Play;
    auto works_with = [&](bindings::Control button, uint16_t held_bit) {
        const Screen* top = studio.top();
        auto works = [&](const bindings::Use& use) {
            const auto* row = bindings::find(here, use);
            return row && row->status == bindings::Status::Done && row->job != bindings::Job::Nothing &&
                   !(over_play && row->screen == bindings::Screen::Play && !passes_under(row->job) && !(top && top->takes(row->job)));
        };
        bindings::Use use;
        use.control = button;
        use.gesture = bindings::Gesture::Tap;
        if (works(use)) return true;
        for (auto control : {bindings::Control::Pad, bindings::Control::Step, bindings::Control::WheelPush}) {
            use = {};
            use.control = control;
            use.held = held_bit;
            if (works(use)) return true;
        }
        return false;
    };
    const bool delete_works = studio.typing || works_with(bindings::Control::Delete, bindings::held::del),
               copy_works = !studio.typing && works_with(bindings::Control::Copy, bindings::held::copy);
    lights.button(Button::Delete, delete_works ? white_dim : 0);
    lights.button(Button::Copy, copy_works ? white_dim : 0);
    // Undo lit where it does something (Shift held: Redo), as the white buttons are.
    lights.button(Button::Undo, (studio.shift ? studio.history.can_redo() : studio.history.can_undo()) ? white_dim : 0);
    studio.auto_sample_pump(); // an instrument outside being auto sampled: its notes as the input reaches them
    // Sampling: Monitor, the speaker, the pads on a source (src/app/sampling.h); its light where it records.
    studio.sampling().tick(studio.top() && studio.top()->id() == "sampling");
    lights.button(Button::Sample, studio.kind() == TrackKind::Kit || studio.kind() == TrackKind::Audio ? colour::dark_grey : colour::off);
    // The icons under the steps: the metronome's and the groove's while on, as
    // on the Move; a screen may light its own (Setup flashes Step 2's), Shift
    // held lights every one with a job (below).
    for (unsigned step = 0; step < step_count; ++step)
        lights.step_icon(step, (step == metronome_icon && studio.click()) || (step == groove_icon && studio.project().swing > 50) ? white_bright : 0);
    if (studio.typing) { // the keyboard
        for (unsigned at = 0; at < pad_count; ++at) {
            char c = key_for_pad(at);
            lights.pad(at, c == '\b' ? colour::red : c == ' ' ? colour::azure : std::isalpha(static_cast<unsigned char>(c)) ? colour::light_grey : colour::dark_grey);
        }
        for (unsigned step = 0; step < step_count; ++step) lights.step(step, step < 10 ? colour::light_grey : colour::dark_grey);
        lights.button(Button::Back, white_dim);
        return;
    }
    for (unsigned n = 0; n < move::knob_count; ++n) lights.knob(n, 0); // the knobs' lights off, unless a screen lights them
    if (auto* top = studio.top()) {
        studio.sequencer().transport_lights(lights, now); // Rec, Capture; a screen with its own (the Looper, Song, an audio track) lights them over
        top->lights(lights);
        // A screen over Play that shows Play's lights under its own (a menu, a browser, the Mixer's) lit Play's Copy and
        // Delete with them: off again where they reach nothing from it (act()). Its own stay as it lit them; Play's
        // pages (a Device View, the sequencer's) and Loop Mode are Play's and keep them.
        if (over_play) {
            if (!copy_works) lights.button(Button::Copy, 0);
            if (!delete_works) lights.button(Button::Delete, 0);
        }
        if (!holding() && top->screen_kind() == bindings::Screen::Play) studio.sequencer().lights(lights, now); // the steps
    }
    settings_lights(lights, now); // Setup's pad lights, brightness and the light show
    if (holding()) {
        if (auto* sixteen = tracks()) sixteen->lights(lights); // the steps as the tracks, over the screen's
    } else if (studio.shift) { // the steps with a Shift job that works and their icons (docs/MOVE_CONTROLS.md, "Steps, Shift held")
        auto at = where();
        // A place (a screen a Shift + step opens) is open: on the stack.
        auto open = [&](bindings::Job job) {
            for (const auto& entry : registered_screens())
                for (const auto& trigger : entry.triggers)
                    if (trigger.job == job)
                        for (const auto* screen : studio.stack)
                            if (screen->id() == entry.id) return true;
            return false;
        };
        for (unsigned step = 0; step < step_count; ++step) {
            bindings::Use use;
            use.control = bindings::Control::Step;
            use.index = int(step);
            use.held = bindings::held::shift;
            const auto* row = bindings::find(at, use);
            if (!row) { use.gesture = bindings::Gesture::Tap; row = bindings::find(at, use); } // a tap's job (Shift + Step 16)
            bool works = row && row->status == bindings::Status::Done;
            const auto& track = studio.current();
            // Toggles bright when on, dim off; the pattern's actions in the track's colour; places dim, the open one bright.
            uint8_t shown = colour::off;
            if (works) switch (row->job) {
                case bindings::Job::Metronome: shown = studio.click() ? colour::white : colour::light_grey; break;
                case bindings::Job::FullVelocity: shown = studio.full_velocity() ? colour::white : colour::light_grey; break;
                case bindings::Job::SixteenPitches: shown = studio.pitches() ? colour::white : colour::light_grey; break;
                case bindings::Job::Repeat: shown = track.repeat || track.arp ? colour::white : colour::light_grey; break;
                case bindings::Job::NewPattern: case bindings::Job::DoubleLoop: case bindings::Job::Quantize: shown = studio.colour_of(studio.track()).bright; break;
                default: shown = open(row->job) ? colour::white : colour::light_grey; break;
                }
            lights.step(step, shown);
            lights.step_icon(step, works ? white_bright : 0);
        }
    }
}

// Setup's lights (MIDI thread, under `lock`): the brightness on every light;
// on a Play screen, the pads white or dark (Pad lights), or the light show
// in time with the tempo (Melodee's: Pulse, Sweep, Chase, Ripple, Levels).
void MelodeeApp::settings_lights(move::Lights& lights, Clock::time_point now) {
    using namespace move;
    auto& studio = *own;
    const auto& settings = studio.settings;
    lights.set_brightness(settings.brightness);
    lights.set_pad_fade(pad_fade_ms[std::min<unsigned>(settings.pad_fade, 3)]);
    Screen* top = studio.top();
    if (!top || top->screen_kind() != bindings::Screen::Play || holding() || studio.shift) return;
    if (!settings.light_show) {
        if (settings.pad_lights == 0) return;
        for (unsigned at = 0; at < pad_count; ++at) {
            uint8_t was = lights.pad_wanted(at);
            lights.pad(at, settings.pad_lights == 2 || !was ? colour::off : was == colour::white ? colour::white : colour::light_grey);
        }
        return;
    }
    // Where the show is: the tempo's beats, playing or not (stopped: half as bright).
    double beats;
    if (studio.playing()) beats = double(studio.host().ticks()) / melodee::ticks_per_quarter;
    else beats = std::chrono::duration<double>(now.time_since_epoch()).count() * studio.tempo() / 600.0;
    unsigned beat = unsigned(beats);
    double phase = beats - std::floor(beats);
    unsigned bar = beat / 4;
    bool playing = studio.playing();
    auto colour = ui::track_colour(bar / 4); // a new colour every four bars
    uint8_t lit = playing ? colour.bright : colour.dim, soft = playing ? colour.dim : colour::off;
    uint32_t held = session().held_pads.load(std::memory_order_relaxed);
    for (unsigned at = 0; at < pad_count; ++at) {
        unsigned column = move::pad_column(at), row = move::pad_row(at);
        uint8_t shown = colour::off;
        switch (settings.show_style % 5) {
        case 0: // Pulse: the whole panel on the beat, harder on beat 1
            if (phase < 0.3) shown = beat % 4 == 0 ? (playing ? colour::white : lit) : lit;
            break;
        case 1: { // Sweep: a bar of light across, left to right and back, a beat each way
            double x = beat % 2 ? 7.0 - phase * 7.0 : phase * 7.0;
            double off = std::abs(double(column) - x);
            shown = off < 0.6 ? lit : off < 1.6 ? soft : colour::off;
            break;
        }
        case 2: { // Chase: a pad a sixteenth, pad 1 to 32 in the pad map's order, in two bars
            unsigned sixteenth = unsigned(beats * 4) % pad_count;
            unsigned number = logical_pad(uint8_t(at), pad_layout());
            shown = number == sixteenth ? lit : (number + 1) % pad_count == sixteenth ? soft : colour::off;
            break;
        }
        case 3: { // Ripple: a ring from the middle on beat 1
            double radius = (beat % 4 == 0 ? phase : 1.0 + phase) * 3.0;
            double dx = double(column) - 3.5, dy = double(row) - 1.5, d = std::sqrt(dx * dx + dy * dy);
            shown = std::abs(d - radius) < 0.7 ? lit : colour::off;
            break;
        }
        default: { // Levels: the mix as a meter, a column each side twice
            float level = std::max(studio.host().out_level(column % 2), 0.0f);
            double db = level > 0 ? 20.0 * std::log10(level) : -100.0;
            unsigned height = db > -6 ? 4 : db > -12 ? 3 : db > -24 ? 2 : db > -48 ? 1 : 0;
            shown = row < height ? (row == 3 ? colour::red : lit) : colour::off;
            break;
        }
        }
        if (held & (1u << at)) shown = colour::white; // a pad pressed flashes white
        lights.pad(at, shown);
    }
    unsigned step_at = unsigned(beats * 4) % step_count;
    for (unsigned step = 0; step < step_count; ++step) lights.step(step, step == step_at ? colour::white : colour::off);
}

// ---------------------------------------------------------------- screen thread

void MelodeeApp::draw(juce::Graphics& g) {
    std::lock_guard<std::mutex> guard(own->lock);
    auto& studio = *own;
    auto now = Clock::now();
    Screen* top = studio.top();
    if (studio.opening) { // a project opening: its name, how far
        ui::system::loading(g, studio.opening_name, studio.opening_samples_done, studio.opening_samples, studio.opening_synths_done,
                            studio.opening_synths, studio.opening_file);
        return;
    }
    if (studio.typing) draw_typing(g);
    else if (holding() && now < volume_until) draw_volume(g);
    else if (now < meter_until) draw_meter(g);
    else if (holding() && now - held_at >= hold_shown && tracks()) tracks()->draw(g);
    else if (top && top->screen_kind() == bindings::Screen::Play && studio.sequencer().draw(g)) {} // a step held: its card, TRIG, a lock
    else if (top && touched >= 0 && now < touched_until && !top->knob(unsigned(touched)).name.empty()) draw_touched(g);
    else if (top) {
        top->draw(g);
        // A frozen track's Play screen: its snowflake in the rail.
        if (top == studio.screen(home_screen(studio.kind())) && studio.song_desk().printer().frozen(studio.track())) {
            g.setColour(juce::Colours::black);
            ui::snowflake(g, 8, 43);
            g.setColour(juce::Colours::white);
        }
    }
    if (studio.dirty && !studio.typing) ui::system::unsaved_mark(g); // Melodee's UNSAVED: changes not saved yet
    if (now < studio.message_until) {
        ui::sheet(g, {ui::content_x, ui::detail_y - 2, ui::content_width, 10});
        move::draw_text_centred(g, ui::content_x, ui::detail_y, ui::content_width, studio.message);
    }
}

// The Move's power button (move/power.h): its question in Melodee's question
// sheet, the battery's charge in the rail, and while it shuts down, that.
// The runtime takes the push and Back; saving is stopping()'s, as on Shift + Back.
bool MelodeeApp::draw_power(juce::Graphics& g) {
    auto power = session().power.load();
    int battery = session().battery.load();
    std::string name;
    bool dirty = false, saves = false;
    {
        std::lock_guard<std::mutex> guard(own->lock);
        name = upper(own->project_name());
        dirty = own->dirty;
        saves = dirty && own->settings.autosave; // as stopping() saves: AUTOSAVE off keeps the project as it was saved
    }
    if (power == move::Power::Asking) {
        ui::system::Question q;
        q.rail_top = "PWR";
        if (battery >= 0) { q.rail_big = std::to_string(battery); q.rail_bottom = "%"; }
        q.asked = "SHUT DOWN?";
        q.lines = {name.substr(0, 17), saves ? "SAVED FIRST" : dirty ? "CHANGES NOT SAVED" : "ALL SAVED"};
        ui::system::question(g, q);
    } else {
        ui::rail(g, "PWR", "OFF", "");
        g.setColour(juce::Colours::white);
        move::draw_text(g, ui::content_x + 1, 1, "SHUTTING DOWN");
        g.fillRect(ui::content_x, 10, ui::content_width, 1);
        move::draw_text(g, ui::content_x + 1, 14, name.substr(0, 17));
        move::draw_text(g, ui::content_x + 1, 23, saves ? "SAVING" : dirty ? "NOT SAVED" : "SAVED");
    }
    return true;
}

void MelodeeApp::draw_touched(juce::Graphics& g) {
    auto* top = own->top();
    auto shown = top->knob(unsigned(touched));
    ui::rail(g, "KNOB", std::to_string(touched + 1), top->knob_owner());
    // A place in a sample: its value over the frames round it, close up.
    if (auto zoom = top->draw_knob_place(g, unsigned(touched), ui::place_area(), own->shift); !zoom.empty()) {
        ui::place_value(g, shown.value);
        ui::detail(g, shown.name.substr(0, 16 - zoom.size() - 1), zoom);
        return;
    }
    ui::big_parameter(g, ui::content(4, 44), shown.name, shown.value, shown.fraction);
    if (auto detail = top->knob_detail(unsigned(touched)); !detail.empty()) ui::detail(g, detail.substr(0, 16));
}

void MelodeeApp::draw_volume(juce::Graphics& g) {
    auto& studio = *own;
    if (volume_loop >= 0) {
        int level = studio.loops().mix(unsigned(volume_loop)).level;
        std::string tag = "L" + std::to_string(volume_loop + 1);
        ui::rail(g, "VOL", tag, "LOOP");
        ui::big_parameter(g, ui::content(4, 44), tag + " VOLUME", melodee::decibels(level) + " DB", level / 127.0f);
        return;
    }
    int level = studio.project().tracks[volume_track].mix.level;
    ui::rail(g, "VOL", std::to_string(volume_track + 1), "TRK");
    ui::big_parameter(g, ui::content(4, 44), "TRACK " + std::to_string(volume_track + 1) + " VOLUME", melodee::decibels(level) + " DB", level / 127.0f);
}

// The main meter: what goes out, left and right, in dB, as the Move's VU
// meter shows it, with marks at -24, -12, -6, -3 and 0.
void MelodeeApp::draw_meter(juce::Graphics& g) {
    auto& studio = *own;
    float volume = studio.volume.load();
    float sides[2] {studio.host().out_level(0) * volume, studio.host().out_level(1) * volume};
    float loudest = std::max(sides[0], sides[1]);
    auto fraction = [](float peak) { return peak <= 0 ? 0.0f : std::clamp((20.0f * std::log10(peak) + 30.0f) / 30.0f, 0.0f, 1.0f); };
    char text[16];
    if (loudest <= 0.00001f) std::snprintf(text, sizeof text, "-INF");
    else std::snprintf(text, sizeof text, "%.1fDB", double(20.0f * std::log10(loudest)));
    ui::rail(g, "OUT", "", "");
    move::draw_text_centred(g, ui::content_x, 2, ui::content_width, text, 2);
    int w = ui::content_width - 4;
    for (int side = 0; side < 2; ++side) {
        int y = 22 + side * 9;
        g.drawRect(ui::content_x + 2, y, w, 7);
        g.fillRect(ui::content_x + 3, y + 1, int(std::lround(fraction(sides[side]) * float(w - 2))), 5);
    }
    for (int db : {-24, -12, -6, -3, 0}) g.fillRect(ui::content_x + 2 + (w - 1) * (db + 30) / 30, 40, 1, 2);
    move::draw_text(g, ui::content_x + 1, 44, "-24  -12 -6 -3 0");
    ui::detail(g, "VOLUME " + std::to_string(int(std::lround(volume * 100.0f))));
}

void MelodeeApp::draw_typing(juce::Graphics& g) {
    auto& studio = *own;
    // The name sheet: the strip around the key in the box, seven at a time.
    const auto& keys = strip();
    int picked = std::clamp(studio.typing_strip, 0, int(keys.size()) - 1);
    int first = std::clamp(picked - 3, 0, int(keys.size()) - 7);
    std::vector<std::string> shown;
    for (int n = first; n < first + 7; ++n) shown.push_back(keys[size_t(n)].size() == 1 && studio.shift ? upper(keys[size_t(n)]) : keys[size_t(n)]);
    ui::system::name_sheet(g, upper(studio.typing_title.empty() ? "TEXT" : studio.typing_title), studio.typed, studio.typing_room, shown,
                           size_t(picked - first), studio.shift);
}

// ---------------------------------------------------------------- service thread, and the rest

void MelodeeApp::stopping() { own->stopping(); }

void MelodeeApp::service() {
    own->service();
    speak();
    // The usage log: a file each start, written whole every ten seconds while there is more.
    std::string text;
    {
        std::lock_guard<std::mutex> guard(own->lock);
        auto now = Clock::now();
        if (usage.size() == usage_written || now - usage_at < std::chrono::seconds(10)) return;
        usage_at = now;
        usage_written = usage.size();
        text = usage;
    }
    std::error_code error;
    auto folder = std::filesystem::path(own->home_folder()) / "Usage";
    std::filesystem::create_directories(folder, error);
    auto file = (folder / ("usage-" + std::to_string(started_unix) + ".txt")).string();
    write_whole(file, text.data(), text.size());
    give_to_owner_of(file, own->home_folder());
}

// What the screen shows, as the screen reader says it.
ScreenReader::View MelodeeApp::on_screen(Clock::time_point now) const {
    auto& studio = *own;
    ScreenReader::View view;
    if (studio.opening) {
        view.view = "Opening " + studio.opening_name;
        return view;
    }
    if (auto power = session().power.load(); power != move::Power::On) { // Ableton's own words
        view.view = power == move::Power::Asking ? "Press wheel to shut down" : "Shutting down";
        return view;
    }
    Screen* top = studio.top();
    if (studio.typing) view.view = "Text entry, " + (studio.typing_title.empty() ? std::string("text") : studio.typing_title);
    else if (top) view.view = ScreenReader::view_name(top->id(), top == studio.screen(home_screen(studio.kind())));
    view.track = "Track " + std::to_string(studio.track() + 1) + ", " + kind_name(studio.kind());
    if (top && touched >= 0 && now < touched_until)
        if (auto knob = top->knob(unsigned(touched)); !knob.name.empty()) view.knob = knob.name + ", " + knob.value;
    if (now < studio.message_until) view.message = studio.message;
    return view;
}

void MelodeeApp::speak() {
    if (!speech_started) {
        speech_started = true;
        if (speech.start()) std::cerr << "melodee-move: speech through Schwung's screen reader (schwung-tts)\n";
    }
    own->screen_reader.store(speech.enabled(), std::memory_order_relaxed); // Schwung's pages lay out as lists for it
    if (!speech.enabled()) return;
    auto now = Clock::now();
    ScreenReader::View view;
    {
        std::lock_guard<std::mutex> guard(own->lock);
        view = on_screen(now);
    }
    if (auto text = reader.next(view, now); !text.empty()) speech.say(text);
}

std::string control_path(const std::string& home) {
    std::error_code error;
    std::string folder = !home.empty() ? home : std::filesystem::is_directory("/data/UserData", error) ? "/data/UserData/Melodee" : "Melodee";
    std::filesystem::create_directories(folder, error);
    return (std::filesystem::path(folder) / ".melodee-move.sock").string();
}

bool MelodeeApp::finished() const {
    std::lock_guard<std::mutex> guard(own->lock);
    return own->quit;
}

std::string MelodeeApp::command(const std::string& line) {
    // melodee-looper ARGS: the Looper's remote (docs/LOOPER.md).
    if (line.compare(0, 14, "melodee-looper") == 0) {
        std::lock_guard<std::mutex> guard(own->lock);
        return own->loops().remote(line.substr(14));
    }
    // melodee-files-changed: the web page changed Melodee's folder; the browser and the projects look again.
    if (line == "melodee-files-changed") {
        std::lock_guard<std::mutex> guard(own->lock);
        own->files_changed();
        return "ok";
    }
    // melodee-render [serial|parallel]: the render workers left asleep (the
    // audio thread renders alone) or used, from the next block (MELODEE.md › Remote).
    if (line.compare(0, 14, "melodee-render") == 0) {
        auto& host = own->host();
        if (line.find("serial") != std::string::npos) host.set_render_parallel(false);
        else if (line.find("parallel") != std::string::npos) host.set_render_parallel(true);
        return std::string("render=") + (host.render_parallel() ? "parallel" : "serial") + " workers=" + std::to_string(host.render_threads());
    }
    // melodee-midi HEX... | panic: a message into MIDI in as if it came on the port, or MIDI Panic (src/app/midi.h).
    if (line.compare(0, 12, "melodee-midi") == 0) {
        std::lock_guard<std::mutex> guard(own->lock);
        return own->midi.command(*own, line.substr(std::min<size_t>(line.size(), 13)));
    }
    // melodee-print, melodee-freeze, melodee-unfreeze WORDS: Print and freeze (src/app/prints.h).
    for (std::string name : {"melodee-print", "melodee-freeze", "melodee-unfreeze"})
        if (line.compare(0, name.size(), name) == 0 && (line.size() == name.size() || line[name.size()] == ' ')) {
            std::lock_guard<std::mutex> guard(own->lock);
            return own->song_desk().printer().command(name, line.substr(name.size()));
        }
    // melodee-autosample TRACK [LOW-HIGH] ...: the auto sampler, as Melodee takes it (src/app/auto_sampler.h).
    if (line.compare(0, 18, "melodee-autosample") == 0) {
        std::lock_guard<std::mutex> guard(own->lock);
        return own->autosample_command(line.substr(std::min<size_t>(line.size(), 19)));
    }
    return {};
}

std::string MelodeeApp::status() const {
    std::lock_guard<std::mutex> guard(own->lock);
    return own->status() + " job=" + bindings::job_name(last_job) + " speech=" + speech.state() + " said=" + std::to_string(speech.said()) +
           " spoken_frames=" + std::to_string(speech.mixed());
}

unsigned MelodeeApp::slice_count() const {
    auto line = status();
    auto at = line.find(" slices=");
    return at == std::string::npos ? 0 : unsigned(std::strtoul(line.c_str() + at + 8, nullptr, 10));
}

std::string MelodeeApp::synth_value(const std::string& key) const {
    std::lock_guard<std::mutex> guard(own->lock);
    auto* track = own->module_track();
    const ModuleParam* param = track && track->module ? track->module->param(key) : nullptr;
    return param ? param->text() : std::string();
}

std::string MelodeeApp::ask_module(const std::string& key) {
    std::lock_guard<std::mutex> guard(own->lock);
    auto* track = own->module_track();
    return track ? own->module_get(*track, key) : std::string();
}

std::string MelodeeApp::open_project_file() const {
    std::lock_guard<std::mutex> guard(own->lock);
    return own->project_path();
}


} // namespace app
