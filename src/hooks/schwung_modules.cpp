// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// Schwung's modules as a plug-in kind of melodee-sample's rack (its plugin/plugin_kinds.h), registered before the app
// starts: the sound generators and audio effects of the Move's Schwung install (/data/UserData/schwung/modules, or
// $MELODEE_SCHWUNG_MODULES), listed on the PLUG-INS picker's top as two folders, each opened through melodee-move's
// module host (src/app/module_host.*: Schwung's v2 API, as its Signal Chain loads one) and played as any plug-in:
// a PLUGIN track's instrument or an effect in a chain, its parameters on the cards, its values kept with the project.
//
// The rack opens it on its own thread (create_instance, its parameters read); the audio thread alone calls it from
// then on (notes, values, render), as Schwung's contract wants one thread for a module; the rack destroys it off the
// audio thread. Not yet (One Melodee's phase 4, what is left): a module's own pages (its canvas scripts, QuickJS) and
// menu, its presets as programs, Melodee's tempo and transport told to it, a source module (webstream) rendered ahead.
#include "app/module_host.h"
#include "melodee/plugin/plugin_files.h"
#include "melodee/plugin/plugin_kinds.h"
#include <juce_audio_processors_headless/juce_audio_processors_headless.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <sstream>

namespace fs = std::filesystem;

namespace {

constexpr const char* tag = "MOVE";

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

// One module as a juce::AudioPluginInstance, so the rack's PluginHandle plays it as any plug-in.
class SchwungModule final : public juce::AudioPluginInstance {
public:
    SchwungModule(std::unique_ptr<app::LoadedModule> loaded, bool is_instrument)
        : AudioPluginInstance(is_instrument ? BusesProperties().withOutput("Out", juce::AudioChannelSet::stereo())
                                            : BusesProperties().withInput("In", juce::AudioChannelSet::stereo()).withOutput("Out", juce::AudioChannelSet::stereo())),
          module(std::move(loaded)), instrument(is_instrument) {
        for (size_t n = 0; n < module->params.size(); ++n) {
            const auto& p = module->params[n];
            if (p.selector || p.trigger()) continue;
            addHostedParameter(std::make_unique<Parameter>(*this, n));
        }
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
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    // Its values as "key=value" lines; set back through the audio thread as a turn is.
    void getStateInformation(juce::MemoryBlock& out) override {
        std::string text;
        for (auto* p : getParameters())
            if (auto* own = dynamic_cast<Parameter*>(p)) text += module->params[own->index].key + "=" + own->text_now() + "\n";
        out.replaceAll(text.data(), text.size());
    }
    void setStateInformation(const void* data, int size) override {
        std::istringstream in(std::string(static_cast<const char*>(data), size_t(std::max(size, 0))));
        std::string line;
        while (std::getline(in, line)) {
            auto at = line.find('=');
            if (at == std::string::npos) continue;
            for (auto* p : getParameters())
                if (auto* own = dynamic_cast<Parameter*>(p); own && module->params[own->index].key == line.substr(0, at)) own->set_text(line.substr(at + 1));
        }
    }

    // Audio thread: the values turned since, the notes, then whole 128-frame blocks of the module (an instrument's
    // handed out as the engine asks for them), or the effect over the frames given.
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override {
        void* instance = module->instance;
        for (auto* p : getParameters())
            if (auto* own = dynamic_cast<Parameter*>(p); own && own->dirty.exchange(false, std::memory_order_acq_rel)) {
                const std::string text = own->text_now();
                const std::string& key = module->params[own->index].key;
                if (module->api) module->api->set_param(instance, key.c_str(), text.c_str());
                else if (module->fx_api) module->fx_api->set_param(instance, key.c_str(), text.c_str());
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
            return;
        }
        if (module->fx_api) {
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
    }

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
        void set_text(const std::string& text) {
            auto p = param();
            p.take(text);
            setValue(float(p.fraction()));
        }
        std::atomic<bool> dirty {false};
        const size_t index;

    private:
        const app::ModuleParam& param() const { return owner.module->params[index]; }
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

    std::unique_ptr<app::LoadedModule> module;
    const bool instrument;
    std::array<int16_t, 2 * app_frames> made {};
    unsigned used = app_frames; // frames of `made` handed out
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
    return true;
}();

} // namespace
