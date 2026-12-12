// Save Sync: Ratchet & Clank's memory card copied to a NAS (an SMB share, through libsmb2) or a
// folder each time the game saves and when it quits; at the title screen, when the remote copy is
// newer than this device's, the game's own prompt box asks whether to download it (README.md).
//
// Threads: the port calls everything here on the game's thread. File and network work runs on one
// worker thread of the mod's (Worker), so a slow or sleeping NAS never stalls a frame; the game's
// thread posts jobs and takes their results in on_frame. Only the game's thread calls the port.
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "openrac/games/rac1.hpp"
#include "openrac/mod.hpp"
#include "sync_core.hpp"

namespace {

using namespace save_sync;
namespace fs = std::filesystem;

// ---- Settings ----

struct Config {
    RemoteConfig remote;
    std::string device;
    std::string on_start;  // ask | newer | off
    bool upload_on_save = true;
    bool upload_on_quit = true;
    bool notices = true;
    bool trace = false;
    int backups = 10;
};

// ---- Jobs, run on the worker (or, at start and quit, on the game's thread) ----

enum class JobKind { Check, Upload, Download };

const char* job_name(JobKind kind) {
    switch (kind) {
        case JobKind::Check: return "check";
        case JobKind::Upload: return "upload";
        case JobKind::Download: return "download";
    }
    return "?";
}

struct Job {
    JobKind kind = JobKind::Check;
    bool force = false;  // an upload the player asked for: even when the remote has the same card
};

struct Result {
    JobKind kind = JobKind::Check;
    bool ok = false;
    bool copied = false;                // files went one way or the other
    bool synced = false;                // both sides hold the same card now
    Action action = Action::Nothing;    // a check's answer
    Info remote;                        // what the remote said of its copy
    std::string message;                // one line, for the log and the page
    std::vector<std::string> warnings;  // more lines, for the log
    std::string fingerprint;            // the local card's, when synced
};

// Everything that touches files and the network. Its state (the digest of the last sync) is used
// by one thread at a time: the game's at load, then the worker's, then the game's at quit once the
// worker has stopped.
class Engine {
public:
    Engine(Config config, std::string card_dir, std::string card, std::string data_dir)
        : m_config(std::move(config)), m_card_dir(std::move(card_dir)), m_card(std::move(card)),
          m_data_dir(std::move(data_dir)) {
        std::string text;
        if (read_text(state_path(), text)) {
            const auto keys = parse_keys(text);
            const auto last = keys.find("last");
            m_have_last = last != keys.end() && parse_hex(last->second, m_last);
        }
    }

    const std::string& card_dir() const { return m_card_dir; }

    Result run(const Job& job) {
        Result result;
        result.kind = job.kind;
        switch (job.kind) {
            case JobKind::Check: check(result); break;
            case JobKind::Upload: upload(job.force, result); break;
            case JobKind::Download: download(result); break;
        }
        return result;
    }

    // Whether the local card has no files: a device that has never saved.
    bool local_empty() const {
        Snapshot local;
        std::string error;
        return local_read(m_card_dir, local, error) && local.empty();
    }

private:
    std::string state_path() const { return (fs::u8path(m_data_dir) / "state.txt").u8string(); }

    void remember(std::uint64_t digest, Result& result) {
        m_have_last = true;
        m_last = digest;
        result.synced = true;
        result.fingerprint = fingerprint(m_card_dir);
        if (!write_text(state_path(), format_keys({{"last", hex(digest)}, {"format", "1"}}))) {
            result.warnings.push_back("cannot write " + state_path());
        }
    }

    std::unique_ptr<Store> open(Result& result) {
        std::string error;
        auto store = open_store(m_config.remote, error);
        if (!store) {
            result.message = error;
        }
        return store;
    }

    bool read_local(Snapshot& local, Result& result) {
        std::string error;
        if (!local_read(m_card_dir, local, error)) {
            result.message = "cannot read the memory card: " + error;
            return false;
        }
        return true;
    }

