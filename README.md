# GPS Mileage Tracker (without a phone)

Deducting business mileage requires a log: the date, distance, destination,
and business purpose of each trip. Phone apps will keep one, but they depend
on the phone being in the car with location access, and may require a
subscription or send your location history to the vendor's servers.

This project moves mileage logging onto a small GPS board that lives in the
car: a LilyGO **T-Beam Supreme with the u-blox MAX-M10S GPS** (choose the
MAX-M10S version, not the L76K version). It detects trips from GPS speed,
saves each track as a GPX (GPS Exchange Format) file on a **SanDisk 32 GB
Max Endurance** microSD card, and uploads the stored trips over your home
WiFi when you park.

The server side is two small Flask services on your local network (LAN).
One accepts the uploads and computes trip distance. The other shows each
trip on a map, records its business purpose, and exports the log as CSV
(comma-separated values) or XLSX (Excel) files.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/viewer-trip-desktop-dark.png">
  <img src="docs/images/viewer-trip-desktop-light.png" alt="A trip in the viewer: the route drawn on an OpenStreetMap map of Madison, Wisconsin, with the annotation form beside it. Business is selected, the Destination has been filled in from the trip's end place, and the Save button is in view. Previous, Auto lookup and Next buttons sit above the trip's date, distance, duration and speeds.">
</picture>

