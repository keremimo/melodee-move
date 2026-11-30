// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// Schwung's modules as a plug-in kind of melodee-sample's rack (its plugin/plugin_kinds.h), registered before the app
// starts: the sound generators and audio effects of the Move's Schwung install (/data/UserData/schwung/modules, or
// $MELODEE_SCHWUNG_MODULES), listed on the PLUG-INS picker's top as two folders, each opened through melodee-move's
// module host (src/app/module_host.*: Schwung's v2 API, as its Signal Chain loads one) and played as any plug-in:
// a PLUGIN track's instrument or an effect in a chain.
//
// What the Move's current app gives a module, through melodee-sample's device-neutral seams:
//   - its own pages, as Schwung's own screen code draws them (src/app/schwung_pages.*: its parameter pages, levels,
//     knobs and visible_if, its menu, presets, selectors, drawn canvas pages, My Presets, run in QuickJS from the
//     Move's Schwung install): the plug-in's own screen (melodee-sample plugin/screen_source.h) at the Move's
//     128 x 64, Stage's PANEL or an effect's full page; the jog, click, Back (up a layer, then out) and the knobs
//     handed over as Schwung's shim hands them to its shadow UI;
//   - its presets as the plug-in's programs (PRESETS), its values on the cards (chain knobs first, as its box in the
//     Device View shows them);
//   - what the project keeps of it: each value, its preset, its whole state where it serves one, its drawn pages'
//     state and the user preset it is on (the plug-in's state, saved with the project);
//   - Melodee's tempo and transport (get_bpm(), get_clock_status(), the move_info), from the rack's play head;
//   - its MIDI out (midi_send_external) on the Move's MIDI port, with Melodee's own (drivers/link.h module_out).
//
// Threads: the rack opens it on its own thread; the audio thread alone calls the module from then on, as Schwung's
// contract wants one thread for a module, everything else reaching it through hooks/module_calls.h (queued values,
// reads answered by the next block); the rack's screen thread runs its pages; the rack destroys it off the audio
// thread. Not yet: a source module (webstream) rendered ahead of the audio thread, the audio input page, Schwung's
// keyboard on the pads, the Module page's Swap / Remove / Auto Sample rows (Shift + push and Delete + push do those).
#include "app/module_host.h"
#include "app/schwung_pages.h"
#include "drivers/link.h"
#include "hooks/module_calls.h"
#include "melodee/plugin/plugin_files.h"
#include "melodee/plugin/plugin_kinds.h"
#include "melodee/plugin/screen_source.h"
#include "move/controls.h"
#include <juce_audio_processors_headless/juce_audio_processors_headless.h>
#include <juce_graphics/juce_graphics.h>
#include <melodee_screen.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace {

constexpr const char* tag = "MOVE";
using Clock = std::chrono::steady_clock;

std::string modules_root() {
    const char* own = std::getenv("MELODEE_SCHWUNG_MODULES"); // the simulated Move's checks
    return own && *own ? own : "/data/UserData/schwung/modules";
}

