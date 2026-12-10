// Host-side stand-ins for the Arduino/ESP32 APIs 04_trip_logger.ino uses.
// Models FS buffering/faults, network retry inputs, and selected hardware
// events. The remaining APIs exist just so the sketch compiles.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
// Arduino exposes isnan globally; GCC's <cmath> only guarantees std::isnan.
using std::isnan;
#include <cstdarg>
#include <ctime>
#include <string>
#include <map>
#include <memory>
#include <vector>
#include <algorithm>
#include <set>
#include <functional>
#include <sys/time.h>

// ---- time / misc ------------------------------------------------------
extern uint32_t g_millis;
inline bool g_disableStubHistory = false;
template <typename T> struct StubHistory : std::vector<T> {
    using std::vector<T>::vector;
    void push_back(const T& v) { if (!g_disableStubHistory) std::vector<T>::push_back(v); }
    void push_back(T&& v) { if (!g_disableStubHistory) std::vector<T>::push_back(std::move(v)); }
    bool operator==(const StubHistory& o) const { return static_cast<const std::vector<T>&>(*this) == static_cast<const std::vector<T>&>(o); }
    bool operator==(const std::vector<T>& o) const { return static_cast<const std::vector<T>&>(*this) == o; }
    bool operator!=(const std::vector<T>& o) const { return !(*this == o); }
};
inline uint32_t millis() { return g_millis; }
// delay() takes no time unless a test sets g_delayHook. A test escapes one
// of setup()'s halt loops by throwing from the hook.
inline void (*g_delayHook)(uint32_t ms) = nullptr;
inline void delay(uint32_t ms) { if (g_delayHook) g_delayHook(ms); }
inline double radians(double d) { return d * M_PI / 180.0; }
using std::min;
#define IRAM_ATTR
#define INPUT 0
#define OUTPUT 1
#define INPUT_PULLUP 2
#define OUTPUT_OPEN_DRAIN 3
#define PULLUP 4
#define LOW 0
#define HIGH 1
#define FALLING 0
inline std::map<int, int> g_pinModes, g_pinLevels;
inline std::function<void(int)> g_gpioHook;
inline std::function<int(int)> g_digitalReadHook;
inline std::function<void()> g_microDelayHook;
inline uint64_t g_micros = 0;
inline void delayMicroseconds(unsigned us) {
    g_micros += us;
    if (g_microDelayHook) g_microDelayHook();
}
inline void pinMode(int pin, int mode) {
    g_pinModes[pin] = mode;
    if (g_gpioHook) g_gpioHook(pin);
}
inline void digitalWrite(int pin, int level) {
    // ESP32 core 3.x ignores digitalWrite before pinMode registers a GPIO.
    if (g_pinModes.count(pin)) g_pinLevels[pin] = level;
    if (g_gpioHook) g_gpioHook(pin);
}
inline int digitalRead(int pin) { return g_digitalReadHook ? g_digitalReadHook(pin) : HIGH; }
inline int digitalPinToInterrupt(int p) { return p; }
struct InterruptBinding { void (*isr)() = nullptr; int mode = 0; };
inline std::map<int, InterruptBinding> g_interrupts;
inline void attachInterrupt(int irq, void (*isr)(), int mode) { g_interrupts[irq] = {isr, mode}; }
inline void triggerInterrupt(int irq) {
    auto it = g_interrupts.find(irq);
    if (it != g_interrupts.end() && it->second.isr) it->second.isr();
}

struct timeval_stub { long long tv_sec; long tv_usec; };
#define timeval timeval_stub
// System clock: wall time advances with millis(), like the real RTC.
extern uint64_t g_epochBaseMs;   // epoch ms at millis() == 0
inline int gettimeofday_stub(timeval_stub* tv, void*) {
    uint64_t ms = g_epochBaseMs + g_millis;
    tv->tv_sec = (long long)(ms / 1000); tv->tv_usec = (long)(ms % 1000) * 1000; return 0;
}
inline int settimeofday_stub(const timeval_stub* tv, void*) {
    g_epochBaseMs = (uint64_t)tv->tv_sec * 1000 + tv->tv_usec / 1000 - g_millis; return 0;
}
#define gettimeofday gettimeofday_stub
#define settimeofday settimeofday_stub
inline struct tm* gmtime_r_stub(const time_t* t, struct tm* out) {
    // days-to-civil (Hinnant), UTC only
    long long s = *t; long long days = s / 86400; long long rem = s % 86400;
    if (rem < 0) { rem += 86400; days--; }
    days += 719468; long long era = (days >= 0 ? days : days - 146096) / 146097;
    unsigned doe = (unsigned)(days - era * 146097);
    unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    long long y = yoe + era * 400; unsigned doy = doe - (365*yoe + yoe/4 - yoe/100);
    unsigned mp = (5*doy + 2)/153; unsigned d = doy - (153*mp+2)/5 + 1;
    unsigned m = mp < 10 ? mp+3 : mp-9; y += (m <= 2);
    memset(out, 0, sizeof *out);
    out->tm_year = (int)y - 1900; out->tm_mon = m - 1; out->tm_mday = d;
    out->tm_hour = (int)(rem / 3600); out->tm_min = (int)(rem % 3600 / 60); out->tm_sec = (int)(rem % 60);
    return out;
}
#define gmtime_r gmtime_r_stub
static const char* g_ntpServers[2] = {};
static unsigned g_ntpConfigCalls = 0;
inline std::function<void(const char*, const char*)> g_configTimeHook;
inline void configTime(int, int, const char* first, const char* second) {
    g_ntpServers[0] = first; g_ntpServers[1] = second; ++g_ntpConfigCalls;
    if (g_configTimeHook) g_configTimeHook(first, second);
}
// Mirrors Arduino's plausibility test, including a retained RTC with drift.
// It deliberately does not prove that an SNTP response was received.
inline bool getLocalTime(struct tm* out, uint32_t) {
    time_t secs = (time_t)((g_epochBaseMs + g_millis) / 1000);
    gmtime_r(&secs, out);
    return out->tm_year > 116;
}

// ---- String -------------------------------------------------------------
class String {
public:
    std::string s;
    String() {}
    String(const char* c) : s(c ? c : "") {}
    String(const std::string& x) : s(x) {}
    String(int v) : s(std::to_string(v)) {}
    const char* c_str() const { return s.c_str(); }
    size_t length() const { return s.size(); }
    String substring(size_t start, size_t end) const { return String(s.substr(start, end - start)); }
    bool endsWith(const char* suf) const {
        size_t n = strlen(suf); return s.size() >= n && s.compare(s.size()-n, n, suf) == 0;
    }
    String operator+(const String& o) const { return String(s + o.s); }
    String operator+(const char* o) const { return String(s + o); }
    friend String operator+(const char* a, const String& b) { return String(std::string(a) + b.s); }
    bool operator==(const String& o) const { return s == o.s; }
    bool operator!=(const String& o) const { return s != o.s; }
    bool operator!=(const char* o) const { return s != o; }
};

