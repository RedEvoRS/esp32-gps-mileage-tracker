# Unraid Deployment Runbook — Mileage Tracker Server

Runs the same Docker services as the [Debian deployment](DEPLOY_DEBIAN.md).
Ingest receives the tracker's trips. The viewer lets you review, annotate
and export them. Optional services provide notifications and metrics.
The [top-level README](README.md) explains the board and the full setup.

**Supported route: Unraid 7.3+ within the 7.x series. Unraid 8.x is not
supported yet.** Unraid support has been tested only with fakes so far.
Installation, array stop/start, reboot recovery, nightly backups, the
firmware build and a Debian migration still need checks on a real Unraid host.
A successful installer check does not establish those results.

Replace placeholders before running commands: `<host>` is the server's
address, `<pool>` is your SSD pool name, `<name>` is a disk or share name,
and `<user>` is a login on another machine. Commands run in the Unraid
root SSH session unless a step says otherwise. Use your actual absolute
install path wherever an example shows `/mnt/<pool>/appdata/mileage-tracker`.

## Step 0 — Prepare storage, Docker and SSH

1. Start the array in the Unraid web UI. Enable Docker in **Settings →
   Docker**. Unraid manages Docker itself; this installer does not install
   or start the Docker daemon.
2. Install the **Compose Manager Plus** plugin. The installer needs
   `docker compose` version 2 or newer, including newer major versions.
