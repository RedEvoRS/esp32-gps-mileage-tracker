// =================================================================
// Stage 4: Trip Logger (GPX logging + WiFi upload)
// =================================================================
// This is the real firmware. It ties together everything proven in
// Stages 1-3 (toolchain, AXP2101 PMU + GPS power, NMEA parsing) and
// adds the four pieces that make it a mileage tracker:
//
//   1. A trip state machine that auto-detects start (>5 mph for 10 s)
//      and end (<2 mph for 5 min), with hysteresis so stop-and-go
//      traffic doesn't split one drive into many.
//   2. GPX logging to microSD (LittleFS fallback) -- one line per timed fix,
//      Sync and close each GPX write batch to limit power-cut data loss.
//      The latest 90 untimed points are buffered in RAM; older ones spill
//      to the selected trip store without times. Boot-time "fsck" attempts
//      repair; a maximum loss bound still needs hardware validation.
//   3. A FreeRTOS networking task pinned to core 0 that, when parked on
//      home WiFi, uploads finished .gpx files to the ingest server and
//      deletes them locally on success. GPS parsing stays on core 1 and
//      shares storage only for individual reads/writes.
//   4. AXP2101 VBUS-loss handling: when the car turns off (USB power
//      goes away), finalize the current trip cleanly and keep the file
//      for the next time we're home.
//
// Trackpoint UTC comes from each position's own RMC date/time, including
// centiseconds; missing RMC epochs stay untimed even after a clock sync.
// Fresh GPS time independently corrects the system clock every minute.
//
// Required libraries (U8g2 is needed in both display modes):
//   XPowersLib (lewisxhe), TinyGPSPlus (Mikal Hart). WiFi, HTTPClient,
//   SD, SPI, LittleFS, and Preferences ship with the ESP32 Arduino core.
//   U8g2 2.36.18 (olikraus) drives the optional test-drive OLED page.
//
// PARTITIONS: first installs use 6.375 MiB for LittleFS; app-only updates
// keep the installed layout. No OTA. SD requires FAT32; never auto-format.
// New trips use SD when it mounts at boot. Both mounted stores are repaired
// and drained, SD first, so flash trips from a previous boot are not stranded.
//
// NOTE: targets ESP32 Arduino core 3.3.11 (XPowersLib 0.3.3,
// TinyGPSPlus 1.0.3). Recorded hardware checks are in the README.
// 2026-06-09 review fixes: per-chunk FS locking during upload, battery
// idle power-off, ARMING-phase point capture, stationary-jitter distance
// gate, fix-loss trip finalization. See ../../docs/history/CODE_REVIEW_2026-06-09.md.
// =================================================================

#include <Wire.h>
#include <XPowersLib.h>
#include <TinyGPSPlus.h>
#include <LittleFS.h>
#include <SD.h>
#include <SPI.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include <vector>
#include <esp_sntp.h>
#include <esp_partition.h>
#include <esp_task_wdt.h>
#include <esp_attr.h>
#include <atomic>
#include <new>
#include <cmath>

#include "secrets.h"
#include "ntp_settings.h"
#include "gps_utc.h"
#include "pmu_startup_event.h"
#include "pmu_read_state.h"
#include "charge_temperature.h"
#include "journal_fs.h"
#include "journal_boot.h"
#include "revision_nvs.h"
#include "degraded_policy.h"
#include "startup_watchdog.h"
#include "sd_fat_check.h"
#include "diag_upload.h"
#include "journal_platform.h"
#include "trip_repair_vfs.h"
#include "trip_write_vfs.h"
#include "sd_write_check.h"
#include "runtime_faults.h"
#include "rtc_runtime.h"

#ifdef SD_BENCH_POWER_CUT
#include "sd_bench_check.h"
#if SD_BENCH_POWER_CUT == 2
#include <ff.h>
#include <diskio.h>
static_assert(!FF_FS_TINY, "SD bench mode 2 expects the pinned FatFs per-file cache.");
extern "C" DRESULT __real_ff_disk_write(BYTE drive, const BYTE* data, LBA_t sector, UINT count);
extern "C" DRESULT __wrap_ff_disk_write(BYTE drive, const BYTE* data, LBA_t sector, UINT count);
#endif
#if defined(WATCHDOG_BENCH_STARTUP_HANG) || defined(WATCHDOG_BENCH_HANG)
#error "Use SD_BENCH_POWER_CUT separately from the watchdog bench flags."
#endif
static_assert(SD_BENCH_POWER_CUT == 1 || SD_BENCH_POWER_CUT == 2,
              "SD_BENCH_POWER_CUT must be 1 (clean) or 2 (during ack sync).");
#ifndef SD_BENCH_DELAY_MS
#define SD_BENCH_DELAY_MS 0
#endif
#ifndef SD_BENCH_CYCLES
#define SD_BENCH_CYCLES 50
#endif
static_assert(SD_BENCH_DELAY_MS >= 0 && SD_BENCH_DELAY_MS <= 5000,
              "SD_BENCH_DELAY_MS must be 0 to 5000.");
static_assert(SD_BENCH_CYCLES >= 1 && SD_BENCH_CYCLES <= 1000000,
              "SD_BENCH_CYCLES must be 1 to 1000000.");
#endif

#include "runtime_debug.h"
// Core 1 is the only writer. Core 0 reads the mode, never the button or OLED.
static std::atomic<bool> gDebugMode{false};
static bool debugMode();
static void reportMissingCondition(diagnostics::Code code);
static constexpr int DEBUG_BOOT_PIN = 0;
static runtime_debug::BootButton gBootButton;
static void toggleRuntimeDebug();
static void serviceDisplay();
enum class DisplayOwner { Production, Debug, Feedback };
static DisplayOwner gDisplayOwner = DisplayOwner::Production;
static bool gModeFeedback = false, gDebugNeedsWake = true;
static uint32_t gModeFeedbackMs = 0;
static constexpr uint32_t DEBUG_FEEDBACK_MS = 2000;
#if __has_include("firmware_version.h")
#include "firmware_version.h"
#endif
#include "build_version.h"
#include "debug_display.h"
static uint32_t gDebugDrawMs = 0; // loop-owned redraw cadence, not renderer state
#include "debug_temperature.h"
#include "bme280_temp.h"
static float gDebugTempDie = NAN, gChargeAirC = NAN;
static uint32_t gDebugTempDieMs = 0, gDebugTempLogMs = 0;
static bool gChargeAirPowered = false;
static bme280_temp::Sensor gChargeAirSensor;
#include "production_display.h"
static display::DisplayModel gDisplayModel;
static bool gDisplayTripFinalized = false, gDisplayUserRequest = false;
static bool gDisplayUsbPowerRequest = false; // core-1 power handler -> renderer
#include "debug_gsv.h"
#include "debug_rf.h"
#include "gps_antenna.h"
#include "gps_drain_monitor.h"
static GpsDrainMonitor gGpsDrainMonitor; // core 1 only, since first runtime drain

// -----------------------------------------------------------------
// LilyGO T-Beam Supreme (ESP32-S3 + MAX-M10S), measured 2026-10-18
// -----------------------------------------------------------------
#define I2C_SDA      42   // Wire1: PMU + PCF8563 RTC
#define I2C_SCL      41
#define GPS_RX_PIN   9
#define GPS_TX_PIN   8
#define GPS_EN_PIN   7
#define GPS_BAUD     9600
#define PMU_IRQ_PIN  40   // active-low; not an RTC GPIO on the S3
// LilyGO utilities.h / LoRaBoards.cpp at 1991b1ed70915d4f246b841f99f6027166ea7330.
// SD wiring checked by Stage 2 d, 2026-10-18. Board uses QSPI, not octal PSRAM.
static constexpr int SD_MOSI = 35, SD_SCK = 36, SD_MISO = 37, SD_CS = 47, IMU_CS = 34;
static constexpr uint32_t SD_SPI_HZ = 4000000; // core default; ample for ~119 B/s GPX
static constexpr uint32_t SD_SETTLE_MS = 250;
static constexpr uint32_t SD_POWER_OFF_SETTLE_MS = 500;
// Leaves headroom under the 60 s loop watchdog for the cancelled-shutdown
// remount, even with one slow raw read still in flight when it expires.
static constexpr uint32_t SD_FAT_CHECK_BUDGET_MS = 20000;

// -----------------------------------------------------------------
// Trip state machine thresholds and timing
// -----------------------------------------------------------------
static constexpr float    START_MPS       = 2.235f;          // 5 mph
static constexpr float    END_MPS         = 0.894f;          // 2 mph
static constexpr uint32_t ARM_MS          = 10UL  * 1000;    // sustain to start
static constexpr uint32_t COOL_MS         = 300UL * 1000;    // sustain to end
// First guesses: calibrate from drive/indoor logs; err low on mileage.
static constexpr float    SPEED_ACC_ARM_MPS = 0.5f;
static constexpr float    SPEED_ACC_TRIP_MPS = 1.0f;
static constexpr float    HACC_ARM_M      = 5.0f;
static constexpr float    HACC_TRIP_M     = 10.0f;
static constexpr unsigned RESUME_FIXES    = 3; // in-trip-trusted moving fixes in held run
static constexpr double   RESUME_METERS   = 30.0; // displacement from fixed stop anchor
// A car that parks before RESUME_FIXES good moving fixes confirms the held run
// with this many trusted stopped fixes at least RESUME_METERS from the anchor
// (#922). At 1 Hz they arrive well within the 10 s that USB power must stay off
// (VBUS_OFF_CONFIRM_MS) before the trip closes.
static constexpr unsigned RESUME_STOP_FIXES = 5;
// Bounded resume grace (#909): a held run whose newest fix is moving, or is
// stopping away from the anchor (#922), with such a fix in the last
// RESUME_GRACE_GAP_MS, may confirm for up to RESUME_GRACE_MS after COOL_MS. A
// drive-off that starts in the last seconds of a stop then resumes instead of
// splitting the trip. Parked noise rarely keeps both conditions and still ends
// at COOL_MS; nothing passes the cap.
static constexpr uint32_t RESUME_GRACE_MS     = 20UL * 1000;
static constexpr uint32_t RESUME_GRACE_GAP_MS = 10UL * 1000;
// Departure run (#911): on resume, held fixes are written from where the car
// last sat at the stop, or from where its distance from the stop anchor stops
// falling (within the slack) on the way to the confirming fix. 3 m covers
// stopped-fix jitter in real stop-and-go creeps; earlier fixes are dropped only
// if they all stayed inside the parked-wander radius: the largest parked-noise
// span observed while tuning #906, which G39's parked-noise tests also use.
static constexpr double   RESUME_DEPART_SLACK_M = 3.0;
static constexpr double   RESUME_PARKED_M = 20.4;
// At 1 Hz, a 5-minute COOLDOWN plus the 20 s grace (320 s) holds at most 319
// fixes before expiry, so 320 static slots (~15 KiB DRAM) cover it without
// overflow even for continuous motion under 30 m. Consecutive held stopped fixes
// also collapse to their endpoints to keep confirmation flushes compact and fast.
static constexpr size_t   RESUME_CAPACITY = 320;
// Matches server/common/trip_summary.py MAX_HDOP: preserve good-HDOP stop
// endpoints when collapsing a long held stop so server distance stays exact.
static constexpr float    RESUME_COMPACT_MAX_HDOP = 5.0f;
// Arrival-time association, allowing either UBX/NMEA ordering at 1 Hz.
static constexpr uint32_t NAV_PVT_FRESH_MS = 1500;
static constexpr uint32_t NAV_PVT_FALLBACK_MS = 10000;
// Let core 1 idle between bursts. At 9600 baud, 5 ms is about five bytes,
// far below the 2048-byte RX buffer; check the UART again just before resting.
static constexpr uint32_t LOOP_IDLE_MS = 5;
// Normal passes take milliseconds; shutdown has two bounded 15 s handoffs.
// Allow 60 s for slow card/driver calls without masking a stuck loop task.
// Large boot scans run before enrollment; runtime repair feeds on byte progress.
static constexpr uint32_t LOOP_WDT_TIMEOUT_MS = 60000;
static constexpr size_t   TRIP_SPLIT_BYTES = 8 * 1024 * 1024; // half the server cap
static constexpr size_t   TRKPT_LINE_BYTES = 256;            // includes terminating NUL

// Fix-loss heuristic: gap this long between valid fixes starts a new
// <trkseg> so viewers don't draw a straight line across a tunnel.
static constexpr uint32_t SEG_GAP_MS      = 5000;
// An unconfirmed start gets one arming window plus the normal gap margin.
// No file exists yet; release ARMING so battery idle power-off can run.
static constexpr uint32_t ARM_FIX_LOSS_MS = ARM_MS + SEG_GAP_MS;

// If a trip is ACTIVE/COOLDOWN and we go this long without ANY valid fix
// (parked in a garage, GPS failure), finalize the trip rather than leave
// it open until a power event.
static constexpr uint32_t FIX_LOSS_END_MS = 300UL * 1000;   // 5 min

// On battery (VBUS lost) with no trip in progress, power off after this
// long. Ample time for the post-drive upload (a trip ending clears the
// retry backoff, so tries come at ~0, 1, 3 and 7 min after parking), and
// it stops the GPS rail + WiFi scans from draining the 18650 for days.
// A VBUS insert edge (car back on) powers the PMU on for a full boot.
static constexpr uint32_t IDLE_BATT_SLEEP_MS = 10UL * 60 * 1000;

// Power-off never unmounts storage under an upload (issue #3). When the idle
// timer runs out mid-upload, the file gets up to NET_DRAIN_MS to finish:
// the server's 900 s worker timeout bounds one upload, plus time to scan
// and connect. After that, or at once for a critical battery or a held
// power key, the upload is cut off and the network task gets NET_ABORT_MS
// to close the file and switch WiFi off. A cut-off trip stays queued.
static constexpr uint32_t NET_DRAIN_MS = 16UL * 60 * 1000;
static constexpr uint32_t NET_ABORT_MS = 15UL * 1000;
static constexpr uint32_t TRIP_CONNECT_TIMEOUT_MS = 5000;
// An 8 MiB trip parses in about 0.4 s on a desktop. Allow slower CPUs and
// durable disk writes 10 s to reply, while leaving margin in the 15 s
// shutdown handshake.
static constexpr uint16_t TRIP_REPLY_TIMEOUT_MS = 10000;
static_assert(TRIP_REPLY_TIMEOUT_MS < NET_ABORT_MS, "trip reply must fit the shutdown abort window");

// How often the networking task wakes to look for pending uploads.
static constexpr uint32_t NET_TICK_MS     = 30000;
static constexpr uint32_t NET_RETRY_MAX_MS = 5UL * 60 * 1000;
// 12 KiB network stack; real-upload free-stack measurements are recorded in #6.
// ESP-IDF task stack sizes and high-water marks are in bytes, not words.
static constexpr uint32_t NET_STACK_BYTES = 12288;
// #6: 2 KiB leaves warning room before HTTP/journal calls exhaust the stack.
static constexpr uint32_t NET_STACK_WARN_BYTES = 2048;

// Storage layout.
static const char* TRIP_DIR = "/trips";
static constexpr const char* TRIP_PARTITION_LABEL = "spiffs";

// Free-space guard. A full partition silently loses points, and LittleFS
// misbehaves at 100% (joltwallet/esp_littlefs#183). Don't start a trip
// below FS_START_FREE (~9 min of driving at ~118 B/s); end the active one
// cleanly, so it stays uploadable, once free space falls below
// FS_STOP_FREE. The gap between the two stops a trip that was just ended
// from immediately restarting. Uploads at home free the space again.
static constexpr size_t   FS_START_FREE = 64 * 1024;
static constexpr size_t   FS_STOP_FREE  = 24 * 1024;
static constexpr uint32_t FS_CHECK_MS   = 30UL * 1000;  // usedBytes() walks the FS

// -----------------------------------------------------------------
// Globals
// -----------------------------------------------------------------
XPowersAXP2101 PMU;
// Journal #124 emits a notice from this saved result via makePmuStartupEvent.
PmuStartupResult gPmuStartup;
TinyGPSPlus    gps;
HardwareSerial GPSSerial(1);
Preferences    prefs;

// RMC status field ('A' = valid fix). Committed only when an RMC sentence
// passes its checksum, so isUpdated() means "an RMC just arrived" -- the
// once-per-epoch signal loop() processes fixes on. "GN" is the talker ID
// when the receiver uses more than one constellation, "GP" when
// it uses GPS alone.
TinyGPSCustom  gRmcStatusGN(gps, "GNRMC", 2);
TinyGPSCustom  gRmcStatusGP(gps, "GPRMC", 2);
TinyGPSCustom  gRmcTimeGN(gps, "GNRMC", 1);
TinyGPSCustom  gRmcDateGN(gps, "GNRMC", 9);
TinyGPSCustom  gRmcTimeGP(gps, "GPRMC", 1);
TinyGPSCustom  gRmcDateGP(gps, "GPRMC", 9);

static DebugGsv gDebugGsv;
static DebugRf gDebugRf;
static uint32_t gDebugRfPollMs = 0;
static bool gDebugRfStarted = false;
static GpsAntenna gGpsAntenna;
// Last completed interval, retained for runtime hook retries/repeats after
// the next poll invalidates gDebugRf. Unmeasured context stays omitted.
static DebugRf gAntennaRf;
static DebugSignal gAntennaSignal;
static bool gDebugRmcValid = false;
// Core 0 publishes a coherent network snapshot; core 1 only copies it.
// Critical sections contain just scalar copies, never I/O or formatting.
static portMUX_TYPE gDebugNetMux = portMUX_INITIALIZER_UNLOCKED;
static DebugNetwork gDebugNet;

static startup::DegradedPolicy gDegraded;

SemaphoreHandle_t gFsMutex;     // serializes ALL filesystem access
SPIClass          gSdSpi(HSPI); // dedicated bus instance; radio is never initialized
fs::FS*           gTripFS = &LittleFS;
// Mount membership stays fixed for shutdown. Core 1 selects the mounted flash
// queue only between recordings. Capacity loss also disables SD reads.
bool              gSdMounted = false, gFlashMounted = false;
bool              gFlashTripsReady = false; // LittleFS can still hold the journal
static bool gSdFatChecked = false;
static diagnostics::SdFatCheck gSdFatCheck = diagnostics::SdFatCheck::Passed;
static std::atomic<bool> gSdUnavailable{false};
static constexpr unsigned SD_WRITE_FAILURE_LIMIT = 2;
static unsigned gSdWriteFailures = 0; // failed pieces since the last clean close, core 1 only
volatile bool     gVbusLost   = false;
volatile bool     gPmuIrqFlag = false;
// Shared by core 0 (SNTP) and core 1 (GPS/fix construction).
std::atomic<bool> gClockSet{false};  // a source has synchronized UTC this boot
static diagnostics::DiagnosticClock gDiagnosticClock;
static diagnostics::RtcRuntime gRtc;
// Power-off/upload handshake (issue #3). Core 0 raises gNetBusy before it reads
// gNetHold; core 1 sets gNetHold before it reads gNetBusy. With seq_cst
// atomics at least one side sees the other, so once core 1 reads gNetBusy
// false the network task can't start a new cycle. The uploader separately
// acknowledges closing its file. gNetAbort cuts off the body or response.
std::atomic<bool> gNetBusy{false};   // a network cycle is running
std::atomic<bool> gNetHold{false};   // don't start a cycle or another file
std::atomic<bool> gNetAbort{false};  // stop the current upload now
static std::atomic<bool> gTripUploadFileClosed{true};
// Set by core 1 when a trip ends: the car just parked, maybe at home, and
// on battery it powers off in IDLE_BATT_SLEEP_MS. Core 0 clears the backoff.
std::atomic<bool> gNetRetryNow{false};
// Owned by core 0. Zero wait means the next queued trip can try immediately.
uint32_t          gNetLastAttemptMs = 0;
uint32_t          gNetRetryMs = 0;
// GPS correction cadence belongs only to core 1; SNTP never suppresses it.
bool              gGpsClockSet = false;
uint32_t          gLastGpsSyncMs = 0;
static constexpr uint32_t GPS_CLOCK_SYNC_MS = 60UL * 1000;

// Core 1 owns receiver configuration. UART receive and ACK deadlines are
// serviced by loop(), never by a blocking ACK wait during a drive.
static constexpr uint32_t GPS_READY_MS = 3000;
// NMEA can start before UBX input is ready. Five attempts spaced 8 s after
// each failure put the last attempt at least 32 s after configuration starts.
static constexpr uint32_t GPS_CONFIG_RETRY_MS = 8000;
// 9600 baud, 8N1 = 960 bytes/s. A ~1 KB GSV burst alone takes ~1.1 s;
// allow 2 s for that backlog plus default NMEA, NAV-PVT (~100 B/s) and ACK.
// Do not resend while that window is open (bench backlog described in #177).
static constexpr uint32_t GPS_ACK_MS = 2000;
static constexpr uint8_t GPS_CONFIG_ATTEMPTS = 5;
static constexpr uint8_t GPS_COMMAND_SENDS = 3;
enum GpsConfigState { GPS_CONFIG_OFF, GPS_WAIT_READY, GPS_WAIT_ACK, GPS_RETRY, GPS_CONFIG_DONE };
struct GpsConfig {
    GpsConfigState state = GPS_CONFIG_OFF;
    uint32_t since = 0, started = 0;
    uint8_t attempts = 0, sends = 0, sendGeneration = 0;
    int8_t ack = -1;
    bool readyLogged = false, retryLogged = false;
};
static GpsConfig gGpsConfig;

// Demultiplex UBX before TinyGPSPlus. Both builds retain NAV-PVT and ACKs;
// the same bounded buffer also accommodates MON-RF for the antenna check.
struct GpsUbxRx {
    uint32_t pos = 0, since = 0;
    uint16_t len = 0;
    uint8_t cls = 0, id = 0, a = 0, b = 0;
    uint8_t configGeneration = 0;
    uint8_t payload[256] = {};
    bool checksumA = false;
};
static GpsUbxRx gGpsUbxRx;

// Coordinate-free subset of NAV-PVT (SPG 5.10, UBX-21035062 R03, 3.15.11).
// valid describes UTC, not speed quality: speed uses fixType/gnssFixOK/sAcc.
struct GpsNavPvt {
    bool seen = false;
    uint32_t receivedMs = 0, iTow = 0, hAccMm = 0, sAccMmps = 0;
    int32_t gSpeedMmps = 0;
    uint8_t valid = 0, fixType = 0, flags = 0, numSv = 0;
};
static GpsNavPvt gNavPvt;
static uint32_t gNavPvtWaitMs = 0;
static bool gSpeedFallback = false;
static bool gLatestSpeedTrusted = false;

// Announce demand BEFORE waiting: journal recovery checks it between VFS
// operations, then releases the mutex. Trip/upload callers keep their existing
// blocking lock semantics; the diagnostic consumer never waits for this lock.
static std::atomic<uint32_t> gFsDemand{0};
#define FS_LOCK()   do { gFsDemand.fetch_add(1); xSemaphoreTake(gFsMutex, portMAX_DELAY); } while (0)
#define FS_UNLOCK() do { xSemaphoreGive(gFsMutex); gFsDemand.fetch_sub(1); } while (0)

static constexpr uint8_t JOURNAL_SEAL_MAX_STALLS = 3;
static std::atomic<bool> gJournalSealRequested{false}, gJournalSealDone{false}, gJournalSealOk{false};
static std::atomic<uint8_t> gJournalSealStalls{0};
// Core 1 fills the immutable shutdown notice before publishing the seal request.
// Core 0 drains a queue slot, submits it once, then seals. Static task storage.
static diagnostics::EventInput gPowerOffEvent;
static std::atomic<bool> gPowerOffEventPending{false};
static std::atomic<bool> gPowerOffEventDropped{false};
static diagnostics::BatterySample gBootBattery;
static bool gJournalSealing = false; // core-0 only, while holding the mutex
static bool gJournalEnrolling = false; // core-0 only, while holding FS_LOCK for one-time enrollment
static bool gEventIoBudget = false; // core-0 only, cooperative VFS deadline
static uint32_t gEventIoStarted = 0;
static bool journalMayRun();
static bool sdJournalMayRun();
static bool sdJournalAvailable();
static JournalPlatformIo gSdJournalIo("/sd", &sdWriteFailureCount()), gFlashJournalIo("/littlefs");
static diagnostics::MountedJournalFs<JournalPlatformIo> gSdJournalFs(gSdJournalIo, gSdMounted, sdJournalMayRun, sdJournalAvailable);
static diagnostics::MountedJournalFs<JournalPlatformIo> gFlashJournalFs(gFlashJournalIo, gFlashMounted, journalMayRun);
// Static storage, never the 12 KiB network task stack.
static diagnostics::NvsRevisionState gRevisionState;
static diagnostics::EventLog gJournal(nullptr, nullptr, diagnostics::uploadJournalConfig(&gRevisionState));
static diagnostics::JournalBoot gJournalBoot;
static bool gJournalReady = false; // set once on core 1 before task creation
static bool gJournalStarted = false; // under FS_LOCK; core-0 consumer only
static bool gJournalBootReported = false;
// Single writer per array/builder. Only EventLog's try-lock crosses cores.
static diagnostics::RuntimeFaults::Condition gLoopConditions[] = {
    {diagnostics::Code::PMU_INIT_FAILED},
    {diagnostics::Code::PMU_PERIPHERAL_SETUP_FAILED},
    {diagnostics::Code::BATTERY_LOW},
    {diagnostics::Code::BATTERY_CRITICAL},
    {diagnostics::Code::CHARGE_HOT},
    {diagnostics::Code::CHARGE_COLD},
    {diagnostics::Code::CHARGE_TEMP_UNREADABLE},
    {diagnostics::Code::CHARGE_CONTROL_FAILED},
    {diagnostics::Code::GPS_NO_DATA},
    {diagnostics::Code::GPS_NO_FIX},
    {diagnostics::Code::GPS_TRIP_FIX_LOST},
    {diagnostics::Code::UTC_UNAVAILABLE},
    {diagnostics::Code::RTC_UNAVAILABLE},
    {diagnostics::Code::RTC_TIME_INVALID},
    {diagnostics::Code::GPS_ANTENNA_SUSPECT},
    {diagnostics::Code::SD_UNAVAILABLE},
    {diagnostics::Code::SD_FILESYSTEM_DAMAGED},
    {diagnostics::Code::LITTLEFS_UNAVAILABLE},
    {diagnostics::Code::NO_RECORDING_STORAGE},
    {diagnostics::Code::STORAGE_LOW},
    {diagnostics::Code::STORAGE_FULL},
    {diagnostics::Code::TRIP_WRITE_FAILED},
    {diagnostics::Code::EVENT_WRITE_FAILED},
    {diagnostics::Code::DISPLAY_UNAVAILABLE}
};
static diagnostics::RuntimeFaults::Condition gNetConditions[] = {
    {diagnostics::Code::NET_STACK_LOW},
    {diagnostics::Code::WIFI_JOIN_FAILED},
    {diagnostics::Code::UPLOAD_TRANSPORT_FAILED},
    {diagnostics::Code::UPLOAD_AUTH_FAILED},
    {diagnostics::Code::UPLOAD_TOO_LARGE},
    {diagnostics::Code::UPLOAD_INVALID},
    {diagnostics::Code::UPLOAD_CONFLICT},
    {diagnostics::Code::UPLOAD_SERVER_FAILED},
    {diagnostics::Code::UPLOAD_HTTP_OTHER}
};
static diagnostics::RuntimeFaults gLoopFaults(gJournal, gLoopConditions, sizeof(gLoopConditions) / sizeof(gLoopConditions[0]), reportMissingCondition);
static diagnostics::RuntimeFaults gNetFaults(gJournal, gNetConditions, sizeof(gNetConditions) / sizeof(gNetConditions[0]), reportMissingCondition);
static diagnostics::RuntimeFaults::Condition gEventConditions[] = {
    {diagnostics::Code::EVENT_WRITE_FAILED},
    {diagnostics::Code::UPLOAD_TRANSPORT_FAILED},
    {diagnostics::Code::UPLOAD_AUTH_FAILED},
    {diagnostics::Code::UPLOAD_TOO_LARGE},
    {diagnostics::Code::UPLOAD_INVALID},
    {diagnostics::Code::UPLOAD_CONFLICT},
    {diagnostics::Code::UPLOAD_SERVER_FAILED},
    {diagnostics::Code::UPLOAD_HTTP_OTHER},
    {diagnostics::Code::EVENT_ACK_INVALID}
};
static diagnostics::RuntimeFaults gEventFaults(gJournal, gEventConditions, sizeof(gEventConditions) / sizeof(gEventConditions[0]), reportMissingCondition);
static uint32_t gContactTick = 0;
static uint64_t gContactUptime = 0, gLastContact = 0;
static bool gContactKnown = false;
static uint32_t gGpsDiagStartMs = 0, gLastNmeaMs = 0, gIdleFixWaitMs = 0;
static uint32_t gStorageDiagMs = 0, gBatteryDiagMs = 0;
static bool gBatteryDiagChecked = false;
static bool gPmuPeripheralChecked = false;
static bool gPmuPeripheralWarning = false;
static uint8_t gJoinFailures = 0, gTransportFailures = 0;

struct TripRecovery {
    const char* reason = "read";
    bool repaired = false, pointsKnown = false;
    uint32_t points = 0;
};

// A single GPS fix, with monotonic receipt time and its own RMC UTC epoch.
struct Fix {
    double   lat, lon;
    float    speedMps, hdop;
    bool     hasUtc;
    bool     newSegment = false;  // travels with this fix through buffers
    bool     speedTrusted = true;
    bool     startTrusted = true; // stricter trip-start gate (IDLE / ARMING)
    bool     arrived = false;     // the car drove here with no good moving fix (#923)
    uint64_t utcMs;
    uint32_t monoMs;
};