// ---- Serial -------------------------------------------------------------
struct SerialStub {
    bool quiet = true;
    StubHistory<std::string> log;
    uint32_t beginMs = 0;
    StubHistory<uint32_t> logMs;
    uint32_t txTimeoutMs = 100;
    size_t txBufferSize = 256;
    StubHistory<std::string> calls, writes;
    std::function<void(const std::string&)> onWrite;
    void begin(int baud) { beginMs = millis(); calls.push_back("begin:" + std::to_string(baud)); }
    size_t setTxBufferSize(size_t size) {
        calls.push_back("buffer:" + std::to_string(size)); txBufferSize = size; return size;
    }
    void setTxTimeoutMs(uint32_t ms) {
        calls.push_back("timeout:" + std::to_string(ms)); txTimeoutMs = ms;
    }
    size_t write(const char* data, size_t size) {
        std::string bytes(data, size);
        writes.push_back(bytes);
        if (onWrite) onWrite(bytes);
        return size;
    }
    void println(const char* m = "") {
        logMs.push_back(millis()); log.push_back(m); if (!quiet) puts(m);
        write(m, strlen(m)); write("\r\n", 2);
    }
    void printf(const char* fmt, ...) {
        char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
        logMs.push_back(millis()); log.push_back(b); if (!quiet) fputs(b, stdout);
        write(b, strlen(b));
    }
};
extern SerialStub Serial;

// ---- Stream -------------------------------------------------------------
class Stream {
public:
    virtual ~Stream() {}
    void setTimeout(unsigned long) {}
    virtual int available() = 0;
    virtual int read() = 0;
    virtual size_t readBytes(char*, size_t) { return 0; }
    virtual int peek() = 0;
    virtual size_t write(uint8_t) = 0;
};

// ---- Fake LittleFS --------------------------------------------------------
// Models what matters for write-verification: writes land in a 4 KB stdio
// buffer and "succeed"; flush() commits to the disk map only as far as
// capacity allows (a partial commit is possible); size() reports the
// committed size. Faults: failNextOpens, failFlushes (flash error), and a
// byte capacity (full filesystem).
struct FakeDiskHooks {
    virtual ~FakeDiskHooks() = default;
    virtual void onMkdir(const std::string& path) = 0;
    virtual void onTruncate(const std::string& path, size_t size) = 0;
    virtual void onWriteAt(const std::string& path, size_t offset, const char* data, size_t size) = 0;
    virtual void onSync(const std::string& path) = 0;
    virtual void onRemove(const std::string& path) = 0;
    virtual void onRename(const std::string& from, const std::string& to) = 0;
    virtual void onFormat() = 0;
};
struct FakeDisk {
    FakeDiskHooks* hooks = nullptr;
    unsigned mkdirCalls = 0, writeCalls = 0;
    std::map<std::string, std::string> files;
    size_t capacity = 1 << 22;
    int failNextOpens = 0;
    int flushesBeforeFail = 0; // let this many flushes succeed first
    int failFlushes = 0;       // then fail the next N (flash error)
    int flushCount = 0;
    int failRenames = 0;
    int failRemoves = 0;
    std::string failOpenPath;
    std::string failReadPath;
    size_t failReadAfter = 0;
    size_t readBytes = 0, readCalls = 0;
    bool failSeek = false;
    std::string tripFailOperation;
    unsigned tripFailuresToSkip = 0;
    // Direct VFS repair faults are separate from Arduino buffered flushes.
    std::string repairFailOperation;
    unsigned repairFailuresToSkip = 0;
    size_t repairWriteLimit = SIZE_MAX;
    StubHistory<std::string> repairOperations;
    void (*onRead)() = nullptr;  // simulate the other core interrupting a queue scan
    int removeCount = 0;
    bool invalidateDirectoryOnMutation = false;
    unsigned directoryRevision = 0;
    int openDirectories = 0;
    int openHandles = 0;
    bool renameOverwrites = true;
    int mutationsWithDirectoryOpen = 0;
    bool fullPathNames = false;  // core 2.x File::name() compatibility
    void mutatedDirectory() {
        directoryRevision++;
        if (openDirectories) mutationsWithDirectoryOpen++;
    }
    bool failMount = false;
    int mountAttempts = 0;
    void (*onMount)() = nullptr;   // runs at each mount attempt
    void (*onUnmount)() = nullptr; // power may return during shutdown preparation
    bool formatRequested = false;
    int formatAttempts = 0;
    bool failFormat = false;
    bool failRemount = false;
    std::string partitionLabel;
    bool mounted = true;
    bool writesFail = false, readsFail = false; // mounted but failing media
    size_t used() const { size_t u = 0; for (auto& kv : files) u += kv.second.size(); return u; }
};
extern FakeDisk g_disk;

#define FILE_READ "r"
#define FILE_WRITE "w"
#define FILE_APPEND "a"

struct FileImpl {
    FakeDisk* disk;
    explicit FileImpl(FakeDisk& d) : disk(&d) { disk->openHandles++; }
    std::string path;
    bool isDir = false, writable = false;
    std::string pending;              // stdio buffer
    size_t pos = 0;                   // read position
    std::vector<std::string> dirNames;
    size_t dirIdx = 0;
    unsigned directoryRevision = 0;
    ~FileImpl() { disk->openHandles--; if (isDir) disk->openDirectories--; }

    bool commitPending() {
        if (pending.empty()) return true;
        disk->flushCount++;
        if (disk->flushesBeforeFail > 0) disk->flushesBeforeFail--;
        else if (disk->failFlushes > 0) { disk->failFlushes--; return false; }
        auto it = disk->files.find(path);
        if (it == disk->files.end()) return false;
        size_t oldSize = it->second.size();
        size_t room = disk->capacity > disk->used() ? disk->capacity - disk->used() : 0;
        size_t n = std::min(room, pending.size());
        it->second.append(pending, 0, n);
        if (disk->hooks && n > 0) {
            disk->hooks->onWriteAt(path, oldSize, it->second.data() + oldSize, n);
            disk->hooks->onSync(path);
        }
        pending.erase(0, n);
        return pending.empty();
    }
};

class File : public Stream {
public:
    std::shared_ptr<FileImpl> p;
    File() {}
    explicit File(std::shared_ptr<FileImpl> i) : p(i) {}
    explicit operator bool() const { return (bool)p; }
    bool isDirectory() const { return p && p->isDir; }
    const char* name() const {
        if (p->disk->fullPathNames) return p->path.c_str();
        static std::string n; n = p->path.substr(p->path.rfind('/') + 1); return n.c_str();
    }
    File openNextFile() {
        if (!p || !p->isDir || p->dirIdx >= p->dirNames.size()) return File();
        if (p->disk->invalidateDirectoryOnMutation &&
            p->directoryRevision != p->disk->directoryRevision) return File();
        auto f = std::make_shared<FileImpl>(*p->disk);
        f->path = p->dirNames[p->dirIdx++];
        return File(f);
    }
    const std::string& data() const { static std::string e; auto it = p->disk->files.find(p->path); return it == p->disk->files.end() ? e : it->second; }
    size_t size() const { return data().size(); }
    size_t write(uint8_t c) override { return write(&c, 1); }
    size_t write(const uint8_t* b, size_t n) {
        if (!p || !p->writable) return 0;
        ++p->disk->writeCalls;
        p->pending.append((const char*)b, n);
        if (p->pending.size() > 4096) p->commitPending();   // stdio auto-flush
        return n;                                            // fwrite into buffer "succeeds"
    }
    void flush() { if (p && p->writable) p->commitPending(); }
    void close() { if (p && p->writable) p->commitPending(); p.reset(); }
    bool seek(uint32_t pos) { if (p->disk->failSeek) return false; p->pos = pos; return true; }
    int available() override { return (int)(size() - p->pos); }
    int read() override { return p->pos < size() ? (uint8_t)data()[p->pos++] : -1; }
    int read(uint8_t* b, size_t n) {
        p->disk->readCalls++;
        if (p->disk->onRead) p->disk->onRead();
        if (p->path == p->disk->failReadPath && p->pos >= p->disk->failReadAfter) return 0;
        size_t k = std::min(n, size() - std::min(size(), p->pos));
        p->disk->readBytes += k;
        memcpy(b, data().data() + p->pos, k); p->pos += k; return (int)k;
    }
    size_t readBytes(char* b, size_t n) override { return read((uint8_t*)b, n); }
    int peek() override { return p->pos < size() ? (uint8_t)data()[p->pos] : -1; }
};

