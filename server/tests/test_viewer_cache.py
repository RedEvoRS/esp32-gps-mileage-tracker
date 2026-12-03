"""Summary cache identity, concurrent readers and merge-refresh transactions."""

import json
import os
import sqlite3
import threading
import time
import types
import unittest
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from unittest.mock import patch
from zoneinfo import ZoneInfo

from werkzeug.exceptions import NotFound

import test_viewer_roles as roles
import test_viewer_merges as merges


class SummaryCacheTests(unittest.TestCase):
    setUp = roles.ViewerRolesTests.setUp
    seed_editor = roles.ViewerRolesTests.seed_editor
    signed_in = roles.ViewerRolesTests.signed_in

    @property
    def path(self):
        return self.viewer.DATA_ROOT / "2026-01/drive.json"

    def test_cache_returns_copies_and_reads_only_changed_files(self):
        with patch.object(self.viewer, "read_summary", wraps=self.viewer.read_summary) as read:
            trips, _ = self.viewer.load_trips()
            trips[0]["distance_miles"] = 999
            trips[0]["category"] = "personal"
            trips, _ = self.viewer.load_trips()
            self.assertEqual(trips[0]["distance_miles"], 1)
            self.assertEqual(trips[0]["category"], "business")
            self.assertEqual(read.call_count, 1)
            # Annotation changes are never cached with the file summary.
            self.viewer.upsert_annotation("2026-01/drive", "other", "new note", "")
            self.assertEqual(self.viewer.load_trips()[0][0]["category"], "other")
            self.assertEqual(read.call_count, 1)

    def test_month_name_cache_reuses_names_and_detects_changed_entries(self):
        if not self.viewer.trip_merges.SAFE_PATH_OPEN:
            self.skipTest("requires descriptor-relative directory listing")
        month = self.path.parent.resolve()
        # The folder was just written; list it as if it had settled long ago.
        later = lambda: time.time_ns() + 60_000_000_000  # noqa: E731

        def changed(step):
            # Two changes can share one coarse timestamp tick (kernels without
            # multigrain timestamps), so give each change its own folder mtime.
            os.utime(month, ns=(time.time_ns(), time.time_ns() + step * 1_000_000_000))

        with patch.object(self.viewer, "_month_names_clock", later):
            names = self.viewer._month_trip_names(month)
            self.assertIs(self.viewer._month_trip_names(month), names)
            new = month / "other.json"
            new.write_bytes(self.path.read_bytes())
            changed(1)
            self.assertEqual({trip["id"] for trip in self.viewer.load_trips()[0]}, {"drive", "other"})
            new.unlink()
            changed(2)
            self.assertEqual({trip["id"] for trip in self.viewer.load_trips()[0]}, {"drive"})

    def test_month_name_cache_relists_a_folder_changed_within_the_settle_window(self):
        """A trip published in the same timestamp tick as a listing still appears.

        Without multigrain timestamps (Linux before 6.13) a folder's mtime and
        ctime move only once per clock tick, so a listing and a later publish can
        share one stamp. The fake fstat freezes the stamp to model that.
        """
        if not self.viewer.trip_merges.SAFE_PATH_OPEN:
            self.skipTest("requires descriptor-relative directory listing")
        real_os = os
        new = self.path.with_name("other.json")

        def publish_in_same_tick(listed_seconds_after_change):
            frozen = {}

            class SameTickOs(types.ModuleType):
                def __getattr__(self, name):
                    return getattr(real_os, name)

                @staticmethod
                def fstat(fd):
                    metadata = real_os.fstat(fd)
                    return frozen.setdefault((metadata.st_dev, metadata.st_ino), metadata)

            folder = real_os.stat(self.path.parent)
            changed = max(folder.st_mtime_ns, folder.st_ctime_ns)
            clock = lambda: changed + listed_seconds_after_change * 1_000_000_000  # noqa: E731
            self.viewer._month_names_cache.clear()
            with patch.object(self.viewer, "os", SameTickOs("os")), \
                    patch.object(self.viewer, "_month_names_clock", clock):
                self.assertEqual({trip["id"] for trip in self.viewer.load_trips()[0]}, {"drive"})
                new.write_bytes(self.path.read_bytes())
                ids = {trip["id"] for trip in self.viewer.load_trips()[0]}
            new.unlink()
            return ids

        # Listed 1 s after the folder's last change: not cached, so the trip shows.
        self.assertEqual(publish_in_same_tick(1), {"drive", "other"})
        # Control: had that listing counted as settled, the frozen stamp would
        # have served the old names. This is what the settle window prevents.
        self.assertEqual(publish_in_same_tick(10), {"drive"})

    def test_same_size_in_place_edit_uses_nanosecond_mtime(self):
        self.viewer.load_trips()
        stamp = self.path.stat()
        raw = self.path.read_text()
        updated = raw.replace('"distance_miles": 1', '"distance_miles": 2')
        self.assertNotEqual(raw, updated)
        self.path.write_text(updated)
        os.utime(self.path, ns=(stamp.st_atime_ns, stamp.st_mtime_ns + 1_000_000))
        self.assertEqual(self.path.stat().st_size, stamp.st_size)
        self.assertEqual(self.path.stat().st_ino, stamp.st_ino)
        self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 2)

    def test_atomic_replacement_uses_inode_even_with_identical_size_and_mtime(self):
        self.viewer.load_trips()
        stamp = self.path.stat()
        replacement = self.path.with_suffix(".tmp")
        replacement.write_text(self.path.read_text().replace('"distance_miles": 1', '"distance_miles": 3'))
        os.utime(replacement, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        replacement.replace(self.path)
        self.assertNotEqual(self.path.stat().st_ino, stamp.st_ino)
        self.assertEqual(self.path.stat().st_size, stamp.st_size)
        self.assertEqual(self.path.stat().st_mtime_ns, stamp.st_mtime_ns)
        self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 3)

    def test_disappeared_file_and_month_are_evicted_new_month_is_discovered(self):
        self.viewer.load_trips()
        raw = self.path.read_bytes()
        self.path.unlink()
        self.path.with_suffix(".gpx").unlink()
        self.path.parent.rmdir()
        self.assertEqual(self.viewer.load_trips(), ([], []))
        self.assertEqual(self.viewer._summary_cache, {})
        month = self.viewer.DATA_ROOT / "2027-02"
        month.mkdir()
        (month / "new.json").write_bytes(raw)
        self.assertEqual(self.viewer.load_trips()[0][0]["trip_key"], "2027-02/new")
        self.assertEqual(set(self.viewer._summary_cache), {month / "new.json"})

    def test_missing_then_repaired_summary_and_gpx_presence_are_live(self):
        self.viewer.load_trips()
        raw = self.path.read_bytes()
        self.path.unlink()
        trips, unreadable = self.viewer.load_trips()
        self.assertEqual(trips, [])
        self.assertEqual(unreadable[0]["trip_key"], "2026-01/drive")
        self.assertNotIn(self.path, self.viewer._summary_cache)
        self.path.write_bytes(raw)
        self.assertTrue(self.viewer.load_trips()[0][0]["has_gpx"])
        self.path.with_suffix(".gpx").unlink()
        self.assertFalse(self.viewer.load_trips()[0][0]["has_gpx"])

    def test_bad_summary_is_cached_but_repair_is_reloaded(self):
        self.path.write_text("{broken")
        with patch.object(self.viewer, "read_summary", wraps=self.viewer.read_summary) as read:
            self.assertEqual(len(self.viewer.load_trips()[1]), 1)
            self.assertEqual(len(self.viewer.load_trips()[1]), 1)
            self.assertEqual(read.call_count, 1)
            self.path.write_text(json.dumps({"start_time": None, "distance_miles": 2}))
            self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 2)
            self.assertEqual(read.call_count, 2)

    def test_transient_read_failure_is_not_pinned_to_an_unchanged_stamp(self):
        stamp = self.path.stat()
        with patch.object(self.viewer, "read_summary", return_value=(None, "the file could not be read")):
            self.assertEqual(len(self.viewer.load_trips()[1]), 1)
        self.assertNotIn(self.path, self.viewer._summary_cache)
        self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 1)
        self.assertEqual(self.path.stat().st_mtime_ns, stamp.st_mtime_ns)

    def test_replacement_during_parse_is_not_pinned_under_old_stamp(self):
        original_read = self.viewer.read_summary

        def replace_after_read(path, **kwargs):
            result = original_read(path, **kwargs)
            path.write_text(path.read_text().replace('"distance_miles": 1', '"distance_miles": 4'))
            stamp = path.stat()
            os.utime(path, ns=(stamp.st_atime_ns, stamp.st_mtime_ns + 1_000_000))
            return result

        with patch.object(self.viewer, "read_summary", side_effect=replace_after_read):
            self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 1)
        self.assertNotIn(self.path, self.viewer._summary_cache)
        self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 4)

    def test_threads_share_parsing_but_not_mutable_results(self):
        def load(_):
            trips, _ = self.viewer.load_trips()
            value = trips[0]["distance_miles"]
            trips[0]["distance_miles"] = 999
            return value

        with patch.object(self.viewer, "read_summary", wraps=self.viewer.read_summary) as read:
            with ThreadPoolExecutor(max_workers=8) as pool:
                self.assertEqual(list(pool.map(load, range(24))), [1] * 24)
            self.assertEqual(read.call_count, 1)

    def test_reader_works_while_annotation_writer_holds_reserved_lock(self):
        self.viewer.load_trips()
        with closing(sqlite3.connect(self.db)) as writer:
            writer.execute("BEGIN IMMEDIATE")
            writer.execute("UPDATE annotations SET category='other'")
            with ThreadPoolExecutor(max_workers=1) as pool:
                future = pool.submit(self.viewer.load_trips)
                # Always release the writer before shutting down the pool,
                # including if a regression leaves the reader blocked.
                try:
                    self.assertEqual(future.result(timeout=2)[0][0]["category"], "business")
                finally:
                    writer.rollback()

    def test_reader_does_not_reserve_writer_during_summary_io(self):
        original = self.viewer.read_summary

        def read(path, **kwargs):
            # A second connection can reserve the writer while this reader
            # holds its snapshot. In rollback journal mode its COMMIT can
            # still wait for the read snapshot; no WAL migration is required.
            with closing(sqlite3.connect(self.db, timeout=0.1)) as writer:
                writer.execute("BEGIN IMMEDIATE")
                writer.execute("UPDATE annotations SET category='other'")
                writer.rollback()
            return original(path, **kwargs)

        with patch.object(self.viewer, "read_summary", side_effect=read):
            self.assertEqual(len(self.viewer.load_trips()[0]), 1)

    def test_year_boundaries_and_global_year_menu_survive_cache_hits(self):
        data = json.loads(self.path.read_text())
        # Local New Year's Eve filed under the next January.
        data["start_time"] = "2026-01-01T00:30:00Z"
        self.path.write_text(json.dumps(data))
        self.viewer.load_trips()
        client = self.signed_in("admin")
        for _ in range(2):
            page = client.get("/?year=2025").get_data(as_text=True)
            self.assertIn("/trip/2026-01/drive", page)
            self.assertIn('<option value="2025"', page)
            self.assertNotIn("/trip/2026-01/drive", client.get("/?year=2026").get_data(as_text=True))
        # Changing display timezone uses cached UTC text, never a cached local
        # year. The folder selection cannot safely determine readable years.
        with patch.object(self.viewer, "DISPLAY_TZ", ZoneInfo("Pacific/Kiritimati")):
            self.assertIn("/trip/2026-01/drive", client.get("/?year=2026").get_data(as_text=True))

    def test_year_selection_keeps_spanning_trips_rebuilt_dates_and_global_undated(self):
        data = json.loads(self.path.read_text())
        data.update(trip_id="long", gpx_file="2026-02/long.gpx",
                    start_time="2025-12-31T23:30:00Z", end_time="2026-02-01T00:30:00Z")
        # The end-month folder can be later than January for a long recording.
        folder = self.viewer.DATA_ROOT / "2026-02"
        folder.mkdir()
        long = folder / "long.json"
        long.write_text(json.dumps(data))
        untimed = self.path.with_name("untimed.json")
        untimed.write_text(json.dumps({"start_time": None, "distance_miles": 2}))
        client = self.signed_in("admin")
        self.assertIn("/trip/2026-02/long", client.get("/?year=2025").get_data(as_text=True))
        # A rebuilt stored summary can move to a year outside the folder's
        # heuristic; its actual time remains authoritative, even on a cache hit.
        data["start_time"] = "2024-12-31T23:30:00Z"
        long.write_text(json.dumps(data))
        self.assertIn("2026-02/long.gpx", client.get("/export.csv?year=2024").get_data(as_text=True))
        for year in (2024, 2025, 2026):
            page = client.get(f"/admin/year/{year}").get_data(as_text=True)
            self.assertIn(f"/trip/2026-01/untimed?year={year}", page)
        self.assertTrue(self.viewer._may_start_in("2026-01", 2025))
        self.assertTrue(self.viewer._may_start_in("2025-07", 2025))
        self.assertFalse(self.viewer._may_start_in("2026-02", 2025))

    def test_unknown_device_navigation_loads_list_but_removed_trip_stays_targeted(self):
        data = json.loads(self.path.read_text())
        data["device_id"] = "unknown"
        self.path.write_text(json.dumps(data))
        other = self.path.with_name("other.json")
        other.write_text(json.dumps(data))
        client = self.signed_in("admin")
        with patch.object(self.viewer, "read_summary", wraps=self.viewer.read_summary) as read:
            self.assertEqual(client.get("/trip/2026-01/drive").status_code, 200)
            self.assertEqual([call.args[0] for call in read.call_args_list], [self.path, other])
        with closing(sqlite3.connect(self.db)) as conn, conn:
            self.viewer.trip_log.add_removal(conn, "2026-01/drive", "test reason", "driver")
        with patch.object(self.viewer, "load_trips", side_effect=AssertionError("global scan")):
            self.assertEqual(client.get("/trip/2026-01/drive").status_code, 200)

    def test_targeted_reads_also_evict_unrelated_vanished_cache_entries(self):
        data = json.loads(self.path.read_text()) | {"device_id": "unknown"}
        self.path.write_text(json.dumps(data))
        other = self.path.with_name("other.json")
        other.write_text(json.dumps(data))
        self.viewer.load_trips()
        self.assertIn(other, self.viewer._summary_cache)
        other.unlink()
        with patch.object(self.viewer, "_month_choices", wraps=self.viewer._month_choices) as load:
            self.assertEqual(self.signed_in("admin").get("/trip/2026-01/drive").status_code, 200)
            self.assertEqual(load.call_count, 1)
        self.assertEqual(set(self.viewer._summary_cache), {self.path})

    def test_targeted_read_checks_only_its_own_cache_entries(self):
        # Part of #706: a one-trip read used to stat every cached summary.
        other = self.path.with_name("other.json")
        other.write_text(self.path.read_text())
        self.viewer.load_trips()
        self.assertIn(other, self.viewer._summary_cache)
        other.unlink()
        with patch.object(self.viewer, "_trip_file_exists", wraps=self.viewer._trip_file_exists) as exists:
            with self.viewer._trip_read(trip_key="2026-01/drive") as (_, trips, _unreadable):
                self.assertEqual([t["trip_key"] for t in trips], ["2026-01/drive"])
        self.assertNotIn(other, [call.args[1] for call in exists.call_args_list])
        # The next full scan still clears unrelated vanished entries.
        self.viewer.load_trips()
        self.assertNotIn(other, self.viewer._summary_cache)

    def test_targeted_read_evicts_its_own_vanished_summary(self):
        self.viewer.load_trips()
        self.assertIn(self.path, self.viewer._summary_cache)
        self.path.unlink()
        self.path.with_suffix(".gpx").unlink()
        with self.viewer._trip_read(trip_key="2026-01/drive") as (_, trips, unreadable):
            self.assertEqual((trips, unreadable), ([], []))
        self.assertNotIn(self.path, self.viewer._summary_cache)

    def test_trip_missing_from_full_load_returns_not_found_without_rescanning(self):
        original = self.viewer._load_trips

        def changed(conn, *args, **kwargs):
            if kwargs.get("trip_key") is None:
                return [], []
            return original(conn, *args, **kwargs)

        with patch.object(self.viewer, "_load_trips", side_effect=changed) as load:
            response = self.signed_in("admin").get("/trip/2026-01/drive?year=2026")
        self.assertEqual(response.status_code, 404)
        self.assertNotIn("Location", response.headers)
        self.assertIn(b"This trip is no longer available", response.data)
        self.assertEqual(load.call_count, 2)