// Ring buffer of fixes captured before UTC was available. One fix per
// 1 Hz epoch (see loop()), so this covers ~90 s -- a cold start. Once
// full, spill the oldest fix to flash without a time before adding more.
static constexpr size_t PENDING_CAPACITY = 90;
static Fix    gPend[PENDING_CAPACITY];
static size_t gPendHead = 0, gPendCount = 0;

// -----------------------------------------------------------------
// Trip FSM state
// -----------------------------------------------------------------
enum TripState { IDLE, ARMING, ACTIVE, COOLDOWN, FINALIZING };
static TripState gState = IDLE;
static uint32_t  gArmT0 = 0, gCoolT0 = 0, gTripT0 = 0;
static unsigned  gResumeFixes = 0;
static uint32_t  gLastResumeMs = 0;     // newest held fix that was moving or an away stop
static uint32_t  gFsCheckT0 = 0;        // last free-space check during a trip
static uint32_t  gFullWarnT0 = 0;       // last "storage full" log line
static bool      gFullWarned = false;
static uint32_t  gIdleSince = 0;        // last time we were NOT (on battery + IDLE)
static double    gTripMeters = 0;
static size_t    gTripBytes = 0;        // committed prologue + trackpoint bytes

// Fixes seen while ARMING, so the first ~10 s of a trip isn't lost.
// One fix per 1 Hz epoch makes a 10 s arm window 10-11 fixes; 16 slots is
// comfortable headroom. Ring: oldest overwritten on overflow.
static Fix    gArmBuf[16];
static size_t gArmHead = 0, gArmCount = 0;

// Hold a COOLDOWN confirmation run (moving fixes plus later stopped fixes in
// time order) and write it only on resume. Stopped runs collapse to their first
// and last fix (plus first/last HDOP <= 5.0 fix if an endpoint exceeds 5.0).
// On resume only the departure run is written (resumeDepartureStart()), so
// parked wander held earlier in the stop never reaches the GPX (#911).
// At 1 Hz, 320 slots cover the 300 s cooldown plus its 20 s resume grace; if a
// higher-rate receiver (>1 Hz) still fills the buffer, interior consecutive
// moving fixes are thinned by half (keeping endpoints and path shape), and as
// a last resort leading fixes drop up to the next moving fix so the server
// bridges from gLastFix without dropping distance. Overflow never writes to
// disk, so parked noise stays out of GPX and is discarded at deadline/power-off.
static Fix    gResumeBuf[RESUME_CAPACITY];
static size_t gResumeCount = 0;
// Where the car stopped: the fix that entered COOLDOWN, or the last written fix
// if that one was rejected. It doesn't follow parked wander; it only moves when
// the car is seen stopped RESUME_METERS away (#922).
static double gStopLat = 0, gStopLon = 0;
// Stopped fixes in the held run that count toward RESUME_STOP_FIXES, and when
// the first arrived. A held fix within RESUME_METERS of the anchor clears them.
static unsigned gAwayStops = 0;
static uint32_t gAwayStopT0 = 0;
static bool     gStopHeld = false; // a held fix shows the car stopped at the anchor
// A leg GPS missed (#923): the car was seen stopped at gLegLat/gLegLon, and the
// next good fix is stopped too, but somewhere else. The server counts nothing
// between two stopped points, so the leg is lost unless a point after it is
// marked `arrived`. gLegStops counts the fixes that can confirm it; a fix back
// within RESUME_METERS of the first stop ends it.
static bool     gLeg = false;
static double   gLegLat = 0, gLegLon = 0;
static unsigned gLegStops = 0;
static uint32_t gLegT0 = 0; // first fix at the new stop
static Fix      gLegStop;   // newest fix there that is in the file and can carry the mark; hasUtc: there is one

static uint64_t contactUptime() {
    uint32_t now = millis();
    gContactUptime += uint32_t(now - gContactTick); gContactTick = now;
    return gContactUptime;
}
static bool debugMode() { return gDebugMode.load(); }
static void reportMissingCondition(diagnostics::Code code) {
    if (!debugMode()) return; // do not consume the warning before debug is on
    // Sparse boot-local set, large enough for every named catalog code. Both
    // cores share it, including E4008's two owners; each code prints at most once.
    static std::atomic<uint32_t> reported[diagnostics::kCatalogSize]{};
    uint32_t value = uint32_t(code) + 1; // zero means unused
    for (auto& entry : reported) {
        uint32_t previous = 0;
        if (entry.compare_exchange_strong(previous, value, std::memory_order_relaxed)) {
            Serial.printf("Diagnostics: E%u condition missing from task table.\n", unsigned(code));
            return;
        }
        if (previous == value) return;
    }
}

static bool gLoopWatchdogArmed = false; // loop task only, never core 0
static uint32_t gLoopWatchdogTimeoutMs = 0;
static RTC_NOINIT_ATTR volatile startup_watchdog::Record gStartupWatchdogRecord;
static startup_watchdog::Policy gStartupWatchdog;
static void saveStartupWatchdog() {
    auto r = gStartupWatchdog.record();
    // Invalidate first, publish magic last. A reset during these stores
    // leaves either a complete record or invalid history, never a false latch.
    gStartupWatchdogRecord.magic = 0;
    gStartupWatchdogRecord.stage = r.stage;
    gStartupWatchdogRecord.hangs = r.hangs;
    gStartupWatchdogRecord.fallback = r.fallback;
    gStartupWatchdogRecord.checksum = r.checksum;
    gStartupWatchdogRecord.magic = r.magic;
}
static void armLoopWatchdog(uint32_t timeoutMs = LOOP_WDT_TIMEOUT_MS, bool reportError = true) {
    if (gLoopWatchdogArmed && gLoopWatchdogTimeoutMs == timeoutMs) return;
    uint32_t idleMask = 0;
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0
    idleMask |= 1U;
#endif
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1
    idleMask |= 2U;
#endif
    // Keep the core's idle-task subscriptions. The installed S3 core starts
    // TWDT at 5 s with panic enabled; explicitly retain panic (reset), not
    // just a warning, with the longer startup/runtime limits.
    // IDF 5.5.5 reconfigure stops/restarts the timer under its spinlock and
    // retains task subscriptions. Never unenroll at the startup hand-over.
    if (gLoopWatchdogArmed) feedLoopWDT(); // previous stage has returned
    const esp_task_wdt_config_t config = {timeoutMs, idleMask, true};
    esp_err_t error = esp_task_wdt_reconfigure(&config);
    if (error == ESP_ERR_INVALID_STATE) error = esp_task_wdt_init(&config);
    if (error == ESP_OK) {
        if (!gLoopWatchdogArmed) enableLoopWDT(); // core feeds before loop()
        if (esp_task_wdt_status(nullptr) == ESP_OK) {
            gLoopWatchdogArmed = true;
            gLoopWatchdogTimeoutMs = timeoutMs;
            feedLoopWDT();
            return;
        }
    }
    // Carry on without it. Recording trips matters more than the safety net,
    // and restarting here would loop forever if arming can never succeed.
    if (reportError) Serial.println("ERROR: loop watchdog could not be armed/configured; carrying on.");
}

static void feedLoopWatchdogProgress() {
    // Some file helpers are shared. Never feed or enroll the core-0 network
    // task, and never feed while waiting to acquire FS_LOCK or for another task.
    if (xPortGetCoreID() == 1 && gLoopWatchdogArmed) feedLoopWDT();
}

static void startupStage(startup_watchdog::Stage stage) {
    if (!gStartupWatchdog.active()) return; // runtime mounts are not startup
    feedLoopWatchdogProgress(); // only after the previous stage returned
    gStartupWatchdog.stage(stage);
    saveStartupWatchdog();
}
static void finishStartupWatchdog(bool clearHangs = true) {
    // Switch to the loop limit. If the early arm failed, this is one more
    // try; a second failure prints an error and logging carries on unwatched.
    armLoopWatchdog();
    if (clearHangs) gStartupWatchdog.complete();
    else gStartupWatchdog.stage(startup_watchdog::Stage::None);
    saveStartupWatchdog();
}
static void printStartupWatchdog() {
    using startup_watchdog::Stage;
    if (!gLoopWatchdogArmed) Serial.println("ERROR: startup watchdog could not be armed; startup is not watched.");
    if (gStartupWatchdog.hungStage() != Stage::None)
        Serial.printf("STARTUP WATCHDOG: previous hang in %s; consecutive startup hangs %lu.\n",
            startup_watchdog::stageText(gStartupWatchdog.hungStage()), (unsigned long)gStartupWatchdog.hangs());
    if (gStartupWatchdog.skipCard()) Serial.println(gStartupWatchdog.noStorage() ?
        "STARTUP WATCHDOG: skipping all storage and recovery probes until next power-on; no trip recording." :
        "STARTUP WATCHDOG: skipping card until next power-on; using internal flash for trips.");
}

static void serverContact() { gLastContact = contactUptime(); gContactKnown = true; }
static bool heartbeatDue() {
    return !gContactKnown || contactUptime() - gLastContact >= diagnostics::kHeartbeatMs;
}

static const char* tripBackend(fs::FS& storage) { return &storage == &SD ? "sd" : "littlefs"; }
static const char* tripMount(fs::FS& storage) { return &storage == &SD ? "/sd" : "/littlefs"; }
static const uint32_t* tripSdFailures(fs::FS& storage) {
    return &storage == &SD ? &sdWriteFailureCount() : nullptr;
}

static bool tripStoreAvailable(fs::FS& storage) {
    return &storage == &SD ? gSdMounted && !gSdUnavailable.load() : gFlashMounted && gFlashTripsReady;
}

static bool sdRecordingUnavailable() {
    return gSdUnavailable.load() || gSdWriteFailures >= SD_WRITE_FAILURE_LIMIT;
}

static bool tripRecordingAvailable(fs::FS& storage) {
    return tripStoreAvailable(storage) && (&storage != &SD || !sdRecordingUnavailable());
}

static void noteTripPieceWrite(fs::FS& storage, bool ok) {
    if (&storage != &SD || sdRecordingUnavailable()) return;
    if (ok) gSdWriteFailures = 0;
    else ++gSdWriteFailures;
}

static void tripWriteResult(fs::FS& storage, bool ok, const char* operation) {
    if (gJournalReady) gLoopFaults.event(diagnostics::Code::TRIP_WRITE_FAILED, millis()).enumeration("backend", tripBackend(storage))
        .enumeration("operation", operation).condition(!ok);
}

static void batteryCondition(diagnostics::Code code, bool active, uint32_t now) {
    gLoopFaults.event(code, now);
    unsigned mv = PMU.getBattVoltage();
    if (mv <= 6000) gLoopFaults.integer("battery_mv", mv);
    gLoopFaults.condition(active);
}

static void sdFatCondition(uint32_t now) {
    if (!gJournalReady || !gSdFatChecked) return;
    bool failed = gSdFatCheck != diagnostics::SdFatCheck::Passed;
    gLoopFaults.event(diagnostics::Code::SD_FILESYSTEM_DAMAGED, now);
    if (failed) gLoopFaults.enumeration("reason", diagnostics::sdFatReason(gSdFatCheck));
    gLoopFaults.condition(failed);
}

static void pmuPeripheralCondition(uint32_t now) {
    if (!gJournalReady || !gPmuPeripheralChecked) return;
    gLoopFaults.event(diagnostics::Code::PMU_PERIPHERAL_SETUP_FAILED, now).condition(gPmuPeripheralWarning);
}

static void storageConditions(uint64_t freeB, uint32_t now) {
    if (!gJournalReady) return;
    gLoopFaults.event(diagnostics::Code::SD_UNAVAILABLE, now).condition(!gSdMounted || sdRecordingUnavailable());
    bool available = tripRecordingAvailable(*gTripFS);
    // E4003 means nothing can record. A trip still open on a failed card ends
    // with E4006, and fsFreeBytes() moves the next trip to healthy flash.
    bool flashFallback = gTripFS == &SD && tripRecordingAvailable(LittleFS);
    gLoopFaults.event(diagnostics::Code::NO_RECORDING_STORAGE, now).condition(!available && !flashFallback);
    gLoopFaults.event(diagnostics::Code::STORAGE_LOW, now).enumeration("backend", tripBackend(*gTripFS));
    if (available) gLoopFaults.integer("free_bytes", freeB);
    gLoopFaults.condition(available && freeB < FS_START_FREE);
    gLoopFaults.event(diagnostics::Code::STORAGE_FULL, now).enumeration("backend", tripBackend(*gTripFS));
    if (available) gLoopFaults.integer("free_bytes", freeB);
    gLoopFaults.condition(available && freeB < FS_STOP_FREE);
}

static bool journalMayRun() {
    if (gJournalEnrolling) return true;
    return gFsDemand.load() == 0 && (gJournalSealing || !gNetHold.load()) &&
           (!gEventIoBudget || (!gNetAbort.load() && uint32_t(millis() - gEventIoStarted) < diagnostics::kDrainMs));
}

static bool sdJournalMayRun() {
    return !gSdUnavailable.load() && journalMayRun();
}
static bool sdJournalAvailable() {
    return tripStoreAvailable(SD);
}

static void journalStorageFaults() {
    // Consumer only, never called by fail() or submit(). Normal boots use core
    // 0's existing builder; degraded boots have only the core-1 loop consumer.
    auto fault = gJournal.storageFault();
    if (!fault.observed) return;
    auto& faults = gDegraded.mode() == startup::Mode::Normal ? gEventFaults : gLoopFaults;
    faults.event(diagnostics::Code::EVENT_WRITE_FAILED, millis()).enumeration("operation", fault.operation)
        .enumeration("backend", fault.backend == diagnostics::EventLog::Backend::Sd ? "sd" : "littlefs")
        .condition(fault.active);
}

static void serviceJournal() {
    if (!gJournalReady) return;
    bool sealing = gJournalSealRequested.load() && !gJournalSealDone.load();
    if ((!sealing && !journalMayRun()) || xSemaphoreTake(gFsMutex, 0) != pdPASS) return;
    gJournalSealing = sealing;
    if (!journalMayRun()) { gJournalSealing = false; xSemaphoreGive(gFsMutex); return; }
    if (!gJournalStarted) {
        uint32_t cluster = tripStoreAvailable(SD) ? diagnostics::journalSdCluster(SD, journalMayRun) : 0;
        // A trip arriving during geometry probing gets the lock next. Retry
        // initialization later instead of permanently disabling a healthy SD.
        if (!journalMayRun()) { gJournalSealing = false; xSemaphoreGive(gFsMutex); return; }
        gJournal.setSdAllocationUnit(cluster);
        gJournalStarted = true;
    }
    size_t queuedBeforeService = sealing ? gJournal.stats().queued : 0;
    // Boot recovery and later maintenance each service exactly one record.
    gJournal.service(1);
    size_t queuedAfterService = sealing ? gJournal.stats().queued : 0;
    journalStorageFaults();
    if (debugMode() && !gJournalBootReported) {
        auto backlog = gJournal.backlog();
        backlog.complete = backlog.complete && journalMayRun();
        auto stats = gJournal.stats();
        const char* backend = stats.backend == diagnostics::EventLog::Backend::Sd ? "sd" :
                              stats.backend == diagnostics::EventLog::Backend::LittleFs ? "littlefs" : "ram";
        Serial.printf("Journal: %s, %llu unacknowledged records, %u segments%s; boot counter %s; invalid submits %lu.\n",
                      backend, (unsigned long long)backlog.records, (unsigned)backlog.segments,
                      backlog.complete ? "" : " (inventory incomplete)",
                      gJournalBoot.counterPersisted ? "persisted" : "unavailable",
                      (unsigned long)stats.invalidSubmits);
        gJournalBootReported = true;
    }
    if (sealing && gPowerOffEventPending.load()) {
        auto result = gJournal.submit(gPowerOffEvent);
        if (result != diagnostics::EventLog::Submit::Busy) {
            gPowerOffEventPending.store(false);
            if (result != diagnostics::EventLog::Submit::Accepted) gPowerOffEventDropped.store(true);
        }
        // Only try-lock contention retries; a queue still full after the drain
        // step above counts one drop and proceeds to seal() instead of stalling
        // shutdown for the full 15 s (#803). Never submit a second accepted notice.
    }
    if (sealing && !gPowerOffEventPending.load()) {
        size_t queuedBeforeSeal = gJournal.stats().queued;
        bool sealed = gJournal.seal();
        size_t queuedAfterSeal = gJournal.stats().queued;
        journalStorageFaults();
        bool hasStore = tripStoreAvailable(SD) || gFlashMounted;
        size_t queued = gJournal.stats().queued;
        bool complete = sealed && queued == 0;
        bool progress = sealed || queuedAfterService < queuedBeforeService ||
                        queuedAfterSeal < queuedBeforeSeal;
        gJournalSealOk.store(complete && !gPowerOffEventDropped.load());
        // Retry transient failures while mounted media makes progress, stopping
        // after JOURNAL_SEAL_MAX_STALLS consecutive stalled attempts so full or
        // persistently broken media cannot stall shutdown for 15 s (#803/#811).
        if (complete || !hasStore) {
            gJournalSealStalls.store(0);
            gJournalSealDone.store(true);
        } else if (progress) {
            gJournalSealStalls.store(0);
        } else {
            uint8_t stalls = gJournalSealStalls.load();
            if (stalls < JOURNAL_SEAL_MAX_STALLS) ++stalls;
            gJournalSealStalls.store(stalls);
            if (stalls >= JOURNAL_SEAL_MAX_STALLS) gJournalSealDone.store(true);
        }
    }
    gJournalSealing = false;
    xSemaphoreGive(gFsMutex);
}

static void serviceGpsSpeedFallback() {
    // NAV-PVT is not expected until boot configuration finishes (or gives up).
    if (gGpsConfig.state != GPS_CONFIG_DONE) return;
    bool fallback = uint32_t(millis() - (gNavPvt.seen ? gNavPvt.receivedMs : gNavPvtWaitMs)) >
                    NAV_PVT_FALLBACK_MS;
    if (fallback != gSpeedFallback) {
        Serial.println(fallback ?
            "WARNING: GPS NAV-PVT unavailable for 10 s -- trusting RMC speed (fallback)." :
            "GPS NAV-PVT returned -- speed accuracy gating restored.");
        gSpeedFallback = fallback;
    }
}

static bool gpsSpeedTrusted(bool starting) {
    if (gSpeedFallback) return true;
    float limit = starting ? SPEED_ACC_ARM_MPS : SPEED_ACC_TRIP_MPS;
    float hAccLimit = starting ? HACC_ARM_M : HACC_TRIP_M;
    return gNavPvt.seen && uint32_t(millis() - gNavPvt.receivedMs) <= NAV_PVT_FRESH_MS &&
           (gNavPvt.flags & 1) && (gNavPvt.fixType == 3 || gNavPvt.fixType == 4) &&
           gNavPvt.sAccMmps <= limit * 1000.0f && gNavPvt.hAccMm <= hAccLimit * 1000.0f;
}

static void armBufReset() { gArmHead = gArmCount = 0; }
static void legReset() { gLeg = false; gLegStops = 0; gLegStop.hasUtc = false; }
static void resumeBufReset() { gResumeCount = 0; gAwayStops = 0; gStopHeld = false; legReset(); }

static uint64_t fixGapMs(const Fix& prev, const Fix& cur) {
    return cur.hasUtc && prev.hasUtc ?
        cur.utcMs - prev.utcMs : uint32_t(cur.monoMs - prev.monoMs);
}

static void armBufPush(const Fix& fx) {
    gArmBuf[(gArmHead + gArmCount) % 16] = fx;
    if (gArmCount < 16) gArmCount++;
    else gArmHead = (gArmHead + 1) % 16;
}
static char      gTripPath[48] = {0};   // active file, "" when none
static bool      gTripWriteFailed = false;  // a write to gTripPath didn't land
static bool      gHaveLastFix = false;
static Fix       gLastFix;
static bool      gDistanceContinuous = true; // never bridge across a rejected point
// Every valid RMC, including rejected speed: separate from last accepted point.
static uint32_t  gLastFixMonoMs = 0;

// Keep scalar history current even with debug off, so runtime entry cannot
// show stale WiFi/upload state. Expensive scans and serial output stay gated.
static void debugWifi(DebugWifi wifi) {
    portENTER_CRITICAL(&gDebugNetMux);
    gDebugNet.wifi = wifi;
    portEXIT_CRITICAL(&gDebugNetMux);
}

static void debugUpload(int code) {
    uint32_t now = millis();
    portENTER_CRITICAL(&gDebugNetMux);
    gDebugNet.uploadCode = code ? code : -1;
    gDebugNet.uploadMs = now;
    portEXIT_CRITICAL(&gDebugNetMux);
}

// =================================================================
// Time helpers
// =================================================================
static uint64_t nowEpochMs() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}

static void stampDiagnosticTime(diagnostics::EventInput& event) {
    uint32_t now = millis();
    event.uptimeMs = now;
    bool trusted = gClockSet.load();
    gDiagnosticClock.fill(event, now, trusted, trusted ? nowEpochMs() : 0);
}

// Core 1 only. Both cores' event builders read atomic publications, with no I2C.
static void rtcConditions() {
    if (!gJournalReady || !gRtc.begun()) return;
    gLoopFaults.event(diagnostics::Code::RTC_UNAVAILABLE, millis()).condition(gRtc.unavailable());
    bool invalid = gRtc.invalid();
    gLoopFaults.event(diagnostics::Code::RTC_TIME_INVALID, millis());
    if (invalid) gLoopFaults.enumeration("reason", diagnostics::rtc::reason(gRtc.invalidReason()));
    gLoopFaults.condition(invalid);
}

static void serviceRtc() {
    if (xPortGetCoreID() != 1) return;
    gDiagnosticClock.tick(millis());
    gRtc.service(Wire1, gDiagnosticClock, gClockSet.load(), nowEpochMs(), gDiagnosticClock.latestSource());
    rtcConditions();
}

// ISO 8601 UTC: whole seconds stay compact; retain nonzero milliseconds.
static void isoFromEpochMs(uint64_t ms, char* out, size_t n) {
    time_t secs = (time_t)(ms / 1000);
    struct tm tmv;
    gmtime_r(&secs, &tmv);
    char seconds[20];
    if (strftime(seconds, sizeof(seconds), "%Y-%m-%dT%H:%M:%S", &tmv) == 0) {
        if (n) out[0] = 0;
        return;
    }
    unsigned fraction = ms % 1000;
    int written = fraction ? snprintf(out, n, "%s.%03uZ", seconds, fraction) :
                             snprintf(out, n, "%sZ", seconds);
    if (n && (written < 0 || size_t(written) >= n)) out[0] = 0;
}

// Validate the raw fields because TinyGPSPlus retains parsed values for empty
// RMC fields while still marking them newly committed.
static bool validRmcClockFields(TinyGPSCustom& time, TinyGPSCustom& date) {
    bool updated = time.isUpdated() && date.isUpdated();
    const char* rawTime = time.value();
    const char* rawDate = date.value();
    if (!updated || strlen(rawTime) < 6 || strlen(rawDate) != 6) return false;
    for (unsigned i = 0; i < 6; ++i) {
        if (rawTime[i] < '0' || rawTime[i] > '9' ||
            rawDate[i] < '0' || rawDate[i] > '9') return false;
    }
    if (rawTime[6] == 0) return true;
    if (rawTime[6] != '.' || rawTime[7] == 0) return false;
    for (const char* p = rawTime + 7; *p; ++p)
        if (*p < '0' || *p > '9') return false;
    return true;
}

// Called at each checksum-valid sentence, before another sentence can mix a
// new GGA time with an older RMC date (especially at midnight). Reading year()
// consumes date.isUpdated(), even while correction is rate limited.
// Also capture this sentence's epoch before the rate-limited clock sync
// consumes date/time's updated flags. Never add receipt age to a trackpoint.
static void setClockFromGps(uint64_t* rmcUtcMs = nullptr) {
    if (rmcUtcMs) *rmcUtcMs = 0;
    if (!gps.date.isUpdated()) return;
    // TinyGPSPlus renews cached date/time even when an RMC field is empty.
    // Check the sentence's raw fields before trusting its parsed values.
    bool rawGN = validRmcClockFields(gRmcTimeGN, gRmcDateGN);
    bool rawGP = validRmcClockFields(gRmcTimeGP, gRmcDateGP);
    bool fresh = (rawGN || rawGP) && gps.date.isValid() && gps.time.isValid() &&
                 gps.time.isUpdated() && gps.date.age() < 2000 && gps.time.age() < 2000;
    struct tm tmv = {};
    tmv.tm_year = gps.date.year() - 1900;
    tmv.tm_mon  = gps.date.month() - 1;
    tmv.tm_mday = gps.date.day();
    tmv.tm_hour = gps.time.hour();
    tmv.tm_min  = gps.time.minute();
    tmv.tm_sec  = gps.time.second();
    unsigned rmcFractionMs = gps.time.centisecond() * 10;
    unsigned subsecondMs = rmcFractionMs + gps.time.age();
    if (!fresh || !gps_utc::validRmcCalendar(tmv)) return;
    const int64_t t = gps_utc::timegmUtc(tmv);
    if (rmcUtcMs) *rmcUtcMs = uint64_t(t) * 1000 + rmcFractionMs;
    uint32_t now = millis();
    if (gGpsClockSet && now - gLastGpsSyncMs < GPS_CLOCK_SYNC_MS) return;
    struct timeval tv = { .tv_sec = t + subsecondMs / 1000,
                          .tv_usec = (long)(subsecondMs % 1000) * 1000 };
    if (settimeofday(&tv, nullptr) != 0) return;
    gDiagnosticClock.trusted(diagnostics::EventTimeSource::Gps, now);
    gClockSet.store(true);
    bool firstSync = !gGpsClockSet;
    gGpsClockSet = true;
    gLastGpsSyncMs = now;
    if (firstSync || debugMode()) Serial.printf("System clock set from GPS UTC.\n");
}

static double haversineM(double la1, double lo1, double la2, double lo2) {
    const double R = 6371000.0;
    double p1 = radians(la1), p2 = radians(la2);
    double dphi = radians(la2 - la1), dlmb = radians(lo2 - lo1);
    double a = sin(dphi / 2) * sin(dphi / 2) +
               cos(p1) * cos(p2) * sin(dlmb / 2) * sin(dlmb / 2);
    return 2 * R * asin(sqrt(a));
}

// =================================================================
// GPX file writing (all callers must already hold the FS mutex, or be
// in setup() before the network task starts)
// =================================================================
// GPX 1.0, not 1.1: 1.0 allows <speed> (m/s) and <hdop> directly on a
// trkpt, where 1.1 needs ~95 bytes of Garmin extension wrapper per point
// for the speed alone. Flash is the binding limit (audit F1), and the
// ingest server reads either version.
static const char* GPX_PROLOGUE =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<gpx version=\"1.0\" creator=\"TBeamMileage/1.1\""
    " xmlns=\"http://www.topografix.com/GPX/1/0\">\n"
    "<trk><name>Trip</name><trkseg>\n";

static const char GPX_EPILOGUE[] = "</trkseg></trk></gpx>\n";

// Choose a unique local filename for a new trip using a persistent
// counter. The server renames trips by their GPX timestamps on receipt,
// so the local name only needs to be unique on the device.
static void makeTripPath(char* out, size_t n) {
    fs::FS& storage = *gTripFS;
    uint32_t c = prefs.getUInt("tripno", 0);
    // NVS may be reset independently of LittleFS, or its last counter write
    // may have failed. Never reuse a queued trip's path. The
    // caller holds the FS mutex while selecting and creating this path.
    do {
        ++c;
        snprintf(out, n, "%s/t%06u.gpx", TRIP_DIR, (unsigned)c);
    } while (storage.exists(out) ||
             storage.exists((String(out) + ".bad").c_str()) ||
             storage.exists((String(out) + ".fix").c_str()));
    prefs.putUInt("tripno", c);
}

// One trkpt per line. Closing each point on its own line means a power
// cut leaves at most a single truncated final line, which the boot-time
// fsck trims cleanly. The line is formatted whole and queued as a single
// write so the caller's commit() can tell whether it landed.
//
// ~118 bytes a point (was 281). Kept: position (6 decimals ~ 11 cm, far
// below GPS error), time, speed (the Doppler speed the server needs to
// tell driving from stationary jitter) and HDOP (the only per-point
// quality signal, for filtering bad fixes). Dropped: elevation, course and
// satellite count, which nothing reads. Element order follows the GPX 1.0
// schema (time, speed, type, hdop).
//
// <type>arrived</type> is on almost no points. It tells the server that the car
// drove here from the last point it counted, though no good fix shows it
// moving, so the straight line between them counts (#923). Servers older than
// v1.36 ignore it.
static void appendTrkpt(FileWriter& w, const Fix& fx) {
    char timeEl[40] = "";
    if (fx.hasUtc) {
        char iso[25];
        isoFromEpochMs(fx.utcMs, iso, sizeof(iso));
        snprintf(timeEl, sizeof(timeEl), "<time>%s</time>", iso);
    }

    char line[TRKPT_LINE_BYTES]; // ~150 max for sane values; headroom for garbage floats
    int n = snprintf(line, sizeof(line),
        "%s<trkpt lat=\"%.6f\" lon=\"%.6f\">%s"
        "<speed>%.2f</speed>%s<hdop>%.1f</hdop></trkpt>\n",
        fx.newSegment ? "</trkseg><trkseg>\n" : "",
        fx.lat, fx.lon, timeEl, fx.speedMps,
        fx.arrived ? "<type>arrived</type>" : "", fx.hdop);
    if (n <= 0 || n >= (int)sizeof(line)) { w.ok = false; return; }

    w.put(line, n);
}

