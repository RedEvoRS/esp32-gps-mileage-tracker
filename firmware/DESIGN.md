# Stage 4 firmware design

Stage 4 is the trip logger for the LilyGO T-Beam Supreme: an ESP32-S3 with
a MAX-M10S Global Positioning System (GPS) receiver and microSD (Secure
Digital) trip storage, with internal-flash LittleFS as fallback. This note
explains the current design; use [the firmware guide](README.md) for setup and
[the diagnostics reference](../DIAGNOSTICS.md) for diagnostic behavior.
The original V1.2 proposal is preserved in [history](../docs/history/STAGE4_TECHNICAL_BRIEF.md).

Unless another file is named, code references below refer to
[`04_trip_logger/04_trip_logger.ino`](04_trip_logger/04_trip_logger.ino).

## Keep networking away from GPS parsing

`setup()` pins `networkTask()` to core 0; the Arduino `loop()` on core 1
owns GPS reception, receiver configuration, the trip finite state machine
(FSM), power management and displays. WiFi scans, joining and Hypertext
Transfer Protocol (HTTP) requests can block for seconds. Running them in
the GPS loop would stop it draining National Marine Electronics
Association (NMEA) sentences and lose fixes. Receiver configuration is
also serviced incrementally by `serviceGpsConfiguration()`, without an
acknowledgment wait that blocks reception.

`setup()` sets the universal asynchronous receiver/transmitter (UART)
receive buffer to 4,096 bytes **before** `GPSSerial.begin()`. At 9,600 baud
that is about four seconds of incoming data at full line rate, so buffering supplements
the core split rather than making long stalls safe.

At the end of a normal pass, `loop()` checks the UART again and calls
`vTaskDelay` for 5 ms only if it is empty. Bytes arriving during display or
power work suppress that pause. At 9,600 baud, about five bytes can arrive
during 5 ms, compared with the 4,096-byte buffer. This lets core 1 idle
between bursts. The 40 ms BOOT debounce and latched PMU IRQ still run each
pass and the debug page keeps its one-second redraw. The RTC still waits for the
first 100 ms of a second, GPS configuration keeps its two-second ACK window,
and NAV-PVT keeps its 1,500 ms freshness limit. Host regressions exercise
these with time advancing through the pause. The degraded loop keeps its
20 ms delay. A 22-minute bench run on 2026-11-10 (UTC) showed normal GPS,
clock and temperature sampling with the pause; battery savings have not
been measured.

Stage 4 sets the USB serial TX ring to 4,096 bytes before each `Serial.begin()`.
Boot messages retain the core's default timeout. After the setup messages
(including degraded startup), `Serial.setTxTimeoutMs(0)` makes writes on both
cores non-blocking: a host that stops reading can lose serial output, never
hold up GPS reception. Shutdown messages and debug dumps are best-effort too;
no control path relies on their delivery. Do not call `Serial.flush()` with
this timeout: core 3.3.11 discards queued output in that case. The GPS clock
sync message uses one write and appears only on the first successful GPS sync
of a boot or while debug is on; clock correction still runs every minute.

`gps_drain_monitor.h` measures the unsigned `millis()` interval between UART
drain starts in `loop()`, including passes with no bytes. It records every gap
over 1,500 ms and the maximum gap since the first drain, even with debug off.
Debug reports a stall immediately after draining, at most once per minute;
the count and maximum alternate with the storage row every four seconds after
a stall. Screen values cap at 999 stalls and 999,999 ms; serial retains the
full counters. These are boot-local observations, with no new diagnostics
catalog code. The first sample excludes setup; a long drain itself is seen
at the next pass. Unsigned subtraction handles one timer rollover.

The cores have distinct owners and narrow sharing points:

- Core 1 constructs `Fix` objects, owns trip state and writes the active
  file. Core 0 owns WiFi, upload retries and normal diagnostic-journal
  servicing (`loop()`, `netCycle()`, `networkTask()`, `serviceJournal()`).
- `gFsMutex`, through `FS_LOCK()`/`FS_UNLOCK()`, serializes filesystem
  access. `LockedFileStream` locks each upload read separately, allowing
  GPS writes between chunks. `uploadPending()` selects complete files
  and excludes the active trip. Holding the lock for a whole HTTP request
  would defeat the core split by blocking the GPS writer.
- Atomic flags coordinate upload hold, busy, abort and retry requests
  (`gNetHold`, `gNetBusy`, `gNetAbort`, `gNetRetryNow`). The hold/busy
  ordering prevents new network work racing storage unmount, and the
  uploader acknowledges file closure through `gTripUploadFileClosed`.
- `gDebugNetMux` protects scalar network snapshots. Diagnostic producers
  have separate builders per core; `EventLog::submit()` uses a bounded
  try-lock for their shared queue (`event_log.cpp`). Clock publications
  use atomic copies (`diagnostic_clock.h`, `DiagnosticClock`).