    // Puts `local` on the remote; `result` says how it went.
    void put(Store& store, const Snapshot& local, Result& result) {
        const std::uint64_t d = digest(local);
        Info info;
        info.saved = now_iso();
        info.device = m_config.device;
        info.digest = hex(d);
        std::string error;
        if (!remote_write(store, m_card, local, info, now_stamp(), m_config.backups, error)) {
            result.message = "upload failed: " + error;
            return;
        }
        if (!error.empty()) {
            result.warnings.push_back(error);
        }
        result.ok = true;
        result.copied = true;
        result.remote = info;
        result.message = "uploaded to " + store.describe();
        remember(d, result);
    }

    void check(Result& result) {
        Snapshot local, remote;
        if (!read_local(local, result)) {
            return;
        }
        auto store = open(result);
        if (!store) {
            return;
        }
        std::string error;
        if (!remote_read(*store, m_card, remote, result.remote, error)) {
            result.message = "cannot read " + store->describe() + ": " + error;
            return;
        }
        const Card here{digest(local), local.empty()};
        const Card there{digest(remote), remote.empty()};
        result.action = decide(here, there, m_have_last, m_last);
        result.ok = true;
        result.message = std::string(action_name(result.action)) + " (here " + hex(here.digest) + ", "
                         + store->describe() + " " + hex(there.digest) + ")";
        if (result.action == Action::Nothing && !here.empty) {
            remember(here.digest, result);
        } else if (result.action == Action::Upload) {
            // Only this device changed (a quit that could not upload): send it now.
            put(*store, local, result);
        }
    }

    void upload(bool force, Result& result) {
        Snapshot local;
        if (!read_local(local, result)) {
            return;
        }
        if (local.empty()) {
            result.ok = true;
            result.message = "no saves on this device to upload";
            return;
        }
        auto store = open(result);
        if (!store) {
            return;
        }
        const std::uint64_t d = digest(local);
        if (!force) {
            Info info;
            std::string error;
            if (remote_read_info(*store, m_card, info, error) && info.digest == hex(d)) {
                result.ok = true;
                result.remote = info;
                result.message = "the remote has these saves already";
                remember(d, result);
                return;
            }
        }
        put(*store, local, result);
    }

    void download(Result& result) {
        auto store = open(result);
        if (!store) {
            return;
        }
        Snapshot remote;
        std::string error;
        if (!remote_read(*store, m_card, remote, result.remote, error)) {
            result.message = "cannot read " + store->describe() + ": " + error;
            return;
        }
        if (remote.empty()) {
            result.message = "no saves on " + store->describe();
            return;
        }
        if (!check_rac1(remote, error)) {
            result.message = "not downloaded: " + error;
            return;
        }
        const std::string backups = (fs::u8path(m_data_dir) / "backups").u8string();
        if (!local_backup(m_card_dir, backups, now_stamp(), m_config.backups, error)) {
            result.message = "not downloaded: this device's saves could not be backed up first: " + error;
            return;
        }
        if (!local_apply(m_card_dir, remote, error)) {
            result.message = "download failed part way (the saves before it are in " + backups + "): " + error;
            return;
        }
        result.ok = true;
        result.copied = true;
        result.message = "downloaded from " + store->describe();
        remember(digest(remote), result);
    }

    Config m_config;
    std::string m_card_dir;
    std::string m_card;
    std::string m_data_dir;
    bool m_have_last = false;
    std::uint64_t m_last = 0;
};

// The worker thread: jobs in, results out, one at a time.
class Worker {
public:
    void start(Engine* engine) {
        m_engine = engine;
        m_thread = std::thread([this] { loop(); });
    }

    void post(const Job& job) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            return;
        }
        // Two uploads waiting are one.
        for (const Job& waiting : m_jobs) {
            if (waiting.kind == job.kind && job.kind == JobKind::Upload) {
                return;
            }
        }
        m_jobs.push_back(job);
        m_wake.notify_one();
    }

    bool take(Result& out) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_results.empty()) {
            return false;
        }
        out = std::move(m_results.front());
        m_results.pop_front();
        return true;
    }

    bool busy() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_running || !m_jobs.empty();
    }

    // At quit: the jobs waiting are done, for at most `wait`. True when the thread ended; false
    // when it is still on a job (a NAS that does not answer), left to the end of the program.
    bool finish(std::chrono::milliseconds wait) {
        if (!m_thread.joinable()) {
            return true;
        }
        std::unique_lock<std::mutex> lock(m_mutex);
        m_stopping = true;
        m_wake.notify_one();
        const bool ended = m_done.wait_for(lock, wait, [this] { return m_exited; });
        lock.unlock();
        if (ended) {
            m_thread.join();
        } else {
            m_thread.detach();
        }
        return ended;
    }