// =================================================================
// Pending ring buffer (pre-UTC fixes)
// =================================================================
static void pushPending(const Fix& fx) {
    // Callers make room first; an active trip must never overwrite fixes.
    gPend[(gPendHead + gPendCount) % PENDING_CAPACITY] = fx;
    gPendCount++;
}

// Write buffered fixes in order, preserving their original timing status.
// A missing/invalid RMC epoch stays untimed even after GPS or NTP sets the
// system clock: receipt delays cannot reconstruct the position's epoch.
static void flushPending(FileWriter& w) {
    for (size_t i = 0; i < gPendCount; ++i) {
        const Fix& p = gPend[(gPendHead + i) % PENDING_CAPACITY];
        appendTrkpt(w, p);
    }
    gPendCount = gPendHead = 0;
}

// =================================================================
// Trip lifecycle
// =================================================================
// Reserve the pending tail, one more point (including a segment break),
// and the closing tags. A point is at most 255 bytes, including fractional
// UTC. Checking after each fix leaves the complete file below 8 MiB, or tens of
// kB over if the split had to wait for a leg GPS missed (#923).
static bool tripShouldSplit(size_t bytes, size_t pendingCount) {
    return bytes + (pendingCount + 1) * (TRKPT_LINE_BYTES - 1) +
           strlen(GPX_EPILOGUE) >= TRIP_SPLIT_BYTES;
}

// Only called before workers start or with FS_LOCK held. SD capacity must
// stay 64 bit: size_t on the ESP32 cannot represent a 32 GB card.
static uint64_t storageFreeBytes(fs::FS& storage) {
    if (!tripStoreAvailable(storage)) return 0;
    uint64_t total = &storage == &SD ? SD.totalBytes() : LittleFS.totalBytes();
    // ESP32 Arduino 3.3.x SD.cpp returns 0 when f_getfree fails; cardType()
    // only returns the cached mount-time type. A full readable card still
    // has nonzero total capacity. Never turn a failed query into "full".
    if (&storage == &SD && total == 0) { gSdUnavailable.store(true); return 0; }
    uint64_t used = &storage == &SD ? SD.usedBytes() : LittleFS.usedBytes();
    uint64_t free = used < total ? total - used : 0;
    if (&storage == &LittleFS)
        free = diagnostics::tripFreeWithJournal(free, gFlashJournalFs.allocatedBytes(4096));
    return free;
}

// Takes the FS lock; callers must not hold it.
static uint64_t fsFreeBytes() {
    FS_LOCK();
    uint64_t free = tripRecordingAvailable(*gTripFS) ? storageFreeBytes(*gTripFS) : 0;
    if (gTripFS == &SD && sdRecordingUnavailable() && !gTripPath[0] && tripStoreAvailable(LittleFS)) {
        gTripFS = &LittleFS;
        free = storageFreeBytes(LittleFS);
        Serial.println("SD unavailable -- new trips use the internal flash queue until reboot.");
    }
    FS_UNLOCK();
    return free;
}

// True if there's room to start a trip. Logs (at most once a minute while
// driving) when there isn't, since otherwise the miles vanish silently.
static bool roomForNewTrip(uint32_t now) {
    uint64_t freeB = fsFreeBytes();
    storageConditions(freeB, now);
    if (freeB >= FS_START_FREE) return true;
    if (!gFullWarned || now - gFullWarnT0 >= 60000) {
        if (!tripRecordingAvailable(*gTripFS))
            Serial.println("ERROR: trip storage unavailable -- NOT recording. Reboot with working storage.");
        else Serial.printf("ERROR: trip storage full (%llu bytes free) -- NOT recording. "
                      "Upload at home to free space.\n", (unsigned long long)freeB);
        gFullWarned = true;
        gFullWarnT0 = now;
    }
    return false;
}

// Periodic check during a trip: true once free space is below the stop
// reserve, at which point the trip is ended while it can still be closed.
static bool tripStorageLow(uint32_t now) {
    if (now - gFsCheckT0 < FS_CHECK_MS) return false;
    gFsCheckT0 = now;
    uint64_t freeB = fsFreeBytes();
    storageConditions(freeB, now);
    if (!tripStoreAvailable(*gTripFS)) return false; // E4006 owns failed trip writes
    if (freeB >= FS_STOP_FREE) return false;
    Serial.printf("ERROR: trip storage nearly full (%llu bytes free) -- ending trip.\n",
                  (unsigned long long)freeB);
    return true;
}

static bool repairIfNeeded(fs::FS& storage, const char* path, bool bounded = false);

// A failed start leaves no active trip. Recover complete opening points, or
// leave uncertain bytes for boot repair. The caller must then stay IDLE.
static bool beginTrip(const Fix& fx) {
    fs::FS& storage = *gTripFS;
    gTripMeters = 0;
    gTripBytes = 0;
    gTripWriteFailed = false;
    gTripT0 = gArmCount ? gArmBuf[gArmHead].monoMs : fx.monoMs;

    FS_LOCK();
    makeTripPath(gTripPath, sizeof(gTripPath));
    bool ok = false;
    FileWriter w(tripMount(storage), gTripPath, /*create=*/true, tripSdFailures(storage));
    const bool created = bool(w);
    const char* operation = created ? "write" : "open";
    if (created) {
        w.put(GPX_PROLOGUE);
        // Write the fixes captured during ARMING (includes the current
        // fix, pushed by the FSM before calling us) so the first ~10 s
        // of the drive is in the file. Fixes without RMC UTC go to the
        // pending buffer and retain their untimed status when flushed.
        for (size_t i = 0; i < gArmCount; ++i) {
            const Fix& p = gArmBuf[(gArmHead + i) % 16];
            if (p.hasUtc) {
                // Keep file order chronological: if UTC arrived mid-arm,
                // flush the pre-UTC prefix before the first UTC point.
                if (gPendCount > 0) flushPending(w);
                appendTrkpt(w, p);
            } else {
                pushPending(p);
            }
        }
        ok = w.commit();
        if (ok) gTripBytes = w.queued;
    }
    tripWriteResult(storage, ok, operation);
    if (!ok) {
        if (created && repairIfNeeded(storage, gTripPath, /*bounded=*/true))
            gNetRetryNow.store(true);
        noteTripPieceWrite(storage, false);
        Serial.printf("ERROR: could not create trip file %s -- not recording.\n",
                      gTripPath);
        gTripPath[0] = 0;
    }
    FS_UNLOCK();

    if (!ok) {
        gPendCount = gPendHead = 0;
        armBufReset();
        return false;
    }

    // Count the distance covered while ARMING into the trip total.
    for (size_t i = 0; i < gArmCount; ++i) {
        const Fix& b = gArmBuf[(gArmHead + i) % 16];
        if (i > 0) {
            const Fix& a = gArmBuf[(gArmHead + i - 1) % 16];
            gTripMeters += haversineM(a.lat, a.lon, b.lat, b.lon);
        }
    }
    armBufReset();
    resumeBufReset();
    gCoolT0 = fx.monoMs;
    gFsCheckT0 = fx.monoMs;
    gFullWarned = false;
    Serial.printf("Trip started: %s\n", gTripPath);
    return true;
}

// Append a point to the active trip, buffering instead if UTC isn't
// available yet. If the buffer is full, commit its oldest point untimed
// before accepting this one. A timed RMC flushes the buffered untimed tail
// first; points without their own RMC epoch always stay untimed.
// Returns false if the write didn't reach flash; the caller must end the
// trip, since a partial line may now sit at the tail of the file.
static bool writeOrBufferTrkpt(const Fix& fx) {
    fs::FS& storage = *gTripFS;
    if (gTripPath[0] == 0) return true;
    if (!fx.hasUtc && gPendCount < PENDING_CAPACITY && tripStoreAvailable(storage)) {
        pushPending(fx);
        return true;
    }
    FS_LOCK();
    bool ok = false;
    const char* operation = "open";
    if (tripStoreAvailable(storage)) {
        FileWriter w(tripMount(storage), gTripPath, /*create=*/false, tripSdFailures(storage));
        if (w) {
            operation = "write";
            if (w.ok) {
                if (!fx.hasUtc) {
                    appendTrkpt(w, gPend[gPendHead]);
                } else {
                    if (gPendCount > 0) flushPending(w);
                    appendTrkpt(w, fx);
                }
            }
            ok = w.commit();
            if (ok) gTripBytes += w.queued;
        }
    }
    FS_UNLOCK();

    tripWriteResult(storage, ok, operation);
    if (ok && !fx.hasUtc) {
        gPendHead = (gPendHead + 1) % PENDING_CAPACITY;
        gPendCount--;
        pushPending(fx);
    }
    if (!ok) {
        Serial.printf("ERROR: write to %s failed -- ending trip.\n", gTripPath);
        gTripWriteFailed = true;
    }
    return ok;
}

// Close out the active trip, including short trips.
// A size split keeps FINALIZING until its next piece has a valid prologue.
static void endTrip(TripState nextState = IDLE) {
    fs::FS& storage = *gTripFS;
    if (gTripPath[0] == 0) { resumeBufReset(); gResumeFixes = 0; gState = nextState; return; }

    FS_LOCK();
    bool ok = false;
    if (!gTripWriteFailed && tripStoreAvailable(storage)) {
        FileWriter w(tripMount(storage), gTripPath, /*create=*/false, tripSdFailures(storage));
        if (w.ok) {
            // Flush any still-buffered (never-got-UTC) points before
            // closing, so a trip that never got UTC isn't lost. They're
            // written without times regardless of the system clock.
            if (gPendCount > 0) flushPending(w);
            w.put(GPX_EPILOGUE);
        }
        ok = w.commit();
        tripWriteResult(storage, ok, "close");
    }
    const bool cleanClose = ok;
    // A failed write may have left a partial line at the tail. Don't
    // append after it: trim back to the last complete point and close
    // the document there. Bound the tail scan on this GPS-reading core;
    // a longer damaged tail or a storage error waits for boot-time fsck.
    if (!ok && tripStoreAvailable(storage)) {
        ok = repairIfNeeded(storage, gTripPath, /*bounded=*/true);
        tripWriteResult(storage, ok, "close");
    }
    if (!tripStoreAvailable(storage)) tripWriteResult(storage, false, "close");
    noteTripPieceWrite(storage, cleanClose);

    if (ok) {
        Serial.printf("Trip finalized: %s (%.2f mi)\n",
                      gTripPath, gTripMeters / 1609.344);
    } else {
        Serial.printf("ERROR: could not finalize %s -- left for boot-time repair.\n",
                      gTripPath);
    }
    gTripPath[0] = 0;
    FS_UNLOCK();

    gPendCount = gPendHead = 0;
    resumeBufReset();
    gResumeFixes = 0;
    gTripWriteFailed = false;
    gState = nextState;
    if (nextState == IDLE) gDisplayTripFinalized = true;
    gNetRetryNow.store(true);   // after the file is closed and no longer active
}

// Close the current trip piece and start the next without re-arming, sharing
// `boundary` so the join loses neither a point nor a distance step.
static bool splitTrip(const Fix& boundary, TripState resumeState, uint32_t coolT0) {
    Serial.printf("Trip split at %u bytes: %s\n", (unsigned)gTripBytes, gTripPath);
    fs::FS* pieceStore = gTripFS;
    endTrip(FINALIZING);
    Fix first = boundary;
    first.newSegment = false;
    first.arrived = false; // the leg is in the piece just closed
    armBufReset();
    armBufPush(first);
    if ((gTripFS != &SD || !sdRecordingUnavailable()) &&
        roomForNewTrip(boundary.monoMs) && gTripFS == pieceStore && beginTrip(first)) {
        gState = resumeState;
        if (resumeState == COOLDOWN) gCoolT0 = coolT0;
        return true;
    }
    gState = IDLE;
    armBufReset();
    gPendCount = gPendHead = 0;
    return false;
}

// Collapse a trailing run of 2+ stopped fixes plus `held` (stopped) so only the
// run's first fix, newest fix (`held`), and (when an endpoint has HDOP > 5.0)
// the first/last HDOP <= 5.0 fix are retained. Server distance only counts steps
// with a moving end and skips HDOP > 5.0, so interior stopped fixes add nothing.
static bool resumeBufAppendStopped(Fix& held) {
    size_t runStart = gResumeCount;
    while (runStart > 0 && gResumeBuf[runStart - 1].speedMps <= END_MPS) --runStart;
    if (gResumeCount - runStart < 2) return false;

    const size_t first = runStart;
    size_t firstGood = first;
    if (gResumeBuf[first].hdop > RESUME_COMPACT_MAX_HDOP) {
        for (size_t k = first + 1; k < gResumeCount; ++k) {
            if (gResumeBuf[k].hdop <= RESUME_COMPACT_MAX_HDOP) { firstGood = k; break; }
        }
    }
    size_t lastGood = gResumeCount; // sentinel: unused when held.hdop <= MAX_HDOP
    if (held.hdop > RESUME_COMPACT_MAX_HDOP) {
        for (size_t k = gResumeCount; k-- > first;) {
            if (gResumeBuf[k].hdop <= RESUME_COMPACT_MAX_HDOP) { lastGood = k; break; }
        }
    }

    size_t write = first;
    bool carrySeg = false;
    for (size_t k = first; k < gResumeCount; ++k) {
        if (k == first || k == firstGood || k == lastGood) {
            Fix kept = gResumeBuf[k];
            kept.newSegment = kept.newSegment || carrySeg;
            carrySeg = false;
            gResumeBuf[write++] = kept;
        } else {
            carrySeg = carrySeg || gResumeBuf[k].newSegment;
        }
    }
    held.newSegment = held.newSegment || carrySeg;
    if (write < RESUME_CAPACITY) {
        gResumeBuf[write++] = held;
        gResumeCount = write;
        return true;
    }
    gResumeCount = write;
    return false;
}

// Halve runs of 3+ consecutive moving fixes in gResumeBuf, keeping both
// endpoints of every run and propagating segment-break flags. Only reached if
// a >1 Hz receiver fills all RESUME_CAPACITY slots before the 5-minute deadline.
static void resumeBufThinMoving() {
    size_t write = 0;
    size_t i = 0;
    while (i < gResumeCount) {
        if (gResumeBuf[i].speedMps <= END_MPS) {
            gResumeBuf[write++] = gResumeBuf[i++];
            continue;
        }
        size_t j = i;
        while (j < gResumeCount && gResumeBuf[j].speedMps > END_MPS) ++j;
        if (j - i <= 2) {
            while (i < j) gResumeBuf[write++] = gResumeBuf[i++];
            continue;
        }
        const size_t first = i;
        const size_t last = j - 1;
        bool carrySeg = false;
        for (size_t k = first; k <= last; ++k) {
            if (k == first || k == last || ((k - first) % 2 == 0)) {
                Fix kept = gResumeBuf[k];
                kept.newSegment = kept.newSegment || carrySeg;
                carrySeg = false;
                gResumeBuf[write++] = kept;
            } else {
                carrySeg = carrySeg || gResumeBuf[k].newSegment;
            }
        }
        i = j;
    }
    gResumeCount = write;
}

static void resumeBufPush(const Fix& fx) {
    Fix held = fx;
    if (gResumeCount > 0)
        held.newSegment = fixGapMs(gResumeBuf[gResumeCount - 1], held) > SEG_GAP_MS;
    if (held.speedMps <= END_MPS && resumeBufAppendStopped(held)) return;

    if (gResumeCount == RESUME_CAPACITY) {
        resumeBufThinMoving();
    }
    if (gResumeCount == RESUME_CAPACITY) {
        // Last resort (only reachable at >1 Hz with >160 alternating 1-2-fix
        // creeps and stops inside 30 m): evict from the front up to the next
        // moving fix so gLastFix -> gResumeBuf[0] still has a moving end and
        // the server bridges the distance instead of dropping it.
        size_t drop = 1;
        while (drop < gResumeCount && gResumeBuf[drop].speedMps <= END_MPS) ++drop;
        const size_t keep = gResumeCount - drop;
        if (keep > 0) {
            memmove(gResumeBuf, gResumeBuf + drop, keep * sizeof(Fix));
            gResumeBuf[0].newSegment = gHaveLastFix && fixGapMs(gLastFix, gResumeBuf[0]) > SEG_GAP_MS;
        } else {
            held.newSegment = gHaveLastFix && fixGapMs(gLastFix, held) > SEG_GAP_MS;
        }
        gResumeCount = keep;
    }
    gResumeBuf[gResumeCount++] = held;
}

// Whether COOLDOWN has run out at `now` (#909). Before COOL_MS it never has;
// from COOL_MS + RESUME_GRACE_MS it always has. In between it has unless the
// car is visibly pulling away, or stopping somewhere else (#922, #923): no other
// trusted stopped fix now (`stillStopped`), a newest held fix that was moving or
// a stop that counts toward confirming the move, and one of those within
// RESUME_GRACE_GAP_MS.
// The grace never outlasts the buffer: 320 s at 1 Hz fits RESUME_CAPACITY.
static bool cooldownExpired(uint32_t now, bool stillStopped) {
    const uint32_t elapsed = uint32_t(now - gCoolT0);
    if (elapsed < COOL_MS) return false;
    if (elapsed >= COOL_MS + RESUME_GRACE_MS) return true;
    if (stillStopped) return true;
    const bool pullingAway = gResumeCount > 0 && gResumeBuf[gResumeCount - 1].speedMps > END_MPS;
    if (!pullingAway && gAwayStops == 0 && gLegStops == 0) return true;
    return uint32_t(now - gLastResumeMs) > RESUME_GRACE_GAP_MS;
}

// Whether trusted stopped fix `fx`, `metersOut` from the stop anchor, shows
// that the car drove away and stopped somewhere else (#922).
static bool awayStop(const Fix& fx, double metersOut) {
    if (fx.speedMps > END_MPS || metersOut < RESUME_METERS) return false;
    // The trip file ends on a moving point and no held fix shows a stop: the car
    // was never seen to stop at the anchor, so it must have stopped farther on.
    // With nothing held, one such fix is written straight away. After a stop that
    // was seen, parked noise is the likelier cause, so ask for the trip-start
    // accuracy.
    return fx.startTrusted || (gLastFix.speedMps > END_MPS && !gStopHeld);
}

// Whether the car may have driven from one stopped fix to the next with no good
// moving fix on the way (#923). From a standstill to a standstill, a car
// covers at most about t*t metres in t seconds (4 m/s2 both ways), so a real leg
// leaves a gap in the good fixes. Parked noise that drifts or jumps doesn't.
// The gap must show on both clocks, because the receiver's can step.
static bool unseenLeg(const Fix& from, const Fix& to) {
    if (from.speedMps > END_MPS) return false; // the server counts this step anyway
    if (from.hasUtc && to.hasUtc && to.utcMs < from.utcMs) return false;
    const double meters = haversineM(from.lat, from.lon, to.lat, to.lon);
    const double seconds = min(fixGapMs(from, to), uint64_t(uint32_t(to.monoMs - from.monoMs))) / 1000.0;
    return meters >= RESUME_METERS && meters <= seconds * seconds;
}

// Whether the server can join a leg to this fix: it skips HDOP above 5, and
// needs the time to check that the leg is plausible.
static bool canMark(const Fix& fx) { return fx.hasUtc && fx.hdop <= RESUME_COMPACT_MAX_HDOP; }

// The newest fix the server will use: it skips HDOP above 5. RMC comes before
// GGA, so the first fix after an outage still carries the outage's HDOP. If it
// is also the only moving one, the leg before it needs a mark (#923).
static const Fix& newestUsedFix() {
    for (size_t i = gResumeCount; i-- > 0;)
        if (gResumeBuf[i].hdop <= RESUME_COMPACT_MAX_HDOP) return gResumeBuf[i];
    return gLastFix;
}

// First held fix to write when the resume confirms (#911). gResumeBuf[n - 1] is
// the newest held moving fix: the confirming fix, or the last one before the
// away stops that confirmed (#922).
// In poor sky a parked car yields trusted "moving" fixes that wander within
// about 20 m of the stop (#897, #898). The firmware never counted them, but
// the server sums every GPX step with a moving end, so writing minutes of that
// wander added up to a few hundred metres per stop. Real creeps in stop-and-go
// traffic move steadily away from the stop (#906); wander keeps coming back.
//
// Walk back from that fix to find the departure run. A moving fix
// stays in it if it is no farther from the stop anchor than every later moving
// fix: the car was pulling away. A stopped fix stays if it is within
// RESUME_DEPART_SLACK_M of that, for jitter while the car waits between creeps.
// Once the run holds a fix within the slack of the anchor, the car was back at
// the stop, and an earlier stopped fix ends the run. Everything before the run
// is dropped only if none of it got RESUME_PARKED_M from the anchor, so
// movement that left the parked-wander radius (a lap of a car park, say) is
// written as before. The run then starts at its first moving fix, so the
// server's straight step from the last written fix keeps the net displacement
// of anything dropped and loses only back-and-forth inside the wander radius,
// which the firmware can't tell from noise. Points are dropped, never moved,
// so the GPX stays raw receiver output.
static size_t resumeDepartureStart(size_t n) {
    auto anchorM = [](const Fix& f) { return haversineM(gStopLat, gStopLon, f.lat, f.lon); };
    double nearestMoving = anchorM(gResumeBuf[n - 1]);
    bool atStop = false;
    size_t start = n - 1;
    for (size_t i = n - 1; i-- > 0;) {
        const double d = anchorM(gResumeBuf[i]);
        if (gResumeBuf[i].speedMps > END_MPS) {
            if (d > nearestMoving) break;
            nearestMoving = d;
        } else if (atStop || d > nearestMoving + RESUME_DEPART_SLACK_M) {
            break;
        }
        start = i;
        atStop = atStop || d <= RESUME_DEPART_SLACK_M;
    }
    if (start == 0) return 0;
    for (size_t i = 0; i < start; ++i)
        if (anchorM(gResumeBuf[i]) >= RESUME_PARKED_M) return 0;
    // gResumeBuf[n - 1] is moving, so this stops by n - 1.
    while (gResumeBuf[start].speedMps <= END_MPS) ++start;
    // Keep any GPS gap (<trkseg> break) that the dropped fixes carried.
    for (size_t i = 0; i < start; ++i)
        gResumeBuf[start].newSegment = gResumeBuf[start].newSegment || gResumeBuf[i].newSegment;
    return start;
}

