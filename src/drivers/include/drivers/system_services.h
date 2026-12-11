// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include <cstdint>
#include <string>
#include <vector>

// The Move's stand-in for sample-base's drivers/system_services.h (same
// API): the MPC asks its storage service (edisksd) and logind over the
// system bus; the Move has neither, so there is no bus. Its one card is
// mounted by the firmware itself (TrimUI's at /mnt/SDCARD, Knulli's
// /userdata), so volumes() reports it as a fixed volume.
struct StorageVolume {
    std::string object, device, sys_path, type, media, label; // object: the service's path for mount requests
    bool removable = false, read_only = false, ignore = false; // ignore: HintIgnore, the MPC's own partitions
    std::vector<std::string> mountpoints;
};

class SystemServices {
public:
    SystemServices();
    ~SystemServices();
    SystemServices(const SystemServices&) = delete;
    SystemServices& operator=(const SystemServices&) = delete;
    void poll();
    bool stopping() const { return stop_requested; }
    std::string storage_json();
    std::vector<StorageVolume> volumes(); // the card the firmware mounted, if any
    bool mount(const std::string& object, bool mounted);
    bool available() const { return false; }
    uint64_t storage_generation() const { return generation; }
private:
    uint64_t generation = 0;
    bool stop_requested = false;
};
