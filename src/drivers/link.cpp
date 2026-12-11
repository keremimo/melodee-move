// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "drivers/link.h"
#include <sys/eventfd.h>
#include <unistd.h>

namespace move_link {

Link::Link() { wake = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); }

Link& Link::get() {
    static Link link;
    return link;
}

void Link::wake_midi() {
    if (wake < 0) return;
    const uint64_t one = 1;
    [[maybe_unused]] auto written = ::write(wake, &one, sizeof one);
}

} // namespace move_link