private:
    void loop() {
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;) {
            m_wake.wait(lock, [this] { return m_stopping || !m_jobs.empty(); });
            if (m_jobs.empty()) {
                break;  // stopping, and nothing left to do
            }
            const Job job = m_jobs.front();
            m_jobs.pop_front();
            m_running = true;
            lock.unlock();
            Result result = m_engine->run(job);
            lock.lock();
            m_running = false;
            m_results.push_back(std::move(result));
        }
        m_exited = true;
        m_done.notify_all();
    }

    Engine* m_engine = nullptr;
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::condition_variable m_done;
    std::deque<Job> m_jobs;
    std::deque<Result> m_results;
    bool m_stopping = false;
    bool m_running = false;
    bool m_exited = false;
};

// ---- The mod, on the game's thread ----

enum : std::uint32_t { kAskStart = 1, kAskDownload = 2, kAskUpload = 3 };

enum Item : int { kStatus = 0, kRemoteLine = 1, kDownload = 2, kUpload = 3, kCheck = 4 };

struct State {
    openrac::Mod* mod = nullptr;
    Config config;
    Engine* engine = nullptr;  // leaked on purpose if the worker is still on it at quit
    Worker worker;
    int ticks_per_second = 50;
    std::uint32_t tick = 0;

    // The page under the title's main menu.
    openrac::UiPage page;
    bool page_up = false;
    bool have_page = false;
    std::string status = "Checking the NAS...";
    std::string remote_line;
    bool waiting_download = false;
    bool back_after_download = false;

    // The question at the title screen: wanted, and what it says.
    bool prompt_wanted = false;
    bool download_wanted = false;  // on_start "newer": download at the title without asking
    std::string question;
    std::uint32_t next_open = 0;

    // After a save: the card watched until the game's write is on the disk.
    int watch_left = 0;
    std::string watch_before;
    std::string watch_last;

    // The card as it was at the last sync, to know at quit whether anything is new.
    std::string synced_fingerprint;

    int notice_left = 0;
    std::string pending_notice;
};

State* g = nullptr;

void notice(const std::string& text) {
    if (!g->config.notices) {
        return;
    }
    if (g->mod->play_notice(text)) {
        g->notice_left = g->ticks_per_second * 4;
    }
}

bool in_level() {
    if (!g->mod->has_play()) {
        return false;
    }
    const int phase = g->mod->play_status().phase;
    return phase == OPENRAC_PLAY_LOADING || phase == OPENRAC_PLAY_PLAYING || phase == OPENRAC_PLAY_SCENE
           || phase == OPENRAC_PLAY_MENU;
}

bool at_title() {
    return g->mod->has_play() && g->mod->play_status().phase == OPENRAC_PLAY_FRONT_END;
}

std::string remote_line(const Info& info) {
    if (info.saved.empty()) {
        return "NAS copy: none yet";
    }
    std::string line = "NAS copy: " + short_time(info.saved);
    if (!info.device.empty()) {
        line += " from " + info.device;
    }
    return line;
}

void show_page() {
    if (!g->have_page) {
        return;
    }
    const bool idle = !g->waiting_download;
    openrac::UiContent content;
    content.title = "SAVE SYNC";
    content.items.push_back(openrac::UiItem::text(g->status));
    content.items.push_back(openrac::UiItem::text(g->remote_line.empty() ? "NAS copy: not checked" : g->remote_line));
    content.items.push_back(openrac::UiItem::button("Download from NAS", idle));
    content.items.push_back(openrac::UiItem::button("Upload to NAS", idle));
    content.items.push_back(openrac::UiItem::button("Check again", idle));
    try {
        g->page.set(content);
    } catch (const openrac::Error& e) {
        g->mod->warn(e.what());
    }
}

void log_result(const Result& r) {
    for (const auto& line : r.warnings) {
        g->mod->warn(line);
    }
    const std::string text = std::string(job_name(r.kind)) + ": " + r.message;
    if (r.ok) {
        g->mod->info(text);
    } else {
        g->mod->warn(text);
    }
}