*Annotating a trip in the viewer. This trip and the business names in it are
invented; see [The viewer](#the-viewer).*

Tracks and annotations are stored on your own server. These features
contact services outside it:

- The viewer fetches OpenStreetMap tiles to draw maps.
- If you turn on place lookup, the viewer sends the trip endpoint you click
  to the provider you configure. That provider can be your own Nominatim
  server on your network, which keeps lookups completely local; it needs
  disk space and memory for your area's map data. See
  [place suggestions](server/README.md#endpoint-place-suggestions).
- When GPS time isn't available yet, the tracker asks the public time
  servers `pool.ntp.org` (first) and `time.nist.gov` (backup) for the time,
  only while it's on your home WiFi to upload. These addresses are built
  into the firmware.

## Where it's at

**Current versions:** firmware **v1.16** · server **v1.35**

The tracker and server have been in daily use since **v1.00**. The firmware side is mostly completed and most of the work now is going into the server side of things. Later fixes
are listed on the
[releases page](https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases).

**Have the older T-Beam V1.2?** This project started on the LilyGO TTGO
T-Beam V1.2 (ESP32 + NEO-M8N) and no longer supports it. Its last firmware
and instructions are on the frozen
[`tbeam-v1.2` branch](https://github.com/RedEvoRS/esp32-gps-mileage-tracker/tree/tbeam-v1.2);
nothing on `main` applies to it.

## How it works

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/how-it-works-dark.svg">
  <img src="docs/images/how-it-works-light.svg" alt="Flowchart in three lanes. In the car: ignition on switches the board on from car USB power; trip detection starts a trip above 5 mph for 10 s and ends it below 2 mph for 5 min; recording saves every GPS point as GPX on the microSD card, or internal flash without a card; at ignition off the board closes the trip, runs about 10 minutes on battery to upload over home WiFi, then powers off until the next ignition. Over home WiFi with a bearer token, trips go to POST /upload and the health journal to POST /v1/device-events; the board deletes a trip only after the server replies 200 OK. On the home server, ingest (port 8090) adds up the miles and writes the trip files and the health journal (events.db); the viewer (port 8091) reads both; an optional monitor reads events.db. For you: a trip map, business purpose notes, a CSV or XLSX mileage log, Device health, and optional phone alerts through self-hosted ntfy.">
</picture>

The board decides on its own when a trip starts and stops. Going faster than
5 mph for 10 seconds starts one. Staying under 2 mph for 5 minutes ends it,
so a long red light doesn't split a drive. Five minutes without a GPS fix
also ends the trip. Once a trip starts, the board saves it for upload
regardless of its duration or distance.

The board writes each GPS point to the trip file and closes the file straight
away, to limit data loss if power is cut. Recovery from a power cut during a
write hasn't been tested on the board.

The board gets power from the car's USB port, with the 18650 battery as
backup.
When the port goes dead, it closes the trip and stays on battery for 10 more
minutes to upload over home WiFi (longer if an upload is still running). Then
it switches itself off completely, and switches back on when the USB port
gets power the next time you start the car.

Alongside the trips, the board keeps a small journal of its own health:
numbered error codes such as a lost GPS antenna, a full card or a refused
upload. It uploads the journal after the trips, and the viewer's **Device
health** page shows it. The server can also send those faults to your phone
through a self-hosted ntfy notification service.
[DIAGNOSTICS.md](DIAGNOSTICS.md) describes the whole framework and lists
every code.

If no card mounts at boot, the board stores trips in its internal flash
instead and uploads them from there. The 6.375 MiB internal fallback holds
about 15 hours of driving between uploads.
If the board detects that the card has stopped responding while it
runs, new trips use internal flash, if available, until restart; the current
trip stays on the card for recovery.
Either way, Device health shows the missing card as error E4001.

The server adds up distance between GPS points. A step counts only when at
least one end is above 2 mph, so wobble while parked doesn't add miles. Bad
fixes and impossible jumps are skipped, and a gap in coverage, like a tunnel
or parking garage, is joined with a straight line. That line can miss road
distance, and GPS noise can add some, so the total is an estimate.

## The viewer

The viewer is where the mileage log gets written. The board records where
and when you drove; you add the business purpose. Sign in from a browser on
your network, desktop or phone.

The trip list shows your business, personal, other and unclassified miles for
the year you pick, and exports the log as CSV or XLSX. Each trip page has its
annotation form beside the map, with **Save** in view on a laptop screen,
as in the screenshot at the top of this page.

Going through a week of trips takes a few clicks per trip:

1. **Open a trip.** If place lookup is set up with **Auto lookup** on, the
   start and end places are looked up as the page opens, and an empty
   Destination is filled with the end place. Nothing is saved until you
   press Save.
2. **Pick a purpose:** Business, Personal or Other, one click each.
3. **Check the Destination, add a note if you want one, and Save.**
4. **Next** goes to the next trip down the list, without going back to it.

Place lookup is optional and off until you configure it; see
[place suggestions](server/README.md#endpoint-place-suggestions). With your
own Nominatim server on your network, lookups take a fraction of a second.
A third-party provider usually allows only about one request per second, so
expect a short wait on each trip.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/viewer-trip-phone-dark.png">
  <img src="docs/images/viewer-trip-phone-light.png" width="300" alt="The same trip page on a phone: the Previous, Auto lookup and Next buttons, the date and stats, then the annotation form with Business selected, the Destination filled in and Save, and the map below.">
</picture>

On a phone, the form sits above the map.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/viewer-trip-list-dark.png">
  <img src="docs/images/viewer-trip-list-light.png" alt="Trip list: year filter, Export CSV and Export XLSX buttons, totals of 21.235 business, 20.455 personal, 0.000 other and 10.084 unclassified miles, then a table of trips with date, distance, duration, average speed, purpose, destination, note and a Map / Edit button.">
</picture>

The screenshots use invented trips on public roads in Madison, Wisconsin, and
the business names in them are made up. The full feature list, including
merging split drives, removing trips and closing a tax year, is in
[Viewer / export UI](server/README.md#viewer--export-ui).

## What you need

- **LilyGO T-Beam Supreme with u-blox MAX-M10S GPS** (not L76K) and a
  **microSD card formatted FAT32**. A SanDisk 32 GB Max Endurance is the
  tested card; exFAT is unsupported. See
  [microSD card](firmware/README.md#microsd-card).
- **A protected 18650 lithium-ion battery** for the board's onboard
  holder. Match its + end to the + marking on the holder. Keep it fitted:
  when the car switches off, the battery keeps the board running long
  enough to close the trip, upload it over WiFi and switch off cleanly. It
  also lets the GPS start faster on the next drive.
  See the hot-climates warning below.
- **An external GPS antenna (recommended).** The small GPS antenna that
  comes with the board has a short cable and sits inside the case, where it
  won't have a clear view of the sky from inside a car. Use an external
  active GPS antenna that works at 3.3 V and has an SMA plug. The default
  setup uses a short IPEX (u.FL) to SMA adapter cable for the board's **GPS**
  socket. After flashing the tracker, you can also
  [use the case SMA socket for GPS](#use-the-case-sma-socket-for-gps) without
  an adapter cable. Mount the antenna where it can see the sky, such as the
  dashboard or rear shelf.
  Tested with a Geekstory active GPS+GLONASS antenna (3–5 V, SMA male, 3 m
  cable, magnetic base); any antenna with those specs should work.
- **The board's 915 MHz LoRa antenna**, fitted before the board first gets
  power.

> [!CAUTION]
> **Attach the 915 MHz LoRa antenna before the board gets any power:**
> before inserting the battery and before plugging in USB. The board ships
> with factory firmware that can transmit, and transmitting without an
> antenna can permanently damage the LoRa radio. This project doesn't use
> LoRa, but the antenna must stay on until this project's firmware is
> flashed (Step 2).

- **A car USB port that switches off with the ignition.** The board uses
  that power cut to end the trip and, later, the power coming back to
  switch on.
- **A case.** The tested one is a
  [remix of Alley Cat's T-Beam Supreme case with an external GPS window](https://makerworld.com/en/models/3496457-alley-chat-ts2-tbeam-supreme-remixed-external-gps)
  (CC BY-SA, like the [original](https://makerworld.com/models/574656-alley-chat-ts2-new-tbeam-supreme-case-by-alley-cat)),
  printed in PETG, which copes with a hot car better than PLA. The original
  case knocks the GPS antenna plug off; see
  [Fitting it in the case](firmware/README.md#fitting-it-in-the-case).
- **A Debian 13 server** on your home network, with a stable LAN address,
  SSH (Secure Shell) access, a normal login with sudo, and
  **Docker Engine with Compose v2** already usable by that login.
  [Deployment Steps 0–1](DEPLOY_DEBIAN.md#step-0--confirm-ssh-works)
  cover preparation. Leave room for Docker images and trips, plus 10 GiB
  free for the first firmware build (its builder image stays at about
  2.7 GB). Automatic backups currently need the server login's numeric user
  ID to be 1000; see [backups](DEPLOY_DEBIAN.md#step-10--backups).
- **A Windows, macOS or Linux PC**, a **USB-C data cable**, and OpenSSH
  (`ssh` and `scp`) access to the server. macOS/Linux also need Bash, curl,
  tar and jq; see [flashing prerequisites](firmware/README.md#flash-from-the-server-build).
- **Visible 2.4 GHz home WiFi** reaching your parking spot; 5 GHz and hidden
  networks do not work.

> [!CAUTION]
> **Hot climates: the 18650 battery can overheat in a parked car.** A car
> left in the sun can get hot enough inside to damage a lithium-ion cell,
> and a damaged or overheated cell can swell, leak, vent or catch fire. The
> firmware pauses charging when the board's power chip reports a high
> temperature, but that's an indirect estimate, not a reading of the cell,
> and it can't cool a cell that heats up while the car is parked.
>
> To lower the risk:
>
> - **Keep the board out of direct sunlight and mount it as low in the car
>   as you can**, such as a footwell or under a seat. The dashboard and rear
>   shelf get the hottest. With an external GPS antenna, the antenna can
>   sit where it sees the sky while the board stays low; check that your
>   home WiFi still reaches the board there.
> - **Replace the cell** if it's swollen, dented, leaking or its wrap is
>   torn.
>
> **You build and use this at your own risk.** The authors and contributors
> accept no liability for any damage, injury, fire or other loss arising
> from the hardware, the battery or the software. See [License](#license):
> it comes with no warranty. More on the battery in
> [Put it in the car](firmware/README.md#put-it-in-the-car).

### Use the case SMA socket for GPS

A short IPEX (u.FL) cable, called a pigtail, connects the case SMA socket
to **LORA** on the board. Once the tracker firmware is running, you can
move that cable to **GPS** and plug the active GPS antenna straight into
the case SMA socket.

> [!WARNING]
> **Move the pigtail only after flashing this project's tracker firmware.**
> The tracker switches off the LoRa power rail (ALDO3) at startup and
> verifies that it is off. Factory Meshtastic firmware can transmit, and
> transmitting without an antenna can permanently damage the LoRa radio.
>
> **With the pigtail on GPS, the LoRa radio has no antenna at all.** Before
> flashing the factory backup, Meshtastic or any other firmware, switch the
> board off cleanly, move the pigtail back to **LORA**, and attach the LoRa
> antenna to the SMA socket.

1. After flashing the tracker, open a serial monitor at 115200 baud and
   briefly press **RESET** so you see startup from the beginning. Check
   that it shows `LoRa rail (ALDO3) verified off`. If it shows
   `DEGRADED: LoRa rail (ALDO3) could not be verified off` instead, leave
   the pigtail on **LORA**.
2. Switch the board off cleanly before moving the pigtail. Unplug USB, hold
   **POWER** for 1–2 seconds on battery, then release. Watch for `Switching off`,
   then a dark screen, and wait a few seconds for shutdown to finish.
3. Move the pigtail from **LORA** to **GPS**. Press the plug on until it
   clicks. These plugs are rated for about 30 connections. Each move uses
   one cycle on both sockets.
4. Screw the active GPS antenna onto the SMA socket. The LoRa antenna can
   stay off during normal tracker use.

## Setting it up

The setup scripts download from GitHub: the scripts and source bundle come
from **this repo's releases**, and the flash scripts fetch **esptool from
Espressif's releases**. Docker and the firmware toolchain need internet access
too.

Piping `curl` into Bash (or `irm` into `iex` on Windows) runs the script
immediately with your account's permissions, so only do it if you trust the
source. Each step below also shows how to download the script and read it
before running it. The bundle checksum checks the files the script downloads,
not the script itself.

<a id="1-get-the-code"></a>
<a id="2-set-up-the-server"></a>

### Step 1 — Set up the server

Debian 13 is the main path below. **Unraid 7.3+ (7.x)** is also supported;
follow [the Unraid runbook](DEPLOY_UNRAID.md) for root login, pool storage,
Docker prerequisites and cron backups. Automated tests cover the
Unraid-specific setup using fake host commands, but setup hasn't yet been
checked on a real Unraid server. Unraid 8.x is not supported yet.

Connect with `ssh <user>@<host>`. **In that SSH session on the Debian server**,
run as your normal login, not root:

```bash
curl -fsSL https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases/latest/download/setup.sh | bash
```

Or download, inspect, then run:

```bash
curl -fsSL https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases/latest/download/setup.sh -o setup.sh
less setup.sh
bash setup.sh
```

It verifies the release bundle, copies it into `~/mileage-tracker`, and runs
`install.sh`. That asks for the server's LAN address, your timezone, the
admin login, an optional everyday login, backups and optional notifications,
then builds and checks the server. For `BIND_ADDR`, choose the server's LAN
address, not all interfaces: Docker's published ports bypass the UFW
firewall. See the [deployment runbook](DEPLOY_DEBIAN.md).

**Accept “Build your tracker firmware now”** to prepare Step 2. The first
build asks before downloading a **toolchain of about 1.8 GB** (2.7 GB once
installed); later builds reuse it. It asks for:

- your WiFi settings
- a name for the board (no default; shown on the status card and in Device health; 1–32 lowercase letters, digits, `-` or `_`, starting with a lowercase letter or digit)
- the server address and port (default 8090)

It reads the upload token from the server's `.env` itself. If the server has
no saved diagnostics revision for this device name, it also asks whether the SD card is
fresh and whether the board has never been enrolled. Answer truthfully: only
two yeses build the one-time enrollment and cleanup firmware. Reusing a board,
card or device name? See
[enrollment recovery](DIAGNOSTICS.md#snapshot-revision-enrollment-and-recovery).

After the last question, compiling takes a few minutes (two builds for a
first enrollment). Compiler output stays hidden because it can include your
credentials, so the terminal only prints which build is running and a
`Working...` progress line every 15 seconds until it finishes; don't cancel
it.

**Keep `firmware-out/` private:** its owner-only directories/files (0700/0600)
contain firmware with your WiFi password and upload token built in. Do not
share or commit them. The settings are compiled in; changing WiFi, token or
server address requires another build and flash.

When setup finishes, note the Step 2 commands it prints, then type `exit` to
return to your PC.

<a id="3-flash-the-firmware"></a>

### Step 2 — Flash the tracker

**On the PC connected to the board**, close any serial monitor and run the
command below for your operating system. The commands printed by Step 1 select the release you
installed. For a custom server folder, use its Windows saved-script command
or its macOS/Linux command. The examples below use the latest release and the
default folder.


**Windows PowerShell (5.1 or 7):**

```powershell
irm https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases/latest/download/flash.ps1 | iex
```

It asks for the server as `<user>@<host>` or as an alias from your PC's SSH
config (`<alias>`). To read the script first, or to pass `-Server` yourself,
save it first (the `irm | iex` form can't pass arguments):

```powershell
Invoke-WebRequest https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases/latest/download/flash.ps1 -OutFile flash.ps1
Get-Content .\flash.ps1
powershell.exe -ExecutionPolicy Bypass -File .\flash.ps1 -Server '<user>@<host>'
```

If copying fails with "Connection closed", see the
[flashing prerequisites](firmware/README.md#flash-from-the-server-build).

**macOS/Linux Terminal:**

```bash
curl -fsSL https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases/latest/download/flash.sh | bash -s -- --server '<user>@<host>'
```

Or download, inspect, then run:

```bash
curl -fsSL https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases/latest/download/flash.sh -o flash.sh
less flash.sh
bash flash.sh --server '<user>@<host>'
```

Both scripts copy your private firmware from the server over SSH, check
its hashes and partition table, and show the firmware version and recognised
internal store size (`--server '<alias>'` works on macOS/Linux too). A first
install requires one of the project's two supported partition tables. A
structurally valid but unrecognised table triggers a warning on app-only
updates and cleanup. With a supported layout, the interactive script asks:

> First install (new board, or full re-provision; never for a routine
> update)? Backup, full erase, write four parts? [y/N]

**First install (new board):** answer **yes** (type `y`), then:

1. When asked, put the board in download mode: hold **BOOT**, plug in USB
   (or tap **RESET**), wait 2–3 seconds, then release BOOT.

   <picture>
     <source media="(prefers-color-scheme: dark)" srcset="docs/images/supreme-buttons-dark.svg">
     <img src="docs/images/supreme-buttons-light.svg" width="480" alt="The board seen from the front, screen on the left and USB-C port on the right. Three buttons sit along the bottom edge: RESET and POWER as a close pair near the middle, and BOOT on its own further right. BOOT is the one to hold for download mode; POWER is not.">
   </picture>

   - **Find BOOT:** with the screen on the left and the USB-C port on the
     right, it's the button on its own along the bottom edge, further right
     than the close pair. The **POWER** button in that pair is not the one
     (see [Buttons](firmware/README.md#buttons)).
   - **How to tell it worked:** in download mode the screen stays dark. If
     the factory (Meshtastic) screen appears, the board started normally,
     often because POWER was pressed instead of BOOT. Unplug USB and try
     again, holding BOOT the whole time the cable goes in. With a battery
     fitted, see [Download mode](firmware/README.md#download-mode).
   - **No port?** Windows plays its device-connected sound when the board
     connects. If there's no sound or no port appears, try another USB-C
     cable: some only charge.
2. Select the port (`COMx` on Windows; it can change in download mode).
3. The script backs up the full 8 MB internal flash, reading it twice to
   check the copies match. On Windows, some reads may print a fatal error
   saying `No more data to read from the serial port`; the script retries
   those in smaller pieces, which is expected (see
   [Windows read quirk](firmware/README.md#back-up-the-factory-flash-first)).
   Keep this backup private and outside the repo because it may contain
   factory device keys, WiFi credentials or your upload token.
4. Type **`ERASE`** to confirm. This wipes all internal flash, including
   settings, the trip counter and any trips stored there, then writes the
   firmware. The SD card is not touched.

**Updates:**

1. Before you answer the first-install question, plug the board into the PC
   with a USB data cable and let it run normally. Don't hold any buttons. A
   dark screen is normal, because the board turns its screen off between
   status cards. Close any serial monitor, such as the Arduino IDE's, that
   has the port open. The script looks for ports as soon as you answer and
   stops if it finds none.
2. At the question **"First install (new board, or full re-provision; never
   for a routine update)? … [y/N]"**, answer **no** (type `n`, or just press
   Enter).
3. If several ports are listed, type the number beside the tracker's port.
   Port names look like `COM5` on Windows (Espressif boards are usually
   listed first), `/dev/cu.usbmodem…` on macOS, or `/dev/ttyACM0` on Linux.
   If only one port is found, the script uses it without asking.
4. The script tries to restart the board into download mode over USB. If
   that works, it writes the update with no button presses.
5. If it says **"Automatic download-mode attempt failed"**, check the cable
   and port, then put the board in download mode yourself: hold **BOOT**,
   tap **RESET**, wait 2–3 seconds, release BOOT, then press Enter. At
   **"Port after entering download mode"**, press Enter to keep the port
   shown. The port can change in download mode, and the script doesn't list
   ports again. If it changed, find the new name in Device Manager on
   Windows, or with `ls /dev/cu.usbmodem* /dev/ttyACM*` on macOS/Linux, and
   type it in full (for example `COM7`).

The `-Cleanup` (`--cleanup`) run in Step 3 skips the first-install question.
Plug the board in before you start it, then follow steps 3–5.

An update replaces only the firmware program, including any WiFi, upload
token, device name or server address changes in the new build. It keeps the
trip counter, diagnostics enrollment and other state saved on the board, and
any trips stored in internal flash or on the SD card.

When writing finishes, the script resets the board. If it stays in download
mode, press RESET with BOOT released. See the
[firmware guide](firmware/README.md#flash-from-the-server-build) for details.

**After the first install, you can remove the LoRa antenna.** This
project's firmware switches the LoRa radio's power off at startup and checks
that it's off. The flash scripts still remind you to keep the LoRa antenna
attached on every run, but tracker updates are fine with either GPS antenna
setup. To [use the case SMA socket for GPS](#use-the-case-sma-socket-for-gps),
follow the steps above. Restore the LoRa wiring and antenna before flashing
any other firmware.

<a id="4-check-it-works"></a>
<a id="5-put-it-in-the-car"></a>

### Step 3 — First drive and Device health

Fit the FAT32 card with the board switched off. Take a drive of a few minutes
outdoors, with the GPS antenna facing the sky and the battery fitted, and
park within home WiFi range.

The trip ends when you switch the car off (after 10 seconds without USB
power; the battery keeps the board running to upload), or after five minutes
stopped if the USB port stays powered. Allow a little extra time for the
upload. See [How it works](#how-it-works) for when trips start and end.

Open `http://<host>:8091/` and sign in with the admin login. Check the trip,
then open **Device health** and look for a newly received **current status
snapshot**. That snapshot is what shows diagnostics enrollment worked; a
listed device or a recent trip alone doesn't. See
[detailed checks](firmware/README.md#check-recording-and-uploads) and
[car installation](firmware/README.md#put-it-in-the-car).

If you made an everyday login, it can annotate, merge and export trips and
see Device health. Removing trips, managing logins and closing a tax year are
admin-only; the full table is in [Viewer Login](server/README.md#viewer-login).

**After the first diagnostics snapshot, do the one-time cleanup flash**,
before you rebuild firmware on the server. It needs the saved script from
Step 2; if you used the one-liner, download the script as shown there first.

The commands below use the default server directory, `~/mileage-tracker`.
For a custom directory or Unraid, also pass `-InstallDir '<install-dir>'`
on Windows or `--install-dir '<install-dir>'` on macOS/Linux, using the
same server path as Step 2.

```powershell
powershell.exe -ExecutionPolicy Bypass -File .\flash.ps1 -Server '<user>@<host>' -Cleanup
```

```bash
bash flash.sh --server '<user>@<host>' --cleanup
```

This flashes the build in `firmware-out/cleanup/`, which leaves out the
one-use enrollment values. Like an update, it writes only the app, keeping
the board's settings, trip counter, diagnostics metadata and queued trips.
It tries download mode automatically and shows the button steps if needed.
[Enrollment and recovery](DIAGNOSTICS.md#snapshot-revision-enrollment-and-recovery)
explains why those values must be removed.

## Updating

Update the server first, so it understands the new firmware's diagnostics.

1. Rerun **Step 1 on the server**, accept the firmware build, and confirm
   your settings. Your configuration and trips are kept.
2. Rerun **Step 2 on your PC** and answer **no** to first install to update
   only the app.
   Don't use `-FirstInstall` / `--first-install` for routine updates: it
   erases the board's settings and internal trips.

Boards first installed with firmware v1.00–v1.10 keep their smaller
2.375 MiB internal trip store (about 5–6 hours of driving) through updates.
To enlarge it, see
[Using the larger internal store](firmware/README.md#using-the-larger-internal-store).

See the [update runbook](DEPLOY_DEBIAN.md#updating).

## Advanced: build from source

To build locally, clone the repository (or use GitHub's **Code → Download ZIP**):

```bash
git clone https://github.com/RedEvoRS/esp32-gps-mileage-tracker.git
cd esp32-gps-mileage-tracker
```

Follow the [Arduino IDE / arduino-cli source route](firmware/README.md#advanced-build-from-source).
It is an ordered checklist from installing the tools to uploading, covering
the hardware-test sketches, libraries and Supreme board settings. It also
covers copying `firmware/secrets.h.example` to
`firmware/04_trip_logger/secrets.h` and stamping each build's version. Back
up the factory flash before the first erase and upload; keep erase disabled
for later uploads.

To install the server by hand instead of with the setup script, see the
[manual server copy](DEPLOY_DEBIAN.md#manual-alternative-copy-server).

## Try it without a board: the emulator

The companion
[mileage tracker emulator](https://github.com/RedEvoRS/mileage-tracker-emulator)
runs the real firmware binary on a PC, with no T-Beam Supreme plugged in. It
uses Espressif's ESP-EMU to emulate the ESP32-S3 chip, while the project's own
simulators stand in for the rest of the board: the power chip, clock, OLED,
buttons, GPS and microSD card. You can boot the tracker, drive a made-up route,
watch it record a trip and see the trip upload to a local copy of the server.
A web page shows the OLED and lets you press the buttons, pull the USB power or
SD card, and break the WiFi, server or GPS to see how the firmware copes.
Everything runs locally; see its README for setup.

![The emulator's web page in debug mode: the OLED shows trip state, satellites, fix, speed, storage, network and battery readings, next to switches for USB power, SD card, WiFi, the server and GPS, route progress, and a live console of serial, GPS and server output.](docs/images/emulator-debug-mode.png)

## The data

Trips are stored as GPX, so you can open the raw files in GPXSee,
gpx.studio, Google Earth, QGIS, or pretty much any other map tool. Next to
each one the server writes a small JSON summary so the viewer doesn't have
to re-read every track to list them. Trimmed down, one looks like this:

```json
{
  "trip_id": "2026-04-14T13-45-22Z",
  "start_time": "2026-04-14T13:45:22+00:00",
  "end_time": "2026-04-14T14:07:41+00:00",
  "distance_miles": 12.417,
  "max_speed_mph": 63.2,
  "num_points": 1287
}
```

On the board, the GPX files stay on the microSD card (or in internal flash,
without a card) until the server accepts them; see
[microSD card](firmware/README.md#microsd-card). You can also take the card
out and read the files on a PC. Switch the board off first, following the
[card precautions](firmware/README.md#microsd-card), and don't press POWER
again before pulling the card: any press, even a tap, switches it back on.

Once a trip is on the server, its files are never edited. The viewer mounts
the trip folder read-only and keeps your notes in its own SQLite database, so
editing a trip's purpose can't touch the record underneath. Removing a trip
and merging trips are recorded in that same viewer database; the original
`.gpx` and `.json` files stay where they are. If the summary ever gets
lost, it can be rebuilt from the GPX.

Times are stored in UTC, which is what the GPS reports, and shown in your
local timezone everywhere a person reads them, so a 6pm drive shows up as
6pm on the right day instead of 1am the next one. The installer asks for your
timezone and saves it as `DISPLAY_TZ` in the server's `.env`. There's no
default, and both services refuse to start without it.

Trips are dated by their local start time, but filed in the
folder for the local month they end. That only matters for a drive across
midnight at the end of a month: one that starts at 11:50pm on December 31,
2026 shows as December 31, but its files are in `2027-01/`. When complete
timing and the GPX allow it, the viewer divides its miles at local New Year:
2026 counts the miles before midnight and 2027 the rest. It stays one trip
and annotation; All years shows its full miles once. A drive that cannot be
split stays whole in its start year with an explanation (see the New Year rule in
[server/README.md](server/README.md#viewer--export-ui)).

## Security

See [SECURITY.md](SECURITY.md) for private vulnerability reporting, supported versions and the threat model.

Both services are meant for your home network only. Don't expose them to the
internet.

The upload endpoint checks a bearer token and the viewer has a login, but
both use plain HTTP, so anyone who can see the traffic can see the
credentials. The login keeps other people on your network out of your trips;
it isn't a replacement for TLS (Transport Layer Security, the encryption
behind HTTPS). Use a strong viewer password.

For HTTPS, put the viewer behind Caddy or Nginx Proxy Manager (NPM) using
the [private reverse-proxy guide](DEPLOY_DEBIAN.md#behind-a-reverse-proxy-caddy-or-nginx-proxy-manager).
It covers the viewer settings to change, Docker networking, certificates and
Tailscale access without internet exposure. Two gotchas:

- **NPM's defaults let LAN clients fake their address** and dodge the
  login lockout until you apply the guide's fix.
- **A proxy in front of ingest must allow large, slow uploads** (16 MiB
  bodies, 900 s). If it rejects a trip with HTTP 413, the board sets the
  trip aside as `.bad` on the card and never retries it, so it's missing
  from your mileage log. See
  [proxy settings and nginx's 1 MiB default trap](server/README.md#security-notes).

The viewer also protects its forms against CSRF (cross-site request
forgery), where another site tries to submit a form using your login. Five
wrong passwords lock out that IP for 15 minutes. If its login settings are
missing or invalid, the viewer refuses to start rather than run without a
login. Both containers run as a non-root user.

`secrets.h`, `.env`, `viewer.env` and `monitor.env` are in `.gitignore`.
Please keep them there.

## What's where

```
firmware/
  01_hello_world/   02_pmu_test/   03_gps_test/   the warm-up stages
  04_trip_logger/   the real firmware
  host_test/        runs the firmware logic on a PC
  README.md         toolchain setup and pinout
server/
  mileage-ingest/   upload endpoint
  mileage-viewer/   web UI
  tests/            server test suite
  install.sh        first-time install, and --check afterwards
  README.md         service details and curl tests
DEPLOY_DEBIAN.md    deployment walkthrough
```

Past code reviews are kept in [docs/history/](docs/history/); its
[README](docs/history/README.md) explains the historical records.

## A couple of notes

The board only records where you went. Deciding what a trip was *for* is
your call, made afterward in the viewer. That logic stays on the server,
where it's easy to change.

None of this is tax advice. Whether your log holds up with the IRS is on
you.

## License

GPLv3, see [LICENSE](LICENSE). Copyright (C) 2026 RedEvoRS. You're free to
use, change, and share it. If you distribute it, including on a device with
it flashed, you have to offer the source under the same license. It comes
with no warranty.

The viewer bundles two BSD-2-Clause libraries in
[server/mileage-viewer/static/](server/mileage-viewer/static/), with their
copyright notices kept in the files:

- Leaflet 1.9.4, © 2010–2023 Vladimir Agafonkin, © 2010–2011 CloudMade
- leaflet-gpx, © 2011–2012 Pavel Shramov, © 2013–2017 Maxime Petazzoni

Map tiles come from OpenStreetMap (© OpenStreetMap contributors, ODbL).
Your browser fetches them when you view a map; they aren't included here.
