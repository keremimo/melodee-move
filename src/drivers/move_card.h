// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include <cstdlib>
#include <string>

// Where Melodee keeps its files on the Move, which has no card (docs/ONE_MELODEE.md): a folder of the Move's user data
// stands in for one (src/drivers/system_services.cpp reports it, src/hooks/move_card.cpp names it to the runtime).
namespace move_card {

// Melodee's own: <this>/Melodee/Projects, Samples, settings... as on a card.
constexpr const char* default_folder = "/data/UserData/melodee-card";
// What melodee-move's own app kept, before the switch: read once, never written (src/hooks/carry_over.h).
constexpr const char* old_home = "/data/UserData/Melodee";

// MELODEE_CARD elsewhere (the simulated Move's runs).
inline std::string folder() {
    const char* forced = std::getenv("MELODEE_CARD");
    return forced && *forced ? forced : default_folder;
}
// Schwung's modules (MELODEE_SCHWUNG_MODULES in the checks), as src/hooks/schwung_modules.cpp finds them.
inline std::string modules() {
    const char* own = std::getenv("MELODEE_SCHWUNG_MODULES");
    return own && *own ? own : "/data/UserData/schwung/modules";
}

} // namespace move_card