namespace fs {
struct FS {
    FakeDisk& g_disk;
    std::set<std::string> dirs;
    explicit FS(FakeDisk& disk) : g_disk(disk) {}
    bool exists(const char* path) {
        std::string pre = std::string(path) + "/";
        if (g_disk.files.count(path)) return true;
        for (auto& kv : g_disk.files) if (kv.first.rfind(pre, 0) == 0) return true;
        return dirs.count(path) > 0;
    }
    bool mkdir(const char* p) {
        ++g_disk.mkdirCalls; dirs.insert(p);
        if (g_disk.hooks) g_disk.hooks->onMkdir(p);
        return true;
    }
    File open(const char* path, const char* mode = "r") {
        if (path == g_disk.failOpenPath) return File();
        if (g_disk.failNextOpens > 0) { g_disk.failNextOpens--; return File(); }
        std::string ps(path);
        if (dirs.count(ps) || std::any_of(g_disk.files.begin(), g_disk.files.end(),
                [&](const auto& entry) { return entry.first.rfind(ps + "/", 0) == 0; })) {
            auto d = std::make_shared<FileImpl>(g_disk); d->path = ps; d->isDir = true;
            g_disk.openDirectories++;
            d->directoryRevision = g_disk.directoryRevision;
            std::string pre = ps + "/";
            for (auto& kv : g_disk.files) if (kv.first.rfind(pre, 0) == 0) d->dirNames.push_back(kv.first);
            return File(d);
        }
        auto f = std::make_shared<FileImpl>(g_disk); f->path = ps;
        if (mode[0] == 'r') { if (!g_disk.files.count(ps)) return File(); }
        else {
            f->writable = true;
            if (!g_disk.files.count(ps)) g_disk.mutatedDirectory();
            if (mode[0] == 'w') {
                g_disk.files[ps] = "";
                if (g_disk.hooks) g_disk.hooks->onTruncate(ps, 0);
            } else if (!g_disk.files.count(ps)) {
                g_disk.files[ps] = "";
                if (g_disk.hooks) g_disk.hooks->onTruncate(ps, 0);
            }
        }
        return File(f);
    }
    File open(const String& p, const char* m = "r") { return open(p.c_str(), m); }
    bool remove(const char* p) {
        g_disk.removeCount++;
        if (g_disk.failRemoves > 0) { g_disk.failRemoves--; return false; }
        if (!g_disk.files.erase(p)) return false;
        if (g_disk.hooks) g_disk.hooks->onRemove(p);
        g_disk.mutatedDirectory(); return true;
    }
    bool rename(const char* a, const char* b) {
        if (g_disk.failRenames > 0) { g_disk.failRenames--; return false; }
        if (!g_disk.renameOverwrites && g_disk.files.count(b)) return false;
        auto it = g_disk.files.find(a); if (it == g_disk.files.end()) return false;
        g_disk.mutatedDirectory();
        g_disk.files[b] = it->second; g_disk.files.erase(a);
        if (g_disk.hooks) g_disk.hooks->onRename(a, b);
        return true;
    }
};
}
struct LittleFSStub : fs::FS {
    LittleFSStub() : FS(::g_disk) {}
    bool begin(bool formatOnFail = false, const char* = "/littlefs", uint8_t = 10,
               const char* partitionLabel = "spiffs") {
        g_disk.mountAttempts++;
        g_disk.partitionLabel = partitionLabel;
        if (g_disk.onMount) g_disk.onMount();
        g_disk.formatRequested |= formatOnFail;
        if (!g_disk.failMount) { g_disk.mounted = true; return true; }
        if (!formatOnFail) return false;
        g_disk.files.clear();
        if (g_disk.hooks) g_disk.hooks->onFormat();
        return true;
    }
    bool format() {
        g_disk.formatAttempts++;
        if (g_disk.failFormat) return false;
        g_disk.files.clear();
        dirs.clear();
        if (g_disk.hooks) g_disk.hooks->onFormat();
        g_disk.failMount = g_disk.failRemount;
        return true;
    }
    void end() { g_disk.mounted = false; if (g_disk.onUnmount) g_disk.onUnmount(); }
    size_t usedBytes() { return g_disk.used(); }
    size_t totalBytes() { return g_disk.capacity; }
};
extern LittleFSStub LittleFS;

// Separate SD media, including FAT's refusal to rename over a destination.
#include "fake_sd_fat.h"
#define HSPI 1
struct SPIClass {
    int host, sck = -1, miso = -1, mosi = -1, cs = -1;
    bool started = false;
    explicit SPIClass(int h) : host(h) {}
    bool begin(int s = -1, int i = -1, int o = -1, int c = -1) {
        started = true; sck = s; miso = i; mosi = o; cs = c; return true;
    }
    void end() { started = false; }
};
constexpr uint8_t CARD_NONE = 0, CARD_SD = 2, CARD_SDHC = 3;
inline FakeDisk g_sdDisk;
inline StubHistory<std::string> g_powerEvents;
struct SDStub : fs::FS {
    bool cardPresent = false, corruptFat = false;
    int begins = 0, ends = 0;
    uint32_t endedAtMs = 0;
    int capacityQueries = 0;
    std::function<void()> onCapacity;
    int cs = -1, maxFiles = 0;
    uint32_t hz = 0;
    SPIClass* spi = nullptr;
    SDStub() : FS(g_sdDisk) {}
    bool begin(uint8_t pin, SPIClass& bus, uint32_t frequency, const char*, uint8_t max_files, bool format) {
        begins++; g_disk.mountAttempts++; cs = pin; hz = frequency; spi = &bus; maxFiles = max_files;
        g_disk.formatRequested |= format;
        g_powerEvents.push_back("SD.begin");
        if (g_disk.onMount) g_disk.onMount();
        g_disk.mounted = cardPresent && !g_disk.failMount;
        return g_disk.mounted;
    }
    void end() {
        ends++; g_powerEvents.push_back("SD.end"); g_disk.mounted = false;
        endedAtMs = millis();
        if (g_disk.onUnmount) g_disk.onUnmount();
    }
    uint8_t cardType() { return g_disk.mounted ? CARD_SDHC : CARD_NONE; }
    // Core 3.3.x keeps cardType cached but returns zero on f_getfree error.
    uint64_t totalBytes() {
        ++capacityQueries;
        if (onCapacity) onCapacity();
        return cardPresent && !g_disk.readsFail ? g_disk.capacity : 0;
    }
    uint64_t usedBytes() { return cardPresent && !g_disk.readsFail ? g_disk.used() : 0; }
    bool readRAW(uint8_t* data, uint32_t sector) {
        if (!cardPresent || !g_disk.mounted || g_disk.readsFail) return false;
        fake_sd_fat::sector(data, sector);
        if (corruptFat && (sector == fake_sd_fat::kFatStart ||
                           sector == fake_sd_fat::kFatStart + fake_sd_fat::kFatSectors))
            fake_sd_fat::incidentFat(data);
        return true;
    }
};
inline SDStub SD;