void handle(const Result& r) {
    log_result(r);
    if (r.synced) {
        g->synced_fingerprint = r.fingerprint;
    }
    if (!r.remote.saved.empty() || r.ok) {
        g->remote_line = remote_line(r.remote);
    }

    switch (r.kind) {
        case JobKind::Check:
            if (!r.ok) {
                g->status = "NAS not reachable (see the log)";
                notice("Save Sync: NAS not reachable");
            } else if (r.action == Action::Ask || r.action == Action::Conflict) {
                g->question = r.action == Action::Ask
                                  ? "NAS saves are newer (" + short_time(r.remote.saved) + "). Download?"
                                  : "Saves changed here and on NAS. Use NAS copy?";
                g->status = r.action == Action::Ask ? "The NAS has newer saves" : "Saves differ from the NAS";
                if (g->config.on_start == "newer" && r.action == Action::Ask) {
                    g->download_wanted = true;
                } else {
                    g->prompt_wanted = true;
                }
                // Asked from the page itself (Check again): ask at once.
                if (g->page_up && g->prompt_wanted) {
                    g->prompt_wanted = false;
                    g->page.confirm(g->question, kAskStart);
                }
            } else if (r.copied) {
                g->status = "Uploaded " + short_time(r.remote.saved);
                notice("Save Sync: saves uploaded to the NAS");
            } else {
                g->status = r.action == Action::Nothing ? "In sync with the NAS" : r.message;
            }
            break;
        case JobKind::Upload:
            if (r.ok) {
                g->status = r.copied ? "Uploaded " + short_time(r.remote.saved) : "In sync with the NAS";
                if (r.copied) {
                    notice("Save Sync: saves uploaded to the NAS");
                }
            } else {
                g->status = "Upload failed (see the log)";
                notice("Save Sync: upload failed, see the log");
            }
            break;
        case JobKind::Download:
            g->waiting_download = false;
            if (r.ok) {
                g->status = "Downloaded from the NAS";
                notice("Save Sync: saves downloaded from the NAS");
                if (g->back_after_download && g->page_up) {
                    g->page.back();
                }
            } else {
                g->status = "Download failed (see the log)";
                notice("Save Sync: download failed, see the log");
            }
            g->back_after_download = false;
            break;
    }
    if (g->page_up) {
        show_page();
    }
}

void post(JobKind kind, bool force = false) {
    Job job;
    job.kind = kind;
    job.force = force;
    g->worker.post(job);
}

// The page's events (the port calls it on the game's thread).
void on_page(openrac::UiPage page, openrac::UiEvent event) {
    switch (event.kind()) {
        case OPENRAC_UI_SHOW:
            g->page_up = true;
            show_page();
            if (g->prompt_wanted) {
                g->prompt_wanted = false;
                page.confirm(g->question, kAskStart);
            }
            break;
        case OPENRAC_UI_HIDE:
            g->page_up = false;
            break;
        case OPENRAC_UI_CHOOSE:
            if (event.item() == kDownload) {
                page.confirm("Replace saves here with the NAS copy?", kAskDownload);
            } else if (event.item() == kUpload) {
                page.confirm("Replace the NAS copy with saves here?", kAskUpload);
            } else if (event.item() == kCheck) {
                g->status = "Checking the NAS...";
                show_page();
                post(JobKind::Check);
            }
            break;
        case OPENRAC_UI_ANSWER:
            if (event.value() == 1 && (event.tag() == kAskStart || event.tag() == kAskDownload)) {
                g->waiting_download = true;
                g->back_after_download = event.tag() == kAskStart;
                g->status = "Downloading from the NAS...";
                post(JobKind::Download);
            } else if (event.value() == 1 && event.tag() == kAskUpload) {
                g->status = "Uploading to the NAS...";
                post(JobKind::Upload, true);
            } else if (event.tag() == kAskStart) {
                // Kept this device's saves: the next save sends them.
                g->status = "Kept the saves on this device";
                g->mod->info("start: the player kept this device's saves");
                page.back();
            }
            show_page();
            break;
        default:
            break;
    }
}

