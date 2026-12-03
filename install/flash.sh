#!/usr/bin/env bash
# Piece 2: run on the computer connected to the Supreme, not on the server.
tracker_flash() (
    set -euo pipefail
    umask 077
    RELEASE_TAG="@RELEASE_TAG@"
    ESPTOOL_VERSION=5.6.0
    # SHA-256 digests published in Espressif's GitHub release asset metadata:
    # https://api.github.com/repos/espressif/esptool/releases/tags/v5.6.0
    # https://github.com/espressif/esptool/releases/tag/v5.6.0

    # BEGIN PURE HELPERS (also exercised by tools/test_flash_scripts.py)
    flash_server_valid() {
        # Same ASCII scp allowlist as PowerShell, including legacy shell mode.
        [[ $1 =~ ^[a-zA-Z0-9_][a-zA-Z0-9_.-]*(@[a-zA-Z0-9_][a-zA-Z0-9_.-]*)?$ ]]
    }
    flash_label() {
        # Packaging replaces every literal placeholder; assemble this comparison.
        if [ "$1" = '@''RELEASE_TAG''@' ]; then printf 'development checkout'
        else printf 'release %s' "$1"; fi
    }
    flash_hash() {
        if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d ' ' -f1
        else shasum -a 256 "$1" | cut -d ' ' -f1; fi
    }
    flash_md5() {
        if command -v md5sum >/dev/null; then md5sum | cut -d ' ' -f1
        elif command -v md5 >/dev/null; then md5 -q
        elif command -v openssl >/dev/null; then openssl dgst -md5 -r | cut -d ' ' -f1
        else return 1; fi
    }
    flash_partition_layout() {
        local file=$1 i j expected_md5 actual_md5 digest size dump
        local -a bytes=() line_bytes=()
        [ -f "$file" ] && [ ! -L "$file" ] && [ -r "$file" ] || return 1
        # Check each producer's status: this runs under ||, where set -e is off.
        size=$(wc -c < "$file") || return 1
        [ "$size" -eq $((0xC00)) ] || return 1
        dump=$(od -An -tx1 -v "$file" | tr 'A-F' 'a-f') || return 1
        while read -r -a line_bytes; do
            if [ "${#line_bytes[@]}" -gt 0 ]; then bytes+=("${line_bytes[@]}"); fi
        done <<< "$dump"
        [ "${#bytes[@]}" -eq $((0xC00)) ] || return 1
        # Read contiguous, nonempty records, leaving room for MD5 and the end marker.
        for ((i=0; i<0xC00-32; i+=32)); do
            [ "${bytes[i]}${bytes[i+1]}" = aa50 ] || break
            [ "${bytes[i+8]}${bytes[i+9]}${bytes[i+10]}${bytes[i+11]}" != 00000000 ] || return 1
        done
        [ "$i" -gt 0 ] && [ "$i" -lt $((0xC00-32)) ] && [ "${bytes[i]}${bytes[i+1]}" = ebeb ] || return 1
        for ((j=i+2; j<i+16; j++)); do
            [ "${bytes[j]}" = ff ] || return 1
        done
        expected_md5=''
        for ((j=i+16; j<i+32; j++)); do
            expected_md5+="${bytes[j]}"
        done
        actual_md5=$(dd if="$file" bs=32 count="$((i/32))" 2>/dev/null | flash_md5 | tr 'A-F' 'a-f') || return 1
        [ "$actual_md5" = "$expected_md5" ] || return 1
        for ((j=i+32; j<0xC00; j++)); do
            [ "${bytes[j]}" = ff ] || return 1
        done
        # Arduino ESP32 3.3.11 generator output, including MD5 and padding.
        # Full-file identity gates table writes. Other tables are app-only.
        digest=$(flash_hash "$file") || return 1
        case $digest in
            8effc4be2f5b7b8981d4b62137800e4d321da038900b87075081d312be150c60) printf 'large\n' ;;
            a9e85a7e4463bc8ab28ff471688dbeb8a39da89c934b0b0a4a81b1db5a9cd5a6) printf 'old\n' ;;
            *) printf 'unrecognised\n' ;;
        esac
    }
    flash_store_summary() {
        case $1 in
            large) printf "Bundle internal trip store (spiffs): larger store (6.375 MiB, about 15 h; offset 0x190000, size 0x660000). A first install moves the board to this larger store; an app-only update keeps the board's current layout.\n" ;;
            old) printf "Bundle internal trip store (spiffs): old smaller store (2.375 MiB, about 5-6 h; offset 0x190000, size 0x260000). A first install writes this smaller store; an app-only update keeps the board's current layout.\n" ;;
            unrecognised) printf "%s\n" "WARNING: Bundle partition layout is unrecognised. This run will update only the app and keep the board's current partition layout." ;;
        esac
    }
    flash_erase_store_note() {
        case $1 in
            large) printf 'First-install layout: this bundle gives the larger 6.375 MiB internal store (offset 0x190000, size 0x660000).\n' ;;
            old) printf 'WARNING: This bundle has the old 2.375 MiB internal store (offset 0x190000, size 0x260000). After the erase, the board will have the small 2.375 MiB store, not the larger 6.375 MiB store.\n' ;;
        esac
    }
    flash_validate() {
        local dir=$1 cleanup=$2 name offset file digest actual start size end previous=0 rows count=0
        [ -f "$dir/manifest.json" ] && [ ! -L "$dir/manifest.json" ] || return 1
        jq -e '
          def hex: type == "string" and test("^0x[0-9a-fA-F]{1,8}$");
          .schema == 1 and .chip == "esp32s3" and
          (.kind == "enroll" or .kind == "normal") and
          (.version | type == "string" and test("\\S")) and (.commit | test("^[0-9a-fA-F]{40}$")) and
          (.fqbn | startswith("esp32:esp32:esp32s3:")) and
          (.flash_mode == "dio" or .flash_mode == "qio" or .flash_mode == "dout" or .flash_mode == "qout") and
          (.flash_freq == "80m" or .flash_freq == "40m" or .flash_freq == "20m") and
          .flash_size == "8MB" and (.app_offset | hex) and
          (.parts | type == "array" and length == 4) and
          ([.parts[].name] | sort == ["app","boot_app0","bootloader","partitions"]) and
          all(.parts[]; (.offset | hex) and .file == (.name + ".bin") and
              (.sha256 | test("^[0-9a-fA-F]{64}$"))) and
          .app_offset == (.parts[] | select(.name == "app") | .offset)
        ' "$dir/manifest.json" >/dev/null 2>&1 || return 1
        [ "$cleanup" != true ] || [ "$(jq -r .kind "$dir/manifest.json")" = normal ] || return 1
        # These are safety fences from the Supreme sketch's partitions.csv,
        # not flashing offsets. The actual offsets always come from the manifest.
        # Capture the list first: a failed jq inside a process substitution
        # would look like an empty list and skip every check below.
        rows=$(flash_parts "$dir" true) || return 1
        while IFS=$'\t' read -r name offset file digest; do
            [ -f "$dir/$file" ] && [ ! -L "$dir/$file" ] || return 1
            actual=$(flash_hash "$dir/$file") || return 1
            [ "$actual" = "$(printf '%s' "$digest" | tr 'A-F' 'a-f')" ] || return 1
            size=$(wc -c < "$dir/$file") || return 1
            start=$((offset)); end=$((start + size))
            [ "$size" -gt 0 ] && [ $((start % 4096)) -eq 0 ] && [ "$start" -ge "$previous" ] || return 1
            case $name in
                bootloader) [ "$start" -eq $((0x0)) ] && [ "$end" -le $((0x8000)) ] || return 1 ;;
                partitions) [ "$start" -ge $((0x8000)) ] && [ "$end" -le $((0x9000)) ] || return 1 ;;
                boot_app0) [ "$start" -eq $((0xe000)) ] && [ "$end" -le $((0x10000)) ] || return 1 ;;
                app) [ "$start" -eq $((0x10000)) ] && [ "$end" -le $((0x190000)) ] || return 1 ;;
            esac
            previous=$end
            count=$((count + 1))
        done <<< "$rows"
        [ "$count" -eq 4 ] || return 1
        flash_partition_layout "$dir/partitions.bin"
    }
    flash_parts() {
        local dir=$1 first=$2
        jq -r --arg first "$first" '
          .parts | sort_by(if .name == "bootloader" then 0 elif .name == "partitions" then 1
            elif .name == "boot_app0" then 2 else 3 end) | .[] |
          select($first == "true" or .name == "app") | [.name,.offset,.file,.sha256] | @tsv
        ' "$dir/manifest.json"
    }
    flash_choose_port() {
        local requested=$1 choice=$2; shift 2
        if [ -n "$requested" ]; then printf '%s\n' "$requested"; return; fi
        [ "$#" -gt 0 ] || return 1
        if [ "$#" -eq 1 ]; then printf '%s\n' "$1"; return; fi
        [[ $choice =~ ^[1-9][0-9]*$ ]] && [ "$choice" -le "$#" ] || return 1
        printf '%s\n' "${!choice}"
    }
    # END PURE HELPERS

    flash_prompt() { local reply; printf '%s' "$1" >/dev/tty; IFS= read -r reply </dev/tty; printf '%s' "$reply"; }
    flash_die() { printf 'Error: %s\n' "$1" >&2; exit 1; }
    flash_command() {
        if [ "$dry" = true ]; then printf 'DRY RUN:'; printf ' %q' "$esptool" "$@"; printf '\n'
        else "$esptool" "$@"; fi
    }
    flash_download_mode() {
        printf 'Download mode: hold BOOT, plug in USB (or tap RESET), wait 2-3 seconds, release BOOT.\n'
        if [ "$dry" != true ]; then flash_prompt 'Enter download mode, then press Enter: ' >/dev/null; fi
    }
    flash_tool() {
        local platform archive expected actual cache unpack
        case "$(uname -s)-$(uname -m)" in
            Linux-x86_64) platform=linux-amd64; expected=1590723cfa9675983f49d0bf2895b8507f8d2879082e51bb7ef02a8bca88d354 ;;
            Linux-aarch64|Linux-arm64) platform=linux-aarch64; expected=7723120429394b4d6d974d694e5cf378e00259381a7f8856c2c88492041b9f59 ;;
            Linux-armv7l) platform=linux-armv7; expected=65e2f91fba2e79a75243454ded44da57532c74e242e17f9890aa7fe6cd588ee4 ;;
            Darwin-x86_64) platform=macos-amd64; expected=23921776a7df75f2e6f3ca10a604d74db4661e1b8a0ebb89bdddcd2d26f37055 ;;
            Darwin-arm64) platform=macos-arm64; expected=08a58829a3f14bb08f2e39f4cad48dcb14b7000384268e7f06689836332d6e25 ;;
            *) flash_die 'No pinned standalone esptool for this platform; supply --esptool.' ;;
        esac
        cache="$HOME/.cache/mileage-tracker"
        mkdir -p "$cache"; chmod 700 "$cache"
        unpack=$(mktemp -d "$cache/esptool.XXXXXXXX")
        tool_temp=$unpack
        archive="esptool-v${ESPTOOL_VERSION}-${platform}.tar.gz"
        printf 'Downloading esptool %s from Espressif GitHub releases (third-party host).\n' "$ESPTOOL_VERSION"
        curl -fsSL --connect-timeout 20 --max-time 300 --retry 3 "https://github.com/espressif/esptool/releases/download/v${ESPTOOL_VERSION}/$archive" -o "$unpack/archive.tar.gz"
        actual=$(flash_hash "$unpack/archive.tar.gz") || flash_die 'Cannot hash the esptool archive.'
        [ "$actual" = "$expected" ] || flash_die 'esptool archive checksum mismatch.'
        tar -xzf "$unpack/archive.tar.gz" -C "$unpack"
        esptool=$(find "$unpack" -type f -name esptool -print -quit)
        [ -n "$esptool" ] || flash_die 'esptool executable missing from archive.'
        chmod 700 "$esptool"
    }
    # The literal tilde belongs to the remote user's home, not this computer.
    # shellcheck disable=SC2088
    local server='' install_dir='~/mileage-tracker' cleanup=false first=false port='' path='' dry=false esptool='' backup_dir='' skip_backup=false
    local temp='' tool_temp='' value version major before after chip read_flash write_flash hard_reset='hard-reset' auto_reset='default-reset'
    local mode_flag=--flash-mode freq_flag=--flash-freq size_flag=--flash-size
    local erase_flash=erase-flash
    trap 'if [ -n "$temp" ]; then rm -rf -- "$temp"; fi; if [ -n "$tool_temp" ]; then rm -rf -- "$tool_temp"; fi' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    while [ "$#" -gt 0 ]; do
        case $1 in
            --help|-h) cat <<'HELP'
