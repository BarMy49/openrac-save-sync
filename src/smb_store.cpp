// A store on an SMB share, through libsmb2's synchronous calls (sync_core.hpp). One connection a
// store: the worker opens one for each job and drops it after, so a NAS that went to sleep in
// between costs nothing but a new connection.
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>

#include "sync_core.hpp"

extern "C" {
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
}

namespace save_sync {

namespace {

std::string join(const std::string& dir, const std::string& name) {
    if (dir.empty()) {
        return name;
    }
    if (name.empty()) {
        return dir;
    }
    return dir + "/" + name;
}

class SmbStore final : public Store {
public:
    SmbStore(smb2_context* context, std::string server, std::string share, std::string base)
        : m_context(context), m_server(std::move(server)), m_share(std::move(share)), m_base(std::move(base)) {}

    ~SmbStore() override {
        smb2_disconnect_share(m_context);
        smb2_destroy_context(m_context);
    }

    std::string describe() const override {
        return "smb://" + m_server + "/" + m_share + (m_base.empty() ? "" : "/" + m_base);
    }

    int is_dir(const std::string& path, std::string& error) override {
        smb2_stat_64 st{};
        const int result = smb2_stat(m_context, at(path).c_str(), &st);
        if (result == -ENOENT) {
            return 0;
        }
        if (result < 0) {
            // Anything but "not found" (libsmb2 maps both NAME_ and PATH_NOT_FOUND to ENOENT) is an
            // error: taking it for "nothing there" could make an upload look like the first.
            error = fail("cannot look at", path);
            return -1;
        }
        return st.smb2_type == SMB2_TYPE_DIRECTORY ? 1 : 0;
    }

    bool list(const std::string& dir, std::vector<Entry>& out, std::string& error) override {
        out.clear();
        smb2dir* handle = smb2_opendir(m_context, at(dir).c_str());
        if (handle == nullptr) {
            error = fail("cannot list", dir);
            return false;
        }
        while (const smb2dirent* entry = smb2_readdir(m_context, handle)) {
            const std::string name = entry->name != nullptr ? entry->name : "";
            if (name.empty() || name == "." || name == "..") {
                continue;
            }
            out.push_back({name, entry->st.smb2_type == SMB2_TYPE_DIRECTORY});
        }
        smb2_closedir(m_context, handle);
        return true;
    }

    bool read_file(const std::string& path, Bytes& out, std::string& error) override {
        out.clear();
        smb2fh* file = smb2_open(m_context, at(path).c_str(), O_RDONLY);
        if (file == nullptr) {
            error = fail("cannot open", path);
            return false;
        }
        std::uint8_t block[kBlock];
        for (;;) {
            const int got = smb2_read(m_context, file, block, kBlock);
            if (got < 0) {
                error = fail("cannot read", path);
                smb2_close(m_context, file);
                return false;
            }
            if (got == 0) {
                break;
            }
            out.insert(out.end(), block, block + got);
        }
        smb2_close(m_context, file);
        return true;
    }

    bool write_file(const std::string& path, const Bytes& data, std::string& error) override {
        smb2fh* file = smb2_open(m_context, at(path).c_str(), O_WRONLY | O_CREAT | O_TRUNC);
        if (file == nullptr) {
            error = fail("cannot create", path);
            return false;
        }
        std::size_t done = 0;
        while (done < data.size()) {
            const std::size_t left = data.size() - done;
            const auto count = static_cast<std::uint32_t>(left < kBlock ? left : kBlock);
            const int wrote = smb2_write(m_context, file, data.data() + done, count);
            if (wrote <= 0) {
                error = fail("cannot write", path);
                smb2_close(m_context, file);
                return false;
            }
            done += static_cast<std::size_t>(wrote);
        }
        if (smb2_close(m_context, file) < 0) {
            error = fail("cannot finish", path);
            return false;
        }
        return true;
    }

    bool make_dir(const std::string& path, std::string& error) override {
        if (smb2_mkdir(m_context, at(path).c_str()) == 0) {
            return true;
        }
        const std::string why = fail("cannot make", path);
        std::string ignored;
        if (is_dir(path, ignored) == 1) {
            return true;
        }
        error = why;
        return false;
    }