// Before the game saves: watch the card until its write is on the disk, then upload.
void before_save() {
    if (!g->config.upload_on_save) {
        return;
    }
    if (g->watch_left == 0) {
        g->watch_before = fingerprint(g->engine->card_dir());
        g->watch_last = g->watch_before;
    }
    // The game writes over a few ticks; 30 seconds covers the slowest write and its retries.
    g->watch_left = g->ticks_per_second * 30;
}

void watch_tick() {
    if (g->watch_left == 0) {
        return;
    }
    --g->watch_left;
    // A look every fifth of a second: the card's few files, their sizes and times.
    if (g->tick % 10 != 0) {
        return;
    }
    const std::string now = fingerprint(g->engine->card_dir());
    // Changed since the save began, and the same as a look ago: the write is done.
    if (now != g->watch_before && now == g->watch_last) {
        g->watch_left = 0;
        if (g->config.trace) {
            g->mod->info("the game saved: uploading");
        }
        post(JobKind::Upload);
        return;
    }
    g->watch_last = now;
}

void on_frame() {
    ++g->tick;

    Result r;
    while (g->worker.take(r)) {
        handle(r);
    }

    if (!g->pending_notice.empty()) {
        notice(g->pending_notice);
        g->pending_notice.clear();
    }
    if (g->notice_left > 0 && --g->notice_left == 0) {
        g->mod->play_notice("");
    }

    watch_tick();

    // What the start found waits for the title screen: a download, or the question.
    if (g->download_wanted || g->prompt_wanted) {
        if (in_level()) {
            // The player is already in a game: the card is the game's now. Say so, and leave it.
            g->download_wanted = false;
            g->prompt_wanted = false;
            notice("Save Sync: the NAS has newer saves (Save Sync, title screen)");
        } else if (g->download_wanted && at_title()) {
            g->download_wanted = false;
            g->waiting_download = true;
            g->status = "Downloading from the NAS...";
            post(JobKind::Download);
        } else if (g->prompt_wanted && !g->have_page) {
            g->prompt_wanted = false;
            notice("Save Sync: the NAS has newer saves (see the log)");
        } else if (g->prompt_wanted && !g->page_up && g->tick >= g->next_open) {
            // Only taken while the title's main menu is on the screen; tried again until it is.
            g->next_open = g->tick + g->ticks_per_second / 2;
            g->page.open();
        }
    }
}

std::string card_serial(std::string_view version) {
    return version == "ntsc" ? "SCUS_971.99" : "SCES_509.16";
}