Usage: bash flash.sh [--server <user>@<host>|<alias>] [--install-dir ~/mileage-tracker]
  [--path <folder>] [--cleanup] [--first-install] [--port <port>] [--dry-run]
  [--esptool <executable>] [--backup-dir <folder>] [--skip-backup] [--help]
Requires bash, curl, tar, jq, and OpenSSH scp (unless --path). No Python required.
SSH targets accept user@host or a bare SSH config alias (letters, digits, _, ., -;
start each component with a letter, digit or _; no spaces or shell characters).
Install jq: Debian/Ubuntu: sudo apt install jq; macOS: brew install jq.
Review before running: curl -fsSL <release-url>/flash.sh -o flash.sh; less flash.sh
Then: bash flash.sh --server '<user>@<host>'
Prompts use /dev/tty, including when curl is piped to bash.
--dry-run verifies firmware and esptool but never opens a serial device.
Default update and --cleanup write only the app and never erase settings or trips.
They try automatic USB download mode first; if it fails, follow the BOOT/RESET prompt.
--first-install: verified double 8 MB backup, type ERASE, erase all flash, write four parts.
First installs always use the manual BOOT/RESET download-mode prompt.
Use for a new board, or an intentional full re-provision
(erases its settings, internal trips and trip counter; SD is untouched).
Never for a routine update.
--first-install --skip-backup: re-provision a board already backed up; still type ERASE.
Dry run prints the backup/erase/write plan without requesting confirmation.
The standalone esptool version is pinned independently of the tracker release.
HELP
                return ;;
            --cleanup) cleanup=true ;;
            --first-install) first=true ;;
            --skip-backup) skip_backup=true ;;
            --dry-run) dry=true ;;
            --server|--install-dir|--port|--path|--esptool|--backup-dir)
                [ "$#" -ge 2 ] && [ -n "$2" ] || flash_die "Missing value for $1"
                value=$2
                case $1 in
                    --server) server=$value ;; --install-dir) install_dir=$value ;;
                    --port) port=$value ;; --path) path=$value ;;
                    --esptool) esptool=$value ;; --backup-dir) backup_dir=$value ;;
                esac
                shift ;;
            *) flash_die "Unknown option: $1" ;;
        esac
        shift
    done
    [ "$cleanup" != true ] || [ "$first" != true ] || flash_die 'Cleanup is app-only; cannot combine with first-install.'
    [ "$skip_backup" != true ] || [ "$first" = true ] || flash_die 'skip-backup requires explicit first-install.'
    command -v jq >/dev/null || flash_die 'jq is required. Debian/Ubuntu: sudo apt install jq; macOS: brew install jq.'
    temp=$(mktemp -d "${TMPDIR:-/tmp}/tracker-firmware.XXXXXXXX"); chmod 700 "$temp"
    if [ -n "$path" ]; then
        mkdir "$temp/payload"
        for value in manifest.json bootloader.bin partitions.bin boot_app0.bin app.bin; do
            [ -f "$path/$value" ] && [ ! -L "$path/$value" ] || flash_die 'Firmware must be a regular file; symlinks are not allowed.'
            cp "$path/$value" "$temp/payload/$value"
        done
    else
        [ -n "$server" ] || server=$(flash_prompt 'SSH server (<user>@<host> or <alias>): ')
        flash_server_valid "$server" || flash_die 'Use user@host or a bare SSH config alias: letters, digits, _, . and - only; start each component with a letter, digit or _. No whitespace or shell characters.'
        # Restrict remote paths to avoid shell interpretation with older scp.
        [[ $install_dir =~ ^(~/|/)[a-zA-Z0-9_./-]+$ ]] && [[ $install_dir != *'/../'* ]] || flash_die 'Install directory must be a simple absolute or ~/ path.'
        value=current; [ "$cleanup" != true ] || value=cleanup
        scp -rq "$server:${install_dir%/}/firmware-out/$value/" "$temp/payload" || flash_die 'Firmware copy failed.'
    fi
    chmod -R go-rwx "$temp"
    local bundle_version partition_layout
    partition_layout=$(flash_validate "$temp/payload" "$cleanup") || flash_die 'Invalid firmware manifest, partition table, unsafe offsets, kind, size or checksum.'
    if [ "$first" = true ] && [ "$partition_layout" = unrecognised ]; then
        flash_die "First install refused: the partition table is not one this helper ships. Rebuild the bundle from a supported release."
    fi
    local bundle_kind
    bundle_version=$(jq -r .version "$temp/payload/manifest.json") || flash_die 'Cannot read the firmware version.'
    bundle_kind=$(jq -r .kind "$temp/payload/manifest.json") || flash_die 'Cannot read the firmware kind.'
    if [ -z "$esptool" ]; then flash_tool; fi
    version=$("$esptool" version 2>&1) || flash_die 'Cannot run esptool; use a standalone v4 or v5 executable.'
    if [[ $version =~ v?([45])\.[0-9]+ ]]; then major=${BASH_REMATCH[1]}; else flash_die 'esptool v4 or v5 required.'; fi
    before='no-reset'; after='no-reset'; chip='chip-id'; read_flash='read-flash'; write_flash='write-flash'
    if [ "$major" = 4 ]; then
        before=no_reset; after=no_reset; chip=chip_id; read_flash=read_flash; write_flash=write_flash
        hard_reset=hard_reset; auto_reset=default_reset
        mode_flag=--flash_mode; freq_flag=--flash_freq; size_flag=--flash_size
        erase_flash=erase_flash
    fi
    printf 'Tracker flash (%s). Keep the LoRa antenna attached; use a USB data cable.\n' "$(flash_label "$RELEASE_TAG")"
    printf 'Close serial monitors. The port can change in download mode.\n'
    printf 'Firmware bundle to install: %s\n' "$bundle_version"
    flash_store_summary "$partition_layout"
    if [ "$first" != true ] && [ "$cleanup" != true ] && [ "$dry" != true ] && [ "$partition_layout" != unrecognised ]; then
        value=$(flash_prompt 'First install (new board, or full re-provision; never for a routine update)? Backup, full erase, write four parts? [y/N]: ')
        case $value in y|Y|yes|YES) first=true ;; esac
    fi
    # Build the complete write command now, before any backup or erase, from
    # the validated manifest. Any failed read stops here with nothing written.
    local part_list write_parts=() name offset file digest flash_mode flash_freq flash_size expected_parts=1
    [ "$first" != true ] || expected_parts=4
    part_list=$(flash_parts "$temp/payload" "$first") || flash_die 'Cannot read the firmware part list; nothing erased or written.'
    while IFS=$'\t' read -r name offset file digest; do
        [ -n "$name" ] && [ "$file" = "$name.bin" ] && [ -f "$temp/payload/$file" ] && [ ! -L "$temp/payload/$file" ] ||
            flash_die 'Invalid firmware part list; nothing erased or written.'
        write_parts+=("$offset" "$temp/payload/$file")
    done <<< "$part_list"
    [ "${#write_parts[@]}" -eq $((expected_parts * 2)) ] || flash_die 'Invalid firmware part list; nothing erased or written.'
    if ! flash_mode=$(jq -r .flash_mode "$temp/payload/manifest.json") ||
        ! flash_freq=$(jq -r .flash_freq "$temp/payload/manifest.json") ||
        ! flash_size=$(jq -r .flash_size "$temp/payload/manifest.json"); then
        flash_die 'Cannot read the firmware flash settings; nothing erased or written.'
    fi
    if [ "$first" = true ]; then flash_download_mode; fi
    local ports=() candidate choice=''
    for candidate in /dev/cu.usbmodem* /dev/ttyACM*; do [ ! -e "$candidate" ] || ports+=("$candidate"); done
    if [ -z "$port" ]; then
        if [ "${#ports[@]}" -eq 0 ]; then flash_die 'No candidate ports. Re-enter download mode or supply --port.'; fi
        for ((value=0; value<${#ports[@]}; value++)); do printf '%s) %s\n' "$((value+1))" "${ports[value]}"; done
        if [ "${#ports[@]}" -gt 1 ]; then choice=$(flash_prompt 'Choose port number: '); fi
    fi
    port=$(flash_choose_port "$port" "$choice" "${ports[@]}") || flash_die 'Invalid port choice.'
    local common=(--chip esp32s3 --port "$port" --before "$before" --after "$after")
    # Installed Stage 4 supports automatic USB download mode. Factory state is
    # unknown, so first installs stay manual. The write still uses hard-reset.
    if [ "$first" != true ]; then
        printf 'Trying automatic USB reset into download mode.\n'
        if ! flash_command --chip esp32s3 --port "$port" --before "$auto_reset" --after "$after" "$chip"; then
            printf 'Automatic download-mode attempt failed. Close serial monitors and check the USB cable and port.\n'
            flash_download_mode
            value=$(flash_prompt "Port after entering download mode [$port] (Enter to keep): ")
            port=${value:-$port}
            common=(--chip esp32s3 --port "$port" --before "$before" --after "$after")
            flash_command "${common[@]}" "$chip" || flash_die 'Chip confirmation failed. On Linux check port permissions: Debian/Ubuntu use the dialout group; log out/in after joining. Close serial monitors and retry download mode.'
        fi
    else
        flash_command "${common[@]}" "$chip" || flash_die 'Chip confirmation failed. On Linux check port permissions: Debian/Ubuntu use the dialout group; log out/in after joining. Close serial monitors and retry download mode.'
    fi
    if [ "$first" = true ]; then
        if [ "$skip_backup" != true ]; then
            if [ -z "$backup_dir" ]; then
                backup_dir="$HOME/mileage-tracker-backups"
                if [ "$dry" != true ]; then value=$(flash_prompt "Backup folder [$backup_dir]: "); backup_dir=${value:-$backup_dir}; fi
            fi
            local backup second backup_size second_size
            backup="$backup_dir/supreme-flash-$(date -u +%Y%m%dT%H%M%SZ)-$$.bin"; second="$backup.verify.bin"
            if [ "$dry" != true ]; then mkdir -p "$backup_dir"; fi
            flash_command "${common[@]}" "$read_flash" 0 0x800000 "$backup"
            flash_command "${common[@]}" "$read_flash" 0 0x800000 "$second"
            if [ "$dry" != true ]; then
                if ! backup_size=$(wc -c < "$backup") || ! second_size=$(wc -c < "$second") ||
                    [ "$backup_size" -ne 8388608 ] || [ "$second_size" -ne 8388608 ]; then
                    flash_die 'Full-flash backup is not 8 MB; no flash write performed.'
                fi
                cmp -s "$backup" "$second" || flash_die 'Full-flash backup reads differ; no flash write performed. Keep both for investigation.'
                rm -- "$second"
            fi
            printf 'Keep the full-flash backup privately outside the repo: %s (may contain factory device keys, WiFi credentials or upload token).\n' "$backup"
        else printf 'Skipping full-flash backup: re-provision only a board you already backed up.\n'; fi
        printf 'WARNING: This wipes everything on the board internal flash, including settings (trip counter, diagnostics enrollment record) and any trips on internal flash.\n'
        printf 'Use this for a new board, or an intentional full re-provision after uploading or backing up any internal trips. Never for a routine update; use the default update instead.\n'
        printf 'Trips on the SD card are not touched. On an existing tracker, keep the enrolled SD card in for the first boot, then check Device health.\n'
        flash_erase_store_note "$partition_layout"
        if [ "$dry" = true ]; then
            printf 'DRY RUN: A real first install requires typing ERASE. Backup verification is skipped only with explicit skip-backup.\n'
        else
            value=$(flash_prompt 'Type ERASE to erase the whole internal flash: ')
            [ "$value" = ERASE ] || flash_die 'Erase confirmation refused; nothing erased or written.'
        fi
        flash_command "${common[@]}" "$erase_flash"
        printf 'First install writes four separate parts after the full erase.\n'
    else
        printf 'App-only update: settings, NVS trip counter, diag/enroll, LittleFS trips and SD trips are kept.\n'
    fi
    local args=(--chip esp32s3 --port "$port" --before "$before" --after "$hard_reset" "$write_flash" "$mode_flag" "$flash_mode" "$freq_flag" "$flash_freq" "$size_flag" "$flash_size" "${write_parts[@]}")
    flash_command "${args[@]}"
    printf 'The write requests a hard reset to run the sketch. If it stays in download mode, press RESET once with BOOT released.\n'
    if [ "$first" = true ]; then
        printf 'Expect on the serial console: LittleFS partition is fully erased; provisioning trip storage.\n'
        printf 'Then: Setup complete. Logging trips.\n'
    fi
    printf 'Check the boot status card, GPS outdoors, WiFi uploads, and Device health.\n'
    if [ "$bundle_kind" = enroll ]; then
        printf 'Wait for the first snapshot in Device health, then run this script again with --cleanup (app only).\n'
    fi
)
tracker_flash "$@"
