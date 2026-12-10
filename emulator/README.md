# Stage 4 PC Emulator

The emulator runs the **unchanged** Stage 4 firmware (`firmware/04_trip_logger/`)
directly on your PC so you can exercise boot, power-off, reboots, watchdog
resets, storage failover, WiFi/SNTP, diagnostics, and uploads against a
throwaway local ingest service without a T-Beam Supreme connected.

It is a local developer tool only (not a CI job). The existing host test suite
in `firmware/host_test/` remains the CI guard for the shared Arduino/ESP32
stubs.

## What It Is — and What It Can't Tell You

The emulator compiles an isolated copy of `04_trip_logger.ino` against the
host-test stubs with optional hooks enabled:

- Both FreeRTOS tasks (`loop()` on core 1 and `networkTask` on core 0) run as
  two threads coordinated by a deterministic baton scheduler and virtual clock
  (`1x`, `Nx`, or `max` speed).
- Every boot is a fresh OS process launched by `emulator/emu.py`.
- NVS, microSD, and LittleFS writes are written through to a per-board folder
  under `emulator/state/<board>/`.
- The startup watchdog's retained `RTC_NOINIT` record survives warm resets
  (`sw_restart` and `wdt`) and is cleared on cold power-on (`power_on`).
- Simulated peripherals cover the AXP2101 PMU (rails, VBUS/USB, battery, die
  temperature, IRQ pin 40, POWER short/long press, BOOT+POWER debug toggle,
  shutdown), PCF8563 RTC, BME280 air temperature, WiFi scan/join, SNTP, PSRAM
  allocation failure, and SD/LittleFS capacity and fault injection.
- Uploads use real HTTP/1.1 sockets to a throwaway local `server/mileage-ingest`
  process on `127.0.0.1` with a random token and `DISPLAY_TZ=UTC`.
- Device hooks in `emulator/board/devices.{h,cpp}` connect external GPS receiver
  and SH1106 OLED models.

**What it cannot prove:** real MAX-M10S RF reception and antenna behavior,
actual battery discharge or charging physics, microSD/LittleFS wear or real
power-cut durability, ESP-IDF driver quirks (such as USB CDC stalls or FatFs
driver bugs), true dual-core race timing, or SX1262 LoRa hardware behavior.
Bench and road testing on the board remain required for those.

## Prerequisites and Setup

Work from the repository root.

### Windows (Git Bash + Python venv)

1. Open **Git Bash** (not PowerShell or the Windows/WSL `bash` launcher).
2. Create or reuse a Python 3.12+ virtual environment (at a path **without
   spaces**) and install ingest dependencies plus Zig's C++ compiler:

   ```bash
   python -m venv "<venv>"
   export PYTHON="<venv>/Scripts/python.exe"
   "$PYTHON" -m pip install -r server/mileage-ingest/requirements.txt
   "$PYTHON" -m pip install ziglang
   export CXX="$PYTHON -m ziglang c++"
   ```

3. Install **TinyGPSPlus 1.0.3** (e.g. via Arduino IDE Library Manager) and
   point `TINYGPS_DIR` to its `src/` folder if it is not at the default path:

   ```bash
   export TINYGPS_DIR="$HOME/Documents/Arduino/libraries/TinyGPSPlus/src"
   ```

### Linux

1. Install `g++` (or `clang++`) and Python 3.12+:

   ```bash
   python3 -m venv "<venv>"
   export PYTHON="<venv>/bin/python"
   "$PYTHON" -m pip install -r server/mileage-ingest/requirements.txt
   ```

2. Optionally set `TINYGPS_DIR` to TinyGPSPlus 1.0.3's `src/` folder (defaults
   to `~/Documents/Arduino/libraries/TinyGPSPlus/src`).

## Build and Run

Build the virtual board binary:

```bash
bash emulator/build.sh
```

Start the emulator (automatically starts a throwaway local ingest on
`127.0.0.1`, prints its port and data folder, and boots the board):

```bash
"$PYTHON" emulator/emu.py --speed 60
```

Useful startup options:

