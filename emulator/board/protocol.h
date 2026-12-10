#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>

namespace emu {

struct Command {
    std::string cmd;
    bool hasAt = false;
    uint64_t atMs = 0;
    std::map<std::string, std::string> fields;

    bool has(const std::string& k) const { return fields.count(k) != 0; }
    std::string str(const std::string& k, const std::string& def = "") const;
    bool flag(const std::string& k, bool def = false) const;
    int64_t i64(const std::string& k, int64_t def = 0) const;
    double num(const std::string& k, double def = 0.0) const;
};

bool parseCommandLine(const std::string& line, Command& out);
std::string jsonEscape(const std::string& s);

class ProtocolIO {
public:
    void startReader(std::function<void(Command)> onCommand, std::function<void()> onEof);
    void emitReady(uint64_t monoMs, int64_t utcMs, const std::string& resetReason);
    void appendSerial(uint64_t monoMs, int64_t utcMs, const std::string& bytes);
    void flushSerial(uint64_t monoMs, int64_t utcMs);
    void emitState(uint64_t monoMs, int64_t utcMs, const std::string& fieldsJson);
    void emitExit(const std::string& reason, uint64_t monoMs, int64_t utcMs);

private:
    void writeLineLocked(const std::string& line);
    void flushSerialLocked(uint64_t monoMs, int64_t utcMs);

    std::mutex outMu_;
    std::string serialBuf_;
    uint64_t serialBufMonoMs_ = 0;
    int64_t serialBufUtcMs_ = 0;
};

} // namespace emu
