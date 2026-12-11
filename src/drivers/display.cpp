// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "drivers/display.h"
#include "drivers/link.h"
#include <algorithm>
#include <chrono>

Display::Display() = default;
Display::~Display() = default;

bool Display::present(const juce::Image& image) {
    presented.fetch_add(1, std::memory_order_relaxed);
    const auto started = std::chrono::steady_clock::now();
    const move::Frame frame = move::pack(image); // melodee-move's own packing: lit where light
    if (!first && std::equal(frame.begin(), frame.end(), last.begin())) return false;
    first = false;
    last.assign(frame.begin(), frame.end());
    auto& link = move_link::Link::get();
    link.screen.back() = frame;
    link.screen.publish();
    uint64_t on = 0;
    for (uint8_t b : frame) on += uint64_t(__builtin_popcount(b));
    lit.fetch_add(on, std::memory_order_relaxed);
    pushed.fetch_add(1, std::memory_order_relaxed);
    const auto us = uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
    last_push_us.store(us, std::memory_order_relaxed);
    if (us > max_push_us.load(std::memory_order_relaxed)) max_push_us.store(us, std::memory_order_relaxed);
    return true;
}

Display::Stats Display::stats() const {
    Stats s;
    s.presented = presented.load(); s.pushed = pushed.load(); s.pixels = lit.load(); s.clips = s.pushed;
    s.last_push_us = s.full_push_us = last_push_us.load(); s.max_push_us = max_push_us.load();
    return s;
}
