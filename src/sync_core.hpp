// The sync with no game in it: a memory card folder read whole, a remote store (a folder, or an SMB
// share through libsmb2) the card is copied to and from, and the decision at start. Tested by
// tests/sync_core_test.cpp; the mod (save_sync.cpp) runs it on its worker thread.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace save_sync {

using Bytes = std::vector<std::uint8_t>;

// A card's files: each path relative to the card folder ('/' between folders) to its bytes. A
// Ratchet & Clank card is about 360 KB, so it is read and written whole.
using Snapshot = std::map<std::string, Bytes>;

// Returns whether a file or folder of this name takes part in the sync: not the port's hidden
// temporary files (a leading dot, `.backup_*` folders) nor its `.tmp` copies.
bool syncs(const std::string& name);

// The FNV-1a hash of a snapshot's paths and bytes: two cards with the same files hash the same.
std::uint64_t digest(const Snapshot& snapshot);
std::string hex(std::uint64_t value);
bool parse_hex(const std::string& text, std::uint64_t& out);

// ---- Stores: where a card is kept ----

struct Entry {
    std::string name;
    bool dir = false;
};

// The few file operations the sync needs, on paths relative to the store's root with '/' between
// folders. Each returns false with `error` set when it fails.
class Store {
public:
    virtual ~Store() = default;

    // What it is, for the log (never a password).
    virtual std::string describe() const = 0;

    // 1: a folder is at `path`, 0: nothing is, -1: it could not be asked (`error`).
    virtual int is_dir(const std::string& path, std::string& error) = 0;
    virtual bool list(const std::string& dir, std::vector<Entry>& out, std::string& error) = 0;
    virtual bool read_file(const std::string& path, Bytes& out, std::string& error) = 0;
    // Creates or replaces the file.
    virtual bool write_file(const std::string& path, const Bytes& data, std::string& error) = 0;
    // Succeeds when the folder is there already.
    virtual bool make_dir(const std::string& path, std::string& error) = 0;
    virtual bool remove_file(const std::string& path, std::string& error) = 0;
    // An empty folder.
    virtual bool remove_dir(const std::string& path, std::string& error) = 0;
    // `to` must not exist (SMB renames never replace).
    virtual bool rename(const std::string& from, const std::string& to, std::string& error) = 0;
};

// A folder on this computer (a mounted share, a synced folder). Its root must exist already: an
// unmounted share is an error, never a new local folder.
std::unique_ptr<Store> folder_store(const std::string& root, std::string& error);

// An SMB share: `url` is smb://[domain;][user@]server[:port]/share[/path]. `user`, `password` and
// `domain`, when not empty, override the URL's. Connects at once; null with `error` when it cannot.
std::unique_ptr<Store> smb_store(const std::string& url, const std::string& user,
                                 const std::string& password, const std::string& domain,
                                 int timeout_seconds, std::string& error);

// What the remote setting names: an smb:// URL, or else a folder path.
struct RemoteConfig {
    std::string location;
    std::string user;
    std::string password;
    std::string domain;
    int timeout_seconds = 10;
};
bool is_smb_url(const std::string& location);
std::unique_ptr<Store> open_store(const RemoteConfig& config, std::string& error);

// The tree under `dir` into `out` (paths relative to `dir`), the files `syncs` keeps. A folder that
// is not there reads as no files.
bool read_tree(Store& store, const std::string& dir, Snapshot& out, std::string& error);
// Writes `snapshot` under `dir`, making the folders.
bool write_tree(Store& store, const std::string& dir, const Snapshot& snapshot, std::string& error);
// Removes `dir` and everything in it; nothing there is a success.
bool remove_tree(Store& store, const std::string& dir, std::string& error);

// ---- The remote copy of a card ----
//
// Under the remote's root, for the card folder named `card` (SCES_509.16):
//   <card>/                    the card as last uploaded
//   <card>.info                when, from where, and its digest (text, key=value lines)
//   <card>.incoming/           an upload on its way; renamed to <card>/ once whole
//   <card>.backups/<stamp>/    the copies an upload replaced, the newest `keep` kept

struct Info {
    std::string saved;   // local time of the upload, 2026-12-12T18:04:05
    std::string device;  // the device's name, as the player set it
    std::string digest;  // hex of the card's digest
};

std::string format_keys(const std::map<std::string, std::string>& keys);
std::map<std::string, std::string> parse_keys(const std::string& text);

bool remote_read(Store& store, const std::string& card, Snapshot& out, Info& info, std::string& error);
// Only the .info (missing: empty Info, true).
bool remote_read_info(Store& store, const std::string& card, Info& info, std::string& error);
bool remote_write(Store& store, const std::string& card, const Snapshot& snapshot, const Info& info,
                  const std::string& stamp, int keep, std::string& error);

// ---- The local card ----

bool local_read(const std::string& card_dir, Snapshot& out, std::string& error);
// Makes the card folder hold exactly `snapshot`: each file replaced whole (written beside it, then
// renamed over it), the synced files it does not have removed.
bool local_apply(const std::string& card_dir, const Snapshot& snapshot, std::string& error);
// Copies the card folder to <backups_dir>/<stamp>/ and keeps the newest `keep` copies.
bool local_backup(const std::string& card_dir, const std::string& backups_dir, const std::string& stamp,
                  int keep, std::string& error);
// The sizes and times of the card's files: it changing says the game wrote something. Cheap
// enough to ask on the game's thread.
std::string fingerprint(const std::string& card_dir);

// Every save<N>.bin in `snapshot` is a Ratchet & Clank save or an empty slot (the SDK's check).
bool check_rac1(const Snapshot& snapshot, std::string& error);

// ---- What to do at start ----

enum class Action {
    Nothing,   // in sync, or nothing anywhere
    Upload,    // only this device's card changed since the last sync (or the remote has none)
    Download,  // this device has no saves; the remote has
    Ask,       // only the remote changed since the last sync: offer it
    Conflict,  // both changed since the last sync (or there was none): ask which to keep
};

struct Card {
    std::uint64_t digest = 0;
    bool empty = true;
};

// `last` is the digest both sides had at the last sync, when `have_last`.
Action decide(const Card& local, const Card& remote, bool have_last, std::uint64_t last);
const char* action_name(Action action);

// ---- Small helpers ----

// Local time: 20261212-180405 and 2026-12-12T18:04:05.
std::string now_stamp();
std::string now_iso();
// "12-12 18:04" from now_iso()'s form, for a short line on screen.
std::string short_time(const std::string& iso);

bool read_text(const std::string& path, std::string& out);
bool write_text(const std::string& path, const std::string& text);

}  // namespace save_sync
