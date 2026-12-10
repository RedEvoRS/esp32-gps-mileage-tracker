#include "persistence.h"
#include <cstdio>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <io.h>
#define EMU_FSYNC(fd) _commit(fd)
#define EMU_FILENO(f) _fileno(f)
#else
#include <unistd.h>
#define EMU_FSYNC(fd) fsync(fd)
#define EMU_FILENO(f) fileno(f)
#endif

namespace emu {

namespace fs_std = std::filesystem;

namespace {

bool syncFile(FILE* f) {
    if (!f || std::fflush(f) != 0) return false;
    int fd = EMU_FILENO(f);
    return fd >= 0 && EMU_FSYNC(fd) == 0;
}

bool atomicWriteBytes(const fs_std::path& target, const std::string& content) {
    std::error_code ec;
    fs_std::create_directories(target.parent_path(), ec);
    fs_std::path tmp = target; tmp += ".tmp";
    FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (!f) return false;
    bool ok = content.empty() || std::fwrite(content.data(), 1, content.size(), f) == content.size();
    ok = syncFile(f) && ok;
    if (std::fclose(f) != 0) ok = false;
    if (!ok) { fs_std::remove(tmp, ec); return false; }
#ifdef _WIN32
    fs_std::remove(target, ec);
#endif
    fs_std::rename(tmp, target, ec);
    return !ec;
}

} // namespace

FolderDiskBackend::FolderDiskBackend(fs_std::path root, fs_std::path formatMarker)
    : root_(std::move(root)), formatMarker_(std::move(formatMarker)) {
    std::error_code ec;
    fs_std::create_directories(root_, ec);
}

bool FolderDiskBackend::isFormatted() const {
    if (formatMarker_.empty()) return true;
    std::error_code ec;
    return fs_std::exists(formatMarker_, ec);
}

bool FolderDiskBackend::resolve(const std::string& vpath, fs_std::path& out) const {
    if (vpath.empty() || vpath[0] != '/') return false;
    fs_std::path rel;
    for (size_t pos = 1; pos < vpath.size(); ) {
        size_t sl = vpath.find('/', pos);
        std::string part = sl == std::string::npos ? vpath.substr(pos) : vpath.substr(pos, sl - pos);
        if (part.empty() || part == "." || part == "..") return false;
        rel /= part;
        if (sl == std::string::npos) break;
        pos = sl + 1;
    }
    out = root_ / rel;
    return true;
}

void FolderDiskBackend::loadInto(fs::FS& fs) {
    fs.g_disk.files.clear(); fs.dirs.clear();
    std::error_code ec;
    if (!fs_std::exists(root_, ec)) return;
    for (auto it = fs_std::recursive_directory_iterator(root_, ec);
         !ec && it != fs_std::recursive_directory_iterator(); it.increment(ec)) {
        fs_std::path rel = fs_std::relative(it->path(), root_, ec);
        if (ec) continue;
        std::string vpath = "/" + rel.generic_string();
        if (it->is_directory(ec)) fs.dirs.insert(vpath);
        else if (it->is_regular_file(ec)) {
            std::ifstream in(it->path(), std::ios::binary);
            if (in) fs.g_disk.files[vpath].assign(std::istreambuf_iterator<char>(in), {});
        }
    }
}

void FolderDiskBackend::onMkdir(const std::string& path) {
    fs_std::path p; std::error_code ec;
    if (resolve(path, p)) fs_std::create_directories(p, ec);
}

void FolderDiskBackend::onTruncate(const std::string& path, size_t size) {
    fs_std::path p; std::error_code ec;
    if (!resolve(path, p)) return;
    fs_std::create_directories(p.parent_path(), ec);
    if (size == 0) {
        if (FILE* f = std::fopen(p.string().c_str(), "wb")) { syncFile(f); std::fclose(f); }
        return;
    }
    if (!fs_std::exists(p, ec)) if (FILE* f = std::fopen(p.string().c_str(), "wb")) std::fclose(f);
    fs_std::resize_file(p, size, ec);
}

void FolderDiskBackend::onWriteAt(const std::string& path, size_t offset, const char* data, size_t size) {
    fs_std::path p; std::error_code ec;
    if (!resolve(path, p)) return;
    fs_std::create_directories(p.parent_path(), ec);
    FILE* f = std::fopen(p.string().c_str(), "r+b");
    if (!f) f = std::fopen(p.string().c_str(), "w+b");
    if (!f) return;
    if (std::fseek(f, static_cast<long>(offset), SEEK_SET) == 0 && size > 0) std::fwrite(data, 1, size, f);
    std::fflush(f); std::fclose(f);
}

void FolderDiskBackend::onSync(const std::string& path) {
    fs_std::path p;
    if (!resolve(path, p)) return;
    if (FILE* f = std::fopen(p.string().c_str(), "r+b")) { syncFile(f); std::fclose(f); }
}

void FolderDiskBackend::onRemove(const std::string& path) {
    fs_std::path p; std::error_code ec;
    if (resolve(path, p)) fs_std::remove(p, ec);
}

void FolderDiskBackend::onRename(const std::string& from, const std::string& to) {
    fs_std::path a, b; std::error_code ec;
    if (!resolve(from, a) || !resolve(to, b)) return;
    fs_std::create_directories(b.parent_path(), ec);
#ifdef _WIN32
    fs_std::remove(b, ec);
#endif
    fs_std::rename(a, b, ec);
}

void FolderDiskBackend::onFormat() {
    std::error_code ec;
    if (fs_std::exists(root_, ec)) {
        for (auto& e : fs_std::directory_iterator(root_, ec)) fs_std::remove_all(e.path(), ec);
    }
    fs_std::create_directories(root_, ec);
    if (!formatMarker_.empty()) atomicWriteBytes(formatMarker_, "formatted\n");
}

FileNvsBackend::FileNvsBackend(fs_std::path file) : file_(std::move(file)) { load(); }

void FileNvsBackend::load() {
    data_.clear();
    std::ifstream in(file_);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream iss(line);
        std::string ns, key, kind; unsigned long long val = 0;
        if (std::getline(iss, ns, '\t') && std::getline(iss, key, '\t') &&
            std::getline(iss, kind, '\t') && (iss >> val)) {
            data_[ns][key] = Entry{kind == "u64", static_cast<uint64_t>(val)};
        }
    }
}

