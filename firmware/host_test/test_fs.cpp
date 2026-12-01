// Host harness for 04_trip_logger.ino's file-writing paths (audit F3/F4).
// Compiles the real sketch against stubs and drives the trip FSM with
// synthetic fixes, injecting open failures, flash write errors, and a full
// filesystem. Every surviving trip file is dumped to OUT_DIR so the real
// ingest parser can check it.
#include "arduino_stub.h"

uint32_t g_millis = 0;
uint64_t g_epochMs = 1776177000000ULL;   // 2026-04-14T14:30:00Z; fix times
uint64_t g_epochBaseMs = g_epochMs;      // system clock (stub)
SerialStub Serial;
FakeDisk g_disk;
LittleFSStub LittleFS;
int g_lockDepth = 0;
TwoWire Wire, Wire1;
WiFiStub WiFi;

#include "04_trip_logger.ino"

static constexpr int kCooldownSeconds = COOL_MS / 1000;

#include <filesystem>
#include <fstream>

static int g_fail = 0;
static std::string g_outDir;
#define CHECK(cond, msg) do { if (cond) printf("  PASS %s\n", msg); \
    else { printf("  FAIL %s  (line %d)\n", msg, __LINE__); g_fail++; } } while (0)

static double gLat = 37.0, gLon = -122.0;

static void resetWorld() {
    g_watchdog = WatchdogStub(); loopTaskWDTEnabled = false; gLoopWatchdogArmed = false;
    gLoopWatchdogTimeoutMs = 0; gStartupWatchdog = startup_watchdog::Policy(); gStartupWatchdogRecord.magic = 0;
    g_resetReason = ESP_RST_POWERON;
    gDebugMode.store(hostDebugMode());
    gProductionDisplayReady = gProductionDisplayFailed = gProductionDisplayBegun = false;
    gProductionHaveOutput = gProductionWireReady = false;
    gModeFeedback = false; gDisplayOwner = DisplayOwner::Production;
    gDisplayModel = display::DisplayModel();
    gDegraded = startup::DegradedPolicy();
    gFsDemand = 0; gJournalReady = gJournalStarted = false;
    gJournalSealing = gJournalBootReported = false; gJournalSealRequested = gJournalSealDone = gJournalSealOk = false;
    gJournal.~EventLog(); new (&gJournal) diagnostics::EventLog(&gSdJournalFs, &gFlashJournalFs);
    g_disk = FakeDisk();
    g_sdDisk = FakeDisk(); g_sdDisk.mounted = false; g_sdDisk.renameOverwrites = false;
    SD.dirs.clear(); SD.cardPresent = false; SD.begins = SD.ends = 0;
    SD.corruptFat = false; gSdFatChecked = false;
    gPmuPeripheralChecked = gPmuPeripheralWarning = false;
    gTripFS = &LittleFS; gSdMounted = false; gFlashMounted = true;
    gFlashTripsReady = true;
    gSdUnavailable = false; gSdWriteFailures = 0;
    gSdUploadOffset = gFlashUploadOffset = 0;
    g_powerEvents.clear();
    g_partition = PartitionStub();
    LittleFS.dirs.clear();
    LittleFS.mkdir(TRIP_DIR);
    prefs.kv.clear();
    Preferences::durableBytes.clear();
    Preferences::failWriteBytes = Preferences::failReadBytes = false;
    Serial.log.clear();
    GPSSerial = HardwareSerial(1);
    gGpsConfig = GpsConfig(); gGpsUbxRx = GpsUbxRx();
    gState = IDLE; gTripPath[0] = 0; gTripWriteFailed = false;
    gTripBytes = 0; gTripHash = micro_discard::kHashOffset;
    gPendingDiscards.clear(); gPendingDiscardsLoaded = false; gPendingDiscardRetryMs = 0;
    gPendingDiscardLoadFailed = false;
    gPendCount = gPendHead = 0; armBufReset(); gHaveLastFix = false;
    gClockSet = true;
    PMU = XPowersAXP2101(); gPmuIrqFlag = false;
    Wire = TwoWire(); Wire1 = TwoWire(); g_pinModes.clear(); g_pinLevels.clear();
    gVbusLost = false; gVbusOffPending = false;
    gVbusRetry = VbusRetry::None; gVbusRetryMs = gVbusOffReadMs = 0;
    gPmuIrqRetry = false; gPmuIrqReadMs = 0; gBatteryThresholds = -1;
    gPmuIrqEnableRetry = false; gPmuIrqEnableMs = 0; memset(gPmuIrqHandled, 0, sizeof(gPmuIrqHandled));
    g_httpCode = 200; g_httpRequests = 0; g_httpLastBody.clear(); g_httpHook = nullptr;
    g_httpBodies.clear();
    g_httpConnectMs = g_httpWriteMs = g_httpHeaderMs = g_httpByteMs = 0;
    g_httpTripReplyByteHook = nullptr;
    g_httpConnectTimeouts.clear(); g_httpReadTimeouts.clear();
    gChargeState = pmu_read::ChargeState::Unconfirmed; gChargeTargetVerified = false;
    gEarlyChargeDisabled = true; gEarlyChargeTimeoutPending = false;
    gChargeChecked = gChargePauseRequested = false; gChargeFailures = 0; gChargeCheckT0 = 0;
    gChargeFirstResolved = false; gChargeFirstMs = 0;
    gNetBusy = false; gNetHold = false; gNetAbort = false;
    gTripUploadFileClosed = true;
    gNetLastAttemptMs = 0; gNetRetryMs = 0; gNetRetryNow = false; WiFi = WiFiStub();
    g_failMutexCreate = false; g_taskCreates = 0; g_restarts = 0;
    gIdleSince = g_millis; g_lockDepth = 0;
    g_delayHook = nullptr; g_taskDelayHook = nullptr;
}

// Run loop() every 100 ms for `ms`, stopping when simulated PMU power-off
// ends the boot. A deliberately failed shutdown returns for recovery tests.
static void loopFor(uint32_t ms) {
    uint32_t end = g_millis + ms;
    try {
        while ((int32_t)(g_millis - end) < 0) { g_millis += 100; loop(); }
    } catch (const PoweredOff&) {}
}

// Advance the clock a second at a time with the die at `c`, servicing the
// charge guard as loop() does.
static void dieFor(float c, int seconds) {
    for (int i = 0; i < seconds; ++i) {
        PMU.dieC = c;
        g_millis += 1000;
        serviceChargeTemp();
    }
}

static int logCount(const char* frag) {
    int n = 0;
    for (auto& l : Serial.log) if (l.find(frag) != std::string::npos) n++;
    return n;
}

// One synthetic fix per second at `mps`, heading north. In this FSM-only
// harness gClockSet models whether the RMC supplied a valid epoch; the real
// parser's independence from the system clock is checked by test_gps.
static void drive(float mps, int seconds) {
    for (int i = 0; i < seconds; ++i) {
        g_millis += 1000; g_epochMs += 1000;
        gLat += mps / 111320.0;
        Fix fx{};
        fx.lat = gLat; fx.lon = gLon; fx.speedMps = mps; fx.hdop = 0.9f;
        fx.monoMs = g_millis; fx.hasUtc = gClockSet; fx.utcMs = fx.hasUtc ? g_epochMs : 0;
        tripFsmOnFix(fx);
        pollPmu();          // as loop() does after each fix
        confirmVbusOff();
    }
}

// USB power changes as the PMU reports them: level + latched interrupt.
static void vbus(bool on) {
    PMU.vbusIn = on;
    (on ? PMU.insertIrq : PMU.removeIrq) = true;
    gPmuIrqFlag = true;
}

static std::vector<std::string> tripFiles() {
    std::vector<std::string> v;
    for (auto& kv : g_disk.files) if (kv.first.rfind("/trips/", 0) == 0) v.push_back(kv.first);
    return v;
}
static int count(const std::string& s, const std::string& tok) {
    int n = 0; for (size_t p = s.find(tok); p != std::string::npos; p = s.find(tok, p + 1)) n++; return n;
}
static std::vector<std::string> times(const std::string& d) {
    std::vector<std::string> v;
    for (size_t p = d.find("<time>"); p != std::string::npos; p = d.find("<time>", p + 1))
        v.push_back(d.substr(p + 6, d.find("</time>", p) - p - 6));
    return v;
}
static std::string iso(uint64_t ms) { char b[25]; isoFromEpochMs(ms, b, sizeof b); return b; }
static bool logHas(const char* frag) {
    for (auto& l : Serial.log) if (l.find(frag) != std::string::npos) return true;
    return false;
}
static bool wellFormedShape(const std::string& d) {
    // prologue at start, epilogue at end, every trkpt line complete
    if (d.rfind("<?xml", 0) != 0) return false;
    if (d.size() < 22 || d.compare(d.size() - 22, 22, "</trkseg></trk></gpx>\n") != 0) return false;
    return count(d, "<trkpt ") == count(d, "</trkpt>");
}

// XML whitespace grows a real SD trip near the boundary without simulating
// twenty hours of driving. Keep the byte counter in sync with the file.
static void padTripTo(size_t bytes) {
    auto& data = g_sdDisk.files.at(gTripPath);
    data.append(bytes - data.size(), ' ');
    gTripBytes = data.size();
}
// setup()'s halt loops never return: a delay() hook throws this to stop one.
struct Halted {};
static bool g_chargeAtMount = false, g_chargeWhileHot = false, g_chargeWhenCool = false;

static void dump(const char* test) {
    int i = 0;
    for (auto& f : tripFiles()) {
        std::ofstream o(g_outDir + "/" + test + "_" + std::to_string(i++) + ".gpx", std::ios::binary);
        o << g_disk.files[f];
    }
}

