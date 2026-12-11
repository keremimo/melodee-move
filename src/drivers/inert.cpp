// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// What the MPC Sample has and Ableton Move has not, behind sample-base's own headers: USB audio to and from a
// computer (a UAC2 gadget), the screen as a USB webcam, the card lent to a computer over USB or shared over SMB,
// the CV sync lines and updates from a release zip. Each reports itself unavailable and changes nothing: the
// Move's USB-C is Ableton's (MIDI and audio of its own firmware), and nothing here may change a Move for good
// (melodee-move's AGENTS.md). Copied from melodee-brick's src/drivers/inert.cpp, which stands in for the same.
#include "drivers/card_share.h"
#include "drivers/clock_io.h"
#include "drivers/file_share.h"
#include "drivers/kernel_module.h"
#include "drivers/mirror_stream.h"
#include "drivers/screen_mirror.h"
#include "drivers/sd_update.h"
#include "drivers/usb_audio.h"
#include "drivers/usb_gadget.h"
#include "drivers/usb_network.h"
#include <cctype>
#include <cstring>

// --- USB audio (the gadget's UAC2 function) ----------------------------------

void UsbAudioOutput::start(const std::string&) {}
void UsbAudioOutput::stop() {}
std::string UsbAudioOutput::requested() const { return "off"; }
void UsbAudioOutput::push(const int32_t*, unsigned, const UsbStems*) {}
std::string UsbAudioOutput::json() const { return "{\"state\":\"off\",\"device\":\"\",\"note\":\"no USB audio gadget on the Move\"}"; }

void UsbAudioInput::start(const std::string&) {}
void UsbAudioInput::stop() {}
std::string UsbAudioInput::json() const { return "{\"state\":\"off\",\"device\":\"\",\"note\":\"no USB audio gadget on the Move\"}"; }

GadgetChange widen_uac2_playback(unsigned, const std::string&, const std::string&) { return {}; }
GadgetChange set_uac2_rate(unsigned, const std::string&, const std::string&) { return {}; }
std::string describe(const GadgetChange&) { return "no USB gadget"; }
bool gadget_mirror_live(const std::string&) { return false; }
// The gadget's network over USB-C, and sound cards on the USB host port: none on the Move.
std::string keep_usb_network(std::string&) { return {}; }
std::vector<UsbHostCard> list_usb_host_cards() { return {}; }
// modprobe for the USB host's in-tree modules: nothing is loaded into the Move's kernel.
bool kernel_module::probe(const std::vector<std::string>&, std::string* error) {
    if (error) *error = "no kernel modules on the Move";
    return false;
}

// --- The screen as a webcam ----------------------------------------------------

struct ScreenMirror::Worker {};
// The network stream (sample-base's for a kernel without the webcam's module): never made here.
struct MirrorStream::Worker {};
MirrorStream::~MirrorStream() = default;
const char* mirror_state_name(MirrorState state) {
    switch (state) {
    case MirrorState::Off: return "off";
    case MirrorState::Starting: return "starting";
    case MirrorState::Waiting: return "waiting";
    case MirrorState::Streaming: return "streaming";
    case MirrorState::CardShared: return "card-shared";
    case MirrorState::Failed: return "failed";
    }
    return "off";
}
ScreenMirror::ScreenMirror(const ScreenMirrorMode&) {}
ScreenMirror::~ScreenMirror() = default;
void ScreenMirror::set_mode(const ScreenMirrorMode&) {}
bool ScreenMirror::wants_frame() const { return false; }
void ScreenMirror::offer(const juce::Image&) {}
ScreenMirrorStatus ScreenMirror::status() const {
    ScreenMirrorStatus s;
    s.error = "no USB gadget on the Move";
    return s;
}

// --- The card: lent over USB, shared over SMB -----------------------------------

// The card is the first removable volume, its folder where it is mounted (drivers/system_services.cpp: the one
// card the firmware mounted).
CardVolumes find_card(const std::vector<StorageVolume>& volumes, const std::string& disk) {
    CardVolumes card;
    for (const auto& v : volumes) {
        if (!v.removable || v.ignore) continue;
        if (!disk.empty() && v.device.find(disk) == std::string::npos) continue;
        if (card.disk.empty()) {
            card.disk = v.device;
            auto slash = card.disk.rfind('/');
            if (slash != std::string::npos) card.disk = card.disk.substr(slash + 1);
        }
        card.volumes.push_back(v);
        if (!v.mountpoints.empty()) card.mounted.push_back(v);
    }
    return card;
}
std::string card_folder(const CardVolumes& card) {
    for (const auto& v : card.mounted)
        if (!v.mountpoints.empty()) return v.mountpoints.front();
    return {};
}

CardShare::CardShare(SystemServices& s, std::string sys_, std::string mountinfo_, std::string gadget_, std::string saved_)
    : services(s), sys(std::move(sys_)), mountinfo(std::move(mountinfo_)), gadget(std::move(gadget_)), saved(std::move(saved_)) {
    current.message = "no USB mass storage on the Move";
}
bool CardShare::lend() {
    current.message = "no USB mass storage on the Move";
    return false;
}
void CardShare::take_back(bool) {}
void CardShare::poll() {}
void CardShare::shutdown() {}
std::string CardShare::json() const { return "{\"state\":\"home\",\"connected\":false,\"note\":\"no USB mass storage on the Move\"}"; }

