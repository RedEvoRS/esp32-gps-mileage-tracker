#!/usr/bin/env python3
"""Stage 4 virtual-board supervisor (stdlib only)."""

from __future__ import annotations

import argparse
import json
import os
import secrets
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
EMU_DIR = Path(__file__).resolve().parent
BUILD_DIR = EMU_DIR / "build"
STATE_ROOT = EMU_DIR / "state"

HELP_TEXT = """Commands (prefix with @<mono_ms> to schedule at virtual time):
  usb on|off                 Toggle USB VBUS (rising edge wakes powered-off board)
  power short|long           Press POWER via PMU IRQ (wakes powered-off board)
  boot+power                 Hold BOOT (GPIO 0) + tap POWER (toggle debug mode)
  card in|out                Insert or remove microSD card
  wifi on|off|fail           Control home WiFi AP presence / join failure
  server up|down             Start or stop local ingest server
  antenna on|off             Toggle GPS antenna state (for GPS hook)
  speed <N>|max              Set virtual clock multiplier or max
  battery <pct> [mv]         Set battery percent (and optional millivolts)
  temp <die_c> [air_c]       Set PMU die and BME280 board air temperatures (C)
  sd corrupt-fat|write-fail|read-fail on|off
  flash write-fail on|off    Toggle LittleFS write failure injection
  sntp on|off                Toggle SNTP responses
  hang [loop|startup]        Trigger simulated task-watchdog hang
  status | help | quit"""


@dataclass
class WorldState:
    usb: bool = True
    battery_pct: int = 85
    battery_mv: int = 4020
    die_c: float = 30.0
    air_c: float = 22.0
    card: bool = True
    wifi: bool = True
    wifi_join_ok: bool = True
    antenna: bool = True
    sntp: bool = True
    psram_fail: bool = False
    sd_corrupt_fat: bool = False
    sd_write_fail: bool = False
    flash_write_fail: bool = False
    hang_startup: bool = False
    speed: float = 1.0  # 0.0 == max
    utc_ms: int = 0


def find_bash() -> str | None:
    if os.name == "nt":
        git_bash = Path(r"C:\Program Files\Git\bin\bash.exe")
        if git_bash.is_file():
            return str(git_bash)
    return shutil.which("bash")


def build_board() -> None:
    bash = find_bash()
    if not bash:
        raise RuntimeError("bash not found; run bash emulator/build.sh manually")
    env = os.environ.copy()
    env.setdefault("PYTHON", sys.executable)
    print("[emu] Building board binary...", flush=True)
    res = subprocess.run([bash, str(EMU_DIR / "build.sh").replace("\\", "/")], cwd=str(REPO_ROOT), env=env)
    if res.returncode != 0:
        raise RuntimeError(f"emulator/build.sh failed (rc={res.returncode})")


class LocalIngest:
    def __init__(self, data_dir: Path, token: str, log_path: Path) -> None:
        self.data_dir, self.token, self.log_path = data_dir, token, log_path
        self.port = 0
        self.proc: subprocess.Popen[str] | None = None
        self._log_file = None

    def start(self) -> int:
        if self.running:
            return self.port
        self.data_dir.mkdir(parents=True, exist_ok=True)
        env = os.environ.copy()
        env.update(INGEST_DATA_ROOT=str(self.data_dir), INGEST_AUTH_TOKEN=self.token,
                   DISPLAY_TZ="UTC", PYTHONUNBUFFERED="1")
        self._log_file = self.log_path.open("a", encoding="utf-8")
        self.proc = subprocess.Popen(
            [sys.executable, str(EMU_DIR / "ingest_runner.py"), str(self.port)],
            stdout=subprocess.PIPE, stderr=self._log_file, text=True, env=env,
        )
        assert self.proc.stdout is not None
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError(f"Local ingest exited early (rc={self.proc.poll()}); check {self.log_path}")
            if line.strip().startswith("INGEST_READY "):
                self.port = int(line.split()[1])
                return self.port
        self.stop()
        raise RuntimeError("Timed out waiting for local ingest")

    def stop(self) -> None:
        if self.proc is not None:
            if self.proc.poll() is None:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=5)
            if self.proc.stdout:
                self.proc.stdout.close()
            self.proc = None
        if self._log_file is not None:
            self._log_file.close()
            self._log_file = None

    @property
    def running(self) -> bool:
        return self.proc is not None and self.proc.poll() is None


