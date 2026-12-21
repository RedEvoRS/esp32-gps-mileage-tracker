// Host harness for 04_trip_logger.ino's GPS input path (audit F2). Built
// against the REAL TinyGPSPlus: it feeds the sketch's loop() the NMEA a
// NEO-M8N sends at its defaults (RMC, VTG, GGA, GSA, 3x GSV, GLL every
// second), one sentence per loop() call as the UART would deliver it, and
// checks one trackpoint is logged per epoch. Also checks the UBX config
// frames, cold-start readiness, and nonblocking ACK/retry handling.
#include "arduino_stub.h"

uint32_t g_millis = 0;
uint64_t g_epochBaseMs = 0;
SerialStub Serial;
FakeDisk g_disk;
LittleFSStub LittleFS;
int g_lockDepth = 0;
TwoWire Wire, Wire1;
WiFiStub WiFi;

#include "04_trip_logger.ino"

static constexpr int kCooldownSeconds = COOL_MS / 1000;

#include <fstream>
#include <new>

static int g_fail = 0;
static std::string g_outDir;
#define CHECK(cond, msg) do { if (cond) printf("  PASS %s\n", msg); \
    else { printf("  FAIL %s  (line %d)\n", msg, __LINE__); g_fail++; } } while (0)

// ---- NMEA generation ------------------------------------------------------
static std::string nmea(const std::string& body) {
    uint8_t c = 0;
    for (char ch : body) c ^= (uint8_t)ch;
    char tail[8];
    snprintf(tail, sizeof tail, "*%02X\r\n", c);
    return "$" + body + tail;
}
static std::string coord(double v, bool isLat) {
    double a = fabs(v);
    int deg = (int)a;
    char b[32];
    snprintf(b, sizeof b, isLat ? "%02d%08.5f,%c" : "%03d%08.5f,%c", deg, (a - deg) * 60.0,
             isLat ? (v < 0 ? 'S' : 'N') : (v < 0 ? 'W' : 'E'));
    return b;
}

struct Epoch { int t; double lat, lon; float mps; bool fix; };

// One second of default M8N output. ggaFirst swaps the RMC/GGA order.
static std::vector<std::string> sentences(const Epoch& e, bool ggaFirst = false) {
    char hms[20], b[200]; // allow the full int-derived minute field in fixtures
    int s = 30 * 60 + e.t;   // epoch 0 = 14:30:00
    snprintf(hms, sizeof hms, "14%02d%02d.00", s / 60, s % 60);
    std::string ll = coord(e.lat, true) + "," + coord(e.lon, false);
    double kn = e.mps / 0.514444444;
    std::string rmc, gga;
    if (e.fix) {
        snprintf(b, sizeof b, "GNRMC,%s,A,%s,%.3f,0.00,140426,,,A", hms, ll.c_str(), kn); rmc = b;
        snprintf(b, sizeof b, "GNGGA,%s,%s,1,09,0.90,12.5,M,-30.0,M,,", hms, ll.c_str()); gga = b;
    } else {
        snprintf(b, sizeof b, "GNRMC,%s,V,,,,,,,140426,,,N", hms); rmc = b;
        snprintf(b, sizeof b, "GNGGA,%s,,,,,0,00,99.99,,,,,,", hms); gga = b;
    }
    snprintf(b, sizeof b, "GNVTG,0.00,T,,M,%.3f,N,%.3f,K,A", kn, e.mps * 3.6);
    std::string vtg = b;
    std::vector<std::string> out;
    if (ggaFirst) { out.push_back(nmea(gga)); out.push_back(nmea(rmc)); }
    else          { out.push_back(nmea(rmc)); out.push_back(nmea(vtg)); out.push_back(nmea(gga)); }
    out.push_back(nmea("GNGSA,A,3,02,05,12,13,15,18,20,25,29,,,,1.50,0.90,1.20,1"));
    out.push_back(nmea("GPGSV,3,1,11,02,40,083,46,05,17,308,41,12,07,344,39,13,22,228,45,1"));
    out.push_back(nmea("GPGSV,3,2,11,15,62,175,48,18,33,051,44,20,14,121,40,25,54,267,47,1"));
    out.push_back(nmea("GPGSV,3,3,11,29,09,028,35,31,05,196,,32,11,152,,1"));
    if (e.fix) { snprintf(b, sizeof b, "GNGLL,%s,%s,A,A", ll.c_str(), hms); out.push_back(nmea(b)); }
    if (ggaFirst) out.push_back(nmea(vtg));
    return out;
}

static double gLat = 37.0, gLon = -122.0;
static int gT = 0;
// Reuse the harness's invented position; clock fields are independent of it.
static std::string rmc(const std::string& time, const std::string& date,
                       const std::string& talker = "GNRMC") {
    return nmea(talker + "," + time + ",A," + coord(gLat, true) + "," +
                coord(gLon, false) + ",29.158,0.00," + date + ",,,A");
}
static std::string navPvt(uint32_t tow, uint32_t sAcc, uint32_t hAcc = 2000,
                          uint8_t fixType = 3, uint8_t flags = 1, int32_t speed = 15000);

// Deliver each sentence as the UART would: ~70 ms apart, loop() between.
static void run(float mps, int seconds, bool fix = true, bool ggaFirst = false,
                int pvtSAcc = -1, bool pvtAfter = false, uint8_t fixType = 3, uint8_t flags = 1,
                uint32_t pvtHAcc = 2000) {
    for (int i = 0; i < seconds; ++i, ++gT) {
        if (fix) gLat += mps / 111320.0;
        auto ss = sentences({gT, gLat, gLon, mps, fix}, ggaFirst);
        for (size_t k = 0; k < ss.size(); ++k) {
            uint32_t at = (uint32_t)gT * 1000 + (uint32_t)k * 70;
            if (g_millis < at) g_millis = at;
            if (pvtSAcc >= 0 && k == (pvtAfter ? ss.size() - 1 : 0))
                GPSSerial.rx += navPvt(gT * 1000, pvtSAcc, pvtHAcc, fixType, flags, int32_t(mps * 1000));
            GPSSerial.rx += ss[k];
            loop();
        }
    }
}

static void resetWorld() {
    g_watchdog = WatchdogStub(); loopTaskWDTEnabled = false; gLoopWatchdogArmed = false;
    gLoopWatchdogTimeoutMs = 0; gStartupWatchdog = startup_watchdog::Policy(); gStartupWatchdogRecord.magic = 0;
    g_resetReason = ESP_RST_POWERON;
    gDebugMode.store(hostDebugMode());
    gBootButton = runtime_debug::BootButton();
    gModeFeedback = false; gDisplayOwner = DisplayOwner::Production;
    gDebugDisplayBegun = gProductionWireReady = false;
    gDebugNeedsWake = true;
    gDebugOled = U8G2_SH1106_128X64_NONAME_F_HW_I2C(U8G2_R0, U8X8_PIN_NONE);
    Wire = TwoWire();
    g_disk = FakeDisk();
    g_sdDisk = FakeDisk(); g_sdDisk.mounted = false; g_sdDisk.renameOverwrites = false;
    SD.dirs.clear(); SD.cardPresent = false; SD.begins = SD.ends = 0;
    gTripFS = &LittleFS; gSdMounted = false; gFlashMounted = true;
    gFlashTripsReady = true;
    gSdUnavailable = false; gSdWriteFailures = 0;
    gSdUploadOffset = gFlashUploadOffset = 0;
    gTripUploadFileClosed = true;
    g_powerEvents.clear();
    LittleFS.dirs.clear();
    LittleFS.mkdir(TRIP_DIR);
    prefs.kv.clear();
    Serial = SerialStub();
    gps = TinyGPSPlus();                      // fresh parser, empty listener list
    gRmcStatusGN.begin(gps, "GNRMC", 2);      // re-register in place
    gRmcStatusGP.begin(gps, "GPRMC", 2);
    gRmcTimeGN.begin(gps, "GNRMC", 1);
    gRmcDateGN.begin(gps, "GNRMC", 9);
    gRmcTimeGP.begin(gps, "GPRMC", 1);
    gRmcDateGP.begin(gps, "GPRMC", 9);
    gGpsAntenna = GpsAntenna(); gAntennaRf = DebugRf(); gAntennaSignal = DebugSignal();
    gGpsDrainMonitor = GpsDrainMonitor();
    gDebugGsv = DebugGsv();
    gDebugRf = DebugRf(); gDebugRfPollMs = 0; gDebugRfStarted = false;
    gDebugRmcValid = false;
    gDebugDisplayReady = gDebugDisplayFailed = false;
    gDebugWireReady = gChargeAirPowered = false;
    gDebugTempDie = gChargeAirC = NAN; gDebugTempDieMs = gDebugTempLogMs = 0;
    gChargeAirSensor = {};
    gDebugNet = DebugNetwork{};
    gProductionDisplayReady = gProductionDisplayFailed = gProductionDisplayBegun = false;
    gProductionHaveOutput = false;
    gProductionOled = U8G2_SH1106_128X64_NONAME_F_HW_I2C(U8G2_R0, U8X8_PIN_NONE);
    gDisplayModel = display::DisplayModel();
    gDisplayTripFinalized = gDisplayUserRequest = false;
    gDisplayUsbPowerRequest = false;
    for (auto& count : gDisplayConditionCounts) count = 0;

    GPSSerial = HardwareSerial(1);
    gGpsConfig = GpsConfig(); gGpsUbxRx = GpsUbxRx();
    gNavPvt = GpsNavPvt(); gSpeedFallback = false; gLatestSpeedTrusted = false;
    // Legacy regressions model completed config and a >10 s wait for PVT.
    // Startup/freshness tests below explicitly restore the real boot deadline.
    gGpsConfig.state = GPS_CONFIG_DONE;
    gNavPvtWaitMs = uint32_t(0 - NAV_PVT_FALLBACK_MS - 1);
    gDistanceContinuous = true;
    gState = IDLE; gResumeFixes = 0; resumeBufReset(); gTripPath[0] = 0; gTripWriteFailed = false;
    gPendCount = gPendHead = 0; armBufReset(); gHaveLastFix = false;
    gClockSet = false; gVbusLost = false;
    gVbusRetry = VbusRetry::None; gVbusRetryMs = gVbusOffReadMs = 0;
    gPmuIrqRetry = false; gPmuIrqReadMs = 0; gBatteryThresholds = -1;
    gPmuIrqEnableRetry = false; gPmuIrqEnableMs = 0; memset(gPmuIrqHandled, 0, sizeof(gPmuIrqHandled));
    gChargeTargetVerified = false; gEarlyChargeDisabled = true; gEarlyChargeTimeoutPending = false;
    gPmuPeripheralChecked = gPmuPeripheralWarning = false;
    gDiagnosticClock.~DiagnosticClock(); new (&gDiagnosticClock) diagnostics::DiagnosticClock;
    gRtc = diagnostics::RtcRuntime();
    gGpsClockSet = false; gLastGpsSyncMs = 0;
    g_sntpStatus = SNTP_SYNC_STATUS_RESET;
    g_sntpCompleteAfterPolls = -1; g_sntpStopCalls = g_sntpPolls = 0;
    g_sntpPollHook = nullptr;
    g_delayHook = nullptr;
    g_millis = 0; gT = 0; gLat = 37.0;
    g_epochBaseMs = 0;
}

static std::vector<std::string> tripFiles() {
    std::vector<std::string> v;
    for (auto& kv : g_disk.files) if (kv.first.rfind("/trips/", 0) == 0) v.push_back(kv.first);
    return v;
}
static std::vector<std::string> trkpts(const std::string& d) {
    std::vector<std::string> v;
    for (size_t p = d.find("<trkpt "); p != std::string::npos; p = d.find("<trkpt ", p + 1))
        v.push_back(d.substr(p, d.find("</trkpt>", p) - p));
    return v;
}
static std::string field(const std::string& pt, const char* tag) {
    std::string open = std::string("<") + tag + ">", close = std::string("</") + tag + ">";
    size_t a = pt.find(open); if (a == std::string::npos) return "";
    a += open.size(); return pt.substr(a, pt.find(close, a) - a);
}
// Server distance as server/common/trip_summary.py counts it: skip HDOP > 5.0,
// count a step when either end is moving (> 2 mph), and join a point marked
// <type>arrived</type> to the last counted one. Tests never make jumps
// over 60 m/s, so that check is left out; <trkseg> joins count the same way.
struct ServerPt { double lat, lon; float speed, hdop; bool arrived = false, timed = true; };
static ServerPt serverPt(const std::string& pt) {
    auto attr = [&](const char* name) {
        const std::string key = std::string(name) + "=\"";
        const size_t a = pt.find(key) + key.size();
        return atof(pt.substr(a, pt.find('"', a) - a).c_str());
    };
    return {attr("lat"), attr("lon"), float(atof(field(pt, "speed").c_str())),
            float(atof(field(pt, "hdop").c_str())), field(pt, "type") == "arrived", !field(pt, "time").empty()};
}
static double serverStep(const ServerPt& a, const ServerPt& b) {
    if (a.speed <= END_MPS && b.speed <= END_MPS) return 0;
    return haversineM(a.lat, a.lon, b.lat, b.lon);
}
static double serverMeters(const std::string& gpx) {
    double meters = 0;
    bool have = false, arrived = false;
    ServerPt last{}, counted{};
    for (const auto& pt : trkpts(gpx)) {
        const ServerPt p = serverPt(pt);
        arrived = arrived || p.arrived;
        if (p.hdop > RESUME_COMPACT_MAX_HDOP) continue;
        double step = have ? serverStep(last, p) : 0;
        if (have && arrived && p.timed) step = std::max(step, haversineM(counted.lat, counted.lon, p.lat, p.lon));
        meters += step;
        if (!have || step > 0) counted = p;
        last = p; have = true; arrived = false;
    }
    return meters;
}
// What v1.15 would have added on resume: the whole held run after the last
// written fix (gLastFix), excluding the confirming fix that is still to come.
static double heldServerMeters() {
    double meters = 0;
    ServerPt last{gLastFix.lat, gLastFix.lon, gLastFix.speedMps, gLastFix.hdop};
    for (size_t i = 0; i < gResumeCount; ++i) {
        const Fix& f = gResumeBuf[i];
        const ServerPt p{f.lat, f.lon, f.speedMps, f.hdop};
        meters += serverStep(last, p);
        last = p;
    }
    return meters;
}
static int countSpeed(const std::vector<std::string>& pts, size_t from, const char* speed) {
    int n = 0;
    for (size_t i = from; i < pts.size(); ++i) n += field(pts[i], "speed") == speed;
    return n;
}

static void dump(const char* test) {
    int i = 0;
    for (auto& f : tripFiles()) {
        std::ofstream o(g_outDir + "/" + test + "_" + std::to_string(i++) + ".gpx", std::ios::binary);
        o << g_disk.files[f];
    }
}

// Expected UBX bytes, computed independently of the sketch's encoder.
static std::string frame(uint8_t cls, uint8_t id, std::vector<uint8_t> p) {
    std::vector<uint8_t> body = { cls, id, (uint8_t)p.size(), (uint8_t)(p.size() >> 8) };
    body.insert(body.end(), p.begin(), p.end());
    unsigned a = 0, b = 0;
    for (uint8_t x : body) { a = (a + x) & 0xFF; b = (b + a) & 0xFF; }
    std::string s = "\xB5\x62";
    for (uint8_t x : body) s.push_back((char)x);
    s.push_back((char)a); s.push_back((char)b);
    return s;
}
static std::string ack(uint8_t cls, uint8_t id, bool ok = true) {
    return frame(0x05, ok ? 0x01 : 0x00, { cls, id });
}

// UBX-21035062 R03 3.10.5.1, 4.9.11 (Table 19), 4.9.12 (Tables 20/23).
// Independent wire fixture: version 0, RAM only; eight LE32 keys with
// one-byte values (seven U1 message rates and one E1 automotive model).
static std::string valset() {
    return frame(0x06, 0x8A, {
        0x00, 0x01, 0x00, 0x00,
        0xCA, 0x00, 0x91, 0x20, 0,
        0xC0, 0x00, 0x91, 0x20, 0,
        0xB1, 0x00, 0x91, 0x20, 0,
        0xC5, 0x00, 0x91, 0x20, 5,
        0xAC, 0x00, 0x91, 0x20, 1,
        0xBB, 0x00, 0x91, 0x20, 1,
        0x07, 0x00, 0x91, 0x20, 1,
        0x21, 0x00, 0x11, 0x20, 4,
    });
}

static std::vector<uint8_t> navPayload(uint32_t tow, uint32_t sAcc, uint32_t hAcc,
                                      uint8_t fixType, uint8_t flags, int32_t speed) {
    std::vector<uint8_t> p(92, 0);
    auto put4 = [&p](size_t off, uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) p[off + i] = uint8_t(value >> (8 * i));
    };
    put4(0, tow); p[11] = 7; p[20] = fixType; p[21] = flags; p[23] = 12;
    // Binary sentinels: NAV-PVT position bytes must never enter a buffer,
    // serial/OLED diagnostics or GPX; only RMC supplies recorded positions.
    put4(24, 0x51525354); put4(28, 0x61626364);
    put4(40, hAcc); put4(60, uint32_t(speed)); put4(68, sAcc);
    return p;
}
static std::string navPvt(uint32_t tow, uint32_t sAcc, uint32_t hAcc,
                          uint8_t fixType, uint8_t flags, int32_t speed) {
    return frame(0x01, 0x07, navPayload(tow, sAcc, hAcc, fixType, flags, speed));
}

// Only respond once the entire command (including checksum) is on the
// wire. Preloading ACKs would incorrectly allow a reply before its send.
static void respondToGps(std::function<std::string(uint8_t, uint8_t)> reply) {
    GPSSerial.onWrite = [parsed = GPSSerial.tx.size(), reply](HardwareSerial& port) mutable {
        if (port.tx.size() - parsed < 6) return;
        const auto* p = (const uint8_t*)port.tx.data() + parsed;
        size_t len = p[4] | (p[5] << 8);
        if (port.tx.size() - parsed < len + 8) return;
        uint8_t cls = p[2], id = p[3];
        parsed += len + 8;
        port.rx += reply(cls, id);
    };
}
static void ackGps() {
    respondToGps([](uint8_t cls, uint8_t id) { return ack(cls, id); });
}
static void gpsLoops(int count = 8) {
    for (int i = 0; i < count; ++i) loop();
}
static int logCount(const char* fragment) {
    int count = 0;
    for (const auto& line : Serial.log) if (line.find(fragment) != std::string::npos) count++;
    return count;
}

