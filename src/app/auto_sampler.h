// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "app/module_host.h"
#include "app/project_store.h"
#include "melodee/engine/command.h"
#include "melodee/shell/auto_sample.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace melodee {
struct ExternalIo; // engine/external_notes.h
struct ProbeNote;  // engine/print_render.h
class RecallRing;  // engine/recall_ring.h
} // namespace melodee

// Melodee's auto sampler on the Move (docs/UI.md, "Instruments"; MELODEE.md,
// Print and freeze, Auto sample): a module track's sound, or a MIDI track's
// instrument outside, played a key at a time and kept as an MPC keygroup
// program (.xpm and its WAVs), which a new keygroup track then plays.
//
// A module: its own instance plays on a thread of its own at the lowest
// priority, faster than real time, as Melodee's print host plays a plug-in;
// the track's own instance and the audio thread are never touched. A MIDI
// track's instrument (Melodee's external path, engine/external_notes.h): in
// real time, at an ordinary thread's priority, each note sent on the track's
// MIDI port and channel by the MIDI thread once the input's clock reaches its
// frame (Outbox), and heard at the input Sampling records (the engine's input
// ring, Audio Recall's), set to the track's INPUT while it plays; each note
// cut to where its sound starts, its DC taken out, its release fitted above
// the input's noise. A key it plays nothing on is not kept (its neighbours'
// keygroups take its keys); nothing heard at all is an error, not a program.
// Done playing, failed or called off, every key it sent is let go at once.
//
// The check runs first and reads nothing from the instrument: Melodee's own
// probes (engine/auto_probe.h) find drums, mono and glide, the accent and
// velocity layers, takes, whether it sustains (loops, engine/loop_find.h)
// and how long to hold each key; the release is fitted to how the sampled
// notes fell (engine/release_fit.h). The settings and findings are
// Melodee's AutoSampleSettings (shell/auto_sample.h), the program Melodee's
// .xpm (shell/xpm_write.h).
namespace app {

// What plays the notes and hears them.
class NoteSource {
public:
    // A note as it was heard: both sides, and where its key was let go.
    struct Take {
        std::vector<float> left, right;
        uint64_t held = 0;
        bool cut = false;  // the tail ran out before it fell silent
        std::string error; // empty: heard; "stopped": called off
    };
    virtual ~NoteSource() = default;
    // Nothing playing, until what is left of the last note has died away.
    virtual void settle() = 0;
    // `key` held `hold` seconds and let go, kept until it has been silent for 0.2 s (`tail` seconds at most).
    virtual Take play(int key, int velocity, float hold, float tail) = 0;
    // These notes (`at` frames in, on or off) over `frames`, both sides as one; empty and `error` set where they were
    // not heard.
    virtual std::vector<float> run(const std::vector<melodee::ProbeNote>& notes, uint64_t frames, std::string& error) = 0;
    virtual float silence() const { return 0.000316f; } // what counts as silent: -70 dB; an input's own noise and a little more
    virtual bool live() const { return false; }         // an instrument outside, heard at an input in real time
    virtual std::string trouble() const { return {}; }  // what went wrong meanwhile (an input that clipped): nothing to sample
};

// A source rendered on the sampler's thread, a block at a time: a module's
// instance, or (tests) anything else.
class RenderedSource : public NoteSource {
public:
    virtual void note(int key, int velocity) = 0; // velocity 0: let go
    virtual void quiet() = 0;                     // every note off
    virtual void render(float* left, float* right, unsigned frames) = 0;
    void settle() override;
    Take play(int key, int velocity, float hold, float tail) override;
    std::vector<float> run(const std::vector<melodee::ProbeNote>& notes, uint64_t frames, std::string& error) override;
};
// A Schwung module of its own, set as the track's (its preset and values).
std::unique_ptr<NoteSource> module_source(const ModuleInfo& info, const SynthFile& state, std::string& error);

// A MIDI track's notes for its instrument outside: posted by the sampler's
// thread at frames of the input's clock, taken by the MIDI thread in their
// order once the input has reached them (Studio::auto_sample_pump()).
class Outbox {
public:
    void post(const melodee::Command& command, uint64_t at);
    void forget(); // what was posted and not taken yet is dropped
    bool due(uint64_t now, melodee::Command& out);
    bool empty() const;

private:
    mutable std::mutex lock;
    std::multimap<uint64_t, melodee::Command> waiting; // by frame, in the order posted
};
// The live engine's: the notes into `box`, the input from `ring` (its frames
// counted since the start: the input's clock). Once `stopped` is set the
// clock runs on and nothing more is heard, so a note waiting for its frames
// ends whether the audio thread runs or not; what is posted then is due at
// once (its key let go).
std::shared_ptr<melodee::ExternalIo> ring_io(Outbox& box, const melodee::RecallRing& ring, const std::atomic<bool>* stopped);
// The instrument on MIDI track `track`, played and heard through `io`: the
// input listened to with nothing playing (its silence), then a note of `key`
// (how long a note takes to come back). Null and `error` set where not: "No
// sound at input" (nothing came back), "Input not quiet", "Input fell
// behind", "stopped".
std::unique_ptr<NoteSource> live_source(std::shared_ptr<melodee::ExternalIo> io, unsigned track, uint8_t key, float rate,
                                        const std::atomic<bool>* stopped, std::string& error);
// The key the check of an instrument outside opens on: in the range asked
// for, an octave clear of its top, but never outside keys 36-60, where a
// pitch reads clearly (48 where it can).
uint8_t first_key(const melodee::AutoSampleSettings& settings);

class AutoSampler {
public:
    enum class Phase : uint8_t { Idle, Opening, Checking, Checked, Sampling, Writing, Done, Failed };
    using Opener = std::function<std::unique_ptr<NoteSource>(std::string& error)>;
    struct Job {
        unsigned track = 0;
        std::string name;    // the program's
        std::string folder;  // Keygroups/: the program goes in <folder>/<name>/
        bool sample = false; // false: the check alone
        bool live = false;   // an instrument outside (a MIDI track's), played in real time
    };
    ~AutoSampler(); // the thread called off and waited for
    // Starts the check, then (job.sample) the sampling, on a thread of its
    // own. False while one runs.
    bool start(const Job& job, const melodee::AutoSampleSettings& settings, Opener open);
    void cancel(); // called off: what was made is deleted
    bool running() const { return phase_now() == Phase::Opening || phase_now() == Phase::Checking || phase_now() == Phase::Sampling || phase_now() == Phase::Writing; }
    bool live() const { return live_job.load(); } // the job started last plays an instrument outside
    // Playing it now (opening, checking, sampling; writing the program plays nothing).
    bool plays_outside() const {
        const auto now = phase_now();
        return live() && (now == Phase::Opening || now == Phase::Checking || now == Phase::Sampling);
    }