`NET_STACK_BYTES` allocates 12,288 bytes to networking. `reportNetworkStack()`
reports the lifetime minimum free stack in bytes. The measurement in
[issue #6](https://github.com/RedEvoRS/esp32-gps-mileage-tracker/issues/6)
recorded 7,436 bytes free during real trip and diagnostics uploads with GPS
logging active; the allocation was retained. `uploadFile()` uses plain
HTTP with `WiFiClient`, without Transport Layer Security (TLS). A future
TLS path would need its own stack measurement.

Trip uploads explicitly set a five-second connect timeout and ten-second
reply timeout. A `static_assert` keeps the latter below the 15-second
network-abort deadline. `gNetAbort` can interrupt both the body stream and
HTTPClient's wait for a reply. An 8 MiB trip takes about 0.4 s to
parse on a desktop; ten seconds allows slower processors and durable disk
writes more margin. Existing upload status text is preserved, with send and
reply seconds appended. In core 3.3.11, HTTPClient asks the body stream for
availability after its final socket write, before checking remaining length
and reading response headers. `LockedFileStream` records that boundary;
send time includes connection/headers/body, and reply time begins afterward.
An early send failure has no reply wait. Both timings use unsigned elapsed
milliseconds so timer rollover is safe.
HTTPClient resets its read timer when response data arrives: this is an
inactivity limit, so trickling response headers can extend the total wait
beyond ten seconds. The upload socket checks for abort both between headers
and while reading a header line.

## Startup and main-loop watchdog

The installed ESP32-S3 core 3.3.11 initializes the task watchdog at five
seconds with panic enabled, watches the core-0 idle task, and leaves the
Arduino loop task unenrolled. `armLoopWatchdog()` reconfigures that shared
watchdog to `STARTUP_WDT_TIMEOUT_MS` (120 seconds), explicitly enables panic,
preserves the configured idle-task subscriptions and enrolls the loop task
with `enableLoopWDT()`. Enrollment is checked. If it fails, the firmware
prints an error and carries on without the watchdog: restarting would loop
forever when arming can never succeed, and recording trips matters more than
the safety net. When the watchdog does expire, the installed panic
configuration prints and reboots. This also extends
the existing core-0 idle-task watchdog timeout too.

Enrollment follows bounded PMU bus recovery and the LoRa-off safety command,
before display setup, USB waits or storage. Degraded startups use it too.
The initial PMU recovery itself is not watched by this helper. Stage boundaries
feed only after the previous stage returned. Erased-partition reads, trip scans,
directory entries and legacy repair comparisons also feed on verified progress. Waits,
mount retries and lock acquisition do not feed. A progressing operation can
take longer than 120 seconds in total. Driver calls without visible progress,
including the first FAT free-space query, must return within that limit.

At the end of normal or degraded startup, the limit becomes
`LOOP_WDT_TIMEOUT_MS` (60 seconds). `NoStorage` degraded retry probes
temporarily re-arm the 120-second `STARTUP_WDT_TIMEOUT_MS` limit and track
`CardMount`/`FlashMount`/`CardSpace` stages around the probe's mount and
capacity query. The 120-second limit and CardMount stage cover SD unmount,
the 500 ms settle and BLDO1 power-off, both before entering NoStorage and when
cleaning up a mounted card before or after a retry. The probe clears the active
stage and restores 60 seconds after cleanup.
`NoStorage` startup preserves the startup hang streak across incomplete
storage boots. The longer limit gives slow FAT scans time to finish, while
repeated hangs still count toward `SkipCard`/`NoStorage`.
ESP-IDF 5.5.5's
`esp_task_wdt_reconfigure()` retains subscriptions and restarts its timer under
a spinlock. The sketch feeds around this change and never removes the loop
task. It preserves the idle-task mask. A failed arm or reconfiguration prints
an error and carries on; it never deliberately restarts the board. If the
early arm fails, startup runs unwatched and the end of startup tries once
more, so the loop can still be watched at its own limit.

`startup_watchdog.h` decides how to handle repeated startup hangs. A small
`RTC_NOINIT_ATTR` record holds the active stage, hang count, fallback, magic
and checksum. This section is separate from cleared RTC BSS. The S3 task-watchdog
panic path restarts the CPUs without clearing it. On 2026-11-10 (UTC) the
record survived two real task-watchdog resets on this board
(`rst:0xc (RTC_SW_CPU_RST)`).
A corrupt record means no history. Only a watchdog reset with an active
startup stage increments the streak. Loop watchdog resets do not count.
Other resets break the streak, while preserving a fallback already latched.

After `STARTUP_HANG_LIMIT` (two) hangs, a card mount, free-space query or trip
repair failure skips the card and records to LittleFS with existing E4001.
The startup journal stage is shared RAM/NVS work, not a card-only operation:
disk journal loading is deferred to the service task. Two hangs in another
stage, or another startup hang with the card already skipped, select
`NoStorage`. That mode skips all mounts, provisioning, NVS boot counting and
storage recovery probes. It also skips display and RTC setup, because the
hang may have been there. The PMU setup is the same as for an ordinary mount
failure, including the 4.1 V charge target. Diagnostics remain in RAM; power
management and the charge guard keep running. The fallback stays latched through completed boots
and resets until a real power-on. That power-on clears the history and tries
normal storage again. Serial output identifies the previous stage/count and
the applied fallback. Watchdog boots still enqueue E1003.

The startup limit is generous and **unmeasured**. Only nearly empty-card boots
without repair have been observed at 1–2 seconds from banner to completion.
Full 32 GB card scans, 8 MiB repairs and the 6.375 MiB erased-flash scan have
not been timed. A card that hangs at every mount costs two 120-second waits
per power-on, about four minutes plus reboot and healthy flash startup, before
trips can use internal flash. Progressing flash repair has no fixed total limit.
The card-skip path was bench-checked on 2026-11-10 (UTC). No-storage mode, a
real power-on clearing the latch and the stage timings above remain unchecked
on the board.

Arduino's `main.cpp` feeds before each `loop()` call, covering normal and
degraded modes. Runtime tail scans and legacy prefix comparisons feed
only after successful byte progress. Power-off feeds after its two bounded
15-second network/journal handoffs, returned unmount, returned shutdown hold
and completed remount. Its display hold and post-shutdown hold are one second
each. The watchdog remains armed through driver calls and restart requests;
there is no feed inside `FS_LOCK()` acquisition or a polling wait. A stalled
driver or lock is meant to expire, while ordinary 20 ms degraded passes and
bounded I2C/display operations fit well inside the interval. Normal journal
disk recovery is deferred to core 0; degraded service processes one queued
record per pass. The core-0 network task is not enrolled or fed by these
helpers, since a healthy upload may run for 15 minutes.

`WATCHDOG_BENCH_STARTUP_HANG`, off by default, blocks each unskipped card-mount
stage without feeds. After two simulated resets, host tests verify a LittleFS
trip and E1003/E4001. The real reset sequence was bench-checked on 2026-11-10
(UTC).
`WATCHDOG_BENCH_HANG`, also off by default, deliberately blocks the loop without
feeding; watchdog-reset boots skip the hook and continue through ordinary
recovery. See the [bench instructions](README.md#watchdog-bench-check).
The watchdog reset was bench-checked on 2026-11-10 (UTC); the results and
what remains unchecked are in the same README section. Host control-flow
tests and real board builds do not prove SD durability.

## Charge-temperature guard

The Supreme has no battery thermistor. Every 30 seconds, the guard compares
the power chip's die temperature minus 9 °C and the BME280 board-air
temperature to the same limits. Charging heats the die and can hide a cold
cell from the die estimate. Board air changes much less during charging and
helps catch a cold start after the device has sat in a cold cabin. Either
reading requests a pause at or below 0 °C or at or above 45 °C. To resume,
the die estimate and any available board-air reading must be within 5–38 °C,
inclusive, after a temperature-driven pause.

Core 1 triggers a fresh temperature-only conversion on the OLED's `Wire`
bus. It yields for 6 ms to allow the conversion and tick rounding, then
reads the result in the same guard check. The driver stops on the first
failed transaction, which can cost one 10 ms bus timeout. If the bus is
uninitialized, the ALDO1 supply was unconfirmed, or the sample fails or
falls outside -40 to 85 °C, the guard uses the die estimate alone for that
check. Debug logging reuses this pair of samples even though its print
interval is independent. It makes no additional temperature reads.

`charge_temperature.h` accepts only finite die readings from -40 to 125 C.
These are plausibility bounds, not battery charging limits. XPowersLib 0.3.3
uses `22 + (7274 - raw) / 20`; raw zero gives the observed 385.7 C cold-start
sample. It is consistent with an ADC conversion not being ready.

The first normal or no-storage check commands and verifies charging off if
the reading is implausible. The loop retries every `CHG_FIRST_RETRY_MS`
(one second) for `CHG_FIRST_GRACE_MS` (ten seconds), without a setup wait.
During this grace period there is no hot/cold event or E2006. A plausible
die reading lets the guard apply the temperature limits and charger read-back
rules immediately. Grace expiry raises
E2006, prints one serial line saying charging stays off, and returns to
30-second sampling. Later plausible recovery clears it.
An implausible die reading after the first good one immediately follows the
unreadable path. Valid board air can still request a temperature pause, so the
guard applies the resume limits when the die recovers. After the startup grace
period, valid air can raise E2004 or E2005 while the die is unreadable. Clearing
either event requires a usable die reading. An unreadable die supplies no event
temperature context and appears as unavailable in debug output. The retry is
covered by host tests only. The 2026-11-10 (UTC) bench boots were USB resets whose
first reading was already usable, so the retry is unchecked on the board.

## Firmware identity on the debug screen

The live debug page's top row keeps state and uptime intact, adding the
release version at the right only if all text fits in 21 characters with
a separating space. The `Debug ON` card shows the full version, including
its commit, in the 5x8 font on up to two lines; `Debug OFF` has no version.
`debug_status.h` receives the version as data and stays independent of Arduino.

## Trip lifecycle favors conservative mileage

`TripState` defines five states, advanced by `tripFsmOnFix()`:

- **IDLE:** a trusted speed at least `START_MPS` (2.235 m/s, about 5 mph)
  enters **ARMING**.
- **ARMING:** speed must stay at or above that threshold for `ARM_MS`
  (10 seconds). A slower or untrusted fix resets to IDLE. `gArmBuf` retains
  the opening fixes; `beginTrip()` writes them and counts their distance.
  Only a successful file start with enough space enters **ACTIVE**.
- **ACTIVE:** trusted fixes are recorded. Moving fixes above `END_MPS`
  (0.894 m/s, about 2 mph) add distance; speed at or below it enters
  **COOLDOWN**. A rejected speed is treated as zero and is not recorded.
- **COOLDOWN:** before any moving fix arrives, stopped fixes at or below
  `END_MPS` that pass the in-trip gate (1.0 m/s speed accuracy, 10 m
  horizontal accuracy) still enter the file straight away without adding
  distance. Once a trusted moving fix above 2 mph arrives, a held run starts
  in `gResumeBuf` (320 static slots, ~15 KiB DRAM, no heap or PSRAM
  allocation). Later stopped fixes join the same buffer in time order so short
  creeps in stop-and-go traffic accumulate across stops instead of being
  dropped; runs of consecutive held stopped fixes collapse to their first and
  last fix (keeping the first/last fix with HDOP at most 5.0 when an endpoint
  exceeds 5.0, matching `server/common/trip_summary.py`) while preserving
  `<trkseg>` gap markers, keeping confirmation flushes small and fast.
  Rejected fixes remain unrecorded and do not clear the held run.
  Resume confirms when the newest fix is moving and passes the in-trip gate,
  is at least 30 m from a fixed stop anchor, and the held run has accumulated
  at least three trusted moving fixes (not required to be consecutive, since
  short 5–6 m creeps can have only two moving fixes and degraded sky rejects
  intermediate fixes). The stop anchor is the fix that entered cooldown, or
  the preceding trusted ACTIVE fix if the entering fix was rejected; it does
  not follow parked wander or change during a size split. After a rejected
  entry the car was still moving at the anchor, so if the first trusted stopped
  fix is 30 m or more away, the anchor moves to it. Otherwise any wander at the
  real parking place would already count as 30 m out and resume the trip.
  A held run also confirms when the car has already stopped again somewhere
  else (#922). Good reception can last only a fix or two before the car parks,
  so the third moving fix never comes. Dropping the run then lost everything
  since the last good point, which could be hundreds of metres. `awayStop()`
  decides which stopped fixes count, and `RESUME_STOP_FIXES` (5) of them
  confirm the run. Each must be at least 30 m from the anchor, and a trusted
  fix closer than that clears the count. Rejected fixes in between don't. The
  accuracy they need depends on what the file ends with:
  - **A moving point:** the in-trip gate is enough. The car was last seen
    driving, so it must have stopped farther on, and with nothing held, one
    such fix is already written straight away. If a held fix shows the car
    stopped near the anchor, the next rule applies instead.
  - **A stopped point:** the car was seen to stop at the anchor, so parked
    noise is the likelier explanation. The fixes must pass the stricter
    trip-start gate (0.5 m/s, 5 m).
  The held run is then written like any other resume, and cooldown carries on
  from the new stop: the anchor becomes the confirming fix and the five minutes
  run from the first of the five. That is what would have happened if a third
  moving fix had resumed the trip just before it stopped. Keeping the old
  deadline instead would end a slow queue of poorly seen hops early. Five fixes
  fit inside the ten seconds that USB power must stay off
  (`VBUS_OFF_CONFIRM_MS`) before the trip closes, so switching the car off on
  arrival still keeps the ending. Fewer than five by then are dropped.
  At 1 Hz, 320 slots cover the 300-second cooldown plus its 20-second resume
  grace, so the buffer cannot overflow. If a higher-rate receiver (>1 Hz) still fills it, interior runs of
  three or more moving fixes thin by half (keeping endpoints and path shape),
  and as a last resort leading fixes drop up to the next moving fix so the
  server bridges from `gLastFix`; overflow never writes unconfirmed fixes to
  disk, so parked noise stays out of GPX.
  The original 300-second deadline (`COOL_MS`) stays in force, with one
  bounded exception (`cooldownExpired()`): a held run that is visibly pulling
  away, or has just stopped away from the anchor, may keep collecting for up to
  `RESUME_GRACE_MS` (20 seconds) past it. That needs a newest held fix that was
  moving, or a stop already counted by `awayStop()`, one of those within the last
  `RESUME_GRACE_GAP_MS` (10 seconds), and no other trusted stopped fix since the
  deadline; any of those failing, or the 320-second cap, ends cooldown, and
  expiry still takes precedence over resume. A drive-off that starts in the
  last seconds of a five-minute stop therefore resumes the same trip instead
  of splitting it (and, in sky that rejects its first fixes, losing the rest
  of the drive), while parked noise that stalls, or reports a stopped fix near
  the anchor, ends at 300 seconds as before. Stopped fixes that confirm a leg GPS
  missed (below) get the same grace; any others written before a moving fix
  keep the plain 300-second deadline. If no fix arrives at all, `loop()`
  finalizes a COOLDOWN trip at 320 seconds after `gCoolT0`.
  On confirmation, `gResumeBuf` writes chronologically from
  `resumeDepartureStart()`, splitting safely between points if needed; each
  step between written fixes, starting at the last fix written before the
  held run, adds to the firmware distance if either end was moving and there
  is no GPS gap (`<trkseg>` break) between them (#921). That is the server's
  rule except at gaps, which the firmware does not bridge, so its own total
  still reads low after a stretch of rejected fixes. Each step is added
  before the split check, so it lands in the piece that holds it. Held parked
  wander must stay out of the file, because the server would count it: writing
  minutes of poor-sky wander added up to a few hundred metres per stop.
  `resumeDepartureStart()` walks back from the newest moving fix, which is the
  confirming fix unless stopped fixes confirmed the run: a moving fix
  stays in the departure run while it is no farther from the stop anchor than
  every later moving fix, and a stopped fix stays while it is within
  `RESUME_DEPART_SLACK_M` (3 m) of that, until the run reaches a fix within
  3 m of the anchor (the car was back at the stop) and meets an earlier
  stopped fix. Held fixes before the run are dropped only if none of them
  got `RESUME_PARKED_M` (20.4 m, the largest parked-noise span observed
  while tuning #906, also used by the parked-noise tests) from the anchor;
  otherwise the whole held run is written, as before. The run starts at its
  first moving fix, and carries any `<trkseg>` break the dropped fixes had,
  so the server's straight step from the last written fix keeps the net
  displacement of anything dropped. Only back-and-forth inside the wander
  radius is lost, which the firmware can't tell from noise, so the rule errs
  low. Points are dropped, never moved.
  Deadline expiry, low storage and power-off discard everything still held.
  Because parked GPS noise can wander roughly 20 m, any move after a stop that
  never reaches 30 m from the stop anchor before cooldown ends or power-off—such
  as moving to the next parking space, circling a tight parking-garage ramp,
  or a final short creep right before parking—is not recorded. Nor is a leg GPS
  missed after a stop that was seen, if the new stop never gets five fixes at
  trip-start accuracy, as in a garage with a poor signal. A drive-off in
  the final second or two of a five-minute stop, or a crawl too slow to reach
  30 m within the grace, can still end the trip before it confirms. Real
  multipath can jump beyond 30 m even when its accuracy estimates pass, so
  this is a conservative noise filter, not proof of motion. Garage behavior
  still needs real receiver measurements.
- **A leg GPS missed (#923):** the car is seen to stop, drives on without one
  good moving fix, and is next seen stopped somewhere else. The server counts a
  step only if one end was moving, so it counted nothing for that leg, although
  both stops were in the file. The server can't tell such a leg from parked
  noise, because the GPX doesn't carry the receiver's accuracy estimates. The
  firmware has them, so it decides and marks the file:
  - `unseenLeg()` starts a leg when a trusted stopped fix is at least 30 m from
    the stop anchor and from the previous trusted fix, also stopped, and the gap
    between them was long
    enough to drive it. From a standstill to a standstill, at a hard 4 m/s² both
    ways, a car covers at most `t*t` metres in `t` seconds. Noise that drifts, or
    jumps from one fix to the next, leaves no such gap. The gap must show in both
    GPS time and the board's own clock, because GPS time can step, even backwards.
    A moving fix
    with HDOP above 5 doesn't hide a leg, because the server skips it. The first
    fix after a complete outage is one: RMC comes before GGA, so it still carries
    the outage's HDOP.
  - Five stopped fixes at trip-start accuracy, all at least 30 m from the first
    stop, confirm it. A trusted fix closer than that cancels it, so a stray fix
    or slow drift that returns to the real parking place isn't an arrival. Driving on
    confirms it too, if at least one such fix was seen at the new stop and the
    trip then resumes as usual. Until the leg is settled, stops counted before it
    can't confirm the held run under the #922 rule, because writing the run would
    forget the leg.
  - One point gets `<type>arrived</type>`, a standard GPX 1.0 element. That is the
    fifth fix, or the first one after the leg if fixes were being held. If the car
    drives on from a new stop that is already in the file, the last fix there is
    written again with the mark. Marking the drive-off instead would lose miles
    when the car turns back. The mark goes on a fix the server can join a leg to,
    with a time and an HDOP of 5 or less, if there is one. The server joins the marked point to the last point
    it counted with a straight line, unless the step from the previous point
    already counts for more, so a mark never lowers the miles. Cooldown
    then carries on from the new stop with a fresh five minutes, as after #922.
    The tracker adds the line to its own miles too, though the two can differ by
    up to about 20 m if it dropped parked wander.
  - Stopped fixes at the new stop are still written as they arrive, so a trip
    that closes before the fifth keeps its last position, just not the distance.
  - Two missed legs in a row can come out short if the stop between them got fewer
    than five accurate fixes. They count as one straight line, or only the first
    counts if fixes were being held at that stop.
  - A size split waits until the leg is confirmed or cooldown ends, because the
    next piece wouldn't have the stop the leg began at. That can put a piece tens
    of kB over 8 MiB, far below the server's 16 MiB limit.
  - Servers before v1.36 ignore the mark and count as they did. Updating the server
    doesn't recalculate summaries already written, so update it before the tracker.
- **FINALIZING:** `endTrip()` runs in the same FSM pass that requests it,
  rather than waiting for another fix. Ordinary completion returns to
  IDLE; size splitting can immediately start another piece. Write failures
  and low storage also force finalization.

The speed value comes from the NMEA Recommended Minimum Navigation
Information (RMC) sentence. `gpsSpeedTrusted()` gates its use with the
u-blox binary NAV-PVT (navigation position, velocity and time) message:
it must have arrived within 1,500 ms, report a valid navigation fix and a
3D or combined fix, and meet both accuracy limits. Starting a trip requires
speed accuracy at most 0.5 m/s and horizontal accuracy at most 5 m; during a
trip, including cooldown and resume, the limits are 1.0 m/s and 10 m.
This is arrival-time association at 1 Hz,
allowing either message order, rather than an exact epoch match.
The limits were kept after the road-test calibration in
[issue #178](https://github.com/RedEvoRS/esp32-gps-mileage-tracker/issues/178);
that does not establish parking-garage behavior.

`serviceGpsSpeedFallback()` enables RMC-only speed after more than ten
seconds without NAV-PVT. The initial wait starts only after boot receiver
configuration succeeds or gives up after five attempts; thereafter it is
measured from the last NAV-PVT. A transition warning announces fallback,
and a return message restores accuracy gating. RMC-only mode lacks those
accuracy checks and can accept false movement.

`endTrip()` closes every started trip, including short trips and pieces of
a split trip. The upload worker can pick up the finished GPX file.
Separately, `loop()` ends a recording trip after more than five minutes
without any valid RMC fix, including when no next fix arrives to drive the
FSM. Rejected speeds still
count as received fixes for this watchdog (`gLastFixMonoMs`). Its
five-minute interval equals `COOL_MS`, but the clocks are independent:
cooldown starts on the first stopped or rejected fix (`gCoolT0`) and is
checked on each fix; the watchdog starts at the last valid RMC and runs
even without another fix. Neither requires cooldown to expire first.
Cooldown has its own hard end in `loop()` as well: a trip still in
COOLDOWN 320 seconds (`COOL_MS + RESUME_GRACE_MS`) after `gCoolT0` is
finalized even with no fix to drive the FSM, so GPS silence after the
deadline no longer keeps a stopped trip open for five minutes after the
last fix.

The power-management unit (PMU) supplies the USB bus-voltage (VBUS) state.
`pollPmu()` clears only the INTSTS1..3 bits read in the current batch using
checked register writes before calling `powerOffForVbus()`, remembers already-handled
bits when a clear write fails so retries clear them without replaying actions
while dispatching only newly latched bits, retries failed startup `enableIRQ()`
calls, failed clears or a steady active-low `PMU_IRQ_PIN` at 100 ms, and
`serviceVbusRecheck()` periodically polls VBUS every 15 seconds so a missed edge
cannot leave power state stale. `observeVbusChange()` and `confirmVbusOff()`
require a ten-second loss and a fresh absent reading before ending a trip,
so brief dips leave it open. Unknown readings never
authorize power-off. The board
then stays awake on battery for upload opportunities. After ten minutes
idle on battery, `loop()` holds new network work and lets an upload drain
within a deadline. `powerOffForVbus()` closes the trip and can cancel both
the upload body and the response-header wait. When the network task is
idle and the upload file is closed, it requests journal sealing, locks and
unmounts storage. Sealing skips an SD card latched unavailable after a failed
capacity query, while usable-store failures and queued RAM records still warn.
If the abort deadline expires, it skips the journal
handoff and locks storage while leaving both filesystems mounted. Both
paths hold the filesystem lock through PMU shutdown and recheck VBUS
immediately before the shutdown request. If forced shutdown is cancelled or
returns, the tracker keeps the lock held through restart. USB insertion
powers it on again after shutdown.

A user long press calls `powerOffForVbus("user_long_press")` from
`pollPmu()` on core 1. Confirmed VBUS refuses shutdown and sets a display
request; `serviceProductionDisplay()` consumes it on that same core, just
like a short-tap status request. The USB-power card overlays either runtime
screen mode for the normal card interval. Automatic idle/critical-battery
requests and unknown VBUS readings do not request it. Debug mode changes
dismiss it with the other old cards. For an accepted user shutdown, core 1
synchronously draws the single-line `Switching off` card after trip closure
and any core-0 journal sealing, then holds it for one second before locking
storage.
The adapter's 10 ms bus timeout and first-error latch bound failed drawing;
there is no display acknowledgment wait. A failed display, degraded startup
or an automatic shutdown reason skips the card and hold. The final VBUS
check still immediately precedes PMU shutdown. USB returning during the
card or later preparation can cancel shutdown and show the USB-power card.
Unplug USB, hold POWER for 1–2 s and release, watch for `Switching off` then
a dark screen, and wait a few seconds. Pull the card **without pressing
anything**. Any POWER press, even a tap, switches an off board on. Holding
about six seconds forces power-off without closing files. If in doubt,
use the 10-minute battery idle fallback with the exact conditions in the
[card precautions](README.md#microsd-card).

## Compact GPX with recoverable tails

The GPS Exchange Format (GPX) output is version 1.0 (`GPX_PROLOGUE`,
`appendTrkpt()`). It allows `<speed>` and horizontal dilution of precision
(HDOP, `<hdop>`) directly on `<trkpt>`, avoiding a speed-extension wrapper.
Each point keeps position, optional time, speed and HDOP; elevation,
course and satellite count are omitted to keep storage use small.

`beginTrip()`, `writeOrBufferTrkpt()` and `endTrip()` write incrementally.
Each point is formatted as a complete line. `FileWriter::commit()` checks
the write, sync and close results. A failed opening commit or append goes
through bounded repair. Complete points are kept, and failed reads or a
tail beyond the scan budget leave the file for boot repair.

The SD file system keeps a backup copy of its allocation table and a sector
with free-space hints. The bundled FatFs can ignore a failed write to either
one. Stage 4 installs a disk callback after mounting the card and counts every
failed sector write reported by Arduino's SD driver. GPX writers and repairs
compare the count across the whole operation, from open through close, while
holding the filesystem lock. A new failure takes the usual trip write-error
path even if every file call returned success. The diagnostics journal checks
the same count for its writes and directory changes. LittleFS uses its own
file results.

The callback forwards the original write once and adds no card reads or
writes. It uses the SD callbacks and drive allocation of the pinned Arduino
core, so an upgrade must review the adapter before it will build. The check
detects a driver-reported failure during the operation. A later successful
operation cannot tell us whether the earlier failed sector was repaired.

`receiveGpsNmea()` marks a new `<trkseg>` after a gap greater than five
seconds from the last accepted fix. If both fixes have valid UTC, the gap
uses their GPS epochs; otherwise it uses unsigned monotonic elapsed time.
A backwards UTC correction also breaks continuity rather than bridging it.
Segment markers travel with the fix, including through buffers. The same
rule resets ARMING on missing GPS coverage, but preserves the window when
contiguous fixes were merely processed late. The no-next-fix ARMING timeout
and other lifecycle deadlines still use monotonic time.
This lets consumers recognize missing coverage instead of drawing one
continuous segment across it.

Untimed fixes use a 90-point ring (`gPend`, `writeOrBufferTrkpt()`). When
full, the oldest point is committed without a time before accepting more.
`flushPending()` writes the remaining tail before the next timed point or
at trip end. The in-memory tail can be lost on reset.

At boot, `setup()` calls `fsckAllTrips()` on both mounted stores before
networking starts. `repairTrip()` looks backwards in 256-byte blocks for the
last complete `</trkpt>`, retaining seven bytes between blocks so a split tag
is recognized. Zero-filled or garbage tails are skipped the same way. Every
verified block feeds the watchdog. Files with no complete points are removed;
read errors never authorize removal. Repair and upload use the same tail
check. A complete file ends with `</gpx>` followed only by optional XML
whitespace.

New repairs shorten the original file immediately after that point, then add
a newline and the closing tags. The bytes match the former copy-based repair,
without needing space for a second trip or creating a `.fix` file. Arduino's
file interface has no truncate and hides sync/close errors, so
`trip_repair_vfs.h` uses the already-mounted virtual filesystem (VFS) directly:
`/sd` for SD and `/littlefs` for internal flash, matching the mount calls.
It opens the existing file without creating it, calls `ftruncate()`, syncs
the cut, seeks explicitly to the cut, appends, syncs again and checks close.
Syncing before the append commits the shortened File Allocation Table (FAT)
chain before more clusters can be allocated. Any failed operation reports a write failure, including
when the closing bytes were written but sync or close failed.

A reset after the cut leaves every complete point in an incomplete document;
the next boot adds the same closing tags. A partial append can be cut back
and retried too. FAT metadata itself is not power-loss atomic;
these checked calls cannot repair a damaged filesystem or guarantee what a
card has physically persisted. A failed sync/close may leave the complete
document on disk; it is still reported as failure on that attempt.

`endTrip()` runs on the GPS-reading core with the filesystem lock held. Its
repair checks for the exact GPX epilogue and rewrites it at the same offset
to sync intact closing tags. Otherwise it scans up to 4 KiB backwards
after reading the epilogue-sized tail.
Normally only one 256-byte block is needed, regardless of trip length. If
the damage is longer, it leaves the file untouched for boot recovery rather
than blocking GPS on a whole-file pass. Driver truncate/sync/close latency
still needs measurement on hardware. New repairs omit the diagnostic point
count (`pointsKnown=false`); boot recovery also avoids counting the retained
prefix because that adds a full-file read without helping recovery.

`recoverRepairCopy()` still handles `.gpx.fix` files left by older firmware,
retaining ambiguous copies and quarantine-name collisions. That legacy path
may compare/count the whole file and use `publishRepair()`; it is deferred
to boot if encountered during `endTrip()`. On SD, publishing a verified,
closed legacy copy removes the old destination before renaming. An orphan
copy remains discoverable after an interrupted replacement. Rename failure
reasons remain specific to this legacy path; new repairs use existing read,
write and parse reasons. E4006 write-condition and E4007 recovery-failure
reporting still go through the existing helpers.

`mountTripStorage()` selects SD first and LittleFS fallback for new trips.
Both stores must open `/trips` as a directory before they can record or
upload trips. An existing regular file at that path is preserved for
recovery. LittleFS can stay mounted for the diagnostics journal even if
its trip directory is unusable. E4003 reports when neither store can record.
Before mounting SD, the firmware disables BLDO1 and sets 3.3 V. It checks
the voltage selection before enabling the rail, then verifies the enable
bit and voltage. The register reads determine whether setup succeeded.
It repeats the sequence up to three times, with a 10 ms pause before
each retry. If the rail still cannot be verified, firmware attempts to
turn it off and skips the mount.
The existing SD-unavailable path reports E4001 at startup.
A card that mounts and then fails the FAT or trip-directory check stays
powered for 500 ms after unmount. If the card never mounts, power-off starts
without the settle delay. Cleanup reads back BLDO1 after each disable attempt
and prints a serial warning if power-off remains unconfirmed after three attempts.
A failed capacity query disables SD recording and uploads until reboot.
Two failed recording pieces without a clean close between them disable SD
recording until reboot while leaving readable trips eligible for upload.
The current piece is closed or left for recovery before a new trip can use
LittleFS. Each store rotates its starting position between upload batches
so repeated failures leave room for later files. HTTP 200 authorizes
deletion of the local copy. SD is never formatted. LittleFS mounts with format-on-failure
disabled: unreadable or non-erased storage is preserved. The sole
provisioning exception is `mountFlashStorage()`: after
`tripPartitionIsErased()` reads **every byte** as `0xFF`, it formats that
empty partition once. A mount failure alone never authorizes erasure.

The Supreme's 8 MiB table keeps the NVS, OTA data and factory app regions in
place for app-only updates. The `spiffs` partition starts at `0x190000` and
ends at `0x7F0000`, where the 64 KiB coredump partition starts. App-only
updates keep the original 2.375 MiB `spiffs` partition on older boards.
Trip space and boot logging use the mounted filesystem's capacity and usage,
with any unspent part of the 64 KiB LittleFS diagnostics reserve deducted.

Arduino ESP32 3.3.11 sets `grow_on_mount` in `LittleFS.begin()`. The bundled
[esp_littlefs 1.22.2](https://github.com/joltwallet/esp_littlefs/blob/v1.22.2/src/esp_littlefs.c)
reads the block count from the superblock, then grows a mounted filesystem
to the partition's size if it is larger. A grow failure is reported as a
mount failure and still has to pass the full erased-partition check before
firmware can format. The supported upgrade to the larger store is a first
install with a full erase. See the [firmware guide](README.md#using-the-larger-internal-store)
for internal-trip backup, card-based enrollment restoration and recovery.

`tripShouldSplit()` reserves pending points, another point and closing
tags to keep each finished piece below 8 MiB, or tens of kB over if it is waiting
for a leg GPS missed (see COOLDOWN above). `tripFsmOnFix()` closes the
old piece and starts the next without re-arming, sharing the boundary fix
and preserving any cooldown deadline, provided the same store can still record.

The host fault tests exercise write failures, repair, interrupted
replacement, buffering and splitting (`host_test/test_fs.cpp` and
`host_test/test_gps.cpp`). They model filesystem behavior; they do not prove
physical flash or SD/FAT power-cut durability. Real SD recording and uploads
are documented in [the firmware guide](README.md), but a worst-case
power-loss bound, including a one-point-loss guarantee, is **not hardware
verified**. Clean battery-backed shutdown remains part of the design.

## A trackpoint owns its timestamp

`receiveGpsNmea()` processes each committed RMC immediately.
`validRmcClockFields()` and `setClockFromGps()` validate that sentence's
date/time, including month lengths and leap days, before `buildFix()` stores
its 64-bit Coordinated Universal Time (UTC) epoch. The trackpoint epoch is
captured before rate-limited system-clock synchronization. Receipt age is
used only for the system clock.

`isoFromEpochMs()` writes whole seconds for zero centiseconds, otherwise
three fractional digits (`.sssZ`) preserving the RMC's centisecond value.
`appendTrkpt()` emits `<time>` only when that fix has its own valid epoch.
Missing or invalid epochs stay untimed even after clock synchronization,
including buffered points: `flushPending()` never invents their times.

The real-time clock (RTC) anchors diagnostic timestamps only
(`rtc_runtime.h`, `RtcRuntime::begin()`; `diagnostic_clock.h`,
`DiagnosticClock::fill()`). Neither RTC time nor the synchronized system
clock supplies GPX timestamps. A correct clock cannot reconstruct a
missing position epoch.