int main(int argc, char** argv) {
    g_outDir = argc > 1 ? argv[1] : ".";

    printf("T0 trkpt format (GPX 1.0, slim)\n");
    {
        resetWorld();
        Fix fx{}; fx.lat = -33.868820; fx.lon = 151.209296; fx.speedMps = 27.123f;
        fx.hdop = 12.3f; fx.hasUtc = true; fx.utcMs = g_epochMs;
        const std::string pt = "<trkpt lat=\"-33.868820\" lon=\"151.209296\">"
            "<time>2026-04-14T14:30:00Z</time><speed>27.12</speed><hdop>12.3</hdop></trkpt>\n";
        for (int seg = 0; seg < 2; ++seg) {
            g_disk.files.erase("/t.gpx");
            FileWriter w("/littlefs", "/t.gpx", /*create=*/true);
            fx.newSegment = seg; appendTrkpt(w, fx);
            CHECK(w.commit(), "commit ok");
            CHECK(g_disk.files["/t.gpx"] == (seg ? "</trkseg><trkseg>\n" + pt : pt),
                  seg ? "exact line (with segment break)" : "exact line");
        }
        // A typical point, against the F1 budget.
        fx.newSegment = false;
        fx.lat = 37.123456; fx.lon = -122.123456; fx.speedMps = 15; fx.hdop = 0.9f;
        FileWriter w("/littlefs", "/typical.gpx", /*create=*/true);
        appendTrkpt(w, fx);
        CHECK(w.commit(), "typical point commits");
        size_t n = g_disk.files["/typical.gpx"].size();
        printf("  (typical point: %zu bytes, was 281)\n", n);
        CHECK(n <= 120, "typical point fits the ~118 B budget");
        // A garbage speed value must not overflow the line buffer and be
        // mistaken for a write failure (which would end the trip).
        fx.speedMps = 1e30f;
        FileWriter w2("/littlefs", "/absurd.gpx", /*create=*/true);
        appendTrkpt(w2, fx);
        CHECK(w2.commit(), "absurd speed value still writes");
    }

    printf("T1 normal trip\n");
    {
        resetWorld();
        drive(0, 5); drive(15, 75); drive(0, kCooldownSeconds + 20);
        auto v = tripFiles();
        CHECK(gState == IDLE && v.size() == 1, "one finalized trip, FSM idle");
        if (v.size() == 1) {
            auto& d = g_disk.files[v[0]];
            CHECK(wellFormedShape(d), "complete, well-formed shape");
            CHECK(count(d, "<trkpt ") == 75 + kCooldownSeconds + 1, "all fixes recorded (ARMING, driving, cooldown through its deadline)");
        }
        dump("T1");
    }

    printf("T2 trip file can't be opened (F3)\n");
    {
        resetWorld();
        g_disk.failNextOpens = 1;
        drive(15, 11);
        CHECK(gState != ACTIVE && gTripPath[0] == 0, "stays out of ACTIVE, no active path");
        CHECK(tripFiles().empty(), "no file left behind");
        CHECK(logHas("could not create trip file"), "logged loudly");
        drive(15, 40); drive(0, kCooldownSeconds + 20);
        auto v = tripFiles();
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "re-arms and records a valid trip");
        dump("T2");
    }

    printf("T3 failed opening batch preserves complete points (#794)\n");
    for (const char* fault : {"write", "sync", "close"}) {
        resetWorld();
        g_disk.tripFailOperation = fault;
        drive(15, 11);
        CHECK(gState != ACTIVE && gTripPath[0] == 0, "stays out of ACTIVE");
        if (std::strcmp(fault, "write") == 0) {
            CHECK(tripFiles().empty(), "verified point-free opening file removed");
        } else {
            auto files = tripFiles();
            CHECK(files.size() == 1 && wellFormedShape(g_disk.files.at(files.front())) &&
                  count(g_disk.files.at(files.front()), "</trkpt>") == 11,
                  "all readable opening points survive a failed sync or close");
        }
        CHECK(g_disk.openHandles == 0, "opening batch and recovery release all handles");
    }
    {
        resetWorld();
        const std::string path = "/trips/t000001.gpx";
        g_disk.failReadPath = path;
        g_disk.failReadAfter = 0;
        g_disk.tripFailOperation = "sync";
        drive(15, 11);
        CHECK(g_disk.files.count(path) && !gTripPath[0], "an unreadable opening batch is left for boot repair");
        g_disk.failReadPath.clear();
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files.count(path) && wellFormedShape(g_disk.files.at(path)),
              "boot repair closes the preserved opening batch once reads recover");
    }

    printf("T4 flash write error mid-trip (F4)\n");
    {
        resetWorld();
        drive(15, 40);
        CHECK(gState == ACTIVE, "trip running");
        g_disk.tripFailOperation = "sync";
        drive(15, 1);
        CHECK(gState == IDLE && gTripPath[0] == 0, "trip ended on the failed write");
        CHECK(logHas("write to /trips/t000001.gpx failed"), "logged loudly");
        auto v = tripFiles();
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "file trimmed and closed: valid");
        CHECK(!g_disk.files.count("/trips/t000001.gpx.fix"), "no .fix left over");
        drive(15, 40); drive(0, kCooldownSeconds + 20);
        CHECK(tripFiles().size() == 2, "next trip starts normally");
        dump("T4");
    }

    printf("T5 filesystem fills mid-trip\n");
    {
        resetWorld();
        drive(15, 30);
        g_disk.capacity = g_disk.used() + 300;   // room for ~2.5 more points;
                                                  // under the guard's 30 s check
        drive(15, 3);
        CHECK(gTripPath[0] == 0 && gState != ACTIVE && gState != COOLDOWN, "trip ended when the filesystem filled");
        auto v = tripFiles();
        const std::string& d = g_disk.files[v[0]];
        CHECK(v.size() == 1 && wellFormedShape(d), "space from the torn point suffices for in-place repair");
        CHECK(count(d, "<trkpt ") == count(d, "</trkpt>"), "partial point removed without copying the trip");
        CHECK(isComplete(LittleFS, v[0].c_str()), "repaired full-store trip can upload");
        CHECK(logHas("Trip finalized"), "successful repair is reported");
        drive(15, 20);
        CHECK(tripFiles().size() == 1 && gTripPath[0] == 0, "no new trip while full, nothing left behind");
        g_disk.capacity = 1 << 22;                // uploads freed space
        fsckAllTrips(LittleFS);
        CHECK(wellFormedShape(g_disk.files[v[0]]), "boot fsck repairs it once there is room");
        dump("T5");
    }

    printf("T6 complete epilogue fails to sync\n");
    {
        resetWorld();
        drive(15, 40); drive(0, kCooldownSeconds);
        CHECK(gState == COOLDOWN, "about to finalize");
        g_disk.tripFailuresToSkip = 1;           // the last point syncs...
        g_disk.tripFailOperation = "sync";       // ...the visible epilogue doesn't
        drive(0, 1);
        auto v = tripFiles();
        CHECK(gState == IDLE && v.size() == 1, "finalized");
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "repaired to a valid file");
        CHECK(logHas("fsck: repaired"), "visible closing tag does not bypass checked repair");
        dump("T6");
    }

    printf("T7 trip file vanishes mid-trip\n");
    {
        resetWorld();
        drive(15, 40);
        g_disk.files.erase(gTripPath);
        drive(15, 1);
        CHECK(gState == IDLE, "trip ended");
        CHECK(tripFiles().empty(), "no epilogue-only or empty file created");
    }

    printf("T8 micro-trip still discarded\n");
    {
        resetWorld();
        drive(3, 12); drive(0, kCooldownSeconds + 20);
        CHECK(tripFiles().empty() && logHas("Discarding micro-trip"), "discarded");
    }

    printf("T9 truncate fails -> original kept\n");
    {
        resetWorld();
        std::string partial = std::string(GPX_PROLOGUE) + "<trkpt lat=\"1\" lon=\"2\"></trkpt>\n<trkpt lat=";
        g_disk.files["/trips/t000009.gpx"] = partial;
        g_disk.repairFailOperation = "truncate";
        CHECK(!repairIfNeeded(LittleFS, "/trips/t000009.gpx"), "reports failure");
        CHECK(g_disk.files["/trips/t000009.gpx"] == partial, "original untouched");
        CHECK(!g_disk.files.count("/trips/t000009.gpx.fix"), "no repair copy created");
    }

    printf("T10 free-space guard ends a trip before the partition fills (F1)\n");
    {
        resetWorld();
        drive(15, 40);
        CHECK(gState == ACTIVE, "trip running");
        g_disk.capacity = g_disk.used() + 30 * 1024;   // 30 KB left
        drive(15, 120);
        auto v = tripFiles();
        CHECK(gTripPath[0] == 0 && v.size() == 1, "trip ended by the guard");
        CHECK(logHas("storage nearly full"), "logged loudly");
        CHECK(!logHas("failed"), "no write ever failed");
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "file complete");
        CHECK(v.size() == 1 && isComplete(LittleFS, v[0].c_str()), "offered for upload");
        CHECK(g_disk.capacity - g_disk.used() >= 20 * 1024, "stopped with the reserve intact");
        dump("T10");
    }

    printf("T11 no trip starts while storage is full (F1)\n");
    {
        resetWorld();
        g_disk.capacity = 60 * 1024;                   // under the 64 KB start threshold
        drive(15, 180);
        int warns = 0;
        for (auto& l : Serial.log) if (l.find("trip storage full") != std::string::npos) warns++;
        CHECK(tripFiles().empty() && gTripPath[0] == 0, "nothing recorded, no file created");
        CHECK(warns >= 2 && warns <= 4, "warns about once a minute, not on every fix");
        g_disk.capacity = 1 << 22;                     // uploads freed space
        drive(15, 40); drive(0, kCooldownSeconds + 20);
        auto v = tripFiles();
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "records again once there's room");
    }

    printf("T12 USB dips while driving (cranking, start-stop) don't split the trip (F10)\n");
    {
        resetWorld();
        drive(15, 40);
        vbus(false); drive(15, 2); vbus(true);      // 2 s brown-out
        drive(15, 30);
        vbus(false); drive(0, 1); vbus(true);       // start-stop restart at a light
        drive(15, 30); drive(0, kCooldownSeconds + 20);
        auto v = tripFiles();
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "one trip, not three");
        CHECK(logCount("dipped and came back") == 2 && !logHas("car off"), "both dips ignored");
        CHECK(!gVbusLost, "still on USB power");
    }

    printf("T13 car switched off: trip finalized after 10 s (F10)\n");
    {
        resetWorld();
        drive(15, 40); drive(0, 5);
        vbus(false);
        drive(0, 9);
        CHECK(gTripPath[0] != 0, "not yet at 9 s");
        drive(0, 2);
        auto v = tripFiles();
        CHECK(gTripPath[0] == 0 && gVbusLost, "finalized at 10 s, on battery");
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "file complete");
        CHECK(logHas("car off"), "logged");
    }

    printf("T14 missed INSERT interrupt: level re-read before acting (F10)\n");
    {
        resetWorld();
        drive(15, 40);
        vbus(false); drive(15, 3);
        PMU.vbusIn = true;                          // power back, no interrupt seen
        drive(15, 15);
        CHECK(gState == ACTIVE && gTripPath[0] != 0 && !gVbusLost, "trip continues");
    }

    printf("T15 REMOVE and INSERT latched together (F10)\n");
    {
        resetWorld();
        drive(15, 40);
        PMU.vbusIn = true; PMU.removeIrq = PMU.insertIrq = true; gPmuIrqFlag = true;
        drive(15, 15);
        CHECK(gState == ACTIVE && !gVbusLost, "power is on: nothing to do");
        PMU.vbusIn = false; PMU.removeIrq = PMU.insertIrq = true; gPmuIrqFlag = true;
        drive(0, 11);
        CHECK(gTripPath[0] == 0 && gVbusLost, "power is off: confirmed and finalized");
    }

    printf("T16 rejected uploads are set aside, not retried forever (F6)\n");
    {
        resetWorld();
        drive(15, 40); drive(0, kCooldownSeconds + 20);
        auto v = tripFiles();
        std::string path = v.empty() ? "" : v[0], content = g_disk.files[path];
        g_httpCode = 500; uploadPending();
        CHECK(g_httpRequests == 1 && g_httpLastBody == content, "the whole file is sent");
        CHECK(g_disk.files.count(path) && hasPending(), "500: kept and retried");
        g_httpCode = -1; uploadPending();
        CHECK(g_disk.files.count(path) && hasPending(), "network error: kept and retried");
        g_httpCode = 401; uploadPending();
        CHECK(g_disk.files.count(path) && hasPending(), "401 (token mismatch): kept and retried");
        g_httpCode = 400; uploadPending();
        CHECK(!g_disk.files.count(path) && g_disk.files.count(path + ".bad"), "400: set aside as .bad");
        CHECK(g_disk.files[path + ".bad"] == content, ".bad file intact for inspection");
        CHECK(logHas("server rejected the file"), "logged loudly");
        int before = g_httpRequests;
        CHECK(!hasPending(), "nothing left to upload");
        uploadPending();
        CHECK(g_httpRequests == before, "never resent");
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path + ".bad"] == content, "fsck leaves it alone");

        drive(15, 40); drive(0, kCooldownSeconds + 20);              // next trip: 413
        g_httpCode = 413; uploadPending();
        CHECK(tripFiles().size() == 2 && !hasPending(), "413: set aside as .bad too");

        drive(15, 40); drive(0, kCooldownSeconds + 20);              // next trip: accepted
        g_httpCode = 200; uploadPending();
        CHECK(tripFiles().size() == 2 && !hasPending(), "200: uploaded and deleted");
    }

    printf("T17 hot car: charging pauses at once, resumes as the AC cools it (N4)\n");
    {
        resetWorld();
        PMU.dieC = 65;                               // cabin ~56 C at start-up
        serviceChargeTemp();                         // setup()'s first check
        CHECK(!PMU.chargeEnabled && logHas("too hot"), "paused at boot, before any charging");
        float resumedAt = -1;
        for (float c = 65; c >= 35; c -= 0.5f) {     // AC: ~1 C a minute
            dieFor(c, 30);
            if (resumedAt < 0 && PMU.chargeEnabled) resumedAt = c;
        }
        printf("  (resumed at die %.1f C ~ battery %.1f C)\n", resumedAt, resumedAt - DIE_OFFSET_C);
        CHECK(resumedAt <= 47.0f && resumedAt > 46.0f, "resumed on its own near 47 C");
        CHECK(PMU.chargeEnabled, "charging at the end");
    }

    printf("T18 charger self-heating can't make it toggle (N4)\n");
    {
        resetWorld();
        // Die = cabin-driven 51 C, +4 C while charging (measured ~2-5 C).
        int toggles = 0; bool last = true;
        PMU.chargeEnabled = true;
        for (int i = 0; i < 60 * 30; ++i) {          // 30 minutes
            dieFor(PMU.chargeEnabled ? 55.0f : 51.0f, 1);
            if (PMU.chargeEnabled != last) { toggles++; last = PMU.chargeEnabled; }
        }
        CHECK(toggles == 1 && !PMU.chargeEnabled, "pauses once and stays paused");
        dieFor(50, 120);                             // still above the resume line
        CHECK(!PMU.chargeEnabled, "no resume between 47 and 54 C");
    }

    printf("T19 a pause left over from before a reset doesn't stick (N4)\n");
    {
        resetWorld();
        PMU.chargeEnabled = false;                   // PMU state survives an ESP32 reset
        PMU.dieC = 35;
        serviceChargeTemp();
        CHECK(PMU.chargeEnabled, "re-enabled on the first check");
    }

    printf("T20 cold, unreadable sensor, check interval (N4)\n");
    {
        resetWorld();
        PMU.dieC = 5; serviceChargeTemp();
        CHECK(!PMU.chargeEnabled && logHas("too cold"), "paused below ~0 C battery");
        dieFor(12, 60);
        CHECK(!PMU.chargeEnabled, "still paused at ~3 C battery");
        dieFor(15, 60);
        CHECK(PMU.chargeEnabled, "resumed above ~5 C battery");
        dieFor(NAN, 60);
        CHECK(!PMU.chargeEnabled && logHas("unreadable"), "unreadable sensor: fail safe");
        dieFor(35, 60);
        CHECK(PMU.chargeEnabled, "recovers when the sensor reads again");
        dieFor(60, 10);
        CHECK(PMU.chargeEnabled, "checked every 30 s, not every loop");
        dieFor(60, 30);
        CHECK(!PMU.chargeEnabled, "acted on at the next check");
    }

    printf("T21 legacy repair rename failure preserves the original for a later boot\n");
    {
        resetWorld();
        const std::string path = "/trips/t000021.gpx";
        const std::string partial = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>\n<trkpt lat=";
        g_disk.files[path] = partial;
        g_disk.files[path + ".fix"] = partial.substr(0, partial.rfind("</trkpt>") + 8) + "\n" + GPX_EPILOGUE;
        g_disk.failRenames = 1;
        CHECK(!repairIfNeeded(LittleFS, path.c_str()), "rename failure is reported");
        CHECK(g_disk.files.count(path) && g_disk.files[path] == partial,
              "original survives failed replacement byte for byte");
        CHECK(g_disk.removeCount == 0, "no delete-before-rename power-loss window");
        CHECK(g_disk.files.count(path + ".fix"), "complete repair copy also retained");
        CHECK(!isComplete(LittleFS, path.c_str()), "partial original cannot upload");
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files.count(path) && wellFormedShape(g_disk.files[path]),
              "next boot repairs and publishes the queued trip");
        CHECK(!g_disk.files.count(path + ".fix"), "successful rename consumes temporary copy");
    }

    printf("T22 reset or stale NVS counter cannot overwrite queued trips\n");
    {
        resetWorld();
        drive(15, 40); endTrip(false);
        const std::string first = g_disk.files["/trips/t000001.gpx"];
        prefs.kv.clear();                         // NVS reset, LittleFS retained
        g_disk.files["/trips/t000002.gpx.bad"] = "quarantined evidence";
        g_disk.files["/trips/t000003.gpx.fix"] = "repair evidence";
        drive(15, 40); endTrip(false);
        CHECK(g_disk.files["/trips/t000001.gpx"] == first, "first trip is not truncated");
        CHECK(g_disk.files.count("/trips/t000004.gpx") &&
              wellFormedShape(g_disk.files["/trips/t000004.gpx"]), "new trip gets a free filename");
        CHECK(g_disk.files["/trips/t000002.gpx.bad"] == "quarantined evidence" &&
              g_disk.files["/trips/t000003.gpx.fix"] == "repair evidence",
              "quarantined and repair names remain reserved");
        prefs.kv.clear();                         // another failed persistence/reset
        drive(15, 40); endTrip(false);
        CHECK(g_disk.files.count("/trips/t000005.gpx"), "repeated stale counter still selects a free name");
        CHECK(g_disk.files["/trips/t000001.gpx"] == first, "oldest queued trip remains intact");
    }

    printf("T23 mount failure must not autoformat queued mileage\n");
    {
        resetWorld();
        g_disk.files["/trips/t000023.gpx"] = "irreplaceable trip";
        g_disk.failMount = true;
        CHECK(!mountTripStorage(), "mount error stops initialization");
        CHECK(!g_disk.formatRequested, "format-on-failure is disabled");
        CHECK(g_disk.formatAttempts == 0, "non-erased partition is never formatted");
        CHECK(g_disk.files["/trips/t000023.gpx"] == "irreplaceable trip", "queued bytes preserved");
        g_disk.failMount = false;
        CHECK(mountTripStorage(), "a later successful mount recovers normally");
        CHECK(g_disk.files["/trips/t000023.gpx"] == "irreplaceable trip", "successful mount also preserves data");
    }

    printf("T23a only a fully erased partition can be provisioned (#76)\n");
    {
        resetWorld();
        g_disk.files["/trips/queued.gpx"] = "queued trip";
        CHECK(mountTripStorage(), "existing filesystem mounts normally");
        CHECK(g_partition.finds == 0 && g_disk.formatAttempts == 0,
              "successful mount skips the raw scan and format");

        for (size_t capacity : {0x260000U, 0x660000U}) {
            resetWorld();
            g_disk.failMount = true;
            g_disk.capacity = capacity;
            g_partition.partition.size = capacity;
            g_partition.bytes.assign(capacity, 0xFF);
            // Data at the very end, including beyond the old partition's end,
            // must prevent provisioning after a failed mount.
            g_partition.bytes.back() = 0xFE;
            CHECK(!mountFlashStorage() && g_disk.formatAttempts == 0 &&
                  g_partition.readBytes == capacity && g_partition.bytes.back() == 0xFE,
                  "failed mount preserves a nonblank installed partition of either size");
            g_partition.bytes.back() = 0xFF;
            g_partition.readBytes = 0;
            g_disk.mountAttempts = 0;
            setup();
            CHECK(logHas("Setup complete") && g_taskCreates == 1,
                  "first flash on fully erased storage completes setup and starts worker");
            CHECK(g_disk.formatAttempts == 1 && g_disk.mountAttempts == 2 && !g_disk.formatRequested,
                  "provisions once then remounts with format-on-failure disabled");
            CHECK(g_partition.readBytes == capacity && !g_partition.wrongLookup &&
                  g_disk.partitionLabel == "spiffs", "reads the entire installed partition");
            g_disk.files["/trips/queued.gpx"] = "queued trip";
            CHECK(mountTripStorage() && g_disk.formatAttempts == 1 &&
                  g_disk.files["/trips/queued.gpx"] == "queued trip",
                  "next mount preserves trips without provisioning again");
        }

        // Exercise the first byte, both sides of a read boundary, and the
        // last byte of a short final chunk. Sampling must never suffice.
        for (size_t dirtyAt : {0U, 1023U, 1024U, 2500U}) {
            resetWorld();
            g_disk.failMount = true;
            g_partition.partition.size = 2501;
            g_partition.bytes.assign(2501, 0xFF);
            g_partition.bytes[dirtyAt] = 0xFE;
            const auto before = g_partition.bytes;
            CHECK(!mountTripStorage() && g_disk.formatAttempts == 0 &&
                  g_partition.bytes == before && logHas("contains non-erased data"),
                  "even one programmed bit prevents formatting and explains the halt");
        }

        resetWorld();
        g_disk.failMount = true;
        g_partition.partition.size = 2501;
        g_partition.bytes.assign(2501, 0xFF);
        CHECK(mountTripStorage() && g_partition.readBytes == 2501 &&
              g_partition.readOffsets == std::vector<size_t>({0, 1024, 2048}),
              "erased short final chunk is read in full and provisions safely");

        for (size_t failAt : {0U, 1024U, 2048U}) {
            resetWorld();
            g_disk.failMount = true;
            g_partition.bytes.assign(8192, 0xFF);
            g_partition.failReadAt = failAt;
            CHECK(!mountTripStorage() && g_disk.formatAttempts == 0 &&
                  logHas(("read failed at offset " + std::to_string(failAt)).c_str()),
                  "a raw read error at any point prevents formatting and reports its offset");
        }
        for (bool missing : {false, true}) {
            resetWorld();
            g_disk.failMount = true;
            g_partition.missing = missing;
            g_partition.partition.size = 0;
            CHECK(!mountTripStorage() && g_disk.formatAttempts == 0 &&
                  g_partition.readOffsets.empty() && logHas("check the flashed partitions.csv"),
                  "missing or zero-sized partition cannot authorize formatting and explains the halt");
        }
        for (bool failFormat : {false, true}) {
            resetWorld();
            g_disk.failMount = true;
            g_partition.bytes.assign(8192, 0xFF);
            g_disk.failFormat = failFormat;
            g_disk.failRemount = !failFormat;
            CHECK(!mountTripStorage() && g_disk.formatAttempts == 1 &&
                  !g_disk.formatRequested && logHas("provisioning failed"),
                  "format or remount failure halts without an unconditional format retry");
        }
    }

    printf("T24 boot repair snapshots the directory before mutating it\n");
    {
        resetWorld();
        g_disk.invalidateDirectoryOnMutation = true;
        const std::string partial = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>\n<trkpt lat=";
        g_disk.files["/trips/a.gpx"] = "empty trip";
        g_disk.files["/trips/b.gpx"] = partial;
        g_disk.files["/trips/c.gpx"] = partial;
        g_disk.files["/trips/d.gpx"] = partial;
        g_disk.files["/trips/e.gpx.bad"] = "quarantined evidence";
        fsckAllTrips(LittleFS);
        CHECK(!g_disk.files.count("/trips/a.gpx"), "garbage entry removed");
        for (const char* path : {"/trips/b.gpx", "/trips/c.gpx", "/trips/d.gpx"})
            CHECK(wellFormedShape(g_disk.files[path]), "every snapshotted trip repaired");
        CHECK(g_disk.files["/trips/e.gpx.bad"] == "quarantined evidence", "other files untouched");
        CHECK(g_disk.mutationsWithDirectoryOpen == 0, "no mutation while directory is open");
        CHECK(g_disk.openDirectories == 0 && g_lockDepth == 0, "directory and lock released");
    }

    printf("T25 network stack diagnostics report bytes and flag low headroom\n");
    {
        resetWorld();
        g_stackHighWaterBytes = 4096;
        reportNetworkStack("test");
        CHECK(logHas("minimum free 4096 / 12288 bytes"), "watermark uses ESP-IDF bytes without word conversion");
        CHECK(!logHas("WARNING"), "adequate simulated headroom has no warning");
        g_stackHighWaterBytes = 1024;
        reportNetworkStack("test");
        CHECK(logHas("WARNING: low headroom"), "low simulated watermark requests attention");
        g_stackHighWaterBytes = 4096;
    }

    printf("T26 stale repair copies are reclaimed only after comparing their bytes\n");
    {
        const std::string path = "/trips/t000026.gpx";
        const std::string points = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>";
        const std::string complete = points + "\n" + GPX_EPILOGUE;
        for (const std::string& stale : {std::string(), points.substr(0, 80), complete}) {
            resetWorld();
            g_disk.files[path] = complete;
            g_disk.files[path + ".fix"] = stale;
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path] == complete, "complete original kept byte for byte");
            CHECK(!g_disk.files.count(path + ".fix"), "redundant repair bytes reclaimed");
            int removes = g_disk.removeCount;
            fsckAllTrips(LittleFS);
            CHECK(g_disk.removeCount == removes, "second boot makes no further changes");
        }
        resetWorld();
        g_disk.files[path] = points + "\n<trkpt lat=";
        g_disk.files[path + ".fix"] = complete;
        g_disk.capacity = g_disk.used();
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == complete && !g_disk.files.count(path + ".fix"),
              "verified finished repair publishes without extra free space");
        resetWorld();
        g_disk.files[path] = points + "\n<trkpt lat=";
        g_disk.files[path + ".fix"] = points + "\n</trkseg>";
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == complete && !g_disk.files.count(path + ".fix"),
              "interrupted repair epilogue is safely regenerated");
        resetWorld();
        const std::string partial = points + "\n<trkpt lat=";
        g_disk.files[path] = partial;
        g_disk.files[path + ".fix"] = complete;
        g_disk.failRenames = 1;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == partial && g_disk.files[path + ".fix"] == complete,
              "failed publish of existing repair leaves both copies intact");
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == complete && !g_disk.files.count(path + ".fix"),
              "existing repair rename retries on next boot");
    }

    printf("T27 orphan repair copies recover without discarding the only copy\n");
    {
        const std::string path = "/trips/t000027.gpx";
        const std::string points = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>";
        const std::string complete = points + "\n" + GPX_EPILOGUE;
        for (const std::string& orphan : {complete, points + "\n<trkpt lat="}) {
            resetWorld();
            g_disk.files[path + ".fix"] = orphan;
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path] == complete && !g_disk.files.count(path + ".fix"),
                  "complete points from orphan become a queued GPX");
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path] == complete, "recovered trip survives repeated boot");
        }
        for (const std::string& unknown : {std::string("unrecognized evidence"), std::string(GPX_PROLOGUE)}) {
            resetWorld();
            g_disk.files[path + ".fix"] = unknown;
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path + ".fix"] == unknown && !g_disk.files.count(path),
                  "unrecoverable sole copy retained without publishing");
        }
        resetWorld();
        g_disk.files[path + ".fix"] = complete;
        g_disk.failRenames = 1;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path + ".fix"] == complete && !g_disk.files.count(path),
              "failed orphan rename preserves sole copy");
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == complete, "orphan rename retried next boot");

        for (bool full : {false, true}) {
            resetWorld();
            const std::string partial = points + "\n<trkpt lat=";
            g_disk.files[path + ".fix"] = partial;
            if (full) g_disk.capacity = g_disk.used();
            else g_disk.repairFailOperation = "sync";
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path].starts_with(points), "failed orphan repair preserves every complete point");
            CHECK(!isComplete(LittleFS, path.c_str()), "failed repair is not uploaded");
            g_disk.capacity = 1 << 22;
            g_disk.repairFailOperation.clear();
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path] == complete, "repair retries after storage recovers");
        }
    }

    printf("T28 ambiguous repair collisions and IO failures preserve both copies\n");
    {
        const std::string path = "/trips/t000028.gpx";
        const std::string partial = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>\n<trkpt lat=";
        const std::string other = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"3\" lon=\"4\"></trkpt>\n" + GPX_EPILOGUE;
        resetWorld();
        g_disk.files[path] = partial;
        g_disk.files[path + ".fix"] = other;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == partial && g_disk.files[path + ".fix"] == other,
              "unequal original and repair copy both retained");
        CHECK(g_disk.flushCount == 0 && g_disk.removeCount == 0, "ambiguous copy is never truncated");
        resetWorld();
        g_disk.files[path + ".bad"] = "quarantined evidence";
        g_disk.files[path + ".fix"] = other;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path + ".fix"] == other && !g_disk.files.count(path),
              "quarantined trip name is not republished");
        for (int fault = 0; fault < 5; ++fault) {
            resetWorld();
            const std::string stale = partial.substr(0, 80);
            g_disk.files[path] = partial;
            g_disk.files[path + ".fix"] = stale;
            if (fault == 0) g_disk.failOpenPath = path;
            if (fault == 1) g_disk.failOpenPath = path + ".fix";
            if (fault == 2) g_disk.failReadPath = path;
            if (fault == 3) g_disk.failReadPath = path + ".fix";
            if (fault == 4) g_disk.failRemoves = 1;
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path] == partial && g_disk.files[path + ".fix"] == stale,
                  "open/read/cleanup failure leaves original and temporary unchanged");
            g_disk.failOpenPath.clear(); g_disk.failReadPath.clear();
            fsckAllTrips(LittleFS);
            CHECK(wellFormedShape(g_disk.files[path]) && !g_disk.files.count(path + ".fix"),
                  "next boot completes after IO failure clears");
        }
    }

    printf("T29 incomplete reads cannot authorize recovery or removal\n");
    {
        const std::string path = "/trips/t000029.gpx";
        const std::string first = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>";
        const std::string partial = first + std::string(600, ' ') +
            "<trkpt lat=\"3\" lon=\"4\"></trkpt>\n<trkpt lat=";
        const std::string shorter = first + "\n" + GPX_EPILOGUE;
        resetWorld();
        g_disk.files[path] = partial;
        g_disk.files[path + ".fix"] = shorter;
        g_disk.failReadPath = path;
        g_disk.failReadAfter = 512;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == partial && g_disk.files[path + ".fix"] == shorter,
              "read failure after first point cannot publish shorter repair");
        resetWorld();
        g_disk.files[path + ".fix"] = partial;
        g_disk.failReadPath = path + ".fix";
        g_disk.failReadAfter = 512;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path + ".fix"] == partial && !g_disk.files.count(path),
              "partially unreadable orphan stays intact and unpublished");
        resetWorld();
        g_disk.files[path] = partial;
        g_disk.failReadPath = path;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == partial && g_disk.removeCount == 0,
              "unreadable original is not classified as garbage");
    }

    // Issue #3. gNetBusy = true stands in for core 0 mid-upload; these
    // check the handshake, not real multicore timing.
    printf("T30 idle power-off lets a running upload finish (#3, #106)\n");
    {
        resetWorld();
        drive(15, 40); drive(0, 5);
        vbus(false); drive(0, 11);                   // car off: trip finalized
        CHECK(gVbusLost && gState == IDLE && hasPending(), "trip queued, on battery");
        gIdleSince = g_millis;                       // as loop() last saw the trip
        gNetBusy = true;                             // uploading it
        loopFor(IDLE_BATT_SLEEP_MS + 1000);
        CHECK(PMU.shutdownCalls == 0 && gNetHold, "10 min: no power-off yet, network task told to stop");
        CHECK(logHas("letting the upload finish"), "logged");
        loopFor(60000);
        CHECK(PMU.shutdownCalls == 0, "keeps waiting while the upload runs");
        gNetBusy = false;                            // its file is done
        loopFor(1000);
        CHECK(PMU.shutdownCalls == 1 && !gNetAbort, "powers off once it's idle, nothing cut off");
        CHECK(!g_disk.mounted && g_lockDepth == 1, "storage unmounted, lock kept through power-off");

        resetWorld();
        PMU.vbusIn = false;
        gVbusLost = true; gNetBusy = true;
        loopFor(IDLE_BATT_SLEEP_MS + 1000);
        CHECK(PMU.shutdownCalls == 0 && gNetHold, "waiting on the upload");
        vbus(true); loopFor(1000);
        CHECK(!gVbusLost && !gNetHold && PMU.shutdownCalls == 0, "car back on: wait cancelled, uploads resume");
    }

    printf("T31 an upload that won't finish forces power-off with storage still mounted (#3, #810)\n");
    {
        resetWorld();
        PMU.vbusIn = false;
        gVbusLost = true; gNetBusy = true;           // and it never finishes
        loopFor(IDLE_BATT_SLEEP_MS + NET_DRAIN_MS - 1000);
        CHECK(PMU.shutdownCalls == 0 && !gNetAbort, "waits out the drain limit");
        PMU.onShutdown = [] {
            CHECK(xPortGetCoreID() == 1 && g_lockDepth == 1 && g_disk.mounted,
                  "core 1 holds the filesystem lock at PMU shutdown with storage still mounted");
        };
        loopFor(2000 + NET_ABORT_MS);
        CHECK(PMU.shutdownCalls == 1 && gNetAbort, "then cuts the upload off and powers off");
        CHECK(logHas("forcing power-off without unmounting storage") && g_disk.mounted && g_lockDepth == 1,
              "forced power-off leaves storage mounted and locked");

        resetWorld();                                // critical battery / power key
        PMU.vbusIn = false;
        drive(15, 40); drive(0, 5);
        gNetBusy = true;
        uint32_t t0 = g_millis;
        try { powerOffForVbus(); } catch (const PoweredOff&) {} // as pollPmu() calls it
        CHECK(gNetAbort && g_millis - t0 <= NET_ABORT_MS + 100, "upload cut off without waiting for it");
        auto v = tripFiles();
        CHECK(v.size() == 1 && wellFormedShape(g_disk.files[v[0]]), "trip finalized first");
        CHECK(PMU.shutdownCalls == 1 && g_disk.mounted && g_lockDepth == 1,
              "forced power-off retains the filesystem lock");
    }

    printf("T32 network task: stops between files, ends a cut-off body, starts nothing when held (#3)\n");
    {
        resetWorld();
        drive(15, 40); drive(0, kCooldownSeconds + 20);
        drive(15, 40); drive(0, kCooldownSeconds + 20);
        CHECK(tripFiles().size() == 2, "two trips queued");
        g_httpHook = [] { gNetHold = true; };        // sleep asked for mid-upload
        uploadPending();
        CHECK(g_httpRequests == 1 && tripFiles().size() == 1, "current file finished, next not started");

        auto left = tripFiles();
        std::string content = left.empty() ? "" : g_disk.files[left[0]];
        gNetHold = false; g_httpRequests = 0;
        g_httpHook = [] { gNetHold = true; gNetAbort = true; };   // cut off at once
        uploadPending();
        CHECK(g_httpRequests == 1 && g_httpLastBody.empty(), "body stops at the abort");
        CHECK(!left.empty() && g_disk.files[left[0]] == content && logHas("will retry"),
              "trip kept for next time");

        g_httpHook = nullptr; gNetAbort = false;
        Serial.log.clear();
        gNetHold = true; netCycle();
        CHECK(!logHas("after network cycle") && !gNetBusy, "held: no cycle starts");
        gNetHold = false; netCycle();
        CHECK(logHas("after network cycle") && !gNetBusy, "released: cycle runs and clears busy");
    }

    printf("T33 storage that won't mount: the charge guard keeps running (#55)\n");
    {
        resetWorld();
        g_disk.files["/trips/t000033.gpx"] = "irreplaceable trip";
        g_disk.failMount = true;
        PMU.chargeEnabled = true;                    // left on by the last boot
        PMU.dieC = 60;                               // parked in the sun
        // Capture startup only; nonblocking first-read retries also move the
        // degraded recovery schedule, whose later mounts must not overwrite it.
        g_disk.onMount = [] { if (g_disk.mountAttempts == 1) g_chargeAtMount = PMU.chargeEnabled; };
        g_delayHook = [](uint32_t ms) { g_millis += ms; };
        setup();
        CHECK(gDegraded.mode() == startup::Mode::NoStorage, "storage failure enters degraded loop");
        loopFor(60000); g_chargeWhileHot = PMU.chargeEnabled;
        PMU.dieC = 35; loopFor(60000); g_chargeWhenCool = PMU.chargeEnabled;
        PMU.dieC = 60; loopFor(60000);
        g_delayHook = nullptr;
        CHECK(!g_chargeAtMount, "charging off before storage is touched");
        CHECK(!g_chargeWhileHot, "hot: charging stays off in degraded service");
        CHECK(g_chargeWhenCool, "cooled: the degraded guard turns charging back on");
        CHECK(!PMU.chargeEnabled && logCount("too hot") == 2, "hot again: paused again");
        CHECK(!g_disk.formatRequested && g_disk.files["/trips/t000033.gpx"] == "irreplaceable trip",
              "queued trip neither formatted nor erased");

        resetWorld();                                // normal boot, cool car
        PMU.chargeEnabled = true;
        PMU.dieC = 35;
        g_chargeAtMount = true;
        g_disk.onMount = [] { g_chargeAtMount = PMU.chargeEnabled; };
        setup();
        CHECK(!g_chargeAtMount, "normal boot: charging off while storage starts");
        CHECK(PMU.chargeEnabled && logHas("Setup complete"), "then the first check turns it on");
    }

    printf("T34 a trip closed before UTC is trusted gets no made-up times (#57)\n");
    {
        const uint64_t clock0 = g_epochBaseMs;
        // A fresh clock reads 1970. One carried over deep sleep reads a
        // plausible date, drifted. Neither was synchronized this boot.
        for (uint64_t base : {uint64_t(0), g_epochMs - g_millis - 90000}) {
            resetWorld();
            gClockSet = false;
            g_epochBaseMs = base;
            drive(15, 40);
            endTrip(false);                          // car off, still no UTC
            auto v = tripFiles();
            std::string d = v.size() == 1 ? g_disk.files[v[0]] : "";
            CHECK(v.size() == 1 && isComplete(LittleFS, v[0].c_str()), "trip kept, complete");
            CHECK(count(d, "<trkpt ") == 40, "every point kept");
            CHECK(times(d).empty(), base ? "carried-over date not written as UTC"
                                         : "1970 not written as UTC");
            dump("T34");
        }

        // Valid RMC epochs mid-trip cannot back-date earlier untimed points.
        resetWorld();
        gClockSet = false;
        g_epochBaseMs = 0;
        uint64_t first = g_epochMs + 1000;           // the trip's first fix
        drive(15, 20);
        g_epochBaseMs = g_epochMs - g_millis;        // GPS sets the clock...
        gClockSet = true;                            // ...and says so
        drive(15, 20);
        endTrip(false);
        auto v = tripFiles();
        auto t = v.size() == 1 ? times(g_disk.files[v[0]]) : std::vector<std::string>();
        bool exact = t.size() == 20;
        for (size_t i = 0; exact && i < t.size(); ++i) exact = t[i] == iso(first + (i + 20) * 1000);
        CHECK(exact, "RMC UTC mid-trip: only fixes carrying their own epoch get times");

        // NTP syncs the clock (core 0), and the trip ends before another fix.
        resetWorld();
        gClockSet = false;
        g_epochBaseMs = 0;
        first = g_epochMs + 1000;
        drive(15, 20);
        g_epochBaseMs = g_epochMs - g_millis;
        gClockSet = true;
        endTrip(false);
        v = tripFiles();
        t = v.size() == 1 ? times(g_disk.files[v[0]]) : std::vector<std::string>();
        CHECK(t.empty(), "NTP before the trip closes cannot invent epochs for buffered points");
        g_epochBaseMs = clock0;
    }

    printf("T35 the parked cooldown doesn't count toward the 30 s minimum (#58)\n");
    {
        resetWorld();
        drive(15, 20); drive(0, kCooldownSeconds + 1);                // 19 s moving, ~285 m
        CHECK(gState == IDLE && tripFiles().empty() && logHas("Discarding micro-trip"),
              "20 s drive, then the cooldown: discarded");

        resetWorld();
        drive(15, 31); drive(0, kCooldownSeconds + 1);                // 30 s, first to last moving fix
        CHECK(tripFiles().size() == 1, "30 s drive: kept");

        resetWorld();                                // 11 s, a 60 s stop, 12 s more
        drive(15, 12); drive(0, 60); drive(15, 12); drive(0, kCooldownSeconds + 1);
        CHECK(tripFiles().size() == 1, "a stop mid-trip still counts toward the 30 s");

        resetWorld();
        drive(15, 20); drive(0, 5);
        endTrip(false);                              // car off: a real short drive
        CHECK(tripFiles().size() == 1, "power-loss finalize keeps a short drive");

        resetWorld();                                // GPS lost right after a short drive
        drive(15, 20);
        loopFor(FIX_LOSS_END_MS + 1000);
        CHECK(logHas("No GPS fix for 5 min") && tripFiles().empty(),
              "nor does the wait before a fix-loss finalize");
    }

    printf("T36 WiFi scan results are freed on every exit (#16)\n");
    {
        resetWorld();
        for (int error : {0, -1, -2}) {
            WiFi.scanError = error;
            CHECK(!homeApInRange(), "empty or failed scan is a miss");
            CHECK(WiFi.scanDeletes == WiFi.scans && !WiFi.scanResultsAvailable,
                  "empty/failed results released");
        }
        WiFi.scanError = 0;
        WiFi.scanSsids = {"other-network"};
        CHECK(!homeApInRange(), "unrelated AP is a miss");
        CHECK(WiFi.scanDeletes == WiFi.scans, "unmatched results released");
        WiFi.scanSsids = {"other-network", WIFI_SSID};
        CHECK(homeApInRange(), "home AP found after an unrelated result");
        CHECK(WiFi.scanDeletes == WiFi.scans, "matched results released");
        WiFi.scanSsids = {WIFI_SSID, "other-network"};
        CHECK(homeApInRange() && !WiFi.scanResultsAvailable, "early match also releases results");
        CHECK(WiFi.readsAfterDelete == 0, "scan data read only before release");
    }

    printf("T37 failed network attempts back off, recover, and survive millis wrap (#16)\n");
    {
        resetWorld();
        drive(15, 40); endTrip(false);
        const std::string complete = g_disk.files.begin()->second;
        WiFi.scanDurationMs = 2000;
        // Debug queue counting yields 1 ms per pending file before the due check.
        for (uint32_t wait : {60000U, 120000U, 240000U, 300000U, 300000U}) {
            int before = WiFi.scans;
            netCycle();
            CHECK(WiFi.scans == before + 1 && gNetRetryMs == wait,
                  "AP miss doubles the wait up to five minutes");
            CHECK(gNetLastAttemptMs == g_millis && !gNetBusy &&
                  WiFi.currentMode == WIFI_OFF && WiFi.scanDeletes == WiFi.scans,
                  "wait begins after the attempt; radio and busy flag cleared");
            g_millis = gNetLastAttemptMs + wait - 1 - (debugMode() ? 1 : 0);
            netCycle();
            CHECK(WiFi.scans == before + 1, "no scan before retry is due");
            ++g_millis;
        }
        CHECK(logHas("Network: home WiFi not found \"" WIFI_SSID "\" -- next try in 60 s.") &&
              logHas("Network: home WiFi not found \"" WIFI_SSID "\" -- next try in 300 s."),
              "each miss logs why and when the next try is");
        int scans = WiFi.scans;
        gNetHold = true; netCycle();
        CHECK(WiFi.scans == scans && !gNetBusy, "sleep hold suppresses even an overdue retry");
        gNetHold = false;
        WiFi.scanSsids = {WIFI_SSID};
        uint32_t joinStart = g_millis;
        netCycle();
        CHECK(WiFi.joins == 1 && g_millis - joinStart == 17000 + (debugMode() ? 1 : 0) && gNetRetryMs == NET_RETRY_MAX_MS,
              "seeing the AP but failing to join keeps the backoff");
        CHECK(gNetLastAttemptMs == g_millis, "join timeout does not consume the next retry wait");
        CHECK(logHas("Network: couldn't join home WiFi \"" WIFI_SSID "\" (status 0) -- next try in 300 s."),
              "join failure logged with SSID and status");

        WiFi.connectionStatus = WL_CONNECTED;
        g_httpCode = 503;
        g_millis = gNetLastAttemptMs + gNetRetryMs;
        netCycle();
        CHECK(g_httpRequests == 1 && gNetRetryMs == NET_RETRY_MAX_MS && hasPending(),
              "server failure stays queued and keeps the backoff");
        CHECK(logHas("Network: no trip uploaded -- next try in 300 s."), "server failure logged");
        g_disk.files["/trips/t999999.gpx"] = complete;
        g_httpHook = [] { g_httpCode = g_httpRequests == 2 ? 200 : 503; };
        g_millis = gNetLastAttemptMs + gNetRetryMs;
        int misses = logCount("Network: ");
        netCycle();
        CHECK(g_httpRequests == 3 && tripFiles().size() == 1 && gNetRetryMs == NET_TICK_MS,
              "one successful upload resets the wait even if a later file fails");
        CHECK(logCount("Network: ") == misses, "a cycle that uploaded anything logs no miss");
        g_httpHook = nullptr;
        scans = WiFi.scans;
        g_millis = gNetLastAttemptMs + NET_TICK_MS - 1 - (debugMode() ? 1 : 0); netCycle();
        CHECK(WiFi.scans == scans, "success still waits the normal 30 s before another attempt");
        ++g_millis; netCycle();
        CHECK(g_httpRequests == 4 && gNetRetryMs == 60000, "a new failure grows from the reset wait");

        g_disk.files.clear();
        scans = WiFi.scans;
        netCycle();
        CHECK(gNetRetryMs == 0 && WiFi.scans == scans, "empty queue clears backoff without a scan");
        g_disk.files["/trips/t999999.gpx"] = complete;
        g_httpCode = 200;
        netCycle();
        CHECK(g_httpRequests == 5 && !hasPending(), "new queued trip can upload immediately");

        resetWorld();
        g_disk.files["/trips/t999999.gpx"] = complete;
        g_millis = UINT32_MAX - 1000;
        netCycle();
        g_millis = gNetLastAttemptMs + gNetRetryMs - 1 - (debugMode() ? 1 : 0); netCycle();
        CHECK(WiFi.scans == 1, "wrapped clock: no early retry");
        ++g_millis; netCycle();
        CHECK(WiFi.scans == 2 && gNetRetryMs == 120000, "wrapped clock: retry when due");
    }

    printf("T38 every trip walk accepts basenames and full paths (#17)\n");
    {
        for (bool fullPaths : {false, true}) {
            resetWorld();
            g_disk.fullPathNames = fullPaths;
            drive(15, 40); endTrip(false);
            const std::string complete = g_disk.files.begin()->second;
            g_disk.files.clear();
            g_disk.files["/trips/t000038.gpx.fix"] = complete;  // orphan boot repair
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files.count("/trips/t000038.gpx") == 1 &&
                  !g_disk.files.count("/trips/t000038.gpx.fix"), "fsck resolves the actual trip path");
            strcpy(gTripPath, "/trips/t000038.gpx");
            CHECK(!hasPending(), "active trip excluded from pending lookup");
            CHECK(!uploadPending() && g_httpRequests == 0, "active trip excluded from uploads");
            gTripPath[0] = 0;
            CHECK(hasPending(), "finished trip found by pending lookup");
            CHECK(uploadPending() && g_httpRequests == 1 && g_httpLastBody == complete,
                  "upload reads the actual path and exact trip bytes");
            CHECK(tripFiles().empty() && !hasPending(), "accepted trip deleted from the actual path");
        }
    }

    printf("T39 failed mutex allocation restarts before storage or task startup (#18)\n");
    {
        resetWorld();
        g_disk.files["/trips/t000039.gpx"] = "irreplaceable trip";
        g_failMutexCreate = true;
        try { setup(); } catch (const Restarted&) {}
        CHECK(g_restarts == 1 && !gFsMutex && logHas("LittleFS mutex allocation failed"),
              "specific boot error and restart on allocation failure");
        CHECK(g_disk.mountAttempts == 0 && g_lockDepth == 0 && g_taskCreates == 0 && prefs.kv.empty(),
              "no storage access, lock acquisition, or worker startup");
        CHECK(g_disk.files["/trips/t000039.gpx"] == "irreplaceable trip" && !logHas("Setup complete"),
              "queued trip preserved and setup does not continue");
        resetWorld();
        setup();
        CHECK(gFsMutex && g_restarts == 0 && g_disk.mountAttempts == 1 && g_taskCreates == 1,
              "successful allocation still mounts storage and starts the network task");
    }

    printf("T40 a trip ending clears the backoff, so arriving home retries at once (#16)\n");
    {
        for (bool atHome : {true, false}) {
            // The drive to work stays queued all day, and by the drive home
            // every miss has pushed the wait to the cap.
            resetWorld();
            drive(15, 40); endTrip(false);
            WiFi.scanDurationMs = 2000;
            netCycle();
            for (int i = 0; i < 4; ++i) { g_millis = gNetLastAttemptMs + gNetRetryMs; netCycle(); }
            CHECK(WiFi.scans == 5 && gNetRetryMs == NET_RETRY_MAX_MS, "away from home the wait reaches the cap");
            drive(15, 40);
            netCycle();
            CHECK(gTripPath[0] && WiFi.scans == 5, "starting the next trip doesn't cut the wait short");

            if (atHome) { WiFi.scanSsids = {WIFI_SSID}; WiFi.connectionStatus = WL_CONNECTED; }
            vbus(false);
            drive(0, 12);   // parked; USB off confirmed after 10 s
            CHECK(!gTripPath[0] && tripFiles().size() == 2, "car off finalizes the trip; both trips queued");

            if (atHome) {
                netCycle();
                CHECK(WiFi.scans == 6 && g_httpRequests == 2 && tripFiles().empty(),
                      "first tick after parking uploads both trips despite the 5 min wait");
            } else {
                // Tick as the network task does until the idle sleep is due.
                uint32_t parked = g_millis;
                while (g_millis - parked < IDLE_BATT_SLEEP_MS) { netCycle(); g_millis += NET_TICK_MS; }
                CHECK(WiFi.scans == 5 + 4, "four tries (~0, 1, 3, 7 min) before the 10 min idle sleep");
                CHECK(gNetRetryMs == NET_RETRY_MAX_MS, "misses after parking back off again");
            }
        }
    }

    printf("T41 incomplete files cannot fill the upload batch (#56)\n");
    {
        for (bool fullPaths : {false, true}) {
            resetWorld();
            g_disk.fullPathNames = fullPaths;
            drive(15, 40); endTrip(false);
            const std::string complete = g_disk.files.begin()->second;
            const std::string incomplete = complete.substr(0, complete.find(GPX_EPILOGUE));
            g_disk.files.clear();
            for (int i = 0; i < 36; ++i) {
                char path[40]; snprintf(path, sizeof(path), "/trips/t%06d.gpx", i);
                g_disk.files[path] = i < 16 ? incomplete : complete;
            }
            g_disk.capacity = g_disk.used();
            fsckAllTrips(LittleFS);
            CHECK(tripFiles().size() == 36 && g_disk.used() == g_disk.capacity,
                  "full flash cannot repair the 16 incomplete originals");
            CHECK(uploadPending() && g_httpRequests == 16,
                  "first batch reaches and uploads 16 complete files after the incomplete prefix");
            CHECK(g_disk.used() < g_disk.capacity && tripFiles().size() == 20,
                  "successful uploads free flash for later recovery");
            CHECK(uploadPending() && g_httpRequests == 20 && tripFiles().size() == 16,
                  "second batch uploads the remaining complete trips");
            CHECK(!uploadPending() && g_httpRequests == 20, "incomplete files are never sent");
            bool preserved = tripFiles().size() == 16;
            for (auto& kv : g_disk.files) preserved &= kv.second == incomplete;
            CHECK(preserved, "all incomplete originals kept byte for byte across repeated cycles");
            CHECK(g_lockDepth == 0, "filesystem lock released after queue walks and uploads");
            CHECK(g_disk.mutationsWithDirectoryOpen == 0, "uploads mutate only after directory handles close");
        }
    }

    printf("T42 long trips keep every fix without trusted UTC (#60)\n");
    {
        for (int seconds : {90, 91, 300, 1200}) {
            resetWorld();
            gClockSet = false;
            const double startLat = gLat;
            drive(15, seconds);
            CHECK(gPendCount == 90 && count(g_disk.files[gTripPath], "<trkpt ") == seconds - 90,
                  "only the latest 90 fixes stay buffered; older fixes reach flash");
            endTrip(false);
            const std::string& d = g_disk.files.begin()->second;
            CHECK(wellFormedShape(d) && count(d, "<trkpt ") == seconds && times(d).empty(),
                  "every point retained with no invented timestamps");
            double lat = startLat;
            size_t pos = 0;
            bool ordered = true;
            for (int i = 0; i < seconds; ++i) {
                lat += 15.0 / 111320.0;
                char point[80]; snprintf(point, sizeof(point), "<trkpt lat=\"%.6f\"", lat);
                size_t next = d.find(point, pos);
                if (next == std::string::npos) { ordered = false; break; }
                pos = next + strlen(point);
            }
            CHECK(ordered, "fixes remain in order across repeated ring wrap");
            dump(("T42_" + std::to_string(seconds)).c_str());
        }

        resetWorld();
        gClockSet = false;
        drive(15, 300);
        const uint64_t firstTimed = g_epochMs + 1000;
        g_epochBaseMs = g_epochMs - g_millis;
        gClockSet = true;
        drive(15, 30); endTrip(false);
        const std::string& d = g_disk.files.begin()->second;
        const auto ts = times(d);
        bool exact = ts.size() == 30;
        for (size_t i = 0; exact && i < ts.size(); ++i) exact = ts[i] == iso(firstTimed + i * 1000);
        CHECK(wellFormedShape(d) && count(d, "<trkpt ") == 330 && exact,
              "late RMC UTC times only new fixes, preserving every earlier untimed point");
        CHECK(count(d.substr(0, d.find("<time>")), "<trkpt ") == 301,
              "the first 300 points stay untimed and precede the timed tail");
        dump("T42_late_utc");

        resetWorld();
        gClockSet = false;
        drive(15, 100); drive(0, kCooldownSeconds + 20);
        CHECK(gState == IDLE && tripFiles().size() == 1 &&
              count(g_disk.files.begin()->second, "<trkpt ") == 100 + kCooldownSeconds + 1,
              "untimed spills also preserve cooldown fixes until normal finalize");

        for (bool failOpen : {false, true}) {
            resetWorld();
            gClockSet = false;
            drive(15, 100);
            const std::string prefix = g_disk.files.at(gTripPath);
            if (failOpen) g_disk.failNextOpens = 1;
            else g_disk.tripFailOperation = "sync";
            drive(15, 1);
            CHECK(gState == IDLE && !gTripPath[0] && logHas("write to /trips/t000001.gpx failed"),
                  "an untimed spill reports storage failure and ends the trip");
            CHECK(tripFiles().size() == 1 && wellFormedShape(g_disk.files.begin()->second) &&
                  g_disk.files.begin()->second.starts_with(prefix) &&
                  count(g_disk.files.begin()->second, "<trkpt ") == (failOpen ? 10 : 11),
                  "repair preserves the prefix and any complete spill visible after failed sync");
        }
    }

    printf("T43 WiFi failures identify the SSID and pre-disconnect status (#77)\n");
    {
        resetWorld();
        netCycle();
        CHECK(logCount("Network: ") == 0 && WiFi.scans == 0, "empty queue is quiet");
        drive(15, 40); endTrip(false);
        netCycle();
        CHECK(logCount("Network: ") == 1 &&
              logHas("home WiFi not found \"" WIFI_SSID "\" -- next try in 60 s."),
              "AP miss identifies the configured SSID and next retry in one line");
        netCycle();
        CHECK(logCount("Network: ") == 1, "backoff does not repeat the diagnostic");
        WiFi.scanSsids = {WIFI_SSID};
        for (int status : {1, 4, 6}) {  // NO_SSID_AVAIL, CONNECT_FAILED, DISCONNECTED
            WiFi.disconnectStatus = 6;
            WiFi.connectionStatus = status;
            g_millis = gNetLastAttemptMs + gNetRetryMs;
            int before = logCount("Network: ");
            netCycle();
            const std::string expected = "couldn't join home WiFi \"" WIFI_SSID "\" (status " +
                                         std::to_string(status) + ")";
            CHECK(logCount("Network: ") == before + 1 && logHas(expected.c_str()),
                  "one join failure line includes the status captured before disconnect");
        }
        CHECK(!logHas(WIFI_PASSWORD) && !logHas(AUTH_TOKEN), "diagnostics never print credentials");
    }

    printf("T44 segment boundaries stay with buffered fixes (#99)\n");
    {
        for (int prefix : {20, 100}) for (bool lateUtc : {false, true}) {
            resetWorld();
            gClockSet = false;
            drive(15, prefix);
            auto gapFix = [] {
                g_millis += SEG_GAP_MS + 1000;
                g_epochMs += SEG_GAP_MS + 1000;
                gLat += 15.0 / 111320.0;
                Fix fx{};
                fx.lat = gLat; fx.lon = gLon; fx.speedMps = 15; fx.hdop = .9f;
                fx.monoMs = g_millis; fx.newSegment = true;
                tripFsmOnFix(fx);
            };
            gapFix(); drive(15, 30); gapFix(); drive(15, 120);
            if (lateUtc) {
                g_epochBaseMs = g_epochMs - g_millis;
                gClockSet = true;
                drive(15, 10);
            }
            endTrip(false);
            const std::string& d = g_disk.files.begin()->second;
            size_t first = d.find("</trkseg><trkseg>");
            size_t second = first == std::string::npos ? first : d.find("</trkseg><trkseg>", first + 1);
            CHECK(wellFormedShape(d) && count(d, "<trkpt ") == prefix + 152 + (lateUtc ? 10 : 0),
                  "multiple gaps preserve every pre-UTC and later fix");
            CHECK(count(d, "</trkseg><trkseg>") == 2 &&
                  count(d.substr(0, first), "<trkpt ") == prefix &&
                  count(d.substr(0, second), "<trkpt ") == prefix + 31,
                  "segment starts appear at the first post-gap fixes after ring wrap");
            CHECK(lateUtc ? times(d).size() == 10 : times(d).empty(),
                  "late RMC UTC times only new fixes without moving segment boundaries");
        }
        // UTC arriving while the marked fix is still buffered uses flushPending,
        // rather than the spill path exercised above.
        resetWorld(); gClockSet = false;
        drive(15, 20);
        Fix fx = gLastFix; fx.monoMs = ++g_millis; fx.newSegment = true;
        tripFsmOnFix(fx);
        g_epochBaseMs = g_epochMs - g_millis; gClockSet = true;
        drive(15, 10); endTrip(false);
        const std::string& d = g_disk.files.begin()->second;
        CHECK(count(d, "<trkpt ") == 31 && times(d).size() == 10 &&
              count(d.substr(0, d.find("</trkseg><trkseg>")), "<trkpt ") == 20,
              "late-UTC flush places a still-buffered segment marker on its own fix");
    }

    printf("T45 incomplete-only queues leave the radio off (#101)\n");
    {
        for (bool fullPaths : {false, true}) {
            resetWorld(); g_disk.fullPathNames = fullPaths;
            drive(15, 40); endTrip(false);
            const std::string complete = g_disk.files.begin()->second;
            const std::string incomplete = complete.substr(0, complete.find(GPX_EPILOGUE));
            g_disk.files.clear();
            for (int i = 0; i < 16; ++i) {
                char path[40]; snprintf(path, sizeof(path), "/trips/t%06d.gpx", i);
                g_disk.files[path] = incomplete;
            }
            g_disk.capacity = g_disk.used(); fsckAllTrips(LittleFS);
            auto originals = g_disk.files;
            WiFi.scanSsids = {WIFI_SSID}; WiFi.connectionStatus = WL_CONNECTED;
            for (int i = 0; i < 3; ++i) { netCycle(); g_millis += NET_RETRY_MAX_MS; }
            CHECK(!hasPending() && WiFi.scans == 0 && WiFi.joins == 0 && g_httpRequests == 0 &&
                  logCount("Network: ") == 0 && gNetRetryMs == 0,
                  "incomplete-only queue causes no radio work or repeated failure logs");
            CHECK(g_disk.files == originals && g_lockDepth == 0 && g_disk.openDirectories == 0,
                  "preserved originals and lookup handles remain intact");
            g_disk.files["/trips/t999999.gpx"] = complete;
            g_disk.capacity += complete.size();
            gNetHold = true; netCycle();
            CHECK(WiFi.scans == 0 && g_httpRequests == 0, "sleep hold suppresses uploadable work");
            gNetHold = false; gNetAbort = true; netCycle();
            CHECK(WiFi.scans == 0 && g_httpRequests == 0, "abort suppresses uploadable work");
            gNetAbort = false;
            netCycle();
            CHECK(WiFi.scans == 1 && WiFi.joins == 1 && g_httpRequests == 1 &&
                  g_httpLastBody == complete && g_disk.files == originals,
                  "a complete trip beyond 16 incomplete files still uploads immediately");
            CHECK(g_disk.mutationsWithDirectoryOpen == 0, "all lookup and upload directory handles close before mutation");
        }
    }

    printf("T46 interruption during queue lookup preserves retry backoff\n");
    {
        for (bool abort : {false, true}) {
            resetWorld(); drive(15, 40); endTrip(false);
            const std::string complete = g_disk.files.begin()->second;
            g_disk.files.clear();
            g_disk.files["/trips/t000000.gpx"] = complete.substr(0, complete.find(GPX_EPILOGUE));
            g_disk.files["/trips/t999999.gpx"] = complete;
            const auto originals = g_disk.files;
            gNetRetryNow = false;
            gNetRetryMs = NET_RETRY_MAX_MS; gNetLastAttemptMs = g_millis;
            if (abort) g_disk.onRead = [] { g_disk.onRead = nullptr; gNetAbort = true; };
            else g_disk.onRead = [] { g_disk.onRead = nullptr; gNetHold = true; };
            netCycle();
            CHECK(gNetRetryMs == NET_RETRY_MAX_MS && !gNetBusy &&
                  WiFi.scans == 0 && g_httpRequests == 0,
                  "hold/abort arriving inside the filesystem read leaves the retry delay intact");
            CHECK(g_disk.files == originals && g_lockDepth == 0 && g_disk.openDirectories == 0,
                  "interrupted lookup preserves all files and releases every handle and lock");
            gNetHold = false; gNetAbort = false;
            netCycle();
            CHECK(WiFi.scans == 0, "releasing the interruption does not start an early retry");
            WiFi.scanSsids = {WIFI_SSID}; WiFi.connectionStatus = WL_CONNECTED;
            g_millis = gNetLastAttemptMs + gNetRetryMs;
            netCycle();
            CHECK(g_httpRequests == 1 && !g_disk.files.count("/trips/t999999.gpx") &&
                  g_disk.files.count("/trips/t000000.gpx"),
                  "the due retry still uploads complete work and preserves the incomplete original");
        }
    }

    printf("T47 Supreme boot disables LoRa after bounded PMU startup, before other setup (#107)\n");
    {
        for (bool failMutex : {false, true}) {
            resetWorld();
            g_failMutexCreate = failMutex;
            g_delayHook = [](uint32_t ms) {
                if (ms == 10) {
                    CHECK(!PMU.aldo3 && !PMU.chargeEnabled && PMU.aldo1 && PMU.aldo1Mv == 3300 &&
                          Serial.log.empty() && Wire.begins == 0,
                          "ALDO1 settles with LoRa and charging off, before display and Serial");
                    return;
                }
                CHECK(!PMU.aldo3 && !PMU.bldo1 && !PMU.vbackup,
                      "radio, SD and VBACKUP are off before a startup delay");
                g_delayHook = nullptr;
            };
            try { setup(); } catch (const Restarted&) {}
            CHECK(PMU.bus == &Wire1 && Wire1.sda == 42 && Wire1.scl == 41 &&
                  Wire.begins == 1,
                  "PMU uses only Wire1 on SDA 42 / SCL 41");
            const std::vector<std::string> expected = {
                "begin", "readRegister", "writeRegister", "readRegister", "writeRegister",
                "disableALDO3", "readRegister",
            };
            CHECK(PMU.operations.size() >= expected.size() &&
                  std::equal(expected.begin(), expected.end(), PMU.operations.begin()),
                  "radio disable and read-back follow the library TS setup in PMU.begin");
            CHECK(logHas("power-on source 0x04, power-off source 0x02"), "boot logs PMU power sources");
            if (!failMutex) {
                CHECK(PMU.aldo4 && PMU.aldo4Mv == 3300 &&
                      g_pinModes[7] == OUTPUT && g_pinLevels[7] == HIGH,
                      "GPS is on ALDO4 at 3.3 V with GPS_EN HIGH");
                CHECK(GPSSerial.baud == 9600 && GPSSerial.rxPin == 9 && GPSSerial.txPin == 8,
                      "MAX-M10S UART uses RX 9 / TX 8 at 9600 baud");
            }
        }
        for (bool writeFailed : {false, true}) {
            resetWorld();
            PMU.failRadioDisable = writeFailed;
            PMU.radioStuckOn = !writeFailed;
            setup();
            CHECK(logHas("ALDO3) could not be verified off") &&
                  gDegraded.mode() == startup::Mode::PmuUntrusted &&
                  g_disk.mountAttempts == 1 && g_taskCreates == 0 && !PMU.aldo4 && !PMU.chargeEnabled,
                  "failed radio write or readback enters journal-only degraded mode with charging disabled");
        }
        resetWorld();
        PMU.failBegins = 2;
        g_delayHook = [](uint32_t ms) {
            if (ms == 10) {
                CHECK(Serial.log.empty() && !PMU.aldo4 && g_disk.mountAttempts == 0 && g_taskCreates == 0,
                      "PMU retry and ALDO1 settle waits precede Serial, GPS, storage and worker startup");
            } else {
                CHECK(!PMU.aldo3, "successful PMU retry disables LoRa before later setup delays");
            }
        };
        setup(); g_delayHook = nullptr;
        CHECK(PMU.beginCalls == 3 && Wire1.ends == 2 && !PMU.aldo3 && logHas("retry 3/3"),
              "Stage 4 uses bounded retries and prints the saved startup report");

        resetWorld();
        PMU.failBegins = 3;
        setup();
        CHECK(PMU.beginCalls == 3 && Wire1.ends == 2 && logHas("attempt 3/3 failed") &&
              logHas("power chip not responding") && !PMU.aldo4 &&
              gDegraded.mode() == startup::Mode::PmuMissing &&
              g_disk.mountAttempts == 1 && g_taskCreates == 0,
              "exhausted PMU retries enter flash-journal-only degraded mode");
    }

    printf("T48 power-off is cancelled on USB, including a late return without an IRQ (#106)\n");
    {
        for (bool critical : {false, true}) {
            resetWorld(); drive(15, 40);
            const std::string path = gTripPath;
            PMU.criticalIrq = critical; PMU.longPressIrq = !critical; gPmuIrqFlag = true;
            pollPmu();
            CHECK(PMU.shutdownCalls == 0 && g_disk.mounted && g_lockDepth == 0 &&
                  gState == ACTIVE && path == gTripPath,
                  "power-key and critical-battery IRQs on USB keep the current trip running");
        }
        resetWorld(); drive(15, 40);
        PMU.vbusIn = false; gVbusLost = true; PMU.aldo4 = true;
        g_disk.onUnmount = [] { PMU.vbusIn = true; };  // no INSERT flag delivered
        powerOffForVbus();
        CHECK(PMU.shutdownCalls == 0 && logHas("power-off cancelled"),
              "final level read catches USB returning after storage closes");
        CHECK(!gVbusLost && !gVbusOffPending && !gNetHold && !gNetAbort &&
              g_disk.mounted && g_lockDepth == 0 && PMU.aldo4,
              "late return restores storage and network flags, leaving GPS powered");
        CHECK(tripFiles().size() == 1 && wellFormedShape(g_disk.files.begin()->second),
              "the finalized trip remains queued through cancellation");
        drive(15, 40); endTrip(false);
        CHECK(tripFiles().size() == 2, "logging resumes in a distinct trip file");
        WiFi.scanSsids = {WIFI_SSID}; WiFi.connectionStatus = WL_CONNECTED; netCycle();
        CHECK(g_httpRequests == 2 && tripFiles().empty(), "queued trips can upload after cancellation");

        resetWorld(); PMU.vbusIn = false; gVbusLost = true; gNetBusy = true;
        g_taskDelayHook = [](uint32_t) { PMU.vbusIn = true; gNetBusy = false; };
        powerOffForVbus(); g_taskDelayHook = nullptr;
        CHECK(PMU.shutdownCalls == 0 && !gNetHold && !gNetAbort && !gVbusLost && g_lockDepth == 0,
              "USB returning during upload abort cancels power-off and resumes networking");
    }

    printf("T49 failed PMU power-off restores logging and handles recovery failures (#106)\n");
    {
        resetWorld(); drive(15, 40);
        PMU.vbusIn = false; PMU.failShutdown = true;
        PMU.onShutdown = [] {
            CHECK(!PMU.vbusIn && !g_disk.mounted && g_lockDepth == 1 && gNetHold,
                  "shutdown is requested only on battery with storage closed and locked");
            CHECK(gState == IDLE && wellFormedShape(g_disk.files.begin()->second),
                  "trip is complete before the PMU shutdown request");
        };
        uint32_t t0 = g_millis;
        powerOffForVbus();
        CHECK(PMU.shutdownCalls == 1 && g_millis - t0 >= 1000 && logHas("did not power off"),
              "a returning shutdown gets time for rail collapse, then reports failure");
        CHECK(gVbusLost && g_disk.mounted && !gNetHold && !gNetAbort && g_lockDepth == 0,
              "failed shutdown stays up with storage and logging usable");
        loopFor(1000);
        CHECK(PMU.shutdownCalls == 1, "failed shutdown does not create a tight retry loop");
        drive(15, 40); endTrip(false);
        CHECK(tripFiles().size() == 2, "a new trip can record after failed power-off");

        for (bool failedShutdown : {false, true}) {
            resetWorld(); PMU.vbusIn = false; gNetBusy = true;
            PMU.failShutdown = failedShutdown;
            if (!failedShutdown) g_taskDelayHook = [](uint32_t) { PMU.vbusIn = true; };
            try { powerOffForVbus(); } catch (const Restarted&) {}
            CHECK(g_restarts == 1 && gNetHold && gNetAbort && logHas("forced power-off returned or was cancelled") &&
                  g_disk.mounted && g_lockDepth == 1 && g_disk.mountAttempts == 0 &&
                  PMU.shutdownCalls == (failedShutdown ? 1 : 0),
                  "forced shutdown restarts with storage mounted and the lock held");
        }

        resetWorld(); drive(15, 40); PMU.vbusIn = false;
        g_disk.onUnmount = [] { PMU.vbusIn = true; g_disk.failMount = true; };
        try { powerOffForVbus(); } catch (const Restarted&) {}
        CHECK(g_restarts == 1 && gNetHold && g_lockDepth == 1 &&
              !g_disk.formatRequested && g_disk.formatAttempts == 0 &&
              wellFormedShape(g_disk.files.begin()->second),
              "failed recovery remount preserves the trip and restarts without formatting or releasing storage");
    }

    printf("T50 PMU power-off uses a full boot with filesystem/NVS persistence (#106)\n");
    {
        resetWorld(); drive(15, 40); PMU.vbusIn = false;
        try { powerOffForVbus(); } catch (const PoweredOff&) {}
        CHECK(PMU.shutdownCalls == 1 && !g_disk.mounted && g_lockDepth == 1,
              "successful power-off ends this boot with storage locked");
        const auto savedFiles = g_disk.files;
        const auto savedPrefs = prefs.kv;
        resetWorld();
        g_disk.files = savedFiles; prefs.kv = savedPrefs;
        gClockSet = false; gGpsClockSet = false; g_epochBaseMs = 0;
        setup();
        CHECK(g_disk.files == savedFiles && hasPending() && !gClockSet &&
              gState == IDLE && logHas("Setup complete"),
              "ordinary boot finds the queued trip without any retained RTC clock or trip state");
        char nextPath[48]; makeTripPath(nextPath, sizeof(nextPath));
        CHECK(!g_disk.files.count(nextPath) && prefs.kv["tripno"] == savedPrefs.at("tripno") + 1,
              "Preferences retains the counter and the next trip cannot overwrite the previous one");
    }

    printf("T51 SD boot selects the card, with a separate flash backlog (#109)\n");
    {
        resetWorld(); SD.cardPresent = true;
        g_sdDisk.capacity = 32ULL * 1024 * 1024 * 1024;
        g_sdDisk.onMount = [] {
            CHECK(PMU.bldo1 && PMU.bldo1Mv == 3300 && g_pinLevels[34] == HIGH,
                  "SD mount sees BLDO1 enabled at 3.3 V and the IMU deselected");
        };
        g_delayHook = [](uint32_t ms) {
            if (ms == SD_SETTLE_MS)
                CHECK(PMU.bldo1 && PMU.bldo1Mv == 3300 && SD.begins == 0,
                      "card supply settles before the first mount");
        };
        setup(); g_delayHook = nullptr; g_sdDisk.onMount = nullptr;
        CHECK(gTripFS == &SD && gSdMounted && gFlashMounted && PMU.bldo1 && !PMU.aldo3,
              "SD is selected for recording and flash remains mounted for draining");
        CHECK(SD.spi == &gSdSpi && gSdSpi.host == HSPI && gSdSpi.sck == 36 &&
              gSdSpi.mosi == 35 && gSdSpi.miso == 37 && SD.cs == 47 && SD.hz == 4000000,
              "dedicated HSPI uses LilyGO pins at 4 MHz");
        auto voltage = std::find(g_powerEvents.begin(), g_powerEvents.end(), "BLDO1.voltage");
        auto enabled = std::find(g_powerEvents.begin(), g_powerEvents.end(), "BLDO1.on");
        auto mounted = std::find(g_powerEvents.begin(), g_powerEvents.end(), "SD.begin");
        CHECK(voltage < enabled && enabled < mounted && g_powerEvents.front() == "BLDO1.off",
              "early rail off precedes voltage programming, enabling and mounting");
        CHECK(!g_sdDisk.formatRequested && !g_sdDisk.formatAttempts && logHas("Trip storage: microSD"),
              "boot identifies SD and never asks to format it");
        CHECK(fsFreeBytes() == 32ULL * 1024 * 1024 * 1024,
              "SD free space remains 64 bit above 4 GiB");
        drive(15, 40); endTrip(false);
        CHECK(g_disk.files.empty() && g_sdDisk.files.size() == 1 &&
              wellFormedShape(g_sdDisk.files.begin()->second) && g_sdDisk.openHandles == 0,
              "a complete trip is written only to SD and every batch handle closes");
        g_disk.capacity = 0;
        CHECK(roomForNewTrip(g_millis), "full flash cannot stop recording to an SD card with space");
        g_sdDisk.capacity = g_sdDisk.used() + FS_START_FREE - 1;
        CHECK(!roomForNewTrip(g_millis), "SD free-space guard uses the card, not flash");
    }

    printf("T52 missing, unmountable or unpowered SD falls back without erasing (#109)\n");
    {
        for (int fault = 0; fault < 4; ++fault) {
            resetWorld(); SD.cardPresent = fault != 0;
            g_sdDisk.failMount = fault == 1;
            PMU.failSdVoltage = fault == 2; PMU.failSdEnable = fault == 3;
            g_sdDisk.files["/keep.txt"] = "card evidence";
            setup();
            CHECK(gTripFS == &LittleFS && !gSdMounted && gFlashMounted &&
                  logHas("microSD unavailable -- using internal flash"),
                  "missing/mount/power failure logs the internal-flash fallback");
            CHECK(!g_sdDisk.mounted && !g_sdDisk.formatRequested && !g_sdDisk.formatAttempts &&
                  g_sdDisk.files.at("/keep.txt") == "card evidence",
                  "fallback preserves the card and never formats it");
            CHECK(!PMU.bldo1, "unused card supply is off after fallback");
            if (fault >= 2) CHECK(SD.begins == 0, "power setup failure prevents any mount attempt");
            drive(15, 40); endTrip(false);
            CHECK(g_disk.files.size() == 1 && wellFormedShape(g_disk.files.begin()->second),
                  "fallback still records a complete trip to flash");
        }
        resetWorld(); SD.cardPresent = true; g_disk.failMount = true;
        g_disk.files["/trips/keep.gpx"] = "flash evidence";
        setup();
        CHECK(gTripFS == &SD && gSdMounted && !gFlashMounted && logHas("Setup complete") &&
              logHas("unavailable -- preserved for recovery") && g_disk.formatAttempts == 0,
              "damaged optional flash is preserved while usable SD keeps recording");
    }

    printf("T53 both queues drain with filesystem identity, even for matching names (#109)\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        drive(15, 40);
        std::string active = gTripPath;
        const std::string flashTrip = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>\n" + GPX_EPILOGUE;
        g_disk.files[active] = flashTrip;
        CHECK(hasPending(), "flash backlog is pending even when its name matches the active SD trip");
        CHECK(uploadPending() && g_httpRequests == 1 && g_disk.files.empty() &&
              g_sdDisk.files.count(active) && gState == ACTIVE,
              "drains matching flash name while preserving the active SD trip");
        endTrip(false);
        g_disk.files[active] = flashTrip;
        const std::string sdTrip = g_sdDisk.files.at(active);
        int before = g_httpRequests;
        CHECK(uploadPending() && g_httpRequests == before + 2 &&
              g_disk.files.empty() && g_sdDisk.files.empty() && !hasPending(),
              "both finalized queues drain and delete from their own medium");
        CHECK(g_httpBodies.size() == 3 && g_httpBodies[1] == sdTrip && g_httpBodies[2] == flashTrip,
              "SD uploads first, flash second, each from the correct medium");
        // A per-store batch prevents a large SD queue starving flash.
        for (int i = 0; i < 20; ++i)
            g_sdDisk.files["/trips/queued" + std::to_string(i) + ".gpx"] = flashTrip;
        g_disk.files["/trips/old.gpx"] = flashTrip;
        before = g_httpRequests;
        CHECK(uploadPending() && g_httpRequests == before + 17 &&
              g_sdDisk.files.size() == 4 && g_disk.files.empty(),
              "one cycle sends 16 SD trips and still drains the old flash backlog");
        CHECK(g_sdDisk.openHandles == 0 && g_disk.openHandles == 0,
              "queue scans and uploads close all file and directory handles");
    }

    printf("T54 SD is closed and settled before PMU shutdown (#109)\n");
    for (const char* reason : {"idle_battery", "battery_critical", "user_long_press"}) {
        resetWorld(); SD.cardPresent = true; setup(); drive(15, 40); PMU.vbusIn = false;
        PMU.onShutdown = [] {
            CHECK(g_sdDisk.openHandles == 0 && g_disk.openHandles == 0 &&
                  !g_sdDisk.mounted && !g_disk.mounted && g_lockDepth == 1 && gNetHold,
                  "shutdown sees no open handles, both stores unmounted and mutex/hold retained");
            CHECK(wellFormedShape(g_sdDisk.files.begin()->second),
                  "SD trip finalized before shutdown cuts power");
            CHECK(PMU.bldo1, "BLDO1 stays enabled until PMU shutdown cuts the rails");
        };
        g_taskDelayHook = [](uint32_t ms) {
            if (ms == SD_POWER_OFF_SETTLE_MS) {
                CHECK(!g_sdDisk.mounted && PMU.bldo1 && !PMU.shutdownCalls && g_lockDepth == 1,
                      "settle holds the powered card idle under the filesystem mutex");
                g_powerEvents.push_back("SD.settle");
            }
        };
        try { powerOffForVbus(reason); } catch (const PoweredOff&) {}
        auto ended = std::find(g_powerEvents.begin(), g_powerEvents.end(), "SD.end");
        auto settle = std::find(g_powerEvents.begin(), g_powerEvents.end(), "SD.settle");
        auto shutdown = std::find(g_powerEvents.begin(), g_powerEvents.end(), "PMU.shutdown");
        CHECK(ended < settle && settle < shutdown && PMU.shutdownCalls == 1,
              "SD unmount precedes settle, which precedes PMU.shutdown");
    }

    printf("T55 cancelled/failed SD shutdown remounts the same stores (#109)\n");
    {
        for (bool failedShutdown : {false, true}) {
            resetWorld(); SD.cardPresent = true; setup(); drive(15, 40); PMU.vbusIn = false;
            g_disk.files["/trips/old.gpx"] = "preserved flash backlog";
            PMU.failShutdown = failedShutdown;
            if (!failedShutdown) g_sdDisk.onUnmount = [] { PMU.vbusIn = true; };
            int mounts = SD.begins;
            powerOffForVbus();
            CHECK(SD.begins == mounts + 1 && gTripFS == &SD && gSdMounted && gFlashMounted &&
                  g_sdDisk.mounted && g_disk.mounted && g_lockDepth == 0 && !gNetHold && !gNetAbort,
                  "recovery remounts SD and flash, then releases storage and networking");
            CHECK(!g_sdDisk.formatRequested && !g_disk.formatRequested &&
                  g_disk.files.at("/trips/old.gpx") == "preserved flash backlog",
                  "recovery does not format or discard either queue");
            CHECK(PMU.shutdownCalls == (failedShutdown ? 1 : 0),
                  "late VBUS return cancels shutdown; a returned shutdown call recovers");
            PMU.vbusIn = true; gVbusLost = false;
            drive(15, 40); endTrip(false);
            CHECK(g_sdDisk.files.size() == 2 && g_sdDisk.openHandles == 0,
                  "the next trip still records to SD after recovery");
        }
        for (int failure = 0; failure < 3; ++failure) {
            resetWorld(); SD.cardPresent = true; setup(); drive(15, 40); PMU.vbusIn = false;
            g_sdDisk.onUnmount = [] { PMU.vbusIn = true; };
            if (failure == 0) g_disk.failMount = true;
            else if (failure == 1) SD.cardPresent = false;
            else {
                endTrip(false);
                SD.corruptFat = true;
            }
            const unsigned mkdirs = g_sdDisk.mkdirCalls, writes = g_sdDisk.writeCalls;
            try { powerOffForVbus(); } catch (const Restarted&) {}
            CHECK(g_restarts == 1 && g_lockDepth == 1 && gNetHold && gTripFS == &SD &&
                  !g_sdDisk.formatRequested && !g_disk.formatRequested,
                  "failed remount restarts with mutex held and never switches stores underneath logging");
            if (SD.corruptFat)
                CHECK(gSdFatCheck == diagnostics::SdFatCheck::ReservedEntries &&
                      g_sdDisk.mkdirCalls == mkdirs && g_sdDisk.writeCalls == writes && !PMU.bldo1,
                      "damaged SD on remount is powered off untouched before restart");
        }
    }

    printf("T56 FAT repair, interrupted replacement and both boot-time queues (#109)\n");
    {
        const std::string path = "/trips/repair.gpx";
        const std::string partial = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"1\" lon=\"2\"></trkpt>\n<trkpt lat=";
        resetWorld(); SD.cardPresent = true;
        g_sdDisk.files[path] = partial; g_disk.files[path] = partial;
        setup();
        CHECK(wellFormedShape(g_sdDisk.files.at(path)) && wellFormedShape(g_disk.files.at(path)) &&
              !g_sdDisk.files.count(path + ".fix"),
              "boot repairs SD and flash in place without a temporary copy");
        g_sdDisk.files[path] = partial; g_sdDisk.failRenames = 1;
        g_sdDisk.files[path + ".fix"] = partial.substr(0, partial.rfind("</trkpt>") + 8) + "\n" + GPX_EPILOGUE;
        fsckAllTrips(SD);
        CHECK(!g_sdDisk.files.count(path) && g_sdDisk.files.count(path + ".fix") &&
              wellFormedShape(g_sdDisk.files.at(path + ".fix")),
              "failure after original removal retains the complete closed repair copy");
        fsckAllTrips(SD);
        CHECK(wellFormedShape(g_sdDisk.files.at(path)) && !g_sdDisk.files.count(path + ".fix"),
              "the next boot recovers an orphan FAT repair without losing trackpoints");
        g_sdDisk.files[path] = partial; g_sdDisk.failRemoves = 1;
        g_sdDisk.files[path + ".fix"] = partial.substr(0, partial.rfind("</trkpt>") + 8) + "\n" + GPX_EPILOGUE;
        fsckAllTrips(SD);
        CHECK(g_sdDisk.files.at(path) == partial && g_sdDisk.files.count(path + ".fix"),
              "failed FAT removal keeps the original and the verified repair");
        fsckAllTrips(SD);
        CHECK(wellFormedShape(g_sdDisk.files.at(path)), "a verified repair publishes on the next retry");
    }

    printf("T57 split decision reserves closing tags and buffered points\n");
    {
        for (size_t pending : {size_t(0), PENDING_CAPACITY}) {
            size_t reserve = (pending + 1) * (TRKPT_LINE_BYTES - 1) + strlen(GPX_EPILOGUE);
            CHECK(!tripShouldSplit(TRIP_SPLIT_BYTES - reserve - 1, pending),
                  "one byte below the reserved boundary can accept another fix");
            CHECK(tripShouldSplit(TRIP_SPLIT_BYTES - reserve, pending),
                  "exact boundary splits before the next fix can exceed the cap");
        }
    }

    printf("T58 SD split keeps the boundary fix, stats and upload queue\n");
    {
        resetWorld(); SD.cardPresent = true; g_sdDisk.capacity = 32 * 1024 * 1024;
        setup(); drive(15, 40);
        CHECK(gTripBytes == g_sdDisk.files.at(gTripPath).size(), "counts prologue and arm/active points");
        std::string first = gTripPath;
        padTripTo(TRIP_SPLIT_BYTES - (TRKPT_LINE_BYTES - 1) - strlen(GPX_EPILOGUE) - 1);
        drive(5, 1);
        std::string second = gTripPath;
        CHECK(gState == ACTIVE && first != second && g_sdDisk.files.size() == 2 && logHas("Trip split at"),
              "finalizes and starts a different file in the same fix, with a Serial split line");
        CHECK(wellFormedShape(g_sdDisk.files.at(first)) && g_sdDisk.files.at(first).size() < TRIP_SPLIT_BYTES,
              "closed first piece is valid and strictly under 8 MiB");
        CHECK(times(g_sdDisk.files.at(first)).back() == times(g_sdDisk.files.at(second)).front() &&
              count(g_sdDisk.files.at(second), "<trkpt ") == 1,
              "boundary point belongs to both pieces without an arming gap");
        CHECK(gTripMeters == 0 && gTripT0 == gLastFix.monoMs &&
              gLastMoveMs == gTripT0 && gPendCount == 0 && gArmCount == 0 &&
              gTripBytes == g_sdDisk.files.at(second).size(),
              "new piece starts with fresh distance, time and byte count");
        drive(5, 1);
        CHECK(gTripMeters > 4 && gTripMeters < 6 && count(g_sdDisk.files.at(second), "<trkpt ") == 2,
              "next fix adds one step from the shared boundary point");
        // Repeat at the same timestamp, as can happen when startup and a
        // split land within one clock second. Names must still be unique.
        padTripTo(TRIP_SPLIT_BYTES - (TRKPT_LINE_BYTES - 1) - strlen(GPX_EPILOGUE) - 1);
        tripFsmOnFix(gLastFix);
        CHECK(gState == ACTIVE && gTripPath != second && gTripPath != first && g_sdDisk.files.size() == 3,
              "persistent counter prevents same-second filename collisions");
        CHECK(uploadPending() && g_httpRequests == 2 && g_sdDisk.files.size() == 1 &&
              g_sdDisk.files.count(gTripPath), "each closed piece uploads while the new piece stays active");
    }

    printf("T59 split flushes pre-UTC points and preserves cooldown deadline\n");
    {
        resetWorld(); SD.cardPresent = true; g_sdDisk.capacity = 32 * 1024 * 1024;
        setup(); gClockSet = false; drive(15, 110);
        std::string first = gTripPath;
        CHECK(gPendCount == PENDING_CAPACITY, "pending ring is full before split");
        size_t reserve = (gPendCount + 1) * (TRKPT_LINE_BYTES - 1) + strlen(GPX_EPILOGUE);
        padTripTo(TRIP_SPLIT_BYTES - reserve - 1);
        drive(15, 1);
        CHECK(gState == ACTIVE && first != gTripPath && gPendCount == 1 &&
              wellFormedShape(g_sdDisk.files.at(first)) && g_sdDisk.files.at(first).size() < TRIP_SPLIT_BYTES &&
              count(g_sdDisk.files.at(first), "<trkpt ") == 111 && times(g_sdDisk.files.at(first)).empty(),
              "full pending tail closes under cap without dropping or inventing times");
        CHECK(gTripBytes == strlen(GPX_PROLOGUE), "new untimed boundary fix is pending, prologue is counted");
        gClockSet = true; drive(15, 1);
        CHECK(gPendCount == 0 && gTripBytes == g_sdDisk.files.at(gTripPath).size() &&
              count(g_sdDisk.files.at(gTripPath), "<trkpt ") == 2,
              "UTC arrival counts the flushed boundary point and current fix");

        drive(0, 1); uint32_t coolT0 = gCoolT0;
        drive(0, 100); first = gTripPath;
        padTripTo(TRIP_SPLIT_BYTES - (TRKPT_LINE_BYTES - 1) - strlen(GPX_EPILOGUE) - 1);
        drive(0, 1);
        CHECK(gState == COOLDOWN && first != gTripPath && gCoolT0 == coolT0 &&
              gTripMeters == 0 && gTripT0 == gLastFix.monoMs,
              "stationary split keeps the original cooldown deadline and resets per-piece stats");
        drive(0, kCooldownSeconds - 101);
        CHECK(gState == IDLE && gTripPath[0] == 0,
              "original five-minute cooldown still ends the trip after a split");
    }

    printf("T60 failed split startup leaves the old piece safe and stops recording\n");
    {
        for (int fault = 0; fault < 3; ++fault) {
            resetWorld(); SD.cardPresent = true; g_sdDisk.capacity = 32 * 1024 * 1024;
            setup(); drive(15, 40);
            std::string first = gTripPath;
            padTripTo(TRIP_SPLIT_BYTES - (TRKPT_LINE_BYTES - 1) - strlen(GPX_EPILOGUE) - 1);
            if (fault == 0) g_sdDisk.capacity = g_sdDisk.used() + FS_START_FREE - 1;
            if (fault == 1) g_sdDisk.failOpenPath = "/trips/t000002.gpx";
            if (fault == 2) { g_sdDisk.tripFailuresToSkip = 2; g_sdDisk.tripFailOperation = "sync"; }
            drive(15, 1);
            CHECK(gState == IDLE && gTripPath[0] == 0 && gPendCount == 0 && gArmCount == 0 &&
                  g_sdDisk.files.size() == (fault == 2 ? 2u : 1u) && wellFormedShape(g_sdDisk.files.at(first)) &&
                  g_sdDisk.files.at(first).size() < TRIP_SPLIT_BYTES,
                  "failed split start leaves the old piece intact and stops recording");
            if (fault == 2) {
                const auto next = g_sdDisk.files.find("/trips/t000002.gpx");
                CHECK(next != g_sdDisk.files.end() && wellFormedShape(next->second) &&
                      count(next->second, "</trkpt>") == 1, "failed split sync preserves the readable boundary fix");
            }
            CHECK(logHas(fault == 0 ? "trip storage full" : "could not create trip file"),
                  "split startup failure uses existing error logging");
        }
    }

    printf("T61 losing all fixes during arming releases battery idle power-off\n");
    {
        resetWorld(); drive(15, 3);
        CHECK(gState == ARMING && gArmCount == 3 && !gTripPath[0], "armed without a trip file");
        // Already confirmed on battery: isolate the fix-loss watchdog.
        PMU.vbusIn = false; gVbusLost = true;
        // The empty UART poll in loop() advances the stub clock by 1 ms.
        g_millis = gLastFixMonoMs + ARM_MS + SEG_GAP_MS - 1;
        loop();
        CHECK(gState == ARMING, "arming remains at the exact fix-loss bound");
        ++g_millis; loop();
        CHECK(gState == IDLE && gArmCount == 0 && gArmHead == 0 &&
              gPendCount == 0 && gPendHead == 0 && !gTripPath[0],
              "silent GPS past the bound clears arming and pending points");
        uint32_t idleSince = gIdleSince;
        loopFor(1000);
        CHECK(gIdleSince == idleSince, "battery idle timer runs after arming fix loss");
        loopFor(IDLE_BATT_SLEEP_MS);
        CHECK(PMU.shutdownCalls == 1, "arming fix loss allows battery idle power-off");
    }

    printf("T62 confirmed VBUS loss cancels arming without a trip file\n");
    {
        resetWorld(); drive(15, 3);
        vbus(false); loop();
        CHECK(gState == ARMING && gVbusOffPending && !gTripPath[0], "VBUS loss starts confirmation while armed");
        loopFor(VBUS_OFF_CONFIRM_MS - 100);
        CHECK(gState == ARMING && !gVbusLost, "unconfirmed VBUS loss leaves arming alone");
        loopFor(100);
        CHECK(gVbusLost && gState == IDLE && gArmCount == 0 && gArmHead == 0 &&
              gPendCount == 0 && gPendHead == 0 && tripFiles().empty(),
              "confirmed VBUS loss clears arming even without a file or another fix");
        uint32_t idleSince = gIdleSince;
        loopFor(1000);
        CHECK(gIdleSince == idleSince, "battery idle timer runs after VBUS cancels arming");
        loopFor(IDLE_BATT_SLEEP_MS);
        CHECK(PMU.shutdownCalls == 1, "VBUS loss during arming allows battery idle power-off");
    }

    printf("T63 a size-split moving tail survives normal cooldown\n");
    {
        for (bool timed : {false, true}) {
            resetWorld(); SD.cardPresent = true; g_sdDisk.capacity = 32 * 1024 * 1024;
            setup(); gClockSet = timed; drive(15, 40);
            std::string first = gTripPath;
            size_t reserve = (gPendCount + 1) * (TRKPT_LINE_BYTES - 1) + strlen(GPX_EPILOGUE);
            padTripTo(TRIP_SPLIT_BYTES - reserve - 1);
            drive(5, 1);
            std::string tail = gTripPath;
            CHECK(gState == ACTIVE && tail != first, "size split starts a continuation without arming");
            drive(5, 5);
            CHECK(gTripMeters > 20 && gTripMeters < MIN_TRIP_METERS &&
                  gLastMoveMs - gTripT0 < MIN_TRIP_MS, "tail is moving but below both micro-trip thresholds");
            drive(0, kCooldownSeconds + 1);
            CHECK(gState == IDLE && g_sdDisk.files.count(tail) &&
                  wellFormedShape(g_sdDisk.files.at(tail)) &&
                  count(g_sdDisk.files.at(tail), "<trkpt ") == kCooldownSeconds + 7,
                  "short moving continuation is kept with all recorded points after cooldown");
            CHECK(g_sdDisk.files.count(tail) &&
                  times(g_sdDisk.files.at(tail)).size() == (timed ? kCooldownSeconds + 7 : 0),
                  "continuation also preserves buffered untimed points without inventing UTC");
            size_t kept = g_sdDisk.files.size();
            drive(5, 12); drive(0, kCooldownSeconds + 1);
            CHECK(gState == IDLE && g_sdDisk.files.size() == kept,
                  "next normal short trip is still discarded after the continuation ends");
        }
    }

    printf("T64 a stopped split continuation keeps its recorded boundary and tail\n");
    {
        resetWorld(); SD.cardPresent = true; g_sdDisk.capacity = 32 * 1024 * 1024;
        setup(); drive(15, 40); drive(0, 1);
        padTripTo(TRIP_SPLIT_BYTES - (TRKPT_LINE_BYTES - 1) - strlen(GPX_EPILOGUE) - 1);
        drive(0, 1);
        std::string tail = gTripPath;
        drive(0, kCooldownSeconds - 1);
        CHECK(gState == IDLE && g_sdDisk.files.count(tail) &&
              wellFormedShape(g_sdDisk.files.at(tail)) &&
              count(g_sdDisk.files.at(tail), "<trkpt ") == kCooldownSeconds,
              "stopped continuation retains the shared boundary and subsequent recorded fixes");
    }

    printf("T65 HTTP 200 reports a failed local delete honestly\n");
    {
        for (bool sd : {false, true}) {
            resetWorld(); SD.cardPresent = sd; g_sdDisk.capacity = 32 * 1024 * 1024;
            setup(); drive(15, 40);
            std::string path = gTripPath;
            endTrip(false);
            fs::FS& storage = *gTripFS;
            FakeDisk& disk = sd ? g_sdDisk : g_disk;
            std::string complete = disk.files.at(path);
            Serial.log.clear(); disk.failRemoves = 1;
            CHECK(uploadFile(storage, path.c_str()) && g_httpRequests == 1 &&
                  g_httpLastBody == complete && disk.files.at(path) == complete && hasPending(),
                  "HTTP success stays success with identical bytes still queued after delete failure");
            CHECK(logHas(("Upload " + path).c_str()) &&
                  logHas("-> HTTP 200, but deleting the local file failed (will re-upload; the server ignores identical copies)") &&
                  !logHas("(deleted)"), "delete failure log tells the truth without claiming deletion");
            CHECK(g_lockDepth == 0 && disk.openHandles == 0, "failed deletion releases the filesystem lock and file");
            Serial.log.clear();
            CHECK(uploadFile(storage, path.c_str()) && g_httpRequests == 2 &&
                  !disk.files.count(path) && logHas("HTTP 200 (deleted)") &&
                  !logHas("deleting the local file failed"), "next successful delete retains the normal success message");
        }
    }

    printf("T66 explicit trip HTTP budgets and separate send/reply timing\n");
    for (int status : {200, 503, 400}) {
        resetWorld(); drive(15, 40); endTrip(false);
        std::string path = tripFiles()[0];
        size_t bytes = g_disk.files.at(path).size();
        g_httpCode = status;
        g_httpConnectMs = 200; g_httpWriteMs = 300; g_httpHeaderMs = 1200;
        g_millis = UINT32_MAX - 500; // both timings must survive millis wrap
        CHECK(uploadFile(LittleFS, path.c_str()) == (status == 200), "HTTP result policy is preserved");
        CHECK(g_httpConnectTimeouts.back() == TRIP_CONNECT_TIMEOUT_MS &&
              g_httpReadTimeouts.back() == TRIP_REPLY_TIMEOUT_MS, "trip request sets both named timeouts");
        char timing[80];
        float sent = (200 + ((bytes + 1435) / 1436) * 300) / 1000.0f;
        snprintf(timing, sizeof timing, "; send %.1f s, reply 1.2 s", sent);
        CHECK(logHas(timing), "send includes connect and final socket write; reply is separate");
    }
    resetWorld(); drive(15, 40); endTrip(false);
    std::string timeoutPath = tripFiles()[0];
    g_httpHeaderMs = TRIP_REPLY_TIMEOUT_MS + 500;
    uint32_t requestStart = millis();
    CHECK(!uploadFile(LittleFS, timeoutPath.c_str()) && g_disk.files.count(timeoutPath) &&
          uint32_t(millis() - requestStart) == TRIP_REPLY_TIMEOUT_MS &&
          logHas("HTTP -11 (will retry); send 0.0 s, reply 10.0 s"), "reply timeout keeps the trip and fits NET_ABORT_MS");
    resetWorld(); drive(15, 40); endTrip(false);
    std::string connectPath = tripFiles()[0];
    g_httpConnectMs = TRIP_CONNECT_TIMEOUT_MS + 1;
    CHECK(!uploadFile(LittleFS, connectPath.c_str()) && g_disk.files.count(connectPath) &&
          logHas("send 5.0 s, reply 0.0 s"), "failed connect has no reply wait");
    printf("T67 in-place bytes, mount isolation and low free space\n");
    for (bool sd : {false, true}) {
        resetWorld(); g_sdDisk.mounted = gSdMounted = true; gSdUnavailable = false;
        fs::FS& storage = sd ? static_cast<fs::FS&>(SD) : static_cast<fs::FS&>(LittleFS);
        FakeDisk& disk = sd ? g_sdDisk : g_disk;
        FakeDisk& other = sd ? g_disk : g_sdDisk;
        const std::string path = "/trips/in-place.gpx";
        const std::string prefix = std::string(GPX_PROLOGUE) + std::string(8192, ' ') +
                                   "<trkpt></trkpt>\n<trkpt></trkpt>";
        const std::string expected = prefix + "\n" + GPX_EPILOGUE;
        disk.files[path] = prefix + "\n<trkpt";
        other.files[path] = "other store evidence";
        disk.capacity = disk.used() + 32; // epilogue fits, a second copy cannot
        TripRecovery result;
        CHECK(disk.capacity - disk.used() < disk.files[path].size(), "copy could not fit");
        CHECK(repairTrip(storage, path.c_str(), result) && result.repaired && !result.pointsKnown,
              "in-place repair succeeds without counting the whole file");
        CHECK(disk.files[path] == expected, "bytes equal the historical prefix plus newline and epilogue");
        CHECK(other.files[path] == "other store evidence", "mounted VFS path selects only the intended store");
        CHECK(disk.repairOperations == std::vector<std::string>({"open", "truncate", "sync", "seek", "write", "sync", "close"}),
              "cut is synced before append, then suffix synced and descriptor closed");
        CHECK(disk.files.size() == 1 && disk.openHandles == 0, "no .fix or open handle remains");
    }

    printf("T68 checked repair IO failures preserve all complete points\n");
    for (bool sd : {false, true}) for (const char* fault : {"open", "truncate", "seek", "write", "sync", "final-sync", "close", "short-write"}) {
        resetWorld(); g_sdDisk.mounted = gSdMounted = true; gSdUnavailable = false;
        fs::FS& storage = sd ? static_cast<fs::FS&>(SD) : static_cast<fs::FS&>(LittleFS);
        FakeDisk& disk = sd ? g_sdDisk : g_disk;
        const std::string path = "/trips/fault.gpx";
        const std::string prefix = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>\n<trkpt></trkpt>";
        const std::string original = prefix + std::string(100, '?');
        disk.files[path] = original;
        disk.repairFailOperation = fault;
        if (disk.repairFailOperation == "final-sync") { disk.repairFailOperation = "sync"; disk.repairFailuresToSkip = 1; }
        if (disk.repairFailOperation == "short-write") disk.repairWriteLimit = 12;
        TripRecovery result;
        CHECK(!repairTrip(storage, path.c_str(), result) && !result.repaired && !std::strcmp(result.reason, "write"),
              "open/truncate/seek/append/both syncs/close/short write report failure");
        CHECK(disk.files[path].starts_with(prefix) && disk.files.size() == 1 && disk.openHandles == 0,
              "every complete point survives, with no temporary copy or leaked descriptor");
        if (!std::strcmp(fault, "open") || !std::strcmp(fault, "truncate"))
            CHECK(disk.files[path] == original, "failure before cutting preserves original bytes");
        if (!std::strcmp(fault, "sync"))
            CHECK(disk.files[path] == prefix, "failed cut sync prevents any append");
        if (!std::strcmp(fault, "short-write"))
            CHECK(!isComplete(storage, path.c_str()), "partial epilogue is never a complete trip");
        disk.repairFailOperation.clear(); disk.repairWriteLimit = SIZE_MAX;
        fsckAllTrips(storage);
        CHECK(disk.files[path] == prefix + "\n" + GPX_EPILOGUE, "next boot recovers after any repair IO fault");
    }

    printf("T69 reset after cut and after every partial epilogue\n");
    for (bool sd : {false, true}) {
        const std::string path = "/trips/power-cut.gpx";
        const std::string prefix = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>";
        const std::string suffix = std::string("\n") + GPX_EPILOGUE;
        for (size_t written = 0; written < suffix.size(); ++written) {
            resetWorld(); g_sdDisk.mounted = gSdMounted = true; gSdUnavailable = false;
            fs::FS& storage = sd ? static_cast<fs::FS&>(SD) : static_cast<fs::FS&>(LittleFS);
            FakeDisk& disk = sd ? g_sdDisk : g_disk;
            disk.files[path] = prefix + "torn point";
            std::string full = std::string(sd ? "/sd" : "/littlefs") + path;
            int fd = trip_vfs_io::open(full.c_str(), O_WRONLY);
            CHECK(fd >= 0 && trip_vfs_io::ftruncate(fd, prefix.size()) == 0 && trip_vfs_io::fsync(fd) == 0,
                  "simulate durable cut before power loss");
            CHECK(trip_vfs_io::lseek(fd, prefix.size(), SEEK_SET) == static_cast<off_t>(prefix.size()) &&
                  trip_vfs_io::write(fd, suffix.data(), written) == static_cast<ssize_t>(written) && trip_vfs_io::close(fd) == 0,
                  "simulate any persisted prefix of the closing tags");
            // Power can fail after the complete closing marker but before its
            // final newline. Those bytes already contain the full document.
            bool closed = suffix.substr(0, written).find("</gpx>") != std::string::npos;
            CHECK(isComplete(storage, path.c_str()) == closed, "only a fully closed document is considered complete");
            fsckAllTrips(storage);
            CHECK(disk.files[path] == (closed ? prefix + suffix.substr(0, written) : prefix + suffix),
                  "next boot preserves all points and completes an interrupted append");
        }
    }

    printf("T70 backwards token boundaries, zero tails and garbage removal\n");
    for (size_t tail = 249; tail <= 255; ++tail) for (char fill : {'?', '\0'}) {
        resetWorld();
        const std::string path = "/trips/boundary.gpx";
        const std::string prefix = std::string(GPX_PROLOGUE) + std::string(600, ' ') + "<trkpt></trkpt>";
        g_disk.files[path] = prefix + std::string(tail, fill);
        TripRecovery result;
        CHECK(repairTrip(LittleFS, path.c_str(), result) && g_disk.files[path] == prefix + "\n" + GPX_EPILOGUE,
              "last closing token survives every block split and zero-filled/garbage tail");
    }
    for (const std::string& garbage : {std::string(), std::string(900, '\0'), std::string(GPX_PROLOGUE) + "<trkpt>torn</trkpt"}) {
        resetWorld(); g_disk.files["/trips/garbage.gpx"] = garbage;
        CHECK(repairIfNeeded(LittleFS, "/trips/garbage.gpx") && g_disk.files.empty(), "no complete point still means garbage removal");
    }
    for (bool seek : {false, true}) {
        resetWorld(); const std::string path = "/trips/unreadable.gpx";
        const std::string original = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>" + std::string(800, '?');
        g_disk.files[path] = original;
        g_disk.failSeek = seek;
        if (!seek) { g_disk.failReadPath = path; g_disk.failReadAfter = 0; }
        TripRecovery result;
        CHECK(!repairTrip(LittleFS, path.c_str(), result) && !std::strcmp(result.reason, "read") && g_disk.files[path] == original,
              "failed seek or read never authorizes cutting or garbage removal");
    }
    resetWorld();
    const std::string unreadablePath = "/trips/scan-read-error.gpx";
    const std::string unreadableTrip = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>" + std::string(800, '?');
    g_disk.files[unreadablePath] = unreadableTrip;
    g_disk.onRead = []() {
        if (g_disk.readCalls == 3) { g_disk.failReadPath = "/trips/scan-read-error.gpx"; g_disk.failReadAfter = 0; }
    };
    TripRecovery unreadableResult;
    CHECK(!repairTrip(LittleFS, unreadablePath.c_str(), unreadableResult) &&
          !std::strcmp(unreadableResult.reason, "read") && g_disk.files[unreadablePath] == unreadableTrip && g_disk.repairOperations.empty(),
          "a short read after verified backwards progress cannot authorize cutting");

    printf("T71 endTrip repair cost follows the tail with a fixed scan ceiling\n");
    for (size_t padding : {size_t(2048), TRIP_SPLIT_BYTES - 1024}) {
        resetWorld();
        const std::string path = "/trips/runtime.gpx";
        const std::string prefix = std::string(GPX_PROLOGUE) + std::string(padding, ' ') + "<trkpt></trkpt>";
        g_disk.capacity = 16 * 1024 * 1024;
        g_disk.files[path] = prefix + "<trkpt";
        strcpy(gTripPath, path.c_str()); gTripWriteFailed = true; gState = ACTIVE;
        endTrip(false);
        CHECK(g_disk.readCalls == 2 && g_disk.readBytes == strlen(GPX_EPILOGUE) + 256 &&
              g_disk.files[path] == prefix + "\n" + GPX_EPILOGUE,
              "small and near-8-MiB endTrip repairs each read only one epilogue plus 256 bytes");
        CHECK(g_disk.repairOperations == std::vector<std::string>({"open", "truncate", "sync", "seek", "write", "sync", "close"}),
              "torn tails still use checked truncate and append");
        g_disk.files[path] = prefix + std::string(TRIP_REPAIR_SCAN_BYTES * 2, '\0');
        const std::string damaged = g_disk.files[path];
        g_disk.readBytes = g_disk.readCalls = 0; g_disk.repairOperations.clear();
        strcpy(gTripPath, path.c_str()); gTripWriteFailed = true; gState = ACTIVE;
        endTrip(false);
        CHECK(g_disk.readBytes == TRIP_REPAIR_SCAN_BYTES + strlen(GPX_EPILOGUE) &&
              g_disk.files[path] == damaged && g_disk.repairOperations.empty(),
              "excess damage stops at 4 KiB without cutting or removing complete points");
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == prefix + "\n" + GPX_EPILOGUE, "boot repairs a tail longer than the runtime budget");
    }
    resetWorld();
    g_disk.files["/trips/legacy.gpx.fix"] = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>\n" + GPX_EPILOGUE;
    CHECK(!repairIfNeeded(LittleFS, "/trips/legacy.gpx", true) && g_disk.readBytes == 0,
          "runtime defers legacy full-prefix recovery without reading it");
    fsckAllTrips(LittleFS);
    CHECK(g_disk.files.count("/trips/legacy.gpx") && !g_disk.files.count("/trips/legacy.gpx.fix"), "boot still recovers deferred legacy copies");

    printf("T72 SD that rejects trip writes falls back, while its queue remains readable (#791)\n");
    for (const char* fault : {"open", "write", "sync", "close"}) {
        resetWorld(); SD.cardPresent = true; setup();
        const std::string path = "/trips/old.gpx";
        g_sdDisk.files[path] = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>\n" + GPX_EPILOGUE;
        for (int i = 0; i < 2; ++i) {
            g_sdDisk.tripFailOperation = fault;
            drive(15, 11);
            CHECK(gState == IDLE && !gTripPath[0], "failed SD start leaves no active trip");
        }
        drive(15, 11);
        CHECK(gState == ACTIVE && gTripFS == &LittleFS && g_disk.files.count(gTripPath) &&
              SD.totalBytes() > 0 && !gSdUnavailable, "new trip records on flash with SD still readable");
        CHECK(uploadPending() && !g_sdDisk.files.count(path),
              "the readable SD queue still uploads after recording falls back");
    }
    {
        resetWorld(); SD.cardPresent = true; setup();
        for (int i = 0; i < 3; ++i) {
            drive(15, 40);
            CHECK(gTripFS == &SD && gState == ACTIVE, "healthy close between faults resets the SD failure streak");
            if (i == 1) {
                endTrip(false);
            } else {
                g_sdDisk.tripFailOperation = "sync";
                drive(15, 1);
                CHECK(gTripFS == &SD && gState == IDLE, "append failure ends its piece on SD before fallback");
            }
        }
        drive(15, 40);
        CHECK(gTripFS == &SD && gState == ACTIVE, "a single failed piece does not switch recording stores");
        g_sdDisk.tripFailOperation = "close";
        endTrip(false);
        drive(15, 11);
        CHECK(gTripFS == &LittleFS && gState == ACTIVE,
              "repeated failures across append and close trigger fallback even when repair succeeds");
    }

    printf("T72b write-failure fallback survives a cancelled power-off (#791 with #812)\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        const std::string path = "/trips/old.gpx";
        g_sdDisk.files[path] = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>\n" + GPX_EPILOGUE;
        for (int i = 0; i < 2; ++i) {
            g_sdDisk.tripFailOperation = "write";
            drive(15, 11);
            CHECK(gState == IDLE && !gTripPath[0], "failed SD start leaves no active trip");
        }
        CHECK(sdRecordingUnavailable() && !gSdUnavailable && tripStoreAvailable(SD),
              "two failed SD starts stop SD recording but keep the card readable");
        PMU.vbusIn = false;
        g_sdDisk.onUnmount = [] { PMU.vbusIn = true; };
        const int mounts = SD.begins;
        powerOffForVbus();
        g_sdDisk.onUnmount = nullptr;
        CHECK(g_restarts == 0 && PMU.shutdownCalls == 0 && SD.begins == mounts + 1 &&
              gSdMounted && gFlashMounted && g_lockDepth == 0 && !gNetHold && !gNetAbort,
              "cancelled power-off remounts the readable card and flash without a restart");
        CHECK(sdRecordingUnavailable() && g_sdDisk.files.count(path),
              "the write-failure latch and the SD queue survive the remount");
        PMU.vbusIn = true; gVbusLost = false;
        drive(15, 11);
        CHECK(gState == ACTIVE && gTripFS == &LittleFS && g_disk.files.count(gTripPath),
              "the next trip records on flash after recovery");
        CHECK(uploadPending() && !g_sdDisk.files.count(path),
              "the readable SD queue still uploads after recovery");
    }

    printf("T73 persistent non-200 responses cannot monopolize the upload batch (#802)\n");
    for (bool sd : {false, true}) {
        resetWorld(); SD.cardPresent = true; setup();
        fs::FS& storage = sd ? static_cast<fs::FS&>(SD) : static_cast<fs::FS&>(LittleFS);
        auto& disk = sd ? g_sdDisk : g_disk;
        const std::string complete = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>\n" + GPX_EPILOGUE;
        for (int i = 10; i < 26; ++i) disk.files["/trips/t" + std::to_string(i) + ".gpx"] = complete;
        const std::string later = "/trips/t26.gpx";
        disk.files[later] = complete;
        g_httpCode = 409;
        CHECK(!uploadPending(storage) && g_httpRequests == 16 && disk.files.size() == 17,
              "the first 16 failures stay queued");
        g_httpCode = 200;
        CHECK(uploadPending(storage) && g_httpRequests == 17 && disk.files.size() == 16 &&
              !disk.files.count(later), "the next batch tries and deletes only the later trip");
    }

    printf("T74 repair and upload share strict GPX tail validation (#806)\n");
    {
        resetWorld();
        const std::string path = "/trips/damaged.gpx";
        const std::string complete = std::string(GPX_PROLOGUE) + "<trkpt></trkpt>\n" + GPX_EPILOGUE;
        for (const std::string& junk : {std::string("X"), std::string("\0", 1), std::string("\v")}) {
            g_disk.files[path] = complete + junk;
            CHECK(!hasPending() && !uploadPending() && g_httpRequests == 0, "junk after closing tag is never sent");
            fsckAllTrips(LittleFS);
            CHECK(g_disk.files[path] == complete && hasPending(), "boot repair retains points and removes the damaged tail");
        }
        const std::string spaced = complete + std::string(252, ' ') + "\t\r\n";
        g_disk.files[path] = spaced;
        fsckAllTrips(LittleFS);
        CHECK(g_disk.files[path] == spaced && hasPending(), "XML whitespace across a block boundary remains valid");
    }

    printf("T75 abort interrupts response trickle and forced shutdown locks out late upload cleanup (#810)\n");
    {
        resetWorld(); drive(15, 40); endTrip(false);
        auto path = tripFiles().front();
        g_httpByteMs = 900;
        unsigned reads = 0;
        g_httpTripReplyByteHook = [&] { if (++reads == 2) gNetAbort = true; };
        uint32_t started = millis();
        CHECK(!uploadFile(LittleFS, path.c_str()) && g_disk.files.count(path) &&
              g_disk.openHandles == 0 && millis() - started < 2000,
              "an abort during the response line promptly closes and preserves the trip");
    }
    for (bool busy : {false, true}) {
        resetWorld(); SD.cardPresent = true; setup(); drive(15, 40);
        const std::string path = gTripPath;
        endTrip(false);
        PMU.vbusIn = false;
        gNetBusy = busy;
        PMU.onShutdown = [] {
            CHECK(xPortGetCoreID() == 1 && g_lockDepth == 1 && g_sdDisk.mounted &&
                  g_disk.mounted && SD.ends == 0 && g_sdDisk.openHandles == 1,
                  "core 1 holds the lock at PMU shutdown with both stores mounted and the upload file open");
        };
        struct UploadBlocked {};
        bool blocked = false;
        g_httpTripReplyByteHook = [&] {
            CHECK(g_sdDisk.openHandles == 1 && g_lockDepth == 0,
                  "a real upload file stays open without holding the lock during the response wait");
            g_currentCore = 1;
            // Suspend core 1 at PMU shutdown and let core 0 finish the response.
            try { powerOffForVbus(); } catch (const PoweredOff&) {}
            g_currentCore = 0;
            g_semaphoreTakeHook = [&](uint32_t wait) {
                if (wait == portMAX_DELAY && g_lockDepth == 1) {
                    CHECK(xPortGetCoreID() == 0 && !gTripUploadFileClosed.load() &&
                          g_sdDisk.openHandles == 1 && g_sdDisk.files.count(path),
                          "late upload cleanup reaches the held mutex before closing or changing the file");
                    // Model the blocking take without hanging the host harness.
                    throw UploadBlocked{};
                }
            };
        };
        const uint32_t started = millis();
        g_currentCore = 0;
        try { uploadFile(SD, path.c_str()); } catch (const UploadBlocked&) { blocked = true; }
        g_currentCore = 1;
        g_semaphoreTakeHook = nullptr;
        g_httpTripReplyByteHook = nullptr;
        CHECK(blocked && !gTripUploadFileClosed.load() && g_sdDisk.files.count(path),
              "late upload completion cannot reach the filesystem");
        CHECK(g_sdDisk.mounted && g_disk.mounted && PMU.shutdownCalls == 1 &&
              millis() - started >= NET_ABORT_MS,
              "without the file-closed acknowledgement, shutdown waits then skips unmount");
    }

    printf("T76 failed micro-trip discard survives reboot, never uploads, and retries cleanly (#845)\n");
    for (bool sd : {false, true}) {
        auto initStore = [&]() {
            resetWorld();
            if (sd) { SD.cardPresent = true; setup(); }
        };
        fs::FS& storage = sd ? static_cast<fs::FS&>(SD) : static_cast<fs::FS&>(LittleFS);
        FakeDisk& disk = sd ? g_sdDisk : g_disk;
        const std::string storeName = sd ? "SD" : "LittleFS";

        // 1. Successful micro-trip remove is unchanged and writes no NVS discard state.
        initStore();
        drive(3, 12); drive(0, kCooldownSeconds + 5);
        CHECK(gState == IDLE && disk.files.empty() && logHas("Discarding micro-trip") &&
              Preferences::durableBytes.empty() && gPendingDiscards.empty(),
              (storeName + ": successful micro-trip discard unchanged with no NVS state").c_str());

        // 2-4. Failed remove keeps file incomplete, never uploads, persists NVS intent,
        //      survives reboot while remove still fails, and runtime retry removes it.
        initStore();
        disk.failRemoves = 1;
        drive(3, 12);
        const std::string discardedPath = gTripPath;
        drive(0, kCooldownSeconds + 5);
        CHECK(gState == IDLE && !gTripPath[0] && disk.files.count(discardedPath) &&
              !wellFormedShape(disk.files.at(discardedPath)) && !isComplete(storage, discardedPath.c_str()),
              (storeName + ": failed remove leaves micro-trip incomplete").c_str());
        CHECK(!hasPending() && !uploadPending() && g_httpRequests == 0,
              (storeName + ": failed-remove micro-trip is never offered for upload").c_str());
        CHECK(logHas("could not discard micro-trip") && !logHas("Discarding micro-trip"),
              (storeName + ": failed remove logs an error instead of claiming discard").c_str());
        CHECK(!Preferences::durableBytes.empty() && disk.openHandles == 0 && g_lockDepth == 0,
              (storeName + ": discard intent saved in NVS with no leaked handles or locks").c_str());

        const std::string originalMicroBytes = disk.files.at(discardedPath);
        const std::string realSibling = "/trips/t000099.gpx";
        const std::string partialReal = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"37.000000\" lon=\"-122.000000\"><speed>15.00</speed><hdop>0.9</hdop></trkpt>\npartial";
        disk.files[realSibling] = partialReal;

        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        disk.failRemoves = 1;
        fsckAllTrips(storage);
        CHECK(disk.files.count(discardedPath) && disk.files.at(discardedPath) == originalMicroBytes &&
              !isComplete(storage, discardedPath.c_str()),
              (storeName + ": boot repair does not finalize micro-trip when retry remove still fails").c_str());
        CHECK(disk.files.count(realSibling) && wellFormedShape(disk.files.at(realSibling)),
              (storeName + ": boot repair still repairs unrelated real incomplete trip").c_str());
        CHECK(!repairIfNeeded(storage, discardedPath.c_str()) &&
              disk.files.at(discardedPath) == originalMicroBytes,
              (storeName + ": direct repair also refuses to finalize pending discard").c_str());
        CHECK(uploadPending(storage) && g_httpRequests == 1 &&
              !disk.files.count(realSibling) && disk.files.count(discardedPath),
              (storeName + ": uploader sends only the real trip, never the discarded micro-trip").c_str());

        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(!disk.files.count(discardedPath) && gPendingDiscards.empty() &&
              Preferences::durableBytes.empty() && disk.openHandles == 0,
              (storeName + ": runtime retry removes discarded micro-trip and clears NVS").c_str());

        // 5. Simulated reboot after storage recovers: boot repair removes it before repairing.
        initStore();
        disk.failRemoves = 1;
        drive(3, 12);
        const std::string bootRemovedPath = gTripPath;
        drive(0, kCooldownSeconds + 5);
        CHECK(disk.files.count(bootRemovedPath) && !Preferences::durableBytes.empty(),
              (storeName + ": failed remove persisted before reboot").c_str());
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        fsckAllTrips(storage);
        CHECK(!disk.files.count(bootRemovedPath) && gPendingDiscards.empty() &&
              Preferences::durableBytes.empty() && !hasPending(),
              (storeName + ": boot repair removes discarded micro-trip before finalizing").c_str());

        // 6. Read error during boot check neither deletes nor finalizes; retry removes after recovery.
        initStore();
        disk.failRemoves = 1;
        drive(3, 12);
        const std::string readErrPath = gTripPath;
        drive(0, kCooldownSeconds + 5);
        const std::string readErrBytes = disk.files.at(readErrPath);
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        disk.failReadPath = readErrPath; disk.failReadAfter = 0;
        fsckAllTrips(storage);
        CHECK(disk.files.count(readErrPath) && disk.files.at(readErrPath) == readErrBytes &&
              !isComplete(storage, readErrPath.c_str()),
              (storeName + ": read error neither deletes nor finalizes pending discard").c_str());
        disk.failReadPath.clear();
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(!disk.files.count(readErrPath) && Preferences::durableBytes.empty(),
              (storeName + ": retry removes pending discard once reads recover").c_str());

        // 7. Subsequent clean trip end triggers immediate retry of an earlier pending discard.
        initStore();
        disk.failRemoves = 1;
        drive(3, 12);
        const std::string prevMicroPath = gTripPath;
        drive(0, kCooldownSeconds + 5);
        CHECK(disk.files.count(prevMicroPath), (storeName + ": pending discard queued before normal trip").c_str());
        drive(15, 40);
        const std::string normalPath = gTripPath;
        CHECK(normalPath != prevMicroPath, (storeName + ": next trip never reuses pending-discard path").c_str());
        drive(0, kCooldownSeconds + 5);
        CHECK(!disk.files.count(prevMicroPath) && disk.files.count(normalPath) &&
              wellFormedShape(disk.files.at(normalPath)) && Preferences::durableBytes.empty(),
              (storeName + ": clean normal trip end retries and removes earlier pending micro-trip").c_str());

        // 8. Double fault (remove fails + NVS write fails): fallback truncates file to 0 bytes
        //    so reboot without NVS still deletes it as empty instead of finalizing and uploading.
        initStore();
        disk.failRemoves = 1;
        Preferences::failWriteBytes = true;
        drive(3, 12);
        const std::string nvsFailPath = gTripPath;
        drive(0, kCooldownSeconds + 5);
        Preferences::failWriteBytes = false;
        CHECK(disk.files.count(nvsFailPath) && disk.files.at(nvsFailPath).empty(),
              (storeName + ": NVS save failure falls back to truncating discarded micro-trip empty").c_str());
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false; Preferences::durableBytes.clear();
        fsckAllTrips(storage);
        CHECK(!disk.files.count(nvsFailPath) && !hasPending(),
              (storeName + ": empty fallback file removed at boot without finalizing or uploading").c_str());
    }

    printf("T76b pending discard never deletes a different file at the same path (swapped card)\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        g_sdDisk.failRemoves = 1;
        drive(3, 12);
        const std::string path = gTripPath;
        drive(0, kCooldownSeconds + 5);
        const std::string cardAMicro = g_sdDisk.files.at(path);

        // Card B has a different incomplete real trip at the same filename.
        const std::string cardBIncomplete = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"40.000000\" lon=\"-105.000000\"><speed>20.00</speed><hdop>0.8</hdop></trkpt>\n";
        g_sdDisk.files[path] = cardBIncomplete;
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        fsckAllTrips(SD);
        CHECK(g_sdDisk.files.count(path) && wellFormedShape(g_sdDisk.files.at(path)),
              "swapped card's different incomplete trip is repaired, not deleted");
        CHECK(!Preferences::durableBytes.empty(), "card A discard record preserved in NVS across card swap");

        // Card B's now-complete trip is uploaded and never deleted as a micro-trip.
        g_httpRequests = 0;
        CHECK(uploadPending(SD) && g_httpRequests == 1 && !g_sdDisk.files.count(path),
              "swapped card's real trip uploads normally");

        // Card C has a complete trip of the exact same path on another boot: untouched.
        const std::string cardCComplete = std::string(GPX_PROLOGUE) +
            "<trkpt lat=\"41.000000\" lon=\"-106.000000\"><speed>18.00</speed><hdop>0.9</hdop></trkpt>\n" +
            GPX_EPILOGUE;
        g_sdDisk.files[path] = cardCComplete;
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        fsckAllTrips(SD);
        CHECK(g_sdDisk.files.count(path) && g_sdDisk.files.at(path) == cardCComplete,
              "complete trip on another card is never deleted");

        // Card A returns on a later boot: its exact micro-trip matches and is deleted.
        g_sdDisk.files[path] = cardAMicro;
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        fsckAllTrips(SD);
        CHECK(!g_sdDisk.files.count(path) && gPendingDiscards.empty() && Preferences::durableBytes.empty(),
              "original card's discarded micro-trip is removed when the card returns");
        CHECK(!g_sdDisk.formatRequested && !g_disk.formatRequested, "no store is ever formatted");
    }

    printf("T77 unreadable discard intent defers boot repair and survives a new discard\n");
    {
        resetWorld();
        g_disk.failRemoves = 1;
        drive(3, 12);
        const std::string pendingPath = gTripPath;
        drive(0, kCooldownSeconds + 5);
        const auto saved = Preferences::durableBytes;
        const auto unfinished = g_disk.files.at(pendingPath);

        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        Preferences::failReadBytes = true;
        fsckAllTrips(LittleFS);
        CHECK(!gPendingDiscardsLoaded && g_disk.files.at(pendingPath) == unfinished,
              "unreadable NVS defers boot repair of an unfinished trip");
        CHECK(!savePendingDiscards() && Preferences::durableBytes == saved,
              "saving while the list is unreadable cannot erase earlier intent");
        g_disk.failRemoves = 1;
        drive(3, 12);
        const std::string newPath = gTripPath;
        endTrip(true);
        CHECK(g_disk.files.at(newPath).empty() && gPendingDiscards.empty() &&
              Preferences::durableBytes == saved,
              "a new failed discard truncates directly without adding a RAM-only entry");
        Preferences::failReadBytes = false;
        servicePendingDiscards(true);
        CHECK(!gPendingDiscardsLoaded, "a forced service call still respects the NVS read retry interval");
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(gPendingDiscardsLoaded && !g_disk.files.count(pendingPath),
              "the next timed retry loads the original intent and removes the old file");
    }

    printf("T78 a full discard list preserves all earlier entries\n");
    {
        resetWorld();
        drive(3, 12);
        const std::string path = gTripPath;
        ensurePendingDiscardsLoaded();
        for (size_t i = 0; i < micro_discard::kMaxEntries; ++i) {
            const std::string earlier = "/trips/earlier-" + std::to_string(i) + ".gpx";
            gPendingDiscards.add(discardBackend(LittleFS), earlier.c_str(), 1, 0);
        }
        savePendingDiscards();
        const auto saved = Preferences::durableBytes;
        g_disk.failRemoves = 1;
        endTrip(true);
        CHECK(g_disk.files.at(path).empty() &&
              gPendingDiscards.contains(discardBackend(LittleFS), "/trips/earlier-0.gpx") &&
              !gPendingDiscards.contains(discardBackend(LittleFS), path.c_str()) &&
              Preferences::durableBytes == saved,
              "the ninth failed discard truncates its file and preserves the saved list");
    }

    printf("T79 pending discard survives an I/O error checking file presence\n");
    for (bool sd : {false, true}) {
        resetWorld();
        if (sd) { SD.cardPresent = true; setup(); }
        auto& disk = sd ? g_sdDisk : g_disk;
        auto& storage = *gTripFS;
        gJournalReady = true;
        disk.failRemoves = 1;
        drive(3, 12);
        const std::string path = gTripPath;
        endTrip(true);
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        disk.failStatPath = path;
        g_millis += FS_CHECK_MS;
        tripWriteResult(storage, true, "write");
        servicePendingDiscards();
        const auto fault = std::find_if(std::begin(gLoopConditions), std::end(gLoopConditions),
            [](const auto& slot) { return slot.code == uint16_t(diagnostics::Code::TRIP_WRITE_FAILED); });
        CHECK(gPendingDiscards.hasActivePath(discardBackend(storage), path.c_str()) &&
              disk.files.count(path) && fault->desired,
              "a presence I/O error keeps the entry active and raises E4006");
        disk.failStatPath.clear();
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(!disk.files.count(path) && gPendingDiscards.empty(),
              "the next retry removes the file after the presence check recovers");
    }

    printf("T80 only a current successful micro-trip discard resets the SD failure streak\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        g_sdDisk.failRemoves = 1;
        drive(3, 12);
        endTrip(true);
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(gPendingDiscards.empty() && gSdWriteFailures == 1,
              "a successful background removal preserves the SD failure streak");
        drive(3, 12);
        endTrip(true);
        CHECK(g_sdDisk.files.empty() && gSdWriteFailures == 0,
              "a successful discard at trip end resets the SD failure streak");
    }

    printf("T81 each pending discard reports retry failure at most once per boot\n");
    {
        resetWorld();
        gJournalReady = true;
        const auto fault = std::find_if(std::begin(gLoopConditions), std::end(gLoopConditions),
            [](const auto& slot) { return slot.code == uint16_t(diagnostics::Code::TRIP_WRITE_FAILED); });
        g_disk.failRemoves = 4;
        drive(3, 12);
        const std::string path = gTripPath;
        endTrip(true);
        CHECK(fault->desired, "failed removal at trip end raises E4006");
        tripWriteResult(LittleFS, true, "write");
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(!fault->desired, "the already-reported discard cannot reopen E4006 after a point write");

        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(fault->desired, "the first failed retry after reboot raises E4006");
        tripWriteResult(LittleFS, true, "write");
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(!fault->desired, "a later failed retry cannot reopen E4006 in the same boot");
        tripWriteResult(LittleFS, false, "close");
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(!g_disk.files.count(path) && !fault->desired,
              "successful retry still clears E4006");
    }

    printf("T82 a failed open-file size check leaves the discard pending\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        drive(3, 12);
        const std::string path = gTripPath;
        const std::string original = g_sdDisk.files.at(path);
        g_sdDisk.failRemoves = 1;
        endTrip(true);
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        g_sdDisk.failOpenSizePath = path;
        fsckAllTrips(SD);
        CHECK(gPendingDiscards.hasActivePath(discardBackend(SD), path.c_str()) &&
              g_sdDisk.files.count(path) && g_sdDisk.files.at(path) == original,
              "boot keeps the pending file intact when stat and the opened size disagree");
        g_sdDisk.failOpenSizePath.clear();
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        CHECK(!g_sdDisk.files.count(path) && gPendingDiscards.empty(),
              "the next retry discards the file after the opened size recovers");
    }

    printf("T83 SD sector-write failure during removal at trip end\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        gJournalReady = true;
        drive(3, 12);
        const std::string path = gTripPath;
        gSdWriteFailures = 1;
        g_sdDisk.onRemove = [] { ++sdWriteFailureCount(); };
        endTrip(true);
        const auto fault = std::find_if(std::begin(gLoopConditions), std::end(gLoopConditions),
            [](const auto& slot) { return slot.code == uint16_t(diagnostics::Code::TRIP_WRITE_FAILED); });
        CHECK(fault != std::end(gLoopConditions) && fault->desired &&
              gSdWriteFailures == SD_WRITE_FAILURE_LIMIT,
              "trip-end removal raises E4006 and advances the SD failure streak");
        CHECK(!g_sdDisk.files.count(path) && gPendingDiscards.empty() && Preferences::durableBytes.empty(),
              "trip-end removal queues no retry for a file that is gone");
    }

    printf("T84 SD sector-write failure during pending discard removal\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        gJournalReady = true;
        drive(3, 12);
        const std::string path = gTripPath;
        g_sdDisk.failRemoves = 1;
        endTrip(true);
        gPendingDiscards.clear(); gPendingDiscardsLoaded = false;
        tripWriteResult(SD, true, "write");
        g_sdDisk.onRemove = [] { ++sdWriteFailureCount(); };
        g_millis += FS_CHECK_MS;
        servicePendingDiscards();
        const auto fault = std::find_if(std::begin(gLoopConditions), std::end(gLoopConditions),
            [](const auto& slot) { return slot.code == uint16_t(diagnostics::Code::TRIP_WRITE_FAILED); });
        CHECK(fault != std::end(gLoopConditions) && fault->desired && gSdWriteFailures == 1,
              "retry removal raises E4006 and preserves the SD failure streak");
        CHECK(!g_sdDisk.files.count(path) && gPendingDiscards.empty() && Preferences::durableBytes.empty(),
              "retry removal clears the pending entry for a file that is gone");
    }

    printf("T85 SD sector-write failure during discard fallback truncate\n");
    {
        resetWorld(); SD.cardPresent = true; setup();
        drive(3, 12);
        const std::string path = gTripPath;
        g_sdDisk.failRemoves = 1;
        Preferences::failWriteBytes = true;
        g_sdDisk.onTruncate = [] { ++sdWriteFailureCount(); };
        endTrip(true);
        CHECK(logHas("could not truncate discarded micro-trip"),
              "fallback truncate warns when the SD driver reports a failed write");
        const auto* pending = gPendingDiscards.findActive(discardBackend(SD), path.c_str());
        CHECK(pending && pending->size == 0 && g_sdDisk.files.at(path).empty(),
              "fallback truncate tracks the zero-byte file after a hidden SD failure");
    }

    printf(g_fail ? "\n%d FAILED\n" : "\nALL PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