    Phase phase_now() const { return phase.load(); }
    unsigned done() const { return notes_done.load(); }
    unsigned total() const { return notes_total.load(); }
    // What the check heard, the error, and the program made: copies.
    melodee::AutoFindings findings() const;
    std::string error() const;
    std::string program() const; // the .xpm, once Done
    std::vector<std::string> heard() const; // the check's rows, as the sheet lists them
    unsigned track() const { return job_now.track; }
    void reset(); // back to Idle once its result was taken
    // An instrument outside: the notes its job posts (the MIDI thread takes
    // them, Studio::auto_sample_pump()), and the flag that calls it off, for
    // the opener's ring_io() and live_source().
    Outbox& outbox() { return notes; }
    const std::atomic<bool>* stopping() const { return &cancelled; }

private:
    void run(Job job, melodee::AutoSampleSettings settings, Opener open);
    void fail(const std::string& why);
    std::thread thread;
    std::atomic<Phase> phase {Phase::Idle};
    std::atomic<bool> cancelled {false};
    std::atomic<bool> live_job {false}; // Job::live of the job started last (read by the MIDI thread)
    std::atomic<unsigned> notes_done {0}, notes_total {0};
    mutable std::mutex lock;
    melodee::AutoFindings found;
    std::string why, made;
    std::vector<std::string> rows;
    Job job_now;
    Outbox notes;
};
const char* phase_name(AutoSampler::Phase phase); // "IDLE", "OPENING", "CHECKING", ...

// `melodee-autosample`'s words after the command (MELODEE.md, Print and
// freeze): "TRACK [LOW-HIGH] [step N] [layers N] [hold S] [tail S]
// [pre|post] [loop] [raw|peak] [check]"; TRACK 1-16, keys as numbers or
// names (C4 is 60, as Melodee names them). False and `error` set where it
// cannot be read.
struct AutoCommand {
    unsigned track = 0; // 0-15
    bool check = false; // the check alone
    melodee::AutoSampleSettings settings;
};
bool parse_autosample(const std::string& text, AutoCommand& out, std::string& error);

// The check alone (the thread's; tests call it directly): what `source` is.
// Not heard (`heard` false) when called off, or when a note was not heard
// (`error` says why).
melodee::AutoFindings check_source(NoteSource& source, const melodee::AutoSampleSettings& settings, std::vector<std::string>* rows = nullptr,
                                   const std::atomic<bool>* cancelled = nullptr, std::string* error = nullptr);

} // namespace app