- `--board <name>` — board folder and `DEVICE_ID` (default `emu-01`).
- `--speed <N>|max` — virtual clock multiplier (`1`, `60`, `max`).
- `--build` — rebuild the board binary before starting.
- `--reset-state` — wipe `emulator/state/<board>/` for a fresh flash/NVS/SD.
- `--ingest-dir <dir>` — keep local ingest data (`events.db` and uploaded GPX)
  in `<dir>` instead of a temporary folder removed on exit.
- `--keep-ingest` — keep the auto-created temporary ingest folder on exit.
- `--usb on|off`, `--card in|out`, `--wifi on|off`, `--battery <pct>`,
  `--psram-fail`, `--sd-corrupt-fat`, `--hang-startup`.

## Interactive Commands

Type commands into `emu.py` while running. Prefix any board command with
`@<mono_ms>` (for example `@5000 usb off`) to schedule it at a specific virtual
millisecond since boot.

| Command | Effect |
| --- | --- |
| `usb on\|off` | Connect/disconnect USB VBUS; a rising `off -> on` edge boots a powered-off board |
| `power short\|long` | Short or long POWER press via PMU IRQ (wakes a powered-off board) |
| `boot+power` | Hold BOOT (GPIO 0) past debounce and tap POWER to toggle runtime debug mode |
| `card in\|out` | Insert or remove the microSD card |
| `wifi on\|off\|fail` | Show home AP, hide home AP, or fail WiFi join |
| `server up\|down` | Start or stop the throwaway local ingest server |
| `antenna on\|off` | Toggle GPS antenna state (forwarded to the GPS hook) |
| `speed <N>\|max` | Change virtual clock speed while running |
| `battery <pct> [mv]` | Set battery state of charge and optional millivolts |
| `temp <die_c> [air_c]` | Set PMU die and BME280 board air temperatures (C) |
| `sd corrupt-fat on\|off` | Inject or clear damaged FAT32 sectors (triggers E4011 on mount) |
| `sd write-fail on\|off` | Inject or clear microSD write failures |
| `flash write-fail on\|off` | Inject or clear LittleFS write failures |
| `sntp on\|off` | Enable or disable simulated SNTP responses |
| `hang [loop\|startup]` | Simulate a loop or startup hang to exercise the task watchdog |
| `status` | Print world, board, and local ingest summary |
| `help` | List commands |
| `quit` | Stop the board and local ingest |

Serial output is written to the console and appended to
`emulator/state/<board>/serial.log` with virtual-time stamps.

## Board/Supervisor Protocol

`emu.py` and the `board` binary exchange one UTF-8 JSON object per line over
`stdin`/`stdout`:

- **Board -> Supervisor:**
  - `{"type":"ready","mono_ms":0,"utc_ms":...,"reset_reason":"power_on|sw|wdt"}`
  - `{"type":"serial","mono_ms":...,"utc_ms":...,"text":"..."}`
  - `{"type":"state","mono_ms":...,"utc_ms":...,"usb":...,"battery_pct":...,...}`
  - `{"type":"exit","reason":"off|sw_restart|wdt|quit|error","mono_ms":...,"utc_ms":...}`
- **Supervisor -> Board:**
  - `{"cmd":"usb","on":false,"at":5000}` (`at` is optional virtual `mono_ms`)
  - Commands: `usb`, `power`, `boot_power`, `card`, `wifi`, `antenna`,
    `battery`, `temp`, `sd_fault`, `flash_fault`, `sntp`, `speed`, `hang`,
    `status`, `quit`.

## Safety Rules

- **Never compiles real `secrets.h`:** `emulator/build.sh` copies the sketch
  sources into `emulator/build/sketch/` *excluding* `secrets.h`, supplies
  `emulator/board/emu_secrets.h` instead, and never adds
  `firmware/04_trip_logger/` to the compiler include path.
- **Loopback only by default:** the board HTTP client refuses any host other
  than `127.0.0.1`, `localhost`, or `::1` unless `--allow-remote <host>` is
  explicitly passed. Never point the emulator at a production server.
- **No generated files in git:** `emulator/build/` and `emulator/state/` are
  gitignored.
