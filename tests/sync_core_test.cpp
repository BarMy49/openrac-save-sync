// The sync on folders in a temporary directory: the start's decision, uploads with their backups,
// downloads that replace the card whole, what is left alone, and the SMB address checks. No game,
// no network (the SMB connection tried is to this computer's closed port).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "openrac/games/rac1_save.h"
#include "sync_core.hpp"

namespace fs = std::filesystem;
using namespace save_sync;

namespace {

int failures = 0;

void expect(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

void put(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

std::string get(const fs::path& path) {
    std::string text;
    read_text(path.u8string(), text);
    return text;
}

int count_dirs(const fs::path& dir) {
    int n = 0;
    std::error_code e;
    for (fs::directory_iterator it(dir, e), end; !e && it != end; it.increment(e)) {
        n += it->is_directory() ? 1 : 0;
    }
    return n;
}

// A card as the port keeps one: a save folder with the game's files, and the port's own extras.
void make_card(const fs::path& card, const std::string& tag) {
    put(card / "BESCES-50916RATCHET" / "icon.sys", "icon");
    put(card / "BESCES-50916RATCHET" / "game.dat", "progress " + tag);
    put(card / "BESCES-50916RATCHET" / "game.dat.mods", "{\"mods\": []}");
}

void test_decide() {
    const Card none{};
    const Card a{1, false}, b{2, false}, c{3, false};
    expect(decide(none, none, false, 0) == Action::Nothing, "nothing anywhere");
    expect(decide(a, none, false, 0) == Action::Upload, "remote empty: upload");
    expect(decide(none, a, false, 0) == Action::Download, "local empty: download");
    expect(decide(a, a, false, 0) == Action::Nothing, "same: nothing");
    expect(decide(a, b, true, 1) == Action::Ask, "only the remote changed: ask");
    expect(decide(b, a, true, 1) == Action::Upload, "only here changed: upload");
    expect(decide(b, c, true, 1) == Action::Conflict, "both changed: conflict");
    expect(decide(a, b, false, 0) == Action::Conflict, "no last sync: conflict");
}

void test_names_and_digest() {
    expect(syncs("save0.bin") && syncs("save0.bin.mods") && syncs("BESCES-50916RATCHET"), "game files sync");
    expect(!syncs(".backup_123") && !syncs("save0.bin.tmp") && !syncs(".save0.bin.moddata.tmp"),
           "the port's hidden and temporary files do not");
    Snapshot one{{"a", {1, 2}}}, two{{"a", {1, 3}}}, three{{"b", {1, 2}}};
    expect(digest(one) != digest(two) && digest(one) != digest(three), "digests tell cards apart");
    std::uint64_t back = 0;
    expect(parse_hex(hex(digest(one)), back) && back == digest(one), "hex round trip");
}

void test_round_trip(const fs::path& root) {
    const fs::path here = root / "here" / "SCES_509.16";
    const fs::path other = root / "other" / "SCES_509.16";
    const fs::path nas = root / "nas";
    fs::create_directories(nas);
    make_card(here, "A");
    put(here / ".backup_1_before_the_game_cleared_a_save" / "x", "port's own backup");

    std::string error;
    auto store = folder_store(nas.u8string(), error);
    expect(store != nullptr, "folder store opens: " + error);
    if (!store) {
        return;
    }

    Snapshot local;
    expect(local_read(here.u8string(), local, error) && local.size() == 3, "local card read, hidden folder left out");

    // Upload twice: the second keeps the first as a backup.
    Info info{"2026-12-12T18:04:05", "test", hex(digest(local))};
    expect(remote_write(*store, "SCES_509.16", local, info, "20261212-180405", 2, error) && error.empty(),
           "first upload: " + error);
    expect(get(nas / "SCES_509.16" / "BESCES-50916RATCHET" / "game.dat") == "progress A", "uploaded file");
    expect(!fs::exists(nas / "SCES_509.16.incoming"), "no incoming folder left");
    put(here / "BESCES-50916RATCHET" / "game.dat", "progress B");
    expect(local_read(here.u8string(), local, error), "read again");
    info.digest = hex(digest(local));
    for (int i = 0; i < 3; ++i) {
        error.clear();
        expect(remote_write(*store, "SCES_509.16", local, info, "20261212-18040" + std::to_string(6 + i), 2, error),
               "later upload: " + error);
    }
    expect(count_dirs(nas / "SCES_509.16.backups") == 2, "backups pruned to 2");
    expect(get(nas / "SCES_509.16" / "BESCES-50916RATCHET" / "game.dat") == "progress B", "latest uploaded");

    Info read_back;
    expect(remote_read_info(*store, "SCES_509.16", read_back, error) && read_back.device == "test"
               && read_back.digest == hex(digest(local)),
           "info read back");

    // Download on another device that has a slot the NAS does not, and a hidden file of the port's.
    make_card(other, "old");
    put(other / "BESCES-50916RATCHET" / "extra.bin", "only here");
    put(other / "BESCES-50916RATCHET" / ".game.dat.moddata.tmp", "port temp");
    Snapshot remote;
    expect(remote_read(*store, "SCES_509.16", remote, read_back, error) && digest(remote) == digest(local),
           "remote read matches");
    const fs::path backups = root / "mod-data" / "backups";
    expect(local_backup(other.u8string(), backups.u8string(), "20261212-190000", 3, error), "local backup: " + error);
    expect(local_apply(other.u8string(), remote, error), "download applied: " + error);
    expect(get(other / "BESCES-50916RATCHET" / "game.dat") == "progress B", "downloaded file");
    expect(!fs::exists(other / "BESCES-50916RATCHET" / "extra.bin"), "file the NAS lacks removed");
    expect(fs::exists(other / "BESCES-50916RATCHET" / ".game.dat.moddata.tmp"), "port's hidden file untouched");
    expect(get(backups / "20261212-190000" / "BESCES-50916RATCHET" / "extra.bin") == "only here",
           "the replaced card is in the backup");
    Snapshot after;
    expect(local_read(other.u8string(), after, error) && digest(after) == digest(remote), "both sides the same");

    // The fingerprint moves when the game writes.
    const std::string before = fingerprint(other.u8string());
    put(other / "BESCES-50916RATCHET" / "game.dat", "progress C, longer");
    expect(fingerprint(other.u8string()) != before, "fingerprint sees a write");
}

void test_errors(const fs::path& root) {
    std::string error;
    expect(folder_store((root / "not-mounted").u8string(), error) == nullptr && !error.empty(),
           "a missing folder is an error, not a new folder");
    expect(!fs::exists(root / "not-mounted"), "and it was not made");

    Snapshot empty;
    expect(local_read((root / "no-card-yet").u8string(), empty, error) && empty.empty(), "no card yet: no files");

    // A save that is not one is refused; an empty slot (level -1) answers RANGE and passes.
    Snapshot bad{{"BESCES-50916RATCHET/save0.bin", Bytes(100, 0)}};
    expect(!check_rac1(bad, error), "garbage save refused");
    Snapshot other_files{{"BESCES-50916RATCHET/icon.sys", Bytes(10, 1)}};
    expect(check_rac1(other_files, error), "other files are not checked");

    error.clear();
    expect(smb_store("smb://", "", "", "", 2, error) == nullptr && !error.empty(), "an SMB address with no server");
    error.clear();
    expect(smb_store("smb://127.0.0.1:1/share", "", "", "", 2, error) == nullptr && !error.empty(),
           "an SMB server that is not there: " + error);
    expect(is_smb_url("SMB://nas/x") && !is_smb_url("/Volumes/NAS"), "smb:// told from a path");
}

}  // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / ("save-sync-test-" + std::to_string(std::rand()));
    fs::remove_all(root);
    fs::create_directories(root);

    test_decide();
    test_names_and_digest();
    test_round_trip(root);
    test_errors(root);

    fs::remove_all(root);
    if (failures == 0) {
        std::cout << "sync_core: all passed\n";
        return 0;
    }
    std::cerr << failures << " failed\n";
    return 1;
}
