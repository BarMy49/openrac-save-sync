// The sync with no game in it (sync_core.hpp).
#include "sync_core.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "openrac/games/rac1_save.h"

namespace save_sync {

namespace fs = std::filesystem;

namespace {

bool ends_with(const std::string& text, const std::string& end) {
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

std::string join(const std::string& dir, const std::string& name) {
    return dir.empty() ? name : dir + "/" + name;
}

fs::path native(const std::string& utf8) {
    return fs::u8path(utf8);
}

std::string utf8(const fs::path& path) {
    return path.generic_u8string();
}

}  // namespace

bool syncs(const std::string& name) {
    return !name.empty() && name[0] != '.' && !ends_with(name, ".tmp");
}

std::uint64_t digest(const Snapshot& snapshot) {
    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](std::uint8_t byte) {
        h ^= byte;
        h *= 1099511628211ull;
    };

    // The path, a zero, the size in 8 bytes, the bytes: no two different cards run together.
    for (const auto& [path, bytes] : snapshot) {
        for (const char c : path) {
            mix(static_cast<std::uint8_t>(c));
        }
        mix(0);
        const std::uint64_t size = bytes.size();
        for (int i = 0; i < 8; ++i) {
            mix(static_cast<std::uint8_t>(size >> (8 * i)));
        }
        for (const std::uint8_t b : bytes) {
            mix(b);
        }
    }
    return h;
}

std::string hex(std::uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(value));
    return text;
}

bool parse_hex(const std::string& text, std::uint64_t& out) {
    if (text.size() != 16) {
        return false;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        value <<= 4;
        if (c >= '0' && c <= '9') {
            value |= static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            value |= static_cast<std::uint64_t>(c - 'a' + 10);
        } else {
            return false;
        }
    }
    out = value;
    return true;
}

bool is_smb_url(const std::string& location) {
    std::string start = location.substr(0, 6);
    std::transform(start.begin(), start.end(), start.begin(), [](unsigned char c) { return std::tolower(c); });
    return start == "smb://";
}

std::unique_ptr<Store> open_store(const RemoteConfig& config, std::string& error) {
    if (config.location.empty()) {
        error = "no remote set (the Remote setting in the launcher)";
        return nullptr;
    }
    if (is_smb_url(config.location)) {
        return smb_store(config.location, config.user, config.password, config.domain,
                         config.timeout_seconds, error);
    }
    return folder_store(config.location, error);
}

// ---- Trees ----

namespace {

bool read_tree_into(Store& store, const std::string& dir, const std::string& prefix, Snapshot& out,
                    std::string& error, int depth) {
    // A card has one folder in it; anything deeper is not the game's.
    if (depth > 4) {
        return true;
    }
    std::vector<Entry> entries;
    if (!store.list(dir, entries, error)) {
        return false;
    }
    for (const Entry& entry : entries) {
        if (!syncs(entry.name)) {
            continue;
        }
        const std::string path = join(dir, entry.name);
        const std::string relative = join(prefix, entry.name);
        if (entry.dir) {
            if (!read_tree_into(store, path, relative, out, error, depth + 1)) {
                return false;
            }
        } else {
            Bytes bytes;
            if (!store.read_file(path, bytes, error)) {
                return false;
            }
            out[relative] = std::move(bytes);
        }
    }
    return true;
}

}  // namespace

bool read_tree(Store& store, const std::string& dir, Snapshot& out, std::string& error) {
    out.clear();
    const int there = store.is_dir(dir, error);
    if (there < 0) {
        return false;
    }
    if (there == 0) {
        return true;
    }
    return read_tree_into(store, dir, "", out, error, 0);
}