void load(openrac::Mod& mod) {
    if (mod.game() != "rac1") {
        throw openrac::Error("Save Sync is for Ratchet & Clank");
    }
    if (!mod.has_api_11()) {
        throw openrac::Error("Save Sync needs OpenRAC's mod interface 1.11 or newer");
    }
    const std::string data_dir = mod.data_dir();
    if (data_dir.empty()) {
        throw openrac::Error("no folder for the mod's files (data_dir)");
    }

    auto* state = new State();
    g = state;
    g->mod = &mod;
    g->ticks_per_second = mod.version() == "ntsc" ? 60 : 50;

    Config& c = g->config;
    c.remote.location = mod.setting<std::string>("remote");
    c.remote.user = mod.setting<std::string>("smb_user");
    c.remote.password = mod.setting<std::string>("smb_password");
    c.remote.domain = mod.setting<std::string>("smb_domain");
    c.remote.timeout_seconds = mod.setting<int>("timeout");
    c.device = mod.setting<std::string>("device_name");
    if (c.device.empty()) {
        c.device = std::string(mod.platform());
    }
    c.on_start = mod.setting<std::string>("on_start");
    c.upload_on_save = mod.setting<bool>("upload_on_save");
    c.upload_on_quit = mod.setting<bool>("upload_on_quit");
    c.notices = mod.setting<bool>("notices");
    c.trace = mod.setting<bool>("trace");
    c.backups = mod.setting<int>("backups");

    // The card: the folder the launcher keeps it in, beside this mod's own folder
    // (<data home>/mod-data/save-sync and <data home>/memcard/<serial>), unless the setting names it.
    const std::string serial = card_serial(mod.version());
    std::string card_dir = mod.setting<std::string>("card_folder");
    if (card_dir.empty()) {
        const fs::path home = fs::u8path(data_dir).parent_path().parent_path();
        card_dir = (home / "memcard" / fs::u8path(serial)).u8string();
    }
    mod.info("card " + card_dir + "; remote "
             + (c.remote.location.empty() ? std::string("(none)")
                                          : is_smb_url(c.remote.location) ? "smb" : "folder"));

    g->engine = new Engine(c, card_dir, serial, data_dir);

    if (c.remote.location.empty()) {
        g->status = "Set a remote in the launcher";
        g->pending_notice = "Save Sync: no NAS set (Mods tab, Save Sync's settings)";
    }

    // The page under the title's main menu: the start's question, and syncing by hand.
    if (mod.has_ui()) {
        g->page = mod.ui_page([](openrac::UiPage page, openrac::UiEvent event) { on_page(page, event); });
        g->have_page = true;
        try {
            mod.ui_main_item(OPENRAC_UI_LOAD_GAME, "Save Sync", g->page);
        } catch (const openrac::Error& e) {
            // The main menu has room for two mods' items; another mod may have taken them.
            g->have_page = false;
            mod.warn(std::string("no room in the title's main menu (") + e.what()
                     + "): newer saves on the NAS are only announced, not offered");
        }
    } else {
        mod.warn("this OpenRAC has no menu pages for mods: no question at the title screen");
    }

    // The game's saves: the pause menu's Save, and autosaves (a gold bolt, a story moment, a ship).
    try {
        mod.hook<openrac::rac1::Save_Prepare>([](auto original, int32_t buffer, int32_t slot) {
            before_save();
            original(buffer, slot);
        });
        mod.hook<openrac::rac1::Save_RequestAutosave>([](auto original, int32_t slot, int32_t flags) {
            before_save();
            return original(slot, flags);
        });
    } catch (const openrac::Error& e) {
        mod.warn(std::string("no save hooks here (") + e.what() + "): uploads happen only at quit");
    }

    mod.on_frame([] { on_frame(); });

    // The start's check. A device with no saves has nothing to lose: the remote's card is fetched
    // now, before the game first looks at its card. Otherwise the worker checks while the game
    // boots, and the title screen asks.
    if (!c.remote.location.empty() && c.on_start != "off") {
        if (g->engine->local_empty()) {
            Job job;
            job.kind = JobKind::Check;
            Result r = g->engine->run(job);
            if (r.ok && r.action == Action::Download) {
                log_result(r);
                job.kind = JobKind::Download;
                r = g->engine->run(job);
                g->pending_notice = r.ok ? "Save Sync: saves downloaded from the NAS" : "";
            }
            handle(r);
        } else {
            post(JobKind::Check);
        }
    } else if (!c.remote.location.empty()) {
        g->status = "Not checked at start (setting)";
    }

    g->worker.start(g->engine);
}

// At quit (the port's atexit, after the game's main has returned): a last upload when the card
// changed since the last sync, then the worker ends. Bounded, so a NAS that does not answer cannot
// keep the game from closing.
void unload() {
    if (g == nullptr) {
        return;
    }
    Result r;
    while (g->worker.take(r)) {
        log_result(r);
        if (r.synced) {
            g->synced_fingerprint = r.fingerprint;
        }
    }
    const bool configured = !g->config.remote.location.empty();
    if (configured && g->config.upload_on_quit
        && fingerprint(g->engine->card_dir()) != g->synced_fingerprint) {
        g->mod->info("quit: uploading");
        post(JobKind::Upload);
    } else if (g->config.trace) {
        g->mod->info("quit: nothing new since the last sync");
    }
    if (!g->worker.finish(std::chrono::seconds(20))) {
        g->mod->warn("quit: the NAS did not answer within 20 seconds; the last upload may be missing");
        return;  // the worker still holds the engine: neither is freed
    }
    while (g->worker.take(r)) {
        log_result(r);
    }
    delete g->engine;
    delete g;
    g = nullptr;
}

}  // namespace

OPENRAC_MOD_CPP("save-sync", "0.1.0", load)

extern "C" OPENRAC_MOD_EXPORT void openrac_mod_unload(void) {
    unload();
}