// ---- Preferences ----------------------------------------------------------
struct NvsBackend {
    virtual ~NvsBackend() = default;
    virtual bool begin(const char* ns, bool readOnly) = 0;
    virtual bool isKey(const char* ns, const char* key) = 0;
    virtual bool getUInt(const char* ns, const char* key, uint32_t& out) = 0;
    virtual bool putUInt(const char* ns, const char* key, uint32_t value) = 0;
    virtual bool getU64(const char* ns, const char* key, uint64_t& out) = 0;
    virtual bool putU64(const char* ns, const char* key, uint64_t value) = 0;
    virtual int nvsOpen(const char* ns, int mode, unsigned& handle) = 0;
    virtual int nvsGetU64(unsigned handle, const char* key, uint64_t& out) = 0;
    virtual void nvsClose(unsigned handle) = 0;
};
inline NvsBackend* g_nvsBackend = nullptr;
struct Preferences {
    std::map<std::string, uint32_t> kv;
    std::string ns_;
    inline static unsigned begins = 0;
    bool begin(const char* ns, bool ro) {
        ++begins; ns_ = ns ? ns : "";
        if (g_nvsBackend) return !failBegin && g_nvsBackend->begin(ns_.c_str(), ro);
        return !failBegin;
    }
    uint32_t getUInt(const char* k, uint32_t d) {
        if (g_nvsBackend) { uint32_t v = d; return g_nvsBackend->getUInt(ns_.c_str(), k, v) ? v : d; }
        auto it = kv.find(k); return it == kv.end() ? d : it->second;
    }
    void putUInt(const char* k, uint32_t v) {
        if (g_nvsBackend) { g_nvsBackend->putUInt(ns_.c_str(), k, v); return; }
        kv[k] = v;
    }
    inline static std::map<std::string, uint64_t> durable64;
    inline static bool failWrite64 = false, failRead64 = false, failBegin = false;
    inline static std::string failWrite64Key;
    bool isKey(const char* k) {
        if (g_nvsBackend) return g_nvsBackend->isKey(ns_.c_str(), k);
        return durable64.count(k) || kv.count(k);
    }
    uint64_t getULong64(const char* k, uint64_t d) {
        if (g_nvsBackend) {
            if (failRead64) return d;
            uint64_t v = d; return g_nvsBackend->getU64(ns_.c_str(), k, v) ? v : d;
        }
        return !failRead64 && durable64.count(k) ? durable64[k] : d;
    }
    size_t putULong64(const char* k, uint64_t v) {
        if (failWrite64 || (!failWrite64Key.empty() && failWrite64Key == k)) return 0;
        if (g_nvsBackend) return g_nvsBackend->putU64(ns_.c_str(), k, v) ? sizeof(v) : 0;
        durable64[k] = v; return sizeof(v);
    }
    void end() {}
};

// ---- FreeRTOS -------------------------------------------------------------
typedef void* SemaphoreHandle_t;
// Display snapshots are exercised on one host thread; ESP32 uses a spinlock.
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
inline void portENTER_CRITICAL(portMUX_TYPE*) {}
inline void portEXIT_CRITICAL(portMUX_TYPE*) {}
#define portMAX_DELAY 0xffffffff
inline bool g_failMutexCreate = false;
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return g_failMutexCreate ? nullptr : (void*)1; }
extern int g_lockDepth;
inline std::function<void(uint32_t)> g_semaphoreTakeHook;
inline std::function<int(SemaphoreHandle_t, uint32_t)> g_semaphoreTakeImpl;
inline std::function<int(SemaphoreHandle_t)> g_semaphoreGiveImpl;
inline int xSemaphoreTake(SemaphoreHandle_t h, uint32_t wait) {
    if (g_semaphoreTakeHook) g_semaphoreTakeHook(wait);
    if (g_semaphoreTakeImpl) return g_semaphoreTakeImpl(h, wait);
    if (!wait && g_lockDepth) return 0;
    if (g_lockDepth != 0) { fprintf(stderr, "FATAL: re-entrant FS_LOCK (would deadlock)\n"); exit(3); }
    g_lockDepth++; return 1;
}
inline int xSemaphoreGive(SemaphoreHandle_t h) {
    if (g_semaphoreGiveImpl) return g_semaphoreGiveImpl(h);
    g_lockDepth--; return 1;
}
constexpr int pdPASS = 1;
inline int g_taskCreates = 0;
inline std::function<int(void (*)(void*), const char*, int, void*, int, void*, int)> g_taskCreateHook;
inline int xTaskCreatePinnedToCore(void (*fn)(void*), const char* name, int stack, void* arg,
                                   int prio, void* handle, int core) {
    g_taskCreates++;
    return g_taskCreateHook ? g_taskCreateHook(fn, name, stack, arg, prio, handle, core) : pdPASS;
}
inline unsigned g_stackHighWaterBytes = 4096;
inline unsigned uxTaskGetStackHighWaterMark(void*) { return g_stackHighWaterBytes; }
inline int g_currentCore = 1;
inline std::function<int()> g_coreIdHook;
inline int xPortGetCoreID() { return g_coreIdHook ? g_coreIdHook() : g_currentCore; }
inline void (*g_taskDelayHook)(uint32_t ms) = nullptr;
inline void (*g_vTaskDelayImpl)(uint32_t ms) = nullptr;
inline void vTaskDelay(uint32_t ms) {
    if (g_vTaskDelayImpl) { g_vTaskDelayImpl(ms); return; }
    g_millis += ms; if (g_taskDelayHook) g_taskDelayHook(ms);
}
#define pdMS_TO_TICKS(x) (x)

