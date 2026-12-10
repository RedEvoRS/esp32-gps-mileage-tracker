#include "hardware.h"
#include "devices.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>

namespace emu {

namespace {

bool isLeap(unsigned y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); }
unsigned monthDays(unsigned y, unsigned m) {
    static constexpr unsigned kD[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return (m >= 1 && m <= 12) ? kD[m - 1] + (m == 2 && isLeap(y) ? 1u : 0u) : 0u;
}
uint8_t toBcd(unsigned v) { return static_cast<uint8_t>((v / 10) * 16 + v % 10); }
bool fromBcd(uint8_t v, unsigned& o) {
    if ((v & 15) > 9 || (v >> 4) > 9) return false;
    o = (v >> 4) * 10 + (v & 15);
    return true;
}

void encodePcf8563(int64_t utcSec, uint8_t r[7], bool valid) {
    uint64_t s = utcSec < 0 ? 0 : static_cast<uint64_t>(utcSec);
    uint64_t days = s / 86400;
    unsigned y = 1970, m = 1;
    while (days >= (isLeap(y) ? 366u : 365u)) { days -= isLeap(y) ? 366u : 365u; ++y; }
    while (days >= monthDays(y, m)) { days -= monthDays(y, m); ++m; }
    r[0] = toBcd(static_cast<unsigned>(s % 60)) | (valid ? 0 : 0x80);
    r[1] = toBcd(static_cast<unsigned>((s / 60) % 60));
    r[2] = toBcd(static_cast<unsigned>((s / 3600) % 24));
    r[3] = toBcd(static_cast<unsigned>(days) + 1);
    r[4] = static_cast<uint8_t>((s / 86400 + 4) % 7);
    r[5] = toBcd(m) | (y < 2000 ? 0x80 : 0);
    r[6] = toBcd(y % 100);
}

bool decodePcf8563(const uint8_t r[7], int64_t& utcSec) {
    unsigned sec = 0, mn = 0, hr = 0, day = 0, mon = 0, yr = 0;
    if (!fromBcd(r[0] & 0x7F, sec) || !fromBcd(r[1] & 0x7F, mn) || !fromBcd(r[2] & 0x3F, hr) ||
        !fromBcd(r[3] & 0x3F, day) || !fromBcd(r[5] & 0x1F, mon) || !fromBcd(r[6], yr)) return false;
    unsigned y = (r[5] & 0x80 ? 1900u : 2000u) + yr;
    if (sec > 59 || mn > 59 || hr > 23 || mon < 1 || mon > 12 || day < 1 || day > monthDays(y, mon)) return false;
    int64_t d = 0;
    for (unsigned k = 1970; k < y; ++k) d += isLeap(k) ? 366 : 365;
    for (unsigned k = 1; k < mon; ++k) d += monthDays(y, k);
    utcSec = (d + day - 1) * 86400LL + hr * 3600LL + mn * 60LL + sec;
    return true;
}

static constexpr uint16_t kBmeT1 = 27504;
static constexpr int16_t kBmeT2 = 26435, kBmeT3 = 0;

uint32_t encodeBme280Raw(float tempC) {
    int64_t tFine = (static_cast<int64_t>(std::llround(tempC * 100.0f)) * 256) / 5;
    int64_t raw = ((tFine * 2048) / kBmeT2 + static_cast<int64_t>(kBmeT1) * 2) * 8;
    raw = std::clamp<int64_t>(raw, 0, 0xFFFFF);
    return static_cast<uint32_t>(raw == 0x80000 ? 0x80001 : raw);
}

uint16_t mvFromPct(int pct) { return static_cast<uint16_t>(3300 + std::clamp(pct, 0, 100) * 8); }

Hardware* g_hw = nullptr;
} // namespace

void Hardware::init(const BoardConfig& cfg, XPowersAXP2101& pmu, HardwareSerial& gpsSerial,
                    Scheduler& scheduler, ProtocolIO& protocol) {
    g_hw = this;
    pmu_ = &pmu; gpsSerial_ = &gpsSerial; scheduler_ = &scheduler; protocol_ = &protocol;
    wifiSsid_ = cfg.wifiSsid; cardIn_ = cfg.cardIn; wifiOn_ = cfg.wifiOn;
    wifiJoinOk_ = cfg.wifiJoinOk; antennaOn_ = cfg.antennaOn; sntpOn_ = cfg.sntpOn;
    airC_ = cfg.airC; hangStartup_ = cfg.hangStartup;
    rtcFile_ = cfg.stateDir / "rtc.txt";

    g_disableStubHistory = true;

    uint64_t seed = cfg.randomSeed;
    if (!cfg.hasSeed) {
        std::random_device rd;
        seed = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    }
    auto rng = std::make_shared<std::mt19937_64>(seed);
    g_fillRandomHook = [rng](void* out, size_t n) {
        auto* p = static_cast<uint8_t*>(out);
        for (size_t i = 0; i < n; ++i) p[i] = static_cast<uint8_t>((*rng)() & 0xFF);
    };

    g_resetReason = cfg.resetReason == "sw" ? ESP_RST_SW :
                    cfg.resetReason == "wdt" ? ESP_RST_TASK_WDT : ESP_RST_POWERON;
    g_psramAvailable = true;
    g_psramAllocationFails = cfg.psramFail;

    Serial.quiet = true;
    Serial.onWrite = [this](const std::string& bytes) {
        protocol_->appendSerial(scheduler_->monoMs(), scheduler_->worldUtcMs(), bytes);
    };

    nvsBackend_ = std::make_unique<FileNvsBackend>(cfg.stateDir / "nvs.txt");
    g_nvsBackend = nvsBackend_.get();

    sdBackend_ = std::make_unique<FolderDiskBackend>(cfg.stateDir / "sd");
    flashBackend_ = std::make_unique<FolderDiskBackend>(
        cfg.stateDir / "littlefs", cfg.stateDir / "flash_formatted");

    g_sdDisk = FakeDisk();
    g_sdDisk.mounted = false; g_sdDisk.renameOverwrites = false;
    g_sdDisk.capacity = static_cast<size_t>(cfg.sdCapacity);
    g_sdDisk.hooks = sdBackend_.get();
    SD.cardPresent = cardIn_; SD.corruptFat = cfg.sdCorruptFat;
    g_sdDisk.onMount = []() {
        if (!g_hw) return;
        if (g_hw->hangStartup_) for (;;) vTaskDelay(1000);
        if (SD.cardPresent) g_hw->sdBackend_->loadInto(SD);
    };

    g_disk = FakeDisk();
    g_disk.mounted = false; g_disk.renameOverwrites = true;
    g_disk.capacity = static_cast<size_t>(cfg.flashCapacity);
    g_disk.hooks = flashBackend_.get();
    g_partition = PartitionStub();
    g_partition.partition.size = 65536;
    if (flashBackend_->isFormatted()) {
        g_disk.failMount = false;
        g_partition.bytes.assign(g_partition.partition.size, 0x00);
        flashBackend_->loadInto(LittleFS);
    } else {
        g_disk.failMount = true;
        g_partition.bytes.assign(g_partition.partition.size, 0xFF);
    }
    g_disk.onMount = []() { if (g_hw && !g_disk.failMount) g_hw->flashBackend_->loadInto(LittleFS); };

    // PMU cold power-on defaults: ALDO3 on, BLDO1 on at 1.8 V, charger on.
    *pmu_ = XPowersAXP2101();
    pmu_->aldo3 = true; pmu_->aldo1 = true; pmu_->aldo1Mv = 1800;
    pmu_->aldo4 = false; pmu_->aldo4Mv = 1800;
    pmu_->bldo1 = true; pmu_->bldo1Mv = 1800;
    pmu_->vbackup = true; pmu_->chgVol = 3; pmu_->chargeEnabled = true;
    pmu_->vbusIn = cfg.usbOn; pmu_->vbusNotIn = !cfg.usbOn;
    pmu_->batteryConnected = true; pmu_->batteryPercent = cfg.batteryPct;
    pmu_->batteryMv = cfg.batteryMv; pmu_->dieC = cfg.dieC;

    pmu_->onRegisterRead = [this](uint8_t reg) {
        if (reg == XPOWERS_AXP2101_STATUS2) {
            pmu_->registerReadOverride[XPOWERS_AXP2101_STATUS2] =
                (pmu_->vbusNotIn ? 0x08 : 0) | ((pmu_->chargeEnabled && pmu_->vbusIn) ? 0x22 : 0x05);
        }
    };
    pmu_->onShutdown = []() {
        if (g_hw && g_hw->pmu_ && !g_hw->pmu_->failShutdown) g_hw->scheduler_->exitBoard("off", 10);
    };
    g_restartHook = [this]() { scheduler_->exitBoard("sw_restart", 11); };

    g_digitalReadHook = [this](int pin) -> int {
        if (pin == 40) return pmuIrqPinLow() ? LOW : HIGH;
        if (pin == 0) return bootPinLow_ ? LOW : HIGH;
        return HIGH;
    };

    Wire = TwoWire();
    Wire.devices[0x3C] = {
        [this](TwoWire& w, bool) -> uint8_t {
            if (!oledPresent_ || !pmu_->aldo1 || !w.started) return 2;
            writeOledI2c(w.tx.empty() ? nullptr : w.tx.data(), w.tx.size());
            return 0;
        }, nullptr
    };
    Wire.devices[0x77] = {
        [this](TwoWire& w, bool) -> uint8_t {
            if (!bmePresent_ || !pmu_->aldo1 || !w.started) return 2;
            if (!w.tx.empty()) bmeReg_ = w.tx[0];
            return 0;
        },
        [this](TwoWire& w, size_t n) -> size_t {
            if (!bmePresent_ || !pmu_->aldo1 || !w.started) return 0;
            w.rx.clear();
            if (bmeReg_ == 0xD0 && n >= 1) w.rx.push_back(0x60);
            else if (bmeReg_ == 0xF3 && n >= 1) w.rx.push_back(0x00);
            else if (bmeReg_ == 0x88 && n >= 6) {
                uint8_t cal[6] = {
                    uint8_t(kBmeT1 & 0xFF), uint8_t(kBmeT1 >> 8),
                    uint8_t(uint16_t(kBmeT2) & 0xFF), uint8_t(uint16_t(kBmeT2) >> 8),
                    uint8_t(uint16_t(kBmeT3) & 0xFF), uint8_t(uint16_t(kBmeT3) >> 8)
                };
                w.rx.assign(cal, cal + 6);
            } else if (bmeReg_ == 0xFA && n >= 3) {
                uint32_t raw = encodeBme280Raw(airC_);
                w.rx = { uint8_t((raw >> 12) & 0xFF), uint8_t((raw >> 4) & 0xFF), uint8_t((raw & 0x0F) << 4) };
            } else w.rx.assign(n, 0);
            return w.rx.size();
        }
    };

    loadRtcState();
    Wire1 = TwoWire();
    Wire1.devices[0x51] = {
        [this](TwoWire& w, bool) -> uint8_t {
            if (!rtcPresent_ || !w.started) return 2;
            if (w.tx.empty()) return 0;
            rtcReg_ = w.tx[0];
            if (rtcReg_ == 0x00 && w.tx.size() >= 2) { rtcControl1_ = w.tx[1]; saveRtcState(); }
            else if (rtcReg_ == 0x02 && w.tx.size() >= 8) {
                int64_t sec = 0;
                rtcValid_ = (w.tx[1] & 0x80) == 0 && decodePcf8563(w.tx.data() + 1, sec);
                if (rtcValid_) rtcOffsetSec_ = sec - (scheduler_->worldUtcMs() / 1000);
                saveRtcState();
            }
            return 0;
        },
        [this](TwoWire& w, size_t n) -> size_t {
            if (!rtcPresent_ || !w.started) return 0;
            w.rx.clear();
            uint8_t regs[7];
            encodePcf8563((scheduler_->worldUtcMs() / 1000) + rtcOffsetSec_, regs, rtcValid_);
            for (size_t i = 0; i < n; ++i) {
                uint8_t r = static_cast<uint8_t>(rtcReg_ + i);
                w.rx.push_back(r == 0 ? rtcControl1_ : (r >= 2 && r <= 8) ? regs[r - 2] : 0);
            }
            return w.rx.size();
        }
    };

    gpsSerial_->onPoll = [this](HardwareSerial& ser) {
        if (!pmu_->aldo4 || pmu_->aldo4Mv != 3300) return;
        uint8_t buf[256];
        size_t n = readGpsToFirmware(buf, sizeof buf, scheduler_->clock());
        if (n > 0) ser.rx.append(reinterpret_cast<const char*>(buf), n);
    };
    gpsSerial_->onTxBytes = [this](const uint8_t* data, size_t size) {
        if (pmu_->aldo4 && pmu_->aldo4Mv == 3300) writeGpsFromFirmware(data, size, scheduler_->clock());
    };

    WiFi = WiFiStub();
    WiFi.onScan = [this](WiFiStub& w) -> int {
        vTaskDelay(300);
        w.scanSsids.clear();
        if (wifiOn_) w.scanSsids.push_back(wifiSsid_);
        return static_cast<int>(w.scanSsids.size());
    };
    WiFi.onBegin = [this](WiFiStub& w, const char*, const char*) {
        w.connectionStatus = 0; wifiConnecting_ = true; wifiJoinStartMs_ = millis();
    };
    WiFi.onStatus = [this](WiFiStub& w) -> int {
        if (wifiConnecting_ && wifiOn_ && wifiJoinOk_ && uint32_t(millis() - wifiJoinStartMs_) >= 500) {
            w.connectionStatus = WL_CONNECTED; wifiConnecting_ = false;
        }
        return w.connectionStatus;
    };
    WiFi.onDisconnect = [this](WiFiStub& w) { wifiConnecting_ = false; w.connectionStatus = 0; };

    g_epochBaseMs = 0;
    g_sntpCompleteAfterPolls = -1;
    g_configTimeHook = [this](const char*, const char*) {
        g_sntpCompleteAfterPolls = (sntpOn_ && wifiOn_ && wifiJoinOk_) ? 2 : -1;
    };
    g_sntpPollHook = []() {
        if (g_hw) g_sntpEpochMs = static_cast<uint64_t>(g_hw->scheduler_->worldUtcMs());
    };
}

void Hardware::loadRtcState() {
    rtcValid_ = false; rtcControl1_ = 0; rtcOffsetSec_ = 0;
    std::ifstream in(rtcFile_);
    std::string k;
    while (in >> k) {
        if (k == "valid") { int v = 0; in >> v; rtcValid_ = (v != 0); }
        else if (k == "control1") { unsigned v = 0; in >> v; rtcControl1_ = static_cast<uint8_t>(v); }
        else if (k == "offset_sec") { long long v = 0; in >> v; rtcOffsetSec_ = static_cast<int64_t>(v); }
    }
}

void Hardware::saveRtcState() const {
    std::error_code ec;
    std::filesystem::create_directories(rtcFile_.parent_path(), ec);
    std::ofstream out(rtcFile_, std::ios::trunc);
    if (out) out << "valid " << (rtcValid_ ? 1 : 0) << "\ncontrol1 " << unsigned(rtcControl1_)
                 << "\noffset_sec " << static_cast<long long>(rtcOffsetSec_) << "\n";
}

bool Hardware::pmuIrqPinLow() const {
    if (!pmu_) return false;
    uint32_t a = (pmu_->lowIrq ? XPOWERS_AXP2101_WARNING_LEVEL1_IRQ : 0) |
                 (pmu_->criticalIrq ? XPOWERS_AXP2101_WARNING_LEVEL2_IRQ : 0) |
                 (pmu_->removeIrq ? XPOWERS_AXP2101_VBUS_REMOVE_IRQ : 0) |
                 (pmu_->insertIrq ? XPOWERS_AXP2101_VBUS_INSERT_IRQ : 0) |
                 (pmu_->longPressIrq ? XPOWERS_AXP2101_PKEY_LONG_IRQ : 0) |
                 (pmu_->shortPressIrq ? XPOWERS_AXP2101_PKEY_SHORT_IRQ : 0);
    return (a & pmu_->enabledIrqs) != 0;
}

void Hardware::firePmuIrq(uint32_t mask) {
    if (pmu_ && (pmu_->enabledIrqs & mask) != 0) triggerInterrupt(40);
}

void Hardware::setUsb(bool on) {
    bool prev = pmu_->vbusIn;
    pmu_->vbusIn = on; pmu_->vbusNotIn = !on;
    if (prev != on) {
        if (on) { pmu_->insertIrq = true; firePmuIrq(XPOWERS_AXP2101_VBUS_INSERT_IRQ); }
        else { pmu_->removeIrq = true; firePmuIrq(XPOWERS_AXP2101_VBUS_REMOVE_IRQ); }
    }
}

void Hardware::setBattery(int pct, int mv) {
    pmu_->batteryPercent = std::clamp(pct, 0, 100);
    pmu_->batteryMv = mv > 0 ? static_cast<uint16_t>(mv) : mvFromPct(pmu_->batteryPercent);
    unsigned lowThr = (pmu_->lowWarnNibble & 0x0F) + 5, critThr = pmu_->criticalPercent & 0x0F;
    if (unsigned(pmu_->batteryPercent) <= critThr) { pmu_->criticalIrq = true; firePmuIrq(XPOWERS_AXP2101_WARNING_LEVEL2_IRQ); }
    else if (unsigned(pmu_->batteryPercent) <= lowThr) { pmu_->lowIrq = true; firePmuIrq(XPOWERS_AXP2101_WARNING_LEVEL1_IRQ); }
}

void Hardware::setTemp(float dieC, float airC) { pmu_->dieC = dieC; airC_ = airC; }

void Hardware::setCard(bool in) {
    cardIn_ = in; SD.cardPresent = in;
    g_sdDisk.readsFail = !in; g_sdDisk.writesFail = !in;
}

std::string Hardware::stateFieldsJson() const {
    char buf[384];
    std::snprintf(buf, sizeof buf,
                  "\"usb\":%s,\"battery_pct\":%d,\"battery_mv\":%u,\"charging\":%s,"
                  "\"die_c\":%.1f,\"air_c\":%.1f,\"card\":%s,\"wifi\":%s,"
                  "\"antenna\":%s,\"sntp\":%s,\"speed\":%.3f",
                  pmu_->vbusIn ? "true" : "false", pmu_->batteryPercent, unsigned(pmu_->batteryMv),
                  pmu_->isCharging() ? "true" : "false", double(pmu_->dieC), double(airC_),
                  cardIn_ ? "true" : "false", wifiOn_ ? "true" : "false",
                  antennaOn_ ? "true" : "false", sntpOn_ ? "true" : "false", scheduler_->speed());
    return buf;
}

void Hardware::handleCommand(const Command& cmd) {
    const auto& c = cmd.cmd;
    if (c == "usb") setUsb(cmd.flag("on", true));
    else if (c == "power") {
        bool lng = cmd.str("press", "short") == "long";
        if (lng) { pmu_->longPressIrq = true; firePmuIrq(XPOWERS_AXP2101_PKEY_LONG_IRQ); }
        else { pmu_->shortPressIrq = true; firePmuIrq(XPOWERS_AXP2101_PKEY_SHORT_IRQ); }
    } else if (c == "boot_power") {
        bootPinLow_ = true;
        uint64_t now = scheduler_->monoMs();
        scheduler_->scheduleAt(now + 60, [this]() { pmu_->shortPressIrq = true; firePmuIrq(XPOWERS_AXP2101_PKEY_SHORT_IRQ); });
        scheduler_->scheduleAt(now + 120, [this]() { bootPinLow_ = false; });
    } else if (c == "card") setCard(cmd.flag("in", true));
    else if (c == "wifi") {
        wifiOn_ = cmd.flag("on", wifiOn_);
        if (cmd.has("join_ok")) wifiJoinOk_ = cmd.flag("join_ok", true);
        if (!wifiOn_) { wifiConnecting_ = false; WiFi.connectionStatus = 0; }
    } else if (c == "antenna") antennaOn_ = cmd.flag("on", true);
    else if (c == "battery") setBattery(int(cmd.i64("pct", pmu_->batteryPercent)), cmd.has("mv") ? int(cmd.i64("mv", 0)) : 0);
    else if (c == "temp") setTemp(cmd.has("die_c") ? float(cmd.num("die_c", pmu_->dieC)) : pmu_->dieC,
                                  cmd.has("air_c") ? float(cmd.num("air_c", airC_)) : airC_);
    else if (c == "sd_fault") {
        if (cmd.has("corrupt_fat")) SD.corruptFat = cmd.flag("corrupt_fat", false);
        if (cmd.has("write_fail")) g_sdDisk.writesFail = cmd.flag("write_fail", false);
        if (cmd.has("read_fail")) g_sdDisk.readsFail = cmd.flag("read_fail", false);
    } else if (c == "flash_fault") {
        if (cmd.has("write_fail")) g_disk.writesFail = cmd.flag("write_fail", false);
    } else if (c == "sntp") sntpOn_ = cmd.flag("on", true);
    else if (c == "speed") scheduler_->setSpeed(cmd.str("value", "1") == "max" ? 0.0 : cmd.num("value", 1.0));
    else if (c == "hang") {
        if (cmd.str("target", "loop") == "startup") hangStartup_ = true;
        else scheduler_->requestLoopHang();
    } else if (c == "status") protocol_->emitState(scheduler_->monoMs(), scheduler_->worldUtcMs(), stateFieldsJson());
    else if (c == "quit") scheduler_->exitBoard("quit", 0);
}

} // namespace emu