// The module whose folder is `path` (a sound generator or an audio effect), from Schwung's own scan of its folder.
bool find_module(const std::string& path, app::ModuleInfo& out, bool& instrument) {
    std::error_code e;
    if (!fs::is_regular_file(fs::path(path) / "module.json", e)) return false;
    const fs::path folder = fs::path(path).parent_path();
    const std::string kind = folder.filename().string();
    if (kind != "sound_generators" && kind != "audio_fx") return false;
    for (auto& info : app::scan_modules(folder.parent_path().string(), kind)) {
        if (!fs::equivalent(info.dir.empty() ? fs::path(info.dsp).parent_path() : fs::path(info.dir), path, e)) continue;
        out = std::move(info);
        instrument = kind == "sound_generators";
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- MIDI out

// A module's midi_send_external: USB-MIDI packets (4 bytes each), onto the Move's MIDI port (cable 2) in the cycle's
// next MIDI out, beside Melodee's own. From a thread that plays modules (the audio thread, a render worker: a
// module's render) into that thread's own queue, never waiting; from any other thread (a module's own) one at a time
// into another.
thread_local bool plays_modules = false;
thread_local int module_queue = -1; // this playing thread's queue in link.module_out, once it has sent
std::mutex others_sending;
int send_module_midi(const uint8_t* packets, int length) {
    auto& link = move_link::Link::get();
    static constexpr uint8_t sizes[16] {0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1};
    int sent = 0;
    for (int at = 0; packets && at + 4 <= length; at += 4) {
        const uint8_t* p = packets + at;
        const unsigned size = sizes[p[0] & 0x0f];
        if (!size) continue;
        move_link::ExternalMidi m;
        m.size = uint8_t(size);
        for (unsigned k = 0; k < size; ++k) m.bytes[k] = p[1 + k];
        bool ok;
        if (plays_modules && module_queue < 0) module_queue = int(link.module_out_taken.fetch_add(1, std::memory_order_relaxed));
        if (plays_modules && module_queue < int(link.module_out.size())) ok = link.module_out[size_t(module_queue)].push(m);
        else if (plays_modules) ok = false; // more playing threads than queues: dropped, counted, never waited for
        else {
            std::lock_guard<std::mutex> one(others_sending);
            ok = link.module_other_out.push(m);
        }
        if (!ok) { link.module_dropped.fetch_add(1, std::memory_order_relaxed); break; }
        ++sent;
    }
    return sent;
}

// ---------------------------------------------------------------- the module as a plug-in

// One module as a juce::AudioPluginInstance, so the rack's PluginHandle plays it as any plug-in, and as a
// ScreenSource, so its pages are its own screen.
class SchwungModule final : public juce::AudioPluginInstance, public melodee::ScreenSource {
public:
    SchwungModule(std::unique_ptr<app::LoadedModule> loaded, bool is_instrument)
        : AudioPluginInstance(is_instrument ? BusesProperties().withOutput("Out", juce::AudioChannelSet::stereo())
                                            : BusesProperties().withInput("In", juce::AudioChannelSet::stereo()).withOutput("Out", juce::AudioChannelSet::stereo())),
          module(std::move(loaded)), instrument(is_instrument), pages_possible(!app::SchwungPages::shared_folder().empty()) {
        // Its values as hosted parameters: the knobs on its box in the Device View first (Schwung's chain editor),
        // then the rest in the module's order; a selector (set first, from its list) and an action are not values.
        std::vector<size_t> order;
        for (const auto& key : module->chain_knobs())
            for (size_t n = 0; n < module->params.size(); ++n)
                if (module->params[n].key == key && std::find(order.begin(), order.end(), n) == order.end()) order.push_back(n);
        for (size_t n = 0; n < module->params.size(); ++n)
            if (std::find(order.begin(), order.end(), n) == order.end()) order.push_back(n);
        for (size_t n : order) {
            const auto& p = module->params[n];
            if (p.selector || p.trigger()) continue;
            addHostedParameter(std::make_unique<Parameter>(*this, n));
        }
        if (!module->preset_name_param.empty() && module->preset_name.empty()) module->preset_name = module->get_now(module->preset_name_param);
    }
    ~SchwungModule() override {
        std::lock_guard<std::mutex> held(busy);
        pages.reset(); // its QuickJS before the module it reads
    }

    const juce::String getName() const override { return juce::String::fromUTF8(module->info().name.c_str()); }
    void fillInPluginDescription(juce::PluginDescription& d) const override {
        d.name = d.descriptiveName = getName();
        d.pluginFormatName = "Schwung";
        d.category = instrument ? "Instrument" : "Effect";
        d.manufacturerName = "Schwung";
        d.version = "2";
        d.fileOrIdentifier = juce::String::fromUTF8(module->info().dir.c_str());
        d.isInstrument = instrument;
        d.numInputChannels = instrument ? 0 : 2;
        d.numOutputChannels = 2;
    }
    void prepareToPlay(double, int) override {}
    void releaseResources() override {}
    double getTailLengthSeconds() const override { return instrument ? 2.0 : 0.5; }
    bool acceptsMidi() const override { return instrument || (module->fx_api && module->fx_api->on_midi); }
    bool producesMidi() const override { return false; }
    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }

    // ------------------------------------------------ its presets, as programs
    // Numbered as the module numbers them; the one it is on named as it says (its preset_name), the others by their
    // number (a module names only the preset it is on). Picked: set on its next block, then its name and every
    // value read back.
    int getNumPrograms() override {
        std::lock_guard<std::mutex> held(busy);
        return module->preset_param.empty() ? 1 : std::max(1, preset_count());
    }
    int getCurrentProgram() override {
        std::lock_guard<std::mutex> held(busy);
        return module->preset_param.empty() ? 0 : std::max(0, module->preset);
    }
    void setCurrentProgram(int program) override {
        if (module->preset_param.empty() || program < 0) return;
        std::lock_guard<std::mutex> held(busy);
        calls.set(*module, module->preset_param, std::to_string(program));
        module->preset = program;
        read_back();
    }
    const juce::String getProgramName(int program) override {
        std::lock_guard<std::mutex> held(busy);
        if (module->preset_param.empty()) return {};
        if (program == module->preset && !module->preset_name.empty()) return juce::String::fromUTF8(module->preset_name.c_str());
        return "Preset " + juce::String(program + 1);
    }
    void changeProgramName(int, const juce::String&) override {}

    // ------------------------------------------------ what the project keeps
    // JSON: every value as set_param() takes it, its preset, its whole state where it serves one (a user preset's
    // kind), its drawn pages' state and the user preset record (Schwung's My Presets).
    void getStateInformation(juce::MemoryBlock& out) override {
        std::lock_guard<std::mutex> held(busy);
        auto* kept = new juce::DynamicObject();
        auto* values = new juce::DynamicObject();
        for (auto* p : getParameters())
            if (auto* own = dynamic_cast<Parameter*>(p)) values->setProperty(juce::Identifier(module->params[own->index].key), juce::String(own->text_now()));
        kept->setProperty("values", juce::var(values));
        if (!module->preset_param.empty()) kept->setProperty("preset", module->preset);
        if (instrument)
            if (auto state = calls.get(*module, "state", std::chrono::milliseconds(200)); state && !state->empty())
                kept->setProperty("state", juce::String::fromUTF8(state->c_str()));
        if (pages) { kept_pages = pages->page_states(); kept_record = pages->preset_record(); }
        if (!kept_pages.empty()) kept->setProperty("pages", juce::String::fromUTF8(kept_pages.c_str()));
        if (!kept_record.empty()) kept->setProperty("record", juce::String::fromUTF8(kept_record.c_str()));
        const auto text = juce::JSON::toString(juce::var(kept), true).toStdString();
        out.replaceAll(text.data(), text.size());
    }
    // Back as kept: its preset first (it sets every value), its state, its selectors, then each value. Its pages
    // start again with their kept state on the next draw. Lines of key=value (the first cut's) are taken too.
    void setStateInformation(const void* data, int size) override {
        std::lock_guard<std::mutex> held(busy);
        const std::string text(static_cast<const char*>(data), size_t(std::max(size, 0)));
        std::vector<std::pair<std::string, std::string>> values;
        juce::var kept;
        if (!text.empty() && text[0] == '{' && juce::JSON::parse(juce::String::fromUTF8(text.c_str()), kept).wasOk() && kept.isObject()) {
            if (kept.hasProperty("preset") && !module->preset_param.empty()) {
                module->preset = int(kept["preset"]);
                calls.set(*module, module->preset_param, std::to_string(module->preset));
            }
            if (kept.hasProperty("state")) calls.set(*module, "state", kept["state"].toString().toStdString());
            if (auto* object = kept["values"].getDynamicObject())
                for (const auto& v : object->getProperties()) values.emplace_back(v.name.toString().toStdString(), v.value.toString().toStdString());
            kept_pages = kept["pages"].toString().toStdString();
            kept_record = kept["record"].toString().toStdString();
        } else {
            std::istringstream in(text);
            std::string line;
            while (std::getline(in, line))
                if (auto at = line.find('='); at != std::string::npos) values.emplace_back(line.substr(0, at), line.substr(at + 1));
        }
        for (int selectors = 1; selectors >= 0; --selectors)
            for (const auto& [key, value] : values) {
                const app::ModuleParam* p = module->param(key);
                if (!p || p->selector != bool(selectors)) continue;
                if (Parameter* own = hosted(key)) own->set_text(value);
                else calls.set(*module, key, value);
            }
        if (!module->preset_name_param.empty())
            if (auto name = calls.get(*module, module->preset_name_param, std::chrono::milliseconds(100)); name && !name->empty()) module->preset_name = *name;
        pages.reset(); // started again, with what was kept
        pages_failed = false;
    }

    // ------------------------------------------------ the audio thread
    // Melodee's tempo and transport told first (the modules read them through the host table); then, unless a caller
    // holds the module now (silence then, an effect's input passed on), the values set since, the notes, and whole
    // 128-frame blocks of the module (an instrument's handed out as the engine asks for them), or the effect over the
    // frames given.
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override {
        app::module_audio_thread();
        plays_modules = true;
        if (auto* head = getPlayHead())
            if (auto at = head->getPosition()) {
                if (auto bpm = at->getBpm()) app::set_module_tempo(float(*bpm));
                const auto signature = at->getTimeSignature().orFallback(juce::AudioPlayHead::TimeSignature {});
                app::set_module_transport(at->getIsPlaying(), at->getPpqPosition().orFallback(0.0), unsigned(std::max(1, signature.numerator)),
                                          unsigned(std::max(1, signature.denominator)));
            }
        if (!calls.begin(*module)) {
            if (instrument) buffer.clear();
            return;
        }
        void* instance = module->instance;
        if (dirty_any.exchange(false, std::memory_order_acq_rel))
            for (auto* p : getParameters())
                if (auto* own = dynamic_cast<Parameter*>(p); own && own->dirty.exchange(false, std::memory_order_acq_rel)) {
                    char text[96];
                    own->text_into(text, sizeof text);
                    const char* key = module->params[own->index].key.c_str();
                    if (module->api) module->api->set_param(instance, key, text);
                    else if (module->fx_api) module->fx_api->set_param(instance, key, text);
                }
        for (const auto meta : midi) {
            const auto m = meta.getMessage();
            const int size = std::min(m.getRawDataSize(), 3);
            if (size <= 0 || m.getRawData()[0] >= 0xf0) continue;
            if (module->api && module->api->on_midi) module->api->on_midi(instance, m.getRawData(), size, 0);
            else if (module->fx_api && module->fx_api->on_midi) module->fx_api->on_midi(instance, m.getRawData(), size, 0);
        }
        const int frames = buffer.getNumSamples();
        float* left = buffer.getWritePointer(0);
        float* right = buffer.getNumChannels() > 1 ? buffer.getWritePointer(1) : left;
        constexpr float scale = 1.0f / 32768.0f;
        if (instrument && module->api) {
            for (int f = 0; f < frames; ++f) {
                if (used >= app_frames) {
                    module->api->render_block(instance, made.data(), int(app_frames));
                    used = 0;
                }
                left[f] = made[2 * used] * scale;
                right[f] = made[2 * used + 1] * scale;
                ++used;
            }
        } else if (module->fx_api) {
            for (int at = 0; at < frames; at += int(app_frames)) {
                const int n = std::min(frames - at, int(app_frames));
                for (int f = 0; f < n; ++f) {
                    made[2 * f] = int16_t(std::clamp(left[at + f] * 32767.0f, -32768.0f, 32767.0f));
                    made[2 * f + 1] = int16_t(std::clamp(right[at + f] * 32767.0f, -32768.0f, 32767.0f));
                }
                module->fx_api->process_block(instance, made.data(), n);
                for (int f = 0; f < n; ++f) { left[at + f] = made[2 * f] * scale; right[at + f] = made[2 * f + 1] * scale; }
            }
        }
        calls.end();
    }

    // ------------------------------------------------ its own screen: Schwung's pages
    bool hasScreen() const override { return pages_possible; }
    void screenSize(uint32_t, uint32_t& width, uint32_t& height) const override {
        width = app::SchwungDisplay::width;
        height = app::SchwungDisplay::height;
    }
    // A frame: Schwung's ticks since the last, then its screen, all of it. Shown anew (another page was in view
    // since), Schwung's pages start over, as its host makes a new controller on every entry.
    bool screenDraw(const melodee_screen_frame& frame, bool& changed) override {
        std::unique_lock<std::mutex> held(busy, std::try_to_lock);
        if (!held.owns_lock()) return false;
        shift.store(frame.shift != 0, std::memory_order_relaxed);
        if (frame.redraw_all) entered = false;
        changed = frame.redraw_all != 0;
        drawn_at = Clock::now();
        if (!ready()) {
            for (uint32_t y = 0; y < frame.height; ++y) std::fill(frame.pixels + y * frame.stride, frame.pixels + y * frame.stride + frame.width, 0u);
            return true;
        }
        if (!entered) { pages->enter(); entered = true; left_seen = false; }
        if (stale) read_back();
        juce::Graphics g(image);
        pages->frame(g);
        note_left();
        const auto& lit = pages->screen().pixels;
        for (uint32_t y = 0; y < frame.height && y < uint32_t(app::SchwungDisplay::height); ++y)
            for (uint32_t x = 0; x < frame.width && x < uint32_t(app::SchwungDisplay::width); ++x) {
                const uint32_t colour = lit[size_t(y) * app::SchwungDisplay::width + x] ? 0xffffffu : 0u;
                uint32_t& to = frame.pixels[size_t(y) * frame.stride + x];
                if (to != colour) { to = colour; changed = true; }
            }
        ++frames_drawn;
        return true;
    }
    bool screenInput(const melodee_screen_input& input, bool& used) override {
        melodee::ScreenInput in;
        in.key = melodee::ScreenKey(std::min<uint32_t>(input.kind, uint32_t(melodee::ScreenKey::Erase)));
        in.value = input.value;
        in.shift = input.shift != 0;
        return screenEvent(in, used);
    }
    // The Move's controls as Schwung's shim hands them to its shadow UI: the jog a relative CC a detent, the click
    // and Back pressed and let go, a knob a relative CC a detent (knobs 1-6: the page's K1-K3 and their Shift cards).
    // Back used: it went up a layer; unused: Schwung's pages were at their top, and the shell leaves them.
    bool screenEvent(const melodee::ScreenInput& in, bool& used) override {
        std::unique_lock<std::mutex> held(busy, std::try_to_lock);
        if (!held.owns_lock()) return false;
        shift.store(in.shift, std::memory_order_relaxed);
        used = false;
        if (!ready()) { used = in.key != melodee::ScreenKey::Back; return true; }
        if (!entered) { pages->enter(); entered = true; left_seen = false; }
        auto cc = [&](uint8_t number, uint8_t value) { pages->midi(0xb0, number, value); };
        auto detents = [&](uint8_t number, int delta) {
            for (int n = 0; n < std::min(std::abs(delta), 16); ++n) cc(number, delta > 0 ? 1 : 127);
        };
        switch (in.key) {
        case melodee::ScreenKey::Wheel: detents(move::main_knob_cc, in.value); used = true; break;
        case melodee::ScreenKey::Push:
            cc(move::button_cc(move::Button::MainPush), 127);
            cc(move::button_cc(move::Button::MainPush), 0);
            used = true;
            break;
        case melodee::ScreenKey::Back: // up a layer; at the top, a later frame says it is out (screenLeft())
            cc(move::button_cc(move::Button::Back), 127);
            cc(move::button_cc(move::Button::Back), 0);
            used = true;
            break;
        case melodee::ScreenKey::Knob:
            if (in.index < 8 && in.value) { detents(uint8_t(move::knob_first_cc + in.index), in.value); used = true; }
            break;
        default: break;
        }
        redraw.store(true, std::memory_order_release);
        ++inputs_taken;
        return true;
    }
    // Back at the top of Schwung's pages, seen on a frame since the last call: out to the Device View. Shown
    // again, they start over.
    bool screenLeft() override { return left.exchange(false, std::memory_order_acq_rel); }
    // K1-K3 on a device that turns them as values (not handed to the page): the first three of its box's knobs.
    bool screenControls(std::array<int, 3>& indices) override {
        indices = {-1, -1, -1};
        const auto keys = module->chain_knobs();
        for (size_t k = 0; k < 3 && k < keys.size(); ++k)
            if (Parameter* own = hosted(keys[k])) indices[k] = own->getParameterIndex();
        return true;
    }
    // Schwung's pages tick: drawn again while in view, about 25 times a second (a picture unchanged goes nowhere).
    bool takeRedraw() override {
        return redraw.exchange(false, std::memory_order_acq_rel) || Clock::now() - drawn_at > std::chrono::milliseconds(40);
    }
    uint32_t screenKeys() const override { return melodee::screen_key_back | melodee::screen_key_knobs; }
    bool wantsProcess() const override { return calls.pending() || dirty_any.load(std::memory_order_acquire); }

    // For --melodee-plugin-open: frames drawn and inputs taken.
    unsigned frames_drawn = 0, inputs_taken = 0;

private:
    static constexpr unsigned app_frames = 128; // as Schwung calls a module
    // A module parameter as a 0..1 one: its value worked out as ModuleParam does, its text what set_param() takes.
    class Parameter final : public AudioPluginInstance::HostedParameter {
    public:
        Parameter(SchwungModule& owner, size_t n) : owner(owner), index(n) { value.store(float(param().fraction()), std::memory_order_relaxed); }
        float getValue() const override { return value.load(std::memory_order_relaxed); }
        void setValue(float v) override {
            value.store(std::clamp(v, 0.0f, 1.0f), std::memory_order_relaxed);
            dirty.store(true, std::memory_order_release);
            owner.dirty_any.store(true, std::memory_order_release);
        }
        float getDefaultValue() const override { return float(param().fraction()); }
        juce::String getName(int length) const override {
            const auto& p = param();
            return juce::String::fromUTF8((p.label.empty() ? p.name : p.label).c_str()).substring(0, length);
        }
        juce::String getLabel() const override { return juce::String::fromUTF8(param().unit.c_str()); }
        juce::String getParameterID() const override { return juce::String::fromUTF8(param().key.c_str()); }
        bool isDiscrete() const override { return param().kind != app::ModuleParam::Kind::Float; }
        int getNumSteps() const override {
            const auto& p = param();
            if (p.kind == app::ModuleParam::Kind::Enum) return std::max(2, int(p.options.size()));
            if (p.kind == app::ModuleParam::Kind::Int) return std::max(2, int(p.max - p.min) + 1);
            return AudioProcessorParameter::getDefaultNumParameterSteps();
        }
        juce::String getText(float v, int length) const override { return juce::String::fromUTF8(at(v).shown().c_str()).substring(0, length); }
        float getValueForText(const juce::String&) const override { return getValue(); }
        std::string text_now() const { return at(getValue()).text(); }
        // The same as text_now(), written into `out`: the audio thread's, nothing made on the heap.
        void text_into(char* out, size_t size) const {
            const auto& p = param();
            const double v = getValue();
            if (p.kind == app::ModuleParam::Kind::Enum) {
                const size_t count = std::max<size_t>(p.options.size(), 1);
                const size_t n = size_t(std::clamp<long>(std::lround(v * double(count - 1)), 0, long(count) - 1));
                if (p.options_as_string && n < p.options.size()) std::snprintf(out, size, "%s", p.options[n].c_str());
                else std::snprintf(out, size, "%zu", n);
            } else if (p.kind == app::ModuleParam::Kind::Int) {
                std::snprintf(out, size, "%ld", std::lround(p.min + v * (p.max - p.min)));
            } else {
                std::snprintf(out, size, "%.6g", p.min + v * (p.max - p.min));
            }
        }
        void set_text(const std::string& text) { setValue(fraction_of(text)); }
        // What the module now holds (its pages set it, a preset or a state changed it): shown and kept, not sent.
        void mirror(const std::string& text) { value.store(fraction_of(text), std::memory_order_relaxed); }
        std::atomic<bool> dirty {false};
        const size_t index;

    private:
        const app::ModuleParam& param() const { return owner.module->params[index]; }
        float fraction_of(const std::string& text) const {
            auto p = param();
            p.take(text);
            return float(p.fraction());
        }
        app::ModuleParam at(float v) const { // the parameter at `v` (0..1) of its range
            auto p = param();
            if (p.kind == app::ModuleParam::Kind::Enum) p.value = std::round(v * std::max<double>(0, double(p.options.size()) - 1));
            else {
                p.value = p.min + double(v) * (p.max - p.min);
                if (p.kind == app::ModuleParam::Kind::Int) p.value = std::round(p.value);
            }
            return p;
        }
        SchwungModule& owner;
        std::atomic<float> value {0};
    };

    // Schwung's pages out (its chain editor, Melodee's Device View), once each time they are entered: told through
    // screenLeft(), and started over when next drawn. Under `busy`.
    void note_left() {
        if (!pages->left() || left_seen) return;
        left_seen = true;
        entered = false;
        left.store(true, std::memory_order_release);
    }
    Parameter* hosted(const std::string& key) {
        for (auto* p : getParameters())
            if (auto* own = dynamic_cast<Parameter*>(p); own && module->params[own->index].key == key) return own;
        return nullptr;
    }
    int preset_count() {
        if (module->preset_count <= 0 && !module->preset_count_param.empty())
            if (auto count = calls.get(*module, module->preset_count_param, std::chrono::milliseconds(100)); count && !count->empty())
                module->preset_count = std::atoi(count->c_str());
        return module->preset_count;
    }
    // Every value, and the preset's name, as the module now has them (after a preset, a state): asked of it, shown
    // and kept. Under `busy`.
    void read_back() {
        stale = false;
        std::vector<std::string> keys;
        for (const auto& p : module->params) keys.push_back(p.key);
        if (!module->preset_name_param.empty()) keys.push_back(module->preset_name_param);
        const auto answers = calls.get(*module, keys, std::chrono::milliseconds(100));
        for (size_t n = 0; n < keys.size() && n < answers.size(); ++n) {
            if (!answers[n] || answers[n]->empty()) continue;
            if (n == module->params.size()) { module->preset_name = *answers[n]; continue; }
            if (Parameter* own = hosted(keys[n])) own->mirror(*answers[n]);
        }
    }

    // Schwung's pages, started on the first draw (its imports take their time): the module's host for them, its
    // module.json's declarations where it serves none, what Melodee kept of them. Under `busy`.
    bool ready() {
        if (pages) return true;
        if (!pages_possible || pages_failed) return false;
        app::CanvasPage::Host host;
        host.read = [this](const std::string& key) -> std::optional<std::string> {
            auto answer = calls.get(*module, key, std::chrono::milliseconds(20));
            if (answer && answer->empty() && (key == "ui_hierarchy" || key == "chain_params")) {
                const auto declared = module->declared(key); // what Schwung's chain host answers for it
                if (!declared.empty()) return declared;
            }
            if (answer && !answer->empty())
                if (Parameter* own = hosted(key)) own->mirror(*answer);
            return answer;
        };
        host.get = [read = host.read](const std::string& key) { return read(key).value_or(std::string()); };
        host.set = [this](const std::string& key, const std::string& value) {
            calls.set(*module, key, value);
            if (Parameter* own = hosted(key)) own->mirror(value);
            if (key == module->preset_param) { module->preset = std::atoi(value.c_str()); stale = true; }
            if (key == "state") stale = true; // a user preset loaded: every value read again
        };
        app::SchwungPages::Hooks hooks;
        hooks.slot = 1;
        hooks.component = instrument ? "synth" : "fx1";
        hooks.module_id = module->info().id;
        hooks.module_name = module->info().name;
        hooks.module_abbrev = module->info().abbrev;
        hooks.module_dir = module->info().dir;
        hooks.shift = [this] { return shift.load(std::memory_order_relaxed); };
        hooks.reader = [] { return false; };
        hooks.presets = instrument;                       // My Presets: a synth's state can be read
        hooks.instrument = false;                         // no Auto Sample row: Melodee-sample's AUTO SAMPLE page does that job
        hooks.modules = [] { return std::string("[]"); }; // swapped from the Device View (Shift + push), not from here
        hooks.page_states = kept_pages;
        hooks.preset_record = kept_record;
        std::string why;
        pages = app::SchwungPages::load(std::move(host), std::move(hooks), why);
        if (!pages) {
            pages_failed = true;
            std::fprintf(stderr, "melodee-one: %s's pages by Schwung's code would not start: %s\n", module->info().id.c_str(), why.c_str());
            return false;
        }
        entered = false;
        return true;
    }

    std::unique_ptr<app::LoadedModule> module;
    hooks::ModuleCalls calls;
    const bool instrument;
    const bool pages_possible; // Schwung's shared code is there (the Move's install, MELODEE_SCHWUNG_ROOT)
    std::array<int16_t, 2 * app_frames> made {};
    unsigned used = app_frames; // frames of `made` handed out
    std::atomic<bool> dirty_any {false};
    // The screen thread's (and the rack's, for presets and state): one at a time.
    std::mutex busy;
    std::unique_ptr<app::SchwungPages> pages;
    bool pages_failed = false, entered = false, stale = false, left_seen = false;
    std::atomic<bool> left {false};
    std::string kept_pages, kept_record; // its drawn pages' state and user preset record, as the project keeps them
    std::atomic<bool> shift {false}, redraw {true};
    Clock::time_point drawn_at {};
    juce::Image image {juce::Image::ARGB, app::SchwungDisplay::width, app::SchwungDisplay::height, true};
};

bool describe(const std::string& path, melodee::PluginFile& out) {
    app::ModuleInfo info;
    bool instrument = false;
    if (!find_module(path, info, instrument)) return false;
    out.name = info.name.empty() ? info.id : info.name;
    out.library = info.dsp;
    out.instrument = instrument ? 1 : 0;
    std::error_code e;
    if (info.api != 2) out.why = "Needs Schwung's v2 API";
    else if (!fs::exists(info.dsp, e)) out.why = "No dsp library";
    return true;
}

std::unique_ptr<juce::AudioPluginInstance> open(const melodee::PluginFile& file, double rate, int, std::string& why) {
    if (std::lround(rate) != 44100) { why = "Schwung modules play at 44.1 kHz"; return nullptr; }
    app::ModuleInfo info;
    bool instrument = false;
    if (!find_module(file.path, info, instrument)) { why = "Not a Schwung module"; return nullptr; }
    auto loaded = instrument ? app::LoadedModule::load(info, why) : app::LoadedModule::load_audio_fx(info, why);
    if (!loaded) return nullptr;
    return std::make_unique<SchwungModule>(std::move(loaded), instrument);
}

std::vector<std::pair<std::string, std::string>> folders() {
    const std::string root = modules_root();
    return {{root + "/sound_generators", "Schwung synths"}, {root + "/audio_fx", "Schwung effects"}};
}

const bool registered = [] {
    melodee::PluginKind kind;
    kind.tag = tag;
    kind.describe = describe;
    kind.open = open;
    kind.folders = folders;
    melodee::register_plugin_kind(kind);
    app::set_external_midi(send_module_midi);
    return true;
}();

} // namespace
