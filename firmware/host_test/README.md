# Host tests for the Stage 4 firmware

Stage 4 is the main Arduino sketch, `firmware/04_trip_logger/04_trip_logger.ino`.
These tests run its code and supporting components on your PC, using simulated
Arduino/ESP32 interfaces (stubs) instead of a connected board.

## Prerequisites

- Work from the repository root: the folder containing `firmware/`, `server/`
  and `tools/`. All commands below use **Bash**. On Windows, open **Git Bash**
  (installed with Git for Windows), not PowerShell or the Windows/WSL `bash`
  launcher, and run `cd "<repo-root>"` first. Use forward slashes in paths.
- Install Python 3 (CI uses 3.12) and create a fresh virtual environment
  (venv). Replace `<venv>` below with its path. **That path must contain no
  spaces**, including parent folders: `run.sh` splits `CXX` on whitespace,
  even when you quote the assignment. Put the venv outside the checkout if
  its path contains spaces.

  ```bash
  python -m venv "<venv>"
  export PYTHON="<venv>/Scripts/python.exe"  # Windows / Git Bash
  # On Linux/macOS, use this instead:
  # export PYTHON="<venv>/bin/python"
  "$PYTHON" -m pip install -r server/mileage-ingest/requirements.txt
  ```

  This matches the `firmware-host` job in
  [CI](../../.github/workflows/audit-tests.yml). Installing only Flask is
  insufficient: without `tzdata`, the upload protocol bridge fails on Windows
  when the real ingest app loads its time zones. `PYTHON` selects the venv
  interpreter for Python checks; activation is unnecessary.
- Use a **C++20 compiler**, either `g++` or `clang++` on Bash's `PATH`. If you
  have neither (common on Windows), install Zig's compiler in the same venv:

  ```bash
  "$PYTHON" -m pip install ziglang
  export CXX="$PYTHON -m ziglang c++"
  ```

  You can also select `CXX=g++` or `CXX=clang++`. Without an override, the
  runner tries `g++`, `clang++`, then `python -m ziglang c++`.