int main(int argc, char** argv) {
    g_outDir = argc > 1 ? argv[1] : ".";

    printf("G37 runtime serial backpressure over two GPS clock-sync intervals\n");
    for (bool debug : {false, true}) {
        resetWorld(); setup();
        gDebugMode = debug;
        // USB keeps sending SOF but the host stops reading after one minute.
        // A full HWCDC ring costs 20 * 100 ms per write at the boot timeout;
        // Print::println() does two writes. Zero timeout must remove the wait.
        unsigned blockedWrites = 0;
        Serial.onWrite = [&](const std::string&) {
            if (millis() >= 60000 && Serial.txTimeoutMs) {
                ++blockedWrites;
                g_millis += 2000;
            }
        };
        run(15, 125, true, false, 100);
        Serial.onWrite = nullptr;
        CHECK(blockedWrites == 0, "runtime writes never wait for a non-reading host");
        CHECK(logCount("System clock set from GPS UTC.") == (debug ? 3 : 1),
              "GPS sync prints once per boot unless debug is enabled");
        CHECK(std::count(Serial.writes.begin(), Serial.writes.end(),
                         "System clock set from GPS UTC.\n") == (debug ? 3 : 1),
              "each GPS sync message is one write including its newline");
        endTrip();
        auto files = tripFiles();
        CHECK(files.size() == 1, "serial backpressure drive produces one trip");
        if (files.size() == 1) {
            const auto& data = g_disk.files[files[0]];
            auto points = trkpts(data);
            CHECK(points.size() == 125, "all 125 one-second fixes survive clock synchronization");
            CHECK(data.find("<trkseg>") == data.rfind("<trkseg>"),
                  "serial backpressure never splits continuous GPS coverage");
            bool epochsIntact = true;
            for (size_t i = 0; i < points.size(); ++i) {
                char expected[32];
                isoFromEpochMs(1776177000000ULL + i * 1000, expected, sizeof expected);
                epochsIntact &= field(points[i], "time") == expected;
            }
            CHECK(epochsIntact, "drive retains each synthetic UTC epoch");
        }
    }

    printf("G38 coverage gaps use GPS UTC, with monotonic fallback for untimed fixes\n");
    for (bool oldTimed : {false, true}) for (bool newTimed : {false, true}) {
        for (unsigned utcGap : {1u, 5u, 6u}) {
            resetWorld(); run(15, 20, true, false, 100);
            gLastFix.hasUtc = oldTimed;
            g_millis += 6000;
            unsigned epoch = 19 + utcGap;
            GPSSerial.rx += navPvt(epoch * 1000, 100) + (newTimed ?
                sentences({int(epoch), gLat, gLon, 15, true})[0] : rmc("", "140426"));
            loop(); endTrip();
            auto files = tripFiles();
            CHECK(files.size() == 1, "gap test retains its synthetic trip");
            if (files.size() == 1) {
                const auto& data = g_disk.files[files[0]];
                bool split = data.find("<trkseg>") != data.rfind("<trkseg>");
                CHECK(split == (!oldTimed || !newTimed || utcGap > 5),
                      "segments follow UTC coverage or monotonic elapsed time when either UTC is missing");
            }
        }
    }
    for (bool timed : {false, true}) for (unsigned utcGap : {1u, 6u}) {
        resetWorld(); run(15, 3, true, false, 100);
        uint32_t armStart = gArmT0;
        gLastFix.hasUtc = timed;
        g_millis += 6000;
        unsigned epoch = 2 + utcGap;
        GPSSerial.rx += navPvt(epoch * 1000, 100) +
            sentences({int(epoch), gLat, gLon, 15, true})[0];
        loop();
        bool reset = !timed || utcGap > 5;
        CHECK(gState == ARMING && gArmCount == (reset ? 1u : 4u) &&
              (gArmT0 == armStart) == !reset,
              "ARMING applies the same coverage-gap rule as active segments");
    }

    printf("G1 UBX config frames + ACKs\n");
    {
        resetWorld();
        ackGps(); configureGps();
        CHECK(GPSSerial.tx.empty(), "no command before checksum-valid NMEA");
        GPSSerial.rx = nmea("GNTXT,01,01,02,receiver booting");
        gpsLoops();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.sends == 1,
              "one VALSET is ACKed without needing a position fix");
        std::string want = valset();
        want += frame(0x0A, 0x38, {});
        CHECK(GPSSerial.tx == want && valset().size() == 52,
              "exact VALSET frame: RAM layer, eight correctly sized keys, GSV rate 5 in all builds and checksum");
        CHECK(g_millis <= 8 * LOOP_IDLE_MS && logCount("GPS configured on attempt 1 (") == 1 &&
              logCount("ms after config start") == 1 && logCount("GSV every 5 epochs") == 1,
              "loop does not wait for ACKs and success is logged once");
    }

    printf("G2 glitch, invalid checksum and incomplete NMEA cannot prove readiness\n");
    {
        resetWorld(); ackGps(); configureGps();
        GPSSerial.rx = std::string(1, '\xFF');
        loop();
        CHECK(GPSSerial.tx.empty(), "UART glitch does not trigger a command");
        std::string bad = nmea("GNTXT,01,01,02,not ready");
        bad[bad.size() - 4] = bad[bad.size() - 4] == '0' ? '1' : '0';
        GPSSerial.rx += bad;
        loop();
        CHECK(GPSSerial.tx.empty(), "a bad NMEA checksum does not trigger a command");
        std::string ready = nmea("GNRMC,143000.00,V,,,,,,,140426,,,N");
        GPSSerial.rx += ready.substr(0, ready.size() - 2);
        g_millis = 999; loop();
        CHECK(GPSSerial.tx.empty(), "a sentence without its terminator is not ready");
        GPSSerial.rx += "\r\n";
        loop();
        CHECK(!GPSSerial.tx.empty() && gGpsConfig.state == GPS_WAIT_ACK,
              "configuration starts as soon as a complete valid sentence arrives");
        gpsLoops();
        CHECK(logCount("GPS ready:") == 1 && logCount("GPS configured on attempt 1 (") == 1,
              "readiness and first-attempt success each log once");
    }

    printf("G3 a NAK schedules another complete attempt\n");
    {
        resetWorld(); configureGps();
        respondToGps([](uint8_t cls, uint8_t id) { return ack(cls, id, false); });
        GPSSerial.rx = nmea("GNTXT,01,01,02,ready");
        gpsLoops();
        CHECK(gGpsConfig.state == GPS_RETRY && gGpsConfig.attempts == 1,
              "VALSET NAK leaves the first attempt pending for retry");
        CHECK(GPSSerial.tx == valset(), "a NAK stops this attempt without repeating the rejected command");
        ackGps();
        uint32_t retryAt = gGpsConfig.since + GPS_CONFIG_RETRY_MS;
        g_millis = retryAt - 2; loop();
        CHECK(gGpsConfig.attempts == 1, "no retry before the eight-second spacing");
        g_millis = retryAt; gpsLoops();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 2 && GPSSerial.tx.size() == 104 + 8,
              "second attempt resends the same VALSET including NAV-PVT and succeeds");
        CHECK(logCount("retrying in background") == 1 && logCount("configured on attempt 2 (") == 1 &&
              logCount("ms after config start") == 1,
              "pending and eventual success each log once");
    }

    printf("G3a ACK delayed by UART backlog succeeds without a resend\n");
    {
        resetWorld(); configureGps();
        GPSSerial.rx += nmea("GNTXT,01,01,02,ready"); loop();
        uint32_t sentAt = gGpsConfig.since;
        g_millis = sentAt + 1500; loop();
        CHECK(GPS_ACK_MS >= 2000 && GPSSerial.tx == valset() && gGpsConfig.sends == 1 &&
              gGpsConfig.state == GPS_WAIT_ACK,
              "1500 ms of UART backlog does not trigger a resend");
        g_millis = sentAt + GPS_ACK_MS - 2;
        GPSSerial.rx += ack(0x06, 0x8A); loop();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 1 && gGpsConfig.sends == 1 &&
              logCount("GPS configured on attempt 1 (") == 1 && gNavPvtWaitMs >= sentAt + 1500,
              "ACK near the end of the window succeeds on attempt one and starts the PVT clock");
    }

    printf("G3b stale replies in backoff and across a new attempt are ignored\n");
    {
        resetWorld(); configureGps();
        GPSSerial.rx += nmea("GNTXT,01,01,02,ready"); loop();
        for (int i = 0; i < 3; ++i) { g_millis = gGpsConfig.since + GPS_ACK_MS; loop(); }
        CHECK(gGpsConfig.state == GPS_RETRY && GPSSerial.tx == valset() + valset() + valset(),
              "three unanswered sends exhaust one attempt");
        uint32_t retryAt = gGpsConfig.since + GPS_CONFIG_RETRY_MS;
        GPSSerial.rx += ack(0x06, 0x8A); loop();
        CHECK(gGpsConfig.state == GPS_RETRY && gGpsConfig.ack < 0,
              "late ACK from the failed attempt cannot succeed during backoff");
        // A stale ACK starts just before attempt two sends and ends after it.
        std::string old = ack(0x06, 0x8A);
        g_millis = retryAt - 10; GPSSerial.rx += old.substr(0, 9); loop();
        g_millis = retryAt; loop();
        GPSSerial.rx += old.substr(9); loop();
        CHECK(gGpsConfig.state == GPS_WAIT_ACK && gGpsConfig.attempts == 2 && gGpsConfig.ack < 0 &&
              GPSSerial.tx.size() == 4 * 52 && logCount("GPS configured") == 0,
              "ACK begun in a previous attempt's backoff cannot be credited to the new send");
        GPSSerial.rx += ack(0x06, 0x8A); loop();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 2,
              "a fresh complete ACK still succeeds after rejecting the stale frame");
    }

    printf("G3c ACK spanning a resend deadline is ignored\n");
    {
        resetWorld(); configureGps();
        GPSSerial.rx += nmea("GNTXT,01,01,02,ready"); loop();
        uint32_t sentAt = gGpsConfig.since;
        std::string old = ack(0x06, 0x8A);
        g_millis = sentAt + GPS_ACK_MS - 10; GPSSerial.rx += old.substr(0, 9); loop();
        g_millis = sentAt + GPS_ACK_MS; loop();
        GPSSerial.rx += old.substr(9); loop();
        CHECK(gGpsConfig.state == GPS_WAIT_ACK && gGpsConfig.sends == 2 && gGpsConfig.ack < 0,
              "reply begun before the resend cannot acknowledge the new send");
        GPSSerial.rx += ack(0x06, 0x8A); loop();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE, "fresh ACK succeeds after resend");
    }

    printf("G3d complete ACK outside its deadline is ignored\n");
    {
        resetWorld(); configureGps();
        GPSSerial.rx += nmea("GNTXT,01,01,02,ready"); loop();
        g_millis = gGpsConfig.since + GPS_ACK_MS;
        GPSSerial.rx += ack(0x06, 0x8A); loop();
        CHECK(gGpsConfig.state == GPS_WAIT_ACK && gGpsConfig.sends == 2 && gGpsConfig.ack < 0,
              "expired ACK is rejected even when UART drains before deadline service");
    }

    printf("G4 default M8N output -> one point per second (F2)\n");
    {
        resetWorld();
        run(0, 5); run(15, 60); run(0, kCooldownSeconds + 20);
        auto v = tripFiles();
        CHECK(v.size() == 1 && gState == IDLE, "one finalized trip");
        if (v.size() == 1) {
            auto pts = trkpts(g_disk.files[v[0]]);
            CHECK(pts.size() == 60 + kCooldownSeconds + 1, "60 moving points plus every cooldown point through its deadline, no duplicates");
            CHECK(!pts.empty() && field(pts[0], "time") == "2026-04-14T14:30:05Z",
                  "trip starts at the first moving second (ARMING buffer intact)");
            bool distinct = true;
            for (size_t i = 1; i < pts.size(); ++i)
                if (field(pts[i], "time") == field(pts[i - 1], "time")) distinct = false;
            CHECK(distinct, "every point has its own timestamp");
            CHECK(pts.size() > 60 && field(pts[60], "speed") == "0.00",
                  "first stopped point carries this second's speed, not the last one's");
            CHECK(pts.size() > 0 && field(pts[0], "hdop") == "0.9",
                  "HDOP still comes through from GGA");
        }
        dump("G4");
        if (debugMode()) {
            CHECK(gDebugGsv.signal(g_millis).heard == 9,
                  "live GSV excludes empty C/N0 fields while the same drive logs normally");
            g_disk.files["/trips/incomplete.gpx"] = "<gpx>";
            g_disk.files["/trips/rejected.gpx.bad"] = "</gpx>";
            refreshDebugPending();
            CHECK(gDebugNet.pending == 1 && g_lockDepth == 0,
                  "cached queue counts complete trips only and releases every FS lock");
            gNetHold.store(true); gDebugNet.pending = 7;
            refreshDebugPending();
            CHECK(gDebugNet.pending == 7,
                  "power-off interruption preserves the previous cache instead of publishing a partial scan");
        }

    }

    printf("G5 GGA before RMC\n");
    {
        resetWorld();
        run(0, 5, true, true); run(15, 60, true, true); run(0, kCooldownSeconds + 20, true, true);
        auto v = tripFiles();
        CHECK(v.size() == 1 && trkpts(g_disk.files[v[0]]).size() == 60 + kCooldownSeconds + 1, "still one point per second");
    }

    printf("G6 no fix\n");
    {
        resetWorld();
        run(15, 30, false);
        CHECK(tripFiles().empty() && gState == IDLE, "nothing processed without a fix");
        run(15, 20);            // fix acquired: trip starts
        run(15, 30, false);     // fix lost mid-drive
        auto v = tripFiles();
        CHECK(v.size() == 1 && trkpts(g_disk.files[v[0]]).size() == 20,
              "no points logged while RMC says no fix");
    }

    printf("G7 carried RTC does not prove SNTP synchronization\n");
    {
        resetWorld();
        g_epochBaseMs = 1776177000000ULL; // plausible retained date, NTP unreachable
        g_sntpStatus = SNTP_SYNC_STATUS_COMPLETED; // stale earlier attempt
        trySntp();
        CHECK(!gClockSet && g_millis == 5000, "waits bounded five seconds; carried date and stale completion are untrusted");
        CHECK(g_sntpStopCalls == 2, "stops background SNTP after timeout");
        GPSSerial.rx = sentences({0, 37, -122, 0, true})[0];
        loop();
        CHECK(gClockSet && nowEpochMs() == 1776177000000ULL + LOOP_IDLE_MS,
              "fresh GPS corrects retained RTC even after unsuccessful NTP");
    }

    printf("G8 actual SNTP completion, then GPS correction\n");
    {
        resetWorld();
        g_sntpCompleteAfterPolls = 4;
        g_sntpEpochMs = 1776177045000ULL; // NTP clock is 45 seconds ahead of GPS fixture
        trySntp();
        CHECK(gClockSet && g_millis == 300 && nowEpochMs() == g_sntpEpochMs,
              "trusts a new completed SNTP synchronization");
        CHECK(g_sntpStopCalls == 2, "stops SNTP after successful attempt");
        GPSSerial.rx = sentences({0, 37, -122, 0, true})[0];
        loop();
        CHECK(gGpsClockSet && nowEpochMs() == 1776177000000ULL + LOOP_IDLE_MS,
              "first fresh GPS corrects time even when SNTP already set it");
        uint32_t lastSync = gLastGpsSyncMs;
        g_epochBaseMs += 20000; // inject RTC drift
        g_millis += 1000;
        GPSSerial.rx += sentences({1, 37, -122, 0, true})[0]; loop();
        CHECK(gLastGpsSyncMs == lastSync, "does not step the clock for every fix");
        g_millis = lastSync + GPS_CLOCK_SYNC_MS;
        GPSSerial.rx += sentences({60, 37, -122, 0, true})[0]; loop();
        CHECK(nowEpochMs() == 1776177060000ULL + LOOP_IDLE_MS, "fresh GPS removes drift at the next minute");
    }

    printf("G9 stale GPS and midnight sentence ordering\n");
    {
        resetWorld();
        auto oldRmc = nmea("GNRMC,235959.00,A,3700.0,N,12200.0,W,0.0,0.0,140426,,,A");
        for (char c : oldRmc) gps.encode(c);
        g_millis = 3000;
        setClockFromGps();
        CHECK(!gClockSet, "cached date/time older than two seconds cannot set UTC");
        GPSSerial.rx = nmea("GNGGA,000000.00,3700.0,N,12200.0,W,1,09,0.90,12.5,M,-30.0,M,,");
        loop();
        CHECK(!gClockSet, "fresh GGA time cannot reuse yesterday's RMC date");
        GPSSerial.rx += nmea("GNRMC,000000.25,A,3700.0,N,12200.0,W,0.0,0.0,150426,,,A");
        loop();
        CHECK(gClockSet && nowEpochMs() == 1776211200250ULL + LOOP_IDLE_MS,
              "new RMC sets the matching next-day date and fractional seconds");
    }

    printf("G10 empty RMC date/time cannot renew cached UTC\n");
    for (const char* talker : {"GNRMC", "GPRMC"}) {
        resetWorld();
        GPSSerial.rx = nmea(std::string(talker) + ",235959.00,A,3700.0,N,12200.0,W,0.0,0.0,140426,,,A");
        loop();
        CHECK(gGpsClockSet, "valid RMC establishes cached date/time");
        uint32_t lastSync = gLastGpsSyncMs;
        g_millis = GPS_CLOCK_SYNC_MS;
        GPSSerial.rx += nmea(std::string(talker) + ",000100.00,A,3700.0,N,12200.0,W,0.0,0.0,,,,A");
        loop();
        CHECK(gLastGpsSyncMs == lastSync, "empty date cannot reuse yesterday at midnight");
        GPSSerial.rx += nmea(std::string(talker) + ",,A,3700.0,N,12200.0,W,0.0,0.0,150426,,,A");
        loop();
        CHECK(gLastGpsSyncMs == lastSync, "empty time cannot refresh a cached time");
        GPSSerial.rx += nmea(std::string(talker) + ",000100.25,A,3700.0,N,12200.0,W,0.0,0.0,150426,,,A");
        loop();
        CHECK(nowEpochMs() == 1776211260250ULL + LOOP_IDLE_MS, "next complete RMC corrects the clock");
    }

    printf("G11 GPS arrives during an SNTP wait\n");
    {
        resetWorld();
        g_sntpPollHook = []() {
            GPSSerial.rx = sentences({0, 37, -122, 0, true})[0];
            loop();
            g_sntpPollHook = nullptr;
        };
        trySntp();
        CHECK(gGpsClockSet && gClockSet && nowEpochMs() == 1776177000100ULL + LOOP_IDLE_MS,
              "GPS source wins without waiting for an NTP timeout");
        CHECK(g_sntpStopCalls == 2 && g_sntpPolls == 1, "network task stops its SNTP attempt after GPS success");
    }

    printf("G12 the first fix after a GPS gap starts its own segment (#99)\n");
    {
        resetWorld(); run(15, 30);
        gT += (SEG_GAP_MS / 1000) + 1;
        run(15, 10); endTrip();
        const std::string& d = g_disk.files.begin()->second;
        size_t split = d.find("</trkseg><trkseg>");
        CHECK(trkpts(d).size() == 40 && split != std::string::npos &&
              d.find("</trkseg><trkseg>", split + 1) == std::string::npos &&
              trkpts(d.substr(0, split)).size() == 30,
              "real NMEA/loop path marks only the first post-gap fix");
    }

    printf("G13 silent first configuration retries during an active trip\n");
    {
        resetWorld(); gGpsConfig.state = GPS_CONFIG_OFF;
        run(15, 20, true, false, 100);
        CHECK(gState == ACTIVE, "trip is recording before configuration is requested");
        configureGps();
        respondToGps([](uint8_t cls, uint8_t id) {
            return gGpsConfig.attempts > 1 ? ack(cls, id) : std::string();
        });
        g_delayHook = [](uint32_t) { CHECK(false, "configuration must not delay loop"); };
        run(15, 20, true, false, 100);
        g_delayHook = nullptr;
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 2,
              "no-answer first attempt succeeds on a later loop attempt");
        std::string first = valset();
        CHECK(GPSSerial.tx.substr(0, first.size() * 3) == first + first + first &&
              GPSSerial.tx.size() == 4 * 52 + 8,
              "silent attempt sends VALSET three times, then the next attempt resends the identical configuration");
        CHECK(logCount("retrying in background") == 1 && logCount("configured on attempt 2 (") == 1,
              "no per-send or per-attempt log spam");
        endTrip();
        auto files = tripFiles();
        CHECK(files.size() == 1, "the active trip remains intact");
        if (files.size() == 1) {
            auto pts = trkpts(g_disk.files[files[0]]);
            bool intact = pts.size() == 40;
            for (size_t i = 0; i < pts.size(); ++i) {
                char want[32];
                snprintf(want, sizeof want, "2026-04-14T14:30:%02uZ", (unsigned)i);
                // The first RMC precedes the first GGA in this fixture.
                intact &= field(pts[i], "time") == want &&
                          field(pts[i], "hdop") == (i == 0 ? "99.9" : "0.9");
            }
            CHECK(intact, "all 40 consecutive RMC fixes and GGA HDOP survive the silent ACK deadlines and retry");
        }
    }

    printf("G14 ACK framing/checksum and interleaved NMEA\n");
    {
        resetWorld(); configureGps();
        GPSSerial.rx = nmea("GNTXT,01,01,02,ready"); loop();
        std::string corrupt = ack(0x06, 0x8A); corrupt.back() ^= 1;
        GPSSerial.rx += ack(0x06, 0x24) + ack(0x06, 0x01) + ack(0x07, 0x8A) + corrupt;
        loop();
        CHECK(gGpsConfig.state == GPS_WAIT_ACK && gGpsConfig.sends == 1,
              "wrong command/class and bad ACK checksum cannot acknowledge a setting");
        std::string rmc = sentences({0, 37, -122, 15, true})[0];
        size_t split = rmc.size() / 2;
        GPSSerial.rx += rmc.substr(0, split) + ack(0x06, 0x8A).substr(0, 9);
        loop();
        CHECK(gArmCount == 0 && gGpsConfig.state == GPS_WAIT_ACK,
              "partial NMEA and an ACK missing its checksum byte remain pending");
        GPSSerial.rx += ack(0x06, 0x8A).substr(9) + navPvt(0, 100) + rmc.substr(split);
        loop();
        CHECK(gArmCount == 1 && gGpsConfig.state == GPS_CONFIG_DONE && gps.passedChecksum() == 2,
              "binary ACK is removed and the split RMC resumes with its checksum and fix intact");
        // Ignore binary payload, even one containing complete-looking NMEA.
        std::string fakeNmea = nmea("GNTXT,01,01,02,binary payload");
        std::vector<uint8_t> payload(fakeNmea.begin(), fakeNmea.end());
        GPSSerial.rx += frame(0x0A, 0x04, payload);
        GPSSerial.rx += sentences({1, 37.001, -122, 15, true})[0];
        GPSSerial.rx += sentences({2, 37.002, -122, 15, true})[0];
        loop();
        CHECK(gArmCount == 3 && gps.passedChecksum() == 4,
              "UBX payload is never NMEA; two RMC epochs in one drain each reach the trip FSM");
    }

    printf("G15 retries and readiness are bounded, with one final failure log\n");
    for (int response : {0, 1, 2}) {  // no NMEA, NMEA + silence, NMEA + immediate NAK
        resetWorld(); configureGps();
        uint32_t lastSendMs = 0;
        if (response) {
            GPSSerial.rx = nmea("GNTXT,01,01,02,ready");
            respondToGps([response, &lastSendMs](uint8_t cls, uint8_t id) {
                lastSendMs = g_millis;
                return response == 2 ? ack(cls, id, false) : std::string();
            });
        }
        bool prematureFallback = false;
        for (uint32_t ms = 0; ms <= 90000; ms += 100) {
            g_millis = ms; loop();
            if (gGpsConfig.state != GPS_CONFIG_DONE)
                prematureFallback |= gSpeedFallback || gpsSpeedTrusted(true) || logCount("NAV-PVT unavailable");
            else break;
        }
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 5,
              "stops after five attempts, including a receiver that never emits valid NMEA");
        CHECK(!prematureFallback && !gSpeedFallback && !gpsSpeedTrusted(true) &&
              logCount("NAV-PVT unavailable") == 0 && gNavPvtWaitMs == gGpsConfig.since,
              "all give-up paths keep speed untrusted and start the PVT wait at config completion");
        g_millis = gNavPvtWaitMs + NAV_PVT_FALLBACK_MS;
        serviceGpsSpeedFallback();
        CHECK(!gSpeedFallback && logCount("NAV-PVT unavailable") == 0,
              "giving up still allows the full ten-second PVT wait");
        ++g_millis; serviceGpsSpeedFallback(); gpsLoops();
        CHECK(gSpeedFallback && gpsSpeedTrusted(true) && logCount("NAV-PVT unavailable") == 1,
              "more than ten seconds after giving up enters fallback with exactly one warning");
        CHECK(GPSSerial.tx.size() == (response == 0 ? 0 : response == 1 ? 15 * 52 : 5 * 52) + 8,
              "config sends remain bounded; RF polling begins after giving up in both builds");
        if (response) CHECK(lastSendMs - gGpsConfig.started >= 32000,
                            "even immediate NAKs keep attempts available at least 32 seconds after startup");
        size_t sent = GPSSerial.tx.size();
        g_millis += 60000; gpsLoops();
        CHECK(GPSSerial.tx.size() == sent + 8 && logCount("not configured after 5 attempts") == 1 &&
              logCount("retrying in background") == 1 && logCount("GPS configured") == 0 &&
              logCount("NAV-PVT unavailable") == 1,
              "config stays stopped and logs failure once while RF polling continues");
    }

    printf("G16 readiness can arrive after the first three-second timeout\n");
    {
        resetWorld(); configureGps();
        g_millis = GPS_READY_MS - 2; loop();
        CHECK(gGpsConfig.state == GPS_WAIT_READY && GPSSerial.tx.empty(),
              "readiness timeout does not expire early");
        g_millis = GPS_READY_MS; loop();
        CHECK(gGpsConfig.state == GPS_RETRY && GPSSerial.tx.empty(),
              "three seconds without valid NMEA schedules a retry without sending UBX");
        uint32_t retryAt = gGpsConfig.since + GPS_CONFIG_RETRY_MS;
        GPSSerial.rx = navPvt(4000, 100) + sentences({4, 37, -122, 15, true})[0]; loop();
        CHECK(gArmCount == 1 && GPSSerial.tx.empty(),
              "new fixes still reach the FSM while waiting for the scheduled retry");
        ackGps(); g_millis = retryAt; gpsLoops();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 2,
              "late readiness configures successfully on the next loop attempt");
    }

    printf("G17 configuration deadlines survive millis rollover\n");
    {
        resetWorld(); g_millis = UINT32_MAX - 1000; configureGps();
        GPSSerial.rx = nmea("GNTXT,01,01,02,ready"); loop();
        for (int send = 0; send < 3; ++send) {
            g_millis = gGpsConfig.since + GPS_ACK_MS; loop();
        }
        CHECK(gGpsConfig.state == GPS_RETRY, "ACK timeouts reach the scheduled retry");
        uint32_t retryAt = gGpsConfig.since + GPS_CONFIG_RETRY_MS;
        g_millis = retryAt - 2; loop();
        CHECK(gGpsConfig.attempts == 1, "retry spacing is respected across wrap");
        ackGps(); g_millis = retryAt; gpsLoops();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 2,
              "retry succeeds after unsigned deadline wraps to a small millis value");
    }

    printf("G18 receiver emits NMEA but ignores UBX for the first 30 seconds\n");
    {
        resetWorld(); configureGps();
        respondToGps([](uint8_t cls, uint8_t id) {
            return g_millis - gGpsConfig.started >= 30000 ? ack(cls, id) : std::string();
        });
        bool prematureTrust = false;
        while (gGpsConfig.state != GPS_CONFIG_DONE && gT < 60) {
            run(15, 1);
            prematureTrust |= gSpeedFallback || gpsSpeedTrusted(true) || gLatestSpeedTrusted ||
                              gState != IDLE || gArmCount || gPendCount || !tripFiles().empty() ||
                              logCount("NAV-PVT unavailable");
        }
        CHECK(!prematureTrust && gNavPvtWaitMs >= 30000 && gNavPvtWaitMs <= g_millis,
              "slow cold-start config never trusts raw RMC, arms, records or warns before completion");
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 3 &&
              gGpsConfig.since - gGpsConfig.started >= 30000,
              "third attempt configures a receiver that stays unresponsive well after valid NMEA starts");
        CHECK(logCount("configured on attempt 3 (") == 1 && logCount("ms after config start") == 1 &&
              logCount("retrying in background") == 1 && logCount("not configured after") == 0,
              "reports the successful late attempt and elapsed time once");
        g_millis = gNavPvtWaitMs + NAV_PVT_FALLBACK_MS;
        serviceGpsSpeedFallback();
        CHECK(!gSpeedFallback && !gpsSpeedTrusted(true) && logCount("NAV-PVT unavailable") == 0,
              "late successful config starts its own full ten-second PVT wait");
        ++g_millis; serviceGpsSpeedFallback(); gpsLoops();
        CHECK(gSpeedFallback && gpsSpeedTrusted(true) && logCount("NAV-PVT unavailable") == 1,
              "late successful config without PVT enters fallback once after its deadline");
    }

    printf("G19 debug RF polling and receive demux\n");
    {
        resetWorld();
        for (GpsConfigState state : {GPS_CONFIG_OFF, GPS_WAIT_READY, GPS_WAIT_ACK, GPS_RETRY}) {
            gGpsConfig.state = state;
            gGpsConfig.since = g_millis = 60000;
            loop();
        }
        CHECK(GPSSerial.tx.empty() && !logCount("GPS RF:"), "no RF traffic during boot config or ACK waits");
        gGpsConfig.state = GPS_CONFIG_DONE;
        loop();
        CHECK(GPSSerial.tx == frame(0x0A, 0x38, {}) && !logCount("GPS RF:"),
              "first empty MON-RF poll starts immediately after config, without waiting");
        uint32_t firstPoll = gDebugRfPollMs;
        std::vector<uint8_t> payload(28, 0);
        payload[1] = 1; payload[5] = 1; payload[6] = 1; payload[7] = 2;
        payload[16] = 85; payload[19] = 10; payload[20] = 12;
        std::string packet = frame(0x0A, 0x38, payload);
        std::string rmc = sentences({0, 37, -122, 15, true})[0];
        size_t split = rmc.size() / 2;
        GPSSerial.rx += rmc.substr(0, split) + packet.substr(0, packet.size() - 1);
        loop();
        CHECK(!gDebugRf.valid && gArmCount == 0, "MON-RF and RMC stay pending until checksums complete");
        GPSSerial.rx += packet.back() + rmc.substr(split);
        loop();
        CHECK(gDebugRf.valid && gDebugRf.agcPct == 31 && gDebugRf.cw == 12 && gArmCount == 1,
              "MON-RF payload is retained and split NMEA resumes without changing the fix");
        g_millis = firstPoll + 29998; loop();
        CHECK(GPSSerial.tx.size() == 8 && !logCount("GPS RF:"), "no early RF poll or serial line");
        g_millis = firstPoll + 30000;
        GPSSerial.rx += sentences({30, 37, -122, 15, false})[0];
        loop();
        CHECK(GPSSerial.tx == frame(0x0A, 0x38, {}) + frame(0x0A, 0x38, {}) &&
              logCount("GPS RF: jam ok cw 12 noise 85 agc 31% ant DONTKNOW pwr DONTKNOW") == debugMode() &&
              logCount("fix V") == debugMode() && !gDebugRf.valid,
              "previous reply is consumed before the next poll; only debug logs a coordinate-free line");
        std::string bad = packet; bad.back() ^= 1;
        GPSSerial.rx += bad + frame(0x0A, 0x38, {0, 1, 0, 0}) +
                        frame(0x0A, 0x38, std::vector<uint8_t>(257, 0));
        loop();
        CHECK(!gDebugRf.valid, "bad checksum, wrong length and oversized packets cannot publish RF data");
        g_millis = gDebugRfPollMs + 30000; loop();
        CHECK(logCount("GPS RF:") == 2 * debugMode() && logCount("GPS RF: rf --") == debugMode(),
              "a missing valid reply prints rf -- instead of reusing an old sample");
        GPSSerial.rx += packet.substr(0, 12); loop();
        g_millis += 501;
        GPSSerial.rx += sentences({61, 37, -122, 15, true})[0]; loop();
        CHECK(gArmCount == 1 && !gDebugRf.valid, "truncated MON-RF times out and later NMEA still parses");
        payload.resize(52); payload[1] = 2; payload[29] = 3;
        GPSSerial.rx += frame(0x0A, 0x38, payload); loop();
        CHECK(gDebugRf.valid && gDebugRf.blocks == 2 && gDebugRf.jam == 1,
              "multiple RF blocks validate their full length and retain the first block");
        g_millis = UINT32_MAX - 1000; gDebugRfPollMs = g_millis;
        g_millis += 29999; serviceDebugRf();
        CHECK(logCount("GPS RF:") == 2 * debugMode() && GPSSerial.tx.size() == 24, "RF cadence does not fire early across millis rollover");
        ++g_millis; serviceDebugRf();
        CHECK(logCount("GPS RF:") == 3 * debugMode() && logCount("blocks 2") == debugMode() && GPSSerial.tx.size() == 32,
              "RF cadence survives rollover and reports an unexpected block count");
    }

    printf("G20 NAV-PVT decoding, framing and privacy\n");
    {
        resetWorld();
        const auto packet = navPvt(123456, 456, 12345, 4, 1, -1234);
        GPSSerial.rx = packet.substr(0, 48); loop();
        bool erased = true;
        for (size_t i = 24; i < 32; ++i) erased &= gGpsUbxRx.payload[i] == 0;
        CHECK(!gNavPvt.seen && erased, "partial PVT is not published and its position bytes are never retained");
        g_millis += 50;
        GPSSerial.rx += packet.substr(48, packet.size() - 49); loop();
        CHECK(!gNavPvt.seen, "split packet waits for both checksum bytes");
        GPSSerial.rx += packet.back(); loop();
        CHECK(gNavPvt.seen && gNavPvt.iTow == 123456 && gNavPvt.valid == 7 &&
              gNavPvt.fixType == 4 && gNavPvt.flags == 1 && gNavPvt.numSv == 12 &&
              gNavPvt.hAccMm == 12345 && gNavPvt.gSpeedMmps == -1234 && gNavPvt.sAccMmps == 456,
              "92-byte PVT decodes verified little-endian offsets, units and signed ground speed");
        auto received = gNavPvt.receivedMs;
        auto bad = navPvt(999, 999); bad.back() ^= 1;
        auto badA = navPvt(999, 999); badA[badA.size() - 2] ^= 1;
        GPSSerial.rx += bad + badA;
        for (size_t len : {size_t(0), size_t(91), size_t(93), size_t(256)})
            GPSSerial.rx += frame(0x01, 0x07, std::vector<uint8_t>(len, 0));
        g_millis += 100; loop();
        CHECK(gNavPvt.iTow == 123456 && gNavPvt.receivedMs == received,
              "bad checksum or wrong payload length cannot replace or refresh PVT");
        GPSSerial.rx += packet.substr(0, 40); loop();
        g_millis += 501; run(15, 1);
        CHECK(gState == IDLE && gps.passedChecksum() > 0,
              "truncated PVT does not swallow NMEA or replace the previous excessive hAcc");
        CHECK(logCount("QSRT") == 0 && logCount("abcd") == 0 &&
              logCount("37.000") == 0 && logCount("-122") == 0 && logCount("lat=") == 0 && logCount("lon=") == 0,
              "serial output never contains NAV-PVT sentinels or NMEA coordinates");
    }

    printf("G21 trust thresholds, fix flags, freshness and rollover\n");
    {
        resetWorld(); GPSSerial.rx = navPvt(0, 500); loop();
        CHECK(gpsSpeedTrusted(true) && gpsSpeedTrusted(false), "arming accepts exactly 0.5 m/s sAcc");
        GPSSerial.rx += navPvt(1000, 501); loop();
        CHECK(!gpsSpeedTrusted(true) && gpsSpeedTrusted(false), "0.501 m/s fails arming but passes the trip threshold");
        GPSSerial.rx += navPvt(2000, 1000); loop();
        CHECK(gpsSpeedTrusted(false), "trip accepts exactly 1.0 m/s sAcc");
        GPSSerial.rx += navPvt(3000, 1001); loop();
        CHECK(!gpsSpeedTrusted(false), "trip rejects sAcc above 1.0 m/s");
        for (uint8_t type : {0, 1, 2, 3, 4, 5}) {
            GPSSerial.rx += navPvt(4000, 100, 1000, type); loop();
            CHECK(gpsSpeedTrusted(true) == (type == 3 || type == 4), "only 3D or combined fixes are trusted");
        }
        GPSSerial.rx += navPvt(5000, 100, 1000, 3, 0); loop();
        CHECK(!gpsSpeedTrusted(true), "gnssFixOK is required even for 3D with small sAcc");
        g_millis = UINT32_MAX - 1000;
        GPSSerial.rx += navPvt(6000, 100); loop();
        auto received = gNavPvt.receivedMs;
        g_millis = received + NAV_PVT_FRESH_MS;
        CHECK(gpsSpeedTrusted(true), "1500 ms arrival window includes its boundary across millis wrap");
        ++g_millis;
        CHECK(!gpsSpeedTrusted(true) && !gSpeedFallback, "1501 ms is stale; it cannot silently trust RMC yet");
        g_millis = received + NAV_PVT_FALLBACK_MS; serviceGpsSpeedFallback();
        CHECK(!gSpeedFallback, "fallback waits for more than ten seconds across millis wrap");
        ++g_millis; serviceGpsSpeedFallback();
        CHECK(gSpeedFallback && gpsSpeedTrusted(true), "fallback starts after the ten-second deadline across wrap");
    }

    printf("G22 indoor noise cannot arm; a reliable drive records normally\n");
    {
        resetWorld(); gNavPvtWaitMs = 0;
        run(4.65f, 40, true, false, 2500); // 10.4 mph: bench's worst false speed
        CHECK(gState == IDLE && !gArmCount && tripFiles().empty(), "sustained indoor-like false speed never enters the arming buffer");
        run(15, 5, true, false, 500);
        CHECK(gState == ARMING && gArmCount == 5, "reliable speeds start the normal arming window");
        run(15, 1, true, false, 501);
        CHECK(gState == IDLE && !gArmCount, "untrusted arming fix resets the whole window");
        run(15, 60, true, false, 500); run(0, kCooldownSeconds + 20, true, false, 1000);
        auto files = tripFiles();
        CHECK(files.size() == 1 && gState == IDLE && gTripMeters > 850 && gTripMeters < 910,
              "small-sAcc drive arms, accumulates its usual distance and finalizes");
        if (files.size() == 1) CHECK(trkpts(g_disk.files[files[0]]).size() == 60 + kCooldownSeconds + 1,
                                    "all 60 moving and trusted cooldown points are preserved");
        CHECK(logCount("fallback") == 0, "continuous PVT prevents fallback throughout the drive");
        dump("G22");
    }

    printf("G23 untrusted mid-trip fixes end via cooldown without recording noise\n");
    {
        resetWorld(); run(15, 60, true, false, 100);
        const auto path = tripFiles()[0];
        const double meters = gTripMeters;
        const auto lastAccepted = gLastFix.monoMs;
        run(4.65f, 1, true, false, 2500);
        CHECK(gState == COOLDOWN && trkpts(g_disk.files[path]).size() == 60 && gTripMeters == meters,
              "first untrusted moving fix enters cooldown without writing or counting it");
        run(4.65f, kCooldownSeconds - 1, true, false, 2500);
        CHECK(gState == COOLDOWN && gTripMeters == meters && gLastFix.monoMs == lastAccepted &&
              gLastFixMonoMs > lastAccepted,
              "rejected fixes advance fix receipt time but never the last accepted position");
        run(4.65f, 1, true, false, 2500);
        CHECK(gState == IDLE && trkpts(g_disk.files[path]).size() == 60 &&
              g_disk.files[path].find("</gpx>") != std::string::npos,
              "five-minute untrusted stretch finalizes the trip through normal cooldown");
        dump("G23");
    }

    printf("G24 rejected stretches preserve segment gaps and break distance continuity\n");
    {
        resetWorld(); run(15, 60, true, false, 100);
        double meters = gTripMeters;
        run(20, 2, true, false, 2500); run(15, 3, true, false, 100);
        CHECK(gState == ACTIVE && fabs(gTripMeters - meters - 85.0) < 0.5,
              "three fixes confirm resumption and count the straight line from the last written fix, as the server does");
        meters = gTripMeters;
        run(20, 7, true, false, 2500); run(15, 4, true, false, 100); endTrip();
        const auto& d = g_disk.files.begin()->second;
        size_t split = d.find("</trkseg><trkseg>");
        CHECK(trkpts(d).size() == 67 && split != std::string::npos &&
              trkpts(d.substr(0, split)).size() == 63 &&
              d.find("</trkseg><trkseg>", split + 1) == std::string::npos,
              "only trusted points enter GPX and the first one after >5 s skipped starts a segment");
        CHECK(gTripMeters > meters + 44 && gTripMeters < meters + 46,
              "the >5 s gap is not bridged; only the three steps after it add distance");
        dump("G24");
    }

    printf("G25 disappearing fixes retain the five-minute watchdog\n");
    for (bool stopped : {false, true}) {
        resetWorld(); run(15, 60, true, false, 100);
        if (stopped) run(4.65f, 1, true, false, 2500);
        const uint32_t last = gLastFixMonoMs;
        // Services run before the idle pause advances the simulated clock.
        g_millis = last + FIX_LOSS_END_MS - 1; loop();
        CHECK(gState == (stopped ? COOLDOWN : ACTIVE),
              "neither trip state ends before the watchdog exceeds five minutes since the last RMC");
        g_millis = last + FIX_LOSS_END_MS; loop();
        CHECK(gState == (stopped ? COOLDOWN : ACTIVE), "fix-loss boundary itself remains inclusive");
        g_millis = last + FIX_LOSS_END_MS + 1; loop();
        CHECK(gState == IDLE && logCount("No GPS fix for 5 min") == 1,
              "complete fix loss still finalizes with no further GPS bytes");
    }

    printf("G26 fallback transitions and old RMC-only behavior\n");
    {
        resetWorld(); g_millis = 5000; ackGps(); configureGps();
        GPSSerial.rx = nmea("GNTXT,01,01,02,ready"); gpsLoops();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gNavPvtWaitMs >= 5000 && gNavPvtWaitMs <= g_millis,
              "successful config records a nonzero PVT wait start");
        g_millis = gNavPvtWaitMs + NAV_PVT_FALLBACK_MS;
        serviceGpsSpeedFallback();
        CHECK(!gSpeedFallback && !gpsSpeedTrusted(true) && !logCount("fallback"),
              "successful config gives NAV-PVT the full ten seconds after config end");
        ++g_millis; serviceGpsSpeedFallback(); gpsLoops();
        CHECK(gSpeedFallback && logCount("WARNING: GPS NAV-PVT unavailable") == 1,
              "missing NAV-PVT logs exactly one warning on fallback entry");
        gT = 16; run(15, 60); run(0, kCooldownSeconds + 20);
        auto files = tripFiles();
        CHECK(files.size() == 1 && trkpts(g_disk.files[files[0]]).size() == 60 + kCooldownSeconds + 1 && gState == IDLE &&
              logCount("WARNING: GPS NAV-PVT unavailable") == 1,
              "RMC-only fallback preserves the legacy trip and every point without warning spam");
        GPSSerial.rx += navPvt(999, 2500); loop(); gpsLoops();
        CHECK(!gSpeedFallback && !gpsSpeedTrusted(true) && logCount("NAV-PVT returned") == 1,
              "PVT return logs once and immediately restores gating, even for an inaccurate fix");
        g_millis = gNavPvt.receivedMs + NAV_PVT_FALLBACK_MS + 1; loop(); gpsLoops();
        CHECK(gSpeedFallback && logCount("WARNING: GPS NAV-PVT unavailable") == 2,
              "another outage emits one new warning for the new transition");
        dump("G26");
    }

    printf("G27 PVT after RMC and stale-but-not-fallback samples\n");
    {
        resetWorld(); gNavPvtWaitMs = 0;
        run(15, 60, true, false, 100, true);
        CHECK(gState == ACTIVE && gTripMeters > 850,
              "PVT after RMC supports normal arming using the bounded previous-epoch sample");
        size_t count = trkpts(g_disk.files.begin()->second).size();
        g_millis = gNavPvt.receivedMs + NAV_PVT_FRESH_MS + 1;
        GPSSerial.rx += sentences({61, gLat, gLon, 15, true})[0]; loop();
        CHECK(gState == COOLDOWN && trkpts(g_disk.files.begin()->second).size() == count,
              "stale accuracy skips the whole point and treats speed as zero before fallback");
    }

    printf("G28 VALSET uses the same NAK and timeout retry machinery\n");
    for (bool nak : {false, true}) {
        resetWorld(); configureGps();
        respondToGps([nak](uint8_t cls, uint8_t id) {
            if (gGpsConfig.attempts == 1)
                return nak ? ack(cls, id, false) : std::string();
            return ack(cls, id);
        });
        GPSSerial.rx = nmea("GNTXT,01,01,02,ready"); gpsLoops();
        if (!nak) {
            for (int i = 0; i < 3; ++i) { g_millis = gGpsConfig.since + GPS_ACK_MS; loop(); }
        }
        CHECK(gGpsConfig.state == GPS_RETRY && GPSSerial.tx.size() == (nak ? 52 : 156),
              "VALSET NAK stops the attempt; missing ACK retries only up to the existing send limit");
        g_millis = gGpsConfig.since + GPS_CONFIG_RETRY_MS; gpsLoops();
        CHECK(gGpsConfig.state == GPS_CONFIG_DONE && gGpsConfig.attempts == 2,
              "next complete attempt reconfigures and ACKs NAV-PVT successfully");
    }

    if (debugMode()) {
        printf("G29 coordinate-free accuracy diagnostics and rejected speed marker\n");
        {
            resetWorld(); gGpsConfig.state = GPS_CONFIG_DONE;
            run(4.65f, 31, true, false, 2500, false, 3, 1, 12345);
            CHECK(logCount("sAcc 2.50 m/s hAcc 12.3 m") == 1 && logCount("37.000") == 0 && logCount("-122") == 0,
                  "30 s GPS RF line includes only speed/horizontal accuracy, never position");
            DebugStatus s; s.mph = 3.3; s.speedTrusted = gLatestSpeedTrusted;
            char lines[8][22]; formatDebugStatus(s, lines);
            CHECK(!strcmp(lines[3], "Speed 3.3? mph"), "untrusted OLED speed has a question mark");
            s.mph = 1e9; formatDebugStatus(s, lines);
            CHECK(!strcmp(lines[3], "Speed 999.9? mph"), "worst-case untrusted speed remains bounded");
            for (const auto& line : lines) CHECK(strlen(line) <= 21, "every OLED line fits 21 characters");
            g_millis = gDebugRfPollMs + 30000; loop();
            CHECK(logCount("sAcc -- m/s hAcc -- m") == 1, "missing/stale PVT reports unknown accuracy");
        }
    }


    printf("G30 horizontal accuracy boundaries and indoor noise\n");
    {
        resetWorld(); gNavPvtWaitMs = 0;
        for (uint32_t hAcc : {7500u, 9900u, 11400u, 21000u, 21400u})
            run(4.65f, 20, true, false, 290, false, 3, 1, hAcc);
        CHECK(gState == IDLE && !gArmCount && tripFiles().empty(),
              "indoor hAcc cannot arm despite good sAcc and sustained false speeds above 5 mph");
        GPSSerial.rx += navPvt(0, 500, 5000); loop();
        CHECK(gpsSpeedTrusted(true), "arming accepts exactly 5.0 m hAcc and 0.5 m/s sAcc");
        GPSSerial.rx += navPvt(0, 100, 5001); loop();
        CHECK(!gpsSpeedTrusted(true) && gpsSpeedTrusted(false), "5.001 m fails only the arming hAcc gate");
        GPSSerial.rx += navPvt(0, 1000, 10000); loop();
        CHECK(gpsSpeedTrusted(false), "trip accepts exactly 10.0 m hAcc and 1.0 m/s sAcc");
        GPSSerial.rx += navPvt(0, 100, 10001); loop();
        CHECK(!gpsSpeedTrusted(false), "trip rejects 10.001 m hAcc even with good sAcc");
        run(15, 5, true, false, 100);
        CHECK(gState == ARMING, "open-sky hAcc starts arming");
        run(15, 1, true, false, 100, false, 3, 1, 5001);
        CHECK(gState == IDLE && !gArmCount, "hAcc rejection resets an existing arming window");
    }

    printf("G31 garage noise cannot extend cooldown or add distance\n");
    {
        resetWorld(); run(15, 60, true, false, 100);
        const auto path = std::string(gTripPath);
        const double meters = gTripMeters;
        run(0, 1, true, false, 100);
        const auto coolT0 = gCoolT0;
        const double parkedLat = gLat;
        // Repeated bounded noisy bursts with stops never reach 30 m and drop at deadline.
        for (int i = 0; i < kCooldownSeconds / 10; ++i) {
            run(1.4f, 2, true, false, 400, false, 3, 1, 9000);
            gLat = parkedLat;
            run(0, 8, true, false, 400, false, 3, 1, 9000);
        }
        CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == COOL_MS &&
              gCoolT0 == coolT0 && gTripMeters == meters,
              "garage noise finalizes at the original five-minute deadline with unchanged distance");
        CHECK(trkpts(g_disk.files[path]).size() == 61 &&
              g_disk.files[path].find("</gpx>") != std::string::npos,
              "unconfirmed held run of noisy moving and later stopped fixes is dropped at deadline");
        dump("G31");
    }

    printf("G32 three moving fixes resume across rejected/stopped fixes and count what they write\n");
    {
        resetWorld(); run(15, 60, true, false, 100); run(0, 1, true, false, 100);
        const auto path = std::string(gTripPath);
        const auto coolT0 = gCoolT0;
        const double meters = gTripMeters;
        run(15, 2, true, false, 100);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 2 && gTripMeters == meters,
              "two moving fixes leave cooldown and distance unchanged");
        run(15, 1, true, false, 100, false, 3, 1, 10001);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 2 && gCoolT0 == coolT0,
              "untrusted moving fix stays unrecorded and keeps the held run without extending deadline");
        run(0, 1, true, false, 100);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 3 && gCoolT0 == coolT0,
              "trusted stopped fix joins the held run without clearing it or confirming");
        run(15, 1, true, false, 100);
        CHECK(gState == ACTIVE && gResumeFixes == RESUME_FIXES && gResumeCount == 0 && fabs(gTripMeters - meters - 60.0) < 0.5 &&
              trkpts(g_disk.files[path]).size() == 65,
              "third trusted moving fix >=30 m resumes, writes moving+stopped fixes and counts their distance");
        const double resumed = gTripMeters;
        run(15, 1, true, false, 100);
        CHECK(gTripMeters > resumed + 14 && gTripMeters < resumed + 16,
              "the step after the confirming fix counts once");
        endTrip(); dump("G32");
    }

    printf("G33 RMC epochs survive variable processing delays and clock drift\n");
    {
        resetWorld(); run(15, 12);
        g_epochBaseMs += 20000; // drift, with GPS clock sync still rate limited
        const uint32_t arrivals[] = {12000, 14050, 14100, 15000, 17050, 17100};
        for (int i = 0; i < 6; ++i) {
            auto ss = sentences({12 + i, gLat, gLon, 15, true});
            // A GSV burst ahead of RMC models delayed processing at 9600 baud.
            g_millis = arrivals[i];
            GPSSerial.rx += ss[4] + ss[5] + ss[6] + ss[0]; loop();
        }
        endTrip();
        auto pts = trkpts(g_disk.files.begin()->second);
        bool exact = pts.size() == 18;
        for (size_t i = 0; i < pts.size(); ++i) {
            char want[32]; snprintf(want, sizeof want, "2026-04-14T14:30:%02uZ", unsigned(i));
            exact &= field(pts[i], "time") == want;
        }
        CHECK(exact, "every 1 Hz point has exact 1 s epoch steps despite a delayed GSV burst and RTC drift");
        dump("G33");
    }

    printf("G34 same-sentence dates, midnight rollover and fractional formatting\n");
    for (const char* talker : {"GNRMC", "GPRMC"}) {
        resetWorld(); run(15, 12);
        g_millis += 1000; GPSSerial.rx += rmc("235959.99", "140426", talker); loop();
        // A new GGA time must not mix with the previous RMC date.
        g_millis += 1000;
        GPSSerial.rx += nmea("GNGGA,000000.55," + coord(gLat, true) + "," + coord(gLon, false) +
                            ",1,09,0.90,12.5,M,-30.0,M,,"); loop();
        GPSSerial.rx += rmc("000000.00", "150426", talker); loop();
        for (const char* t : {"000001.01", "000002.10", "000003.25", "000004.99", "000005"}) {
            g_millis += 1000; GPSSerial.rx += rmc(t, "150426", talker); loop();
        }
        endTrip();
        auto pts = trkpts(g_disk.files.begin()->second);
        const char* expected[] = {"2026-04-14T23:59:59.990Z", "2026-04-15T00:00:00Z",
            "2026-04-15T00:00:01.010Z", "2026-04-15T00:00:02.100Z",
            "2026-04-15T00:00:03.250Z", "2026-04-15T00:00:04.990Z", "2026-04-15T00:00:05Z"};
        bool exact = pts.size() == 19;
        for (size_t i = 0; i < 7 && 12 + i < pts.size(); ++i)
            exact &= field(pts[12 + i], "time") == expected[i];
        CHECK(exact, "GN/GP RMC uses its matching date, whole seconds or three fractional digits including leading zeros");
        dump(talker);
    }

    printf("G35 invalid RMC date/time stays untimed even with a synchronized clock\n");
    for (const char* talker : {"GNRMC", "GPRMC"}) {
        resetWorld(); run(15, 12);
        const std::pair<const char*, const char*> invalid[] = {
            {"143012.00", ""}, {"", "140426"}, {"", ""}, {"bad", "140426"},
            {"250000.00", "140426"}, {"143015.00", "000026"},
            {"143016.", "140426"}, {"143016.xy", "140426"}};
        for (const auto& fields : invalid) {
            g_millis += 1000;
            GPSSerial.rx += rmc(fields.first, fields.second, talker); loop();
            CHECK(gClockSet && !gLastFix.hasUtc, "cached date/time or system UTC cannot supply an invalid RMC epoch");
        }
        // Flushing on the next valid epoch must not retroactively time them.
        g_millis += 1000; GPSSerial.rx += rmc("143020.50", "140426", talker); loop();
        g_millis += 1000; GPSSerial.rx += rmc("", "", talker); loop();
        endTrip(); // flush the remaining untimed tail with system UTC set
        auto pts = trkpts(g_disk.files.begin()->second);
        bool exact = pts.size() == 22;
        for (size_t i = 12; i < pts.size(); ++i)
            exact &= field(pts[i], "time") == (i == 20 ? "2026-04-14T14:30:20.500Z" : "");
        CHECK(exact, "both timed-fix flush and trip-end flush preserve missing times and point order");
        dump((std::string("G35_") + talker).c_str());
    }

    printf("RMC calendar and the 2038 epoch boundary (#813)\n");
    {
        resetWorld(); run(15, 12);
        for (const char* date : {"310426", "290227", "300228"}) {
            g_millis += 1000; GPSSerial.rx += rmc("031405.00", date); loop();
            CHECK(!gLastFix.hasUtc, "an impossible calendar date leaves the point untimed");
        }
        g_millis += 1000; GPSSerial.rx += rmc("031408.25", "190138"); loop();
        CHECK(gLastFix.hasUtc && gLastFix.utcMs == 2147483648250ULL,
              "RMC retains centiseconds beyond signed 32-bit Unix time");
        g_millis += 1000; GPSSerial.rx += rmc("000000.00", "290240"); loop();
        CHECK(gLastFix.hasUtc && gLastFix.utcMs == 2214086400000ULL, "leap day is accepted");
    }

    printf("G36 a 190-second red light stays one trip; a five-minute park ends it\n");
    {
        CHECK(COOL_MS == 300000 && FIX_LOSS_END_MS == COOL_MS,
              "stopped cooldown and independent fix-loss watchdog are both five minutes");
        resetWorld(); run(15, 60, true, false, 100);
        const auto path = std::string(gTripPath);
        const double meters = gTripMeters;
        run(0, 1, true, false, 100);
        const auto coolT0 = gCoolT0;
        run(0, 190, true, false, 100);
        CHECK(gState == COOLDOWN && gLastFixMonoMs - coolT0 == 190000 &&
              gTripPath == path && tripFiles().size() == 1 && !logCount("Trip finalized") &&
              gTripMeters == meters,
              "190 seconds at zero speed preserves the same open trip without adding distance");
        run(15, 2, true, false, 100);
        CHECK(gState == COOLDOWN && gCoolT0 == coolT0,
              "two trusted moving fixes after the long red light still cannot resume");
        run(15, 1, true, false, 100);
        CHECK(gState == ACTIVE && gTripPath == path && tripFiles().size() == 1 && fabs(gTripMeters - meters - 45.0) < 0.5,
              "the third trusted moving fix resumes the same trip and counts the 45 m pull-away");
        run(15, 30, true, false, 100);
        run(0, 1, true, false, 100);
        const auto parkT0 = gCoolT0;
        run(0, 299, true, false, 100);
        CHECK(gState == COOLDOWN && gLastFixMonoMs - parkT0 == 299000,
              "a fresh stop stays open just before five minutes with valid fixes arriving");
        run(0, 2, true, false, 100);
        CHECK(gState == IDLE && gLastFixMonoMs - parkT0 > 300000 &&
              tripFiles().size() == 1 && logCount("Trip finalized") == 1 &&
              !logCount("No GPS fix for 5 min") &&
              g_disk.files[path].find("</gpx>") != std::string::npos,
              "a stop beyond five minutes leaves one closed trip via cooldown, without triggering fix-loss");
        dump("G36");
    }

    printf("G39 parked noise (wander under 20.4 m) never confirms or writes >2 mph fixes (#897, #898, #906)\n");
    for (int mode = 0; mode < 2; ++mode) {
        const int sAcc = mode == 0 ? 600 : 200;        // >0.5 m/s or <=0.5 m/s
        const uint32_t hAcc = mode == 0 ? 2000 : 7000; // <=5 m or >5 m (both pass in-trip gate)
        resetWorld(); run(15, 60, true, false, 100);
        const auto path = std::string(gTripPath);
        const double meters = gTripMeters;
        run(0, 1, true, false, 100);
        const auto coolT0 = gCoolT0;
        const double parkedLat = gLat;
        // Stopped fixes before any moving fix still write straight away.
        run(0, 2, true, false, sAcc, false, 3, 1, hAcc);
        CHECK(gState == COOLDOWN && gResumeCount == 0 && trkpts(g_disk.files[path]).size() == 63,
              "stopped fixes before a held run write straight away");
        // Wander up to 18 m (under 20.4 m max observed parked span) with misleading >2 mph speed.
        run(3.0f, 4, true, false, sAcc, false, 3, 1, hAcc);
        CHECK(gState == COOLDOWN && gResumeFixes == 4 && gResumeCount == 4 && gCoolT0 == coolT0 &&
              trkpts(g_disk.files[path]).size() == 63,
              "burst of 4 in-trip-trusted moving fixes within 20.4 m stays held");
        gLat = parkedLat;
        run(0, 4, true, false, sAcc, false, 3, 1, hAcc);
        CHECK(gState == COOLDOWN && gResumeFixes == 4 && gResumeCount == 6 && gCoolT0 == coolT0 &&
              trkpts(g_disk.files[path]).size() == 63,
              "stopped fixes after a held run starts join the buffer (collapsed) instead of writing");
        for (int i = 1; i < kCooldownSeconds / 10; ++i) {
            // Oscillate both north and south within +-10 m (<20.4 m span) of the anchor.
            gLat = parkedLat + (i % 2 ? -9.0 : 0.0) / 111320.0;
            run(3.0f, 6, true, false, sAcc, false, 3, 1, hAcc);
            gLat = parkedLat;
            run(0, 4, true, false, sAcc, false, 3, 1, hAcc);
        }
        CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == COOL_MS &&
              gCoolT0 == coolT0 && gTripMeters == meters,
              "parked noise wander finalizes at the original five-minute deadline");
        const auto pts = trkpts(g_disk.files[path]);
        bool allStopped = pts.size() == 63;
        for (size_t i = 60; i < pts.size(); ++i) allStopped &= field(pts[i], "speed") == "0.00";
        CHECK(allStopped && g_disk.files[path].find("</gpx>") != std::string::npos,
              "only pre-run stopped fixes are recorded; zero >2 mph garage points written");
        dump(mode == 0 ? "G39_sacc" : "G39_hacc");
    }

    printf("G40 stops/rejected fixes keep held run, confirm writes in order, deadline drops run (#906)\n");
    {
        resetWorld(); run(15, 60, true, false, 100);
        const auto path = std::string(gTripPath);
        const double meters = gTripMeters;
        run(0, 1, true, false, 100);
        const auto coolT0 = gCoolT0;
        // Stopped fixes before any moving fix write straight away.
        run(0, 2, true, false, 800, false, 3, 1, 8000);
        CHECK(gState == COOLDOWN && gResumeCount == 0 && trkpts(g_disk.files[path]).size() == 63,
              "initial stopped cooldown fixes write straight away");
        // First short creep (10 m, 2 moving fixes): stays held.
        run(5, 2, true, false, 500, false, 3, 1, 5000);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 2 &&
              trkpts(g_disk.files[path]).size() == 63,
              "two moving fixes stay held without writing to GPX");
        // Stop inside the held run: joins buffer (collapsed to first & last) and does NOT clear it.
        run(0, 6, true, false, 800, false, 3, 1, 8000);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 4 && gCoolT0 == coolT0 &&
              trkpts(g_disk.files[path]).size() == 63,
              "stop inside a held run joins the buffer without clearing it or writing to disk");
        // Rejected fixes (failing in-trip gate) stay unrecorded and do NOT clear the held run.
        run(5, 1, true, false, 1001, false, 3, 1, 4000);
        run(5, 1, true, false, 400, false, 3, 1, 10001);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 4 && gCoolT0 == coolT0 &&
              trkpts(g_disk.files[path]).size() == 63,
              "rejected fixes stay unrecorded and do not clear the held run");
        // Second creep crosses 30 m (10 + 5 + 5 + 11 = 31 m > 30 m after haversine rounding).
        run(11, 1, true, false, 800, false, 3, 1, 8000);
        const auto& d = g_disk.files[path];
        const auto pts = trkpts(d);
        CHECK(gState == ACTIVE && gResumeCount == 0 && fabs(gTripMeters - meters - 31.0) < 0.5 && pts.size() == 68,
              "confirming fix resumes and writes all 5 held fixes (moving + collapsed stop + confirming)");
        CHECK(pts.size() == 68 &&
              field(pts[63], "speed") == "5.00" && field(pts[64], "speed") == "5.00" &&
              field(pts[65], "speed") == "0.00" && field(pts[66], "speed") == "0.00" &&
              field(pts[67], "speed") == "11.00",
              "flushed run preserves moving and stopped fixes in exact sequence");
        bool strictlyOrdered = pts.size() == 68;
        for (size_t i = 63; i < pts.size(); ++i)
            strictlyOrdered &= field(pts[i - 1], "time") < field(pts[i], "time");
        CHECK(strictlyOrdered, "flushed stopped and moving fixes are strictly chronological");
        const double resumed = gTripMeters;
        run(12, 1, true, false, 100);
        CHECK(gTripMeters > resumed + 11 && gTripMeters < resumed + 13,
              "firmware distance continues from the confirming fix");
        // Fresh cooldown: deadline drops a held run containing both moving and stopped fixes.
        run(0, 1, true, false, 100);
        const auto cool2 = gCoolT0;
        CHECK(gState == COOLDOWN && cool2 > coolT0, "later stop starts a fresh cooldown");
        run(0, kCooldownSeconds - 10, true, false, 100);
        const size_t beforeHold = trkpts(g_disk.files[path]).size();
        run(5, 2, true, false, 100);   // 10 m moving, held
        run(0, 7, true, false, 100);   // 7 s stopped, held
        CHECK(gState == COOLDOWN && gResumeCount == 4 && trkpts(g_disk.files[path]).size() == beforeHold,
              "moving + stopped held run near deadline remains unwritten");
        run(25, 1, true, false, 100);  // at exact 300 s deadline, even at >=30 m
        CHECK(gState == IDLE && gLastFixMonoMs - cool2 == COOL_MS &&
              gResumeCount == 0 && gResumeFixes == 0 &&
              trkpts(g_disk.files[path]).size() == beforeHold &&
              g_disk.files[path].find("</gpx>") != std::string::npos,
              "cooldown deadline beats a confirming fix and drops both moving and stopped held fixes");
        dump("G40");
    }

    printf("G41 RMC-only speed fallback keeps held run across a stop and confirms in time order\n");
    {
        resetWorld();
        g_millis = NAV_PVT_FALLBACK_MS + 1000;
        serviceGpsSpeedFallback();
        CHECK(gSpeedFallback, "entered RMC-only fallback without NAV-PVT");
        gT = 16;
        run(15, 60);
        const auto path = std::string(gTripPath);
        const double meters = gTripMeters;
        run(0, 1);
        const auto coolT0 = gCoolT0;
        run(12, 2);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 2 &&
              trkpts(g_disk.files[path]).size() == 61,
              "fallback holds moving cooldown fixes before resume confirms");
        run(0, 1);
        CHECK(gState == COOLDOWN && gResumeFixes == 2 && gResumeCount == 3 && gCoolT0 == coolT0 &&
              trkpts(g_disk.files[path]).size() == 61,
              "fallback keeps held run across a stop without writing early");
        run(12, 1);
        const auto pts = trkpts(g_disk.files[path]);
        CHECK(gState == ACTIVE && fabs(gTripMeters - meters - 36.0) < 0.5 && pts.size() == 65 &&
              field(pts[61], "speed") == "12.00" && field(pts[62], "speed") == "12.00" &&
              field(pts[63], "speed") == "0.00" && field(pts[64], "speed") == "12.00" &&
              field(pts[61], "time") < field(pts[62], "time") &&
              field(pts[62], "time") < field(pts[63], "time") &&
              field(pts[63], "time") < field(pts[64], "time"),
              "third fallback moving fix confirms and writes moving+stopped+moving in time order");
        const double resumed = gTripMeters;
        run(12, 1);
        CHECK(gTripMeters > resumed + 11 && gTripMeters < resumed + 13,
              "fallback resume continues distance from the confirming fix");
        endTrip();
        dump("G41");
    }

    printf("G42 overflow behaviour: stop HDOP collapse, >1 Hz moving thinning, parked noise safe (#906)\n");
    {
        auto normIso = [](std::string t) {
            // Whole seconds omit .000, and '.' < 'Z' in ASCII; pad so string '<' matches time order.
            if (!t.empty() && t.back() == 'Z' && t.find('.') == std::string::npos)
                t.insert(t.size() - 1, ".000");
            return t;
        };
        auto makeFix = [](uint32_t monoMs, uint64_t utcMs, double lat, double lon,
                          float speed, float hdop, bool newSeg = false) {
            Fix f{};
            f.lat = lat; f.lon = lon; f.speedMps = speed; f.hdop = hdop;
            f.hasUtc = true; f.newSegment = newSeg;
            f.speedTrusted = true; f.startTrusted = false;
            f.utcMs = utcMs; f.monoMs = monoMs;
            return f;
        };

        // Subtest A: stopped-run collapsing keeps first, last, good-HDOP endpoints and segment breaks.
        resetWorld(); run(15, 60, true, false, 100); run(0, 1, true, false, 100);
        const double baseLat = gLat;
        uint32_t mono = gLastFix.monoMs;
        uint64_t utc = gLastFix.utcMs;
        tripFsmOnFix(makeFix(mono += 1000, utc += 1000, baseLat + 5.0 / 111320.0, gLon, 5.0f, 1.0f));
        tripFsmOnFix(makeFix(mono += 1000, utc += 1000, baseLat + 10.0 / 111320.0, gLon, 5.0f, 1.0f));
        // Stopped run: bad HDOP first (8.0), good HDOPs (1.0) with a 6 s gap in the middle, bad HDOP last (8.0).
        tripFsmOnFix(makeFix(mono += 1000, utc += 1000, baseLat + 10.0 / 111320.0, gLon, 0.0f, 8.0f));
        tripFsmOnFix(makeFix(mono += 1000, utc += 1000, baseLat + 10.0 / 111320.0, gLon, 0.0f, 1.0f));
        tripFsmOnFix(makeFix(mono += 1000, utc += 1000, baseLat + 10.0 / 111320.0, gLon, 0.0f, 1.0f));
        tripFsmOnFix(makeFix(mono += 6000, utc += 6000, baseLat + 10.0 / 111320.0, gLon, 0.0f, 1.0f)); // >5 s gap
        tripFsmOnFix(makeFix(mono += 1000, utc += 1000, baseLat + 10.0 / 111320.0, gLon, 0.0f, 8.0f));
        CHECK(gState == COOLDOWN && gResumeCount == 6 &&
              gResumeBuf[2].hdop == 8.0f && gResumeBuf[3].hdop == 1.0f &&
              gResumeBuf[4].hdop == 1.0f && gResumeBuf[4].newSegment && gResumeBuf[5].hdop == 8.0f,
              "stopped-run collapse retains high-HDOP endpoints, good-HDOP neighbours, and segment breaks");
        // Another good-HDOP stopped fix supersedes the trailing good+bad pair and carries the segment break.
        tripFsmOnFix(makeFix(mono += 1000, utc += 1000, baseLat + 10.0 / 111320.0, gLon, 0.0f, 1.0f));
        CHECK(gState == COOLDOWN && gResumeCount == 5 &&
              gResumeBuf[2].hdop == 8.0f && gResumeBuf[3].hdop == 1.0f &&
              gResumeBuf[4].hdop == 1.0f && gResumeBuf[4].newSegment,
              "later good-HDOP stopped fix collapses trailing bad-HDOP pair while carrying newSegment");
        endTrip();

        // Subtest B: parked noise overflowing RESUME_CAPACITY at 5 Hz never writes or confirms.
        resetWorld(); run(15, 60, true, false, 100); run(0, 1, true, false, 100);
        const auto parkPath = std::string(gTripPath);
        const auto parkDeadline = gCoolT0;
        const double parkedLat = gLat;
        mono = gLastFix.monoMs; utc = gLastFix.utcMs;
        for (size_t i = 0; i < RESUME_CAPACITY + 100; ++i) {
            const double lat = parkedLat + (i % 2 ? 10.0 : -10.0) / 111320.0; // 20.0 m < 20.4 m
            tripFsmOnFix(makeFix(mono += 200, utc += 200, lat, gLon, 3.0f, 1.2f));
        }
        CHECK(gState == COOLDOWN && gResumeCount > 1 && gResumeCount < RESUME_CAPACITY &&
              gCoolT0 == parkDeadline && trkpts(g_disk.files[parkPath]).size() == 61,
              "5 Hz parked noise beyond RESUME_CAPACITY thins in memory without writing or extending deadline");
        tripFsmOnFix(makeFix(parkDeadline + COOL_MS, utc + 300000, parkedLat, gLon, 3.0f, 1.2f));
        CHECK(gState == IDLE && gResumeCount == 0 && gResumeFixes == 0 &&
              trkpts(g_disk.files[parkPath]).size() == 61 &&
              g_disk.files[parkPath].find("</gpx>") != std::string::npos,
              "deadline drops thinned parked noise completely with zero >2 mph points written");

        // Subtest C: real slow driving overflowing RESUME_CAPACITY at 5 Hz keeps early path and confirms.
        resetWorld(); run(15, 60, true, false, 100); run(0, 1, true, false, 100);
        const auto creepPath = std::string(gTripPath);
        const double startLat = gLat;
        const double meters = gTripMeters;
        mono = gLastFix.monoMs; utc = gLastFix.utcMs;
        const uint64_t firstHeldUtc = utc + 200;
        for (size_t i = 1; i <= RESUME_CAPACITY + 30; ++i) {
            const double lat = startLat + (0.085 * i) / 111320.0; // 350 * 0.085 = 29.75 m < 30 m
            tripFsmOnFix(makeFix(mono += 200, utc += 200, lat, gLon, 1.5f, 1.0f));
        }
        CHECK(gState == COOLDOWN && gResumeCount < RESUME_CAPACITY &&
              gResumeBuf[0].utcMs == firstHeldUtc && trkpts(g_disk.files[creepPath]).size() == 61,
              "moving-run thinning frees space on overflow while retaining the earliest held fix");
        // Cross 30 m: confirms and writes the thinned trajectory in chronological order.
        tripFsmOnFix(makeFix(mono += 200, utc += 200, startLat + 30.5 / 111320.0, gLon, 1.5f, 1.0f));
        const auto cpts = trkpts(g_disk.files[creepPath]);
        bool cOrdered = gState == ACTIVE && gResumeCount == 0 && fabs(gTripMeters - meters - 30.5) < 0.5 && cpts.size() > 61 + 150;
        for (size_t i = 61; i < cpts.size(); ++i)
            cOrdered &= normIso(field(cpts[i - 1], "time")) < normIso(field(cpts[i], "time"));
        CHECK(cOrdered, "confirm after moving-run thinning writes strictly ordered trajectory from start to >=30 m");
        endTrip();

        // Subtest D: pathological alternating M/S overflow fallback keeps a moving head and strict order.
        resetWorld(); run(15, 60, true, false, 100); run(0, 1, true, false, 100);
        const auto altPath = std::string(gTripPath);
        const double altLat = gLat;
        mono = gLastFix.monoMs; utc = gLastFix.utcMs;
        double distM = 0.0;
        for (size_t i = 0; i < RESUME_CAPACITY + 10; ++i) {
            const bool moving = (i % 2) == 0;
            if (moving) distM += 0.15; // <= 25 m total (< 30 m)
            tripFsmOnFix(makeFix(mono += 200, utc += 200, altLat + distM / 111320.0, gLon,
                                 moving ? 1.5f : 0.0f, 1.0f));
        }
        CHECK(gState == COOLDOWN && gResumeCount <= RESUME_CAPACITY && gResumeCount > 0 &&
              gResumeBuf[0].speedMps > END_MPS,
              "alternating M/S overflow fallback keeps a moving fix at buffer head for server gap bridging");
        tripFsmOnFix(makeFix(mono += 200, utc += 200, altLat + 31.0 / 111320.0, gLon, 1.5f, 1.0f));
        const auto apts = trkpts(g_disk.files[altPath]);
        bool aOrdered = gState == ACTIVE && gResumeCount == 0 && apts.size() > 61 + 200;
        for (size_t i = 61; i < apts.size(); ++i)
            aOrdered &= normIso(field(apts[i - 1], "time")) < normIso(field(apts[i], "time"));
        CHECK(aOrdered, "confirm after alternating M/S fallback writes strictly chronological fixes");
        endTrip(); dump("G42");
    }

    printf("G43 creep queue with <3 moving fixes per creep confirms and keeps earlier creeps (#906)\n");
    {
        resetWorld(); run(15, 60, true, false, 100);
        const auto path = std::string(gTripPath);
        const double meters = gTripMeters;
        run(0, 1, true, false, 100);
        const auto coolT0 = gCoolT0;
        const double anchorLat = gLat;
        run(0, 5, true, false, 100); // pre-run stopped fixes written immediately
        CHECK(gState == COOLDOWN && gResumeCount == 0 && trkpts(g_disk.files[path]).size() == 66,
              "pre-queue stopped fixes write immediately");
        // Four ~6.2 m creeps (only 2 moving fixes each, <3 consecutive!) with 12 s stops between them.
        for (int c = 1; c <= 4; ++c) {
            run(3.1f, 2, true, false, 800, false, 3, 1, 8000);
            run(0.0f, 12, true, false, 800, false, 3, 1, 8000);
            CHECK(gState == COOLDOWN && gCoolT0 == coolT0 &&
                  gResumeFixes == unsigned(c * 2) && gResumeCount == size_t(c * 4) &&
                  trkpts(g_disk.files[path]).size() == 66,
                  "each ~6.2 m creep + 12 s stop stays held with stop endpoints collapsed");
        }
        // Fifth ~6.2 m creep crosses 30 m on its 2nd moving fix (10th cumulative moving fix, only 2 consecutive).
        run(3.1f, 2, true, false, 800, false, 3, 1, 8000);
        const auto pts = trkpts(g_disk.files[path]);
        // 66 written before queue + 4*(2 moving + 2 collapsed stopped) + 2 moving = 84 points.
        CHECK(gState == ACTIVE && gResumeCount == 0 && fabs(gTripMeters - meters - 31.0) < 0.5 && pts.size() == 84,
              "fifth creep confirms at >=30 m and flushes all earlier creeps plus stop endpoints");
        int moved = 0, stopped = 0;
        bool ordered = pts.size() == 84;
        for (size_t i = 66; i < pts.size(); ++i) {
            ordered &= field(pts[i - 1], "time") < field(pts[i], "time");
            if (field(pts[i], "speed") == "3.10") ++moved;
            else if (field(pts[i], "speed") == "0.00") ++stopped;
        }
        CHECK(ordered && moved == 10 && stopped == 8 && haversineM(anchorLat, gLon, gLat, gLon) >= 30.0,
              "all 5 earlier creeps (10 moving + 8 stop endpoints) preserved in strict chronological order");
        endTrip(); dump("G43");
    }

    printf("G44 bounded resume grace after the five-minute deadline (#909)\n");
    {
        CHECK(RESUME_GRACE_MS == 20000 && RESUME_GRACE_GAP_MS == 10000 &&
              (COOL_MS + RESUME_GRACE_MS) / 1000 <= RESUME_CAPACITY,
              "20 s grace, 10 s movement gap, and 320 s of 1 Hz fixes fit the held buffer");
        // Stop for `stopped` fixes (the first one enters cooldown), as the routes in #909 do.
        auto stopFor = [](int stopped, std::string& path, uint32_t& coolT0, size_t& written) {
            resetWorld(); run(15, 60, true, false, 100);
            path = gTripPath;
            run(0, 1, true, false, 100);
            coolT0 = gCoolT0;
            run(0, stopped - 1, true, false, 100);
            written = trkpts(g_disk.files[path]).size();
        };
        std::string path; uint32_t coolT0 = 0; size_t written = 0;

        // A 5 m/s pull-away confirms on its 7th moving fix (35 m). After a 294-297 s
        // stop the five-minute deadline lands inside it; v1.15 split the trip there.
        for (int stopped : {294, 295, 296, 297}) {
            stopFor(stopped, path, coolT0, written);
            run(5, 6, true, false, 100);
            CHECK(gState == COOLDOWN && gResumeFixes == 6 && trkpts(g_disk.files[path]).size() == written,
                  "the first six moving fixes of the pull-away stay held");
            run(5, 1, true, false, 100);
            const auto pts = trkpts(g_disk.files[path]);
            CHECK(gState == ACTIVE && gTripPath == path && tripFiles().size() == 1 &&
                  gLastFixMonoMs - coolT0 == uint32_t(stopped + 6) * 1000 && !logCount("Trip finalized") &&
                  pts.size() == written + 7 && countSpeed(pts, written, "5.00") == 7,
                  "a deadline mid-pull-away resumes the same trip and writes every held fix");
            run(15, 20, true, false, 100);
            endTrip();
            CHECK(tripFiles().size() == 1 && logCount("Trip finalized") == 1,
                  "the stop and the drive after it are one trip");
            if (stopped == 296) dump("G44_pullaway");
        }

        // A 3 mph (1.35 m/s) pull-away after a 296 s stop needs 23 fixes for 30 m.
        stopFor(296, path, coolT0, written);
        run(1.35f, 22, true, false, 100);
        CHECK(gState == COOLDOWN && gResumeFixes == 22 && gLastFixMonoMs - coolT0 == 317000,
              "a 3 mph crawl is still held 17 s into the grace");
        run(1.35f, 1, true, false, 100);
        CHECK(gState == ACTIVE && gTripPath == path && gLastFixMonoMs - coolT0 == 318000 &&
              trkpts(g_disk.files[path]).size() == written + 23,
              "a slow pull-away confirms within the 20 s grace as one trip");
        endTrip();

        // The same crawl after a 299 s stop needs until 321 s: the hard cap ends it at 320 s.
        stopFor(299, path, coolT0, written);
        run(1.35f, 21, true, false, 100);
        CHECK(gState == COOLDOWN && gLastFixMonoMs - coolT0 == 319000,
              "steady movement keeps the grace open just below the cap");
        run(1.35f, 1, true, false, 100);
        CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == COOL_MS + RESUME_GRACE_MS &&
              gResumeCount == 0 && gResumeFixes == 0 && logCount("Trip finalized") == 1 &&
              trkpts(g_disk.files[path]).size() == written &&
              g_disk.files[path].find("</gpx>") != std::string::npos,
              "the hard cap finalizes at COOL_MS + RESUME_GRACE_MS and drops the held run");
        run(1.35f, 2, true, false, 100);
        CHECK(gState == IDLE && tripFiles().size() == 1, "a crawl below 5 mph doesn't start a new trip");

        // A trusted stopped fix after COOL_MS ends the grace at once.
        stopFor(296, path, coolT0, written);
        run(5, 5, true, false, 100);
        CHECK(gState == COOLDOWN && gLastFixMonoMs - coolT0 == COOL_MS && gResumeFixes == 5,
              "a pull-away fix at exactly COOL_MS is held in the grace");
        run(0, 1, true, false, 100);
        CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == COOL_MS + 1000 && gResumeCount == 0 &&
              trkpts(g_disk.files[path]).size() == written,
              "a trusted stopped fix during the grace finalizes and drops the held run");

        // A held moving run more than 10 s old doesn't extend the deadline (stale noise).
        stopFor(280, path, coolT0, written);
        run(3.0f, 6, true, false, 100);                         // held, 280-285 s
        run(3.0f, 14, true, false, 1001);                       // rejected, 286-299 s
        CHECK(gState == COOLDOWN && gResumeFixes == 6, "rejected fixes keep the held run before the deadline");
        run(3.0f, 1, true, false, 1001);
        CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == COOL_MS && trkpts(g_disk.files[path]).size() == written,
              "a moving run last seen 15 s before the deadline ends at exactly COOL_MS");
        // Movement seen 5 s before the deadline keeps it open for 10 s after that fix, no longer.
        stopFor(290, path, coolT0, written);
        run(3.0f, 6, true, false, 100);                         // held, 290-295 s
        run(3.0f, 10, true, false, 1001);                       // rejected, 296-305 s
        CHECK(gState == COOLDOWN && gLastFixMonoMs - coolT0 == 305000,
              "rejected fixes within 10 s of the last moving fix keep the grace");
        run(3.0f, 1, true, false, 1001);
        CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == 306000 && trkpts(g_disk.files[path]).size() == written,
              "the grace ends 11 s after the last trusted moving fix");

        // GPS silence after the deadline: the loop closes the trip at 320 s, not 600 s.
        stopFor(296, path, coolT0, written);
        run(5, 4, true, false, 100);                            // held, 296-299 s
        run(0, 20, false);                                      // no fix, 300-319 s
        g_millis = coolT0 + COOL_MS + RESUME_GRACE_MS - 1; loop();
        CHECK(gState == COOLDOWN, "silence alone doesn't end the grace before its cap");
        g_millis += 1; loop();
        CHECK(gState == IDLE &&
              logCount("Cooldown over without a fix") == 1 && !logCount("No GPS fix for 5 min") &&
              gResumeCount == 0 && trkpts(g_disk.files[path]).size() == written &&
              g_disk.files[path].find("</gpx>") != std::string::npos,
              "GPS silence after the deadline finalizes at COOL_MS + RESUME_GRACE_MS");
        // Silence with nothing held closes at the same cap.
        stopFor(100, path, coolT0, written);
        run(0, 219, false);
        g_millis = coolT0 + COOL_MS + RESUME_GRACE_MS - 1; loop();
        CHECK(gState == COOLDOWN, "a stop that goes silent stays open until the cap");
        g_millis += 1; loop();
        CHECK(gState == IDLE &&
              logCount("Cooldown over without a fix") == 1 && trkpts(g_disk.files[path]).size() == written,
              "a silent stop closes at 320 s instead of five minutes after its last fix");
        dump("G44");
    }

    printf("G45 a resume writes the departure run, not parked wander (#911)\n");
    {
        CHECK(RESUME_DEPART_SLACK_M == 3.0 && RESUME_PARKED_M == 20.4 && RESUME_PARKED_M < RESUME_METERS,
              "departure run tolerates 3 m of jitter; only fixes inside the 20.4 m wander radius drop");
        // Wander within 18 m of the anchor with misleading 3 m/s speeds, as in G39,
        // then a real 6 m/s drive-off from the stop.
        auto wander = [](double parkedLat, int cycles) {
            for (int i = 1; i <= cycles; ++i) {
                gLat = parkedLat + (i % 2 ? -9.0 : 0.0) / 111320.0;
                run(3.0f, 6, true, false, 600, false, 3, 1, 2000);
                gLat = parkedLat;
                run(0, 4, true, false, 600, false, 3, 1, 2000);
            }
        };
        for (int cycles : {12, 28}) {   // about 2 and 4.7 minutes of wander
            resetWorld(); run(15, 60, true, false, 100);
            const auto path = std::string(gTripPath);
            const double meters = gTripMeters;
            run(0, 1, true, false, 100);
            const double parkedLat = gLat;
            run(0, 2, true, false, 100);
            const size_t written = trkpts(g_disk.files[path]).size();
            const double before = serverMeters(g_disk.files[path]);
            wander(parkedLat, cycles);
            run(6, 5, true, false, 100);
            const double heldWander = heldServerMeters();
            CHECK(gState == COOLDOWN && heldWander > cycles * 10.0 && trkpts(g_disk.files[path]).size() == written,
                  "the held run holds parked wander that the server would count");
            run(6, 1, true, false, 100);
            const auto pts = trkpts(g_disk.files[path]);
            const double added = serverMeters(g_disk.files[path]) - before;
            const double departure = haversineM(parkedLat, gLon, gLat, gLon);
            CHECK(gState == ACTIVE && gTripPath == path && fabs(gTripMeters - meters - departure) < 0.5 &&
                  pts.size() == written + 6 && countSpeed(pts, written, "3.00") == 0 &&
                  countSpeed(pts, written, "6.00") == 6,
                  "the resume writes and counts only the six departure fixes, none of the parked wander");
            CHECK(fabs(added - departure) < 0.5,
                  "server distance for the stop equals the departure, with no parked wander");
            printf("    wander held %.1f m (v1.15 wrote it), resume added %.1f m for a %.1f m departure\n",
                   heldWander, added, departure);
            endTrip();
            if (cycles == 28) dump("G45_wander");
        }

        // Creeps with jittery stopped fixes (1.5 m back, under the slack) are all kept.
        {
            resetWorld(); run(15, 60, true, false, 100);
            const auto path = std::string(gTripPath);
            run(0, 1, true, false, 100);
            const double anchorLat = gLat;
            run(0, 5, true, false, 100);
            const size_t written = trkpts(g_disk.files[path]).size();
            const double before = serverMeters(g_disk.files[path]);
            for (int c = 1; c <= 4; ++c) {
                run(3.1f, 2, true, false, 800, false, 3, 1, 8000);
                gLat -= 1.5 / 111320.0;
                run(0, 1, true, false, 800, false, 3, 1, 8000);
                gLat += 1.5 / 111320.0;
                run(0, 11, true, false, 800, false, 3, 1, 8000);
            }
            run(3.1f, 2, true, false, 800, false, 3, 1, 8000);
            const auto pts = trkpts(g_disk.files[path]);
            const double added = serverMeters(g_disk.files[path]) - before;
            CHECK(gState == ACTIVE && pts.size() == written + 18 && countSpeed(pts, written, "3.10") == 10 &&
                  countSpeed(pts, written, "0.00") == 8 && haversineM(anchorLat, gLon, gLat, gLon) >= 30.0,
                  "jittery stop-and-go creeps confirm and keep every creep and stop endpoint");
            CHECK(added > 30.0 && added < 40.0,
                  "server distance keeps the creeps (31 m plus the jitter steps)");
            endTrip(); dump("G45_creeps");
        }

        // Wander, then a creep queue that reaches 30 m: the wander is dropped, the creeps kept.
        {
            resetWorld(); run(15, 60, true, false, 100);
            const auto path = std::string(gTripPath);
            run(0, 1, true, false, 100);
            const double parkedLat = gLat;
            run(0, 2, true, false, 100);
            const size_t written = trkpts(g_disk.files[path]).size();
            const double before = serverMeters(g_disk.files[path]);
            wander(parkedLat, 10);
            for (int c = 1; c <= 4; ++c) {
                run(3.1f, 2, true, false, 800, false, 3, 1, 8000);
                run(0, 12, true, false, 800, false, 3, 1, 8000);
            }
            run(3.1f, 2, true, false, 800, false, 3, 1, 8000);
            const auto pts = trkpts(g_disk.files[path]);
            const double added = serverMeters(g_disk.files[path]) - before;
            CHECK(gState == ACTIVE && countSpeed(pts, written, "3.00") == 0 &&
                  countSpeed(pts, written, "3.10") == 10 && countSpeed(pts, written, "0.00") == 8 &&
                  pts.size() == written + 18 && fabs(added - haversineM(parkedLat, gLon, gLat, gLon)) < 0.5,
                  "parked wander before a creep queue is dropped; all five creeps are written");
            endTrip(); dump("G45_wander_creeps");
        }

        // Movement that left the 20.4 m wander radius keeps the whole run, as in v1.15;
        // an out-and-back inside it is dropped like wander.
        for (double outM : {21.0, 19.0}) {
            resetWorld(); run(15, 60, true, false, 100);
            const auto path = std::string(gTripPath);
            run(0, 1, true, false, 100);
            const double parkedLat = gLat;
            run(0, 2, true, false, 100);
            const size_t written = trkpts(g_disk.files[path]).size();
            run(5, 2, true, false, 100);                         // 5 and 10 m
            gLat = parkedLat + outM / 111320.0;
            run(0, 1, true, false, 100);                         // a stopped fix outM out
            gLat = parkedLat;
            run(0, 3, true, false, 100);                         // back at the stop
            run(6, 6, true, false, 100);                         // drive-off
            const auto pts = trkpts(g_disk.files[path]);
            // The four stopped fixes collapse to the first (outM out) and the last.
            if (outM > RESUME_PARKED_M)
                CHECK(gState == ACTIVE && pts.size() == written + 2 + 2 + 6 &&
                      countSpeed(pts, written, "5.00") == 2 && countSpeed(pts, written, "0.00") == 2 &&
                      countSpeed(pts, written, "6.00") == 6,
                      "a held run that once left the wander radius is written whole");
            else
                CHECK(gState == ACTIVE && pts.size() == written + 6 && countSpeed(pts, written, "6.00") == 6,
                      "an out-and-back that stayed inside the wander radius is dropped");
            endTrip();
        }

        // A GPS gap among the dropped wander still breaks the track segment.
        {
            resetWorld(); run(15, 60, true, false, 100);
            const auto path = std::string(gTripPath);
            run(0, 1, true, false, 100);
            const double parkedLat = gLat;
            run(0, 2, true, false, 100);
            wander(parkedLat, 2);
            run(3.0f, 8, false);                                // 8 s without a fix
            gLat = parkedLat;
            wander(parkedLat, 2);
            const std::string head = g_disk.files[path];
            run(6, 6, true, false, 100);
            const std::string& d = g_disk.files[path];
            CHECK(gState == ACTIVE && head.find("</trkseg><trkseg>") == std::string::npos &&
                  d.find("</trkseg><trkseg>") != std::string::npos &&
                  countSpeed(trkpts(d), trkpts(head).size(), "3.00") == 0,
                  "the departure run starts a new segment when dropped wander spanned a GPS gap");
            endTrip(); dump("G45_gap");
        }

        // Parked-only stops are unchanged: nothing confirms or is written. Wander
        // still moving at the deadline gets the grace and ends at its next stop.
        {
            resetWorld(); run(15, 60, true, false, 100);
            const auto path = std::string(gTripPath);
            run(0, 1, true, false, 100);
            const auto coolT0 = gCoolT0;
            const double parkedLat = gLat;
            run(0, 5, true, false, 100);
            const size_t written = trkpts(g_disk.files[path]).size();
            const double before = serverMeters(g_disk.files[path]);
            wander(parkedLat, 29);                              // 6-295 s
            gLat = parkedLat - 9.0 / 111320.0;
            run(3.0f, 6, true, false, 600, false, 3, 1, 2000);  // 296-301 s
            CHECK(gState == COOLDOWN && gLastFixMonoMs - coolT0 == 301000 &&
                  trkpts(g_disk.files[path]).size() == written,
                  "parked wander moving at the deadline is held in the grace without confirming");
            gLat = parkedLat;
            run(0, 1, true, false, 600, false, 3, 1, 2000);
            CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == 302000 && gResumeCount == 0 &&
                  trkpts(g_disk.files[path]).size() == written &&
                  serverMeters(g_disk.files[path]) == before &&
                  g_disk.files[path].find("</gpx>") != std::string::npos,
                  "its next stopped fix ends the trip; no wander is written and no distance added");
            wander(parkedLat, 10);
            CHECK(gState == IDLE && tripFiles().size() == 1, "wander after the trip doesn't start another");
        }
    }

    printf("G46 a drive that parks after 0-4 good fixes keeps its ending (#922)\n");
    {
        // Every drive here heads due north, so the whole of it is the straight line to
        // where the car is now from the first point the server uses (the file's first
        // has no HDOP yet).
        auto wholeDrive = [](const std::string& path) {
            for (const auto& pt : trkpts(g_disk.files[path])) {
                const ServerPt p = serverPt(pt);
                if (p.hdop <= RESUME_COMPACT_MAX_HDOP) return haversineM(p.lat, p.lon, gLat, gLon);
            }
            return -1.0;
        };
        auto isWhole = [&](const std::string& path) {
            return fabs(serverMeters(g_disk.files[path]) - wholeDrive(path)) < 0.5;
        };
        auto closed = [](const std::string& path) {
            return gState == IDLE && tripFiles().size() == 1 && logCount("Trip finalized") == 1 &&
                   g_disk.files[path].find("</gpx>") != std::string::npos;
        };
        // Like run(), but stops at the fix that closes the trip.
        auto runOpen = [](float mps, int seconds, int sAcc, uint32_t hAcc) {
            for (int i = 0; i < seconds && gState != IDLE; ++i) run(mps, 1, true, false, sAcc, false, 3, 1, hAcc);
        };
        // Parked until the trip closes; returns seconds since `sinceMs`.
        auto parkToEnd = [&](uint32_t sinceMs, int sAcc, uint32_t hAcc) {
            runOpen(0, 700, sAcc, hAcc);
            return int((gLastFixMonoMs - sinceMs) / 1000);
        };
        // 60 s of good fixes, 20 s of driving with rejected ones, then `good` good ones.
        auto poorEnding = [](int good, int sAcc, uint32_t hAcc) {
            resetWorld(); run(15, 60, true, false, 100);
            run(15, 20, true, false, 2500);
            if (good) run(15, good, true, false, sAcc, false, 3, 1, hAcc);
            return std::string(gTripPath);
        };
        // Drive, then a stop the tracker sees: `stopped` fixes, the first enters cooldown.
        auto seenStop = [](int stopped, uint32_t& coolT0, size_t& written) {
            resetWorld(); run(15, 60, true, false, 100);
            run(0, 1, true, false, 100);
            coolT0 = gCoolT0;
            run(0, stopped - 1, true, false, 100);
            written = trkpts(g_disk.files[gTripPath]).size();
            return std::string(gTripPath);
        };
        uint32_t coolT0 = 0; size_t written = 0;

        // The #922 table. In-trip accuracy is enough, because the file ends on a
        // moving point: the car can't have been parked there.
        for (bool startAccuracy : {true, false}) {
            const int sAcc = startAccuracy ? 100 : 800;
            const uint32_t hAcc = startAccuracy ? 2000 : 8000;
            for (int good = 0; good <= 4; ++good) {
                const auto path = poorEnding(good, sAcc, hAcc);
                const uint32_t rejectedT0 = gCoolT0;
                run(0, 1, true, false, sAcc, false, 3, 1, hAcc);
                const uint32_t parkedT0 = gLastFixMonoMs;
                run(0, 4, true, false, sAcc, false, 3, 1, hAcc);
                printf("    %d good fixes, %s accuracy: server %.0f m of %.0f m\n", good,
                       startAccuracy ? "start" : "in-trip", serverMeters(g_disk.files[path]), wholeDrive(path));
                CHECK(gState == COOLDOWN && isWhole(path), "five parked fixes save the whole drive");
                const double miles = serverMeters(g_disk.files[path]);
                const int end = parkToEnd(good ? parkedT0 : rejectedT0, sAcc, hAcc);
                CHECK(closed(path) && end == 300 && serverMeters(g_disk.files[path]) == miles,
                      "the trip still ends after five minutes, with no parked distance");
                if (startAccuracy) dump(("G46_" + std::to_string(good)).c_str());
            }
        }

        // USB power usually goes off with the ignition, and the trip closes 10 s later.
        for (int good : {1, 2}) {
            const auto path = poorEnding(good, 100, 2000);
            PMU.vbusIn = false; PMU.removeIrq = true; onPmuIrq();
            run(0, 12, true, false, 100);
            CHECK(closed(path) && isWhole(path), "switching off on arrival keeps the ending");
            PMU.vbusIn = true;
        }
        // Too little evidence before power-off: the held run is dropped, as before.
        {
            const auto path = poorEnding(2, 100, 2000);
            run(0, 4, true, false, 100);
            PMU.vbusIn = false; PMU.removeIrq = true; onPmuIrq();
            run(0, 12, false);
            CHECK(closed(path) && trkpts(g_disk.files[path]).size() == 60,
                  "four parked fixes don't confirm; power-off drops the held run and closes cleanly");
            PMU.vbusIn = true;
        }

        // The same after a stop the tracker saw: the file ends on a stopped point, so
        // only trip-start accuracy can show that the car stopped somewhere else.
        {
            const auto path = seenStop(3, coolT0, written);
            const double meters = gTripMeters;
            run(20, 2, true, false, 100);
            run(0, 4, true, false, 100);
            CHECK(gState == COOLDOWN && trkpts(g_disk.files[path]).size() == written && gTripMeters == meters,
                  "a 40 m hop with two good fixes stays held for four parked fixes");
            run(0, 1, true, false, 100);
            const auto pts = trkpts(g_disk.files[path]);
            CHECK(gState == COOLDOWN && gCoolT0 == coolT0 + 5000 && isWhole(path) &&
                  countSpeed(pts, written, "20.00") == 2 && countSpeed(pts, written, "0.00") == 2,
                  "the fifth writes the hop and starts five minutes from the first parked fix");
            CHECK(fabs(gTripMeters - meters - 40.0) < 0.5, "the tracker's own total counts the hop too (#921)");
            CHECK(parkToEnd(coolT0 + 5000, 100, 2000) == 300 && closed(path) && isWhole(path),
                  "the trip ends five minutes after the second stop");
        }
        {
            const auto path = seenStop(3, coolT0, written);
            run(20, 2, true, false, 800, false, 3, 1, 8000);
            const int end = parkToEnd(coolT0, 800, 8000);
            CHECK(closed(path) && end == 300 && trkpts(g_disk.files[path]).size() == written,
                  "in-trip accuracy alone can't move a stop the tracker saw; the first deadline stands");
        }

        // Parked noise: wander inside 18 m, then a multipath jump to 40 m reported as stopped.
        // Poor accuracy never confirms it, however long it lasts. Trip-start accuracy
        // doesn't either while the position keeps coming back within 30 m.
        for (bool startAccuracy : {false, true}) {
            const auto path = seenStop(3, coolT0, written);
            const double before = serverMeters(g_disk.files[path]), parkedLat = gLat;
            for (int i = 0; i < 100 && gState != IDLE; ++i) {
                gLat = parkedLat - 6.0 / 111320.0;
                runOpen(3.0f, 4, 600, 7000);
                gLat = parkedLat + 40.0 / 111320.0;
                if (startAccuracy) runOpen(0, 4, 100, 2000);
                else runOpen(0, 60, 600, 7000);
            }
            CHECK(closed(path) && trkpts(g_disk.files[path]).size() == written &&
                  serverMeters(g_disk.files[path]) == before &&
                  gLastFixMonoMs - coolT0 <= COOL_MS + RESUME_GRACE_MS,
                  startAccuracy ? "brief accurate jumps between wander near the stop write nothing"
                                : "long poor-accuracy jumps write nothing and don't extend the trip");
        }

        // Wander at the new parking place counts from there, not from the last good
        // driving point. With no good moving fix, v1.16 measured from that point, so
        // three noisy fixes resumed the trip, added distance and restarted the timer.
        for (int good : {0, 1}) {
            const auto path = poorEnding(good, 100, 2000);
            run(0, 5, true, false, 100);
            const double miles = serverMeters(g_disk.files[path]), parkedLat = gLat;
            const uint32_t endT0 = gCoolT0;
            for (int i = 0; i < 40 && gState != IDLE; ++i) {
                gLat = parkedLat + (i % 2 ? -9.0 : 0.0) / 111320.0;
                runOpen(3.0f, 6, 600, 2000);
                gLat = parkedLat;
                runOpen(0, 4, 600, 2000);
            }
            CHECK(closed(path) && serverMeters(g_disk.files[path]) == miles &&
                  gLastFixMonoMs - endT0 <= COOL_MS + RESUME_GRACE_MS,
                  "parked wander after a poor ending adds no distance and doesn't restart the timer");
        }

        // Short hops with two good fixes each, 60 s apart: every one is kept, and the
        // trip outlives the first stop's five minutes because the car keeps moving on.
        {
            const auto path = seenStop(3, coolT0, written);
            for (int hop = 0; hop < 7; ++hop) {
                run(10, 8, true, false, 2500);
                run(10, 2, true, false, 100);
                run(0, 50, true, false, 100);
            }
            CHECK(gState == COOLDOWN && gTripPath == path && tripFiles().size() == 1 &&
                  gLastFixMonoMs - coolT0 > 400000 && isWhole(path),
                  "a queue of poorly seen hops stays one whole trip");
        }
    }

    printf("G47 the resume grace also covers a car that has just stopped again (#909, #922)\n");
    {
        uint32_t coolT0 = 0; size_t written = 0;
        // Stopped 296 s, then a 40 m hop with two good fixes, so parked fixes start at 298 s.
        auto lateHop = [&](int parked) {
            resetWorld(); run(15, 60, true, false, 100);
            const std::string path = gTripPath;
            run(0, 1, true, false, 100);
            coolT0 = gCoolT0;
            run(0, 295, true, false, 100);
            written = trkpts(g_disk.files[path]).size();
            run(20, 2, true, false, 100);
            run(0, parked, true, false, 100);
            return path;
        };
        {
            const auto path = lateHop(4);
            CHECK(gState == COOLDOWN && gLastFixMonoMs - coolT0 == 301000 &&
                  trkpts(g_disk.files[path]).size() == written,
                  "a hop that stops before the deadline is still held one second after it");
            run(0, 1, true, false, 100);
            CHECK(gState == COOLDOWN && gCoolT0 == coolT0 + 298000 &&
                  countSpeed(trkpts(g_disk.files[path]), written, "20.00") == 2,
                  "the fifth parked fix writes the hop inside the grace");
            run(0, 296, true, false, 100);
            CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == 598000 && tripFiles().size() == 1,
                  "the trip ends five minutes after the hop");
        }
        // The grace isn't open-ended: 10 s without such a fix, or the 320 s cap, ends it.
        {
            const auto path = lateHop(2);                       // 298-299 s
            run(0, 10, true, false, 2500);                      // rejected, 300-309 s
            CHECK(gState == COOLDOWN, "rejected fixes within 10 s of a parked fix keep the grace");
            run(0, 1, true, false, 2500);
            CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == 310000 &&
                  trkpts(g_disk.files[path]).size() == written, "the grace ends 11 s after the last parked fix");
        }
        {
            const auto path = lateHop(2);                       // 298-299 s
            run(0, 9, true, false, 2500); run(0, 1, true, false, 100);  // 309 s
            run(0, 9, true, false, 2500); run(0, 1, true, false, 100);  // 319 s, the fourth
            CHECK(gState == COOLDOWN && trkpts(g_disk.files[path]).size() == written,
                  "four parked fixes spread over the grace stay held");
            run(0, 1, true, false, 100);
            CHECK(gState == IDLE && gLastFixMonoMs - coolT0 == 320000 &&
                  trkpts(g_disk.files[path]).size() == written && g_disk.files[path].find("</gpx>") != std::string::npos,
                  "the 320 s cap still wins and drops the held run");
        }
    }

    printf("G48 a leg between two stops counts with no good moving fix on the way (#923)\n");
    {
        uint32_t coolT0 = 0; size_t written = 0;
        double startLat = 0; // the first point the server uses; every drive heads due north
        auto isWhole = [&](const std::string& path) {
            return fabs(serverMeters(g_disk.files[path]) - haversineM(startLat, gLon, gLat, gLon)) < 0.5;
        };
        auto marks = [](const std::string& path) {
            int n = 0;
            for (const auto& pt : trkpts(g_disk.files[path])) n += field(pt, "type") == "arrived";
            return n;
        };
        auto closed = [](const std::string& path) {
            return gState == IDLE && tripFiles().size() == 1 && logCount("Trip finalized") == 1 &&
                   g_disk.files[path].find("</gpx>") != std::string::npos;
        };
        // 60 s of driving, then `stopped` good fixes at a light.
        auto seenStop = [&](int stopped) {
            resetWorld(); run(15, 60, true, false, 100);
            const std::string path = gTripPath;
            for (const auto& pt : trkpts(g_disk.files[path])) {
                const ServerPt p = serverPt(pt);
                if (p.hdop <= RESUME_COMPACT_MAX_HDOP) { startLat = p.lat; break; }
            }
            run(0, 1, true, false, 100);
            coolT0 = gCoolT0;
            run(0, stopped - 1, true, false, 100);
            written = trkpts(g_disk.files[path]).size();
            return path;
        };
        // A leg GPS misses: every fix rejected, or none at all.
        auto unseen = [](float mps, int seconds, bool anyFix = true) {
            if (!anyFix) gLat += mps * seconds / 111320.0;
            run(mps, seconds, anyFix, false, anyFix ? 2500 : -1);
        };
        // Good parked fixes until the trip closes; returns the seconds since `sinceMs`.
        auto parkToEnd = [](uint32_t sinceMs, int sAcc = 100, uint32_t hAcc = 2000) {
            for (int i = 0; i < 700 && gState != IDLE; ++i) run(0, 1, true, false, sAcc, false, 3, 1, hAcc);
            return int((gLastFixMonoMs - sinceMs) / 1000);
        };

        // The #923 table: with no good moving fix the whole leg was missing.
        for (int good = 0; good <= 4; ++good) {
            const auto path = seenStop(10);
            unseen(15, 20);
            if (good) run(15, good, true, false, 100);
            run(0, 5, true, false, 100);
            printf("    %d good fixes: server %.0f m of %.0f m\n", good, serverMeters(g_disk.files[path]),
                   haversineM(startLat, gLon, gLat, gLon));
            CHECK(isWhole(path) && marks(path) == (good ? 0 : 1), "five parked fixes count the whole drive");
            if (!good) CHECK(fabs(gTripMeters - 1200) < 17, "the tracker's own total counts the leg too");
            parkToEnd(coolT0);
            CHECK(closed(path) && isWhole(path), "parking afterwards adds nothing");
            dump(("G48_" + std::to_string(good)).c_str());
        }

        // Fixes at the new stop are written as they arrive, as before. Only the fifth
        // is marked, and the five minutes start again from the first.
        for (bool anyFix : {true, false}) {
            const auto path = seenStop(3);
            unseen(10, 12, anyFix);
            const double before = serverMeters(g_disk.files[path]);
            run(0, 4, true, false, 100);
            CHECK(trkpts(g_disk.files[path]).size() == written + 4 && marks(path) == 0 &&
                  serverMeters(g_disk.files[path]) == before && gCoolT0 == coolT0,
                  "four parked fixes are written unmarked and count nothing");
            run(0, 1, true, false, 100);
            const auto pts = trkpts(g_disk.files[path]);
            CHECK(gState == COOLDOWN && pts.size() == written + 5 && field(pts.back(), "type") == "arrived" &&
                  marks(path) == 1 && isWhole(path) && gCoolT0 == coolT0 + 15000,
                  anyFix ? "the fifth marks a leg of rejected fixes" : "the fifth marks a leg with no fix at all");
            CHECK(parkToEnd(coolT0 + 15000) == 300 && closed(path) && marks(path) == 1 && isWhole(path),
                  "the trip ends five minutes after the second stop, with one mark");
        }

        // Switched off on arrival: the 10 s before the trip closes are enough.
        {
            const auto path = seenStop(3);
            unseen(15, 20);
            PMU.vbusIn = false; PMU.removeIrq = true; onPmuIrq();
            run(0, 12, true, false, 100);
            CHECK(closed(path) && marks(path) == 1 && isWhole(path), "switching off on arrival keeps the leg");
            PMU.vbusIn = true;
        }

        // Accuracy recovers in steps: in-trip fixes first, then trip-start ones.
        {
            const auto path = seenStop(3);
            unseen(15, 20);
            run(0, 8, true, false, 800, false, 3, 1, 8000);
            CHECK(marks(path) == 0, "in-trip accuracy alone doesn't count the leg");
            run(0, 5, true, false, 100);
            CHECK(marks(path) == 1 && isWhole(path), "five accurate fixes after it do");
        }
        {
            const auto path = seenStop(3);
            unseen(15, 20);
            CHECK(parkToEnd(coolT0, 800, 8000) == 300 && closed(path) && marks(path) == 0,
                  "with only in-trip accuracy the first deadline stands");
        }

        // Another light instead: seen for three fixes, then a drive-off in good sky.
        {
            const auto path = seenStop(3);
            unseen(15, 20);
            run(0, 3, true, false, 100);
            const double meters = gTripMeters;
            run(15, 3, true, false, 100);
            const auto pts = trkpts(g_disk.files[path]);
            CHECK(gState == ACTIVE && marks(path) == 1 && field(pts[pts.size() - 4], "type") == "arrived" &&
                  field(pts[pts.size() - 4], "time") == field(pts[pts.size() - 5], "time") && isWhole(path),
                  "driving on from a brief stop repeats its last fix with the mark");
            CHECK(fabs(gTripMeters - meters - 345) < 1, "the tracker's own total agrees");
            run(15, 30, true, false, 100); run(0, 1, true, false, 100); parkToEnd(gCoolT0);
            CHECK(closed(path) && marks(path) == 1 && isWhole(path), "the rest of the drive is unaffected");
            dump("G48_light");
        }
        // Two unseen legs with two fixes at the light between them, then parked.
        {
            const auto path = seenStop(3);
            unseen(15, 20); run(0, 2, true, false, 100);
            unseen(15, 20); run(0, 5, true, false, 100);
            CHECK(marks(path) == 1 && isWhole(path), "two unseen legs in a row are both counted");
        }

        // The same brief stop, but the car then drives back the way it came. Both legs
        // count in full: the mark mustn't replace them with a line from the first stop.
        for (bool parks : {false, true}) {
            const auto path = seenStop(3);
            const double before = serverMeters(g_disk.files[path]), total = gTripMeters;
            unseen(15, 20);
            run(0, 3, true, false, 100);
            for (int i = 0; i < 20; ++i) { gLat -= 12.25 / 111320.0; run(0, 1, true, false, 2500); }
            for (int i = 0; i < 3; ++i) { gLat -= 10.0 / 111320.0; run(5, 1, true, false, 100); }
            if (parks) parkToEnd(gCoolT0);
            CHECK(marks(path) == 1 && fabs(serverMeters(g_disk.files[path]) - before - 560) < 1.5,
                  parks ? "and still do once it has parked there" : "turning back after an unseen leg keeps both ways");
            CHECK(fabs(gTripMeters - total - 310) < 1.5, "the tracker counts the marked leg and the steps it saw");
        }

        // GPS gives no fix at all, then one or two good moving fixes. RMC comes before
        // GGA, so the first one still has the outage's HDOP and the server skips it.
        for (bool ggaFirst : {false, true})
            for (int good = 1; good <= 3; ++good) {
                const auto path = seenStop(10);
                unseen(15, 20, false);
                run(15, good, true, ggaFirst, 100);
                run(0, 5, true, ggaFirst, 100);
                printf("    no fix, then %d good, %s first: server %.0f m of %.0f m\n", good, ggaFirst ? "GGA" : "RMC",
                       serverMeters(g_disk.files[path]), haversineM(startLat, gLon, gLat, gLon));
                CHECK(isWhole(path), "the drive is whole when GPS comes back from no fix at all");
                parkToEnd(coolT0);
                CHECK(closed(path) && isWhole(path), "and parking adds nothing");
            }

        // Wander at the first stop is being held when the car leaves it unseen.
        for (bool parks : {true, false}) {
            const auto path = seenStop(3);
            const double parkedLat = gLat;
            gLat = parkedLat - 18.0 / 111320.0;
            run(3.0f, 1, true, false, 600);
            gLat = parkedLat;
            run(0, 3, true, false, 600);
            CHECK(gResumeCount > 0 && trkpts(g_disk.files[path]).size() == written, "wander is held at the first stop");
            unseen(15, 20);
            run(0, parks ? 5 : 3, true, false, 100);
            if (!parks) run(15, 3, true, false, 100);
            CHECK(gState == (parks ? COOLDOWN : ACTIVE) && marks(path) == 1 &&
                  isWhole(path),
                  parks ? "a leg after held wander counts once the car has parked"
                        : "and once it drives on from the next stop");
        }

        // The same wander, a brief stop, then back the way it came: both legs still count.
        {
            const auto path = seenStop(3);
            const double before = serverMeters(g_disk.files[path]), parkedLat = gLat;
            gLat = parkedLat - 18.0 / 111320.0;
            run(3.0f, 1, true, false, 600);
            gLat = parkedLat;
            run(0, 3, true, false, 600);
            unseen(15, 20); run(0, 3, true, false, 100);
            for (int i = 0; i < 20; ++i) { gLat -= 12.25 / 111320.0; run(0, 1, true, false, 2500); }
            for (int i = 0; i < 3; ++i) { gLat -= 10.0 / 111320.0; run(5, 1, true, false, 100); }
            CHECK(gState == ACTIVE && marks(path) == 1 && fabs(serverMeters(g_disk.files[path]) - before - 560) < 1.5,
                  "turning back keeps both ways when the brief stop was held too");
        }

        // The stop itself was only seen while fixes were being held, because cooldown
        // began on a rejected fix. The next stop needs trip-start accuracy all the same.
        for (bool leaves : {true, false}) {
            resetWorld(); run(15, 60, true, false, 100);
            const std::string path = gTripPath;
            const double before = serverMeters(g_disk.files[path]);
            run(5, 1, true, false, 2500);
            run(5, 1, true, false, 800, false, 3, 1, 8000);     // held
            run(0, 5, true, false, 800, false, 3, 1, 8000);     // held: this is the stop
            const double parkedLat = gLat;
            if (leaves) unseen(15, 20); else gLat += 40.0 / 111320.0;
            run(0, 5, true, false, 800, false, 3, 1, 8000);
            CHECK(gState == COOLDOWN && serverMeters(g_disk.files[path]) == before,
                  "five in-trip fixes confirm nothing once the car was seen to stop");
            if (leaves) {
                run(0, 5, true, false, 100);
                CHECK(marks(path) == 1 && fabs(serverMeters(g_disk.files[path]) - before - 310) < 1.5,
                      "five accurate ones then count the leg GPS missed");
            } else {
                gLat = parkedLat;
                run(3, 3, true, false, 800, false, 3, 1, 8000);
                CHECK(gState == COOLDOWN && serverMeters(g_disk.files[path]) == before,
                      "and noise back at the stop doesn't resume the trip");
            }
        }

        // Parked noise. A stray fix or slow drift, a gap, then accurate fixes back at the
        // real stop: that is the car it always was, not an arrival.
        for (bool drift : {false, true}) {
            const auto path = seenStop(3);
            const double before = serverMeters(g_disk.files[path]), parkedLat = gLat;
            for (int cycle = 0; cycle < (drift ? 2 : 5); ++cycle) {
                if (drift) for (int i = 0; i < 120; ++i) { gLat += 0.3 / 111320.0; run(0, 1, true, false, 100); }
                else { run(0, 40, true, false, 100); gLat = parkedLat + (cycle % 2 ? 35.0 : -35.0) / 111320.0;
                       run(0, 1, true, false, 800, false, 3, 1, 8000); }
                run(0, 7, true, false, 2500);
                gLat = parkedLat;
                run(0, 5, true, false, 100);
            }
            CHECK(parkToEnd(coolT0) == 300 && closed(path) && marks(path) == 0 &&
                  serverMeters(g_disk.files[path]) == before, drift ? "nor is slow drift that snaps back"
                                                           : "coming back from a stray fix isn't an arrival");
        }

        // Parked noise. Accurate stopped fixes jump 40 m with no gap, or farther than a
        // car could go in the gap, or drift away slowly: never a leg.
        struct Jump { int gapS; double meters; const char* what; };
        for (const Jump& j : {Jump{0, 40, "a jump between two fixes isn't a leg"},
                              Jump{5, 40, "nor is one after a gap too short to drive it"},
                              Jump{8, 100, "however far it is"}}) {
            const auto path = seenStop(30);
            const double before = serverMeters(g_disk.files[path]);
            if (j.gapS) run(0, j.gapS, true, false, 2500);
            gLat += j.meters / 111320.0;
            CHECK(parkToEnd(coolT0) == 300 && closed(path) && marks(path) == 0 &&
                  serverMeters(g_disk.files[path]) == before, j.what);
        }
        // A receiver clock that steps back, or forward, isn't time to drive in.
        struct Step { int utcMs, monoMs; };
        for (const Step& step : {Step{-1000, 1000}, Step{31000, 1000}, Step{-1000, 7000}, Step{1000, 7000}}) {
            const auto path = seenStop(30);
            const double before = serverMeters(g_disk.files[path]);
            for (int i = 0; i < 6; ++i) {
                Fix fx = gLastFix;
                if (i == 0) fx.lat += 40.0 / 111320.0;
                fx.utcMs += i ? 1000 : step.utcMs;
                fx.monoMs += i ? 1000 : step.monoMs; g_millis = fx.monoMs;
                fx.newSegment = fixGapMs(gLastFix, fx) > SEG_GAP_MS;
                tripFsmOnFix(fx);
            }
            CHECK(gState == COOLDOWN && trkpts(g_disk.files[path]).size() == written + 6 && marks(path) == 0 &&
                  serverMeters(g_disk.files[path]) == before, "a jump when the receiver's clock steps isn't a leg");
        }
        {
            const auto path = seenStop(30);
            const double before = serverMeters(g_disk.files[path]), parkedLat = gLat;
            for (int i = 0; i < 200; ++i) { gLat += 0.3 / 111320.0; run(0, 1, true, false, 100); }
            CHECK(haversineM(parkedLat, gLon, gLat, gLon) > 55 && parkToEnd(coolT0) == 300 && closed(path) &&
                  marks(path) == 0 && serverMeters(g_disk.files[path]) == before, "slow drift isn't a leg");
        }
        // A plausible gap, but the position comes back before five accurate fixes.
        {
            const auto path = seenStop(3);
            const double before = serverMeters(g_disk.files[path]), parkedLat = gLat;
            for (int i = 0; i < 40 && gState != IDLE; ++i) {
                run(0, 10, true, false, 2500);
                gLat = parkedLat + 40.0 / 111320.0;
                run(0, 4, true, false, 100);
                gLat = parkedLat;
                run(0, 1, true, false, 100);
            }
            CHECK(closed(path) && marks(path) == 0 && serverMeters(g_disk.files[path]) == before &&
                  gLastFixMonoMs - coolT0 <= COOL_MS + RESUME_GRACE_MS,
                  "brief accurate jumps after gaps count nothing and don't extend the trip");
        }
        // Poor-accuracy wander at the new stop resumes nothing once the leg is counted.
        {
            const auto path = seenStop(3);
            unseen(15, 20); run(0, 5, true, false, 100);
            const double miles = serverMeters(g_disk.files[path]), parkedLat = gLat;
            for (int i = 0; i < 40 && gState != IDLE; ++i) {
                gLat = parkedLat + (i % 2 ? -9.0 : 0.0) / 111320.0;
                run(3.0f, 4, true, false, 600);
                gLat = parkedLat;
                run(0, 4, true, false, 600);
            }
            CHECK(closed(path) && serverMeters(g_disk.files[path]) == miles, "wander at the new stop adds nothing");
        }

        // The #909 grace: parked fixes that start just before the deadline finish after it.
        {
            const auto path = seenStop(284);                    // 0-283 s
            unseen(15, 14);                                     // 284-297 s
            run(0, 4, true, false, 100);                        // 298-301 s
            CHECK(gState == COOLDOWN && marks(path) == 0, "a leg that ends before the deadline is still open after it");
            run(0, 1, true, false, 100);
            CHECK(gState == COOLDOWN && marks(path) == 1 && isWhole(path) && gCoolT0 == coolT0 + 298000,
                  "the fifth parked fix counts it inside the grace");
        }

        // Its limits hold too: no arrival at the 320 s cap, or after 10 s without evidence.
        for (bool cap : {true, false}) {
            const auto path = seenStop(284);
            unseen(15, 14); run(0, 2, true, false, 100);        // 298-299 s
            if (cap) {
                run(0, 9, true, false, 2500); run(0, 1, true, false, 100);   // 309 s
                run(0, 9, true, false, 2500); run(0, 1, true, false, 100);   // 319 s, the fourth
                CHECK(gState == COOLDOWN && marks(path) == 0, "four parked fixes spread over the grace");
                run(0, 1, true, false, 100);
            } else {
                run(0, 10, true, false, 2500); run(0, 1, true, false, 100);  // 310 s
            }
            CHECK(gState == IDLE && marks(path) == 0 && closed(path) &&
                  gLastFixMonoMs - coolT0 == (cap ? 320000u : 310000u),
                  cap ? "a fifth at the 320 s cap is too late" : "a fix 11 s after the last one is too late");
        }
        // The same with fixes being held: GPS goes silent for 23 s after the first parked fix.
        {
            const auto path = seenStop(270);
            const double before = serverMeters(g_disk.files[path]);
            run(3.0f, 1, true, false, 600); run(0, 1, true, false, 600);
            unseen(15, 20); run(0, 1, true, false, 100);
            CHECK(gState == COOLDOWN && gResumeCount > 0 && gLegStops == 1, "one parked fix, with others held");
            run(0, 22, false); run(0, 1, true, false, 100);
            CHECK(closed(path) && marks(path) == 0 && serverMeters(g_disk.files[path]) == before &&
                  gLastFixMonoMs - coolT0 == 315000u, "a held run doesn't outlast 10 s without evidence either");
        }

        // Cooldown began on a rejected fix, and the car then stopped a little farther on, seen
        // but only while fixes were being held. The next leg still needs its own five accurate
        // fixes: stops at the first place, or weak ones at the second, mustn't settle it.
        for (int seen : {1, 3, 4, 5})
            for (int weak : {0, 2, 5}) {
                resetWorld(); run(15, 60, true, false, 100);
                const std::string path = gTripPath;
                const double before = serverMeters(g_disk.files[path]), total = gTripMeters;
                run(15, 1, true, false, 2500);
                run(11, 1, true, false, 100); run(6, 1, true, false, 100);
                run(0, seen, true, false, 100);                     // 32 m past the last written fix
                unseen(15, 20);
                run(0, weak, true, false, 800, false, 3, 1, 8000);
                run(0, 4, true, false, 100);
                CHECK(gState == COOLDOWN && marks(path) == 0, "four accurate fixes at the second stop aren't enough");
                run(0, 1, true, false, 100);
                CHECK(marks(path) == 1 && fabs(serverMeters(g_disk.files[path]) - before - 332) < 1.5 &&
                      fabs(gTripMeters - total - 332) < 1.5,
                      "a leg after a stop beyond the anchor waits for its own five fixes");
            }

        // The last fix at a brief stop is one the server can't join a leg to: HDOP above 5, or
        // no time. An earlier one there is repeated instead, so turning back keeps both ways.
        for (bool timed : {true, false}) {
            const auto path = seenStop(3);
            const double before = serverMeters(g_disk.files[path]), total = gTripMeters;
            unseen(15, 20); run(0, 2, true, false, 100);
            Fix fx = gLastFix;
            fx.monoMs += 1000; g_millis = fx.monoMs; ++gT;
            if (timed) { fx.utcMs += 1000; fx.hdop = 8; } else { fx.utcMs = 0; fx.hasUtc = false; }
            tripFsmOnFix(fx);
            for (int i = 0; i < 20; ++i) { gLat -= 12.25 / 111320.0; run(0, 1, true, false, 2500); }
            for (int i = 0; i < 3; ++i) { gLat -= 10.0 / 111320.0; run(5, 1, true, false, 100); }
            CHECK(gState == ACTIVE && marks(path) == 1 &&
                  fabs(serverMeters(g_disk.files[path]) - before - 560) < 1.5 && fabs(gTripMeters - total - 310) < 1.5,
                  timed ? "a brief stop that ends on HDOP 8 keeps both ways" : "and so does one that ends on an untimed fix");
        }
        // The same for the fifth parked fix: the mark waits for one the server can use.
        {
            const auto path = seenStop(3);
            unseen(15, 20); run(0, 4, true, false, 100);
            Fix fx = gLastFix;
            fx.monoMs += 1000; g_millis = fx.monoMs; ++gT; fx.utcMs = 0; fx.hasUtc = false;
            tripFsmOnFix(fx);
            CHECK(marks(path) == 0, "an untimed fifth fix isn't marked");
            run(0, 1, true, false, 100);
            CHECK(marks(path) == 1 && isWhole(path), "the next one is, and the drive is whole");
        }
        for (bool splitDue : {false, true}) {
            const auto path = seenStop(3);
            unseen(15, 20, false); run(15, 1, true, false, 100);
            Fix fx = gResumeBuf[0];
            fx.monoMs += 1000; g_millis = fx.monoMs; ++gT; fx.speedMps = 0; fx.hdop = 1; fx.utcMs = 0; fx.hasUtc = false;
            tripFsmOnFix(fx);
            if (splitDue) gTripBytes = TRIP_SPLIT_BYTES;
            run(0, 4, true, false, 100);
            CHECK(marks(path) == 1 && isWhole(path) && (gTripPath != path) == splitDue,
                  splitDue ? "and a split waits for the one that does" : "nor does an untimed held fix take the mark");
        }

        // Wander at the first stop, then no fix at all until one good moving fix. The server
        // skips that one (HDOP), and it mustn't keep the wander before the leg either.
        {
            const auto path = seenStop(3);
            const double parkedLat = gLat;
            gLat = parkedLat - 18.0 / 111320.0; run(3.0f, 1, true, false, 600);
            gLat = parkedLat; run(0, 1, true, false, 600);
            unseen(15, 20, false); run(15, 1, true, false, 100); run(0, 5, true, false, 100);
            CHECK(marks(path) == 1 && isWhole(path), "wander held before a complete outage isn't counted");
        }

        // A size split waits for the arrival, so the leg stays in the closed piece.
        for (int due = 1; due <= 5; ++due) {
            const auto path = seenStop(3);
            unseen(15, 20); run(0, due - 1, true, false, 100);
            gTripBytes = TRIP_SPLIT_BYTES;
            run(0, 5 - due, true, false, 100);
            CHECK(gTripPath == path, "no split while a leg is waiting for its five fixes");
            run(0, 1, true, false, 100);
            const std::string next = gTripPath;
            CHECK(next != path && gState == COOLDOWN && marks(path) == 1 && isWhole(path) &&
                  marks(next) == 0 && serverMeters(g_disk.files[next]) == 0 && gTripMeters == 0,
                  "a size split due during an arrival keeps the leg in the first piece");
        }

        // Nor may it come between a held fix the server skips and the mark after it.
        {
            const auto path = seenStop(3);
            unseen(15, 20, false); run(15, 1, true, false, 100);
            CHECK(gResumeCount == 1 && gResumeBuf[0].hdop > RESUME_COMPACT_MAX_HDOP, "the first fix after an outage has its HDOP");
            gTripBytes = TRIP_SPLIT_BYTES;
            run(0, 5, true, false, 100);
            CHECK(gTripPath != path && marks(path) == 1 && isWhole(path) && marks(gTripPath) == 0 &&
                  serverMeters(g_disk.files[gTripPath]) == 0, "a split while held fixes are written keeps the leg whole");
        }

        // Storage runs low on the fifth fix: it is in the file, so both totals count it.
        {
            const auto path = seenStop(3);
            unseen(15, 20); run(0, 4, true, false, 100);
            const double total = gTripMeters;
            g_disk.capacity = g_disk.used() + FS_STOP_FREE - 1;
            gFsCheckT0 = gLastFixMonoMs - FS_CHECK_MS;
            run(0, 1, true, false, 100);
            CHECK(closed(path) && marks(path) == 1 && isWhole(path) && fabs(gTripMeters - total - 300) < 1,
                  "low storage on the marked point leaves both totals whole");
        }
    }

    printf(g_fail ? "\n%d FAILED\n" : "\nALL PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