    bool remove_file(const std::string& path, std::string& error) override {
        const int result = smb2_unlink(m_context, at(path).c_str());
        if (result == 0 || result == -ENOENT) {
            return true;
        }
        error = fail("cannot remove", path);
        return false;
    }

    bool remove_dir(const std::string& path, std::string& error) override {
        const int result = smb2_rmdir(m_context, at(path).c_str());
        if (result == 0 || result == -ENOENT) {
            return true;
        }
        error = fail("cannot remove", path);
        return false;
    }

    bool rename(const std::string& from, const std::string& to, std::string& error) override {
        if (smb2_rename(m_context, at(from).c_str(), at(to).c_str()) == 0) {
            return true;
        }
        error = fail("cannot rename", from);
        return false;
    }

private:
    // Below every server's largest read and write (64 KB at the least in SMB2).
    static constexpr std::uint32_t kBlock = 60 * 1024;

    std::string at(const std::string& path) const { return join(m_base, path); }

    std::string fail(const char* what, const std::string& path) const {
        const char* why = smb2_get_error(m_context);
        return std::string(what) + " " + describe() + "/" + path + ": " + (why != nullptr ? why : "?");
    }

    smb2_context* m_context;
    std::string m_server;
    std::string m_share;
    std::string m_base;
};

std::string copy(const char* text) {
    return text != nullptr ? text : "";
}

}  // namespace

std::unique_ptr<Store> smb_store(const std::string& url, const std::string& user, const std::string& password,
                                 const std::string& domain, int timeout_seconds, std::string& error) {
    smb2_context* context = smb2_init_context();
    if (context == nullptr) {
        error = "cannot start an SMB connection (out of memory)";
        return nullptr;
    }
    smb2_url* parsed = smb2_parse_url(context, url.c_str());
    if (parsed == nullptr) {
        error = "not an SMB address: " + url + " (" + copy(smb2_get_error(context)) + "); write it as "
                "smb://server/share/folder";
        smb2_destroy_context(context);
        return nullptr;
    }
    const std::string server = copy(parsed->server);
    const std::string share = copy(parsed->share);
    std::string base = copy(parsed->path);
    const std::string url_user = copy(parsed->user);
    const std::string url_domain = copy(parsed->domain);
    smb2_destroy_url(parsed);

    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    while (!base.empty() && (base.front() == '/' || base.front() == '\\')) {
        base.erase(0, 1);
    }
    if (server.empty() || share.empty()) {
        error = "the SMB address " + url + " needs a server and a share: smb://server/share/folder";
        smb2_destroy_context(context);
        return nullptr;
    }

    const std::string who = !user.empty() ? user : url_user;
    const std::string where = !domain.empty() ? domain : url_domain;
    if (!where.empty()) {
        smb2_set_domain(context, where.c_str());
    }
    if (!who.empty()) {
        smb2_set_user(context, who.c_str());
    }
    if (!password.empty()) {
        smb2_set_password(context, password.c_str());
    }
    smb2_set_security_mode(context, SMB2_NEGOTIATE_SIGNING_ENABLED);
    smb2_set_timeout(context, timeout_seconds > 0 ? timeout_seconds : 10);

    if (smb2_connect_share(context, server.c_str(), share.c_str(), who.empty() ? nullptr : who.c_str()) != 0) {
        error = "cannot connect to smb://" + server + "/" + share + ": " + copy(smb2_get_error(context));
        smb2_destroy_context(context);
        return nullptr;
    }

    auto store = std::make_unique<SmbStore>(context, server, share, base);
    // The folder in the share must be there: as with a folder remote, the mod never makes the
    // place it was told to use, only what goes in it.
    if (!base.empty() && store->is_dir("", error) != 1) {
        if (error.empty()) {
            error = "the folder " + base + " is not in smb://" + server + "/" + share;
        }
        return nullptr;
    }
    return store;
}

}  // namespace save_sync