class MergeCacheTransactionTests(unittest.TestCase):
    setUp = merges.ViewerMerges.setUp
    authenticate = merges.ViewerMerges.authenticate
    trip = merges.ViewerMerges.trip
    merge = merges.ViewerMerges.merge
    merged_key = merges.ViewerMerges.merged_key

    def make_merge(self):
        first, second = self.trip("a", 0), self.trip("b", 120)
        return first, second, self.merged_key(self.merge(first, second))

    def test_unchanged_merge_uses_only_read_transaction(self):
        self.make_merge()
        statements = []
        connect = sqlite3.connect

        def traced(*args, **kwargs):
            conn = connect(*args, **kwargs)
            conn.set_trace_callback(statements.append)
            return conn

        with patch.object(self.viewer.sqlite3, "connect", side_effect=traced):
            self.assertEqual(len(self.viewer.load_trips()[0]), 1)
        self.assertIn("BEGIN", statements)
        self.assertNotIn("BEGIN IMMEDIATE", statements)
        self.assertFalse(any(sql.startswith("UPDATE trip_merges") for sql in statements))

    def test_changed_merge_restarts_snapshot_and_rechecks_under_write_lock(self):
        first, _, merged = self.make_merge()
        path = self.data / (first + ".json")
        data = json.loads(path.read_text())
        data["_received_at"] = "2026-04-15T00:00:00Z"
        path.write_text(json.dumps(data))
        modes = []
        apply = self.viewer.trip_merges.apply_merges

        def observe(conn, *args, **kwargs):
            modes.append(kwargs["refresh"])
            if not kwargs["refresh"]:
                # This state must be discarded when the snapshot restarts.
                with closing(sqlite3.connect(self.db)) as writer:
                    writer.execute("BEGIN IMMEDIATE")
                    writer.rollback()
            return apply(conn, *args, **kwargs)

        with patch.object(self.viewer.trip_merges, "apply_merges", side_effect=observe):
            trips, broken = self.viewer.load_trips()
        self.assertEqual(modes, [False, True])
        self.assertFalse(broken)
        self.assertEqual(trips[0]["trip_key"], merged)
        self.assertEqual(trips[0]["received_at"], data["_received_at"])

    def test_legacy_fingerprint_upgrades_without_recalculating_old_rules(self):
        first, second, merged = self.make_merge()
        with closing(sqlite3.connect(self.db)) as conn, conn:
            summary, stamp = conn.execute("SELECT summary, fingerprint FROM trip_merges").fetchone()
            summary = json.loads(summary) | {"distance_miles": 123.0}
            legacy = [3, *(part[:3] for part in json.loads(stamp))]
            conn.execute("UPDATE trip_merges SET summary=?, fingerprint=?", (json.dumps(summary), json.dumps(legacy)))
        with patch.object(self.viewer.trip_merges, "combined_summary", side_effect=AssertionError("rules changed")):
            self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 123.0)
            self.assertEqual(self.viewer.load_trips()[0][0]["distance_miles"], 123.0)
        with closing(sqlite3.connect(self.db)) as conn:
            self.assertEqual(conn.execute("SELECT fingerprint FROM trip_merges WHERE trip_key=?", (merged,)).fetchone()[0],
                             self.viewer.trip_merges.fingerprint(self.data, [first, second]))

    def test_merge_replacement_with_same_stamps_is_not_refreshed_and_missing_part_does_not_write(self):
        first, _, _ = self.make_merge()
        path = self.data / (first + ".gpx")
        stamp = path.stat()
        raw = path.read_bytes()
        temporary = path.with_suffix(".tmp")
        temporary.write_bytes(raw)
        os.utime(temporary, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        temporary.replace(path)
        with patch.object(self.viewer.trip_merges, "combined_summary", wraps=self.viewer.trip_merges.combined_summary) as rebuild:
            self.viewer.load_trips()
            # A merged trip's stamp has no inode, so a restore keeps it; the
            # per-process summary cache for plain trips still uses the inode.
            self.assertEqual(rebuild.call_count, 0)
        path.unlink()
        with closing(sqlite3.connect(self.db)) as writer:
            writer.execute("BEGIN IMMEDIATE")
            with ThreadPoolExecutor(max_workers=1) as pool:
                future = pool.submit(self.viewer.load_trips)
                try:
                    trips, broken = future.result(timeout=2)
                    self.assertFalse(trips)
                    self.assertEqual(len(broken), 1)
                finally:
                    writer.rollback()

    def test_two_readers_refresh_a_changed_merge_only_once(self):
        first, _, _ = self.make_merge()
        path = self.data / (first + ".json")
        data = json.loads(path.read_text()) | {"_received_at": "2026-04-15T00:00:00Z"}
        path.write_text(json.dumps(data))
        barrier = threading.Barrier(2)
        apply = self.viewer.trip_merges.apply_merges

        def synchronized(conn, *args, **kwargs):
            if not kwargs["refresh"]:
                barrier.wait(timeout=5)
            return apply(conn, *args, **kwargs)

        with patch.object(self.viewer.trip_merges, "apply_merges", side_effect=synchronized), patch.object(
                self.viewer.trip_merges, "combined_summary", wraps=self.viewer.trip_merges.combined_summary) as rebuild:
            with ThreadPoolExecutor(max_workers=2) as pool:
                results = list(pool.map(lambda _: self.viewer.load_trips(), range(2)))
            self.assertTrue(all(len(trips) == 1 and not broken for trips, broken in results))
            self.assertEqual(rebuild.call_count, 1)

    def test_refresh_rechecks_removal_and_annotations_after_releasing_read_snapshot(self):
        first, _, merged = self.make_merge()
        path = self.data / (first + ".json")
        path.write_text(json.dumps(json.loads(path.read_text()) | {"_received_at": "2026-04-15T00:00:00Z"}))
        connect = sqlite3.connect
        viewer, db = self.viewer, self.db
        injected = []

        class Connection(sqlite3.Connection):
            def execute(self, sql, *args, **kwargs):
                if sql == "BEGIN IMMEDIATE" and not injected:
                    with closing(connect(db)) as writer, writer:
                        writer.execute("BEGIN IMMEDIATE")
                        writer.execute("UPDATE trip_merges SET category='personal'")
                        viewer.trip_log.add_removal(writer, merged, "test reason", "driver")
                    injected.append(True)
                return super().execute(sql, *args, **kwargs)

        with patch.object(viewer.sqlite3, "connect", side_effect=lambda *a, **kw: connect(*a, factory=Connection, **kw)):
            trips, broken = viewer.load_trips(include_removed=True)
        self.assertEqual(injected, [True])
        self.assertFalse(broken)
        self.assertEqual(trips[0]["category"], "personal")
        self.assertEqual(trips[0]["removal"]["reason"], "test reason")

    # Part of #706: lookups and tracks read one trip, not the whole log.
    def resolve(self, key, **kwargs):
        ym, trip_id = key.split("/")
        try:
            return self.viewer.resolved_trip(ym, trip_id, **kwargs)
        except NotFound:
            return "404"

    def full_lookup(self, key, include_removed=False, allow_original=False):
        # resolved_trip's lookup as it was before #706: the full trip log.
        with closing(sqlite3.connect(self.db)) as conn:
            key = self.viewer.trip_merges.canonical_key(conn, key)
        trips, _ = self.viewer.load_trips(include_removed=include_removed)
        found = next((t for t in trips if t["trip_key"] == key or key in t.get("parts", [])), None)
        return "404" if found is None and not allow_original else found

    def test_resolved_trip_matches_a_full_log_lookup(self):
        first, second, merged = self.make_merge()
        plain, removed, damaged = self.trip("c", 3600, .01), self.trip("d", 7200, .02), self.trip("e", 10800, .03)
        (self.data / (damaged + ".json")).write_text("{broken")
        with closing(sqlite3.connect(self.db)) as conn, conn:
            self.viewer.trip_log.add_removal(conn, removed, "test reason", "driver")
        identity = ("trip_key", "ym", "id", "parts")
        cases = [(plain, {}), (merged, {}), (first, {}), (second, {}), (removed, {}),
                 (removed, {"include_removed": True}), ("2026-04/nope", {}),
                 ("2026-04/nope", {"allow_original": True}), (damaged, {}),
                 (damaged, {"allow_original": True})]
        with self.assertLogs(self.viewer.app.logger, "WARNING"):
            for key, kwargs in cases:
                with self.subTest(key=key, **kwargs):
                    expected, actual = self.full_lookup(key, **kwargs), self.resolve(key, **kwargs)
                    if isinstance(expected, dict):
                        self.assertIsInstance(actual, dict)
                        self.assertEqual({f: actual.get(f) for f in identity},
                                         {f: expected.get(f) for f in identity})
                        self.assertEqual(actual, expected)
                    else:
                        self.assertEqual(actual, expected)
        self.assertEqual(self.resolve(first)["trip_key"], merged)
        self.assertEqual(self.resolve(removed, include_removed=True)["removal"]["reason"], "test reason")
        self.assertEqual(self.resolve(removed), "404")
        self.assertEqual(self.resolve(damaged), "404")

    def test_lookup_and_track_do_not_scan_the_data_folder(self):
        _, second, merged = self.make_merge()
        plain = self.trip("c", 3600, .01)
        with patch.object(self.viewer, "_month_choices", wraps=self.viewer._month_choices) as scan:
            for key in (plain, merged, second):
                with self.subTest(key=key):
                    self.assertEqual(self.client.post(f"/trip/{key}/lookup-place",
                                                      data={"csrf_token": "test-csrf"}).status_code, 400)
                    response = self.client.get(f"/gpx/{key}")
                    self.assertEqual(response.status_code, 200)
                    response.close()
            scan.assert_not_called()
            self.viewer.load_trips()
            scan.assert_called_once()