bool write_tree(Store& store, const std::string& dir, const Snapshot& snapshot, std::string& error) {
    if (!store.make_dir(dir, error)) {
        return false;
    }
    std::vector<std::string> made;
    for (const auto& [relative, bytes] : snapshot) {
        // The folders on the way, each once.
        for (std::size_t slash = relative.find('/'); slash != std::string::npos;
             slash = relative.find('/', slash + 1)) {
            const std::string folder = join(dir, relative.substr(0, slash));
            if (std::find(made.begin(), made.end(), folder) == made.end()) {
                if (!store.make_dir(folder, error)) {
                    return false;
                }
                made.push_back(folder);
            }
        }
        if (!store.write_file(join(dir, relative), bytes, error)) {
            return false;
        }
    }
    return true;
}

bool remove_tree(Store& store, const std::string& dir, std::string& error) {
    const int there = store.is_dir(dir, error);
    if (there <= 0) {
        return there == 0;
    }
    std::vector<Entry> entries;
    if (!store.list(dir, entries, error)) {
        return false;
    }
    for (const Entry& entry : entries) {
        const std::string path = join(dir, entry.name);
        if (entry.dir ? !remove_tree(store, path, error) : !store.remove_file(path, error)) {
            return false;
        }
    }
    return store.remove_dir(dir, error);
}

// ---- Keys ----

std::string format_keys(const std::map<std::string, std::string>& keys) {
    std::string text;
    for (const auto& [key, value] : keys) {
        text += key + "=" + value + "\n";
    }
    return text;
}

std::map<std::string, std::string> parse_keys(const std::string& text) {
    std::map<std::string, std::string> keys;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto equals = line.find('=');
        if (equals != std::string::npos && equals > 0) {
            keys[line.substr(0, equals)] = line.substr(equals + 1);
        }
    }
    return keys;
}

// ---- The remote copy ----