3. Use an SSD pool for appdata. In **Shares → appdata**, set **Primary
   storage** to that pool and **Secondary storage** to **None**. This
   keeps new application data on the pool, without an array overflow or
   Mover destination. Changing the settings does not move old files already
   on other storage. See [Unraid's share settings](https://docs.unraid.net/go/shares/).
4. Use a direct path such as `/mnt/<pool>/appdata/mileage-tracker`, rather
   than `/mnt/user/appdata/mileage-tracker`. A direct path avoids the user
   share layer for SQLite database access and makes the backing filesystem
   explicit. The installer warns about `/mnt/user`; it does not reject it.
   Keep the pool mounted. Do not put the install under `/root`, `/tmp` or
   `/boot`: the first two are volatile, and a USB boot filesystem does not
   provide the private Unix permissions these files need.
5. Enable SSH in **Settings → Management Access**. Use the `root` login.
   For the later PC flash step, arrange root SSH key access from that PC
   and confirm it works. Keep the private key on the PC.

From your PC's PowerShell or terminal:

```bash
ssh root@<host>
```

In that SSH session:

```bash
docker info
docker compose version
```

Both commands must work before setup. There is no `sudo`, apt or systemd
setup on this route. Ingest, viewer and monitor run as the non-root application
user, with user/group IDs (UID/GID) **1000:1000**. The optional bundled ntfy
runs as root inside its container and keeps its state in the `ntfy-state`
volume. Root on the host can maintain their private files.
The `ingest-settings` named volume carries only the diagnostics retention JSON:
viewer mounts `/settings` writable, ingest read-only. Both images prepare it
for UID 1000, including when ingest starts first. On **Admin** (`/admin`), an
admin sets days of diagnostics history to keep (default **365**, whole days
**30–3650**). It takes effect on the next diagnostics upload. Cleanup has a
two-second budget checked between batches; unfinished cleanup continues on
the next upload. Completed or failed attempts wait an hour. Current health
and the newest event remain. Cleanup reuses deleted space rather than
shrinking the file. If Admin warns of a failed hand-off, fix the volume and
save again or restart viewer. The source setting is in the backed-up
annotations database. The derived volume is not backed up;
restore restarts the default services and viewer startup recreates its mirror.
See [diagnostics retention](DIAGNOSTICS.md#diagnostics-event-retention).
The installer creates `data/` with that ownership and mode 700. On an existing
folder, it checks the owner UID and permissions.

A hand-set month folder that UID 1000 can read and enter but not write
(for example mode 500, or root-owned mode 755 without group/other write
access) refuses that month's new trips with HTTP 503; other months still
upload and the tracker keeps the refused trips queued. The viewer shows a
notice and counts existing trips, without blocking merges. From the install
directory, repair the real month folder as root (replace the example month):

```bash
chown -R 1000:1000 -- data/2026-02
find data/2026-02 -type d -exec chmod 700 {} +
find data/2026-02 -type f -exec chmod 600 {} +
```

For an internal link, inspect its target and parents first; do not follow an
outside link. Reload the viewer and let a queued upload retry. The viewer
uses the folder's owner/group/mode, not a write-access probe on its normal
read-only mount. An unreadable or unsearchable month instead blocks every
trip upload until repaired; disk-full and I/O write failures remain 500.

Allow space on both the install pool and Docker's storage. Setup checks
them separately: a Docker image disk can fill while the pool still has
space. Allow at least 10 GiB free for the first firmware build.


### Address lookup

The installer's optional **Address lookup** step offers place suggestions for
trip endpoints. Answer **no** to leave it off. If enabled, choose **self-hosted**
(a provider you run) or **third-party** (someone else's provider), then enter
the full Nominatim `/reverse` URL. The installer asks who runs it rather than
guessing from the URL.

Self-hosted service uses a 0.1 second gap (an unattended install can set a
longer one, up to 60 seconds). Automatic lookup when a trip opens
is optional, default no. Third-party providers limit how often one server may
ask, commonly one request per second. Going faster breaks their usage policy
and can get your server blocked. The installer asks for a gap of 1 to 60 seconds
(default 1.1) and their required identifying User-Agent (optional, default
`GPSMileageTracker/1.0`). Follow their policy; choose another provider if it
requires a gap beyond this supported range. Automatic lookup stays off because
every trip opened would send its endpoints to them. Manual lookup also sends
the selected endpoint's coordinates and reveals your server's network address.
Use a provider you trust with this information. Public OpenStreetMap Nominatim
does not permit vehicle tracking and is refused.

Reruns show current settings and keep them unless you choose to change them.
Older installs with a URL but no gap relied on the old 1.1 second default:
the installer asks which kind of provider it is. Without terminal input it
writes 1.1 to keep the old pace and explains how to select self-hosted service.
`install.sh --check` reports on/off and the gap. A gap under one second for a
public host produces a warning, not a failed check. A host counts as public
when it is a dotted name or a public IP address; loopback, private-range
addresses, single-word names such as a Docker container name, and local names
ending in `.local`, `.lan`, `.internal`, `.localdomain`, `.home.arpa` or
Tailscale's `.ts.net` don't. This warning cannot tell who runs the provider.

Unattended answers (set these alongside the other `INSTALL_*` variables):

- `INSTALL_GEOCODER=none|self-hosted|third-party`: `none` leaves a new install
  off or disables existing lookup. A provider preset skips the keep question.
- `INSTALL_GEOCODER_URL`: full `/reverse` URL, required when enabling unless
  already configured.
- `INSTALL_GEOCODER_INTERVAL`: optional; self-hosted accepts 0.1 to 60, default 0.1;
  third-party accepts 1 to 60, default 1.1.
- `INSTALL_GEOCODER_AUTO_LOOKUP=true|false`: optional, default false;
  third-party requires false.
- `INSTALL_GEOCODER_USER_AGENT`: optional, keeps the current value or
  `GPSMileageTracker/1.0`.

Do not supply lookup answers with `none`. Without presets or terminal input,
new installs stay off and reruns keep existing settings, except for the older
install migration above.

For setup by hand, edit `viewer.env`. Set `VIEWER_GEOCODER_URL` to the reverse
URL and `VIEWER_GEOCODER_INTERVAL=0.1` for your own provider or `1.1` (or the
higher gap its policy requires) for third-party service. Set
`VIEWER_GEOCODER_AUTO_LOOKUP=false`; choose `true` only if you want opened trips'
uncached endpoints sent automatically. Set `VIEWER_GEOCODER_USER_AGENT` if
required. Single-quote URL and User-Agent values, keep the file private with
`chmod 600 viewer.env`, then run `docker compose up -d` from the server folder
to load the changed values. The installer applies its edits on the same run.

### Nearby places

The installer's optional **Nearby places** step is for trips that end where
your address server has no map, such as a drive out of state. When nothing on
this server knows the place, the trip page can list businesses and addresses
near the stop, read from [Overture Maps](https://overturemaps.org/) open data.
It's free, needs no account or key, and is off unless you turn it on.

If you turn it on, choose where the data is read from: **Amazon** or
**Microsoft**. Both hold the same data, and only the one you pick is contacted.

- **What the map host sees:** this server's internet address and roughly which
  area was read, down to a few blocks in a dense city. Your exact stop, trips
  and notes are never sent.
- **When it's used:** only when someone clicks **Look nearby outside** on a trip
  page, or turns on **Outside lookup** there (off at first in every browser).
  A trip that has been saved is never looked up automatically.
- **Downloads:** about 100 MB for the first lookup and again after each monthly
  map release, usually under 10 MB for other new areas. An area already
  downloaded needs no internet.
- **Installing and `install.sh --check`** also contact the host, only to read its
  public list of files. That says nothing about where you've been.

Unattended answer: `INSTALL_NEARBY_PLACES=none|amazon|microsoft`. Without it,
new installs stay off and reruns keep the current setting.

Rerun the installer to change it. How it chooses what to show is in
[server/README.md](server/README.md#nearby-places); setup by hand is in the
[Debian runbook](DEPLOY_DEBIAN.md#nearby-places), with the same commands run as root.

## Step 1 — Install with `setup.sh`

Read the [download and trust note](README.md#setting-it-up). In the root
SSH session, download the release helper, inspect it, then run it:

```bash
curl -fsSL https://github.com/RedEvoRS/esp32-gps-mileage-tracker/releases/latest/download/setup.sh -o setup.sh
less setup.sh
bash setup.sh --dir /mnt/<pool>/appdata/mileage-tracker
```

Without `--dir`, Unraid setup uses `/mnt/cache/appdata/mileage-tracker`
only when `/mnt/cache` is mounted. A pool with another name needs `--dir`.
Use a simple path with letters, digits, underscores, dots, hyphens and
slashes; spaces are refused. Setup extracts on the target disk, verifies
the release checksum, and copies the server files directly into that folder.
It preserves private configuration, trip data, backup keys, backup logs and
state on updates. Hand edits to shipped files such as `ntfy/server.yml` are
replaced on update; use the `.env` settings for ntfy's proxy configuration
described in [Debian Step 7](DEPLOY_DEBIAN.md#behind-a-reverse-proxy-caddy-or-nginx-proxy-manager).
Rerun the release helper with the same `--dir` to update.

Setup runs `install.sh`. Answer its questions about the LAN bind address,
display timezone, viewer admin, optional everyday login, backups and optional
outputs. The viewer login is separate from the root SSH login. Choose the
IANA timezone for where you drive; `DISPLAY_TZ` controls displayed trip times
and the month folders, independently of the host's cron timezone.

The installer builds and starts the services, tests an upload and the viewer,
then removes its test trip. Setup offers a personal firmware build afterward.
A failure stops the process; fix the reported problem and rerun.
`setup.sh --yes` skips the firmware builder and wrapper prompts. It still
needs the inner installer's answers through `INSTALL_*` presets. The
[shared installer overview](DEPLOY_DEBIAN.md#the-quick-way-setupsh) explains
those presets. On Unraid, skip its Debian sudo, UID 1000 login and network
wait instructions; root can run backups. `INSTALL_BACKUP_DIR` is described
in Step 4 below.

**No host Python installation is needed.** The installer and builder use
host `python3` when present. Otherwise they run disposable Python containers
using the first `FROM` image in `mileage-ingest/Dockerfile`. The first use
pulls that image if it is not cached, so Docker needs download access.
The Python process itself runs with no network and only the mounts needed
for that step. The firmware toolchain is a separate, larger download.

## Step 2 — Check the install and its network exposure

```bash
cd /mnt/<pool>/appdata/mileage-tracker
bash install.sh --check
```

This leaves configuration unchanged, but it uploads and removes a temporary
trip and can test the admin login. It also performs a restore test when
backups are configured. It is not a read-only command.

Unraid-specific results mean:

- **Docker is answering / Compose version:** the daemon is usable now.
  The installer also checks free space at Docker's reported storage path.
- **Docker is enabled in Settings → Docker:** `DOCKER_ENABLED="yes"` is
  present in `/boot/config/docker.cfg`. This checks the setting, not a boot.
- **Containers start again with Docker:** the existing containers have
  restart policy `always`. Docker starts after networking and the array;
  no Debian wait-online service is used.
- **Persistent backup cron entries are loaded:** the generated file matches
  this install, and both commands appear in `crontab -l`. Backup checks also
  examine recorded mounts, the latest attempt and the last successful run.
  An older success does not hide a failed latest attempt. A success more
  than two days old is reported as a problem.
- **“boot recovery remains unverified”:** even if the preceding checks pass,
  no actual array stop/start or reboot has been tested by this command.
  At a suitable time, test both from the Unraid UI, then check the services,
  loaded cron entries, backup key and persistent log again.

Unraid's own web UI normally uses **80/443**. This stack uses:

- **8090:** ingest, authenticated uploads from the tracker.
- **8091:** viewer, with a session login.
- **8092:** optional self-hosted ntfy notifications.
- **8093:** optional authenticated monitor metrics.

These app ports do not conflict with 80/443. Unraid has no UFW-style host
firewall for this setup. Choose the server's LAN IP for `BIND_ADDR` in
`.env`; an empty `BIND_ADDR=` publishes on every interface. `all` is only an
answer to the installer's prompt, which writes that empty value. Do not put
`BIND_ADDR=all` in `.env`: Compose rejects it as an invalid IP address.
Binding is the LAN-only control here. It does not replace router rules between
networks. Do not forward these ports from the internet.

For HTTPS, follow [Debian Step 7's reverse-proxy section](DEPLOY_DEBIAN.md#behind-a-reverse-proxy-caddy-or-nginx-proxy-manager).
The viewer proxy settings are the same. Optional viewer map settings also
go in `.env`: `MAP_TILE_URL=http://<host>/{z}/{x}/{y}.png` selects your own
HTTP/HTTPS tile server; `MAP_TILE_ATTRIBUTION` supplies plain text credit
(HTML is escaped). The URL requires `{z}`, `{x}`, `{y}` (optional `{s}`, `{r}`),
at most 2048 characters, with no quotes, backslashes, angle brackets,
whitespace or controls. Attribution allows up to 2000 characters without
controls. Wrong values stop the viewer at startup and name the setting in
its log. Unset/empty keeps the OSM URL and credit. Your browser sends the
tile host its IP and viewed areas/zoom levels, which can reveal parking
locations over time. `MAP_TILE_URL=none` makes no tile requests and draws
the track and endpoints on a plain light/dark background. Run
`docker compose up -d` after edits; only the viewer receives these settings,
and reruns/updates preserve them without prompts. If the proxy takes host ports
80/443, move the Unraid web UI to other ports in Management Access first.
Keep the tracker's ingest address reachable; a viewer proxy does not change
the firmware's plain HTTP upload connection.

For viewer use and account management, follow the
[viewer guide](server/README.md#viewer--export-ui). For notifications and
external dashboards, rerun `bash install.sh` from this install directory as
root. At **Notifications**, answer **no** to **Keep them as they are?** if
outputs are already configured, then choose the outputs you want. Keep the
other existing settings when asked. The installer stamps and builds the monitor
using a disposable Python container when host `python3` is absent.
[Debian Step 11](DEPLOY_DEBIAN.md#step-11--optional-device-notifications)
explains the outputs and dashboard setup, but its manual build commands use
host `python3`: that fallback works only inside `install.sh`, not in commands
pasted into the shell. Its systemd, sudo and Debian firewall instructions do
not apply on Unraid.

The optional monitor has a local heartbeat health check. Every completed
one-minute tick touches `/state/heartbeat` in `monitor-state`; disabled ticks
and a missing diagnostics database count as completed. Unreadable diagnostics
or a failed tick do not refresh it. Unexpected exceptions log their type and
traceback frames without exception text, source, local variables or private
paths, then wait for the next tick. Docker checks every 30 seconds (five-second
timeout, 90-second startup grace, two failures, maximum file age 180 seconds).
A stuck running monitor usually becomes `(unhealthy)` in `docker ps` after
about 3.5-4 minutes without progress; `bash install.sh --check` reports it,
including a running disabled monitor. Without a monitor container there is no
optional-health warning. Health does not prove delivery, and Docker does not
restart a running container solely because it is unhealthy. Inspect its log:
`docker compose --profile monitor logs --tail 50 mileage-monitor`. Rebuild
and recreate older monitor containers to add the check. No credentials,
network request or external alive-ping service are used by this probe.

## Step 3 — Understand restarts

The Unraid installer writes `RESTART_POLICY=always` into `.env`. All four
Compose services use it. Without the setting, Compose defaults to
`unless-stopped`, which remains the Debian default.

Stopping the Unraid array stops the containers and Docker. With `always`,
Docker should bring existing containers back when the array and daemon
start again. With `unless-stopped`, the stopped containers stay stopped.
This is why the policy matters. See [Docker's restart policy rules](https://docs.docker.com/engine/containers/start-containers-automatically/).
Actual recovery on Unraid still needs the host checks above.

`docker compose stop` leaves the containers in place. It stops them now,
but `always` allows them to return after the next Docker restart, including
an array start. To keep this stack down, run `docker compose down` from its
install directory, including any enabled profiles. That removes containers;
it keeps trip data and named volumes unless you explicitly request volume
removal. Restart with `docker compose up -d` and the profiles you use.
Never add `-v` to a routine shutdown: it removes named volumes, including
the viewer database. Disabling an optional profile also requires removing
its existing container; removing a profile setting alone does not do that.

## Step 4 — Set up and check backups

Backups need two locations: `BACKUP_DIR` holds local snapshots, and `REMOTE`
receives their verified copy. Both are required on this route. `REMOTE`
can be an SSH target such as `<user>@<host>:/backups/mileage-tracker`, or
a mounted disk/share folder. See the [shared backup explanation](DEPLOY_DEBIAN.md#step-10--backups)
for snapshot contents, retention, destination markers and restore details.
Use this section for Unraid paths and scheduling.

Mount the destinations first. Unassigned Devices commonly mounts local
disks at `/mnt/disks/<name>` and network shares at `/mnt/remotes/<name>`.
Enable the mount's automatic mounting if it should be available after boot.
Choose a local snapshot filesystem that supports hard links and private file
permissions. A separate share on this same Unraid box is **not off-host**.
It cannot protect against losing the whole machine. The installer warns
about a local `REMOTE`, and about destinations on the same filesystem as
`data/`; it does not refuse them for that reason.

The installer asks for an absolute local snapshot path. There is no default
under `/root`. To supply it in advance, run setup with, for example:

```bash
INSTALL_BACKUP_DIR=/mnt/disks/<name>/mileage-backups bash setup.sh --dir /mnt/<pool>/appdata/mileage-tracker
```

This answers only the local folder question. You must still choose the
`REMOTE` destination and other installer answers. Do not set the two paths
to the same folder. The installer records settings in `backup/backup.conf`,
including `BACKUP_MOUNT` and, for a local `REMOTE`, `REMOTE_MOUNT`.
Before backup or restore, each recorded mount must be mounted, and its
folder must resolve onto that mount. If a disk or share is missing, the
backup refuses before creating snapshot folders or copying files. This
prevents writing into an empty mount folder on the RAM root filesystem.
Do not remove the guards to get past a missing disk.

`backup.conf` is Bash code sourced by root. Keep it root-owned and not
writable by group or others; mode **600** is recommended, and 644 is also
accepted. After copying a config from Debian, use:

```bash
chown root:root backup/backup.conf
chmod 600 backup/backup.conf
```

For an SSH destination, the installer creates a dedicated key and
`known_hosts` in the persistent `backup/ssh/` directory (mode 700).
`RSYNC_SSH` selects that key and known-hosts file. Confirm the destination's
host key and enter its password privately if asked. Do not rely on
`/root/.ssh` for this backup key: `/root` is rebuilt at boot. Never put
private keys or snapshots on the USB boot disk.

### Schedule, log and status

The installer runs one backup through `backup/scheduled.sh`, tests a
restore, then installs the persistent cron file:
`/boot/config/plugins/dynamix/mileage-tracker-backup.cron`.
For an install at the example pool path, its contents are:

```cron
# Mileage tracker backup. Written by install.sh; rerun it to change.
30 3 * * * /bin/bash /mnt/<pool>/appdata/mileage-tracker/backup/scheduled.sh --delay 900
15 * * * * /bin/bash /mnt/<pool>/appdata/mileage-tracker/backup/scheduled.sh --if-overdue 26
```

There are five time fields and then the command, with **no user field**.
Unraid runs them as root. The nightly run starts at **03:30 in the Unraid
host's timezone**, then waits a random zero to 15 minutes. At 15 minutes
past each hour, the catch-up command runs only if the last success is
missing, unreadable, invalid or more than **26 hours** old. It does not
replay every missed night. Overlapping backups are locked out.

The wrapper gives `backup.sh` a **six-hour timeout**, with `nice -n 10`
and `ionice -c3` when available. Timeout status is 124. This limit applies
to the wrapper, not a direct manual `backup.sh` run.

The installer loads the file with `/usr/local/sbin/update_cron`. Inspect
the saved and loaded entries with:

```bash
cat /boot/config/plugins/dynamix/mileage-tracker-backup.cron
crontab -l
```

Rerun `install.sh` to repair the file or update its install path. If you
deliberately edit the times, reload with `/usr/local/sbin/update_cron`;
`install.sh --check` will report that the file differs, and a later install
run rewrites the standard schedule. Editing only `crontab` is not persistent.

Run a backup and inspect its status from the install directory:

```bash
bash backup/scheduled.sh
bash backup/scheduled.sh --status
tail -n 30 backup/logs/backup.log
```

The private persistent log is `backup/logs/backup.log` (mode 600). It rotates
after exceeding 1 MiB and keeps `.1` through `.3`. State lives in
`backup/state/last-attempt`, with UTC start, end and exit status. These
directories are mode 700. `--status` prints `last_attempt_start`,
`last_attempt_end`, `last_attempt_status`, `last_success`, the absolute
log path, `last_deep_check`, `last_deep_check_result`, and
`last_backup_links_not_backed_up` (an older `INFO` without the count means
zero). A failed link check records `unknown` in `INFO` and status shows
`not checked`; inspect the backup log, fix the error and rerun the backup.
Missing or unreadable backup information instead shows `unavailable`: check
that the backup disk is mounted and `latest/INFO` can be read. With a recent
success, the installer reports unavailable `latest/INFO` unless another
backup/destination check already explains the problem.
Empty values can mean
it has never run. Status 0 means success;
`running` has no final result yet. Reading status itself exits 0, so inspect
the fields. `last_success` comes from `BACKUP_DIR/last-success` and may be
empty when its disk is absent. A direct `backup.sh` run does not update
the wrapper's last-attempt record or persistent log.

Absolute links are never restored as links, even when their targets are inside
`data/`. Backup warns separately about those internal aliases without failing
the run or counting their targets as missing. Their real target files are saved
unless missing or excluded. Restore warns that it cannot determine an absolute
link's original target coverage from a relocated snapshot. rsync `--safe-links`
also skips relative paths rejected by its text check: too many leading `../`
parts, and (on current rsync) `..` after a named path component. The report uses
the installed rsync to determine which links survive, leaving any existing item
at a skipped path alone. It recreates other relative links without
resolving the chain first. For example, `relative -> absolute/trip.gpx` is
recreated when `absolute` is skipped. Backup and restore name `data/absolute` as
the dependency and warn that `relative` will dangle on an empty `data/`; existing
items may keep the chain usable. Recreated links with target problems are counted
separately from skipped links. Backup reports the original target's saved real
path when present; restore cannot establish that through a relocated absolute
link. Relative loops are reported and recreated without failing an otherwise
complete backup. A proven loop gets a warning naming the link and saying it
loops and has nothing behind it to back up; remove or correct it. Loops do not
withhold the heartbeat or increase `links_not_backed_up`. Other resolution errors
(including more than 256 link steps without proving a loop) still fail the
coverage check. If restore advice fails, backup, check and restore warn and
continue; inspect the log and rerun for that advice. Scratch stays outside
snapshots and the coverage result is preserved. Relative chains that pass rsync's
text check but lead outside are recreated and warned about; their outside
contents still fail backup,
withhold the heartbeat and count in `links_not_backed_up`. Backup never follows
links to copy their contents. Replace an alias you need with a working relative
internal chain or a real folder or file, then make a fresh backup.

Both check and restore state any positive `INFO` count plainly: the backup
recorded that many linked items whose contents were not saved. Recover them
from the original target or another backup, move them into `data/`, and make a
fresh backup. `unknown` means the backup could not check; missing/unreadable
`INFO` means the information is unavailable. Zero or an absent field in older
readable `INFO` keeps per-link warnings neutral. A passing restore test checks
the saved copy and cannot recover omitted contents. Saved relative loops get
the same explanation as backup; restore does not follow absolute links to the
original host to diagnose their targets.

Snapshots use standard GNU text `SHA256SUMS` checksums and a sorted,
NUL-delimited `SYMLINKS` list of copied link paths/text. GNU coreutils is required
and ships with Unraid; a tiny startup probe rejects unsupported checksum escaping
when needed, without hashing trips twice. Older snapshots without `SYMLINKS`
cause one extra snapshot and remain restorable. Link-only adds, removals,
retargets and swaps with real folders also create snapshots; unchanged links
dedupe, and excluded links do not affect comparison. Manifest-writing errors
fail the run and withhold the heartbeat; inspect the log and rerun.

Restore and deep checks compare saved links with `SYMLINKS`; older snapshots
without it report that their links are not checked.

After today's backup has completed and been copied, the same run periodically
checks older snapshots. In `backup/backup.conf`, `BACKUP_VERIFY_DAYS=7` means
weekly; `0` disables periodic checks (allowed: whole days 0 to 36500).
`BACKUP_VERIFY_COUNT=3` checks up to three older local snapshots, always the
oldest plus a rotating selection; allowed counts are 2 to 1000 so rotation has
room. The current snapshot is excluded. The rotation follows UTC names and
survives pruning. Each local copy must pass `SHA256SUMS` before a checksum rsync
dry run compares REMOTE. Unlisted files also fail, except root `INFO` and
`SHA256SUMS`. REMOTE can be a guarded mounted share or rsync over SSH, without
extra shell commands there. If REMOTE's oldest snapshot exists only there, it
is fetched into private scratch under `BACKUP_DIR`, verified and removed; allow
space for that snapshot. Scratch is cleaned on exit or termination; a later run
also clears leftovers from a forced kill or power loss.

Whole-file reads on both disks can take minutes or hours. The existing 600-second
rsync I/O timeout and wrapper's six-hour limit still apply. The atomic
`BACKUP_DIR/verify-state` holds the last check's UTC time, result, rotation cursor
and pending retries. `--status` adds `last_deep_check` and
`last_deep_check_result` (`running`, `passed`, `failed`, or empty before a check).
`install.sh --check` and `restore.sh check` show the same last result.

`BACKUP_DIR/last-success` (shown as `last_success`) advances once today's backup
has completed and been copied off-host, before the deep check. A deep failure
still exits non-zero, so `scheduled.sh` records a failed `last_attempt_status`
and `install.sh --check` reports the failed scheduled backup as a problem.
The `PING_URL` heartbeat is withheld, so an external monitor can alert.
The log names the snapshot, local or remote, and failed file paths. Failed or
interrupted checks retry on the next nightly backup run rather than waiting a
week. The hourly overdue catch-up does nothing while `last-success` is fresh;
a deep-check or link-coverage failure alone does not start another backup every hour.
Outside links under `data/` leave their contents out of the snapshot, cause a
non-zero exit and withhold the heartbeat after copy and deep check.
`install.sh --check` warns if the latest count is above zero; an initial backup
failing only for this reason warns and installation continues. Fix the links
and rerun the backup. Earlier snapshots made while linked lack those contents.
Do not link month folders to another disk or share; put the whole `data/`
folder where you want it instead.
Failed selections remain protected from pruning until a retry passes or
periodic verification is disabled; rotation advances only on success.

Hard links mean one damaged file can affect every snapshot sharing it. Check
other dated copies with `bash backup/restore.sh check <snapshot-name>` (REMOTE)
or give a local snapshot's full path. Verify a good REMOTE snapshot before using
`rsync -ac` to copy its good file back into an affected local snapshot; do not
overwrite shared files in place or regenerate a manifest to conceal damage.
[Debian Step 10b](DEPLOY_DEBIAN.md#10b--configure-it) has the placeholder
recovery command and explains rechecking each affected snapshot. To force a new
deep check now, run `bash backup/backup.sh --verify`; it first completes the normal
backup, and also works with periodic checks off. On Unraid this direct run does
not update the wrapper attempt/log, so inspect its output and `--status` deep
result, then use `bash backup/scheduled.sh` for the normal recorded run.

If a damaged snapshot exists only off-host (the log says
`Deep check FAILED remote-only <snapshot-name>`), there is no local copy to
repair it from. Check other snapshots with
`bash backup/restore.sh check <snapshot-name>` before deciding what to keep. If
the damaged one cannot be repaired, remove only that snapshot's folder,
`<REMOTE>/snapshots/<snapshot-name>`, from the destination. Never remove the
destination itself or its `.mileage-backup-target` file. To keep the damaged
copy while you investigate, move the folder out of `snapshots/` instead, for
example to `<REMOTE>/damaged-<snapshot-name>`; backups only look inside
`snapshots/`. The next nightly backup then drops the name from its retry list,
as long as it can list the destination's snapshots. With periodic checks off,
run `bash backup/backup.sh --verify`, then `bash backup/scheduled.sh` for the
normal recorded run. Other failures in the same check still need attention.

## Step 5 — Build on Unraid, flash from the PC

The Windows helper's first-install and `-Cleanup` flows, and the macOS/Linux
`flash.sh` helper, still need checks on a real board. Use a FAT32 microSD card
as the normal trip store; without a card, the tracker records trips on internal
LittleFS flash and uploads them the same way.

Accept the build offered by setup, or run it later:

```bash
bash /mnt/<pool>/appdata/mileage-tracker/firmware-builder/build.sh --install-dir /mnt/<pool>/appdata/mileage-tracker
```

The array and Docker must be running. The builder checks Buildx/BuildKit
and `linux/amd64` support. Its high-water query and compile helpers run as
**1000:1000**, even though you invoke it as root. Finished firmware is private
because it contains WiFi credentials and the upload token. See the
[builder's Unraid notes](server/firmware-builder/README.md#on-unraid).

Follow [README Step 2](README.md#step-2--flash-the-tracker) for the PC flash
helper, factory backup, first-install erase, and cleanup after the first
diagnostics snapshot. Use setup's printed commands for the matching release.
The Unraid difference is the SSH target and the **absolute install path**.
After downloading the helper, run on the USB-connected PC:

```powershell
powershell.exe -ExecutionPolicy Bypass -File .\flash.ps1 -Server 'root@<host>' -InstallDir '/mnt/<pool>/appdata/mileage-tracker'
```

Or in macOS/Linux Terminal:

```bash
bash flash.sh --server 'root@<host>' --install-dir /mnt/<pool>/appdata/mileage-tracker
```

Do not use the helpers' default `~/mileage-tracker`; root's home is not the
Unraid install. For routine updates on a previously used tracker, follow the
update flow and preserve its saved settings and trips.
Follow [README Step 3](README.md#step-3--first-drive-and-device-health)
to confirm uploads and a fresh Device health snapshot.

## Moving an existing Debian install to Unraid

1. **Plan the address and preserve settings.** Record the current trip totals
   and check annotations and Device health. Keep the old server's LAN IP
   for Unraid, or plan a firmware rebuild/reflash with the new address
   (`secrets.h` for a source build). Never run both hosts at the same IP.
   Keep the existing ingest token too. Privately save `.env`, `viewer.env`,
   optional `monitor.env`, backup configuration and required keys. Snapshots
   exclude those credentials and the ntfy volume; preserve ntfy separately
   if used. The [Debian restore notes](DEPLOY_DEBIAN.md#restoring-for-real)
   explain the consequences of losing them.
2. **Freeze Debian writes and take the final backup.** Pick a quiet time and
   stop ingest, viewer and any running monitor with `docker compose stop`
   from the old install directory. This prevents new uploads or annotations
   on Debian while you move. Keep the tracker from uploading (unplug it from
   the car's USB port, or don't drive), and do not annotate on Unraid, until
   the restore in step 5 finishes. Setup starts the new services before the restore; any diagnostics
   or annotations received there would be replaced by the saved databases.
   As the Debian UID 1000 login, run:

   ```bash
   bash ~/mileage-tracker/backup/backup.sh
   bash ~/mileage-tracker/backup/restore.sh check
   ```

   Backup helpers can read the stopped services' volumes. Confirm success
   and note the chosen snapshot. Keep Debian stopped until the move is
   accepted; the tracker can retain queued trips during the outage.
3. **Install on Unraid using Steps 0–2.** Before the first setup, create the
   chosen install directory and privately transfer the old `.env` and
   `viewer.env` into it. Keep them root-owned and mode 600. Edit the old
   `BIND_ADDR` and any `VIEWER_BIND_ADDR` for the new host if needed:
   `VIEWER_BIND_ADDR` wins over `BIND_ADDR` for the viewer's port, so an old
   LAN IP there prevents the viewer from starting. Keep loopback only if
   the new proxy runs on the host or uses host networking. For a proxy,
   change its forwarding destination to the new host, rediscover its peer
   for `VIEWER_TRUSTED_PROXIES` using [Debian Step 7](DEPLOY_DEBIAN.md#behind-a-reverse-proxy-caddy-or-nginx-proxy-manager),
   and test an HTTPS login before accepting the move. Setup preserves
   these files and writes `RESTART_POLICY=always`. Keep the old ingest token
   and `DISPLAY_TZ` so existing firmware and month grouping remain consistent.
   Restore optional output settings deliberately; avoid enabling the monitor
   until its old state is restored. Skip the firmware build if no firmware
   settings need to change.
4. **Prepare restore storage and copy the snapshot.** Configure Unraid
   backups as in Step 4, with mounted persistent destinations. If reusing
   a Debian `backup.conf`, change its paths, ownership, mount guards and
   SSH settings for Unraid. Do not copy a `/home/<user>` path unchanged.
   The new install's first backup may be empty; name the final Debian
   snapshot explicitly rather than relying on `latest`.

   You can restore directly from its off-host path. Alternatively, copy
   the complete final snapshot into a separate mounted folder. For example,
   run this **on Debian**, as its UID 1000 login, while it remains stopped:

   ```bash
   rsync -a ~/mileage-backups/latest/ root@<host>:/mnt/disks/<name>/debian-snapshot/
   ```

   Here `<host>` is Unraid. Replace the source if Debian used another
   `BACKUP_DIR`. Confirm `/mnt/disks/<name>` is mounted on Unraid before
   copying; a manual rsync does not use the backup mount guards. Keep the
   entire snapshot, including `SHA256SUMS`, databases and `data/`.
5. **Check, then restore on Unraid.** From the new install directory:

   ```bash
   bash backup/restore.sh check /mnt/disks/<name>/debian-snapshot
   bash backup/restore.sh restore /mnt/disks/<name>/debian-snapshot
   stat -c '%u:%g %a' data
   ```

   The restore checks every file and each saved database before asking you
   to type `RESTORE`. It stops database writers, saves the databases and trip
   files it will replace in a new `pre-restore-...` folder under `BACKUP_DIR`,
   restores, then starts services again. It compares trip file contents and
   leaves trips absent from the snapshot alone. If another backup or restore
   is running, wait for it to finish before retrying.
   Missing optional databases are reported and left unchanged. On an install
   prepared by the installer, `data/` must report **1000:1000 700**; root
   restore uses that directory's owner for restored trip files, with
   directories 700 and files 600. If ownership differs, stop and resolve it
   before accepting the migration. Do not give trip ownership to root.
6. **Verify before retiring Debian.** Compare trip counts, mileage totals,
   annotations, trip removals and closed-year state with the old server.
   Everyday accounts return to their snapshot state; redo later account
   changes if needed. After the restore, re-enable any optional outputs using
   Step 2 above. Check Device health history, then plug the tracker back in
   and check for a fresh contact after its next drive. If the address or
   token changed, rebuild firmware and flash it from the PC using the update
   flow, with no first-install erase. Run
   `bash install.sh --check`, a scheduled backup and a restore test. Arrange
   the real array restart/reboot checks separately. Once satisfied, disable
   the old timer **on Debian**, replacing `<user>` with its login:

   ```bash
   sudo systemctl disable --now mileage-backup@<user>.timer
   ```

   Keep the final snapshot and old server recovery material until the new
   backups and restore have been verified. Do not delete the old data as
   part of testing the migration.

## Troubleshooting

View service logs with `docker compose logs --tail 50 mileage-ingest` (replace
the service name as needed). Every service, including optional monitor and
ntfy, keeps at most three 10 MB Docker log files per container to protect
Unraid's Docker storage. The limit applies after containers are recreated;
the installer update does this when their Compose settings change. Old logs
are not trimmed in place. Recreating a container discards its old logs, so save
any you need first. `bash install.sh --check` warns about older log settings
and shows how to apply the limit.

- **`docker compose` is missing:** install Compose Manager Plus and rerun
  `docker compose version`. Version 1 is unsupported. Do not install Debian
  packages on Unraid.
- **Docker is not answering:** start the array, enable Docker in Settings →
  Docker, then retry `docker info`. Check Docker storage space separately
  from the appdata pool.
- **Cron file exists but the jobs are not loaded:** run
  `/usr/local/sbin/update_cron`, inspect `crontab -l`, then rerun
  `bash install.sh --check`. Rerun `install.sh` if the generated path or
  file contents are wrong. Do not add a `root` field to the cron lines.
- **Backup refuses a destination:** confirm the disk or network share is
  mounted at the recorded path. Check `BACKUP_MOUNT` / `REMOTE_MOUNT` in
  `backup.conf` and the persistent backup log. A directory existing is not
  proof of a mount. Also check root ownership and permissions on the config.
- **Containers stay down after a reboot or array start:** confirm the array
  and Docker started, and check `RESTART_POLICY=always` in `.env`. Rerun
  `install.sh`, then `docker compose up -d` with any enabled profiles to
  apply it to the containers. Run `install.sh --check` to inspect the actual
  policies. Editing `.env` alone does not recreate existing containers.
- **Python container cannot start:** the first use may need an image pull.
  Check Docker download access and space. Installing host Python is optional.
- **All trip uploads return 503 naming a month folder:** one month folder
  that UID 1000 cannot read or enter blocks every upload, including retries
  for other months. The viewer's "Uploads are blocked" alert names it.
  Copying or restoring folders by hand as root under a strict umask (or with
  `sudo` on another host) can leave root-owned mode-700 folders. For a real
  month folder, run as root from the install directory containing `data/`, replacing
  the example month:

  ```bash
  chown -R 1000:1000 -- data/2026-02
  find data/2026-02 -type d -exec chmod 700 {} +
  find data/2026-02 -type f -exec chmod 600 {} +
  ```

  For an internal link also inspect its real target and parent folders;
  UID 1000 needs search permission on each parent. Do not follow an outside
  link. Reload the viewer and let a queued upload retry once every blocking
  folder is usable. Diagnostics uploads are unaffected.
