// Stage 4 virtual board entry point: includes the isolated copy of
// 04_trip_logger.ino and wires Phase 0 stub hooks to the virtual board.
#include "arduino_stub.h"
#include "devices.h"
#include "hardware.h"
#include "http_client.h"
#include "persistence.h"
#include "protocol.h"
#include "scheduler.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

uint32_t g_millis = 0;
uint64_t g_epochBaseMs = 0;
SerialStub Serial;
FakeDisk g_disk;
LittleFSStub LittleFS;
int g_lockDepth = 0;
TwoWire Wire, Wire1;
WiFiStub WiFi;

namespace emu {
static BoardConfig g_cfg;
const char* wifiSsid() { return g_cfg.wifiSsid.c_str(); }
const char* wifiPassword() { return g_cfg.wifiPassword.c_str(); }
const char* serverHost() { return g_cfg.serverHost.c_str(); }
int serverPort() { return g_cfg.serverPort; }
const char* authToken() { return g_cfg.authToken.c_str(); }
const char* deviceId() { return g_cfg.deviceId.c_str(); }
} // namespace emu

#include "04_trip_logger.ino"

namespace {

bool parseBool(const char* v) { return std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0; }

bool parseArgs(int argc, char** argv, emu::BoardConfig& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&]() -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "Missing value for %s\n", a.c_str()); return nullptr; }
            return argv[++i];
        };
        if (a == "--psram-fail") cfg.psramFail = true;
        else if (a == "--sd-corrupt-fat") cfg.sdCorruptFat = true;
        else if (a == "--hang-startup") cfg.hangStartup = true;
        else {
            const char* v = need();
            if (!v) return false;
            if (a == "--state-dir") cfg.stateDir = v;
            else if (a == "--device-id") cfg.deviceId = v;
            else if (a == "--wifi-ssid") cfg.wifiSsid = v;
            else if (a == "--host") cfg.serverHost = v;
            else if (a == "--port") cfg.serverPort = std::atoi(v);
            else if (a == "--token") cfg.authToken = v;
            else if (a == "--allow-remote") cfg.allowRemoteHost = v;
            else if (a == "--reset-reason") cfg.resetReason = v;
            else if (a == "--boot-utc-ms") cfg.bootUtcMs = std::strtoll(v, nullptr, 10);
            else if (a == "--seed") { cfg.randomSeed = std::strtoull(v, nullptr, 10); cfg.hasSeed = true; }
            else if (a == "--speed") cfg.speed = std::strcmp(v, "max") == 0 ? 0.0 : std::strtod(v, nullptr);
            else if (a == "--upload-bps") cfg.uploadBps = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
            else if (a == "--usb") cfg.usbOn = parseBool(v);
            else if (a == "--battery-pct") cfg.batteryPct = std::atoi(v);
            else if (a == "--battery-mv") cfg.batteryMv = static_cast<uint16_t>(std::atoi(v));
            else if (a == "--die-c") cfg.dieC = static_cast<float>(std::strtod(v, nullptr));
            else if (a == "--air-c") cfg.airC = static_cast<float>(std::strtod(v, nullptr));
            else if (a == "--card") cfg.cardIn = parseBool(v);
            else if (a == "--wifi") cfg.wifiOn = parseBool(v);
            else if (a == "--wifi-join-ok") cfg.wifiJoinOk = parseBool(v);
            else if (a == "--antenna") cfg.antennaOn = parseBool(v);
            else if (a == "--sntp") cfg.sntpOn = parseBool(v);
            else if (a == "--sd-capacity") cfg.sdCapacity = std::strtoull(v, nullptr, 10);
            else if (a == "--flash-capacity") cfg.flashCapacity = std::strtoull(v, nullptr, 10);
            else { std::fprintf(stderr, "Unknown option: %s\n", a.c_str()); return false; }
        }
    }
    if (cfg.stateDir.empty()) cfg.stateDir = "emulator/state/" + cfg.deviceId;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (!parseArgs(argc, argv, emu::g_cfg)) return 2;
    std::error_code ec;
    std::filesystem::create_directories(emu::g_cfg.stateDir, ec);

    const auto rtcNoinitFile = emu::g_cfg.stateDir / "rtc_noinit.bin";
    uint32_t words[5] = {};
    if ((emu::g_cfg.resetReason == "sw" || emu::g_cfg.resetReason == "wdt") &&
        emu::loadRtcNoinit(rtcNoinitFile, words)) {
        gStartupWatchdogRecord.magic = words[0];
        gStartupWatchdogRecord.stage = words[1];
        gStartupWatchdogRecord.hangs = words[2];
        gStartupWatchdogRecord.fallback = words[3];
        gStartupWatchdogRecord.checksum = words[4];
    } else {
        gStartupWatchdogRecord.magic = 0;
        gStartupWatchdogRecord.stage = 0;
        gStartupWatchdogRecord.hangs = 0;
        gStartupWatchdogRecord.fallback = 0;
        gStartupWatchdogRecord.checksum = 0;
        if (emu::g_cfg.resetReason != "sw" && emu::g_cfg.resetReason != "wdt") {
            emu::clearRtcNoinit(rtcNoinitFile);
        }
    }

    emu::ProtocolIO protocol;
    emu::Scheduler scheduler;
    emu::Hardware hardware;
    emu::SocketHttpTransport http(emu::g_cfg.allowRemoteHost, emu::g_cfg.uploadBps);

    scheduler.init(
        emu::g_cfg.bootUtcMs, emu::g_cfg.speed, &protocol,
        [&hardware](const emu::Command& cmd) { hardware.handleCommand(cmd); },
        [&rtcNoinitFile]() {
            uint32_t w[5] = { gStartupWatchdogRecord.magic, gStartupWatchdogRecord.stage,
                              gStartupWatchdogRecord.hangs, gStartupWatchdogRecord.fallback,
                              gStartupWatchdogRecord.checksum };
            emu::saveRtcNoinit(rtcNoinitFile, w);
        });
    scheduler.installHooks();
    hardware.init(emu::g_cfg, PMU, GPSSerial, scheduler, protocol);
    g_httpTransport = &http;

    protocol.startReader(
        [&scheduler](emu::Command cmd) { scheduler.enqueueCommand(std::move(cmd)); },
        [&scheduler]() { scheduler.notifyEof(); });
    protocol.emitReady(scheduler.monoMs(), scheduler.worldUtcMs(), emu::g_cfg.resetReason);

    try {
        setup();
        for (;;) {
            if (loopTaskWDTEnabled) feedLoopWDT();
            if (scheduler.loopHangRequested()) {
                Serial.println("EMULATOR: simulated loop hang (waiting for task watchdog reset).");
                for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
            }
            loop();
            scheduler.yieldPoint();
        }
    } catch (const PoweredOff&) { scheduler.exitBoard("off", 10); }
    catch (const Restarted&) { scheduler.exitBoard("sw_restart", 11); }
    return 0;
}