namespace {

Info info_of(const std::string& text) {
    const auto keys = parse_keys(text);
    Info info;
    const auto get = [&keys](const char* key) {
        const auto it = keys.find(key);
        return it == keys.end() ? std::string() : it->second;
    };
    info.saved = get("saved");
    info.device = get("device");
    info.digest = get("digest");
    return info;
}

// A name in `dir` that is not taken: `name`, else name-2, name-3...
bool free_name(Store& store, const std::string& dir, const std::string& name, std::string& out,
               std::string& error) {
    for (int n = 1; n < 100; ++n) {
        const std::string candidate = join(dir, n == 1 ? name : name + "-" + std::to_string(n));
        const int there = store.is_dir(candidate, error);
        if (there < 0) {
            return false;
        }
        if (there == 0) {
            out = candidate;
            return true;
        }
    }
    error = "no free backup name for " + name;
    return false;
}

// Keeps the newest `keep` folders of `dir` (their names sort by time).
bool prune(Store& store, const std::string& dir, int keep, std::string& error) {
    if (store.is_dir(dir, error) != 1) {
        return true;
    }
    std::vector<Entry> entries;
    if (!store.list(dir, entries, error)) {
        return false;
    }
    std::vector<std::string> names;
    for (const Entry& entry : entries) {
        if (entry.dir && syncs(entry.name)) {
            names.push_back(entry.name);
        }
    }
    std::sort(names.begin(), names.end());
    const std::size_t keep_count = keep < 0 ? 0 : static_cast<std::size_t>(keep);
    for (std::size_t i = 0; i + keep_count < names.size(); ++i) {
        if (!remove_tree(store, join(dir, names[i]), error)) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool remote_read_info(Store& store, const std::string& card, Info& info, std::string& error) {
    info = Info{};
    Bytes bytes;
    std::string ignored;
    // A remote with no .info yet (nothing uploaded) is not an error.
    if (!store.read_file(card + ".info", bytes, ignored)) {
        return store.is_dir("", error) >= 0;
    }
    info = info_of(std::string(bytes.begin(), bytes.end()));
    return true;
}

bool remote_read(Store& store, const std::string& card, Snapshot& out, Info& info, std::string& error) {
    return read_tree(store, card, out, error) && remote_read_info(store, card, info, error);
}

bool remote_write(Store& store, const std::string& card, const Snapshot& snapshot, const Info& info,
                  const std::string& stamp, int keep, std::string& error) {
    const std::string incoming = card + ".incoming";
    const std::string backups = card + ".backups";

    // 1. The whole card beside the current one. A crash here leaves the current one as it was.
    if (!remove_tree(store, incoming, error) || !write_tree(store, incoming, snapshot, error)) {
        return false;
    }

    // 2. The current one into the backups (or away, with none kept).
    const int there = store.is_dir(card, error);
    if (there < 0) {
        return false;
    }
    std::string previous;
    if (there == 1) {
        if (!store.make_dir(backups, error) || !free_name(store, backups, stamp, previous, error)
            || !store.rename(card, previous, error)) {
            return false;
        }
    }

    // 3. The new one in its place; on failure the old one goes back.
    if (!store.rename(incoming, card, error)) {
        std::string ignored;
        if (!previous.empty()) {
            store.rename(previous, card, ignored);
        }
        return false;
    }

    // 4. What it is. The card is in place already: a .info that cannot be written is logged by the
    // caller but the upload stands (the next start reads the files themselves).
    const std::map<std::string, std::string> keys = {
        {"digest", info.digest}, {"device", info.device}, {"saved", info.saved}, {"format", "1"}};
    const std::string text = format_keys(keys);
    std::string info_error;
    store.remove_file(card + ".info", info_error);
    if (!store.write_file(card + ".info", Bytes(text.begin(), text.end()), info_error)) {
        error = "uploaded, but " + card + ".info was not written: " + info_error;
    }

    std::string prune_error;
    if (!prune(store, backups, keep, prune_error) && error.empty()) {
        error = "uploaded, but old backups were not removed: " + prune_error;
    }
    return true;
}

// ---- The local card ----

bool local_read(const std::string& card_dir, Snapshot& out, std::string& error) {
    auto store = folder_store(card_dir, error);
    if (!store) {
        // A card folder not made yet (no game ever saved on this device) has no files.
        std::error_code e;
        if (!fs::exists(native(card_dir), e)) {
            out.clear();
            error.clear();
            return true;
        }
        return false;
    }
    return read_tree(*store, "", out, error);
}

bool local_apply(const std::string& card_dir, const Snapshot& snapshot, std::string& error) {
    std::error_code e;
    const fs::path root = native(card_dir);
    fs::create_directories(root, e);

    for (const auto& [relative, bytes] : snapshot) {
        const fs::path target = root / native(relative);
        fs::create_directories(target.parent_path(), e);
        const fs::path temp = target.parent_path() / native("." + utf8(target.filename()) + ".sync.tmp");
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            out.flush();
            if (!out) {
                error = "cannot write " + utf8(temp);
                fs::remove(temp, e);
                return false;
            }
        }
        // std::filesystem::rename replaces the target, on Windows too.
        fs::rename(temp, target, e);
        if (e) {
            error = "cannot put " + relative + " in place: " + e.message();
            fs::remove(temp, e);
            return false;
        }
    }

    // The synced files the snapshot does not have go (a slot the other device never had).
    Snapshot now;
    if (!local_read(card_dir, now, error)) {
        return false;
    }
    for (const auto& [relative, bytes] : now) {
        if (snapshot.find(relative) == snapshot.end()) {
            fs::remove(root / native(relative), e);
        }
    }
    return true;
}

bool local_backup(const std::string& card_dir, const std::string& backups_dir, const std::string& stamp,
                  int keep, std::string& error) {
    Snapshot card;
    if (!local_read(card_dir, card, error)) {
        return false;
    }
    if (card.empty()) {
        return true;
    }
    std::error_code e;
    fs::create_directories(native(backups_dir), e);
    auto store = folder_store(backups_dir, error);
    if (!store) {
        return false;
    }
    std::string folder;
    if (!free_name(*store, "", stamp, folder, error) || !write_tree(*store, folder, card, error)) {
        return false;
    }
    return prune(*store, "", keep < 1 ? 1 : keep, error);
}

std::string fingerprint(const std::string& card_dir) {
    std::error_code e;
    std::vector<std::string> lines;
    for (fs::recursive_directory_iterator it(native(card_dir), e), end; !e && it != end; it.increment(e)) {
        const std::string name = utf8(it->path().filename());
        if (!syncs(name)) {
            if (it->is_directory(e)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(e)) {
            continue;
        }
        const auto size = it->file_size(e);
        const auto time = it->last_write_time(e).time_since_epoch().count();
        lines.push_back(utf8(it->path()) + "|" + std::to_string(static_cast<unsigned long long>(size)) + "|"
                        + std::to_string(static_cast<long long>(time)));
    }
    std::sort(lines.begin(), lines.end());
    std::string all;
    for (const auto& line : lines) {
        all += line + "\n";
    }
    return all;
}

bool check_rac1(const Snapshot& snapshot, std::string& error) {
    for (const auto& [relative, bytes] : snapshot) {
        const auto slash = relative.rfind('/');
        const std::string name = slash == std::string::npos ? relative : relative.substr(slash + 1);
        // save0.bin ... save4.bin (not save0.bin.mods)
        if (name.size() < 9 || name.compare(0, 4, "save") != 0 || !ends_with(name, ".bin")) {
            continue;
        }
        const int fault = openrac_rac1_save_check(bytes.data(), bytes.size());
        // OK is a save; RANGE is what an empty slot answers.
        if (fault != OPENRAC_RAC1_SAVE_OK && fault != OPENRAC_RAC1_SAVE_RANGE) {
            error = relative + " is not a Ratchet & Clank save (check " + std::to_string(fault) + ")";
            return false;
        }
    }
    return true;
}

// ---- What to do at start ----

Action decide(const Card& local, const Card& remote, bool have_last, std::uint64_t last) {
    if (remote.empty) {
        return local.empty ? Action::Nothing : Action::Upload;
    }
    if (!local.empty && local.digest == remote.digest) {
        return Action::Nothing;
    }
    if (local.empty) {
        return Action::Download;
    }
    if (have_last && local.digest == last) {
        return Action::Ask;
    }
    if (have_last && remote.digest == last) {
        return Action::Upload;
    }
    return Action::Conflict;
}

const char* action_name(Action action) {
    switch (action) {
        case Action::Nothing: return "in sync";
        case Action::Upload: return "upload";
        case Action::Download: return "download";
        case Action::Ask: return "remote newer";
        case Action::Conflict: return "conflict";
    }
    return "?";
}

// ---- Helpers ----

namespace {

bool local_time(std::tm& parts) {
    const std::time_t now = std::time(nullptr);
#if defined(_WIN32)
    return localtime_s(&parts, &now) == 0;
#else
    return localtime_r(&now, &parts) != nullptr;
#endif
}

std::string format_now(const char* format) {
    std::tm parts{};
    char text[32] = "";
    if (local_time(parts)) {
        std::strftime(text, sizeof text, format, &parts);
    }
    return text;
}

}  // namespace

std::string now_stamp() {
    return format_now("%Y%m%d-%H%M%S");
}

std::string now_iso() {
    return format_now("%Y-%m-%dT%H:%M:%S");
}

std::string short_time(const std::string& iso) {
    // 2026-12-12T18:04:05 -> 12-12 18:04
    if (iso.size() < 16) {
        return iso;
    }
    return iso.substr(5, 5) + " " + iso.substr(11, 5);
}

bool read_text(const std::string& path, std::string& out) {
    std::ifstream in(native(path), std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream all;
    all << in.rdbuf();
    out = all.str();
    return true;
}

bool write_text(const std::string& path, const std::string& text) {
    std::error_code e;
    const fs::path target = native(path);
    const fs::path temp = target.parent_path() / native("." + utf8(target.filename()) + ".tmp");
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out.flush()) {
            return false;
        }
    }
    fs::rename(temp, target, e);
    return !e;
}

}  // namespace save_sync
