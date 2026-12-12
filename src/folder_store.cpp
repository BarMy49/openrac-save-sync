// A store on a folder of this computer (sync_core.hpp): a mounted share, a synced folder, a USB disk.
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "sync_core.hpp"

namespace save_sync {

namespace fs = std::filesystem;

namespace {

class FolderStore final : public Store {
public:
    explicit FolderStore(fs::path root) : m_root(std::move(root)) {}

    std::string describe() const override { return "folder " + m_root.u8string(); }

    int is_dir(const std::string& path, std::string& error) override {
        std::error_code e;
        const auto status = fs::status(at(path), e);
        if (e && e != std::errc::no_such_file_or_directory) {
            error = "cannot look at " + at(path).u8string() + ": " + e.message();
            return -1;
        }
        return fs::is_directory(status) ? 1 : 0;
    }

    bool list(const std::string& dir, std::vector<Entry>& out, std::string& error) override {
        out.clear();
        std::error_code e;
        for (fs::directory_iterator it(at(dir), e), end; !e && it != end; it.increment(e)) {
            std::error_code type_error;
            out.push_back({it->path().filename().u8string(), it->is_directory(type_error)});
        }
        if (e) {
            error = "cannot list " + at(dir).u8string() + ": " + e.message();
            return false;
        }
        return true;
    }

    bool read_file(const std::string& path, Bytes& out, std::string& error) override {
        std::ifstream in(at(path), std::ios::binary);
        if (!in) {
            error = "cannot read " + at(path).u8string();
            return false;
        }
        std::ostringstream all;
        all << in.rdbuf();
        const std::string bytes = all.str();
        out.assign(bytes.begin(), bytes.end());
        return true;
    }

    bool write_file(const std::string& path, const Bytes& data, std::string& error) override {
        std::ofstream out(at(path), std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        out.flush();
        if (!out) {
            error = "cannot write " + at(path).u8string();
            return false;
        }
        return true;
    }

    bool make_dir(const std::string& path, std::string& error) override {
        std::error_code e;
        fs::create_directory(at(path), e);
        if (e && !fs::is_directory(at(path))) {
            error = "cannot make " + at(path).u8string() + ": " + e.message();
            return false;
        }
        return true;
    }

    bool remove_file(const std::string& path, std::string& error) override {
        std::error_code e;
        if (!fs::remove(at(path), e) && e) {
            error = "cannot remove " + at(path).u8string() + ": " + e.message();
            return false;
        }
        return true;
    }

    bool remove_dir(const std::string& path, std::string& error) override {
        return remove_file(path, error);
    }

    bool rename(const std::string& from, const std::string& to, std::string& error) override {
        std::error_code e;
        if (fs::exists(at(to), e)) {
            error = "cannot rename onto " + at(to).u8string() + ": it exists";
            return false;
        }
        fs::rename(at(from), at(to), e);
        if (e) {
            error = "cannot rename " + at(from).u8string() + ": " + e.message();
            return false;
        }
        return true;
    }

private:
    fs::path at(const std::string& path) const { return path.empty() ? m_root : m_root / fs::u8path(path); }

    fs::path m_root;
};

}  // namespace

std::unique_ptr<Store> folder_store(const std::string& root, std::string& error) {
    std::error_code e;
    const fs::path path = fs::u8path(root);
    if (!fs::is_directory(path, e)) {
        error = "the folder " + root + " is not there (is the share mounted?)";
        return nullptr;
    }
    return std::make_unique<FolderStore>(path);
}

}  // namespace save_sync