- For a **complete run with no skips**, install TinyGPSPlus 1.0.3 and U8g2
  2.36.18 and set their paths under
  [Optional libraries and skips](#optional-libraries-and-skips) before running.
  No board, private credentials or running server is needed; the runner
  copies `firmware/secrets.h.example` into its build include directory.

## Run

In the same Bash session, from the repository root:

```bash
mkdir -p firmware/host_test/build
set -o pipefail
bash firmware/host_test/run.sh 2>&1 | tee firmware/host_test/build/run.log
result=$?
echo "Run exit status: $result"
grep -n SKIPPED firmware/host_test/build/run.log
```

**Any non-zero run exit status means failure.** `pipefail` preserves failures
when saving output through `tee`. Fix the reported error and rerun; individual
`PASS` lines do not establish that the whole run passed. Exit 0 means the
checks that ran passed, but optional checks may still have been skipped.
Inspect every `SKIPPED` line. The final `grep` exits 1 when there are no matches;
that means no skips, not a test failure. Keep the displayed run status separate
from `grep`'s status.

Every build uses `-Wall -Wextra -Werror`, plus `-UNDEBUG` and a forced include of
`assertions_enabled.h`, which rejects `NDEBUG`. This matters with Zig C++ at
`-O1`: otherwise `assert()` can silently disappear. A separate negative
probe with the same flags and
`int main() { assert(false); }` must fail when run, never exit successfully.

## What a full run covers

Real TinyGPSPlus headers and implementation are system includes; project
sources and stubs remain warning-checked. U8g2's real font source is read by
Python for the glyph check, while renderer tests use project-owned stubs.

`run.sh` builds **35 C++ test sources in 45 build variants**, plus six Python
checks. Extra builds cover stamped/fallback versions, a second display-card
duration, both watchdog bench hooks and three sketch copies of bus recovery.
Many integration binaries also run with runtime debug off and on.
**[TinyGPSPlus]** marks the ten sources that require that optional library.

**Storage and trip lifecycle**

- `test_fs`: GPX (GPS track) file writing, trip states, buffered gaps/untimed points, write/full-store failures, failed micro-trip discard persistence/retry across reboots and card swaps, safe first-use formatting, upload queues/retries, boot/shutdown recovery, microSD selection/flash fallback, FAT (card filesystem) interrupted-repair recovery and trip splitting at the size limit.
- `test_micro_discard`: pending micro-trip discard path validation, incremental 64-bit content hashing, a full list that refuses new entries without evicting and CRC32-checked NVS serialization.
- `test_sd_fat`: synthetic FAT32 boot sectors and directory chains, the damaged FAT signature, primary MBR partitions, legacy FAT passthrough and the read budget.
- `test_sd_runtime`: rejection before any writes, E4011 context and LittleFS fallback, removed/unresponsive SD classification, E4001 repeats, real full-card warnings, between-trip internal-flash fallback, retained SD uploads skipped, active-trip E4006, flash capacity guards and diagnostics delivered through the existing revision allocator.
- `test_journal`: diagnostic journal integration with SD, LittleFS (internal-flash filesystem) and RAM fallback, quotas, trip priority, lock contention, shutdown sealing and remount recovery.
- `test_journal_vfs`: production filesystem adapter using temporary host files, including sync/close/list errors and path isolation.

**GPS input and signal health**

- `test_gps` **[TinyGPSPlus]**: real GPS sentence parsing through the sketch's loop, one point per second, receiver configuration/replies, fix-quality gates, gaps, UTC (universal time) timestamps/clock corrections and debug-mode GPX parity.
- `test_loop_runtime` **[TinyGPSPlus]**: real 5 ms idle cadence, UART drain and late arrivals, latched IRQs, BOOT debounce, ACK deadlines, NAV-PVT freshness and one-second debug redraw. RTC and temperature runtime suites also exercise alignment/conversion through the pause.
- `test_gps_drain_monitor`: 1,500 ms stall threshold, count/maximum, first sample, reporting limit and timer rollover. The loop suite checks counting with debug off and rate-limited debug reports; the GPS suite simulates two minutes of serial backpressure and checks UTC-based segment/ARMING gaps. Degraded startup tests check serial buffer/begin/timeout ordering on normal and all degraded paths.
- `test_watchdog` **[TinyGPSPlus]**: early startup enrollment, slow progressing boot scans/repairs, the 120-to-60-second hand-over without re-enrollment, retained card/non-card hang sequences, LittleFS recording with E1003/E4001, no-storage mode without recovery probes, degraded startups, runtime repair progress, shutdown bounds, blocked locks, core-0 exclusion and enrollment failures. Two extra builds exercise the loop and startup bench flags. Fake-time expiry does not prove real timer expiry, RTC retention or board reset.
- `test_startup_watchdog`: pure retained-record policy, every stage classification, consecutive hangs, escalation after card fallback, completed/loop/software resets, power-on clearing and corrupt records.
- `test_gps_antenna`: antenna-warning evidence, hold times, missing/stale observations, recovery and timer wraparound.
- `test_debug_status` **[TinyGPSPlus]**: real satellite-message parsing, satellite deduplication/freshness and bounded screen/serial formatting, including release-version fit/omit cases in the top row.

**Diagnostics and delivery**

- `test_build_version`: fallback and stamped firmware-version strings (two builds).
- `test_diag_catalog`: diagnostic codes, severity, display strings and event-storage policy.
- `test_event_log`: event identity, damaged/torn records, acknowledgment recovery, quotas, fallback, concurrency, local invalid-submit counts and bounded rejected-record/loss recovery.
- `test_journal_faults`: E4008 open/write/close/rename/ack observations, same-store append/ack recovery, aggregate faults, 15-minute repeats, cooperative cancellation and bounded event growth through 10,000 all-store failure service calls.
- `test_battery_events`: checked boot/shutdown battery samples, failed reads and shutdown journal ordering with a full queue.
- `test_event_upload`: production delivery, PSRAM (external RAM) buffer allocation/reuse/failure with continued local journaling/GPX delivery, 64-record/32 KiB limits, consistent status snapshots, old-boot history, trip priority, deadlines, HTTP/acknowledgment failures, retries, heartbeat and rejected-record recovery.
- `test_fault_hooks` **[TinyGPSPlus]**: real sketch paths raising, repeating and clearing power/GPS/storage/network/display faults, plus a normal drive/upload without spurious faults. Also checks debug-only missing-condition warnings and their once-per-code boot limit.

Delivery tests exercise the **core-0 worker** (background networking task
assigned to ESP32 CPU core 0) and `netCycle` (one pass deciding whether to
connect and upload). They check E5001, **"Home access point not seen"**, as a
counter; one-use enrollment of diagnostic status numbering; and isolation of
a single rejected event so it cannot block the queue. See
[DIAGNOSTICS.md](../../DIAGNOSTICS.md) for enrollment and isolation details.

Revision regressions cover SD/LittleFS mirroring, card removal/return, empty-card
adoption, v1.00 metadata migration, enrollment bounds on either copy, durable
suspension, stale-only boots and journal/NVS failure paths. The worker/protocol
bridge also posts a three-boot card lifecycle into one disposable ingest
database: E4001 becomes active with `littlefs`, then clears with newer SD health,
while retained flash events are accepted and deduplicated.
Mounted-store regressions inject write failures followed by read failures on SD,
deliver the production E4006 trip-create fault through the worker and real local
ingest, then verify resynchronization. Symmetric LittleFS failure keeps SD
diagnostics working. The failed-card bridge also validates real E4008 raise/clear
records, their exact context and active/recovered snapshots through local ingest.
Journal tests prove unreadable partial batches cannot leak
cursors or corruption counts into flash/RAM acknowledgments, refusals preserve
the last authority, missing-witness epoch adoption survives erase-all, and new
enrollment never reuses a loaded epoch after NVS reset.

**Display**

- `test_debug_display`: simulated OLED (small screen) bus failures during initialization/drawing and safe display disablement.
- `test_display_model`: status-card timing, motion/fault queues and debug suppression, at default and 10-second durations (two builds). USB-power refusal cards preserve interrupted/queued faults, allow later status taps, expire across timer rollover and are dismissed on mode changes.
- `test_production_display_layout`: text bounds/spacing from checked-in glyph metrics (character sizes), including worst-case satellite counts/error codes.
- `test_production_display`: renderer initialization, drawing/power-save bus failures and disablement, plus the Debug ON card's full 32-character version wrapped across two small-text lines (no version on Debug OFF).
- `test_display_runtime` **[TinyGPSPlus]**: sketch integration, button/debounce behavior, runtime debug switching, fault cards and continued logging with a failed display. Refused user long presses select the three-line USB card in both modes; automatic shutdown reasons and unknown USB state do not. Drawing stays in the core-1 display service.

**Power management and peripheral bus**

- `test_i2c`: I2C (two-wire peripheral bus) recovery and PMU (power-management chip) startup failures, built against `02_pmu_test`, `03_gps_test` and `04_trip_logger` (three builds).
- `test_pmu_startup_event`: diagnostic boot-history policy from saved PMU startup/recovery results.
- `test_pmu_verification` **[TinyGPSPlus]**: checked PMU register reads, interrupt decoding, charging thresholds/control read-back, hysteresis and retry timing; plausible-reading boundaries, garbage-first recovery on normal/no-storage startup, grace expiry/recovery, hot first readings, runtime garbage and timer rollover.
- `test_degraded_policy`: mode selection and bounded retry delays when power control or storage is unavailable/untrusted.
- `test_degraded` **[TinyGPSPlus]**: real startup/loop behavior with PMU/storage failures, verified supply settings, retry/restart recovery and preserved trips.
- `test_temperature`: BME280 compensation, bounded bus operations, checked battery reads and two-sensor charge hysteresis.
- `test_temperature_runtime` **[TinyGPSPlus]**: charge-guard sampling, hot/cold diagnostic transitions, die-only fallback and debug logging from the cached samples. Debug entry leaves TS registers alone.

**RTC (real-time clock) and diagnostic time**

- `test_rtc`: calendar encoding/validation, clock confidence, timestamp sources and timer wraparound.
- `test_rtc_runtime` **[TinyGPSPlus]**: real sketch clock reads, missing/invalid clocks, verified correction, retry limits and diagnostic timestamps.
- `test_ntp_settings`: network-time defaults, independent overrides, unused first/second/both server slots and static pointer lifetime (five builds).

**Python checks**

- `check_display_fonts.py` **[U8g2]**: compare installed font glyph metrics with checked-in metrics and check that every valid version character fits the Debug ON card without overlapping its heading.
- `check_event_log_protocol.py`: validate C++ event exports and catalog/context boundaries against the real server protocol.
- `check_battery_events_protocol.py`: validate actual boot/shutdown battery-event exports.
- `check_event_upload_protocol.py`: validate requests and post/replay them through the real ingest app's disposable Flask test client/SQLite databases; no sockets or live server.
- `check_rtc_protocol.py` **[TinyGPSPlus]**: validate diagnostic events with unknown, RTC, GPS and network-synchronized time sources.
- `check_fault_hooks_protocol.py` **[TinyGPSPlus]**: validate actual fault transitions, measured context and catalog policy; run a missing-condition probe and require its assertion to fail with the expected message.

## Optional libraries and skips

In Arduino IDE's Library Manager, install **TinyGPSPlus** version **1.0.3**,
the version pinned by CI. Point to its **`src/` folder**, containing
`TinyGPS++.cpp`, using your library installation location:

```bash
export TINYGPS_DIR="<library-dir>/TinyGPSPlus/src"
```

Without it, the runner prints `SKIPPED` and can still exit 0: **all ten
[TinyGPSPlus] C++ suites above and the RTC/fault Python bridges are omitted**.
The default searched is `~/Documents/Arduino/libraries/TinyGPSPlus/src`;
if your IDE uses a different sketchbook folder, set the variable explicitly.

For the optional installed-font comparison, install **U8g2 2.36.18** through
Library Manager, then point to its **library root**, not `src/`:

```bash
export U8G2_DIR="<library-dir>/U8g2"
```

The default is `~/Documents/Arduino/libraries/U8g2`. Missing font sources mean
`SKIPPED`; an installed version other than **2.36.18** makes the comparison
fail (as do mismatched metrics). C++ layout tests still run using checked-in
metrics whether this comparison runs, skips or fails. Search the saved output
for `SKIPPED` before calling a run complete.

## Outputs

- `firmware/host_test/build/out/`: trip GPX files from `test_fs` and the GPS test with runtime debug off.
- `firmware/host_test/build/out-debug/`: GPS fixtures with runtime debug on.

`test_gps` is compiled **once**. The same binary runs with `HOST_DEBUG=0`
and `HOST_DEBUG=1`; `run.sh` automatically compares every `.gpx` in
`out-debug/` with its same-named file in `out/`, byte for byte. Files produced
only by `test_fs` are not part of that comparison. The runner reuses these
folders without clearing them, so old files may remain after later/skipped runs.

To check trip files with an ingest service, follow the `sample.gpx` curl-upload
example in [server/README.md](../../server/README.md), substituting a generated
GPX file. This is a separate manual check; `run.sh` does not upload these files.

## What these tests don't prove

The filesystem stub (`stubs/arduino_stub.h`) is a **simplified buffered-storage
model**, shared by simulated SD and LittleFS stores: writes report success into
a pending buffer; `flush()`/`close()` attempt to commit it to an in-memory file
map, and writes also auto-commit once **more than 4096 pending bytes** accumulate.
Capacity limits and injected failures can prevent or partially complete commits.
This does not prove real SD/FAT or LittleFS timing or power-loss durability.

Boot/power-off tests model control flow, not electrical behavior. Hardware
labels include ALDO3 (LoRa-radio supply), ALDO4/GPS_EN (GPS supply/enable),
BLDO1 (microSD supply), VBACKUP (backup supply) and Wire1 (the PMU/RTC bus).
Tests check requested settings and simulated read-back, not physical rails.

PMU, WiFi and HTTP inputs are simulated; the host suites do not exercise
the real drivers, radio, allocator or reset mechanism. Network time transport
is simulated, and sequential host calls do not prove real multicore timing.
This does not replace the on-hardware shakedown: it checks logic, not the flash
driver, GPS reception or power behavior.

The startup watchdog's card skip, including retention of its record through
real watchdog resets, was bench-checked on 2026-11-10 (UTC). No-storage mode,
a real power-on clearing the fallback and the first charge-temperature retry
are covered by host tests only. Full 32 GB card scans, 8 MiB repairs and
erased-flash scan timings still need hardware measurement.