bool FileNvsBackend::save() const {
    std::ostringstream oss;
    for (const auto& ns : data_) {
        for (const auto& kv : ns.second) {
            oss << ns.first << '\t' << kv.first << '\t' << (kv.second.is64 ? "u64" : "u32")
                << '\t' << static_cast<unsigned long long>(kv.second.value) << '\n';
        }
    }
    return atomicWriteBytes(file_, oss.str());
}

bool FileNvsBackend::begin(const char* ns, bool readOnly) {
    return !readOnly || data_.find(ns ? ns : "") != data_.end();
}

bool FileNvsBackend::isKey(const char* ns, const char* key) {
    auto it = data_.find(ns ? ns : "");
    return it != data_.end() && it->second.find(key ? key : "") != it->second.end();
}

bool FileNvsBackend::getUInt(const char* ns, const char* key, uint32_t& out) {
    auto it = data_.find(ns ? ns : "");
    if (it == data_.end()) return false;
    auto kv = it->second.find(key ? key : "");
    if (kv == it->second.end() || kv->second.is64) return false;
    out = static_cast<uint32_t>(kv->second.value);
    return true;
}

bool FileNvsBackend::putUInt(const char* ns, const char* key, uint32_t value) {
    data_[ns ? ns : ""][key ? key : ""] = Entry{false, value};
    return save();
}

bool FileNvsBackend::getU64(const char* ns, const char* key, uint64_t& out) {
    auto it = data_.find(ns ? ns : "");
    if (it == data_.end()) return false;
    auto kv = it->second.find(key ? key : "");
    if (kv == it->second.end() || !kv->second.is64) return false;
    out = kv->second.value;
    return true;
}

bool FileNvsBackend::putU64(const char* ns, const char* key, uint64_t value) {
    data_[ns ? ns : ""][key ? key : ""] = Entry{true, value};
    return save();
}

int FileNvsBackend::nvsOpen(const char* ns, int mode, unsigned& handle) {
    std::string name = ns ? ns : "";
    if (mode == NVS_READONLY && data_.find(name) == data_.end()) return ESP_ERR_NVS_NOT_FOUND;
    openHandles_[handle = nextHandle_++] = name;
    return ESP_OK;
}

int FileNvsBackend::nvsGetU64(unsigned handle, const char* key, uint64_t& out) {
    auto hit = openHandles_.find(handle);
    if (hit == openHandles_.end()) return ESP_FAIL;
    return getU64(hit->second.c_str(), key, out) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

void FileNvsBackend::nvsClose(unsigned handle) { openHandles_.erase(handle); }

bool saveRtcNoinit(const fs_std::path& file, const uint32_t words[5]) {
    return atomicWriteBytes(file, std::string(reinterpret_cast<const char*>(words), 5 * sizeof(uint32_t)));
}

bool loadRtcNoinit(const fs_std::path& file, uint32_t words[5]) {
    std::ifstream in(file, std::ios::binary);
    char buf[5 * sizeof(uint32_t)];
    if (!in || !in.read(buf, sizeof buf) || in.gcount() != sizeof buf) return false;
    std::memcpy(words, buf, sizeof buf);
    return true;
}

void clearRtcNoinit(const fs_std::path& file) { std::error_code ec; fs_std::remove(file, ec); }

} // namespace emu