// The five-state machine, driven once per fix.
static void tripFsmOnFix(const Fix& fx) {
    const uint32_t now = fx.monoMs;
    const float speed = fx.speedTrusted ? fx.speedMps : 0.0f;
    bool wroteFix = false;
    bool recordLastFix = fx.speedTrusted;

    // ACTIVE movement adds distance here. Movement held in COOLDOWN is added
    // when a resume confirms and writes it, below; until then it counts nothing.
    if (gState == ACTIVE && speed > END_MPS) {
        if (gHaveLastFix && gDistanceContinuous)
            gTripMeters += haversineM(gLastFix.lat, gLastFix.lon, fx.lat, fx.lon);
    }

    switch (gState) {
    case IDLE:
        if (speed >= START_MPS) {
            gState = ARMING; gArmT0 = now;
            armBufReset(); armBufPush(fx);
        }
        break;
    case ARMING:
        if (speed < START_MPS) {
            gState = IDLE;
            armBufReset();
        } else {
            armBufPush(fx);
            if (now - gArmT0 >= ARM_MS) {
                // Writes the buffered ARMING fixes too. If there's no room,
                // or the file can't be created, stay IDLE; still moving, we
                // re-arm and retry.
                if (roomForNewTrip(now) && beginTrip(fx)) {
                    gState = ACTIVE;
                    wroteFix = true;
                } else {
                    gState = IDLE;
                    armBufReset();
                    gPendCount = gPendHead = 0;
                }
            }
        }
        break;
    case ACTIVE:
        if ((fx.speedTrusted && !writeOrBufferTrkpt(fx)) || tripStorageLow(now)) { gState = FINALIZING; break; }
        wroteFix = fx.speedTrusted;
        if (speed <= END_MPS) {
            const Fix& anchor = fx.speedTrusted ? fx : gLastFix;
            gStopLat = anchor.lat; gStopLon = anchor.lon;
            gState = COOLDOWN; gCoolT0 = now; gResumeFixes = 0; resumeBufReset();
        }
        break;
    case COOLDOWN: {
        if (!fx.speedTrusted) {
            if (tripStorageLow(now) || cooldownExpired(now, false)) {
                resumeBufReset();
                gResumeFixes = 0;
                gState = FINALIZING;
            }
            break;
        }
        const bool moving = speed > END_MPS;
        const double metersOut = haversineM(gStopLat, gStopLon, fx.lat, fx.lon);
        const Fix& before = newestUsedFix();
        if (!gLeg && !moving && unseenLeg(before, fx)) {
            legReset();
            gLeg = true; gLegT0 = now;
            gLegLat = before.lat; gLegLon = before.lon;
        }
        const double legM = gLeg ? haversineM(gLegLat, gLegLon, fx.lat, fx.lon) : 0;
        // Back where the leg began, or at the stop anchor: it was noise.
        if (legM < RESUME_METERS || metersOut < RESUME_METERS) legReset();
        // As after any stop that was seen, only trip-start accuracy counts.
        const bool legStop = gLeg && !moving && fx.startTrusted;

        if (!moving && gResumeCount == 0) {
            const bool expired = cooldownExpired(now, !legStop);
            if (legStop) { ++gLegStops; gLastResumeMs = now; }
            Fix stopped = fx;
            stopped.arrived = !expired && gLegStops >= RESUME_STOP_FIXES && canMark(fx);
            if (!writeOrBufferTrkpt(stopped)) { gState = FINALIZING; break; }
            wroteFix = true;
            if (gLeg && canMark(fx)) gLegStop = fx;
            if (stopped.arrived) gTripMeters += legM; // as the server will
            if (tripStorageLow(now)) { gState = FINALIZING; break; }
            if (stopped.arrived) {
                // Start this stop afresh.
                gStopLat = fx.lat; gStopLon = fx.lon;
                gCoolT0 = gLegT0;
                legReset();
                break;
            }
            // Cooldown began on a rejected fix, so the anchor is the last moving
            // point, and the car drove on from it. Measure from this stop, or
            // parked noise would already be RESUME_METERS out (#922).
            if (gLastFix.speedMps > END_MPS && metersOut >= RESUME_METERS) {
                gStopLat = fx.lat; gStopLon = fx.lon;
            }
            if (expired) gState = FINALIZING;
            break;
        }
        // In-trip accuracy permits a real drive-off in degraded sky. Once a held
        // run has started, keep later stopped fixes in the same buffer in time
        // order so short creeps in traffic accumulate toward the 30 m threshold
        // instead of being dropped at every stop. Parked noise still stays inside
        // 30 m and is dropped at the original 5-minute deadline or power-off.
        recordLastFix = false;
        const bool stoppedAway = awayStop(fx, metersOut);
        // Keep the original deadline while collecting evidence of movement,
        // plus the bounded grace for a pull-away already under way (#909).
        if (tripStorageLow(now) || cooldownExpired(now, !moving && !stoppedAway && !legStop)) {
            resumeBufReset();
            gResumeFixes = 0;
            gState = FINALIZING;
            break;
        }
        resumeBufPush(fx);
        if (metersOut < RESUME_METERS) { gAwayStops = 0; gStopHeld = gStopHeld || !moving; }
        if (moving) ++gResumeFixes;
        else if (stoppedAway && gAwayStops++ == 0) gAwayStopT0 = now;
        if (legStop) ++gLegStops;
        if (moving || stoppedAway || legStop) gLastResumeMs = now;
        // Two ways to confirm: the car is driving away, or it drove away and has
        // already stopped somewhere else, too soon for RESUME_FIXES (#922).
        // While a leg GPS missed is pending, only stops after it count: earlier away
        // stops were where it began, and confirming on those would lose it (#923).
        const bool parked = (gLeg ? gLegStops : gAwayStops) >= RESUME_STOP_FIXES;
        if (parked || (moving && gResumeFixes >= RESUME_FIXES && metersOut >= RESUME_METERS)) {
            const size_t n = gResumeCount;
            size_t moved = n; // one past the newest moving fix; later ones are all written
            while (moved > 1 && gResumeBuf[moved - 1].speedMps <= END_MPS) --moved;
            size_t first = resumeDepartureStart(moved);
            const uint32_t stopT0 = gLeg ? gLegT0 : gAwayStopT0;
            size_t mark = 0; // no split before this one: the next piece wouldn't have the leg's start
            bool ok = true;
            // Part of the way was a leg GPS missed. Mark a fix at the stop after
            // it, or the server won't count it (#923).
            if (gLegStops > 0 && gLegStop.hasUtc) {
                // That stop is already in the file. Repeat its last usable fix with
                // the mark. Marking the drive-off instead would replace the way from
                // that stop with a line from the one before it.
                Fix stop = gLegStop;
                stop.newSegment = false; stop.arrived = true;
                ok = writeOrBufferTrkpt(stop);
                if (ok) gTripMeters += haversineM(gLegLat, gLegLon, stop.lat, stop.lon);
                else gState = FINALIZING;
            } else if (gLegStops > 0) {
                size_t at = 0; // that stop is held; the newest fix always is after the leg
                while (at + 1 < n && int32_t(gResumeBuf[at].monoMs - gLegT0) < 0) ++at;
                // The car left with the leg, so drop parked wander held before it (#911).
                // A fix the server skips says nothing about that.
                bool wander = true;
                for (size_t i = 0; i < at; ++i)
                    wander = wander && (gResumeBuf[i].hdop > RESUME_COMPACT_MAX_HDOP ||
                        haversineM(gStopLat, gStopLon, gResumeBuf[i].lat, gResumeBuf[i].lon) < RESUME_PARKED_M);
                first = wander ? at : min(first, at);
                gResumeBuf[at].newSegment = true;
                for (mark = at; mark + 1 < n && !canMark(gResumeBuf[mark]);) ++mark;
                gResumeBuf[mark].arrived = true;
            }
            resumeBufReset();
            // Count what is written, by the server's rule: a step counts if either
            // end was moving. Never bridge a GPS gap (newSegment). Add each step
            // before the split check, because a split logs this piece's total
            // and restarts it at zero.
            const Fix* prev = gHaveLastFix ? &gLastFix : nullptr;
            for (size_t i = first; ok && i < n; ++i) {
                const Fix& held = gResumeBuf[i];
                if (!writeOrBufferTrkpt(held)) {
                    ok = false;
                    gState = FINALIZING;
                    break;
                }
                if (held.arrived)
                    gTripMeters += haversineM(gLegLat, gLegLon, held.lat, held.lon);
                else if (prev && !held.newSegment &&
                    (prev->speedMps > END_MPS || held.speedMps > END_MPS))
                    gTripMeters += haversineM(prev->lat, prev->lon, held.lat, held.lon);
                prev = &held;
                if (i >= mark && i + 1 < n && tripShouldSplit(gTripBytes, gPendCount)) {
                    if (!splitTrip(gResumeBuf[i], ACTIVE, gCoolT0)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) {
                gState = ACTIVE;
                wroteFix = true;
                recordLastFix = true;
                // As if the trip had resumed and stopped here: a new stop
                // anchor, and five minutes from the first of these fixes.
                if (parked) {
                    gStopLat = fx.lat; gStopLon = fx.lon;
                    gState = COOLDOWN; gCoolT0 = stopT0; gResumeFixes = 0;
                }
            }
        }
        break;
    }
    case FINALIZING:
        break;   // handled immediately below, not on the NEXT fix
    }

    // A split waits while a leg GPS missed is being confirmed, at most until this
    // cooldown ends: the new piece wouldn't have the stop the leg began at.
    if (wroteFix && (gState == ACTIVE || gState == COOLDOWN) && !gLeg &&
        tripShouldSplit(gTripBytes, gPendCount)) {
        splitTrip(fx, gState, gCoolT0);
    } else if (gState == FINALIZING) {
        // Finalize in the same pass that triggered it. Previously this only
        // ran on the next valid fix, so losing GPS right as the cooldown
        // expired (parked in a garage) left the trip open until power loss.
        endTrip(IDLE);
    }

    if (recordLastFix) {
        gLastFix = fx;
        gHaveLastFix = true;
    }
    gDistanceContinuous = fx.speedTrusted && gState == ACTIVE;
    gLastFixMonoMs = now;
}

// =================================================================
// Boot-time fsck: repair any trip file left unclosed by a power cut,
// then leave it in place for the network task to upload.
// =================================================================
static constexpr size_t TRIP_REPAIR_SCAN_BYTES = 4096;

// New repairs search from the tail, without counting the whole trip. Carry
// seven bytes from the next block so a split closing token is still found.
// -2 = IO failure; -3 = runtime budget exhausted (never authorize removal).
static long findLastTrkptEndBackwards(File& f, size_t limit = SIZE_MAX) {
    static const char token[] = "</trkpt>";
    constexpr size_t tokenLen = sizeof(token) - 1;
    char region[256 + tokenLen - 1];
    size_t cursor = f.size(), carry = 0;
    while (cursor && limit) {
        size_t n = min(size_t(256), min(cursor, limit));
        memmove(region + n, region, carry);
        cursor -= n;
        if (!f.seek(cursor) || f.read(reinterpret_cast<uint8_t*>(region), n) != (int)n) return -2;
        feedLoopWatchdogProgress(); // another verified backwards-scan block
        for (int i = (int)(n + carry) - (int)tokenLen; i >= 0; --i) {
            if (memcmp(region + i, token, tokenLen) == 0) return cursor + i + tokenLen;
        }
        carry = min(tokenLen - 1, n + carry);
        limit -= n;
    }
    return cursor ? -3 : -1;
}

enum class GpxTail { Complete, Incomplete, ReadError };
static GpxTail checkGpxTail(File& f);

// XML permits space, tab, CR and LF after the root element. Find the last
// non-whitespace byte, then compare the closing marker ending at that byte.
// Reading the marker separately is only necessary across a block boundary.
static GpxTail checkGpxTail(File& f) {
    constexpr char closing[] = "</gpx>";
    constexpr size_t tagBytes = sizeof(closing) - 1;
    char tail[256];
    size_t cursor = f.size();
    size_t blockSize = 16; // the usual epilogue fits in one small read
    while (cursor >= tagBytes) {
        size_t n = min(cursor, blockSize);
        cursor -= n;
        if (!f.seek(cursor) || f.read(reinterpret_cast<uint8_t*>(tail), n) != (int)n)
            return GpxTail::ReadError;
        feedLoopWatchdogProgress();
        while (n && (tail[n - 1] == ' ' || tail[n - 1] == '\t' ||
                     tail[n - 1] == '\r' || tail[n - 1] == '\n')) --n;
        if (!n) {
            if (xPortGetCoreID() == 0 && gNetAbort.load()) return GpxTail::ReadError;
            blockSize = sizeof(tail);
            continue;
        }
        if (tail[n - 1] != '>' || cursor + n < tagBytes) return GpxTail::Incomplete;
        if (n < tagBytes) {
            if (!f.seek(cursor + n - tagBytes) ||
                f.read(reinterpret_cast<uint8_t*>(tail), tagBytes) != (int)tagBytes)
                return GpxTail::ReadError;
            n = tagBytes;
        }
        return memcmp(tail + n - tagBytes, closing, tagBytes) == 0 ?
            GpxTail::Complete : GpxTail::Incomplete;
    }
    return GpxTail::Incomplete;
}

// Legacy .fix validation still needs the point count and verified prefix.
static long findLastTrkptEnd(File& f, uint32_t* points = nullptr) {
    if (points) *points = 0;
    const char* tok = "</trkpt>";
    const int   tl  = 8;
    uint8_t buf[256];
    char    region[272];
    int     carryLen = 0;
    long    pos = 0, last = -1;
    if (!f.seek(0)) return -2;
    const size_t size = f.size();
    while ((size_t)pos < size) {
        size_t want = min(sizeof(buf), size - (size_t)pos);
        int n = f.read(buf, want);
        // Distinguish unreadable bytes from a file with no complete points.
        // Publishing a repair after a partial scan could discard later points.
        if (n != (int)want) return -2;
        // region currently holds carryLen carry bytes at its start; append
        // the freshly read bytes after them so a token spanning the read
        // boundary is still found.
        memmove(region + carryLen, buf, n);
        int rl = carryLen + n;
        for (int i = 0; i + tl <= rl; ++i) {
            if (memcmp(region + i, tok, tl) == 0) {
                last = pos - carryLen + i + tl;
                if (points && *points < INT32_MAX) ++*points;
            }
        }
        carryLen = min(tl - 1, rl);
        memmove(region, region + rl - carryLen, carryLen);
        pos += n;
        feedLoopWatchdogProgress(); // another verified scan block
    }
    return last;
}

// Compare only verified bytes; a short read must never authorize cleanup.
static bool sameFilePrefix(File& a, File& b, size_t bytes, bool* readFailed = nullptr) {
    if (!a.seek(0) || !b.seek(0)) { if (readFailed) *readFailed = true; return false; }
    uint8_t ab[128], bb[128];
    while (bytes) {
        size_t n = min(bytes, sizeof(ab));
        if (a.read(ab, n) != (int)n || b.read(bb, n) != (int)n) {
            if (readFailed) *readFailed = true;
            return false;
        }
        if (memcmp(ab, bb, n) != 0) return false;
        bytes -= n;
        feedLoopWatchdogProgress(); // another verified matching block
    }
    return true;
}

static bool fileMatchesText(File& f, const char* text, size_t bytes, bool* readFailed = nullptr) {
    uint8_t buf[128];
    while (bytes) {
        size_t n = min(bytes, sizeof(buf));
        if (f.read(buf, n) != (int)n) { if (readFailed) *readFailed = true; return false; }
        if (memcmp(buf, text, n) != 0) return false;
        text += n;
        bytes -= n;
        feedLoopWatchdogProgress();
    }
    return true;
}

static bool publishRepair(fs::FS& storage, const char* tmp, const char* path) {
    // FatFs rename refuses an existing destination. Only remove the original
    // AFTER a complete, verified, closed repair exists. If power fails in
    // between, fsckAllTrips discovers the orphan .gpx.fix and recovers it.
    // FAT metadata itself is not power-loss atomic; the battery/clean
    // shutdown is still essential. LittleFS retains its atomic replacement.
    if (&storage == &SD && storage.exists(path) && !storage.remove(path)) return false;
    return storage.rename(tmp, path);
}

// Deal with older firmware's repair copies before changing the original.
// Called under the same FS lock as repairIfNeeded. Ambiguous copies are
// retained for inspection; only proven redundant bytes may be discarded.
static bool recoverRepairCopy(fs::FS& storage, const char* path, TripRecovery& result) {
    String tmp = String(path) + ".fix";
    if (!storage.exists(tmp.c_str())) return true;
    if (storage.exists((String(path) + ".bad").c_str())) {
        Serial.printf("fsck: retained %s (quarantine collision)\n", tmp.c_str());
        result.reason = "parse";
        return false;
    }
    File copy = storage.open(tmp.c_str(), FILE_READ);
    if (!copy) return false;
    if (!storage.exists(path)) {
        // A historical interrupted replacement may have left this as the
        // only copy. Rename without copying, then use normal repair below.
        // An incomplete/unknown header or no complete point is not safe to
        // feed to the normal garbage-removal path, so preserve those bytes.
        bool readFailed = false;
        bool header = copy.size() >= strlen(GPX_PROLOGUE) &&
                      fileMatchesText(copy, GPX_PROLOGUE, strlen(GPX_PROLOGUE), &readFailed);
        long end = header ? findLastTrkptEnd(copy, &result.points) : -1;
        bool recoverable = header && end > (long)strlen(GPX_PROLOGUE);
        copy.close();
        if (recoverable && storage.rename(tmp.c_str(), path)) {
            Serial.printf("fsck: recovered orphan %s\n", path);
            result.repaired = result.pointsKnown = true;
            return true;
        }
        Serial.printf("fsck: retained orphan %s\n", tmp.c_str());
        result.reason = recoverable ? "rename" : readFailed || end == -2 ? "read" : "parse";
        return false;
    }

    File original = storage.open(path, FILE_READ);
    if (!original) { copy.close(); return false; }
    const size_t copySize = copy.size();
    bool readFailed = false;
    bool redundant = copySize <= original.size() && sameFilePrefix(original, copy, copySize, &readFailed);
    bool finishedRepair = false;
    if (!redundant) {
        long end = findLastTrkptEnd(original, &result.points);
        if (end == -2) readFailed = true;
        else result.pointsKnown = true;
        size_t suffixSize = 1 + strlen(GPX_EPILOGUE);
        if (end > 0 && copySize > (size_t)end && copySize <= (size_t)end + suffixSize &&
            sameFilePrefix(original, copy, end, &readFailed) && copy.read() == '\n' &&
            fileMatchesText(copy, GPX_EPILOGUE, copySize - end - 1, &readFailed)) {
            redundant = true;
            finishedRepair = copySize == (size_t)end + suffixSize;
        }
    }
    original.close();
    copy.close();
    if (!redundant) {
        Serial.printf("fsck: retained %s (differs from original)\n", tmp.c_str());
        result.reason = readFailed ? "read" : "parse";
        return false;
    }
    // A complete verified repair can be published even with no free space.
    // Failed publication retains at least the verified copy for a later boot.
    result.reason = finishedRepair ? "rename" : "write";
    bool ok = finishedRepair ? publishRepair(storage, tmp.c_str(), path) : storage.remove(tmp.c_str());
    if (ok && finishedRepair) result.repaired = true;
    return ok;
}

// Returns true if the file is complete afterwards (or was removed as empty),
// false on any IO error or if bounded runtime work must wait for boot. A
// failed in-place write can leave a shortened/partially closed recoverable trip.
static bool repairTrip(fs::FS& storage, const char* path, TripRecovery& result, bool bounded = false) {
    // Legacy comparisons may read megabytes. Do them only during boot fsck.
    if (bounded && storage.exists((String(path) + ".fix").c_str())) return false;
    if (!recoverRepairCopy(storage, path, result)) return false;
    result.reason = "read";
    File f = storage.open(path, FILE_READ);
    if (!f) return false;
    size_t sz = f.size();

    // Runtime repair follows a failed commit, so verify the exact epilogue
    // before rewriting it at the same offset.
    constexpr size_t epilogueSize = sizeof(GPX_EPILOGUE) - 1;
    bool rewrite = false;
    if (!bounded) {
        GpxTail tail = checkGpxTail(f);
        if (tail != GpxTail::Incomplete) { f.close(); return tail == GpxTail::Complete; }
    } else if (sz >= 6) {
        size_t back = min(sz, epilogueSize);
        if (!f.seek(sz - back)) { f.close(); return false; }
        char tail[sizeof(GPX_EPILOGUE)];
        int n = f.read((uint8_t*)tail, back);
        if (n != (int)back) { f.close(); return false; }
        rewrite = back == epilogueSize &&
                  memcmp(tail, GPX_EPILOGUE, epilogueSize) == 0;
    }

    long end = rewrite ? static_cast<long>(sz - epilogueSize)
                       : findLastTrkptEndBackwards(f, bounded ? TRIP_REPAIR_SCAN_BYTES : SIZE_MAX);
    if (end == -2) { f.close(); return false; }
    if (end == -3) { f.close(); result.reason = "parse"; return false; }
    if (!rewrite && end <= 0) {
        f.close();
        result.reason = "write";
        if (!storage.remove(path)) return false;
        Serial.printf("fsck: removed empty/garbage %s\n", path);
        return true;
    }

    f.close();
    result.reason = "write";
    bool ok;
    if (rewrite) {
        ok = rewriteTripEpilogue(tripMount(storage), path, end, GPX_EPILOGUE, epilogueSize,
                                 tripSdFailures(storage));
    } else {
        const String suffix = String("\n") + GPX_EPILOGUE;
        ok = repairTripInPlace(tripMount(storage), path, static_cast<size_t>(end), suffix.c_str(),
                               tripSdFailures(storage));
    }
    if (!ok) {
        Serial.printf("fsck: could not repair %s (write failed)\n", path);
        return false;
    }
    Serial.printf("fsck: repaired %s\n", path);
    result.repaired = true;
    // Do not scan the retained prefix just to enrich a recovery event, even
    // at boot. Only legacy .fix recovery may already know the point count.
    return true;
}

static bool repairIfNeeded(fs::FS& storage, const char* path, bool bounded) {
    TripRecovery result;
    bool ok = repairTrip(storage, path, result, bounded);
    if (gJournalReady && (!ok || result.repaired)) {
        gLoopFaults.event(ok ? diagnostics::Code::TRIP_RECOVERED : diagnostics::Code::TRIP_RECOVERY_FAILED, millis()).enumeration("backend", tripBackend(storage));
        if (!ok) gLoopFaults.enumeration("reason", result.reason);
        else if (result.pointsKnown) gLoopFaults.integer("points", result.points);
        gLoopFaults.notice();
    }
    return ok;
}

static String tripEntryPath(const File& entry) {
    // ESP32 Arduino core 3.x File::name() is a basename; core 2.x returned
    // the full path. Keep that difference here, shared by every trip walk.
    const char* name = entry.name();
    return name[0] == '/' ? String(name) : String(TRIP_DIR) + "/" + name;
}

static void fsckAllTrips(fs::FS& storage) {
    FS_LOCK();
    std::vector<String> paths;
    File dir = storage.open(TRIP_DIR);
    if (!dir || !dir.isDirectory()) {
        if (gJournalReady) gLoopFaults.event(diagnostics::Code::TRIP_RECOVERY_FAILED, millis()).enumeration("backend", tripBackend(storage))
            .enumeration("reason", "read").notice();
        if (dir) dir.close();
        FS_UNLOCK();
        return;
    }
    if (dir && dir.isDirectory()) {
        File e = dir.openNextFile();
        while (e) {
            String name = tripEntryPath(e);
            if (!e.isDirectory() && (name.endsWith(".gpx") || name.endsWith(".gpx.fix"))) {
                if (name.endsWith(".fix")) name = name.substring(0, name.length() - 4);
                bool seen = false;
                for (const String& path : paths) if (path == name) { seen = true; break; }
                if (!seen) paths.push_back(name);
            }
            e.close();
            feedLoopWatchdogProgress(); // another directory entry completed
            e = dir.openNextFile();
        }
    }
    // LittleFS directory cursors can change when repair creates, removes or
    // renames entries. Finish enumeration and close every handle first.
    dir.close();
    for (const String& path : paths) {
        repairIfNeeded(storage, path.c_str());
        feedLoopWatchdogProgress(); // another file checked, even if no repair
    }
    FS_UNLOCK();
}

// =================================================================
// AXP2101 power management / IRQ
// =================================================================
void IRAM_ATTR onPmuIrq() { gPmuIrqFlag = true; }

// One mask for both IRQ configuration and checked-batch interpretation.
static constexpr uint32_t PMU_ENABLED_IRQS =
    XPOWERS_AXP2101_VBUS_REMOVE_IRQ | XPOWERS_AXP2101_VBUS_INSERT_IRQ |
    XPOWERS_AXP2101_PKEY_SHORT_IRQ |
    XPOWERS_AXP2101_PKEY_LONG_IRQ | XPOWERS_AXP2101_WARNING_LEVEL1_IRQ |
    XPOWERS_AXP2101_WARNING_LEVEL2_IRQ;
static constexpr uint8_t PMU_INTSTS_REGS[3] = {
    XPOWERS_AXP2101_INTSTS1, XPOWERS_AXP2101_INTSTS2, XPOWERS_AXP2101_INTSTS3
};
static constexpr uint32_t PMU_IRQ_RETRY_MS = 100;
static bool gPmuIrqRetry = false;
static uint32_t gPmuIrqReadMs = 0;
static bool gPmuIrqEnableRetry = false;
static uint32_t gPmuIrqEnableMs = 0;
static uint8_t gPmuIrqHandled[3] = {0, 0, 0};

static void setupPmuIrq() {
    pinMode(PMU_IRQ_PIN, INPUT);
    attachInterrupt(digitalPinToInterrupt(PMU_IRQ_PIN), onPmuIrq, FALLING);
    memset(gPmuIrqHandled, 0, sizeof(gPmuIrqHandled));
    PMU.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    static constexpr uint8_t kClearAll[3] = {0xFF, 0xFF, 0xFF};
    bool cleared = pmu_read::clearIrqBytes(PMU, PMU_INTSTS_REGS, kClearAll);
    bool enabled = PMU.enableIRQ(PMU_ENABLED_IRQS);
    uint32_t now = millis();
    gPmuIrqRetry = !cleared;
    if (gPmuIrqRetry) gPmuIrqReadMs = now;
    gPmuIrqEnableRetry = !enabled;
    if (gPmuIrqEnableRetry) gPmuIrqEnableMs = now;
}

// Stop the network task before storage is unmounted (issue #3). It starts
// no new work once gNetHold is set; an upload still running is cut off and
// given NET_ABORT_MS to close its file and switch WiFi off. The trip stays
// queued: only an HTTP 200 deletes it.
static bool networkStorageIdle() {
    return !gNetBusy.load() && gTripUploadFileClosed.load();
}

static bool stopNetworkTask() {
    gNetHold.store(true);
    if (networkStorageIdle()) return true;
    gNetAbort.store(true);
    Serial.println("Stopping the upload in progress -- the trip stays queued.");
    uint32_t t0 = millis();
    while (millis() - t0 < NET_ABORT_MS) {
        if (networkStorageIdle()) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    Serial.println("Network abort deadline expired -- forcing power-off without unmounting storage.");
    return false;
}

// USB power must stay off this long before it counts as "car off". Engine
// cranking and start-stop restarts brown the USB port out for a second or
// two; acting on the first dip split one drive into several trips.
static constexpr uint32_t VBUS_OFF_CONFIRM_MS = 10UL * 1000;
static bool     gVbusOffPending = false;
static uint32_t gVbusOffT0 = 0;

using pmu_read::Aldo3State;
using pmu_read::VbusState;

static pmu_read::Aldo3State aldo3State() {
    return pmu_read::aldo3State(PMU.readRegister(XPOWERS_AXP2101_LDO_ONOFF_CTRL0));
}

static pmu_read::VbusState vbusState() {
    // Read both even when STATUS2 alone would short-circuit isVbusIn().
    // Either failed read makes the whole observation unknown.
    int status2 = PMU.readRegister(XPOWERS_AXP2101_STATUS2);
    int status1 = PMU.readRegister(XPOWERS_AXP2101_STATUS1);
    return pmu_read::vbusState(status1, status2);
}

static constexpr uint32_t VBUS_RETRY_MS = 1000;
static constexpr uint32_t VBUS_POLL_MS = 15UL * 1000;
enum class VbusRetry { None, Seed, Change };
static VbusRetry gVbusRetry = VbusRetry::None;
static uint32_t gVbusRetryMs = 0;
static uint32_t gVbusOffReadMs = 0;

static void seedVbusState() {
    VbusState state = vbusState();
    gVbusLost = state == VbusState::Absent;
    gVbusRetry = state == VbusState::Unknown ? VbusRetry::Seed : VbusRetry::None;
    gVbusRetryMs = millis();
}

static void observeVbusChange(pmu_read::VbusState state) {
    gVbusRetry = state == VbusState::Unknown ? VbusRetry::Change : VbusRetry::None;
    gVbusRetryMs = millis();
    if (state == VbusState::Present) {
        if (gVbusOffPending) Serial.println("VBUS dipped and came back -- ignored.");
        else if (gVbusLost) Serial.println("VBUS inserted -- back on USB power.");
        gVbusOffPending = false;
        gVbusLost = false;
    } else if (state == VbusState::Absent && !gVbusOffPending && !gVbusLost) {
        Serial.println("VBUS removed -- confirming before ending the trip.");
        gVbusOffPending = true;
        gVbusOffT0 = gVbusOffReadMs = millis();
    }
}

static void serviceVbusRecheck() {
    const uint32_t interval = gVbusRetry == VbusRetry::None ? VBUS_POLL_MS : VBUS_RETRY_MS;
    if (uint32_t(millis() - gVbusRetryMs) < interval) return;
    if (gVbusRetry == VbusRetry::Seed) seedVbusState();
    else observeVbusChange(vbusState());
}

static const char* const VBUS_UNREADABLE =
    "VBUS state unreadable -- staying awake instead of powering off.";

static bool powerOffSdRail(bool warnOnFailure = true);
static bool mountSdStorage();

static void powerOffForVbus(const char* reason = "idle_battery") {
    // AXP2101 powers on on a VBUS INSERT EDGE, not its steady level. Never
    // shut down on USB, even for a power-key or low-battery interrupt: the
    // board would stay off until USB was unplugged and replugged (#106).
    VbusState entryVbus = vbusState();
    if (entryVbus != VbusState::Absent) {
        if (entryVbus == VbusState::Present && strcmp(reason, "user_long_press") == 0)
            gDisplayUsbPowerRequest = true;
        Serial.println(entryVbus == VbusState::Unknown ? VBUS_UNREADABLE :
                       "VBUS present -- staying awake instead of powering off.");
        gVbusRetry = entryVbus == VbusState::Unknown ? VbusRetry::Seed : VbusRetry::None;
        gVbusRetryMs = millis();
        gVbusLost = false;
        gVbusOffPending = false;
        gIdleSince = millis();
        gNetHold.store(false);
        return;
    }

    Serial.println("Preparing PMU power-off (battery critical / idle).");
    if (gTripPath[0]) endTrip();
    const bool cleanShutdown = stopNetworkTask();
    feedLoopWatchdogProgress(); // bounded abort handoff completed, <=15 s
    // The core-0 consumer closes each append itself; ask it to drain and seal
    // before unmount. A stuck network task cannot delay power safety forever.
    if (cleanShutdown && gJournalReady) {
        gPowerOffEvent = diagnostics::EventInput();
        gPowerOffEvent.code = static_cast<uint16_t>(diagnostics::Code::BATTERY_POWER_OFF);
        gPowerOffEvent.uptimeMs = millis();
        gJournal.stamp(gPowerOffEvent);
        diagnostics::addBatteryContext(gPowerOffEvent, diagnostics::readBatterySample(PMU));
        gPowerOffEvent.context[gPowerOffEvent.contextCount++] =
            diagnostics::EventContext::enumeration("reason", reason);
        gPowerOffEventPending.store(true);
        gPowerOffEventDropped.store(false);
        gJournalSealStalls.store(0);
        gJournalSealDone.store(false);
        gJournalSealRequested.store(true);
        uint32_t journalWait = millis();
        while (!gJournalSealDone.load() && millis() - journalWait < NET_ABORT_MS) {
            // Degraded startup has no core-0 task. It is the sole consumer.
            if (gDegraded.mode() == startup::Mode::NoStorage) serviceJournal();
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (!gJournalSealDone.load() || !gJournalSealOk.load())
            Serial.println("Journal: shutdown drain/seal incomplete; RAM records may be lost.");
    }
    if (cleanShutdown) feedLoopWatchdogProgress(); // bounded journal handoff completed, <=15 s
    // pollPmu() and both idle paths run on loop/core 1, the OLED owner.
    // Draw synchronously: no wait for another task or display acknowledgment.
    // The adapter latches the first bus failure (10 ms Wire timeout); a failed
    // draw skips the hold. Only a user request gets this bounded 1 s pause.
    if (strcmp(reason, "user_long_press") == 0 &&
        gDegraded.mode() == startup::Mode::Normal &&
        !gDebugDisplayFailed && !gProductionDisplayFailed &&
        gProductionDisplayReady && vbusState() == VbusState::Absent) {
        if (gDisplayOwner == DisplayOwner::Debug) debugDisplayPowerSave(true);
        if (!gDebugDisplayFailed) {
            gDisplayOwner = DisplayOwner::Production;
            gProductionHaveOutput = false; // redraw and wake even from debug
            display::DisplayModel::Input switchingOff; switchingOff.switchingOff = true;
            drawProductionDisplay(gDisplayModel.update(switchingOff));
            if (!gProductionDisplayFailed) vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    // Keep core 0 out of storage while the PMU cuts power. On a forced
    // shutdown the uploader may still own an open file, so leave both
    // stores mounted with the lock held through power-off or restart.
    FS_LOCK();
    const bool sdWasUsable = tripStoreAvailable(SD);
    if (cleanShutdown) {
        if (gSdMounted) SD.end();
        if (gFlashMounted) LittleFS.end();
        feedLoopWatchdogProgress(); // unmount returned; no feed while acquiring lock
        if (gSdMounted) {
            // Give the powered card controller time after the last SPI command.
            // The filesystem lock keeps the bus idle while BLDO1 stays enabled.
            vTaskDelay(pdMS_TO_TICKS(SD_POWER_OFF_SETTLE_MS));
            feedLoopWatchdogProgress();
        }
    }
    // Only the current owner sleeps the shared panel, before the final VBUS
    // read. A latched failure must not retry via the other adapter.
    display::DisplayModel::Input displayOff; displayOff.shutdown = true;
    gDisplayModel.update(displayOff);
    if (!gDebugDisplayFailed && !gProductionDisplayFailed) {
        if (gDisplayOwner == DisplayOwner::Debug) debugDisplayPowerSave(true);
        else {
            drawProductionDisplay(gDisplayModel.update(displayOff));
            productionDisplayPowerSave(true);
        }
    }
    gProductionHaveOutput = false;
    // PMU shutdown cuts all main rails, including SD BLDO1 and GPS ALDO4.
    // Leave rails and awake IRQs alone so a cancelled shutdown can resume.
    // GPS backup RAM is supplied directly by the 18650, not VBACKUP.
    Serial.println(cleanShutdown ? "PMU power-off: storage closed; checking VBUS before shutdown." :
                   "PMU power-off: checking VBUS before forced shutdown.");
    VbusState finalVbus = vbusState();
    if (finalVbus == VbusState::Absent) {
        // Last possible level check: no log, delay or other work before
        // shutdown. A VBUS edge between this read and the PMU's I2C
        // shutdown write remains a race; software cannot make them atomic.
        PMU.shutdown();
        // XPowersLib only writes the shutdown bit. Allow the rails to fall
        // before treating a returning call as failure; don't spin or leave
        // the logger alive with storage unmounted if power stays on.
        vTaskDelay(pdMS_TO_TICKS(1000));
        feedLoopWatchdogProgress(); // shutdown returned after the bounded hold
        if (cleanShutdown)
            Serial.println(gDegraded.mode() == startup::Mode::Normal ?
                "ERROR: PMU.shutdown() did not power off -- resuming logging." :
                "ERROR: PMU.shutdown() did not power off -- resuming degraded service.");
    } else {
        Serial.println(finalVbus == VbusState::Unknown ? VBUS_UNREADABLE :
                       "VBUS returned -- PMU power-off cancelled.");
        if (finalVbus == VbusState::Present && strcmp(reason, "user_long_press") == 0)
            gDisplayUsbPowerRequest = true;
    }

    if (!cleanShutdown) {
        Serial.println("ERROR: forced power-off returned or was cancelled; restarting.");
        ESP.restart();
        return;
    }
    // Resume without formatting or changing the trip counter. The network
    // stays held until storage is mounted again. Only require SD remount
    // when SD was usable before unmount; keep a quarantined card out
    // (gSdUnavailable stays latched) so healthy LittleFS does not reboot.
    bool remounted = true;
    if (sdWasUsable) {
        remounted = mountSdStorage();
    } else if (gSdMounted) {
        gSdSpi.end();
        powerOffSdRail();
        gSdMounted = false;
    }
    if (gFlashMounted) remounted = LittleFS.begin(false, "/littlefs", 10, TRIP_PARTITION_LABEL) && remounted;
    if (!remounted) {
        Serial.println("ERROR: storage remount after cancelled/failed power-off failed; restarting.");
        ESP.restart();
        return;
    }
    feedLoopWatchdogProgress(); // completed remount, before journal recovery
    gJournal.invalidateStorage(); // same boot/queue, reload metadata after remount
    gJournalStarted = false; // recheck FAT allocation geometry on core 0
    gPowerOffEventPending.store(false); // consumer excluded by FS_LOCK
    gPowerOffEventDropped.store(false);
    gJournalSealStalls.store(0);
    gJournalSealRequested.store(false);
    gJournalSealDone.store(false);
    FS_UNLOCK();
    seedVbusState();   // also catches a missed INSERT interrupt; unknown stays awake
    // The owning display service redraws before waking after recovery.
    gProductionHaveOutput = false;
    gDebugDrawMs = millis() - 1000;
    gDebugNeedsWake = true;
    gVbusOffPending = false;
    gIdleSince = millis();        // failed power-off retries after the idle grace
    gNetAbort.store(false);
    gNetHold.store(false);
    Serial.println(gDegraded.mode() == startup::Mode::Normal ?
        "Power-off recovery complete; storage mounted, logging continues." :
        "Power-off recovery complete; degraded service continues, not recording trips.");
}

static void pollPmu() {
    uint32_t now = millis();
    gBootButton.sample(now, digitalRead(DEBUG_BOOT_PIN) == LOW);
    if (gPmuIrqEnableRetry && uint32_t(now - gPmuIrqEnableMs) >= PMU_IRQ_RETRY_MS) {
        gPmuIrqEnableMs = now;
        if (PMU.enableIRQ(PMU_ENABLED_IRQS)) gPmuIrqEnableRetry = false;
    }
    const bool irqPinLow = digitalRead(PMU_IRQ_PIN) == LOW;
    if (!pmu_read::shouldPollIrq(gPmuIrqFlag, gPmuIrqRetry, irqPinLow,
                                 now, gPmuIrqReadMs, PMU_IRQ_RETRY_MS)) return;
    // Consume only the pending edge before reading; an ISR during the reads
    // can set it again. Failed reads or clears retain a separate pending retry
    // even though an asserted IRQ line cannot produce another falling edge.
    gPmuIrqFlag = false;
    gPmuIrqReadMs = now;
    int first = PMU.readRegister(XPOWERS_AXP2101_INTSTS1);
    int second = PMU.readRegister(XPOWERS_AXP2101_INTSTS2);
    int third = PMU.readRegister(XPOWERS_AXP2101_INTSTS3);
    const auto irq = pmu_read::irqBatch(first, second, third, PMU_ENABLED_IRQS);
    if (!irq.known) {
        gPmuIrqRetry = true;
        return; // no actions or clears: real flags stay latched
    }
    // Clear only the bits read in this batch with checked register writes,
    // BEFORE calling powerOffForVbus() so a cancelled shutdown cannot wipe
    // flags latched during shutdown preparation. Retain handled-but-uncleared
    // bits so a retry clears them without replaying their actions.
    uint8_t freshRaw[3] = {0, 0, 0};
    gPmuIrqRetry = !pmu_read::clearIrqBatch(PMU, PMU_INTSTS_REGS, irq.raw, gPmuIrqHandled, freshRaw);
    const auto fresh = pmu_read::irqBatch(freshRaw[0], freshRaw[1], freshRaw[2], PMU_ENABLED_IRQS);

    // Treat either VBUS interrupt as "power changed" and read the actual
    // level: a short dip can latch REMOVE and INSERT in the same batch,
    // and the flags don't say which came last.
    if (fresh.has(XPOWERS_AXP2101_VBUS_REMOVE_IRQ) || fresh.has(XPOWERS_AXP2101_VBUS_INSERT_IRQ)) {
        observeVbusChange(vbusState());
    }
    if (gDegraded.mode() == startup::Mode::Normal && fresh.has(XPOWERS_AXP2101_PKEY_SHORT_IRQ)) {
        // Read again at batch handling: a release must not use a cached low.
        gBootButton.sample(millis(), digitalRead(DEBUG_BOOT_PIN) == LOW);
        if (gBootButton.held(millis())) toggleRuntimeDebug();
        else gDisplayUserRequest = true;
    }
    if (fresh.has(XPOWERS_AXP2101_PKEY_LONG_IRQ)) powerOffForVbus("user_long_press");
    // Observe hardware's existing low/critical policy before shutdown. Never
    // submit from the ISR (it only latches gPmuIrqFlag).
    if (gJournalReady) {
        if (fresh.has(XPOWERS_AXP2101_WARNING_LEVEL1_IRQ))
            batteryCondition(diagnostics::Code::BATTERY_LOW, true, millis());
        if (fresh.has(XPOWERS_AXP2101_WARNING_LEVEL2_IRQ))
            batteryCondition(diagnostics::Code::BATTERY_CRITICAL, true, millis());
    }
    if (fresh.has(XPOWERS_AXP2101_WARNING_LEVEL2_IRQ)) powerOffForVbus("battery_critical");
}

// Stage 4 never writes LOW_BAT_WARN_SET. Cache only a successful read.
static int gBatteryThresholds = -1;
static void serviceBatteryDiagnostics() {
    uint32_t now = millis();
    if (!gJournalReady || (gBatteryDiagChecked && uint32_t(now - gBatteryDiagMs) < 30000)) return;
    gBatteryDiagChecked = true; gBatteryDiagMs = now;
    if (!PMU.isBatteryConnect()) return; // unavailable measurement is not recovery
    int percent = PMU.getBatteryPercent();
    if (percent < 0 || percent > 100) return;
    // The existing shutdown is AXP2101's SOC level-2 IRQ, not a firmware
    // voltage cutoff. XPowersLib 0.3.3 returns the raw level-1 nibble: +5%.
    if (gBatteryThresholds < 0)
        gBatteryThresholds = PMU.readRegister(XPOWERS_AXP2101_LOW_BAT_WARN_SET);
    if (gBatteryThresholds < 0) return; // unmeasured: neither raise nor clear
    unsigned low = ((gBatteryThresholds >> 4) & 0x0F) + 5;
    unsigned critical = gBatteryThresholds & 0x0F;
    batteryCondition(diagnostics::Code::BATTERY_LOW, unsigned(percent) <= low, now);
    batteryCondition(diagnostics::Code::BATTERY_CRITICAL, unsigned(percent) <= critical, now);
}

// -----------------------------------------------------------------
// Battery charge temperature guard (audit N4)
// -----------------------------------------------------------------
// Li-ion must only be charged at roughly 0-45 C cell temperature, and a
// parked car's cabin can pass 60 C. The Supreme has no usable cell thermistor.
// On the Supreme the die ran 8.9-10.7 C above the BME280 without charging
// (88 USB desk samples). At 93% battery in CV, that gap grew from 11.5
// to 16.8 C over six minutes (15 samples), while board air rose only 0.7 C.
// The 9 C offset comes from the retired V1.2's idle die measurements.
// Die self-heating can pause charging early in heat and mask freezing in cold.
// The BME280 measures board air. After a long cold soak, the cell and board
// air track the cabin. While charging, the cell warms and board air changes
// little, so the air reading can err toward pausing early on the cold side.
// Either reading can pause charging; both must permit resumption. Fall back
// to die alone if board air is unavailable. USB still powers the logger.
static constexpr float    DIE_OFFSET_C      = 9.0f;
static constexpr float    CHG_HOT_PAUSE_C   = 45.0f; // all thresholds in battery terms
static constexpr float    CHG_HOT_RESUME_C  = 38.0f;
static constexpr float    CHG_COLD_PAUSE_C  =  0.0f;
static constexpr float    CHG_COLD_RESUME_C =  5.0f;
static constexpr uint32_t CHG_CHECK_MS      = 30UL * 1000;
static constexpr uint32_t CHG_FIRST_RETRY_MS = 1000;
static constexpr uint32_t CHG_FIRST_GRACE_MS = 10000;
// The first temperature check must command/verify explicitly: the charger
// keeps its state across ESP32 resets. Only matching read-back confirms it.
static pmu_read::ChargeState gChargeState = pmu_read::ChargeState::Unconfirmed;
static bool     gChargeTargetVerified = false;
static bool     gEarlyChargeDisabled = true;
static bool     gEarlyChargeTimeoutPending = false;
static bool     gChargeChecked = false;
static bool     gChargeFirstResolved = false; // plausible read OR grace exhausted; never reopens on rollover
static uint32_t gChargeFirstMs = 0;
static bool     gChargePauseRequested = false; // hysteresis follows finite temperature decisions only
static uint8_t  gChargeFailures = 0;
static constexpr uint8_t CHG_FAILURE_LIMIT = 3;
static constexpr uint8_t CHG_STARTUP_ATTEMPTS = 3;
static constexpr uint32_t CHG_DISABLE_WAIT_MS = 5000;
static constexpr uint32_t CHG_DISABLE_RETRY_MS = 100;
static uint32_t gChargeCheckT0 = 0;

static bool disableChargeVerified(unsigned attempts) {
    for (unsigned i = 0; i < attempts; ++i) {
        PMU.disableCellbatteryCharge();
        if (pmu_read::chargeState(PMU.readRegister(XPOWERS_AXP2101_CHARGE_GAUGE_WDT_CTRL)) ==
            pmu_read::ChargeState::Paused) return true;
        if (i + 1 < attempts) delay(10);
    }
    return false;
}

static bool disableChargeBounded(uint32_t windowMs, uint32_t retryMs) {
    const uint32_t start = millis();
    for (;;) {
        if (disableChargeVerified(1)) return true;
        feedLoopWatchdogProgress(); // bounded startup retry before storage
        if (uint32_t(millis() - start) >= windowMs) return false;
        vTaskDelay(pdMS_TO_TICKS(retryMs));
    }
}

static bool verifyChargeTarget4V1(unsigned attempts, bool forceWrite = false) {
    if (!forceWrite &&
        pmu_read::chargeTargetMatches(PMU.readRegister(XPOWERS_AXP2101_CV_CHG_VOL_SET),
                                      XPOWERS_AXP2101_CHG_VOL_4V1)) {
        gChargeTargetVerified = true;
        return true;
    }
    for (unsigned i = 0; i < attempts; ++i) {
        if (PMU.setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V1) &&
            pmu_read::chargeTargetMatches(PMU.readRegister(XPOWERS_AXP2101_CV_CHG_VOL_SET),
                                          XPOWERS_AXP2101_CHG_VOL_4V1)) {
            gChargeTargetVerified = true;
            return true;
        }
        if (i + 1 < attempts) delay(10);
    }
    gChargeTargetVerified = false;
    return false;
}

static float readChargeAir() {
    // Production Wire readiness is independent of OLED communication.
    if (!gChargeAirPowered || !gProductionWireReady ||
        !gChargeAirSensor.trigger(Wire, millis())) return NAN;
    // Yield for the 5 ms forced conversion, plus one tick of rounding margin.
    // At 9600 baud this wait fits well within the 4096-byte GPS RX buffer.
    // Sensor aborts on its first I2C error (Wire's timeout is 10 ms).
    delay(6);
    int32_t centiC;
    if (!gChargeAirSensor.finish(Wire, millis(), centiC)) return NAN;
    const float air = centiC / 100.0f;
    return charge_temperature::plausibleAir(air) ? air : NAN;
}

static void serviceChargeTemp() {
    uint32_t now = millis();
    if (gChargeChecked && uint32_t(now - gChargeCheckT0) <
        (gChargeFirstResolved ? CHG_CHECK_MS : CHG_FIRST_RETRY_MS)) return;
    gChargeCheckT0 = now;
    if (!gChargeChecked) gChargeFirstMs = now;
    gChargeChecked = true;
    bool first = !gChargeFirstResolved; // no decision made yet this boot

    float die = PMU.getTemperature();
    // XPowersLib AXP2101: 22 + (7274 - raw) / 20. Raw zero is 385.7 C,
    // consistent with the cold-start ADC not having completed a conversion.
    // Treat implausible values exactly like a failed read, including debug.
    if (!charge_temperature::plausible(die)) die = NAN;
    if (std::isfinite(die) || uint32_t(now - gChargeFirstMs) >= CHG_FIRST_GRACE_MS)
        gChargeFirstResolved = true;
    bool firstGrace = !gChargeFirstResolved;
    // Debug reuses this check's samples, including NAN on failure.
    const bool dieChanged = std::isfinite(die) != std::isfinite(gDebugTempDie);
    gDebugTempDie = die;
    gDebugTempDieMs = now;
    const float air = readChargeAir();
    const bool airAvailable = std::isfinite(air);
    if (airAvailable != std::isfinite(gChargeAirC) || dieChanged) {
        if (airAvailable) {
            Serial.println(std::isfinite(die) ? "Charge guard: using both sensors."
                                             : "Charge guard: board air available, die unreadable.");
        } else {
            Serial.println(std::isfinite(die) ? "Charge guard: using die only."
                                             : "Charge guard: no usable sensor readings.");
        }
    }
    gChargeAirC = air;
    const auto decision = charge_temperature::evaluate(
        die, air, gChargePauseRequested,
        CHG_HOT_PAUSE_C, CHG_HOT_RESUME_C, CHG_COLD_PAUSE_C, CHG_COLD_RESUME_C, DIE_OFFSET_C);
    const bool pause = decision.pause;
    // A missing die blocks charging. Only plausible samples create hot/cold history.
    gChargePauseRequested = decision.nextPauseRequested;

    if (!gEarlyChargeDisabled) {
        gEarlyChargeDisabled = disableChargeVerified(1);
        if (gEarlyChargeDisabled) gChargeState = pmu_read::ChargeState::Paused;
    }
    // Require a verified 4.1 V target before enabling charging, and re-verify
    // whenever unverified or temperature permits charging.
    if (!gChargeTargetVerified || !pause) verifyChargeTarget4V1(1);
    const bool targetOk = gChargeTargetVerified;
    const auto intended = (pause || !targetOk) ? pmu_read::ChargeState::Paused : pmu_read::ChargeState::Charging;
    if (!gEarlyChargeDisabled) {
        gChargeState = pmu_read::ChargeState::Unconfirmed;
        if (gChargeFailures < CHG_FAILURE_LIMIT) ++gChargeFailures;
        Serial.printf("Charge control unconfirmed; retrying in %lu s.\n",
            (unsigned long)((firstGrace ? CHG_FIRST_RETRY_MS : CHG_CHECK_MS) / 1000));
    } else if (gChargeState != intended) {
        if (intended == pmu_read::ChargeState::Paused) PMU.disableCellbatteryCharge();
        else PMU.enableCellbatteryCharge();
        // The void XPowersLib commands discard their write result. A readable
        // matching bit is the only evidence that the intended state took effect.
        auto actual = pmu_read::chargeState(PMU.readRegister(XPOWERS_AXP2101_CHARGE_GAUGE_WDT_CTRL));
        gChargeState = actual == intended ? intended : pmu_read::ChargeState::Unconfirmed;
        if (gChargeState == pmu_read::ChargeState::Unconfirmed || !targetOk) {
            if (gChargeFailures < CHG_FAILURE_LIMIT) ++gChargeFailures;
            Serial.printf(gChargeState == pmu_read::ChargeState::Unconfirmed ?
                "Charge control unconfirmed; retrying in %lu s.\n" :
                "Charge target 4.1 V unconfirmed; keeping charging off, retrying in %lu s.\n",
                (unsigned long)((firstGrace ? CHG_FIRST_RETRY_MS : CHG_CHECK_MS) / 1000));
        } else {
            gChargeFailures = 0;
            char boardAir[24] = "";
            if (std::isfinite(air)) snprintf(boardAir, sizeof boardAir, ", board air %.1f C", air);
            if (pause && !firstGrace) {
                const char* airReason = decision.air.hot ? "board air too hot" :
                    decision.air.cold ? "board air too cold" : "";
                if (decision.unreadable) {
                    Serial.printf("Charging paused: die unreadable%s%s%s\n",
                                  *airReason ? ", " : "", airReason, boardAir);
                } else {
                    const char* dieReason = decision.die.hot ? "die estimate too hot" :
                        decision.die.cold ? "die estimate too cold" : "";
                    Serial.printf("Charging paused: %s%s%s (die %.1f C, battery ~%.0f C%s)\n",
                                  dieReason, *dieReason && *airReason ? ", " : "", airReason,
                                  die, die - DIE_OFFSET_C, boardAir);
                }
            } else if (!pause) {
                Serial.printf(first ? "Charge guard: die %.1f C (battery ~%.0f C%s), charging on.\n"
                                    : "Charging resumed (die %.1f C, battery ~%.0f C%s)\n",
                              die, die - DIE_OFFSET_C, boardAir);
            }
        }
    } else if (!targetOk) {
        if (gChargeFailures < CHG_FAILURE_LIMIT) ++gChargeFailures;
        Serial.printf("Charge target 4.1 V unconfirmed; keeping charging off, retrying in %lu s.\n",
            (unsigned long)((firstGrace ? CHG_FIRST_RETRY_MS : CHG_CHECK_MS) / 1000));
    } else {
        gChargeFailures = 0;
    }

    if (gJournalReady) {
        // E2004/E2005 describe a required pause, not a confirmed charger state.
        // After startup grace, board air can raise a condition on its own.
        // Clearing requires a usable die reading. Context uses the measured die.
        if (!firstGrace) {
            for (auto code : {diagnostics::Code::CHARGE_HOT, diagnostics::Code::CHARGE_COLD}) {
                const bool active = code == diagnostics::Code::CHARGE_HOT ? decision.hot() : decision.cold();
                if (decision.unreadable && !active) continue;
                gLoopFaults.event(code, now);
                if (!decision.unreadable) gLoopFaults.integer("temperature_mc", int(die * 1000));
                gLoopFaults.condition(active);
            }
        }
        if (!firstGrace) gLoopFaults.event(diagnostics::Code::CHARGE_TEMP_UNREADABLE, now).condition(decision.unreadable);
        const bool controlConfirmed = targetOk && gChargeState != pmu_read::ChargeState::Unconfirmed;
        if (gEarlyChargeTimeoutPending) {
            gLoopFaults.event(diagnostics::Code::CHARGE_CONTROL_FAILED, now).condition(true);
            gEarlyChargeTimeoutPending = false;
        } else if (controlConfirmed || gChargeFailures >= CHG_FAILURE_LIMIT) {
            gLoopFaults.event(diagnostics::Code::CHARGE_CONTROL_FAILED, now).condition(gChargeFailures >= CHG_FAILURE_LIMIT);
        }
    }
    // Charging was already commanded off during the retries, so the state
    // block above prints nothing when the window ends without a reading.
    if (first && !firstGrace && decision.unreadable)
        Serial.printf("Charge guard: no plausible die temperature in the first %lu s; charging stays off.\n",
                      (unsigned long)(CHG_FIRST_GRACE_MS / 1000));
}

// Once USB power has been off for VBUS_OFF_CONFIRM_MS, the car is off:
// finalize the trip cleanly but keep running on battery -- we'll upload
// next time we're home. Re-reads the level in case an INSERT interrupt was
// missed.
static void confirmVbusOff() {
    if (!gVbusOffPending || millis() - gVbusOffT0 < VBUS_OFF_CONFIRM_MS ||
        uint32_t(millis() - gVbusOffReadMs) < VBUS_RETRY_MS) return;
    gVbusOffReadMs = millis();
    VbusState state = vbusState();
    if (state == VbusState::Unknown) return; // pending; one read attempt per second
    gVbusOffPending = false;
    if (state == VbusState::Present) return;
    Serial.println("VBUS off for 10 s -- car off: finalizing trip, staying awake.");
    gVbusLost = true;
    if (gTripPath[0]) endTrip();
    else if (gState == ARMING) {
        // A confirmed car-off also cancels a start that never opened a file.
        gState = IDLE;
        armBufReset();
        gPendCount = gPendHead = 0;
    }
}

// =================================================================
// Networking task (core 0): upload finished trips when parked at home
// =================================================================
static void observeNetworkStack(unsigned remaining) {
    if (gJournalReady) gNetFaults.event(diagnostics::Code::NET_STACK_LOW, millis()).integer("free_bytes", min(remaining, 1048576u))
        .condition(remaining < NET_STACK_WARN_BYTES);
}

static void reportNetworkStack(const char* phase) {
    // The watermark remembers the deepest call, including HTTP internals
    // that have already returned. Call only from the network task itself.
    unsigned remaining = (unsigned)uxTaskGetStackHighWaterMark(nullptr);
    observeNetworkStack(remaining);
    Serial.printf("Net stack (%s): minimum free %u / %u bytes%s\n",
                  phase, remaining, (unsigned)NET_STACK_BYTES,
                  remaining < NET_STACK_WARN_BYTES ? " -- WARNING: low headroom" : "");
}

static bool homeApInRange() {
    int16_t n = WiFi.scanNetworks(false, false, false, 150);
    bool found = false;
    for (int i = 0; i < n; ++i) {
        if (WiFi.SSID(i) != WIFI_SSID) continue;
#if USE_BSSID_FILTER
        if (memcmp(WiFi.BSSID(i), WIFI_BSSID, 6) != 0) continue;
#endif
        found = true;
        break;
    }
    // Also release an empty/failed scan, and never keep pointers into its
    // results (including BSSID) after this call.
    WiFi.scanDelete();
    // A failed/aborted scan has not observed absence. No per-scan events.
    if (gJournalReady && !found && n >= 0 && !gNetAbort.load()) gNetFaults.homeApAbsent();
    return found;
}

static bool connectWifi() {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
#if USE_BSSID_FILTER
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD, 0, WIFI_BSSID, true);
#else
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
#endif
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && !gNetAbort.load() && millis() - t0 < 15000) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    bool joined = WiFi.status() == WL_CONNECTED;
    if (gJournalReady && !gNetAbort.load()) {
        gJoinFailures = joined ? 0 : min(unsigned(gJoinFailures) + 1, 255u);
        gNetFaults.event(diagnostics::Code::WIFI_JOIN_FAILED, millis()).integer("attempts", gJoinFailures).condition(!joined);
    }
    return joined;
}

static void uploadDiagnostics(int status) {
    if (!gJournalReady || gNetAbort.load()) return; // planned shutdown is not a transport fault
    diagnostics::Code code = status <= 0 ? diagnostics::Code::UPLOAD_TRANSPORT_FAILED : status == 401 ? diagnostics::Code::UPLOAD_AUTH_FAILED : status == 413 ? diagnostics::Code::UPLOAD_TOO_LARGE :
                    status == 400 ? diagnostics::Code::UPLOAD_INVALID : status == 409 ? diagnostics::Code::UPLOAD_CONFLICT :
                    status >= 500 && status <= 599 ? diagnostics::Code::UPLOAD_SERVER_FAILED : diagnostics::Code::UPLOAD_HTTP_OTHER;
    if (status <= 0) gTransportFailures = min(unsigned(gTransportFailures) + 1, 255u);
    if (status == 200) gTransportFailures = 0;
    for (auto c : diagnostics::kHttpFaultCodes) {
        // A different error class is not evidence of recovery. Keep each
        // episode until an actual HTTP 200, with context from that observation.
        if (status != 200 && c != code) continue;
        gNetFaults.event(c, millis()).enumeration("target", "trip");
        if (c == diagnostics::Code::UPLOAD_TRANSPORT_FAILED) gNetFaults.integer("attempts", gTransportFailures);
        else if (status >= 100 && status <= 599) gNetFaults.integer("http_status", status);
        // A non-HTTP positive library result has no valid status measurement.
        gNetFaults.condition(status != 200);
    }
}

// Opportunistic SNTP while already connected. A plausible RTC date is not
// evidence of synchronization: deep sleep carries that clock, including drift.
// Only an actual completion from this attempt makes its timestamps trusted.
static void trySntp() {
    if (gClockSet.load()) return;
    if (!network_time::kUseServer1 && !network_time::kUseServer2) return;
    esp_sntp_stop();
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    esp_sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    configTime(0, 0, network_time::server1(), network_time::server2());
    uint32_t start = millis();
    while (!gClockSet.load() && !gNetAbort.load() && millis() - start < 5000) {
        if (esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            gDiagnosticClock.trusted(diagnostics::EventTimeSource::Sntp, millis());
            gClockSet.store(true);
            Serial.println("System clock set from NTP.");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    // No background SNTP writes after the attempt, including if GPS won.
    esp_sntp_stop();
}

// Caller holds the FS mutex. Accept an already-open directory entry too,
// so queue selection can skip incomplete files without a recursive lock.
static bool isCompleteFile(File& f) { return f && checkGpxTail(f) == GpxTail::Complete; }

static bool isComplete(fs::FS& storage, const char* path) {
    FS_LOCK();
    if (!tripStoreAvailable(storage)) { FS_UNLOCK(); return false; }
    File f = storage.open(path, FILE_READ);
    bool ok = isCompleteFile(f);
    if (f) f.close();
    FS_UNLOCK();
    return ok;
}

// Stream proxy that takes the FS mutex only for the duration of each
// individual chunk read. The old code held the mutex across the whole
// http.sendRequest() (up to ~15 s): if a new trip started during an
// upload, core 1 blocked in writeOrBufferTrkpt() and the 2 KB GPS UART
// buffer (~2 s at 9600 baud) overflowed, dropping fixes. HTTPClient
// reads ~1.4 KB per chunk, so each lock hold is now milliseconds and
// the GPS task interleaves freely. The file being uploaded is always
// finalized and never the active trip, so per-chunk locking is safe.
// available() returns -1 once gNetAbort is set: HTTPClient then stops
// sending and fails the request, so a cut-off upload ends within a chunk.
class LockedFileStream : public Stream {
    File& _f;
    size_t _remaining;
    bool _replyStarted = false;
    uint32_t _replyStartMs = 0;
public:
    LockedFileStream(File& f, size_t size) : _f(f), _remaining(size) {}
    int available() override {
        // Core 3.3.11's HTTPClient checks available() again AFTER the final
        // socket write, before testing its remaining length and reading the
        // response. Recording EOF here includes the last socket write in
        // send time, unlike timing the final filesystem read.
        if (!_remaining && !_replyStarted) { _replyStarted = true; _replyStartMs = millis(); }
        if (gNetAbort.load()) return -1;
        FS_LOCK(); int n = _f.available(); FS_UNLOCK(); return n;
    }
    int read() override {
        FS_LOCK(); int c = _f.read(); FS_UNLOCK();
        if (c >= 0 && _remaining) --_remaining;
        return c;
    }
    size_t readBytes(char* buf, size_t len) override {
        FS_LOCK(); size_t n = _f.read((uint8_t*)buf, len); FS_UNLOCK();
        _remaining -= min(n, _remaining);
        return n;
    }
    int peek() override {
        FS_LOCK(); int c = _f.peek(); FS_UNLOCK(); return c;
    }
    size_t write(uint8_t) override { return 0; }   // read-only proxy
    uint32_t replyWaitMs(uint32_t ended) const { return _replyStarted ? uint32_t(ended - _replyStartMs) : 0; }
};

// HTTPClient polls the socket between response lines and Stream::timedRead()
// polls read() within a line. Stop both paths from the socket's owning task.
class TripUploadClient : public WiFiClient {
    bool abortIfRequested() {
        if (!gNetAbort.load()) return false;
        Stream::setTimeout(0);
        stop();
        return true;
    }
public:
    int available() override { return abortIfRequested() ? 0 : WiFiClient::available(); }
    uint8_t connected() override { return abortIfRequested() ? 0 : WiFiClient::connected(); }
    int read() override { return abortIfRequested() ? -1 : WiFiClient::read(); }
};

static bool uploadFile(fs::FS& storage, const char* path) {
    String url = String("http://") + SERVER_HOST + ":" + String(SERVER_PORT) + "/upload";
    TripUploadClient client;
    HTTPClient http;

    FS_LOCK();
    if (gNetAbort.load() || !tripStoreAvailable(storage)) { FS_UNLOCK(); return false; }
    File f = storage.open(path, FILE_READ);
    if (!f) {
        FS_UNLOCK();
        debugUpload(-1);
        return false;
    }
    gTripUploadFileClosed.store(false);
    size_t sz = f.size();
    FS_UNLOCK();

    LockedFileStream body(f, sz);
    http.begin(client, url);
    http.setConnectTimeout(TRIP_CONNECT_TIMEOUT_MS);
    http.setTimeout(TRIP_REPLY_TIMEOUT_MS);
    http.addHeader("Content-Type", "application/gpx+xml");
    http.addHeader("Authorization", String("Bearer ") + AUTH_TOKEN);
    http.addHeader("X-Device-Id", DEVICE_ID);
    // No X-Trip-Id, by design: the server names the trip by its GPX start
    // time. Don't send the local name -- its NVS counter can reset and
    // reuse a name, the server answers a reused id holding different GPX
    // with 409, and a 409 stays queued, retried indefinitely.

    // Size and time go in the log so a real upload shows the link speed:
    // the server's worker timeout (900 s) bounds how slow it can be.
    uint32_t t0 = millis();
    int code = http.sendRequest("POST", &body, sz);
    // An interrupted partial header line can look like the header terminator
    // to HTTPClient. Require an uninterrupted response before deleting.
    if (gNetAbort.load()) code = -1;
    uint32_t ended = millis();
    uint32_t elapsed = ended - t0;
    uint32_t replyMs = body.replyWaitMs(ended);
    float sendSecs = (elapsed - replyMs) / 1000.0f;
    float replySecs = replyMs / 1000.0f;
    http.end();
    if (code == 200) serverContact();
    uploadDiagnostics(code);
    float secs = elapsed / 1000.0f;
    reportNetworkStack("after HTTP upload");

    FS_LOCK();
    f.close();
    gTripUploadFileClosed.store(true);
    bool ok = (code == 200);
    // 400 (malformed GPX) and 413 (too large) mean the server read this
    // file and rejected it: resending the same bytes can never succeed, and
    // retrying forever burns battery and radio time. Set it
    // aside as .bad -- kept for inspection, ignored by uploads and fsck.
    // Every other failure (401 token mismatch, 404 wrong host/port, 5xx,
    // network errors) is a fixable setup or server problem, not this
    // file's fault, so those stay queued.
    bool rejected = (code == 400 || code == 413);
    bool setAside = false;
    bool deleted = false;
    if (ok) {
        deleted = storage.remove(path);
    } else if (rejected) {
        String bad = String(path) + ".bad";
        setAside = storage.rename(path, bad.c_str());
    }
    FS_UNLOCK();

    debugUpload(code);
    if (ok && !deleted) {
        // HTTP success still clears upload backoff; the queued copy may retry.
        Serial.printf("Upload %s (%u B, %.1f s) -> HTTP 200, but deleting the local file failed "
                      "(will re-upload; the server ignores identical copies); send %.1f s, reply %.1f s\n",
                      path, (unsigned)sz, secs, sendSecs, replySecs);
    } else if (ok) {
        Serial.printf("Upload %s (%u B, %.1f s) -> HTTP 200 (deleted); send %.1f s, reply %.1f s\n",
                      path, (unsigned)sz, secs, sendSecs, replySecs);
    } else if (rejected) {
        Serial.printf("ERROR: upload %s (%u B, %.1f s) -> HTTP %d: server rejected the file -- %s; send %.1f s, reply %.1f s\n",
                      path, (unsigned)sz, secs, code,
                      setAside ? "kept as .bad, not retried" : "rename failed, will retry", sendSecs, replySecs);
    } else {
        Serial.printf("Upload %s (%u B, %.1f s) -> HTTP %d (will retry); send %.1f s, reply %.1f s\n",
                      path, (unsigned)sz, secs, code, sendSecs, replySecs);
    }
    return ok;
}

// Collect names of complete, non-active trip files, then upload each.
// Any successful upload resets the network retry delay, even if a later
// file fails or a sleep request stops the batch.
static size_t gSdUploadOffset = 0, gFlashUploadOffset = 0; // core 0 only

// The offset is a directory ordinal, so skipping earlier entries need not
// reopen their GPX tails. No directory handle survives a batch's mutations.
static int collectUploadBatch(fs::FS& storage, size_t offset, String (&pending)[16], size_t& next) {
    int count = 0;
    File dir = storage.open(TRIP_DIR);
    if (!dir || !dir.isDirectory()) return 0;
    size_t ordinal = 0;
    while (count < 16 && !gNetHold.load() && !gNetAbort.load()) {
        File entry = dir.openNextFile();
        if (!entry) break;
        if (ordinal++ < offset) continue;
        String name = tripEntryPath(entry);
        if (name.endsWith(".gpx") &&
            (&storage != gTripFS || gTripPath[0] == 0 || name != String(gTripPath)) &&
            isCompleteFile(entry)) {
            pending[count++] = name;
        }
    }
    dir.close();
    next = count == 16 ? ordinal : 0;
    return count;
}

static bool uploadPending(fs::FS& storage) {
    String pending[16];
    size_t& offset = &storage == &SD ? gSdUploadOffset : gFlashUploadOffset;
    size_t next = 0;

    FS_LOCK();
    if (!tripStoreAvailable(storage)) { FS_UNLOCK(); return false; }
    int count = collectUploadBatch(storage, offset, pending, next);
    if (!count && offset && !gNetHold.load() && !gNetAbort.load()) {
        offset = 0;
        count = collectUploadBatch(storage, offset, pending, next);
    }
    FS_UNLOCK();

    // A sleep request (gNetHold) lets the current file finish, then stops.
    bool uploaded = false;
    for (int i = 0; i < count && !gNetHold.load() && !gNetAbort.load() && tripStoreAvailable(storage); ++i) {
        if (isComplete(storage, pending[i].c_str())) {
            if (uploadFile(storage, pending[i].c_str())) uploaded = true;
        }
    }
    if (!gNetHold.load() && !gNetAbort.load()) offset = next;
    return uploaded;
}

static bool hasPending(fs::FS& storage) {
    // Preserved incomplete files need recovery, not radio work. Scan past
    // them so a complete trip later in directory order is still found.
    bool found = false;
    FS_LOCK();
    if (!tripStoreAvailable(storage)) { FS_UNLOCK(); return false; }
    File dir = storage.open(TRIP_DIR);
    if (dir && dir.isDirectory()) {
        File e = dir.openNextFile();
        while (e && !gNetHold.load() && !gNetAbort.load()) {
            String name = tripEntryPath(e);
            if (name.endsWith(".gpx") &&
                (&storage != gTripFS || gTripPath[0] == 0 || name != String(gTripPath)) &&
                isCompleteFile(e)) {
                found = true;
                break;
            }
            e = dir.openNextFile();
        }
    }
    if (dir) dir.close();
    FS_UNLOCK();
    return found;
}

static bool uploadPending() {
    // Separate batches prevent a large SD queue from starving old flash
    // trips. A filename can exist on both stores: every operation keeps its
    // filesystem identity, and only the recording store has an active file.
    bool uploaded = false;
    if (gSdMounted && !gSdUnavailable.load()) uploaded = uploadPending(SD);
    if (tripStoreAvailable(LittleFS)) uploaded = uploadPending(LittleFS) || uploaded;
    return uploaded;
}

static bool hasPending() {
    return (tripStoreAvailable(SD) && hasPending(SD)) ||
           (tripStoreAvailable(LittleFS) && hasPending(LittleFS));
}

#include "diag_worker.h"

// Only the network task scans: once per ~30 s cycle, and again after an
// upload batch. gNetBusy protects unmount; per-entry FS locking lets GPS
// writes interleave even with a large SD backlog. Count complete files on
// BOTH stores, excluding .bad/.tmp and the still-incomplete current trip.
static unsigned debugPendingCount(fs::FS& storage) {
    unsigned count = 0;
    FS_LOCK();
    if (!tripStoreAvailable(storage)) { FS_UNLOCK(); return 0; }
    File dir = storage.open(TRIP_DIR);
    bool directory = dir && dir.isDirectory();
    FS_UNLOCK();
    if (directory) {
        while (debugMode() && !gNetHold.load() && !gNetAbort.load() && tripStoreAvailable(storage)) {
            FS_LOCK();
            File e = dir.openNextFile();
            bool end = !e;
            if (e) {
                if (tripEntryPath(e).endsWith(".gpx") && isCompleteFile(e)) ++count;
                e.close();
            }
            FS_UNLOCK();
            if (end || count >= 999) break;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    FS_LOCK();
    if (dir) dir.close();
    FS_UNLOCK();
    return count;
}

static void refreshDebugPending() {
    unsigned count = 0;
    if (gSdMounted && !gSdUnavailable.load()) count += debugPendingCount(SD);
    if (tripStoreAvailable(LittleFS)) count += debugPendingCount(LittleFS);
    if (!debugMode() || gNetHold.load() || gNetAbort.load()) return; // partial count is unknown
    portENTER_CRITICAL(&gDebugNetMux);
    gDebugNet.pending = (int)count;
    portEXIT_CRITICAL(&gDebugNetMux);
}

// One pass of the network task. gNetBusy covers everything that touches
// WiFi or the filesystem, and is raised before gNetHold is read (see the
// handshake note at the globals).
static void netCycle() {
    contactUptime(); // extend millis across wrap while the awake task ticks
    gNetBusy.store(true);
    if (!gNetHold.load()) {
        if (debugMode()) refreshDebugPending();
        // A trip just ended, so the car may be parked at home: try now,
        // whatever the backoff reached while driving or parked elsewhere.
        if (gNetRetryNow.exchange(false)) gNetRetryMs = 0;
        bool pending = hasPending();
        // A scan interrupted by sleep/abort has not proved the queue empty.
        if (gNetHold.load() || gNetAbort.load()) {
            gNetBusy.store(false);
            return;
        }
        if (!pending) gNetRetryMs = 0;
        bool tripDue = pending && (gNetRetryMs == 0 || millis() - gNetLastAttemptMs >= gNetRetryMs);
        bool diagnosticsDue = !pending && eventsDue();
        if (tripDue || diagnosticsDue) {
            bool uploaded = false;
            const char* miss = nullptr;
            int joinStatus = -1;
            debugWifi(DebugWifi::Scan);
            bool homeFound = homeApInRange();
            debugWifi(homeFound ? DebugWifi::Join : DebugWifi::Off);
            if (!homeFound) {
                miss = "home WiFi not found";
            } else if (!connectWifi()) {
                miss = "couldn't join home WiFi";
                joinStatus = (int)WiFi.status();  // capture before disconnect
            } else {
                debugWifi(DebugWifi::On);
                trySntp();
                if (tripDue) uploaded = uploadPending();
                drainEvents(tripDue);
                if (debugMode()) refreshDebugPending();
                if (tripDue && !uploaded) miss = "no trip uploaded";
            }
            WiFi.disconnect(true);
            WiFi.mode(WIFI_OFF);
            debugWifi(DebugWifi::Off);
            // Back off AP misses, failed joins, and server failures alike.
            // Seeing the AP alone must not undo a server-failure backoff.
            if (diagnosticsDue && (!homeFound || joinStatus >= 0)) gEventRetry.failed(millis(), -1);
            if (tripDue) {
                gNetRetryMs = uploaded ? NET_TICK_MS :
                    min((gNetRetryMs ? gNetRetryMs : NET_TICK_MS) * 2, NET_RETRY_MAX_MS);
                gNetLastAttemptMs = millis(); // diagnostics never changes GPX retry
            }
            if (miss && tripDue) {
                if (joinStatus >= 0) {
                    Serial.printf("Network: %s \"%s\" (status %d) -- next try in %lu s.\n",
                                  miss, WIFI_SSID, joinStatus, (unsigned long)(gNetRetryMs / 1000));
                } else if (!homeFound) {
                    Serial.printf("Network: %s \"%s\" -- next try in %lu s.\n",
                                  miss, WIFI_SSID, (unsigned long)(gNetRetryMs / 1000));
                } else {
                    Serial.printf("Network: %s -- next try in %lu s.\n",
                                  miss, (unsigned long)(gNetRetryMs / 1000));
                }
            }
            reportNetworkStack("after network cycle");
        }
    }
    gNetBusy.store(false);
}

static void networkTask(void*) {
    reportNetworkStack("task start");
    for (;;) {
        serviceJournal(); // one record, zero-wait lock, releases before networking
        // Check after maintenance even with no trips/AP to trigger netCycle's
        // existing log points. No serial output or per-slice scan is needed.
        observeNetworkStack((unsigned)uxTaskGetStackHighWaterMark(nullptr));
        netCycle();
        // Preserve the network cadence while allowing shutdown handoff and
        // bounded journal slices during the old 30-second idle delay.
        uint32_t idleStart = millis();
        while (millis() - idleStart < NET_TICK_MS) {
            vTaskDelay(pdMS_TO_TICKS(100));
            serviceJournal();
        }
    }
}

// =================================================================
// GPS receiver configuration (u-blox UBX protocol, started at boot)
// =================================================================
// Apply one RAM-only VALSET at every boot rather than rely on retained
// settings. One ACK covers the whole configuration, so late CFG-MSG ACKs
// cannot be mistaken for replies to a different setting.

// Frame: B5 62 | class id | length (LE16) | payload | Fletcher-8 checksum
// over class..payload.
static void ubxSend(uint8_t cls, uint8_t id, const uint8_t* payload, uint16_t len) {
    uint8_t hdr[6] = { 0xB5, 0x62, cls, id, (uint8_t)(len & 0xFF), (uint8_t)(len >> 8) };
    uint8_t a = 0, b = 0;
    for (int i = 2; i < 6; ++i)    { a += hdr[i];     b += a; }
    for (uint16_t i = 0; i < len; ++i) { a += payload[i]; b += a; }
    GPSSerial.write(hdr, sizeof(hdr));
    GPSSerial.write(payload, len);
    GPSSerial.write(a);
    GPSSerial.write(b);
}

// Send one message and arm its deadline. Only one frame (52 bytes)
// is written per call; there is no flush or ACK wait.
static void sendGpsConfigCommand() {
    // u-blox M10 SPG 5.10 Interface description, UBX-21035062 R03:
    // 3.10.5.1: version 0, RAM layer only, two reserved zero bytes.
    // 4.9.11 / Table 19: UART1 message keys below, all U1 (one byte).
    // 4.9.12 / Tables 20, 23: DYNMODEL is E1 (one byte), AUTOMOT = 4.
    // 4.2 / 4.5: U1/E1 values occupy one byte, keys are little-endian U4,
    // no padding. No BBR/flash writes or navigation-rate changes.
    static const uint8_t p[] = {
        0x00, 0x01, 0x00, 0x00,
        0xCA, 0x00, 0x91, 0x20, 0,  // CFG-MSGOUT-NMEA_ID_GLL_UART1
        0xC0, 0x00, 0x91, 0x20, 0,  // CFG-MSGOUT-NMEA_ID_GSA_UART1
        0xB1, 0x00, 0x91, 0x20, 0,  // CFG-MSGOUT-NMEA_ID_VTG_UART1
        0xC5, 0x00, 0x91, 0x20,     // CFG-MSGOUT-NMEA_ID_GSV_UART1
        5,  // ~1 KB bursts every fifth epoch leave 9600-baud headroom
        0xAC, 0x00, 0x91, 0x20, 1,  // CFG-MSGOUT-NMEA_ID_RMC_UART1
        0xBB, 0x00, 0x91, 0x20, 1,  // CFG-MSGOUT-NMEA_ID_GGA_UART1
        0x07, 0x00, 0x91, 0x20, 1,  // CFG-MSGOUT-UBX_NAV_PVT_UART1
        0x21, 0x00, 0x11, 0x20, 4,  // CFG-NAVSPG-DYNMODEL
    };
    ubxSend(0x06, 0x8A, p, sizeof(p));
    gGpsConfig.sends++;
    gGpsConfig.sendGeneration++;
    gGpsConfig.ack = -1;
    gGpsConfig.since = millis();
    gGpsConfig.state = GPS_WAIT_ACK;
}

static void gpsConfigAttemptFailed() {
    gGpsConfig.since = millis();
    if (gGpsConfig.attempts >= GPS_CONFIG_ATTEMPTS) {
        // One give-up notice, not one per send/deadline. NAKs are separately
        // per-occurrence E3003; a final NAK is not also a timeout.
        if (gJournalReady && gGpsConfig.ack != 0)
            gLoopFaults.event(diagnostics::Code::GPS_CONFIG_TIMEOUT, millis()).integer("message_class", 0x06).integer("message_id", 0x8A).notice();
        gGpsConfig.state = GPS_CONFIG_DONE;
        gNavPvtWaitMs = millis();
        Serial.printf("WARNING: GPS not configured after %u attempts -- continuing with current receiver settings.\n",
                      (unsigned)GPS_CONFIG_ATTEMPTS);
    } else {
        gGpsConfig.state = GPS_RETRY;
        if (!gGpsConfig.retryLogged) {
            Serial.println("WARNING: GPS config incomplete -- retrying in background.");
            gGpsConfig.retryLogged = true;
        }
    }
}

static void configureGps() {
    gGpsConfig = GpsConfig();
    gGpsConfig.state = GPS_WAIT_READY;
    gGpsConfig.attempts = 1;
    gGpsConfig.since = millis();
    gGpsConfig.started = gGpsConfig.since;
    gGpsDiagStartMs = gLastNmeaMs = gIdleFixWaitMs = gGpsConfig.since;
    Serial.println("GPS: waiting for checksum-valid NMEA (up to 3 s).");
}

static void serviceGpsConfiguration() {
    if (gGpsConfig.state == GPS_RETRY) {
        if (millis() - gGpsConfig.since < GPS_CONFIG_RETRY_MS) return;
        gGpsConfig.attempts++;
        gGpsConfig.sends = 0;
        gGpsConfig.since = millis();
        gGpsConfig.state = GPS_WAIT_READY;
    }
    if (gGpsConfig.state == GPS_WAIT_READY) {
        // Any complete, checksum-valid NMEA sentence proves the receiver
        // is running; a position fix is unnecessary. A glitch byte cannot.
        if (gps.passedChecksum() > 0) {
            if (!gGpsConfig.readyLogged) {
                Serial.println("GPS ready: checksum-valid NMEA received.");
                gGpsConfig.readyLogged = true;
            }
            sendGpsConfigCommand();
        } else if (millis() - gGpsConfig.since >= GPS_READY_MS) {
            gpsConfigAttemptFailed();
        }
        return;
    }
    if (gGpsConfig.state != GPS_WAIT_ACK) return;
    if (gGpsConfig.ack == 1) {
        gGpsConfig.state = GPS_CONFIG_DONE;
        gNavPvtWaitMs = millis();
        Serial.printf("GPS configured on attempt %u (%lu ms after config start): "
                      "RMC+GGA+NAV-PVT, GSV every 5 epochs, automotive model.\n",
                      (unsigned)gGpsConfig.attempts,
                      (unsigned long)(millis() - gGpsConfig.started));
    } else if (gGpsConfig.ack == 0) {
        if (gJournalReady)
            gLoopFaults.event(diagnostics::Code::GPS_CONFIG_NACK, millis()).integer("message_class", 0x06).integer("message_id", 0x8A).notice();
        gpsConfigAttemptFailed();  // NAK: retry the same VALSET later
    } else if (millis() - gGpsConfig.since >= GPS_ACK_MS) {
        if (gGpsConfig.sends < GPS_COMMAND_SENDS) sendGpsConfigCommand();
        else gpsConfigAttemptFailed();
    }
}

// True when an RMC sentence carrying a valid fix has arrived since the last
// call. Reading value() clears the flag, so check both talker IDs each time.
static bool rmcFixArrived() {
    bool fix = false;
    if (gRmcStatusGN.isUpdated()) {
        bool valid = gRmcStatusGN.value()[0] == 'A';
        fix |= valid;
        gDebugRmcValid = valid;
        if (!valid) gLatestSpeedTrusted = false;
    }
    if (gRmcStatusGP.isUpdated()) {
        bool valid = gRmcStatusGP.value()[0] == 'A';
        fix |= valid;
        gDebugRmcValid = valid;
        if (!valid) gLatestSpeedTrusted = false;
    }
    return fix;
}

// =================================================================
// Build a Fix from the current TinyGPSPlus state
// =================================================================
static bool buildFix(Fix& fx, uint64_t rmcUtcMs) {
    if (!gps.location.isValid()) return false;
    fx.lat       = gps.location.lat();
    fx.lon       = gps.location.lng();
    fx.speedMps  = gps.speed.isValid() ? gps.speed.mps() : 0.0f;
    fx.startTrusted = gpsSpeedTrusted(true);
    fx.speedTrusted = (gState == IDLE || gState == ARMING) ? fx.startTrusted : gpsSpeedTrusted(false);
    gLatestSpeedTrusted = fx.speedTrusted;
    fx.hdop      = gps.hdop.isValid() ? gps.hdop.hdop() : 99.9f;
    fx.monoMs    = millis();
    fx.hasUtc    = rmcUtcMs != 0;
    fx.utcMs     = rmcUtcMs;
    return true;
}

// Handle each RMC as soon as it commits, including multiple epochs in one
// UART drain. ACK handling never consumes bytes on a separate read path.
// RMC carries position and speed together; GGA supplies the latest HDOP
// but must not log a second point with the previous epoch's speed.
static void receiveGpsNmea(uint8_t c) {
    gDebugGsv.encode((char)c);
    if (!gps.encode((char)c)) return;
    gLastNmeaMs = millis(); // only checksum-valid NMEA, never UBX/noise bytes
    gDebugGsv.update(millis());
    uint64_t rmcUtcMs = 0;
    setClockFromGps(&rmcUtcMs);
    if (rmcFixArrived()) {
        Fix fx;
        if (buildFix(fx, rmcUtcMs)) {
            if (gJournalReady) {
                gLoopFaults.event(diagnostics::Code::GPS_TRIP_FIX_LOST, fx.monoMs).integer("elapsed_ms", 0).condition(false);
            }
            // GPS coverage, not processing latency. Untimed fixes retain the
            // wrap-safe monotonic rule. Unsigned UTC subtraction also breaks
            // continuity on a backwards receiver-clock correction.
            if (gHaveLastFix && fixGapMs(gLastFix, fx) > SEG_GAP_MS) {
                if (gState == ACTIVE || gState == COOLDOWN) {
                    fx.newSegment = true;
                } else if (gState == ARMING) {
                    gState = IDLE;
                    armBufReset();
                }
            }
            tripFsmOnFix(fx);
        }
    }
}

static void serviceRuntimeDiagnostics() {
    if (!gJournalReady) return;
    uint32_t now = millis();
    // Ten seconds of silence is well beyond normal 1 Hz output.
    uint32_t nmeaGap = now - gLastNmeaMs;
    gLoopFaults.event(diagnostics::Code::GPS_NO_DATA, now).integer("elapsed_ms", nmeaGap).condition(nmeaGap >= 10000);
    bool recording = gState == ACTIVE || gState == COOLDOWN;
    // E3002 means no fix accurate enough to start a trip: count from the last
    // trusted fix, or GPS config start, with a fresh idle acquisition grace.
    uint32_t trustedFixGap = now - (gHaveLastFix ? gLastFix.monoMs : gGpsDiagStartMs);
    if (gState != IDLE) gIdleFixWaitMs = now;
    uint32_t idleGap = min(trustedFixGap, uint32_t(now - gIdleFixWaitMs));
    gLoopFaults.event(diagnostics::Code::GPS_NO_FIX, now).integer("elapsed_ms", idleGap);
    if (gps.satellites.isValid()) gLoopFaults.integer("satellites", min(gps.satellites.value(), uint32_t(255)));
    gLoopFaults.condition(gState == IDLE && idleGap >= 120000);
    // E3005 means positions stopped: any valid RMC counts, trusted or not,
    // so weak accuracy while parked in cooldown does not cause a trip alert.
    // Finalizing does not establish recovery; receiveGpsNmea() clears E3005
    // on a valid RMC, including after the five-minute watchdog.
    uint32_t rmcFixGap = now - gLastFixMonoMs;
    if (recording && rmcFixGap >= 30000)
        gLoopFaults.event(diagnostics::Code::GPS_TRIP_FIX_LOST, now).integer("elapsed_ms", rmcFixGap).condition(true);
    // UTC_UNAVAILABLE describes the existing trusted system-clock state, with
    // a two-minute boot allowance for GPS/SNTP. Untimed GPX points are separate.
    gLoopFaults.event(diagnostics::Code::UTC_UNAVAILABLE, now).condition(!gClockSet.load() && uint32_t(now - gGpsDiagStartMs) >= 120000);
    // Never manufacture a healthy observation at boot or during the hold.
    // No-evidence samples retain the last measured verdict; RuntimeFaults
    // supplies bounded retries/repeats and the original episode identity.
    if (gGpsAntenna.observed()) {
        gLoopFaults.event(diagnostics::Code::GPS_ANTENNA_SUSPECT, now);
        if (gAntennaRf.valid) gLoopFaults.integer("agc_pct", gAntennaRf.agcPct);
        if (gAntennaSignal.heard >= 0) gLoopFaults.integer("max_cno", gAntennaSignal.maxCno);
        gLoopFaults.condition(gGpsAntenna.active());
    }
    gLoopFaults.event(diagnostics::Code::SD_UNAVAILABLE, now).condition(!gSdMounted || sdRecordingUnavailable());
    sdFatCondition(now);
    pmuPeripheralCondition(now);
    // Check idle storage too, so a successful core-0 upload can be observed as
    // recovery on core 1 without sharing producer state across tasks.
    if (uint32_t(now - gStorageDiagMs) >= FS_CHECK_MS) {
        gStorageDiagMs = now;
        storageConditions(fsFreeBytes(), now);
    }
    serviceBatteryDiagnostics();
    gLoopFaults.event(diagnostics::Code::DISPLAY_UNAVAILABLE, now).condition(gDebugDisplayFailed || gProductionDisplayFailed);
}

static void receiveGpsByte(uint8_t c) {
    GpsUbxRx& rx = gGpsUbxRx;
    // Recover from a truncated or noise-induced UBX header. Expected ACKs
    // are 10 bytes; bound other packets to 256 payload bytes / 500 ms.
    if (rx.pos && millis() - rx.since >= 500) rx = GpsUbxRx();
    if (rx.pos == 0) {
        if (c == 0xB5) {
            rx.pos = 1; rx.since = millis();
            rx.configGeneration = gGpsConfig.state == GPS_WAIT_ACK ? gGpsConfig.sendGeneration : 0;
        }
        else receiveGpsNmea(c);
        return;
    }
    if (rx.pos == 1) {
        if (c == 0x62) rx.pos++;
        else {
            rx = GpsUbxRx();
            if (c == 0xB5) {
                rx.pos = 1; rx.since = millis();
                rx.configGeneration = gGpsConfig.state == GPS_WAIT_ACK ? gGpsConfig.sendGeneration : 0;
            }
            else receiveGpsNmea(c);
        }
        return;
    }
    if (rx.pos < 6 || rx.pos < (uint32_t)rx.len + 6) {
        rx.a += c; rx.b += rx.a;
        if (rx.pos == 2) rx.cls = c;
        else if (rx.pos == 3) rx.id = c;
        else if (rx.pos == 4) rx.len = c;
        else if (rx.pos == 5) rx.len |= (uint16_t)c << 8;
        else if (rx.pos - 6 < sizeof rx.payload) {
            size_t offset = rx.pos - 6;
            // Checksum the original bytes above, but never retain NAV-PVT
            // longitude/latitude (offsets 24..31), even in the receive buffer.
            bool coordinate = rx.cls == 0x01 && rx.id == 0x07 && offset >= 24 && offset < 32;
            rx.payload[offset] = coordinate ? 0 : c;
        }
        rx.pos++;
        if (rx.len > 256) rx = GpsUbxRx();
    } else if (rx.pos == (uint32_t)rx.len + 6) {
        rx.checksumA = (c == rx.a);
        rx.pos++;
    } else {
        // Ignore replies outside the current send window, including frames
        // started in backoff or before a resend. UBX ACK carries no attempt
        // ID: a whole delayed ACK arriving after a later identical send is
        // indistinguishable, but still acknowledges the same settings.
        if (rx.checksumA && c == rx.b && rx.cls == 0x05 && rx.len == 2 &&
            (rx.id == 0x01 || rx.id == 0x00) && rx.payload[0] == 0x06 &&
            rx.payload[1] == 0x8A && gGpsConfig.state == GPS_WAIT_ACK &&
            rx.configGeneration == gGpsConfig.sendGeneration &&
            millis() - gGpsConfig.since < GPS_ACK_MS &&
            gGpsConfig.ack < 0) {
            gGpsConfig.ack = rx.id == 0x01 ? 1 : 0;
        }
        if (rx.checksumA && c == rx.b && rx.cls == 0x01 && rx.id == 0x07 && rx.len == 92) {
            // Explicit little-endian reads avoid alignment and host-endian assumptions.
            const auto u4 = [](size_t off) -> uint32_t {
                return uint32_t(rx.payload[off]) | uint32_t(rx.payload[off + 1]) << 8 |
                       uint32_t(rx.payload[off + 2]) << 16 | uint32_t(rx.payload[off + 3]) << 24;
            };
            gNavPvt.seen = true; gNavPvt.receivedMs = millis();
            gNavPvt.iTow = u4(0); gNavPvt.valid = rx.payload[11];
            gNavPvt.fixType = rx.payload[20]; gNavPvt.flags = rx.payload[21];
            gNavPvt.numSv = rx.payload[23]; gNavPvt.hAccMm = u4(40);
            gNavPvt.gSpeedMmps = (int32_t)u4(60); gNavPvt.sAccMmps = u4(68);
            serviceGpsSpeedFallback();
        }
        if (rx.checksumA && c == rx.b && rx.cls == 0x0A && rx.id == 0x38 &&
            gDebugRfStarted && gGpsConfig.state == GPS_CONFIG_DONE)
            parseDebugMonRf(rx.payload, rx.len, gDebugRf);
        rx = GpsUbxRx();
    }
}

// =================================================================
// setup / loop
// =================================================================
static bool tripPartitionIsErased() {
    // Use the same data partition label as LittleFS, never a fixed address
    // or a sample of the partition: even its last byte could hold trip data.
    const esp_partition_t* partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, TRIP_PARTITION_LABEL);
    if (!partition || !partition->size) {
        Serial.println("LittleFS partition missing or empty; check the flashed partitions.csv.");
        return false;
    }

    uint8_t buf[1024];
    for (size_t offset = 0; offset < partition->size;) {
        size_t n = std::min(sizeof buf, (size_t)partition->size - offset);
        if (esp_partition_read(partition, offset, buf, n) != ESP_OK) {
            Serial.printf("LittleFS partition read failed at offset %u; storage preserved.\n",
                          (unsigned)offset);
            return false;
        }
        for (size_t i = 0; i < n; ++i) {
            if (buf[i] != 0xFF) {
                Serial.println("LittleFS partition contains non-erased data; storage preserved.");
                return false;
            }
        }
        offset += n;
        feedLoopWatchdogProgress(); // verified another erased block, not a wait
        delay(1);  // yield during the full-partition scan on a new board
    }
    return true;
}

static bool mountFlashStorage(bool allowProvision = true) {
    // Mount failures alone never authorize erasure. Only a successful read
    // of EVERY byte as 0xFF proves that provisioning cannot lose queued data.
    if (LittleFS.begin(false, "/littlefs", 10, TRIP_PARTITION_LABEL)) return true;
    if (allowProvision && tripPartitionIsErased()) {
        Serial.println("LittleFS partition is fully erased; provisioning trip storage.");
        if (LittleFS.format() &&
            LittleFS.begin(false, "/littlefs", 10, TRIP_PARTITION_LABEL)) return true;
        Serial.println("ERROR: LittleFS provisioning failed. "
                       "See firmware README for storage recovery.");
        return false;
    }
    Serial.println("ERROR: LittleFS mount failed. Storage preserved. "
                   "See firmware README for first-time provisioning/recovery.");
    return false;
}

static bool prepareTripDirectory(fs::FS& storage) {
    const SdWriteCheck check(tripSdFailures(storage));
    if (!storage.exists(TRIP_DIR) && !storage.mkdir(TRIP_DIR)) return false;
    File dir = storage.open(TRIP_DIR);
    bool ready = dir && dir.isDirectory();
    dir.close();
    return ready && check.ok();
}

#ifdef SD_BENCH_POWER_CUT
static bool sdBenchFatHeadersReady() {
    using sd_bench::HeaderResult;
    const auto check = sd_bench::checkFatHeaders(SD);
    switch (check.result) {
        case HeaderResult::ReadError:
            Serial.printf("SD BENCH: raw header read failed (copy %lu, 0 means boot sector).\n",
                          (unsigned long)check.copy);
            return false;
        case HeaderResult::Layout:
            Serial.println("SD BENCH: refused; the scratch card must have two FAT32 copies.");
            return false;
        case HeaderResult::ReservedEntries:
            Serial.printf("SD BENCH: FAT copy %lu reserved entries failed: FAT[0]=0x%08lx FAT[1]=0x%08lx.\n",
                          (unsigned long)check.copy, (unsigned long)check.fat0, (unsigned long)check.fat1);
            return false;
        case HeaderResult::Passed:
            return true;
    }
    return false;
}
#endif

static constexpr unsigned PMU_PERIPHERAL_ATTEMPTS = 3;
// An estimated pause to ride out transient I2C failures, not a measured timing requirement.
static constexpr uint32_t PMU_PERIPHERAL_RETRY_MS = 10;

static bool powerOffSdRail(bool warnOnFailure) {
    for (unsigned attempt = 0; attempt < PMU_PERIPHERAL_ATTEMPTS; ++attempt) {
        if (attempt) delay(PMU_PERIPHERAL_RETRY_MS);
        PMU.disableBLDO1();
        // Read-back is authoritative even if the command reported failure.
        if (pmu_read::bldo1Off(PMU.readRegister(XPOWERS_AXP2101_LDO_ONOFF_CTRL0))) return true;
    }
    if (warnOnFailure)
        Serial.printf("WARNING: microSD card power rail (BLDO1) off unconfirmed after %u attempts.\n",
                      PMU_PERIPHERAL_ATTEMPTS);
    return false;
}

#ifndef JOURNAL_HOST_TEST
bool beginMonitoredSd(uint8_t pin, SPIClass& spi, uint32_t frequency);
#endif

static bool mountSdStorage() {
    if (gStartupWatchdog.skipCard()) return false;
    // Also used for cancelled/failed shutdown recovery, under FS_LOCK and
    // gNetHold, with no live handles. Never provision or format the card.
    bool railReady = false;
    for (unsigned attempt = 0; attempt < PMU_PERIPHERAL_ATTEMPTS; ++attempt) {
        if (attempt) delay(PMU_PERIPHERAL_RETRY_MS);
        PMU.disableBLDO1();
        PMU.setBLDO1Voltage(3300);
        // Verify the voltage before enabling, even when the write failed.
        if (!pmu_read::bldo1VoltageReady(PMU.readRegister(XPOWERS_AXP2101_LDO_VOL4_CTRL)))
            continue;
        PMU.enableBLDO1();
        const int control = PMU.readRegister(XPOWERS_AXP2101_LDO_ONOFF_CTRL0);
        const int voltage = PMU.readRegister(XPOWERS_AXP2101_LDO_VOL4_CTRL);
        railReady = pmu_read::bldo1Ready(control, voltage);
        if (railReady) break;
    }
    if (!railReady) {
        const bool railOff = powerOffSdRail(/*warnOnFailure=*/false);
        Serial.printf("WARNING: microSD card power rail (BLDO1) could not be verified on at 3.3 V; "
                      "skipping mount%s.\n", railOff ? "" : "; power-off unconfirmed");
        return false;
    }
    pinMode(IMU_CS, OUTPUT);
    digitalWrite(IMU_CS, HIGH);
    pinMode(SD_CS, OUTPUT);
    digitalWrite(SD_CS, HIGH);
    delay(SD_SETTLE_MS);
    bool busReady = gSdSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
#ifdef JOURNAL_HOST_TEST
    const bool mounted = busReady && SD.begin(SD_CS, gSdSpi, SD_SPI_HZ, "/sd", 10, false);
#else
    const bool mounted = busReady && beginMonitoredSd(SD_CS, gSdSpi, SD_SPI_HZ);
#endif
    if (mounted && SD.cardType() != CARD_NONE) {
        gSdFatCheck = diagnostics::checkSdFat(
            SD, []() -> uint32_t { return millis(); }, SD_FAT_CHECK_BUDGET_MS);
        gSdFatChecked = true;
        if (gSdFatCheck != diagnostics::SdFatCheck::Passed) {
            Serial.printf("WARNING: microSD filesystem check failed (%s) -- card not used. "
                          "Check it on a PC and copy any needed files before reformatting as FAT32. "
                          "The tracker never formats it.\n", diagnostics::sdFatReason(gSdFatCheck));
        }
#ifdef SD_BENCH_POWER_CUT
        // Run the extra header check even when #783 found damage. Keep the
        // mount read-only until both checks and the owner marker pass.
        if (sdBenchFatHeadersReady() && gSdFatCheck == diagnostics::SdFatCheck::Passed) {
            if (sd_bench::hasMarker(SD)) return true;
            Serial.println("SD BENCH: refused; root SDBENCH.OK is missing, unreadable or a directory.");
        }
#else
        else {
            if (prepareTripDirectory(SD)) return true;
            Serial.println("WARNING: microSD trip directory unavailable; card preserved.");
        }
#endif
    } else {
        // SD.begin discards card type on failure; there is no card-detect
        // pin. Be explicit that absence and bus/format faults look alike.
        Serial.println("WARNING: no microSD card or mount failed -- check power/wiring and FAT32 (exFAT unsupported); card never formatted.");
    }
    SD.end();
    gSdSpi.end();
    if (mounted) vTaskDelay(pdMS_TO_TICKS(SD_POWER_OFF_SETTLE_MS));
    powerOffSdRail();
    return false;
}

static bool mountTripStorage(bool allowProvision = true, bool reportFreeSpace = true,
                             uint64_t* freeBytesOut = nullptr) {
    if (freeBytesOut) *freeBytesOut = 0;
    if (gStartupWatchdog.noStorage()) return false;
    gSdUnavailable.store(false);
    startupStage(startup_watchdog::Stage::CardMount);
#ifdef WATCHDOG_BENCH_STARTUP_HANG
    if (gStartupWatchdog.active() && !gStartupWatchdog.skipCard()) {
        Serial.println("WATCHDOG BENCH: blocking card mount until startup watchdog reset.");
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000)); // deliberately never feed
    }
#endif
    gSdMounted = mountSdStorage();
    // Keep the existing preservation-first provisioning rule for flash.
    // If flash is damaged but SD works, record to SD and preserve flash
    // for recovery; degraded service handles both stores being unavailable.
    startupStage(startup_watchdog::Stage::FlashMount);
    gFlashMounted = mountFlashStorage(allowProvision);
    gFlashTripsReady = gFlashMounted && prepareTripDirectory(LittleFS);
    if (gFlashMounted && !gFlashTripsReady)
        Serial.println("WARNING: internal flash trip directory unavailable; keeping LittleFS mounted for diagnostics.");
    gTripFS = gSdMounted ? static_cast<fs::FS*>(&SD) : static_cast<fs::FS*>(&LittleFS);
    // Degraded retry also checks SD capacity when SD is the only mounted store,
    // so a card that mounts but fails its capacity query cannot restart-loop
    // every 60 s instead of backing off.
    if (!reportFreeSpace) {
        if (gSdMounted && !gFlashTripsReady) {
            startupStage(startup_watchdog::Stage::CardSpace);
            (void)storageFreeBytes(SD);
        }
        return tripStoreAvailable(SD) || gFlashTripsReady;
    }
    uint64_t selectedFree = 0;
    if (gSdMounted) {
        startupStage(startup_watchdog::Stage::CardSpace);
        uint64_t sdFree = storageFreeBytes(SD);
        if (tripStoreAvailable(SD)) {
            selectedFree = sdFree;
            Serial.printf("Trip storage: microSD (%.2f GiB free); internal flash queue %s.\n",
                          sdFree / (1024.0 * 1024 * 1024),
                          gFlashTripsReady ? "ready" : "unavailable -- preserved for recovery");
        } else if (gFlashTripsReady) {
            gTripFS = &LittleFS;
            startupStage(startup_watchdog::Stage::FlashSpace);
            selectedFree = storageFreeBytes(LittleFS);
            Serial.printf("WARNING: microSD unavailable -- using internal flash (%.2f MiB free).\n",
                          selectedFree / (1024.0 * 1024));
        } else {
            Serial.println("ERROR: no usable trip storage; trips cannot be recorded.");
        }
    } else if (gFlashTripsReady) {
        startupStage(startup_watchdog::Stage::FlashSpace);
        selectedFree = storageFreeBytes(LittleFS);
        Serial.printf("WARNING: microSD unavailable -- using internal flash (%.2f MiB free).\n",
                      selectedFree / (1024.0 * 1024));
    } else {
        Serial.println("ERROR: no usable trip storage; trips cannot be recorded.");
    }
    if (freeBytesOut) *freeBytesOut = selectedFree;
    return tripStoreAvailable(SD) || gFlashTripsReady;
}

static int debugSatellitesUsed() {
    return gps.satellites.isValid() && gps.satellites.age() <= 15000 ?
           (int)gps.satellites.value() : -1;
}

static float debugHdop() {
    return gps.hdop.isValid() && gps.hdop.age() <= 2500 ? gps.hdop.hdop() : -1;
}

static void serviceDebugRf() {
    if (gGpsConfig.state != GPS_CONFIG_DONE) return;
    uint32_t now = millis();
    if (gDebugRfStarted) {
        if (uint32_t(now - gDebugRfPollMs) < 30000) return;
        gAntennaRf = gDebugRf;
        gAntennaSignal = gDebugGsv.signal(now);
        gGpsAntenna.update(now, gAntennaRf.valid, gAntennaRf.agcPct, gAntennaSignal);
        if (debugMode()) {
            char fix = 0;
            if ((gRmcStatusGN.isValid() && gRmcStatusGN.age() <= 2500) ||
                (gRmcStatusGP.isValid() && gRmcStatusGP.age() <= 2500))
                fix = gDebugRmcValid ? 'A' : 'V';
            char line[DEBUG_RF_LINE_BYTES];
            formatDebugRf(gDebugRf, gDebugGsv.signal(now), debugSatellitesUsed(),
                          debugHdop(), fix, line, sizeof line);
            size_t n = strlen(line);
            if (gNavPvt.seen && uint32_t(now - gNavPvt.receivedMs) <= NAV_PVT_FRESH_MS)
                snprintf(line + n, sizeof line - n, " | sAcc %.2f m/s hAcc %.1f m",
                         gNavPvt.sAccMmps / 1000.0, gNavPvt.hAccMm / 1000.0);
            else snprintf(line + n, sizeof line - n, " | sAcc -- m/s hAcc -- m");
            Serial.println(line);
        }
    }
    // First poll starts after config succeeds OR gives up. Each later poll
    // evaluates the previous interval's reply, then invalidates it. Never wait.
    gDebugRfStarted = true; gDebugRfPollMs = now;
    gDebugRf.valid = false;
    ubxSend(0x0A, 0x38, nullptr, 0);
}

static void serviceDebugTemperature() {
    if (!debugMode() || gDegraded.mode() != startup::Mode::Normal) return;
    uint32_t now = millis();
    if (uint32_t(now - gDebugTempLogMs) < 30000) return;
    gDebugTempLogMs = now;
    const auto p = debug_temperature::samplePower(PMU, now);
    char die[40] = "-- C", estimate[16] = "--";
    char bme[16] = "--", volts[16] = "--", percent[12] = "--";
    // Independent 30 s schedules can drift. Reuse the latest guard sample
    // through one guard interval plus 5 s, and report its age explicitly.
    uint32_t dieAgeMs = uint32_t(now - gDebugTempDieMs);
    if (gChargeChecked && dieAgeMs <= CHG_CHECK_MS + 5000) {
        if (std::isfinite(gDebugTempDie)) {
            snprintf(die, sizeof die, "%.1f C (%lu s)", gDebugTempDie, (unsigned long)(dieAgeMs / 1000));
            snprintf(estimate, sizeof estimate, "%.1f", gDebugTempDie - DIE_OFFSET_C);
        }
        if (std::isfinite(gChargeAirC)) snprintf(bme, sizeof bme, "%.2f", gChargeAirC);
    }
    if (p.millivolts >= 0) snprintf(volts, sizeof volts, "%.2f", p.millivolts / 1000.0);
    if (p.percent >= 0) snprintf(percent, sizeof percent, "%d", p.percent);
    const char* charging = p.status2 < 0 ? "--" : debug_temperature::isCharging(p.status2) ? "on" : "off";
    auto vbus = pmu_read::vbusState(p.status1, p.status2);
    Serial.printf("Temp: die %s, guard_est %s C, BME280 %s C, "
                  "chg %s, phase %s, batt %s V, pct %s, VBUS %s\n",
                  die, estimate, bme, charging, debug_temperature::phase(p.status2),
                  volts, percent, vbus == VbusState::Unknown ? "--" : vbus == VbusState::Present ? "1" : "0");
}

static void serviceDebugDisplay() {
    if (!debugMode()) return;
    uint32_t now = millis();
    if (!gDebugDisplayReady || now - gDebugDrawMs < 1000) return;
    gDebugDrawMs = now;
    DebugStatus s;
    static const char* states[] = {"IDLE", "ARMING", "ACTIVE", "COOLDOWN", "FINALIZING"};
    s.state = states[gState];
    s.version = firmware::kVersion;
    s.heard = gDebugGsv.signal(now).heard;
    s.used = debugSatellitesUsed();
    if (gDebugRf.valid) s.agcPct = gDebugRf.agcPct;
    s.fixAgeMs = gps.location.isValid() ? gps.location.age() : UINT32_MAX;
    s.fix = gDebugRmcValid && s.fixAgeMs <= 2500;
    s.hdop = debugHdop();
    if (s.fix && gps.speed.isValid() && gps.speed.age() <= 2500) s.mph = gps.speed.mph();
    s.speedTrusted = gLatestSpeedTrusted;
    s.trip = gTripPath[0] != 0;
    s.tripMs = now - gTripT0;
    s.tripMiles = gTripMeters / 1609.344;
    s.store = tripRecordingAvailable(*gTripFS) ? (gTripFS == &SD ? "SD" : "FLASH") : "NONE";
    s.stallCount = gGpsDrainMonitor.count();
    s.drainMaxMs = gGpsDrainMonitor.maximumMs();
    portENTER_CRITICAL(&gDebugNetMux);
    s.net = gDebugNet;
    portEXIT_CRITICAL(&gDebugNetMux);
    s.now = millis();  // snapshot upload time cannot be newer than this clock read
    s.batteryPct = PMU.getBatteryPercent();
    s.batteryV = PMU.getBattVoltage() / 1000.0f;
    s.usb = vbusState() == VbusState::Present; // unknown is display-only false
    s.charging = PMU.isCharging();
    drawDebugDisplay(s);
}

// Each source has its own accepted raise sequence and may share a code with
// another source. Cache only complete atomic snapshots; contention never clears
// a fault or invents another episode. These buffers belong solely to core 1.
static display::Condition gDisplayConditions[3][64];
static size_t gDisplayConditionCounts[3] = {};
static diagnostics::RuntimeFaults::Observation gDisplayCopy[64];
static display::Condition gDisplayMerged[64];
static const display::Output& serviceProductionDisplay(bool render = true) {
    diagnostics::RuntimeFaults* sources[] = {&gLoopFaults, &gNetFaults, &gEventFaults};
    size_t merged = 0;
    for (unsigned source = 0; source < 3; ++source) {
        size_t count = 0;
        if (sources[source]->snapshot(gDisplayCopy, 64, count)) {
            gDisplayConditionCounts[source] = count;
            for (size_t i = 0; i < count; ++i)
                gDisplayConditions[source][i] = {gDisplayCopy[i].code,
                    gDisplayCopy[i].observed ? gDisplayCopy[i].episode : 0, uint8_t(source)};
        }
        for (size_t i = 0; i < gDisplayConditionCounts[source] && merged < 64; ++i)
            gDisplayMerged[merged++] = gDisplayConditions[source][i];
    }
    uint32_t now = millis();
    // Match the debug page's 2.5 s freshness bound, plus the fix's actual
    // accuracy decision. Do not promote stale or invalid RMC speed at boot.
    bool fresh = gHaveLastFix && uint32_t(now - gLastFixMonoMs) <= 2500 &&
                 gLatestSpeedTrusted && gps.speed.isValid() && gps.speed.age() <= 2500 &&
                 gps.location.isValid() && gps.location.age() <= 2500;
    display::DisplayModel::Input input;
    input.now = now;
    input.suspended = debugMode();
    input.motion = display::motion(gVbusLost, gState == IDLE,
        gState == ARMING || gState == ACTIVE || gState == COOLDOWN,
        fresh, gps.speed.mps(), END_MPS);
    input.tripFinalized = gDisplayTripFinalized; gDisplayTripFinalized = false;
    input.userRequest = gDisplayUserRequest; gDisplayUserRequest = false;
    input.usbPowerRequest = gDisplayUsbPowerRequest; gDisplayUsbPowerRequest = false;
    input.heard = gDebugGsv.signal(now).heard;
    input.conditions = gDisplayMerged; input.count = merged;
    input.deviceId = DEVICE_ID;
    const auto& output = gDisplayModel.update(input);
    if (render) drawProductionDisplay(output);
    return output;
}

// These functions execute only on the loop task/core 1. Core 0 can only
// observe gDebugMode; it never initializes a sensor or transfers OLED pixels.
static void toggleRuntimeDebug() {
    if (gDegraded.mode() != startup::Mode::Normal) return;
    bool enabled = !debugMode();
    gDebugMode.store(enabled);
    gDisplayModel.dismiss();
    gDisplayUserRequest = gDisplayTripFinalized = false;
    gDisplayUsbPowerRequest = false;
    gModeFeedback = true; gModeFeedbackMs = millis();
    if (enabled) {
        gDebugTempLogMs = millis();
        reportEventHeap(); // current heap at debug entry, rather than a boot-time fiction
    }
    Serial.println(enabled ? "Debug mode: on" : "Debug mode: off");
    // Paint feedback now, without waiting for a later loop iteration.
    if (!gDebugDisplayFailed && !gProductionDisplayFailed) {
        if (gDisplayOwner == DisplayOwner::Debug) debugDisplayPowerSave(true);
        else productionDisplayPowerSave(true);
    }
    gDisplayOwner = DisplayOwner::Feedback;
    gProductionHaveOutput = false;
    if (!gDebugDisplayFailed && !gProductionDisplayFailed) drawDebugModeFeedback(enabled);
}

static void serviceDisplay() {
    if (gDegraded.mode() != startup::Mode::Normal) return;
    const auto& out = serviceProductionDisplay(false);
    if (gModeFeedback && uint32_t(millis() - gModeFeedbackMs) >= DEBUG_FEEDBACK_MS)
        gModeFeedback = false;
    // Either adapter failing disables the shared panel for this boot.
    if (gDebugDisplayFailed || gProductionDisplayFailed) return;
    DisplayOwner owner = gModeFeedback ? DisplayOwner::Feedback :
        (debugMode() && !out.powered ? DisplayOwner::Debug : DisplayOwner::Production);
    if (owner != gDisplayOwner) {
        if (gDisplayOwner == DisplayOwner::Debug) debugDisplayPowerSave(true);
        else productionDisplayPowerSave(true);
        if (gDebugDisplayFailed || gProductionDisplayFailed) return;
        gProductionHaveOutput = false;
        gDisplayOwner = owner;
        if (owner == DisplayOwner::Debug) {
            beginDebugDisplay(gProductionWireReady);
            gDebugDrawMs = millis() - 1000; // first frame immediately
            gDebugNeedsWake = true;
        }
    }
    if (owner == DisplayOwner::Debug) {
        serviceDebugDisplay();
        if (gDebugNeedsWake) {
            debugDisplayPowerSave(false); // only after drawing
            gDebugNeedsWake = false;
        }
    } else if (owner == DisplayOwner::Production) drawProductionDisplay(out);
}

// Shared boot producers, including failed startup's retained E2007 notice.
static void beginJournal() {
    // EventLog::begin is RAM-only. Disk journal loading is deferred to the
    // service task; this shared startup stage includes the NVS boot counter.
    startupStage(startup_watchdog::Stage::Journal);
    gJournal.~EventLog();
    new (&gJournal) diagnostics::EventLog(tripStoreAvailable(SD) ? &gSdJournalFs : nullptr,
                                         gFlashMounted ? &gFlashJournalFs : nullptr, diagnostics::uploadJournalConfig(&gRevisionState));
    gJournalBoot = diagnostics::newJournalBoot(!gStartupWatchdog.noStorage());
    gJournalReady = gJournal.begin(gJournalBoot.id, gJournalBoot.counter, firmware::kVersion);
    gJournal.setTimeProvider(stampDiagnosticTime);
    if (gJournalReady) diagnostics::submitJournalBoot(gJournal, esp_reset_reason(), gPmuStartup, millis(), gBootBattery);
    sdFatCondition(millis());
    pmuPeripheralCondition(millis());
}

static bool createFsMutex() {
    gFsMutex = xSemaphoreCreateMutex();
    if (gFsMutex) return true;
    Serial.println("ERROR: LittleFS mutex allocation failed. Restarting.");
    delay(1000);
    ESP.restart();
    return false;
}

// No core-0 worker is running when entering NoStorage or probing a retry.
static void unmountDegradedSd() {
    if (!gSdMounted) return;
    startupStage(startup_watchdog::Stage::CardMount);
    SD.end();
    gSdSpi.end();
    gSdMounted = false;
    vTaskDelay(pdMS_TO_TICKS(SD_POWER_OFF_SETTLE_MS));
    powerOffSdRail();
}

static void enterDegraded(startup::Mode mode) {
    gDegraded.begin(mode, millis());
    // Setup initialized this independent Wire adapter asleep, even if the
    // PMU or storage failed. No display service runs in the degraded loop.
    productionDisplayPowerSave(true);
    if (mode == startup::Mode::NoStorage) {
        // Keep mounted LittleFS for the journal even if it cannot record trips.
        beginJournal();
        gLoopFaults.event(diagnostics::Code::SD_UNAVAILABLE, millis()).condition(true);
        gLoopFaults.event(diagnostics::Code::LITTLEFS_UNAVAILABLE, millis()).condition(true);
        gLoopFaults.event(diagnostics::Code::NO_RECORDING_STORAGE, millis()).condition(true);
        Serial.println(gStartupWatchdog.noStorage() ?
            "DEGRADED: no trip storage; power management and charge guard active. Storage recovery disabled until next power-on." :
            "DEGRADED: no usable trip storage -- not recording trips. Power management and charge guard active. Retrying storage in 60 s.");
        // The loop retries an implausible first conversion without blocking.
        serviceChargeTemp();
    } else {
        if (mode == startup::Mode::PmuUntrusted) {
            // The only extra PMU write allowed with untrusted rail state.
            PMU.disableCellbatteryCharge();
            // Same register/bit used by XPowersLib's disable method. Read the
            // raw result so an I2C failure cannot look like a cleared bit.
            int charge = PMU.readRegister(XPOWERS_AXP2101_CHARGE_GAUGE_WDT_CTRL);
            Serial.printf("DEGRADED: LoRa rail (ALDO3) could not be verified off. Charge-disable attempted once; %s.\n",
                          charge < 0 ? "charger read-back failed, state unknown" :
                          (charge & 0x02) ? "read-back still shows charging enabled" :
                                            "read-back shows charging disabled");
        }
        if (!createFsMutex()) return;
        // Internal flash only, journal only. Never provision/format or use SD.
        startupStage(startup_watchdog::Stage::FlashMount);
        gFlashMounted = !gStartupWatchdog.noStorage() && LittleFS.begin(false, "/littlefs", 10, TRIP_PARTITION_LABEL);
        beginJournal();
        gLoopFaults.event(diagnostics::Code::PMU_INIT_FAILED, millis()).condition(true);
        Serial.println(mode == startup::Mode::PmuMissing ?
            "DEGRADED: power chip not responding -- not recording; no charge or rail control. Retrying in 60 s." :
            "DEGRADED: power chip state untrusted -- not recording; no further charge or rail control. Retrying in 60 s.");
    }
    finishStartupWatchdog(mode != startup::Mode::NoStorage); // degraded boots have a loop task too
    Serial.setTxTimeoutMs(0); // all runtime output is best-effort on both cores
}

static void degradedLoop() {
    using startup::Mode;
    const Mode mode = gDegraded.mode();
    if (mode == Mode::NoStorage) {
        pollPmu();
        serviceVbusRecheck();
        confirmVbusOff();
        serviceChargeTemp();
        serviceBatteryDiagnostics();
        pmuPeripheralCondition(millis());
        if (!gVbusLost) gIdleSince = millis();
        else if (uint32_t(millis() - gIdleSince) >= IDLE_BATT_SLEEP_MS) powerOffForVbus();
        gLoopFaults.event(diagnostics::Code::SD_UNAVAILABLE, millis()).condition(true);
        gLoopFaults.event(diagnostics::Code::LITTLEFS_UNAVAILABLE, millis()).condition(true);
        gLoopFaults.event(diagnostics::Code::NO_RECORDING_STORAGE, millis()).condition(true);
        sdFatCondition(millis());
    } else {
        gLoopFaults.event(diagnostics::Code::PMU_INIT_FAILED, millis()).condition(true);
    }
    gLoopFaults.event(diagnostics::Code::DISPLAY_UNAVAILABLE, millis()).condition(gProductionDisplayFailed);
    serviceJournal(); // single consumer; no network task in any degraded mode
    if (!(mode == Mode::NoStorage && gStartupWatchdog.noStorage()) && gDegraded.retryDue(millis())) {
        bool recovered = false;
        if (mode == Mode::NoStorage) {
            // Run the mount + capacity probe under the same 120 s per-stage
            // startup watchdog limit and RTC stage tracking as setup(), so a
            // slow FAT scan ends in backoff rather than a 60 s loop reset,
            // while a genuine hang still counts toward SkipCard/NoStorage.
            if (gLoopWatchdogArmed) armLoopWatchdog(startup_watchdog::STARTUP_WDT_TIMEOUT_MS, false);
            gStartupWatchdog.stage(startup_watchdog::Stage::CardMount);
            saveStartupWatchdog();
            unmountDegradedSd();
            // Keep an existing diagnostic mount across the trip-store probe.
            const bool keepFlashMounted = gFlashMounted;
            // No format, fsck, trip activity or journal migration on this probe.
            recovered = mountTripStorage(false, false);
            unmountDegradedSd();
            if (gFlashMounted && !keepFlashMounted) {
                LittleFS.end();
                gFlashMounted = false;
            }
            gFlashTripsReady = false;
            gStartupWatchdog.stage(startup_watchdog::Stage::None);
            saveStartupWatchdog();
            if (gLoopWatchdogArmed) armLoopWatchdog(LOOP_WDT_TIMEOUT_MS, false);
        } else {
            PmuStartupResult retry;
            // Release Wire1 before GPIO bus recovery on a later cycle.
            if (Wire1.end()) {
                recovered = beginPmuWithRecovery(Wire1, PMU, I2C_SDA, I2C_SCL, retry);
                if (recovered && mode == Mode::PmuUntrusted)
                    recovered = PMU.disableALDO3() && aldo3State() == Aldo3State::Off;
            }
        }
        if (gDegraded.retryResult(millis(), recovered)) {
            Serial.println("DEGRADED: initialization retry succeeded; restarting into normal startup checks.");
            ESP.restart();
            return;
        }
        Serial.printf("DEGRADED (%s): retry failed -- not recording trips. Retrying in %lu s.\n",
                      startup::modeText(mode), (unsigned long)(gDegraded.waitMs() / 1000));
    }
    delay(20); // yield even without UART, display or network activity
}

static bool configureGpsRail() {
    for (unsigned attempt = 0; attempt < PMU_PERIPHERAL_ATTEMPTS; ++attempt) {
        if (attempt) delay(PMU_PERIPHERAL_RETRY_MS);
        PMU.setALDO4Voltage(3300);
        // Verify the voltage before enabling, even when the write failed.
        if (!pmu_read::aldo4VoltageReady(PMU.readRegister(XPOWERS_AXP2101_LDO_VOL3_CTRL)))
            continue;
        PMU.enableALDO4();
        const int control = PMU.readRegister(XPOWERS_AXP2101_LDO_ONOFF_CTRL0);
        const int voltage = PMU.readRegister(XPOWERS_AXP2101_LDO_VOL3_CTRL);
        if (pmu_read::aldo4Ready(control, voltage)) return true;
    }
    Serial.printf("WARNING: GPS rail (ALDO4) 3.3 V/on setup unconfirmed after %u attempts.\n",
                  PMU_PERIPHERAL_ATTEMPTS);
    return false;
}

static bool configurePmuMeasurements() {
    for (unsigned attempt = 0; attempt < PMU_PERIPHERAL_ATTEMPTS; ++attempt) {
        if (attempt) delay(PMU_PERIPHERAL_RETRY_MS);
        PMU.enableTemperatureMeasure();
        PMU.enableVbusVoltageMeasure();
        PMU.enableSystemVoltageMeasure();
        const int adc = PMU.readRegister(XPOWERS_AXP2101_ADC_CHANNEL_CTRL);
        if (pmu_read::pmuMeasurementsReady(adc)) return true;
    }
    Serial.printf("WARNING: PMU temperature/VBUS/system voltage measurement setup unconfirmed after %u attempts.\n",
                  PMU_PERIPHERAL_ATTEMPTS);
    return false;
}

struct BatterySetup {
    bool detection = false;
    bool voltage = false;
};

// Keep Arduino from generating a prototype before BatterySetup is defined.
static BatterySetup configureBatteryMeasurements();

static BatterySetup configureBatteryMeasurements() {
    BatterySetup ready;
    for (unsigned attempt = 0; attempt < PMU_PERIPHERAL_ATTEMPTS; ++attempt) {
        if (attempt) delay(PMU_PERIPHERAL_RETRY_MS);
        if (!ready.detection) {
            PMU.enableBattDetection();
            ready.detection = pmu_read::batteryDetectionEnabled(
                PMU.readRegister(XPOWERS_AXP2101_BAT_DET_CTRL));
        }
        if (!ready.voltage) {
            PMU.enableBattVoltageMeasure();
            ready.voltage = pmu_read::batteryVoltageMeasureEnabled(
                PMU.readRegister(XPOWERS_AXP2101_ADC_CHANNEL_CTRL));
        }
        if (ready.detection && ready.voltage) break;
    }
    return ready;
}

static bool configureTsFixedInput() {
    constexpr auto tsReg = XPOWERS_AXP2101_TS_PIN_CTRL;
    constexpr auto adcReg = XPOWERS_AXP2101_ADC_CHANNEL_CTRL;
    for (unsigned attempt = 0; attempt < PMU_PERIPHERAL_ATTEMPTS; ++attempt) {
        if (attempt) delay(PMU_PERIPHERAL_RETRY_MS);
        // XPowersLib begin() ignores the TS setup result. Keep the signed raw
        // reads so a failed read cannot turn into a write back from 0xFF.
        const int ts = PMU.readRegister(tsReg);
        const int adc = PMU.readRegister(adcReg);
        if (ts < 0 || adc < 0) continue;
        if (pmu_read::tsFixedInputReady(ts, adc)) return true;
        if ((ts & pmu_read::tsModeMask) != pmu_read::tsFixedInput)
            PMU.writeRegister(tsReg, uint8_t((ts & ~pmu_read::tsModeMask) | pmu_read::tsFixedInput));
        if (adc & pmu_read::tsAdcEnable)
            PMU.writeRegister(adcReg, uint8_t(adc & ~pmu_read::tsAdcEnable));
        const int tsReadback = PMU.readRegister(tsReg);
        const int adcReadback = PMU.readRegister(adcReg);
        if (pmu_read::tsFixedInputReady(tsReadback, adcReadback)) return true;
    }
    return false;
}

#ifdef SD_BENCH_POWER_CUT
static constexpr const char* SD_BENCH_TRIP_PATH = "/trips/bench.gpx";
static constexpr uint32_t SD_BENCH_RAIL_OFF_MS = 250;
[[noreturn]] static void sdBenchStop(unsigned long checked, const char* reason);
[[noreturn]] static void runSdBench(bool radioOff);

#if SD_BENCH_POWER_CUT == 2
static TaskHandle_t gSdBenchCutTask = nullptr, gSdBenchWriter = nullptr;
static bool gSdBenchArmAck = false, gSdBenchTriggered = false; // writer only
static std::atomic<bool> gSdBenchWriteActive{false};
static std::atomic<bool> gSdBenchRailOff{false}, gSdBenchWriteOverlap{false};

static void sdBenchCutTask(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (SD_BENCH_DELAY_MS) delay(SD_BENCH_DELAY_MS);
        // Wire1/PMU is independent of the SPI bus and the writer's FatFs lock.
        gSdBenchRailOff = powerOffSdRail();
        gSdBenchWriteOverlap = gSdBenchWriteActive.load();
        xTaskNotifyGive(gSdBenchWriter);
    }
}

// Linker wrap for the pinned ESP-IDF FatFs disk dispatcher. The ack save
// truncates and rewrites an 80-byte ELG2 record, so f_sync writes its
// per-file cache as one sector. Trigger on that write, inside the real sync.
extern "C" DRESULT __wrap_ff_disk_write(BYTE drive, const BYTE* data, LBA_t sector, UINT count) {
    if (!gSdBenchArmAck || count != 1 || std::memcmp(data, "ELG2", 4) != 0)
        return __real_ff_disk_write(drive, data, sector, count);
    gSdBenchArmAck = false;
    gSdBenchTriggered = true;
    gSdBenchWriteActive.store(true);
    xTaskNotifyGive(gSdBenchCutTask);
    const auto result = __real_ff_disk_write(drive, data, sector, count);
    gSdBenchWriteActive.store(false);
    return result;
}
#endif

[[noreturn]] static void sdBenchStop(unsigned long checked, const char* reason) {
    Serial.printf("SD BENCH STOP: checked cycles=%lu, %s\n", checked, reason);
    if (gSdMounted) {
        SD.end();
        gSdMounted = false;
        gSdSpi.end();
        delay(SD_POWER_OFF_SETTLE_MS);
        powerOffSdRail();
    }
    for (;;) delay(1000); // keep the report available; no automatic restart
}

static bool sdBenchWriteTrip() {
    FileWriter writer(tripMount(SD), SD_BENCH_TRIP_PATH, /*create=*/true, tripSdFailures(SD));
    if (!writer) return false; // O_EXCL preserves any pre-existing file
    writer.put(GPX_PROLOGUE);
    const Fix synthetic{};
    for (unsigned point = 0; point < 64; ++point) appendTrkpt(writer, synthetic);
    writer.put(GPX_EPILOGUE);
    return writer.commit();
}

[[noreturn]] static void runSdBench(bool radioOff) {
    Serial.begin(115200);
    delay(1000);
    Serial.printf("\nSD BENCH: SCRATCH CARD ONLY. Firmware %s, mode=%d, delay=%d ms, limit=%d cycles.\n",
                  firmware::kVersion, SD_BENCH_POWER_CUT, SD_BENCH_DELAY_MS, SD_BENCH_CYCLES);
    if (!radioOff) sdBenchStop(0, "refused; PMU or LoRa rail off could not be verified");
    if (!disableChargeBounded(CHG_DISABLE_WAIT_MS, CHG_DISABLE_RETRY_MS))
        sdBenchStop(0, "refused; charger disable could not be verified");

    Serial.println("SD BENCH: send s to start. The card must contain /SDBENCH.OK.");
    while (Serial.read() != 's') delay(20);
    // A reset may have left BLDO1 on. Give any previous write time to settle
    // before the production mount helper cycles the rail.
    delay(SD_POWER_OFF_SETTLE_MS);
    gSdMounted = mountSdStorage();
    if (!gSdMounted) sdBenchStop(0, "initial mount/guard failed; see preceding output");
    const uint32_t cluster = diagnostics::journalSdCluster(SD);
    if (!cluster) sdBenchStop(0, "could not read journal allocation geometry");

    // Only the bench writer uses the filesystem; the cutter only talks to
    // the PMU. Keep the journal and batch out of the task stack.
    gJournal.~EventLog();
    new (&gJournal) diagnostics::EventLog(&gSdJournalFs, nullptr);
    const auto boot = diagnostics::newJournalBoot(/*useNvs=*/false);
    if (!gJournal.begin(boot.id, boot.counter, firmware::kVersion) || !gJournal.setSdAllocationUnit(cluster))
        sdBenchStop(0, "journal initialization failed");
    static diagnostics::EventLog::Batch batch;
#if SD_BENCH_POWER_CUT == 2
    gSdBenchWriter = xTaskGetCurrentTaskHandle();
    if (xTaskCreatePinnedToCore(sdBenchCutTask, "sd-cut", 4096, nullptr, 2,
                               &gSdBenchCutTask, 0) != pdPASS)
        sdBenchStop(0, "could not start the independent power-cut task");
    unsigned long overlaps = 0;
#endif

    for (unsigned long cycle = 1; cycle <= SD_BENCH_CYCLES; ++cycle) {
        Serial.printf("SD BENCH: cycle %lu starting.\n", cycle);
        if (!prepareTripDirectory(SD) || !sdBenchWriteTrip())
            sdBenchStop(cycle - 1, "scratch GPX write failed; check /trips/bench.gpx and the card");
        diagnostics::EventInput event;
        event.code = static_cast<uint16_t>(diagnostics::Code::BOOT);
        event.uptimeMs = millis();
        if (gJournal.submit(event) != diagnostics::EventLog::Submit::Accepted)
            sdBenchStop(cycle - 1, "journal rejected synthetic event");
        const auto previousFailures = gJournal.stats().storageFailures;
        gJournal.service();
        if (gJournal.stats().queued || !gJournal.nextBatch(batch) || !batch.count ||
            gJournal.stats().storageFailures != previousFailures)
            sdBenchStop(cycle - 1, "could not write and read back the SD journal batch");

#if SD_BENCH_POWER_CUT == 1
        if (!gJournal.acknowledge(batch, batch.ids, batch.count) || !gJournal.seal())
            sdBenchStop(cycle - 1, "clean cycle could not acknowledge and seal the journal");
        SD.end();
        gSdMounted = false;
        if (SD_BENCH_DELAY_MS) delay(SD_BENCH_DELAY_MS);
        if (!powerOffSdRail()) sdBenchStop(cycle - 1, "card power-off unconfirmed");
#else
        gSdBenchTriggered = false;
        gSdBenchArmAck = true;
        const bool acked = gJournal.acknowledge(batch, batch.ids, batch.count);
        gSdBenchArmAck = false;
        if (!gSdBenchTriggered)
            sdBenchStop(cycle - 1, "no ack sector write intercepted; check linker flag and preceding errors");
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (gSdBenchRailOff && gSdBenchWriteOverlap) ++overlaps;
        Serial.printf("SD BENCH: rail-off=%s, ack sector write active at read-back=%s, ack=%s, overlaps=%lu.\n",
                      gSdBenchRailOff ? "verified" : "unconfirmed", gSdBenchWriteOverlap ? "yes" : "unconfirmed",
                      acked ? "verified" : "failed", overlaps);
        if (!gSdBenchRailOff) sdBenchStop(cycle - 1, "card power-off unconfirmed");
        // The writer has returned from sync and close. Only now dismantle
        // the VFS/driver, with the rail still off.
        SD.end();
        gSdMounted = false;
#endif
        gSdSpi.end();
        delay(SD_BENCH_RAIL_OFF_MS);
        gSdMounted = mountSdStorage();
        if (!gSdMounted) sdBenchStop(cycle - 1, "post-cut mount/guard failed; preserve the card");
        Serial.printf("SD BENCH: cycle %lu remounted; FAT checks passed.\n", cycle);
        gJournal.invalidateStorage();
        if (!SD.remove(SD_BENCH_TRIP_PATH))
            sdBenchStop(cycle, "could not remove the scratch GPX after validation");
    }
    sdBenchStop(SD_BENCH_CYCLES, "limit reached; FAT checks passed");
}
#endif

void setup() {
    // VBUS-insert power-on brings the Supreme's LoRa rail up ON. Disable
    // and verify it as the first PMU operation after bounded bus recovery
    // and initialization, BEFORE Serial, storage or GPS setup can block.
    bool pmuReady = beginPmuWithRecovery(Wire1, PMU, I2C_SDA, I2C_SCL, gPmuStartup);
    bool radioOff = pmuReady && PMU.disableALDO3() && aldo3State() == Aldo3State::Off;
#ifdef SD_BENCH_POWER_CUT
    runSdBench(radioOff);
#endif
    // Bounded PMU/bus recovery and the radio-off safety command come first.
    // Enroll before display, USB waits, filesystems, NVS or any storage call.
    startup_watchdog::Record saved{gStartupWatchdogRecord.magic, gStartupWatchdogRecord.stage,
        gStartupWatchdogRecord.hangs, gStartupWatchdogRecord.fallback, gStartupWatchdogRecord.checksum};
    auto reason = esp_reset_reason();
    gStartupWatchdog.boot(saved, reason == ESP_RST_POWERON,
        reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT || reason == ESP_RST_WDT);
    saveStartupWatchdog();
    armLoopWatchdog(startup_watchdog::STARTUP_WDT_TIMEOUT_MS, false);
    BatterySetup batterySetup;
    gEarlyChargeDisabled = true;
    gEarlyChargeTimeoutPending = false;
    gPmuPeripheralChecked = false;
    gPmuPeripheralWarning = false;
    gBootBattery = diagnostics::BatterySample();
    if (radioOff) {
        // Stop retained charging before display/USB/storage waits. Only trusted
        // PMU startup may do this; degraded power modes retain their policy.
        gEarlyChargeDisabled = disableChargeVerified(CHG_STARTUP_ATTEMPTS);
        batterySetup = configureBatteryMeasurements();
        // ALDO1 supplies the OLED/BME280/magnetometer and Wire pull-ups.
        int aldo1Control = PMU.readRegister(XPOWERS_AXP2101_LDO_ONOFF_CTRL0);
        int aldo1Voltage = PMU.readRegister(XPOWERS_AXP2101_LDO_VOL0_CTRL);
        bool aldo1WasReady = pmu_read::aldo1Ready(aldo1Control, aldo1Voltage);
        bool voltageSet = PMU.setALDO1Voltage(3300);
        bool enabled = PMU.enableALDO1();
        aldo1Control = PMU.readRegister(XPOWERS_AXP2101_LDO_ONOFF_CTRL0);
        aldo1Voltage = PMU.readRegister(XPOWERS_AXP2101_LDO_VOL0_CTRL);
        gChargeAirPowered = voltageSet && enabled && pmu_read::aldo1Ready(aldo1Control, aldo1Voltage);
        // No 250 ms off/on cycle: the reported failures were cold power-ons.
        // 10 ms is a conservative guess for the LDO ramp and local supply
        // capacitors to settle before I2C, not a measured board requirement.
        // Unknown initial state may also mean the rail changed or enabled.
        if (!aldo1WasReady) delay(10);
    }
    // SH1106 can retain its state across an ESP32 reset. Put it to sleep
    // before either degraded startup branch; never touch the PMU's Wire1.
    if (!gStartupWatchdog.noStorage()) beginProductionDisplay();
    gDebugMode.store(false); // boot-local, never restored from NVS
    pinMode(DEBUG_BOOT_PIN, INPUT_PULLUP); // ROM has already sampled the strap
    gBootButton = runtime_debug::BootButton();
    gBootButton.sample(millis(), digitalRead(DEBUG_BOOT_PIN) == LOW);
    startup::Mode powerMode = startup::selectMode(pmuReady, radioOff, true);
    if (powerMode != startup::Mode::Normal) {
        Serial.setTxBufferSize(4096); // HWCDC permits allocation before begin()
        Serial.begin(115200);
        delay(1000); // Allow native USB to become ready before boot messages.
        Serial.println("\n=== Stage 4: Trip Logger ===");
        Serial.printf("Firmware: %s\n", firmware::kVersion);
        printStartupWatchdog();
        printPmuStartup(gPmuStartup);
        enterDegraded(powerMode);
        return;
    }
    // An ESP32 reset can leave the card powered and finishing a write.
    pinMode(SD_CS, OUTPUT);
    digitalWrite(SD_CS, HIGH);
    pinMode(IMU_CS, OUTPUT);
    digitalWrite(IMU_CS, HIGH);
    // Raw reads keep the I2C failure sentinel. BLDO1 enable is bit 4 of
    // 0x90; 0x96 bits 0..4 encode 500 mV + 100 mV per step.
    const int sdRailControl = PMU.readRegister(XPOWERS_AXP2101_LDO_ONOFF_CTRL0);
    if (sdRailControl < 0 || (sdRailControl & (1 << 4))) {
        const int voltage = PMU.readRegister(XPOWERS_AXP2101_LDO_VOL4_CTRL);
        // Skip the pause only when the rail is off or at its 1.8 V default.
        // Allow up to 500 ms of SDXC write-busy time before cutting power.
        if (sdRailControl < 0 || voltage < 0 || 500 + (voltage & 0x1f) * 100 != 1800)
            delay(SD_POWER_OFF_SETTLE_MS);
    }
    // Report the result below, after the USB serial connection has had time to start.
    const bool sdRailOff = powerOffSdRail(/*warnOnFailure=*/false);
    // Supreme GPS backup RAM comes straight from the 18650. LilyGO also
    // disables VBACKUP; a 60 s ALDO4-off test hot-started in 2.0 s with it off.
    bool vbackupOff = false;
    for (unsigned attempt = 0; attempt < PMU_PERIPHERAL_ATTEMPTS; ++attempt) {
        if (attempt) delay(PMU_PERIPHERAL_RETRY_MS);
        PMU.disableButtonBatteryCharge();
        vbackupOff = pmu_read::vbackupOff(PMU.readRegister(XPOWERS_AXP2101_CHARGE_GAUGE_WDT_CTRL));
        if (vbackupOff) break;
    }
    // ALDO1 is set to 3.3 V above. Leave ALDO2 and DCDC4/DCDC5 as found.
    // Peripheral loads and PMU/RTC bus pull-up dependencies need proof
    // before disabling them.
    // Never touch DCDC1 (ESP32).

    Serial.setTxBufferSize(4096);
    Serial.begin(115200);
    if (!gStartupWatchdog.noStorage()) gRtc.begin(Wire1, gDiagnosticClock);
    delay(1000);
    // ADC has had a conversion interval, charger still disabled. Retain this
    // early sample across storage startup; never re-read it after charge guard.
    gBootBattery = diagnostics::readBatterySample(PMU);
    Serial.println("\n=== Stage 4: Trip Logger ===");
    Serial.printf("Firmware: %s\n", firmware::kVersion);
    printStartupWatchdog();
    printPmuStartup(gPmuStartup);
    if (!batterySetup.detection)
        Serial.printf("WARNING: PMU battery detection enable unconfirmed after %u attempts.\n",
                      PMU_PERIPHERAL_ATTEMPTS);
    if (!batterySetup.voltage)
        Serial.printf("WARNING: PMU battery voltage measurement enable unconfirmed after %u attempts.\n",
                      PMU_PERIPHERAL_ATTEMPTS);
    if (radioOff && !gChargeAirPowered) // degraded power startup never sets ALDO1
        Serial.println("WARNING: ALDO1 3.3 V/on setup unconfirmed; OLED/BME280/magnetometer may be unavailable.");
    if (!gEarlyChargeDisabled) {
        Serial.println("WARNING: early charger disable unconfirmed; retrying up to 5 s before storage.");
        gEarlyChargeDisabled = disableChargeBounded(CHG_DISABLE_WAIT_MS, CHG_DISABLE_RETRY_MS);
        if (!gEarlyChargeDisabled) {
            gEarlyChargeTimeoutPending = true;
            gChargeFailures = CHG_FAILURE_LIMIT;
            Serial.println("WARNING: charger disable still unconfirmed after 5 s; continuing startup and reporting E2008.");
        }
    }
    // XPowersLib's existing PMU.begin() sets TS to fixed input a few I2C
    // transactions before the early charger pause. Verify and repair that
    // setup only after confirming the pause, including bounded recovery above.
    const bool tsReady = gEarlyChargeDisabled && configureTsFixedInput();
    if (!tsReady) {
        if (gEarlyChargeDisabled)
            Serial.printf("WARNING: PMU TS fixed-input setup unconfirmed after %u attempts.\n",
                          PMU_PERIPHERAL_ATTEMPTS);
        else
            Serial.println("WARNING: PMU TS fixed-input setup skipped because charger pause is unconfirmed.");
    }
    gRtc.printBootStatus();
    Serial.printf("%sLoRa rail (ALDO3) verified off; SD rail (BLDO1) %s; VBACKUP %s.\n",
                  sdRailOff && vbackupOff ? "" : "WARNING: ",
                  sdRailOff ? "verified off" : "off unconfirmed",
                  vbackupOff ? "verified off" : "off unconfirmed");
    Serial.printf("PMU power-on source 0x%02X, power-off source 0x%02X.\n",
                  (unsigned)PMU.getPowerOnSource(), (unsigned)PMU.getPowerOffSource());

    if (!createFsMutex()) return;

    // --- Supreme GPS: ALDO4 at 3.3 V, GPS_EN HIGH as in LilyGO's setup ---
    pinMode(GPS_EN_PIN, OUTPUT);
    digitalWrite(GPS_EN_PIN, HIGH);
    const bool gpsRailReady = configureGpsRail();
    // Full-charge voltage 4.1 V instead of the 4.2 V default: ~10% less
    // capacity, much less stress on a cell that lives in a hot car (the
    // charge temperature guard, below, covers charging when it's too hot).
    gChargeTargetVerified = false;
    verifyChargeTarget4V1(CHG_STARTUP_ATTEMPTS, /*forceWrite=*/true);
    if (!gChargeTargetVerified) gChargeFailures = CHG_FAILURE_LIMIT;
    // No charging until the temperature guard's first check. The PMU keeps
    // the charger on across ESP32 resets, and storage setup (mount, fsck)
    // can halt or crash before that check runs.
    // Enable the measurements the battery/VBUS predicates and the charge
    // temperature guard rely on.
    const bool measurementsReady = configurePmuMeasurements();
    gPmuPeripheralWarning = !gpsRailReady || !measurementsReady || !tsReady ||
                            !batterySetup.detection || !batterySetup.voltage;
    gPmuPeripheralChecked = true;
    setupPmuIrq();
    // Seed VBUS state from hardware: a battery-only boot (e.g. wake via
    // power key away from the car) must still hit the idle power-off timer.
    seedVbusState();
    gIdleSince = millis();
    Serial.printf("PMU ready, MAX-M10S GPS rail (ALDO4) %s, charge to %s. VBUS %s.\n",
                  gpsRailReady ? "verified on at 3.3 V" : "unconfirmed",
                  gChargeTargetVerified ? "4.1 V" : "NOT 4.1 V",
                  gVbusRetry == VbusRetry::Seed ? "unknown (assuming USB present)" :
                  gVbusLost ? "absent (on battery)" : "present");
    if (!gChargeTargetVerified)
        Serial.println("WARNING: 4.1 V charge target unconfirmed; charging blocked until verified.");

    // --- Storage + boot-time repair ---
    // A latched no-storage fallback returns false here before any mount, so
    // it takes the same degraded path, with the same PMU setup, as a failure.
    uint64_t bootFreeBytes = 0;
    if (!mountTripStorage(true, true, &bootFreeBytes)) {
        // A card that failed its capacity query is already excluded from the journal.
        unmountDegradedSd();
        enterDegraded(startup::Mode::NoStorage);
        return;
    }
    startupStage(startup_watchdog::Stage::Services);
    // --- GPS UART: ~4 s at full 9600-baud line rate, not a stall guarantee.
    // setRxBufferSize MUST precede begin(). ---
    GPSSerial.setRxBufferSize(4096);
    GPSSerial.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

    prefs.begin("mileage", false);
    beginJournal();
    rtcConditions();
    if (gJournalReady) {
        // Explicit healthy observations resolve prior degraded-boot alerts.
        // Reuse mountTripStorage()'s single authoritative startup capacity result.
        gLoopFaults.event(diagnostics::Code::PMU_INIT_FAILED, millis()).condition(false);
        storageConditions(bootFreeBytes, millis());
    }
    if (tripStoreAvailable(SD)) { startupStage(startup_watchdog::Stage::CardRepair); fsckAllTrips(SD); }
    if (tripStoreAvailable(LittleFS)) { startupStage(startup_watchdog::Stage::FlashRepair); fsckAllTrips(LittleFS); }
    startupStage(startup_watchdog::Stage::Services);

    // Start a bounded readiness wait; loop() receives NMEA and configures
    // the receiver without blocking trip logging or power/charge checks.
    configureGps();

    // First charge-temperature check now, not 30 s in: charging has been off
    // since PMU setup. A cold-start ADC can still be unready: the loop retries
    // once a second for ten seconds, keeping charging off until a valid read.
    serviceChargeTemp();

    initEventUpload();
    // --- Networking task on core 0; GPS/FSM stay on core 1 (loop) ---
    if (xTaskCreatePinnedToCore(networkTask, "net", NET_STACK_BYTES,
                               nullptr, 1, nullptr, 0) != pdPASS) {
        Serial.println("ERROR: network task creation failed; trips remain queued for a later boot.");
    }

    Serial.println("Setup complete. Logging trips.");
    finishStartupWatchdog();
    // HWCDC's default can wait ~2 s per write on a full ring. Never flush
    // with timeout 0: core 3.3.11 discards pending bytes in that case.
    Serial.setTxTimeoutMs(0);
}

void loop() {
#ifdef WATCHDOG_BENCH_HANG
    // Deliberately no feed: the next watchdog-reset boot skips this hook,
    // runs ordinary fsck, records E1003 and continues instead of reset-looping.
    if (std::strcmp(diagnostics::journalResetReason(esp_reset_reason()), "watchdog") != 0) {
        Serial.println("WATCHDOG BENCH: blocking loop until watchdog reset.");
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif
    if (gDegraded.mode() != startup::Mode::Normal) {
        degradedLoop();
        return;
    }
    serviceRtc();
    // Core 1: one UART reader routes NMEA/fixes and checksum-checked UBX
    // ACKs. Configuration deadlines never block receive or trip processing.
    serviceGpsSpeedFallback();
    bool gpsStalled = gGpsDrainMonitor.observe(millis());
    while (GPSSerial.available() > 0) {
        receiveGpsByte((uint8_t)GPSSerial.read());
    }
    if (gpsStalled && debugMode() && gGpsDrainMonitor.reportDue(millis())) {
        Serial.printf("GPS UART drain gap: %lu ms; stalls %lu, max %lu ms.\n",
            (unsigned long)gGpsDrainMonitor.lastGapMs(),
            (unsigned long)gGpsDrainMonitor.count(),
            (unsigned long)gGpsDrainMonitor.maximumMs());
    }
    serviceGpsConfiguration();
    serviceDebugRf();
    serviceRuntimeDiagnostics(); // before fix-loss finalization and PMU shutdown

    // ARMING must also expire when no next fix arrives to drive the FSM.
    if (gState == ARMING && millis() - gLastFixMonoMs > ARM_FIX_LOSS_MS) {
        gState = IDLE;
        armBufReset();
        gPendCount = gPendHead = 0;
    }

    // Fix-loss watchdog: a recording trip with no valid fix at all for
    // FIX_LOSS_END_MS (parked indoors, antenna failure) is finalized so
    // it can upload, instead of staying open until a power event.
    if ((gState == ACTIVE || gState == COOLDOWN) && gHaveLastFix &&
        millis() - gLastFixMonoMs > FIX_LOSS_END_MS) {
        Serial.println("No GPS fix for 5 min during trip -- finalizing.");
        endTrip();
    }
    // Cooldown has a hard end too (#909): with no fix to drive the FSM after
    // the deadline, close at COOL_MS + RESUME_GRACE_MS, not 5 min after the
    // last fix. Anything still held is unconfirmed and is dropped.
    if (gState == COOLDOWN && millis() - gCoolT0 >= COOL_MS + RESUME_GRACE_MS) {
        Serial.println("Cooldown over without a fix -- finalizing.");
        endTrip();
    }

    // Service power events (VBUS loss/insert, key press, low battery).
    pollPmu();
    serviceVbusRecheck();
    confirmVbusOff();
    serviceChargeTemp();

    // Battery idle power-off: on battery with no trip in progress for
    // IDLE_BATT_SLEEP_MS, PMU shutdown. The 10 min
    // grace gives the network task ample time to upload after a drive.
    // A VBUS insert edge powers us on when the car turns back on.
    if (!gVbusLost || gState != IDLE) {
        gIdleSince = millis();
        gNetHold.store(false);
    } else if (millis() - gIdleSince >= IDLE_BATT_SLEEP_MS) {
        // Not under a running upload (issue #3): the network task finishes
        // its current file and stops, and we power off once it's idle. Logging
        // carries on while it finishes, and power or a trip coming back
        // cancels the wait. A file still going after NET_DRAIN_MS is cut off.
        if (!gNetHold.exchange(true) && !networkStorageIdle())
            Serial.println("Idle on battery -- letting the upload finish before powering off.");
        if (networkStorageIdle() || millis() - gIdleSince >= IDLE_BATT_SLEEP_MS + NET_DRAIN_MS)
            powerOffForVbus();
    }
    serviceDisplay();
    if (debugMode()) serviceDebugTemperature();
    if (GPSSerial.available() == 0) vTaskDelay(pdMS_TO_TICKS(LOOP_IDLE_MS));
}
