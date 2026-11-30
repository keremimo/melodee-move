// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// sample-base's power key on Ableton Move (drivers/power_button.h), as melodee-move's own runtime answered it
// (src/move/power.h there): a short press of the Move's power button opens "shut down?" in the XMOS, which reports it
// on cable 14 (the SPI cycle hands the reports over, drivers/link.h) until the app answers. Here a question opening
// counts as a press and its release, the XMOS taking it back as another, so the app's Exit sheet opens and closes
// with it; the app answers with answer(): no, and the XMOS drops it; yes, and the Move is asked to shut down
// (com.ableton.system, as Ableton's app does), the XMOS cutting the power once halt is through. Held ten seconds,
// the button cuts the power in the XMOS alone.
#include "drivers/power_button.h"
#include "drivers/link.h"
#include "move/power.h"
#include <chrono>
#include <sstream>
#include <thread>

namespace {
uint64_t monotonic_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
constexpr uint64_t no_settles_ns = 1'000'000'000ull; // the XMOS reports the question gone a few exchanges after a no
} // namespace

PowerButton::PowerButton(std::filesystem::path input_class_, std::filesystem::path devices_)
    : input_class(std::move(input_class_)), devices(std::move(devices_)) {}
PowerButton::~PowerButton() = default;
void PowerButton::open_device() {}

unsigned PowerButton::poll() {
    auto& link = move_link::Link::get();
    unsigned changes = 0;
    std::array<uint8_t, 2> report;
    while (link.power_in.pop(report)) {
        if (report[1] <= 100) battery = report[1];
        const uint64_t now = monotonic_ns();
        if (!(report[0] & move::power::asking_flag)) { // nothing asked, or the XMOS took it back
            if (question) { question = false; ++press_count; changes += 2; timestamp_ns = now; }
            answered_ns = 0;
            continue;
        }
        if (question) continue;
        if (answered_ns && now - answered_ns < no_settles_ns) continue; // our no's own question, not yet dropped
        answered_ns = 0;
        question = true;
        ++press_count;
        changes += 2;
        timestamp_ns = now;
    }
    return changes;
}

bool PowerButton::asks() const { return true; }

bool PowerButton::answer(bool off, std::string& why) {
    auto& link = move_link::Link::get();
    const bool open = question;
    question = false;
    if (!off) {
        if (!open) return true; // nothing asked: nothing to say
        answered_ns = monotonic_ns();
        link.answer_wanted.store(1, std::memory_order_release);
        return true;
    }
    // Yes, out first (the MIDI thread puts it among the lights, the cycle sends it), then the Move's own shutdown.
    const uint32_t before = link.answered_yes.load();
    link.answer_wanted.store(2, std::memory_order_release);
    for (int waited = 0; waited < 100 && link.answered_yes.load() == before; ++waited)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // a few exchanges: through the cycle to the XMOS
    return move::power::shut_down(why);
}

std::string PowerButton::json() const {
    std::ostringstream out;
    out << "{\"available\":true,\"device\":\"move:xmos\",\"key\":\"power\",\"asks\":true,\"asking\":" << (question ? "true" : "false")
        << ",\"presses\":" << press_count << ",\"charge\":" << battery << ",\"timestamp_ns\":" << timestamp_ns << '}';
    return out.str();
}