class Supervisor:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.board_name = args.board
        self.state_dir = STATE_ROOT / self.board_name
        if args.reset_state and self.state_dir.exists():
            shutil.rmtree(self.state_dir)
        self.state_dir.mkdir(parents=True, exist_ok=True)
        self.serial_log = (self.state_dir / "serial.log").open("a", encoding="utf-8")

        default_bin = BUILD_DIR / ("board.exe" if os.name == "nt" else "board")
        self.board_bin = Path(args.board_bin) if args.board_bin else default_bin
        if args.build or not self.board_bin.is_file():
            build_board()
        if not self.board_bin.is_file():
            raise RuntimeError(f"Board binary not found: {self.board_bin}")

        self._temp_ingest_dir: Path | None = None
        if args.no_ingest:
            self.ingest, self.ingest_dir = None, None
            self.server_host, self.server_port, self.auth_token = args.server_host, args.server_port, args.token
        else:
            if args.ingest_dir:
                self.ingest_dir = Path(args.ingest_dir).resolve()
            else:
                self._temp_ingest_dir = Path(tempfile.mkdtemp(prefix=f"emu-ingest-{self.board_name}-"))
                self.ingest_dir = self._temp_ingest_dir
            self.auth_token = args.token or secrets.token_hex(32)
            self.ingest = LocalIngest(self.ingest_dir, self.auth_token, self.state_dir / "ingest.log")
            self.server_host, self.server_port = "127.0.0.1", self.ingest.start()

        boot_utc_ms = args.boot_utc_ms if args.boot_utc_ms is not None else int(time.time()) * 1000
        speed = 0.0 if str(args.speed).lower() == "max" else float(args.speed)
        self.world = WorldState(
            usb=(args.usb == "on"), battery_pct=args.battery,
            battery_mv=args.battery_mv or 3300 + max(0, min(100, args.battery)) * 8,
            die_c=args.die_c, air_c=args.air_c, card=(args.card == "in"), wifi=(args.wifi == "on"),
            psram_fail=args.psram_fail, sd_corrupt_fat=args.sd_corrupt_fat,
            hang_startup=args.hang_startup, speed=speed, utc_ms=boot_utc_ms,
        )
        self._lock = threading.Lock()
        self._log_lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self.proc: subprocess.Popen[str] | None = None
        self.powered = False
        self.boot_count = self.boot_ready = self.last_mono_ms = 0
        self.off_since_real: float | None = None
        self.shutting_down = False
        self.serial_history: list[str] = []

    def _log(self, text: str) -> None:
        with self._log_lock:
            print(text, flush=True)
            if not self.serial_log.closed:
                self.serial_log.write(text + "\n")
                self.serial_log.flush()

    def start_boot(self, reset_reason: str = "power_on") -> None:
        with self._lock:
            if self.shutting_down:
                return
            if self.off_since_real is not None:
                elapsed = max(0.0, time.monotonic() - self.off_since_real)
                self.off_since_real = None
                self.world.utc_ms += int(elapsed * 1000.0 * self.world.speed) if self.world.speed > 0 else 1000
            self.boot_count += 1
            boot_num = self.boot_count
            self.powered = True
            self.last_mono_ms = 0
            self.serial_history.clear()
            speed_arg = "max" if self.world.speed == 0.0 else str(self.world.speed)
            cmd = [
                str(self.board_bin), "--state-dir", str(self.state_dir), "--device-id", self.board_name,
                "--host", self.server_host, "--port", str(self.server_port), "--token", self.auth_token,
                "--reset-reason", reset_reason, "--boot-utc-ms", str(self.world.utc_ms),
                "--seed", str(secrets.randbits(64)), "--speed", speed_arg,
                "--usb", "1" if self.world.usb else "0", "--battery-pct", str(self.world.battery_pct),
                "--battery-mv", str(self.world.battery_mv), "--die-c", str(self.world.die_c),
                "--air-c", str(self.world.air_c), "--card", "1" if self.world.card else "0",
                "--wifi", "1" if self.world.wifi else "0",
                "--wifi-join-ok", "1" if self.world.wifi_join_ok else "0",
                "--antenna", "1" if self.world.antenna else "0", "--sntp", "1" if self.world.sntp else "0",
            ]
            if self.args.allow_remote:
                cmd += ["--allow-remote", self.args.allow_remote]
            if self.world.psram_fail:
                cmd.append("--psram-fail")
            if self.world.sd_corrupt_fat:
                cmd.append("--sd-corrupt-fat")
            if self.world.hang_startup:
                cmd.append("--hang-startup")
            proc = subprocess.Popen(
                cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                text=True, encoding="utf-8", errors="replace", bufsize=1,
            )
            self.proc = proc
            self._cond.notify_all()

        self._log(f"[emu] Boot #{boot_num} starting (reset_reason={reset_reason}, speed={speed_arg})")
        threading.Thread(target=self._read_stdout, args=(proc, boot_num), daemon=True).start()
        threading.Thread(target=self._read_stderr, args=(proc, boot_num), daemon=True).start()

    def _read_stderr(self, proc: subprocess.Popen[str], boot_num: int) -> None:
        assert proc.stderr is not None
        for line in proc.stderr:
            if line.strip():
                self._log(f"[board#{boot_num} stderr] {line.rstrip()}")

    def _read_stdout(self, proc: subprocess.Popen[str], boot_num: int) -> None:
        assert proc.stdout is not None
        exit_reason: str | None = None
        for raw in proc.stdout:
            raw = raw.strip()
            if not raw:
                continue
            try:
                msg = json.loads(raw)
            except json.JSONDecodeError:
                self._log(f"[board#{boot_num} raw] {raw}")
                continue
            mtype = msg.get("type")
            mono_ms, utc_ms = int(msg.get("mono_ms", 0)), int(msg.get("utc_ms", self.world.utc_ms))
            with self._lock:
                self.last_mono_ms, self.world.utc_ms = mono_ms, utc_ms
            if mtype == "ready":
                with self._lock:
                    self.boot_ready = boot_num
                    self._cond.notify_all()
            elif mtype == "serial":
                for sub in msg.get("text", "").splitlines():
                    self._log(f"[+{mono_ms / 1000.0:09.3f}s] {sub}")
                    with self._lock:
                        self.serial_history.append(sub)
                        if len(self.serial_history) > 5000:
                            self.serial_history = self.serial_history[-2500:]
                        self._cond.notify_all()
            elif mtype == "state":
                self._log(f"[emu state +{mono_ms / 1000.0:09.3f}s] {json.dumps(msg, sort_keys=True)}")
            elif mtype == "exit":
                exit_reason = str(msg.get("reason", "unknown"))

        rc = proc.wait()
        if exit_reason is None:
            exit_reason = {0: "quit", 10: "off", 11: "sw_restart", 12: "wdt"}.get(rc, f"rc={rc}")
        reboot_reason: str | None = None
        with self._lock:
            if self.proc is proc:
                self.proc = None
            if not self.shutting_down and exit_reason in ("sw_restart", "wdt"):
                reboot_reason = "sw" if exit_reason == "sw_restart" else "wdt"
            else:
                self.powered = False
                if not self.shutting_down:
                    self.off_since_real = time.monotonic()
            self._cond.notify_all()

        self._log(f"[emu] Boot #{boot_num} exited: reason={exit_reason} (rc={rc})")
        if reboot_reason:
            self.start_boot(reboot_reason)
        elif exit_reason == "off" and not self.shutting_down:
            self._log("[emu] Board powered off. Use 'usb on' (from usb off) or 'power short'/'power long' to boot.")

    def send_board(self, payload: dict) -> bool:
        with self._lock:
            proc = self.proc
            if proc is None or proc.poll() is not None or proc.stdin is None:
                return False
            try:
                proc.stdin.write(json.dumps(payload, separators=(",", ":")) + "\n")
                proc.stdin.flush()
                return True
            except OSError:
                return False

    def _ingest_counts(self) -> tuple[int, int, int]:
        if not self.ingest_dir:
            return (0, 0, 0)
        trips = sum(1 for _ in self.ingest_dir.glob("????-??/*.gpx"))
        db = self.ingest_dir / "diagnostics" / "events.db"
        if not db.is_file():
            return (trips, 0, 0)
        try:
            with sqlite3.connect(f"file:{db}?mode=ro", uri=True, timeout=1.0) as conn:
                boots = conn.execute("SELECT COUNT(*) FROM boots").fetchone()[0]
                events = conn.execute("SELECT COUNT(*) FROM events").fetchone()[0]
            return (trips, boots, events)
        except sqlite3.Error:
            return (trips, 0, 0)

    def _wait_cond(self, pred, timeout: float, label: str) -> None:
        deadline = time.monotonic() + timeout
        with self._cond:
            while not pred():
                rem = deadline - time.monotonic()
                if rem <= 0:
                    self._log(f"[emu] {label} timed out")
                    return
                self._cond.wait(timeout=rem)

    def _wait_poll(self, pred, timeout: float, label: str) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if pred():
                return
            time.sleep(0.1)
        self._log(f"[emu] {label} timed out")

    def handle_line(self, line: str) -> bool:
        line = line.strip()
        if not line or line.startswith("#"):
            return True
        at_ms: int | None = None
        if line.startswith("@"):
            toks = line.split(None, 1)
            at_ms = int(toks[0][1:])
            if len(toks) < 2:
                return True
            line = toks[1].strip()
        parts = line.split()
        cmd, rest = parts[0].lower(), parts[1:]

        def emit(payload: dict) -> None:
            if at_ms is not None:
                payload["at"] = at_ms
            if not self.send_board(payload):
                self._log("[emu] (board is powered off; world state updated)")

        if cmd in ("quit", "exit"):
            return False
        if cmd == "help":
            self._log(HELP_TEXT)
            return True
        if cmd == "usb" and len(rest) == 1 and rest[0] in ("on", "off"):
            on = rest[0] == "on"
            with self._lock:
                wake = (not self.powered) and (not self.world.usb) and on
                self.world.usb = on
            if wake:
                self._log("[emu] USB insert edge on powered-off board -> cold boot.")
                self.start_boot("power_on")
            else:
                emit({"cmd": "usb", "on": on})
            return True
        if cmd == "power" and len(rest) == 1 and rest[0] in ("short", "long"):
            with self._lock:
                was_off = not self.powered
            if was_off:
                self._log(f"[emu] POWER {rest[0]} on powered-off board -> cold boot.")
                self.start_boot("power_on")
            else:
                emit({"cmd": "power", "press": rest[0]})
            return True
        if cmd == "boot+power":
            emit({"cmd": "boot_power"})
            return True
        if cmd == "card" and len(rest) == 1 and rest[0] in ("in", "out"):
            card_in = rest[0] == "in"
            with self._lock:
                self.world.card = card_in
            emit({"cmd": "card", "in": card_in})
            return True
        if cmd == "wifi" and len(rest) == 1 and rest[0] in ("on", "off", "fail"):
            on, join_ok = rest[0] != "off", rest[0] == "on"
            with self._lock:
                self.world.wifi, self.world.wifi_join_ok = on, join_ok
            emit({"cmd": "wifi", "on": on, "join_ok": join_ok})
            return True
        if cmd == "server" and len(rest) == 1 and rest[0] in ("up", "down"):
            if self.ingest is None:
                self._log("[emu] External server mode (--no-ingest).")
            elif rest[0] == "down":
                self.ingest.stop()
                self._log("[emu] Local ingest stopped.")
            else:
                self._log(f"[emu] Local ingest listening on http://127.0.0.1:{self.ingest.start()}")
            return True
        if cmd == "antenna" and len(rest) == 1 and rest[0] in ("on", "off"):
            on = rest[0] == "on"
            with self._lock:
                self.world.antenna = on
            emit({"cmd": "antenna", "on": on})
            return True
        if cmd == "speed" and len(rest) == 1:
            val = 0.0 if rest[0].lower() == "max" else float(rest[0])
            with self._lock:
                self.world.speed = val
            emit({"cmd": "speed", "value": "max" if val == 0.0 else val})
            return True
        if cmd == "battery" and len(rest) in (1, 2):
            pct = int(rest[0])
            mv = int(rest[1]) if len(rest) == 2 else 3300 + max(0, min(100, pct)) * 8
            with self._lock:
                self.world.battery_pct, self.world.battery_mv = pct, mv
            emit({"cmd": "battery", "pct": pct, "mv": mv})
            return True
        if cmd == "temp" and len(rest) in (1, 2):
            die_c = float(rest[0])
            air_c = float(rest[1]) if len(rest) == 2 else self.world.air_c
            with self._lock:
                self.world.die_c, self.world.air_c = die_c, air_c
            emit({"cmd": "temp", "die_c": die_c, "air_c": air_c})
            return True
        if cmd == "sd" and len(rest) == 2 and rest[0] in ("corrupt-fat", "write-fail", "read-fail") and rest[1] in ("on", "off"):
            flag, key = rest[1] == "on", rest[0].replace("-", "_")
            with self._lock:
                if key == "corrupt_fat":
                    self.world.sd_corrupt_fat = flag
                elif key == "write_fail":
                    self.world.sd_write_fail = flag
            emit({"cmd": "sd_fault", key: flag})
            return True
        if cmd == "flash" and len(rest) == 2 and rest[0] == "write-fail" and rest[1] in ("on", "off"):
            flag = rest[1] == "on"
            with self._lock:
                self.world.flash_write_fail = flag
            emit({"cmd": "flash_fault", "write_fail": flag})
            return True
        if cmd == "sntp" and len(rest) == 1 and rest[0] in ("on", "off"):
            on = rest[0] == "on"
            with self._lock:
                self.world.sntp = on
            emit({"cmd": "sntp", "on": on})
            return True
        if cmd == "hang":
            target = rest[0] if rest else "loop"
            if target == "startup":
                with self._lock:
                    self.world.hang_startup = True
            emit({"cmd": "hang", "target": target})
            return True
        if cmd == "status":
            trips, boots, events = self._ingest_counts()
            with self._lock:
                self._log(
                    f"[emu] board={self.board_name} powered={self.powered} boots={self.boot_count} "
                    f"mono={self.last_mono_ms}ms utc={self.world.utc_ms} usb={self.world.usb} "
                    f"batt={self.world.battery_pct}%/{self.world.battery_mv}mV card={self.world.card} "
                    f"wifi={self.world.wifi} speed={'max' if self.world.speed == 0 else self.world.speed} "
                    f"ingest={'up' if (self.ingest and self.ingest.running) else 'down'} "
                    f"(trips={trips}, boots={boots}, events={events})"
                )
            if self.powered:
                emit({"cmd": "status"})
            return True
        if cmd == "wait-serial" and rest:
            has_to = len(rest) >= 2 and rest[-1].replace(".", "", 1).isdigit()
            needle, to = (" ".join(rest[:-1]), float(rest[-1])) if has_to else (" ".join(rest), 30.0)
            self._wait_cond(lambda: any(needle in s for s in self.serial_history), to, f"wait-serial '{needle}'")
            return True
        if cmd == "wait-off":
            self._wait_cond(lambda: not self.powered, float(rest[0]) if rest else 30.0, "wait-off")
            return True
        if cmd == "wait-boot" and rest:
            n, to = int(rest[0]), float(rest[1]) if len(rest) >= 2 else 30.0
            self._wait_cond(lambda: self.boot_ready >= n, to, f"wait-boot {n}")
            return True
        if cmd == "wait-ingest-boots" and rest:
            n, to = int(rest[0]), float(rest[1]) if len(rest) >= 2 else 30.0
            self._wait_poll(lambda: self._ingest_counts()[1] >= n, to, f"wait-ingest-boots {n}")
            return True
        self._log(f"[emu] Unknown command: {line} (type 'help')")
        return True

    def close(self) -> None:
        with self._lock:
            self.shutting_down, proc = True, self.proc
        if proc is not None and proc.poll() is None:
            self.send_board({"cmd": "quit"})
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        if self.ingest is not None:
            self.ingest.stop()
        with self._log_lock:
            if not self.serial_log.closed:
                self.serial_log.close()
        if self._temp_ingest_dir is not None and not self.args.keep_ingest:
            shutil.rmtree(self._temp_ingest_dir, ignore_errors=True)

    def run(self) -> int:
        self._log(
            f"[emu] Board: {self.board_name} | State: {self.state_dir} | "
            f"Ingest: http://{self.server_host}:{self.server_port} (data={self.ingest_dir or 'external'})"
        )
        self.start_boot("power_on")
        try:
            for line in sys.stdin:
                if not self.handle_line(line):
                    break
        except KeyboardInterrupt:
            pass
        finally:
            self.close()
        return 0


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Stage 4 GPS mileage tracker PC emulator")
    p.add_argument("--board", default="emu-01")
    p.add_argument("--speed", default="1")
    p.add_argument("--build", action="store_true")
    p.add_argument("--board-bin")
    p.add_argument("--ingest-dir")
    p.add_argument("--keep-ingest", action="store_true")
    p.add_argument("--reset-state", action="store_true")
    p.add_argument("--no-ingest", action="store_true")
    p.add_argument("--server-host", default="127.0.0.1")
    p.add_argument("--server-port", type=int, default=8090)
    p.add_argument("--token", default="")
    p.add_argument("--allow-remote", default="")
    p.add_argument("--usb", choices=("on", "off"), default="on")
    p.add_argument("--card", choices=("in", "out"), default="in")
    p.add_argument("--wifi", choices=("on", "off"), default="on")
    p.add_argument("--battery", type=int, default=85)
    p.add_argument("--battery-mv", type=int, default=0)
    p.add_argument("--die-c", type=float, default=30.0)
    p.add_argument("--air-c", type=float, default=22.0)
    p.add_argument("--boot-utc-ms", type=int, default=None)
    p.add_argument("--psram-fail", action="store_true")
    p.add_argument("--sd-corrupt-fat", action="store_true")
    p.add_argument("--hang-startup", action="store_true")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.no_ingest and not args.token:
        print("ERROR: --no-ingest requires --token", file=sys.stderr)
        return 2
    return Supervisor(args).run()


if __name__ == "__main__":
    sys.exit(main())
