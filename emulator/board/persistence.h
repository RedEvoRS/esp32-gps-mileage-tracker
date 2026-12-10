#pragma once
#include "arduino_stub.h"
#include "nvs.h"
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace emu {

class FolderDiskBackend : public FakeDiskHooks {
public:
    explicit FolderDiskBackend(std::filesystem::path root, std::filesystem::path formatMarker = {});

    void loadInto(fs::FS& fs);
    bool isFormatted() const;

    void onMkdir(const std::string& path) override;
    void onTruncate(const std::string& path, size_t size) override;
    void onWriteAt(const std::string& path, size_t offset, const char* data, size_t size) override;
    void onSync(const std::string& path) override;
    void onRemove(const std::string& path) override;
    void onRename(const std::string& from, const std::string& to) override;
    void onFormat() override;

private:
    bool resolve(const std::string& virtualPath, std::filesystem::path& out) const;
    std::filesystem::path root_;
    std::filesystem::path formatMarker_;
};

class FileNvsBackend : public NvsBackend {
public:
    explicit FileNvsBackend(std::filesystem::path file);

    bool begin(const char* ns, bool readOnly) override;
    bool isKey(const char* ns, const char* key) override;
    bool getUInt(const char* ns, const char* key, uint32_t& out) override;
    bool putUInt(const char* ns, const char* key, uint32_t value) override;
    bool getU64(const char* ns, const char* key, uint64_t& out) override;
    bool putU64(const char* ns, const char* key, uint64_t value) override;
    int nvsOpen(const char* ns, int mode, unsigned& handle) override;
    int nvsGetU64(unsigned handle, const char* key, uint64_t& out) override;
    void nvsClose(unsigned handle) override;

private:
    struct Entry {
        bool is64 = false;
        uint64_t value = 0;
    };
    void load();
    bool save() const;

    std::filesystem::path file_;
    std::map<std::string, std::map<std::string, Entry>> data_;
    std::map<unsigned, std::string> openHandles_;
    unsigned nextHandle_ = 1;
};

bool saveRtcNoinit(const std::filesystem::path& file, const uint32_t words[5]);
bool loadRtcNoinit(const std::filesystem::path& file, uint32_t words[5]);
void clearRtcNoinit(const std::filesystem::path& file);

} // namespace emu