FileShare::FileShare() { current.error = "no SMB server on the Move"; }
FileShare::~FileShare() = default;
void FileShare::follow(const FileSharing&, const std::string&, bool) {}
FileShareStatus FileShare::status() const {
    std::lock_guard<std::mutex> hold(lock);
    return current;
}
void FileShare::let_go() {}

// --- CV sync lines ------------------------------------------------------------------

ClockIo::~ClockIo() = default;
bool ClockIo::input(bool) { return false; }
bool ClockIo::output(bool) { return false; }
void ClockIo::poll() {}
std::string ClockIo::json() const { return "{\"input\":null,\"output\":null,\"note\":\"no sync jacks on the Move\"}"; }

// --- Updates from a release zip ---------------------------------------------------------

namespace sd_update {

namespace {
// v1.2.3[-pre.N][-K-gHASH][-dirty] into numbers to compare; false when it is not a version.
bool parse(const std::string& text, std::vector<long>& numbers, std::string& pre, long& ahead) {
    size_t at = text.size() && (text[0] == 'v' || text[0] == 'V') ? 1 : 0;
    numbers.clear();
    pre.clear();
    ahead = 0;
    for (int part = 0; part < 3; ++part) {
        if (at >= text.size() || !std::isdigit(static_cast<unsigned char>(text[at]))) return false;
        long n = 0;
        while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at]))) n = n * 10 + (text[at++] - '0');
        numbers.push_back(n);
        if (part < 2) {
            if (at >= text.size() || text[at] != '.') return false;
            ++at;
        }
    }
    std::string rest = text.substr(at);
    if (rest.size() > 6 && rest.compare(rest.size() - 6, 6, "-dirty") == 0) rest.resize(rest.size() - 6);
    // git describe: -K-gHASH
    auto g = rest.rfind("-g");
    if (g != std::string::npos) {
        auto dash = rest.rfind('-', g - 1);
        if (dash != std::string::npos) {
            ahead = std::atol(rest.c_str() + dash + 1);
            rest.resize(dash);
        }
    }
    if (!rest.empty() && rest[0] == '-') pre = rest.substr(1);
    return true;
}
} // namespace

int compare_versions(const std::string& a, const std::string& b) {
    std::vector<long> na, nb;
    std::string pa, pb;
    long aa = 0, ab = 0;
    bool va = parse(a, na, pa, aa), vb = parse(b, nb, pb, ab);
    if (!va || !vb) return int(va) - int(vb);
    for (size_t i = 0; i < 3; ++i)
        if (na[i] != nb[i]) return na[i] < nb[i] ? -1 : 1;
    if (pa.empty() != pb.empty()) return pa.empty() ? 1 : -1; // a pre-release comes before its release
    if (pa != pb) return std::strcmp(pa.c_str(), pb.c_str()) < 0 ? -1 : 1;
    return aa == ab ? 0 : (aa < ab ? -1 : 1);
}

std::vector<std::string> zips_at(const std::string&, uint64_t) { return {}; }
Offer find(const Setup&, const std::string&, const std::string&, const std::vector<std::string>&) { return {}; }
bool start(const Setup&, const Offer&, const std::string&, std::string& error) {
    error = "no updates from the card on the Move yet";
    return false;
}
Status read_status(const std::string&) { return {}; }

} // namespace sd_update

// ---- The Move's own (no ALSA anywhere: its audio is the SPI page, drivers/audio.cpp)

#include "drivers/jacks.h"
#include "drivers/mixer.h"

// No mixer controls: the Move's codec is the XMOS's, behind the SPI link. The input the app asks for is what
// the XMOS gives (its sense CCs say microphone or line in), the speaker what it plays.
HardwareMixer::HardwareMixer(const std::string&) {}
HardwareMixer::~HardwareMixer() = default;
bool HardwareMixer::set(unsigned, const std::vector<long>&) { return false; }
bool HardwareMixer::input(const std::string&) { return false; }
std::string HardwareMixer::json() const { return "{\"available\":false,\"note\":\"the Move's codec is behind its SPI link\"}"; }
int HardwareMixer::switch_value(const char*) const { return -1; }
bool HardwareMixer::named_switch(const char*, bool) { return false; }
void HardwareMixer::silence_inputs() {}
SwitchIo speaker_switch_io() { return {[](int) { return -1; }, [](int, bool) { return false; }}; }

// The jacks: the XMOS reports the output's (CC 115, speaker or line out) on the controls; none as ALSA controls.
JackDetect::JackDetect(std::string card_) : card(std::move(card_)) {}
JackDetect::~JackDetect() = default;
unsigned JackDetect::poll(const Report&) { return 0; }
std::string JackDetect::json() const { return "{\"available\":false,\"note\":\"the Move's jacks are the XMOS's\"}"; }
void JackDetect::open_card() {}
void JackDetect::close_card() {}
void JackDetect::read_values() {}
