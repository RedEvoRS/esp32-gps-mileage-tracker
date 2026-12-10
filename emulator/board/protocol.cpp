#include "protocol.h"
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace emu {

std::string Command::str(const std::string& k, const std::string& def) const {
    auto it = fields.find(k);
    return it == fields.end() ? def : it->second;
}

bool Command::flag(const std::string& k, bool def) const {
    auto it = fields.find(k);
    if (it == fields.end()) return def;
    if (it->second == "true" || it->second == "1") return true;
    if (it->second == "false" || it->second == "0") return false;
    return def;
}

int64_t Command::i64(const std::string& k, int64_t def) const {
    auto it = fields.find(k);
    if (it == fields.end() || it->second.empty()) return def;
    char* end = nullptr;
    long long v = std::strtoll(it->second.c_str(), &end, 10);
    return (end && *end == '\0') ? static_cast<int64_t>(v) : def;
}

double Command::num(const std::string& k, double def) const {
    auto it = fields.find(k);
    if (it == fields.end() || it->second.empty()) return def;
    char* end = nullptr;
    double v = std::strtod(it->second.c_str(), &end);
    return (end && *end == '\0') ? v : def;
}

namespace {
void skipWs(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
}

bool parseStr(const std::string& s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') { out.push_back(c); continue; }
        if (i >= s.size()) return false;
        char e = s[i++];
        if (e == 'n') out.push_back('\n');
        else if (e == 'r') out.push_back('\r');
        else if (e == 't') out.push_back('\t');
        else out.push_back(e);
    }
    return false;
}
} // namespace

bool parseCommandLine(const std::string& line, Command& out) {
    out = Command{};
    size_t i = 0;
    skipWs(line, i);
    if (i >= line.size() || line[i++] != '{') return false;
    while (i < line.size()) {
        skipWs(line, i);
        if (i < line.size() && line[i] == '}') break;
        std::string key, val;
        if (!parseStr(line, i, key)) return false;
        skipWs(line, i);
        if (i >= line.size() || line[i++] != ':') return false;
        skipWs(line, i);
        if (i >= line.size()) return false;
        bool isNull = false;
        if (line[i] == '"') {
            if (!parseStr(line, i, val)) return false;
        } else {
            size_t st = i;
            while (i < line.size() && line[i] != ',' && line[i] != '}' &&
                   line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') ++i;
            val = line.substr(st, i - st);
            if (val.empty()) return false;
            isNull = (val == "null");
        }
        if (!isNull) {
            if (key == "cmd") out.cmd = val;
            else if (key == "at") {
                char* end = nullptr;
                unsigned long long v = std::strtoull(val.c_str(), &end, 10);
                if (end && *end == '\0') { out.hasAt = true; out.atMs = static_cast<uint64_t>(v); }
            } else {
                out.fields[key] = val;
            }
        }
        skipWs(line, i);
        if (i < line.size() && line[i] == ',') { ++i; continue; }
        if (i < line.size() && line[i] == '}') { ++i; break; }
        return false;
    }
    return !out.cmd.empty();
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", unsigned(c)); out += b; }
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

void ProtocolIO::startReader(std::function<void(Command)> onCommand, std::function<void()> onEof) {
    std::thread([cb = std::move(onCommand), eof = std::move(onEof)]() {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            Command cmd;
            if (!line.empty() && parseCommandLine(line, cmd) && cb) cb(std::move(cmd));
        }
        if (eof) eof();
    }).detach();
}

void ProtocolIO::writeLineLocked(const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void ProtocolIO::emitReady(uint64_t monoMs, int64_t utcMs, const std::string& resetReason) {
    std::lock_guard<std::mutex> lk(outMu_);
    char buf[256];
    std::snprintf(buf, sizeof buf,
                  "{\"type\":\"ready\",\"mono_ms\":%llu,\"utc_ms\":%lld,\"reset_reason\":\"%s\"}",
                  static_cast<unsigned long long>(monoMs), static_cast<long long>(utcMs),
                  jsonEscape(resetReason).c_str());
    writeLineLocked(buf);
}

void ProtocolIO::flushSerialLocked(uint64_t monoMs, int64_t utcMs) {
    if (serialBuf_.empty()) return;
    char hdr[128];
    std::snprintf(hdr, sizeof hdr, "{\"type\":\"serial\",\"mono_ms\":%llu,\"utc_ms\":%lld,\"text\":\"",
                  static_cast<unsigned long long>(monoMs), static_cast<long long>(utcMs));
    std::string line = std::string(hdr) + jsonEscape(serialBuf_) + "\"}";
    serialBuf_.clear();
    writeLineLocked(line);
}

void ProtocolIO::appendSerial(uint64_t monoMs, int64_t utcMs, const std::string& bytes) {
    std::lock_guard<std::mutex> lk(outMu_);
    for (char c : bytes) {
        if (serialBuf_.empty()) { serialBufMonoMs_ = monoMs; serialBufUtcMs_ = utcMs; }
        serialBuf_.push_back(c);
        if (c == '\n' || serialBuf_.size() >= 512) flushSerialLocked(serialBufMonoMs_, serialBufUtcMs_);
    }
}

void ProtocolIO::flushSerial(uint64_t monoMs, int64_t utcMs) {
    std::lock_guard<std::mutex> lk(outMu_);
    flushSerialLocked(serialBuf_.empty() ? monoMs : serialBufMonoMs_,
                      serialBuf_.empty() ? utcMs : serialBufUtcMs_);
}

void ProtocolIO::emitState(uint64_t monoMs, int64_t utcMs, const std::string& fieldsJson) {
    std::lock_guard<std::mutex> lk(outMu_);
    flushSerialLocked(monoMs, utcMs);
    char hdr[128];
    std::snprintf(hdr, sizeof hdr, "{\"type\":\"state\",\"mono_ms\":%llu,\"utc_ms\":%lld,",
                  static_cast<unsigned long long>(monoMs), static_cast<long long>(utcMs));
    writeLineLocked(std::string(hdr) + fieldsJson + "}");
}

void ProtocolIO::emitExit(const std::string& reason, uint64_t monoMs, int64_t utcMs) {
    std::lock_guard<std::mutex> lk(outMu_);
    flushSerialLocked(monoMs, utcMs);
    char buf[256];
    std::snprintf(buf, sizeof buf,
                  "{\"type\":\"exit\",\"reason\":\"%s\",\"mono_ms\":%llu,\"utc_ms\":%lld}",
                  jsonEscape(reason).c_str(), static_cast<unsigned long long>(monoMs),
                  static_cast<long long>(utcMs));
    writeLineLocked(buf);
}

} // namespace emu
