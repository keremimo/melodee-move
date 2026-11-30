// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
// The Move has no card: Melodee's folder in the Move's user data stands in for one (src/drivers/move_card.h), named to
// sample-base's runtime as a storage space of its own (SAMPLE_BASE_STORAGE: /data, the mount it is on, is no card to
// melodee-sample, which looks for one under /data/UserData/). Set before main(), as the other hooks are, so the app
// finds it when it first asks (MelodeeApp reads its settings there as it is made).
//
// On the first start, what melodee-move's own app kept in /data/UserData/Melodee comes over to it (carry_over.h), the
// old home left as it was; MELODEE_OLD_HOME names another (the simulated Move's check). A card with nothing to carry
// starts with MIDI Config's port at USB, the Move's one (cable 2: a computer on USB-C and a device on USB-A together;
// the shell's default is the MPC's 1/8" jacks, which the Move has not). Not for a control command (`--ctl`), which only
// talks to a running Melodee.
#include "drivers/move_card.h"
#include "hooks/carry_over.h"
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

bool control_command() {
    std::ifstream in("/proc/self/cmdline", std::ios::binary);
    const std::string args((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (size_t at = 0; at < args.size(); at += std::strlen(args.c_str() + at) + 1)
        if (!std::strncmp(args.c_str() + at, "--ctl", 5)) return true;
    return false;
}

// Run as root (over SSH): what this made goes to the owner of the folder the card is in (the Move's `ableton`), so
// Melodee started by Schwung as that user can write its card.
void give_to_parent_owner(const std::filesystem::path& path) {
    if (geteuid() != 0) return;
    struct stat owner {};
    if (stat(path.parent_path().c_str(), &owner) != 0 || owner.st_uid == 0) return;
    if (lchown(path.c_str(), owner.st_uid, owner.st_gid) != 0) return;
    std::error_code e;
    if (std::filesystem::is_directory(path, e))
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path, e))
            if (lchown(entry.path().c_str(), owner.st_uid, owner.st_gid) != 0) continue;
}

const bool set = [] {
    if (control_command()) return true; // only talks to a running Melodee: nothing made, nothing carried
    const std::string card = move_card::folder();
    std::error_code e;
    const bool made = !std::filesystem::exists(card, e);
    std::filesystem::create_directories(card, e);
    if (const char* given = std::getenv("SAMPLE_BASE_STORAGE"); !given || !*given) setenv("SAMPLE_BASE_STORAGE", card.c_str(), 1);
    const char* old = std::getenv("MELODEE_OLD_HOME");
    const auto report = carry::carry_over(old && *old ? old : move_card::old_home, card, move_card::modules());
    if (report.done) {
        std::fprintf(stderr, "melodee-move: carried over from %s: %u projects, %u kits, %u files, %u module states, %u chops\n",
                     old && *old ? old : move_card::old_home, report.projects, report.kits, report.files, report.modules, report.chops);
        for (const auto& note : report.notes) std::fprintf(stderr, "melodee-move: carry-over: %s\n", note.c_str());
    } else if (!report.notes.empty()) {
        for (const auto& note : report.notes) std::fprintf(stderr, "melodee-move: carry-over not done: %s\n", note.c_str());
    }
    const auto settings = std::filesystem::path(card) / "Melodee" / "settings";
    if (!std::filesystem::exists(settings, e)) {
        std::filesystem::create_directories(settings.parent_path(), e);
        std::ofstream(settings) << "midi_port=1\n";
        give_to_parent_owner(made ? std::filesystem::path(card) : settings.parent_path());
    } else if (made) give_to_parent_owner(card);
    return true;
}();

} // namespace
