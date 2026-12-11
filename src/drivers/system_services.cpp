// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "drivers/system_services.h"
#include "drivers/move_card.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace {

std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + '"';
}

} // namespace

SystemServices::SystemServices() = default;
SystemServices::~SystemServices() = default;

void SystemServices::poll() {}

std::vector<StorageVolume> SystemServices::volumes() {
    // The Move has no card: Melodee's folder in the Move's user data stands in for one, made if it is not there
    // (drivers/move_card.h; MELODEE_CARD elsewhere: the simulated Move's runs). It is the only storage the app sees.
    const std::string path = move_card::folder();
    std::error_code e;
    std::filesystem::create_directories(path, e);
    StorageVolume v;
    v.object = "move-storage";
    v.device = "move";
    v.type = "folder";
    v.media = "internal";
    v.label = "Move";
    v.removable = false;
    v.read_only = false;
    v.mountpoints.push_back(path);
    return {v};
}

std::string SystemServices::storage_json() {
    std::string out = "{\"service\":false,\"volumes\":[";
    bool first = true;
    for (const auto& v : volumes()) {
        out += first ? "" : ",";
        first = false;
        out += "{\"device\":" + quoted(v.device) + ",\"type\":" + quoted(v.type) + ",\"mountpoint\":" + quoted(v.mountpoints.front()) +
               "}";
    }
    return out + "]}";
}

// The firmware mounts the card; the Move does not mount or unmount it.
bool SystemServices::mount(const std::string&, bool) { return false; }
