#pragma once
// Pure file logic for the guest save, without any game code, so it can be tested alone.

#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <utility>

namespace savefiles {

namespace fs = std::filesystem;
inline constexpr char const* kPrefix = "guest_";

// CCGameManager.dat -> guest_CCGameManager.dat, with or without folders in front.
// Only save files: the game reads its own animation files (.plist) through the same functions.
inline std::string guestName(std::string const& path) {
    auto slash = path.find_last_of("/\\");
    size_t at = slash == std::string::npos ? 0 : slash + 1;
    auto name = path.substr(at);
    if (!name.ends_with(".dat") || name.starts_with(kPrefix)) return path;
    return path.substr(0, at) + kPrefix + name;
}

inline bool isRealSave(std::string const& name) {
    return name.starts_with("CC") && name.ends_with(".dat");
}

using Fingerprint = std::map<std::string, std::pair<uintmax_t, fs::file_time_type>>;

// Size and date of every real save file.
inline Fingerprint fingerprint(fs::path const& folder) {
    Fingerprint out;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        auto name = it->path().filename().string();
        std::error_code e1, e2;
        if (!isRealSave(name) || !it->is_regular_file(e1)) continue;
        auto size = it->file_size(e1);
        auto time = it->last_write_time(e2);
        if (!e1 && !e2) out[name] = { size, time };
    }
    return out;
}

// Copies all real saves. An older backup is only replaced after the new one is complete.
inline bool backup(fs::path const& from, fs::path const& to) {
    auto files = fingerprint(from);
    if (files.empty()) return false;
    std::error_code ec;
    auto temp = to;
    temp += "_new";
    fs::remove_all(temp, ec);
    ec.clear();
    fs::create_directories(temp, ec);
    if (ec) return false;
    for (auto const& [name, info] : files) {
        fs::copy_file(from / name, temp / name, fs::copy_options::overwrite_existing, ec);
        if (ec || fs::file_size(temp / name, ec) != info.first || ec) return false;
    }
    fs::remove_all(to, ec);
    ec.clear();
    fs::rename(temp, to, ec);
    return !ec;
}

} // namespace savefiles
