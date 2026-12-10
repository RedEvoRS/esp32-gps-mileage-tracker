#pragma once
#include "arduino_stub.h"
#include "persistence.h"
#include "protocol.h"
#include "scheduler.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace emu {

struct BoardConfig {
    std::filesystem::path stateDir;
    std::string deviceId = "emu-01";
    std::string wifiSsid = "emu-wifi";
    std::string wifiPassword = "emu-password";
    std::string serverHost = "127.0.0.1";
    int serverPort = 8090;
    std::string authToken = "emu-token";
    std::string allowRemoteHost;
    std::string resetReason = "power_on"; // power_on | sw | wdt
    int64_t bootUtcMs = 1776177000000LL;
    uint64_t randomSeed = 0;
    bool hasSeed = false;
    double speed = 1.0;
    uint32_t uploadBps = 50000;
    bool usbOn = true;
    int batteryPct = 85;
    uint16_t batteryMv = 4020;
    float dieC = 30.0f;
    float airC = 22.0f;
    bool cardIn = true;
    bool wifiOn = true;
    bool wifiJoinOk = true;
    bool antennaOn = true;
    bool sntpOn = true;
    bool psramFail = false;
    bool sdCorruptFat = false;
    bool hangStartup = false;
    uint64_t sdCapacity = 1024ULL * 1024 * 1024;      // 1 GiB default
    uint64_t flashCapacity = 6528ULL * 1024;          // 6.375 MiB (matches partitions.csv)
};

class Hardware {
public:
    void init(const BoardConfig& cfg, XPowersAXP2101& pmu, HardwareSerial& gpsSerial,
              Scheduler& scheduler, ProtocolIO& protocol);

    void handleCommand(const Command& cmd);
    std::string stateFieldsJson() const;

    bool antennaOn() const { return antennaOn_; }

private:
    void firePmuIrq(uint32_t mask);
    bool pmuIrqPinLow() const;
    void setUsb(bool on);
    void setBattery(int pct, int mv);
    void setTemp(float dieC, float airC);
    void setCard(bool in);
    void loadRtcState();
    void saveRtcState() const;

    XPowersAXP2101* pmu_ = nullptr;
    HardwareSerial* gpsSerial_ = nullptr;
    Scheduler* scheduler_ = nullptr;
    ProtocolIO* protocol_ = nullptr;

    std::unique_ptr<FolderDiskBackend> sdBackend_;
    std::unique_ptr<FolderDiskBackend> flashBackend_;
    std::unique_ptr<FileNvsBackend> nvsBackend_;
    std::filesystem::path rtcFile_;

    // World & hardware state
    bool bootPinLow_ = false;
    bool cardIn_ = true;
    bool wifiOn_ = true;
    bool wifiJoinOk_ = true;
    bool wifiConnecting_ = false;
    uint32_t wifiJoinStartMs_ = 0;
    bool antennaOn_ = true;
    bool sntpOn_ = true;
    bool oledPresent_ = true;
    bool bmePresent_ = true;
    bool rtcPresent_ = true;
    bool hangStartup_ = false;
    float airC_ = 22.0f;
    uint8_t bmeReg_ = 0;

    // PCF8563 RTC state
    uint8_t rtcReg_ = 0;
    uint8_t rtcControl1_ = 0;
    bool rtcValid_ = false;
    int64_t rtcOffsetSec_ = 0;
    std::string wifiSsid_;
};

} // namespace emu