// ---- hardware odds and ends (compile-only) ----------------------------------
struct TwoWire {
    uint8_t address = 0, cursor = 0;
    std::vector<uint8_t> tx, rx;
    size_t rxAt = 0;
    struct I2cDevice {
        std::function<uint8_t(TwoWire&, bool)> onTx;
        std::function<size_t(TwoWire&, size_t)> onRx;
    };
    std::map<uint8_t, I2cDevice> devices;
    inline static std::function<uint8_t(TwoWire&, bool)> transaction;
    inline static std::function<size_t(TwoWire&, size_t)> request;
    int sda = -1, scl = -1, begins = 0, ends = 0, failBegins = 0;
    bool started = false, failEnd = false;
    uint16_t timeout = 0;
    std::function<void()> onBegin, onEnd;
    bool begin(int a, int b, uint32_t = 0) {
        sda = a; scl = b; begins++;
        if (onBegin) onBegin();
        if (failBegins) { failBegins--; return false; }
        started = true; return true;
    }
    bool end() {
        ends++;
        if (onEnd) onEnd();
        if (failEnd) return false;
        started = false; return true;
    }
    void setTimeOut(uint16_t ms) { timeout = ms; }
    void beginTransmission(uint8_t addr) { address = addr; tx.clear(); }
    size_t write(uint8_t value) { tx.push_back(value); return 1; }
    size_t write(const uint8_t* bytes, size_t n) { tx.insert(tx.end(), bytes, bytes + n); return n; }
    uint8_t endTransmission(bool stop = true) {
        auto it = devices.find(address);
        if (it != devices.end() && it->second.onTx) return it->second.onTx(*this, stop);
        return transaction ? transaction(*this, stop) : 0;
    }
    size_t requestFrom(uint8_t addr, size_t n) {
        address = addr; rx.clear(); rxAt = 0;
        auto it = devices.find(addr);
        if (it != devices.end() && it->second.onRx) return it->second.onRx(*this, n);
        return request ? request(*this, n) : 0;
    }
    int read() { return rxAt < rx.size() ? rx[rxAt++] : -1; }
};
extern TwoWire Wire, Wire1;
#define AXP2101_SLAVE_ADDRESS 0x34
#define XPOWERS_AXP2101_ALL_IRQ 0xffffffff
#define XPOWERS_AXP2101_VBUS_REMOVE_IRQ (1u << 14)
#define XPOWERS_AXP2101_VBUS_INSERT_IRQ (1u << 15)
#define XPOWERS_AXP2101_PKEY_LONG_IRQ (1u << 10)
#define XPOWERS_AXP2101_PKEY_SHORT_IRQ (1u << 11)
#define XPOWERS_AXP2101_WARNING_LEVEL2_IRQ (1u << 7)
#define XPOWERS_AXP2101_WARNING_LEVEL1_IRQ (1u << 6)
#define XPOWERS_AXP2101_CHG_VOL_4V1 2
// PMU: tests set vbusIn (the USB power level) and the latched VBUS
// interrupt flags, then raise gPmuIrqFlag as the IRQ pin would.
struct PoweredOff {};
constexpr uint8_t XPOWERS_AXP2101_CHARGE_GAUGE_WDT_CTRL = 0x18;
constexpr uint8_t XPOWERS_AXP2101_STATUS1 = 0x00;
constexpr uint8_t XPOWERS_AXP2101_STATUS2 = 0x01;
constexpr uint8_t XPOWERS_AXP2101_ADC_CHANNEL_CTRL = 0x30;
constexpr uint8_t XPOWERS_AXP2101_TS_PIN_CTRL = 0x50;
constexpr uint8_t XPOWERS_AXP2101_BAT_DET_CTRL = 0x68;
constexpr uint8_t XPOWERS_AXP2101_LDO_ONOFF_CTRL0 = 0x90;
constexpr uint8_t XPOWERS_AXP2101_LDO_VOL0_CTRL = 0x92;
constexpr uint8_t XPOWERS_AXP2101_LDO_VOL3_CTRL = 0x95;
constexpr uint8_t XPOWERS_AXP2101_LDO_VOL4_CTRL = 0x96;
constexpr uint8_t XPOWERS_AXP2101_INTSTS1 = 0x48;
constexpr uint8_t XPOWERS_AXP2101_INTSTS2 = 0x49;
constexpr uint8_t XPOWERS_AXP2101_INTSTS3 = 0x4A;
constexpr uint8_t XPOWERS_AXP2101_LOW_BAT_WARN_SET = 0x1A;
constexpr uint8_t XPOWERS_AXP2101_CV_CHG_VOL_SET = 0x64;
struct XPowersAXP2101 {
    // Per-register one-based call injection, independent of other PMU reads.
    std::map<uint8_t, unsigned> registerReadCalls;
    std::map<uint8_t, unsigned> failRegisterReadAt;
    std::map<uint8_t, int> registerReadOverride;
    std::function<void(uint8_t)> onRegisterRead;
    std::map<uint8_t, unsigned> registerWriteCalls;
    std::map<uint8_t, unsigned> failRegisterWriteAt;
    StubHistory<std::pair<uint8_t, uint8_t>> registerWrites;
    std::function<void(uint8_t, uint8_t)> onRegisterWrite;
    bool vbusNotIn = false; // STATUS2 bit 3, independently test library semantics
    bool failChargeDisable = false, failChargeEnable = false, failChargeRead = false;
    bool failChargeTargetWrite = false, chargeTargetStuck = false, failChargeTargetRead = false;
    bool failEnableIrq = false;
    int writeRegister(uint8_t reg, uint8_t value) {
        operations.push_back("writeRegister");
        unsigned call = ++registerWriteCalls[reg];
        registerWrites.push_back({reg, value});
        if (onRegisterWrite) onRegisterWrite(reg, value);
        if (failRegisterWriteAt.count(reg) && failRegisterWriteAt[reg] == call) return -1;
        if (reg == XPOWERS_AXP2101_INTSTS1) {
            if (registerReadOverride.count(reg) && registerReadOverride[reg] >= 0)
                registerReadOverride[reg] &= ~value;
            if (value & 0x40) lowIrq = false;
            if (value & 0x80) criticalIrq = false;
            return 0;
        }
        if (reg == XPOWERS_AXP2101_INTSTS2) {
            if (registerReadOverride.count(reg) && registerReadOverride[reg] >= 0)
                registerReadOverride[reg] &= ~value;
            if (value & 0x40) removeIrq = false;
            if (value & 0x80) insertIrq = false;
            if (value & 0x04) longPressIrq = false;
            if (value & 0x08) shortPressIrq = false;
            return 0;
        }
        if (reg == XPOWERS_AXP2101_INTSTS3) {
            if (registerReadOverride.count(reg) && registerReadOverride[reg] >= 0)
                registerReadOverride[reg] &= ~value;
            return 0;
        }
        assert(reg == XPOWERS_AXP2101_TS_PIN_CTRL || reg == XPOWERS_AXP2101_ADC_CHANNEL_CTRL);
        if (reg == XPOWERS_AXP2101_TS_PIN_CTRL) tsControl = value;
        else adcChannels = value;
        return 0;
    }
    int readRegister(uint8_t reg) {
        operations.push_back("readRegister");
        unsigned call = ++registerReadCalls[reg];
        if (onRegisterRead) onRegisterRead(reg);
        if (failRegisterReadAt.count(reg) && failRegisterReadAt[reg] == call) return -1;
        if (registerReadOverride.count(reg)) return registerReadOverride[reg];
        if (reg == XPOWERS_AXP2101_TS_PIN_CTRL) return tsControl;
        if (reg == XPOWERS_AXP2101_ADC_CHANNEL_CTRL) return adcChannels;
        if (reg == XPOWERS_AXP2101_BAT_DET_CTRL) return batteryDetection;
        if (reg == 0x36) return 0x04;
        if (reg == 0x37) return 0x00;
        if (reg == 0xa4) return batteryPercent;
        if (reg == 0x34) return batteryMv >> 8;
        if (reg == 0x35) return batteryMv & 0xff;
        if (reg == XPOWERS_AXP2101_STATUS1) return (vbusIn ? 0x20 : 0) | (batteryConnected ? 0x08 : 0);
        if (reg == XPOWERS_AXP2101_STATUS2) return vbusNotIn ? 0x08 : 0;
        if (reg == XPOWERS_AXP2101_LDO_ONOFF_CTRL0)
            return (bldo1 ? 0x10 : 0) | (aldo4 ? 0x08 : 0) | (aldo3 ? 0x04 : 0) | (aldo1 ? 0x01 : 0);
        if (reg == XPOWERS_AXP2101_LDO_VOL0_CTRL) return (aldo1Mv - 500) / 100;
        if (reg == XPOWERS_AXP2101_LDO_VOL3_CTRL) return (aldo4Mv - 500) / 100;
        if (reg == XPOWERS_AXP2101_LDO_VOL4_CTRL) return (bldo1Mv - 500) / 100;
        if (reg == XPOWERS_AXP2101_INTSTS1) return (lowIrq ? 0x40 : 0) | (criticalIrq ? 0x80 : 0);
        if (reg == XPOWERS_AXP2101_INTSTS2) return (removeIrq ? 0x40 : 0) | (insertIrq ? 0x80 : 0) |
            (longPressIrq ? 0x04 : 0) | (shortPressIrq ? 0x08 : 0);
        if (reg == XPOWERS_AXP2101_INTSTS3) return 0;
        if (reg == XPOWERS_AXP2101_LOW_BAT_WARN_SET) return (lowWarnNibble << 4) | criticalPercent;
        if (reg == XPOWERS_AXP2101_CV_CHG_VOL_SET) return failChargeTargetRead ? -1 : chgVol;
        assert(reg == XPOWERS_AXP2101_CHARGE_GAUGE_WDT_CTRL);
        if (failChargeRead) return -1;
        return (chargeEnabled ? 0x02 : 0) | (vbackup ? 0x04 : 0);
    }
    bool vbusIn = true, removeIrq = false, insertIrq = false;
    bool longPressIrq = false, shortPressIrq = false, criticalIrq = false, lowIrq = false;
    bool batteryConnected = true;
    int batteryPercent = 85;
    uint16_t batteryMv = 4020;
    uint8_t lowWarnNibble = 10, criticalPercent = 5;
    bool failShutdown = false;
    int shutdownCalls = 0;
    void (*onShutdown)() = nullptr;
    bool aldo3 = true, aldo4 = false, bldo1 = true, vbackup = true;
    unsigned failVbackupDisableWrites = 0;
    bool aldo1 = true, failAldo1Voltage = false, failAldo1Enable = false;
    bool aldo1VoltageStuck = false, aldo1EnableStuck = false;
    int aldo1Mv = 1800;
    bool failRadioDisable = false, radioStuckOn = false;
    int aldo4Mv = 1800, bldo1Mv = 1800;
    unsigned failAldo4VoltageWrites = 0;
    bool failPeripheralAdcWrites = false;
    uint8_t adcChannels = 0x1d; // existing non-TS ADC channels
    uint8_t tsControl = 0x10; // normal XPowersLib init: external TS, bias off
    bool batteryDetection = true;
    unsigned failBatteryDetectionWrites = 0, failBatteryVoltageWrites = 0;
    bool failSdVoltage = false, failSdEnable = false, failSdDisable = false;
    uint32_t bldo1OffMs = 0;
    TwoWire* bus = nullptr;
    StubHistory<std::string> operations;
    int beginCalls = 0, failBegins = 0;
    size_t beginRegisterWriteCount = 0;
    std::function<void()> onBegin;
    bool begin(TwoWire& wire, int, int, int) {
        bus = &wire; operations.push_back("begin"); beginCalls++;
        if (onBegin) onBegin();
        if (failBegins) { failBegins--; return false; }
        // XPowersLib 0.3.3 initImpl() ignores the TS setup result.
        const size_t writesBefore = registerWrites.size();
        const uint8_t ts = readRegister(XPOWERS_AXP2101_TS_PIN_CTRL);
        writeRegister(XPOWERS_AXP2101_TS_PIN_CTRL, (ts & 0xF0) | 0x10);
        const int adc = readRegister(XPOWERS_AXP2101_ADC_CHANNEL_CTRL);
        if (adc >= 0) writeRegister(XPOWERS_AXP2101_ADC_CHANNEL_CTRL, adc & ~0x02);
        beginRegisterWriteCount += registerWrites.size() - writesBefore;
        return true;
    }
    bool disableALDO3() {
        operations.push_back("disableALDO3");
        if (!failRadioDisable && !radioStuckOn) aldo3 = false;
        return !failRadioDisable;
    }
    bool isEnableALDO3() { operations.push_back("isEnableALDO3"); return aldo3; }
    bool setALDO1Voltage(uint16_t mv) {
        operations.push_back("setALDO1Voltage");
        if (failAldo1Voltage) return false;
        if (!aldo1VoltageStuck) aldo1Mv = mv;
        return true;
    }
    bool enableALDO1() {
        operations.push_back("enableALDO1");
        if (failAldo1Enable) return false;
        if (!aldo1EnableStuck) aldo1 = true;
        return true;
    }
    bool setALDO4Voltage(int mv) {
        operations.push_back("setALDO4Voltage");
        if (failAldo4VoltageWrites) {
            --failAldo4VoltageWrites;
            return false;
        }
        aldo4Mv = mv;
        return true;
    }
    bool enableALDO4() { operations.push_back("enableALDO4"); aldo4 = true; return true; }
    void disableALDO4() { operations.push_back("disableALDO4"); aldo4 = false; }
    bool disableBLDO1() { operations.push_back("disableBLDO1");
        g_powerEvents.push_back("BLDO1.off");
        if (failSdDisable) return false;
        bldo1 = false; bldo1OffMs = millis(); return true;
    }
    bool setBLDO1Voltage(int mv) { operations.push_back("setBLDO1Voltage");
        g_powerEvents.push_back("BLDO1.voltage");
        if (failSdVoltage) return false;
        bldo1Mv = mv; return true;
    }
    bool enableBLDO1() { operations.push_back("enableBLDO1");
        g_powerEvents.push_back("BLDO1.on");
        if (failSdEnable) return false;
        bldo1 = true; return true;
    }
    bool disableButtonBatteryCharge() {
        operations.push_back("disableButtonBatteryCharge");
        if (failVbackupDisableWrites) {
            --failVbackupDisableWrites;
            return false;
        }
        vbackup = false;
        return true;
    }
    uint8_t getPowerOnSource() { operations.push_back("getPowerOnSource"); return 0x04; }
    uint8_t getPowerOffSource() { operations.push_back("getPowerOffSource"); return 0x02; }
    uint8_t chgVol = 3;
    bool setChargeTargetVoltage(uint8_t v) {
        operations.push_back("setChargeTargetVoltage");
        if (failChargeTargetWrite) return false;
        if (!chargeTargetStuck) chgVol = v;
        return true;
    }
    uint8_t getChargeTargetVoltage() { operations.push_back("getChargeTargetVoltage"); return chgVol; }
    float dieC = 30.0f; bool chargeEnabled = true;   // tests set dieC
    bool enableTemperatureMeasure() {
        operations.push_back("enableTemperatureMeasure");
        if (failPeripheralAdcWrites) return false;
        adcChannels |= 0x10;
        return true;
    }
    float getTemperature(uint16_t* = nullptr) { operations.push_back("getTemperature"); return dieC; }
    void enableCellbatteryCharge() { operations.push_back("enableCellbatteryCharge"); if (!failChargeEnable) chargeEnabled = true; }
    void disableCellbatteryCharge() { operations.push_back("disableCellbatteryCharge"); if (!failChargeDisable) chargeEnabled = false; }
    bool enableBattDetection() {
        operations.push_back("enableBattDetection");
        if (failBatteryDetectionWrites) {
            --failBatteryDetectionWrites;
            return false;
        }
        batteryDetection = true;
        return true;
    }
    bool enableBattVoltageMeasure() {
        operations.push_back("enableBattVoltageMeasure");
        if (failBatteryVoltageWrites) {
            --failBatteryVoltageWrites;
            return false;
        }
        adcChannels |= 0x01;
        return true;
    }
    bool enableVbusVoltageMeasure() {
        operations.push_back("enableVbusVoltageMeasure");
        if (failPeripheralAdcWrites) return false;
        adcChannels |= 0x04;
        return true;
    }
    bool enableSystemVoltageMeasure() {
        operations.push_back("enableSystemVoltageMeasure");
        if (failPeripheralAdcWrites) return false;
        adcChannels |= 0x08;
        return true;
    }
    uint32_t enabledIrqs = 0;
    bool disableIRQ(uint32_t) { operations.push_back("disableIRQ"); return true; }
    bool enableIRQ(uint32_t mask) {
        operations.push_back("enableIRQ");
        if (failEnableIrq) return false;
        enabledIrqs |= mask;
        return true;
    }
    void clearIrqStatus() { operations.push_back("clearIrqStatus"); removeIrq = insertIrq = shortPressIrq = longPressIrq = criticalIrq = lowIrq = false; }
    uint32_t getIrqStatus() { operations.push_back("getIrqStatus"); return 0; }
    bool isVbusRemoveIrq() { operations.push_back("isVbusRemoveIrq"); return removeIrq; } bool isVbusInsertIrq() { operations.push_back("isVbusInsertIrq"); return insertIrq; }
    bool isPekeyShortPressIrq() { operations.push_back("isPekeyShortPressIrq"); return shortPressIrq; }
    bool isPekeyLongPressIrq() { operations.push_back("isPekeyLongPressIrq"); return longPressIrq; } bool isDropWarningLevel2Irq() { operations.push_back("isDropWarningLevel2Irq"); return criticalIrq; }
    bool isDropWarningLevel1Irq() { operations.push_back("isDropWarningLevel1Irq"); return lowIrq; }
    bool isBatteryConnect() { operations.push_back("isBatteryConnect"); return batteryConnected; }
    uint8_t getLowBatWarnThreshold() { operations.push_back("getLowBatWarnThreshold"); return lowWarnNibble; }
    uint8_t getLowBatShutdownThreshold() { operations.push_back("getLowBatShutdownThreshold"); return criticalPercent; }
    bool isVbusIn() { operations.push_back("isVbusIn"); return vbusIn; }
    int getBatteryPercent() { operations.push_back("getBatteryPercent"); return batteryPercent; }
    uint16_t getBattVoltage() { operations.push_back("getBattVoltage"); return batteryMv; }
    bool isCharging() { operations.push_back("isCharging"); return chargeEnabled && vbusIn; }
    void shutdown() { operations.push_back("shutdown");
        g_powerEvents.push_back("PMU.shutdown");
        shutdownCalls++;
        if (onShutdown) onShutdown();
        if (!failShutdown) throw PoweredOff{};  // successful hardware power-off never resumes
    }
};
// GPS UART: tests append NMEA/UBX bytes to rx and inspect what the sketch
// sends in tx. loop() advances time through its explicit vTaskDelay, like
// the scheduler; checking an empty UART itself takes no simulated time.
struct HardwareSerial {
    std::string rx, tx;
    size_t rxPos = 0;
    std::function<void(HardwareSerial&)> onWrite;
    std::function<void(HardwareSerial&)> onPoll;
    std::function<void(const uint8_t*, size_t)> onTxBytes;
    HardwareSerial(int) {}
    int baud = 0, rxPin = -1, txPin = -1;
    int rxBufferSize = 256;
    void setRxBufferSize(int size) { rxBufferSize = size; }
    void begin(int b, int, int rx, int tx) { baud = b; rxPin = rx; txPin = tx; }
    int available() {
        if (rxPos >= rx.size()) {
            if (g_disableStubHistory || onPoll) { rx.clear(); rxPos = 0; }
            if (onPoll) onPoll(*this);
        }
        if (rxPos >= rx.size()) return 0;
        return (int)(rx.size() - rxPos);
    }
    int read() { return rxPos < rx.size() ? (uint8_t)rx[rxPos++] : -1; }
    size_t write(uint8_t c) {
        if (!g_disableStubHistory) tx.push_back((char)c);
        if (onTxBytes) onTxBytes(&c, 1);
        if (onWrite) onWrite(*this);
        return 1;
    }
    size_t write(const uint8_t* b, size_t n) {
        if (!g_disableStubHistory) tx.append((const char*)b, n);
        if (onTxBytes) onTxBytes(b, n);
        if (onWrite) onWrite(*this);
        return n;
    }
};
#define SERIAL_8N1 0
#define WL_CONNECTED 3
#define WIFI_STA 1
#define WIFI_OFF 0
struct WiFiStub {
    std::vector<std::string> scanSsids;
    int scanError = 0, scans = 0, scanDeletes = 0, joins = 0, disconnects = 0;
    int connectionStatus = 0, currentMode = WIFI_OFF, readsAfterDelete = 0;
    int disconnectStatus = -1;  // optionally change status when the radio is shut down
    uint32_t scanDurationMs = 0;
    bool scanResultsAvailable = false;
    std::function<int(WiFiStub&)> onScan;
    std::function<void(WiFiStub&, const char*, const char*)> onBegin;
    std::function<int(WiFiStub&)> onStatus;
    std::function<void(WiFiStub&)> onDisconnect;
    int scanNetworks(bool, bool, bool, int) {
        scans++; scanResultsAvailable = true;
        if (onScan) return onScan(*this);
        g_millis += scanDurationMs;
        return scanError < 0 ? scanError : (int)scanSsids.size();
    }
    void scanDelete() { scanDeletes++; scanResultsAvailable = false; }
    String SSID(int i) {
        if (!scanResultsAvailable) readsAfterDelete++;
        return String(scanSsids.at(i));
    }
    const uint8_t* BSSID(int) {
        if (!scanResultsAvailable) readsAfterDelete++;
        static uint8_t b[6]; return b;
    }
    void mode(int m) { currentMode = m; } void setAutoReconnect(bool) {}
    void begin(const char* s, const char* p, int = 0, const uint8_t* = nullptr, bool = false) {
        joins++; if (onBegin) onBegin(*this, s, p);
    }
    int status() { return onStatus ? onStatus(*this) : connectionStatus; }
    void disconnect(bool) {
        disconnects++;
        if (onDisconnect) onDisconnect(*this);
        if (disconnectStatus >= 0) connectionStatus = disconnectStatus;
    }
};
extern WiFiStub WiFi;
// A real restart never returns. Unwind setup() so a test can inspect what
// happened before the reset, without continuing into storage or tasks.
struct Restarted {};
inline int g_restarts = 0;
inline std::function<void()> g_restartHook;
struct ESPStub { void restart() { g_restarts++; if (g_restartHook) g_restartHook(); throw Restarted{}; } };
inline ESPStub ESP;
inline uint32_t g_httpConnectMs = 0, g_httpWriteMs = 0, g_httpHeaderMs = 0, g_httpByteMs = 0;
inline StubHistory<uint32_t> g_httpConnectTimeouts, g_httpReadTimeouts;
struct WiFiClient : Stream {
    std::string response; size_t position = 0;
    uint32_t timeout = 5000, nextByte = 0; bool open = true;
    virtual int connect(const char*, uint16_t, int32_t budget) {
        g_httpConnectTimeouts.push_back(budget);
        g_millis += std::min(g_httpConnectMs, uint32_t(budget));
        return g_httpConnectMs < uint32_t(budget);
    }
    void setTimeout(uint32_t ms) { timeout = ms; }
    virtual uint8_t connected() { return open; }
    virtual void stop() { open = false; }
    int available() override { return position < response.size() && int32_t(g_millis - nextByte) >= 0 ? 1 : 0; }
    int read() override {
        if (!available()) return -1;
        nextByte = g_millis + g_httpByteMs; return uint8_t(response[position++]);
    }
    virtual int read(uint8_t* out, size_t size) {
        if (!size || !available()) return 0;
        *out = read();
        return 1;
    }
    int peek() override { return available() ? uint8_t(response[position]) : -1; }
    size_t write(uint8_t) override { return 1; }
    virtual size_t write(const uint8_t*, size_t size) {
        g_millis += std::min(g_httpWriteMs, timeout);
        return g_httpWriteMs < timeout ? size : 0;
    }
};
// HTTP: the response code is set by the test; each request's body is read
// through the sketch's stream exactly as HTTPClient would, and recorded.
// g_httpHook, if set, runs once the request starts, standing in for the
// other core acting mid-upload. As in the real client, a stream that ends
// early (available() < 0) fails the request with SEND_PAYLOAD_FAILED.
inline int g_httpCode = 200;
inline int g_httpRequests = 0;
inline std::string g_httpLastBody;
inline StubHistory<std::string> g_httpBodies;
inline void (*g_httpHook)() = nullptr;
inline std::function<void()> g_httpResponseHook;
inline std::function<void()> g_httpTripReplyByteHook;
inline std::string g_httpResponse;
inline bool g_httpAutoAck = true;
inline int g_httpDeclaredSize = -2;
inline StubHistory<std::string> g_httpUrls;
inline StubHistory<std::map<std::string, std::string>> g_httpHeaders;
struct HTTPClient;
struct HttpTransport {
    virtual ~HttpTransport() = default;
    virtual int sendRequest(HTTPClient& http, const char* method, Stream* body, size_t size) = 0;
    virtual int getSize(HTTPClient& http) = 0;
    virtual void end(HTTPClient& http) = 0;
};
inline HttpTransport* g_httpTransport = nullptr;
struct HTTPClient {
    WiFiClient* client = nullptr; std::string url;
    uint32_t connectTimeout = 5000, readTimeout = 5000;
    bool reuse = true;
    int responseSize = -1;
    std::map<std::string, std::string> headers;
    void begin(WiFiClient& c, const String& u) { client = &c; url = u.c_str(); headers.clear(); responseSize = -1; }
    void addHeader(const char* key, const String& value) { headers[key] = value.c_str(); }
    void setReuse(bool v) { reuse = v; }
    void setConnectTimeout(uint32_t ms) { connectTimeout = ms; }
    void setTimeout(uint16_t ms) { readTimeout = ms; g_httpReadTimeouts.push_back(ms); }
    int getSize() {
        if (g_httpTransport) return g_httpTransport->getSize(*this);
        return g_httpDeclaredSize == -2 ? int(client->response.size()) : g_httpDeclaredSize;
    }
    WiFiClient* getStreamPtr() { return client; }
    int sendRequest(const char* method, Stream* s, size_t size) {
        if (g_httpTransport) return g_httpTransport->sendRequest(*this, method, s, size);
        g_httpRequests++;
        g_httpLastBody.clear();
        bool events = url.find("/v1/device-events") != std::string::npos;
        if (!client->connect("test.invalid", 8090, connectTimeout)) return -1;
        if (!events) client->setTimeout(readTimeout);
        if (g_httpHook) g_httpHook();
        char buf[1436];
        // Match core 3.3.11: the final available() follows the last socket
        // write even when the specified body length has been consumed.
        while (s->available() > -1 && g_httpLastBody.size() < size) {
            if (s->available() <= 0) break;
            size_t want = std::min(sizeof buf, size - g_httpLastBody.size());
            size_t n = s->readBytes(buf, want);
            if (n == 0) break;
            g_httpLastBody.append(buf, n);
            if (!events && client->write(reinterpret_cast<const uint8_t*>(buf), n) != n) return -3;
        }
        g_httpBodies.push_back(g_httpLastBody);
        g_httpUrls.push_back(url); g_httpHeaders.push_back(headers);
        if (g_httpLastBody.size() != size) return -3;   // HTTPC_ERROR_SEND_PAYLOAD_FAILED
        if (!events) {
            if (g_httpTripReplyByteHook) {
                // Model a header line dripping bytes without an inactivity
                // timeout. Each iteration represents Stream::timedRead().
                client->response = "X-Test: slow";
                client->position = 0;
                client->nextByte = g_millis;
                if (client->available() > 0) {
                    do {
                        g_httpTripReplyByteHook();
                        g_millis += g_httpByteMs;
                    } while (client->read() >= 0);
                }
                if (!client->connected()) return -11;
            }
            g_millis += std::min(g_httpHeaderMs, readTimeout);
            return g_httpHeaderMs > readTimeout ? -11 : g_httpCode;
        }
        if (events) {
            if (client->write(reinterpret_cast<const uint8_t*>(g_httpLastBody.data()), size) != size) return -3;
            uint32_t headerStart = g_millis;
            while (g_millis - headerStart < g_httpHeaderMs && client->connected()) g_millis++;
            if (!client->connected()) return -1;
            if (g_httpResponseHook) g_httpResponseHook();
            client->response = g_httpResponse;
            if (g_httpAutoAck) {
                client->response = "{\"accepted\":[";
                size_t pos = g_httpLastBody.find("\"events\":[") + 10; bool comma = false;
                while ((pos = g_httpLastBody.find("\"boot_id\":\"", pos)) != std::string::npos) {
                    std::string boot = g_httpLastBody.substr(pos + 11, 32);
                    size_t seq = g_httpLastBody.find("\"sequence\":", pos) + 11, end = seq;
                    while (g_httpLastBody[end] >= '0' && g_httpLastBody[end] <= '9') ++end;
                    client->response += std::string(comma ? "," : "") + "{\"boot_id\":\"" + boot +
                        "\",\"sequence\":" + g_httpLastBody.substr(seq, end - seq) + "}";
                    comma = true; pos = end;
                }
                client->response += "]}";
            }
            client->position = 0; client->nextByte = g_millis + g_httpByteMs;
        }
        return g_httpCode;
    }
    void end() { if (g_httpTransport) g_httpTransport->end(*this); }
};

// Test-process runtime selection; never included in the device firmware.
inline bool hostDebugMode() { const char* mode = std::getenv("HOST_DEBUG"); return mode && std::strcmp(mode, "1") == 0; }
