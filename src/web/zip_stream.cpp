// SPDX-License-Identifier: AGPL-3.0-only
#include "web/zip_stream.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace web {
namespace fs = std::filesystem;
namespace {

constexpr uint64_t zip_limit = 0xffffffffull; // no Zip64
constexpr size_t entry_limit = 0xffff;
constexpr uint16_t flags = 0x0800;   // names in UTF-8
constexpr uint16_t version = 20;     // 2.0: stored files in folders

const std::array<uint32_t, 256>& crc_table() {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t {};
        for (uint32_t n = 0; n < 256; ++n) {
            uint32_t c = n;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            t[n] = c;
        }
        return t;
    }();
    return table;
}

void le16(std::string& out, uint32_t v) { out += char(v & 0xff); out += char((v >> 8) & 0xff); }
void le32(std::string& out, uint32_t v) { le16(out, v & 0xffff); le16(out, v >> 16); }

// The header before a file's data (local) or in the directory at the end (central).
std::string header(const ZipPlan::Entry& e, bool central, uint32_t offset) {
    std::string out;
    le32(out, central ? 0x02014b50u : 0x04034b50u);
    if (central) le16(out, 0x0300 | version); // made on Unix
    le16(out, version);
    le16(out, flags);
    le16(out, 0); // stored
    le16(out, e.time);
    le16(out, e.date);
    le32(out, e.crc);
    le32(out, uint32_t(e.size));
    le32(out, uint32_t(e.size));
    le16(out, uint32_t(e.name.size()));
    le16(out, 0); // no extra field
    if (central) {
        le16(out, 0);              // no comment
        le16(out, 0);              // disk 0
        le16(out, 0);              // internal attributes
        le32(out, 0100644u << 16); // a plain file, rw-r--r--
        le32(out, offset);
    }
    return out + e.name;
}

// `size` bytes of `fd` from its start, a part at a time to `each`. False when it holds fewer, or `each` says stop.
bool read_whole(int fd, uint64_t size, std::vector<char>& buffer, const std::function<bool(const char*, size_t)>& each) {
    uint64_t at = 0;
    while (at < size) {
        const ssize_t got = ::pread(fd, buffer.data(), size_t(std::min<uint64_t>(size - at, buffer.size())), off_t(at));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 || !each(buffer.data(), size_t(got))) return false;
        at += uint64_t(got);
    }
    return true;
}

struct Closing {
    int fd;
    ~Closing() { if (fd >= 0) ::close(fd); }
};

} // namespace

uint32_t crc32_of(const void* data, size_t size, uint32_t crc) {
    const auto& table = crc_table();
    const auto* p = static_cast<const unsigned char*>(data);
    crc = ~crc;
    for (size_t n = 0; n < size; ++n) crc = table[(crc ^ p[n]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

std::string plan_zip(const std::string& folder, const std::string& top, ZipPlan& plan) {
    plan = ZipPlan {};
    std::error_code error;
    if (!fs::is_directory(folder, error)) return "Not a folder";
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(folder, error); !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
        const auto name = it->path().filename().string();
        if (!name.empty() && name[0] == '.') { // hidden: left out, and its insides
            if (it->is_directory(error) && !it->is_symlink(error)) it.disable_recursion_pending();
            continue;
        }
        if (it->is_symlink(error) || !it->is_regular_file(error)) continue;
        files.push_back(it->path());
    }
    if (error) return "Cannot read the folder";
    std::sort(files.begin(), files.end());
    if (files.size() > entry_limit) return "Too many files for a zip";
    uint64_t at = 0, directory = 0;
    for (const auto& file : files) {
        ZipPlan::Entry e;
        e.path = file.string();
        e.name = top + "/" + fs::relative(file, folder, error).generic_string();
        struct stat info {};
        if (::stat(e.path.c_str(), &info) != 0) return "Cannot read " + e.name;
        e.size = uint64_t(info.st_size);
        std::tm when {};
        const time_t changed = info.st_mtime;
        if (localtime_r(&changed, &when) && when.tm_year >= 80) {
            e.time = uint16_t(when.tm_hour << 11 | when.tm_min << 5 | when.tm_sec / 2);
            e.date = uint16_t((when.tm_year - 80) << 9 | (when.tm_mon + 1) << 5 | when.tm_mday);
        } else {
            e.date = 1 << 5 | 1; // 1 January 1980
        }
        if (Closing file {::open(e.path.c_str(), O_RDONLY | O_CLOEXEC)}; file.fd < 0) return "Cannot read " + e.name;
        at += 30 + e.name.size() + e.size;
        directory += 46 + e.name.size();
        if (e.size > zip_limit || at > zip_limit) return "Too big for a zip (4 GB)";
        plan.entries.push_back(std::move(e));
    }
    plan.bytes = at + directory + 22;
    if (plan.bytes > zip_limit) return "Too big for a zip (4 GB)";
    return {};
}

bool send_zip(const ZipPlan& plan, const std::function<bool(const std::string&)>& send) {
    std::vector<char> buffer(1 << 20);
    std::vector<ZipPlan::Entry> sent; // as they went out: each with its CRC, for the directory
    std::vector<uint32_t> offsets;
    uint64_t at = 0;
    for (const auto& planned : plan.entries) {
        // Each file's CRC read just before it goes out, so a file saved since the plan (an autosave) carries its own.
        // One of another length cannot fit the length promised, and one changed while it went out would unzip
        // damaged: either cuts the zip short, and the browser shows a failed download.
        ZipPlan::Entry e = planned;
        Closing file {::open(e.path.c_str(), O_RDONLY | O_CLOEXEC)};
        struct stat info {};
        if (file.fd < 0 || ::fstat(file.fd, &info) != 0 || uint64_t(info.st_size) != e.size) return false;
        uint32_t crc = 0;
        if (!read_whole(file.fd, e.size, buffer, [&](const char* p, size_t n) { crc = crc32_of(p, n, crc); return true; })) return false;
        e.crc = crc;
        offsets.push_back(uint32_t(at));
        std::string head = header(e, false, 0);
        if (!send(head)) return false;
        at += head.size();
        uint32_t going = 0;
        if (!read_whole(file.fd, e.size, buffer, [&](const char* p, size_t n) { going = crc32_of(p, n, going); return send(std::string(p, n)); }))
            return false; // cut short: the browser sees a broken zip
        if (going != e.crc) return false;
        at += e.size;
        sent.push_back(std::move(e));
    }
    std::string directory;
    for (size_t n = 0; n < sent.size(); ++n) directory += header(sent[n], true, offsets[n]);
    std::string end;
    le32(end, 0x06054b50u);
    le16(end, 0);
    le16(end, 0);
    le16(end, uint32_t(plan.entries.size()));
    le16(end, uint32_t(plan.entries.size()));
    le32(end, uint32_t(directory.size()));
    le32(end, uint32_t(at));
    le16(end, 0);
    return send(directory + end);
}

} // namespace web
