"""Admin device retirement CLI, shared rule, monitor suppression and Device health UI."""

import importlib.util
import json
import os
import re
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from contextlib import closing
from datetime import datetime, timezone
from html.parser import HTMLParser
from pathlib import Path
from unittest.mock import patch

from werkzeug.security import generate_password_hash

from test_monitor import BOOT, monitor, store_module
from test_round_trip import SERVER, load_service

sys.path.insert(0, str(SERVER))

from common.diagnostics import is_device_retired, load_catalog, read_retired_devices  # noqa: E402


RETIRE_CLI = SERVER / "mileage-ingest" / "retire_device.py"
BUILDER_PATH = SERVER / "firmware-builder" / "builder.py"


def load_builder():
    spec = importlib.util.spec_from_file_location("retire_test_builder", BUILDER_PATH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class RetiredSectionParser(HTMLParser):
    """Inspect the <details class='retired-devices'> section and main <section> headings."""

    def __init__(self, html):
        super().__init__()
        self.main_devices = []
        self.retired_details = []
        self._in_section = False
        self._in_h2 = False
        self._in_retired = False
        self._buf = []
        self.feed(html)

    def handle_starttag(self, tag, attrs):
        attr = dict(attrs)
        if tag == "section":
            self._in_section = True
        elif tag == "h2" and self._in_section:
            self._in_h2 = True
            self._buf = []
        elif tag == "details" and attr.get("class") == "retired-devices":
            self._in_retired = True
            self.retired_details.append({"attrs": attr, "text": ""})

    def handle_endtag(self, tag):
        if tag == "section":
            self._in_section = False
        elif tag == "h2" and self._in_h2:
            self.main_devices.append("".join(self._buf).strip())
            self._in_h2 = False
        elif tag == "details" and self._in_retired:
            self._in_retired = False

    def handle_data(self, data):
        if self._in_h2:
            self._buf.append(data)
        if self._in_retired:
            self.retired_details[-1]["text"] += data


def make_batch(revision=1, seq=1, active=(), observed=(4005,)):
    events = []
    if seq is not None:
        events.append({
            "schema_version": 1, "catalog_version": 1, "firmware_version": "v1.12",
            "boot_id": BOOT, "boot_counter": 1, "sequence": seq,
            "code": 4005, "transition": "raise", "episode_id": f"{BOOT}:{seq}",
            "uptime_ms": 1000, "utc_ms": 1798790340000,
            "time_source": "gps", "sync_age_ms": 500,
            "context": {"backend": "sd", "free_bytes": 0},
        })
    return {
        "checkin": {
            "boot_id": BOOT, "status_sequence": revision, "uptime_ms": 1500,
            "firmware_version": "v1.12", "storage_backend": "sd",
            "pending_events": 0, "dropped_events": 0, "counters": {"5001": 1},
            "active": [{"code": code, "episode_id": f"{BOOT}:{revision}"} for code in active],
            "observed": list(observed),
        },
        "events": events,
    }


class RetireRuleAndCliTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.data = self.root / "data"
        self.catalog = load_catalog()
        self.store = store_module.DiagnosticsStore(self.data, self.catalog)

    def run_cli(self, *args):
        env = dict(os.environ, INGEST_DATA_ROOT=str(self.data), PYTHONPATH=str(SERVER))
        return subprocess.run(
            [sys.executable, str(RETIRE_CLI), *args],
            env=env, capture_output=True, text=True, timeout=10,
        )

    def set_contact(self, device_id, iso_time):
        with closing(sqlite3.connect(self.store.path)) as db, db:
            db.execute("UPDATE devices SET last_contact_at=? WHERE device_id=?", (iso_time, device_id))

    def test_shared_rule_boundaries(self):
        t0 = "2027-01-01T07:59:00+00:00"
        t0_sub = "2027-01-01T07:59:00.000001+00:00"
        t_earlier = "2027-01-01T07:58:59+00:00"
        t_later = "2027-01-01T07:59:01+00:00"
        self.assertFalse(is_device_retired(t0, None))
        self.assertFalse(is_device_retired(None, t0))
        self.assertTrue(is_device_retired(t0, t0))
        self.assertTrue(is_device_retired(t_earlier, t0))
        self.assertTrue(is_device_retired(t0, {"last_contact_at": t0, "retired_at": t_later}))
        self.assertFalse(is_device_retired(t0_sub, t0))
        self.assertFalse(is_device_retired(t_later, t0))
        with self.assertRaises(ValueError):
            is_device_retired("2027-01-01T07:59:00", t0)  # naive timestamp
        with self.assertRaises(ValueError):
            is_device_retired(t0, "not-a-timestamp")

    def test_cli_without_database_does_not_create_it(self):
        result = self.run_cli("list")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("No retired devices.", result.stdout)
        self.assertFalse(self.store.path.exists())

        for cmd in (("retire", "tbeam-01"), ("unretire", "tbeam-01")):
            res = self.run_cli(*cmd)
            self.assertNotEqual(res.returncode, 0)
            self.assertFalse(self.store.path.exists())

    def test_cli_retire_list_unretire_and_resume_on_new_contact(self):
        self.store.accept("tbeam-01", make_batch(revision=3, seq=1))
        self.store.accept("car-01", make_batch(revision=1, seq=1))
        self.set_contact("tbeam-01", "2027-01-01T00:00:00+00:00")
        self.set_contact("car-01", "2027-01-02T00:00:00+00:00")

        # Table is absent until first retire; list stays read-only and returns empty.
        with closing(sqlite3.connect(self.store.path)) as db:
            self.assertEqual(read_retired_devices(db), {})
        res = self.run_cli("list")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("No retired devices.", res.stdout)
        with closing(sqlite3.connect(self.store.path)) as db:
            self.assertIsNone(db.execute(
                "SELECT 1 FROM sqlite_master WHERE type='table' AND name='retired_devices'"
            ).fetchone())

        # Invalid and unknown device IDs fail cleanly.
        self.assertNotEqual(self.run_cli("retire", "BAD ID").returncode, 0)
        self.assertNotEqual(self.run_cli("retire", "unknown-01").returncode, 0)
        self.assertNotEqual(self.run_cli("unretire", "tbeam-01").returncode, 0)

        # Retire tbeam-01: creates additive table, keeps schema_version=1.
        res = self.run_cli("retire", "tbeam-01")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("Retired tbeam-01", res.stdout)
        with closing(sqlite3.connect(self.store.path)) as db:
            self.assertEqual(db.execute("SELECT singleton, version FROM schema_version").fetchall(), [(1, 1)])
            retired = read_retired_devices(db)
            self.assertEqual(set(retired), {"tbeam-01"})
            self.assertEqual(retired["tbeam-01"]["last_contact_at"], "2027-01-01T00:00:00+00:00")

        res = self.run_cli("list")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("tbeam-01\tlast_contact=2027-01-01T00:00:00+00:00", res.stdout)
        self.assertNotIn("car-01", res.stdout)

        # New contact via ingest's untouched refresh_contact path makes tbeam-01 active again automatically.
        self.set_contact("tbeam-01", "2020-01-01T00:00:00+00:00")
        self.assertEqual(self.run_cli("retire", "tbeam-01").returncode, 0)
        self.assertIn("tbeam-01\tlast_contact=2020-01-01T00:00:00+00:00", self.run_cli("list").stdout)
        self.store.refresh_contact("tbeam-01")
        res = self.run_cli("list")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("No retired devices.", res.stdout)

        # Re-retiring captures the newer contact time.
        res = self.run_cli("retire", "tbeam-01")
        self.assertEqual(res.returncode, 0, res.stderr)
        res = self.run_cli("list")
        self.assertIn("tbeam-01\tlast_contact=", res.stdout)
        self.assertNotIn("2020-01-01T00:00:00+00:00", res.stdout)

        # Unretire removes the row and a second unretire fails cleanly.
        res = self.run_cli("unretire", "tbeam-01")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("Unretired tbeam-01", res.stdout)
        self.assertIn("No retired devices.", self.run_cli("list").stdout)
        self.assertNotEqual(self.run_cli("unretire", "tbeam-01").returncode, 0)

    def test_backup_validation_and_builder_high_water_accept_retired_table(self):
        self.store.accept("tbeam-01", make_batch(revision=42, seq=1))
        self.store.retire_device("tbeam-01")

        # Firmware builder high-water read is unaffected by the additive table.
        builder = load_builder()
        hw = builder.read_high_water(self.data, "tbeam-01")
        self.assertEqual(hw, {"exists": True, "high_water": 42})

        # Backup/restore validation (PY_CHECK_RESTORE in backup/lib.sh) accepts events.db with retired_devices.
        lib_sh = (SERVER / "backup" / "lib.sh").read_text(encoding="utf-8")
        # Extract PY_DB_CONTAINMENT and PY_CHECK_RESTORE bodies directly from lib.sh.
        containment = re.search(r"PY_DB_CONTAINMENT=\$\(cat <<'PY'\n(.*?)\nPY\n\)", lib_sh, re.S)[1]
        check_restore = re.search(r"PY_CHECK_RESTORE=\$PY_DB_CONTAINMENT\$'\\n'\$\(cat <<'PY'\n(.*?)\nPY\n\)", lib_sh, re.S)[1]
        script = containment + "\n" + check_restore
        restored = self.root / "restored-data" / "diagnostics" / "events.db"
        restored.parent.mkdir(parents=True)
        proc = subprocess.run(
            [sys.executable, "-c", script, "events", str(restored), str(self.root / "restored-data")],
            input=self.store.path.read_bytes(), capture_output=True, timeout=10,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr.decode("utf-8", errors="replace"))
        self.assertIn(b"integrity ok, 1 events", proc.stdout)
        # The restored copy preserves the retired_devices table and row.
        with closing(sqlite3.connect(restored)) as db:
            self.assertEqual(set(read_retired_devices(db)), {"tbeam-01"})


class MonitorRetireTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.now = 1800000000.0
        self.catalog = load_catalog()
        self.store = store_module.DiagnosticsStore(self.root / "data", self.catalog)
        self.state = self.root / "state" / "monitor.db"
        self.ntfy = []
        self.gelf_payloads = []
        self.loki_payloads = []
        config = monitor.Config(
            enabled=True, notify=True, min_severity="error", hold_seconds=0,
            graylog=monitor.gelf.GelfConfig(enabled=True, url="http://example.invalid/gelf"),
            loki=monitor.loki_module.LokiConfig(enabled=True, url="http://example.invalid/loki/api/v1/push"),
            metrics=monitor.prometheus.MetricsConfig(True, "m" * 32),
        )
        self.worker = monitor.Monitor(
            config, self.store.path, self.state, clock=lambda: self.now,
            sender=self.ntfy.append, gelf_sender=self._send_gelf,
            loki_sender=self._send_loki, catalog=self.catalog,
        )

    def _send_gelf(self, payloads):
        self.gelf_payloads.extend(json.loads(p) for p in payloads)
        return len(payloads)

    def _send_loki(self, payload):
        body = json.loads(payload)
        for stream in body["streams"]:
            for _, line in stream["values"]:
                self.loki_payloads.append(json.loads(line))

    def set_timestamps(self, device_id, epoch_seconds, *, snapshot_seconds=None):
        iso = datetime.fromtimestamp(epoch_seconds, timezone.utc).isoformat()
        snap_iso = datetime.fromtimestamp(
            epoch_seconds if snapshot_seconds is None else snapshot_seconds, timezone.utc
        ).isoformat()
        with closing(sqlite3.connect(self.store.path)) as db, db:
            db.execute("UPDATE devices SET last_contact_at=?, snapshot_received_at=? WHERE device_id=?",
                       (iso, snap_iso, device_id))

    def test_reader_works_without_retired_table(self):
        self.store.accept("car-01", make_batch(revision=1, seq=1))
        self.set_timestamps("car-01", self.now)
        devices = monitor.read_devices(self.store.path, self.catalog)
        self.assertEqual(len(devices), 1)
        self.assertIsNone(devices[0]["retired_contact_at"])
        self.assertFalse(monitor.shared.device_retired(devices[0]))

    def test_retired_device_suppressed_closes_episodes_quietly_and_resumes_on_contact(self):
        # Seed two devices: tbeam-01 (has an active fault and goes silent) and car-01 (stays active).
        self.store.accept("tbeam-01", make_batch(revision=1, seq=1, active=(4005,), observed=(4005,)))
        self.store.accept("car-01", make_batch(revision=1, seq=1, active=(), observed=(4005,)))
        self.set_timestamps("tbeam-01", self.now - 8 * 86400, snapshot_seconds=self.now - 60)
        self.set_timestamps("car-01", self.now)

        # Tick 1: tbeam-01 fires E4005 and E7001 alerts, exports to GELF/Loki/Prometheus.
        self.assertTrue(self.worker.tick())
        self.assertTrue(any("E7001" in m and "tbeam-01" in m for m in self.ntfy))
        self.assertTrue(any("E4005" in m and "tbeam-01" in m for m in self.ntfy))
        prom_before = self.worker.metrics_snapshot.render(self.now)
        self.assertIn('mileage_tracker_last_contact_age_seconds{device_id="tbeam-01"}', prom_before)
        self.assertRegex(prom_before, r'mileage_tracker_condition_state\{device_id="tbeam-01",code="7001"[^\n]*state="active"\} 1')
        self.assertRegex(prom_before, r'mileage_tracker_condition_state\{device_id="tbeam-01",code="4005"[^\n]*state="active"\} 1')

        # Retire tbeam-01 (its last_contact_at is now - 8 days).
        self.store.retire_device("tbeam-01")
        self.ntfy.clear()
        self.gelf_payloads.clear()
        self.loki_payloads.clear()

        # Tick 2: open episodes close quietly without any "Resolved" notification;
        # GELF and Loki transition to unknown (not active/clear); Prometheus stops exporting tbeam-01.
        self.now += 3600
        self.assertTrue(self.worker.tick())
        self.assertEqual(self.ntfy, [])
        with closing(self.worker._connect()) as db:
            self.assertEqual(db.execute("SELECT * FROM episodes WHERE device='tbeam-01'").fetchall(), [])
            self.assertEqual(db.execute("SELECT * FROM work WHERE device='tbeam-01'").fetchall(), [])

        gelf_conds = [m for m in self.gelf_payloads if m.get("_kind") == "condition" and m.get("_device_id") == "tbeam-01"]
        self.assertTrue(gelf_conds)
        self.assertEqual({m["_state"] for m in gelf_conds}, {"unknown"})

        loki_conds = [m for m in self.loki_payloads if m.get("kind") == "condition_change" and m.get("device_id") == "tbeam-01"]
        self.assertTrue(loki_conds)
        self.assertEqual({m["state"] for m in loki_conds}, {"unknown"})
        self.assertEqual([m for m in self.loki_payloads if m.get("kind") == "alert_decision"], [])

        prom_retired = self.worker.metrics_snapshot.render(self.now)
        self.assertNotIn('mileage_tracker_last_contact_age_seconds{device_id="tbeam-01"}', prom_retired)
        self.assertNotIn('mileage_tracker_snapshot_age_seconds{device_id="tbeam-01"}', prom_retired)
        self.assertNotIn('mileage_tracker_condition_state{device_id="tbeam-01"', prom_retired)
        self.assertIn('mileage_tracker_last_contact_age_seconds{device_id="car-01"}', prom_retired)

        # Advance 10 days: retired device stays completely silent across all outputs; car-01 alerts E7001.
        self.gelf_payloads.clear()
        self.loki_payloads.clear()
        self.now += 10 * 86400
        self.assertTrue(self.worker.tick())
        self.assertFalse(any("tbeam-01" in m for m in self.ntfy))
        self.assertTrue(any("car-01" in m and "E7001" in m for m in self.ntfy))
        self.assertEqual([m for m in self.gelf_payloads if m.get("_device_id") == "tbeam-01"], [])
        self.assertEqual([m for m in self.loki_payloads if m.get("device_id") == "tbeam-01"], [])

        # New contact from tbeam-01 automatically resumes normal behaviour.
        self.ntfy.clear()
        self.gelf_payloads.clear()
        self.loki_payloads.clear()
        self.set_timestamps("tbeam-01", self.now, snapshot_seconds=self.now)
        self.assertTrue(self.worker.tick())
        # No stale "Resolved" for the pre-retirement E7001; E4005 is active again -> alerts normally.
        self.assertFalse(any("Resolved" in m and "tbeam-01" in m for m in self.ntfy))
        self.assertTrue(any("Alert E4005" in m and "tbeam-01" in m for m in self.ntfy))
        prom_resumed = self.worker.metrics_snapshot.render(self.now)
        self.assertIn('mileage_tracker_last_contact_age_seconds{device_id="tbeam-01"}', prom_resumed)
        self.assertRegex(prom_resumed, r'mileage_tracker_condition_state\{device_id="tbeam-01",code="7001"[^\n]*state="clear"\} 1')
        self.assertTrue(any(m.get("_kind") == "condition" and m.get("_device_id") == "tbeam-01"
                            and m.get("_code") == 7001 and m.get("_state") == "clear"
                            for m in self.gelf_payloads))
        self.assertTrue(any(m.get("kind") == "condition_change" and m.get("device_id") == "tbeam-01"
                            and m.get("code") == 7001 and m.get("state") == "clear"
                            for m in self.loki_payloads))

        # Going silent again 8 days after resuming raises E7001 normally.
        self.ntfy.clear()
        self.now += 8 * 86400
        self.assertTrue(self.worker.tick())
        self.assertTrue(any("Alert E7001" in m and "tbeam-01" in m for m in self.ntfy))

    def test_retire_before_silence_never_alerts_and_unretire_resumes_immediately(self):
        self.store.accept("tbeam-01", make_batch(revision=1, seq=1))
        self.set_timestamps("tbeam-01", self.now)
        self.store.retire_device("tbeam-01")

        # 10 days pass while retired: zero alerts, zero GELF/Loki conditions, zero Prometheus gauges.
        self.now += 10 * 86400
        self.assertTrue(self.worker.tick())
        self.assertEqual(self.ntfy, [])
        self.assertEqual([m for m in self.gelf_payloads if m.get("_kind") == "condition"], [])
        self.assertEqual([m for m in self.loki_payloads if m.get("kind") == "condition_change"], [])
        self.assertNotIn('device_id="tbeam-01"', self.worker.metrics_snapshot.render(self.now))

        # Unretire without new contact: immediately alerts E7001 cleanly.
        self.store.unretire_device("tbeam-01")
        self.assertTrue(self.worker.tick())
        self.assertTrue(any("Alert E7001" in m and "tbeam-01" in m for m in self.ntfy))

    def test_retiring_drops_queued_work_and_outbox_without_sending(self):
        self.store.accept("tbeam-01", make_batch(revision=1, seq=1))
        self.set_timestamps("tbeam-01", self.now - 8 * 86400)
        # First tick fails delivery so work + outbox remain persisted in monitor.db.
        self.worker.sender = lambda _body: (_ for _ in ()).throw(OSError("ntfy down"))
        with self.assertLogs("mileage-monitor", "WARNING"):
            self.assertTrue(self.worker.tick())
        with closing(self.worker._connect()) as db:
            self.assertEqual(db.execute("SELECT COUNT(*) FROM work WHERE device='tbeam-01'").fetchone()[0], 1)
            self.assertEqual(db.execute("SELECT COUNT(*) FROM outbox").fetchone()[0], 1)
        # Retire before retry expires; ntfy recovers, nothing is sent.
        self.store.retire_device("tbeam-01")
        self.worker.sender = self.ntfy.append
        self.now += 120
        self.assertTrue(self.worker.tick())
        self.assertEqual(self.ntfy, [])
        with closing(self.worker._connect()) as db:
            self.assertEqual(db.execute("SELECT COUNT(*) FROM work").fetchone()[0], 0)
            self.assertEqual(db.execute("SELECT COUNT(*) FROM outbox").fetchone()[0], 0)


class ViewerRetiredSectionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temp.name)
        with patch.dict(os.environ, {
            "INGEST_DATA_ROOT": str(cls.root / "data"),
            "VIEWER_DB_PATH": str(cls.root / "annotations.db"),
            "VIEWER_USERNAME": "driver",
            "VIEWER_PASSWORD_HASH": generate_password_hash("test"),
            "VIEWER_SECRET_KEY": "retired-viewer-session-key-" * 3,
            "DISPLAY_TZ": "America/Los_Angeles",
        }):
            cls.viewer = load_service("mileage-viewer")
        cls.store = store_module.DiagnosticsStore(cls.viewer.DATA_ROOT, cls.viewer.DIAGNOSTICS_CATALOG)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def setUp(self):
        if self.store.path.parent.exists():
            for path in self.store.path.parent.iterdir():
                path.unlink()
        self.client = self.viewer.app.test_client()
        with self.client.session_transaction() as session:
            session["user"] = "driver"
            session["pw_tag"] = self.viewer._password_tag()
            session["csrf"] = "test-csrf"

    def page(self, query=""):
        response = self.client.get("/device-health" + query)
        self.assertEqual(response.status_code, 200)
        return response.get_data(as_text=True)

    def test_retired_device_moves_to_collapsed_section_while_history_remains_filterable(self):
        self.store.accept("tbeam-01", make_batch(revision=1, seq=1, active=(4005,), observed=(4005,)))
        self.store.accept("car-01", make_batch(revision=1, seq=1, active=(), observed=(4005,)))
        with closing(sqlite3.connect(self.store.path)) as db, db:
            db.execute("UPDATE devices SET last_contact_at=?, snapshot_received_at=?",
                       ("2027-01-01T07:59:00+00:00", "2027-01-01T07:59:00+00:00"))
            db.execute("UPDATE events SET received_at=?", ("2027-01-01T07:59:00+00:00",))

        # Before retirement (no retired_devices table): both devices in main list, no retired section.
        before = RetiredSectionParser(self.page())
        self.assertEqual(before.main_devices, ["car-01", "tbeam-01"])
        self.assertEqual(before.retired_details, [])

        # Retire tbeam-01: moves out of main list into collapsed "Retired devices (1)".
        self.store.retire_device("tbeam-01")
        html = self.page()
        parsed = RetiredSectionParser(html)
        self.assertEqual(parsed.main_devices, ["car-01"])
        self.assertEqual(len(parsed.retired_details), 1)
        self.assertNotIn("open", parsed.retired_details[0]["attrs"])
        self.assertIn("Retired devices (1)", parsed.retired_details[0]["text"])
        self.assertIn("tbeam-01", parsed.retired_details[0]["text"])
        self.assertIn("2026-12-31 23:59 PST", parsed.retired_details[0]["text"])
        # Active fault text for retired tbeam-01 is not rendered in the main device list.
        self.assertNotIn("Active conditions (1)", html)

        # Event history still shows tbeam-01's events and filters work.
        severity = self.viewer.DIAGNOSTICS_CODES[4005]["severity"]
        filtered = self.page(f"?code=4005&severity={severity}")
        self.assertEqual(filtered.count('class="diagnostic-event"'), 2)
        self.assertIn("tbeam-01<br>E4005", filtered)

        # Retire car-01 too: main list shows "No active devices.", collapsed section lists both.
        self.store.retire_device("car-01")
        all_retired = self.page()
        self.assertIn("No active devices.", all_retired)
        self.assertNotIn("No devices recorded yet.", all_retired)
        parsed_all = RetiredSectionParser(all_retired)
        self.assertEqual(parsed_all.main_devices, [])
        self.assertIn("Retired devices (2)", parsed_all.retired_details[0]["text"])
        self.assertIn("car-01", parsed_all.retired_details[0]["text"])
        self.assertIn("tbeam-01", parsed_all.retired_details[0]["text"])

        # New contact from tbeam-01 returns it to main list automatically.
        with closing(sqlite3.connect(self.store.path)) as db, db:
            db.execute("UPDATE devices SET last_contact_at=? WHERE device_id='tbeam-01'",
                       ("2027-01-02T07:59:00+00:00",))
        resumed = RetiredSectionParser(self.page())
        self.assertEqual(resumed.main_devices, ["tbeam-01"])
        self.assertEqual(len(resumed.retired_details), 1)
        self.assertIn("car-01", resumed.retired_details[0]["text"])
        self.assertNotIn("tbeam-01", resumed.retired_details[0]["text"])

    def test_hostile_retired_device_id_is_autoescaped(self):
        self.store.accept("tbeam-01", make_batch(revision=1, seq=1))
        self.store.retire_device("tbeam-01")
        hostile = '<script>alert("x")</script>'
        with closing(sqlite3.connect(self.store.path)) as db, db:
            db.execute("PRAGMA foreign_keys=OFF")
            db.execute("UPDATE devices SET device_id=?", (hostile,))
            db.execute("UPDATE retired_devices SET device_id=?", (hostile,))
        page = self.page()
        self.assertNotIn("<script>", page)
        self.assertIn("&lt;script&gt;alert(&#34;x&#34;)&lt;/script&gt;", page)


if __name__ == "__main__":
    unittest.main()
