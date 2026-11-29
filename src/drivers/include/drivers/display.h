// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include "drivers/display_canvas.h"
#include <juce_graphics/juce_graphics.h>
#include <atomic>
#include <cstdint>
#include <vector>

// Ableton Move's stand-in for sample-base's drivers/display.h (the same API): the runtime draws at the Move's
// 128 x 64, one colour (canvas(): smaller than the MPC's screen, so the app draws for it itself), and present()
// packs the frame into the Move's 1024 bytes for the SPI cycle (drivers/link.h), which hands its six chunks to
// the XMOS as it asks for them. A pixel is lit where the image is light.
class Display {
public:
    struct Stats {
        uint64_t presented = 0; // Frames handed to present(), changed or not
        uint64_t pushed = 0;    // Frames that changed and went to the cycle
        uint64_t pixels = 0;    // Pixels lit in the frames pushed
        uint64_t clips = 0;     // One a push
        uint32_t last_push_us = 0, max_push_us = 0, full_push_us = 0;
    };
    Display();
    ~Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;
    DisplayCanvas canvas() const { return DisplayCanvas::small(128, 64, true); }
    // Screen thread: `image` (ARGB, 128 x 64) to the screen. False, handing nothing over, when it packs to the
    // frame handed over last.
    bool present(const juce::Image& image);
    Stats stats() const;
private:
    std::vector<uint8_t> last;
    bool first = true;
    std::atomic<uint64_t> presented {0}, pushed {0}, lit {0};
    std::atomic<uint32_t> last_push_us {0}, max_push_us {0};
};
