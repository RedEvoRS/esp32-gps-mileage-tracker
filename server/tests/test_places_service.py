"""The nearby places service: map squares, saved data, downloads and its HTTP API."""

from http.server import ThreadingHTTPServer
import importlib.util
import json
from pathlib import Path
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen

SERVER = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("places_service_test", SERVER / "mileage-places/places.py")
places = importlib.util.module_from_spec(spec)
spec.loader.exec_module(places)
HAS_DUCKDB = importlib.util.find_spec("duckdb") is not None

NUDGE = 1e-4    # about 11 m past the edge of a square
CATALOG = {"release": "2026-01-01.0", "checked_at": 0, "files": {}}


def item(name, latitude, longitude, kind="place", address="100 Example St"):
    return {"kind": kind, "name": name, "address": address, "latitude": latitude, "longitude": longitude}


class SquareTests(unittest.TestCase):
    def test_a_stop_near_an_edge_uses_its_neighbours(self):
        self.assertEqual(places.cells_around(10.01, 20.01), [(1000, 500)])
        self.assertEqual(places.cells_around(10 + NUDGE, 20.01), [(1000, 499), (1000, 500)])
        self.assertEqual(len(places.cells_around(10 + NUDGE, 20 + NUDGE)), 4)
        # Every point in range falls in a chosen square, all around the stop.
        for latitude, longitude in ((10 + NUDGE, 20 + NUDGE), (64.02 - NUDGE, -150 - NUDGE), (NUDGE - 34, 18.4)):
            chosen = places.cells_around(latitude, longitude)
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    lat = latitude + dy * 0.0035
                    lon = longitude + dx * 0.0035
                    if places.distance_m(latitude, longitude, lat, lon) <= places.RADIUS_M:
                        self.assertIn(places.cell_of(lat, lon), chosen)

    def test_boxes_do_not_span_the_world_at_the_180th_meridian(self):
        cells = places.cells_around(10.01, 180 - NUDGE)
        self.assertEqual({x for x, _ in cells}, {8999, -9000})
        for west, _, east, _ in places.boxes(cells):
            self.assertLess(east - west, 0.1)
        self.assertAlmostEqual(places.distance_m(0, 179.9995, 0, -179.9995), 111.32, places=1)

    def test_a_box_covers_all_its_squares(self):
        (west, south, east, north), = places.boxes(places.cells_around(10 + NUDGE, 20 + NUDGE))
        self.assertAlmostEqual(west, 19.98)
        self.assertAlmostEqual(south, 9.98)
        self.assertAlmostEqual(east, 20.02)
        self.assertAlmostEqual(north, 10.02)


class ServiceBase(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.store = places.Store(self.root / "places.db")
        self.calls = []
        self.rows = []
        self.release = threading.Event()
        self.release.set()
        self.started = threading.Event()

    def fetch(self, host, catalog, areas):
        self.calls.append((host, catalog, areas))
        self.started.set()
        self.release.wait(5)
        if isinstance(self.rows, Exception):
            raise self.rows
        return {"catalog": CATALOG, "rows": self.rows}

    def lookup(self, host="amazon"):
        return places.Lookup(host, self.store, self.fetch)

    def settle(self, lookup, latitude, longitude, download=True):
        for _ in range(500):
            answer = lookup.answer(latitude, longitude, download)
            if answer["state"] != "downloading":
                return answer
            time.sleep(0.01)
        self.fail("never finished")


class LookupTests(ServiceBase):
    def test_nothing_is_downloaded_without_permission(self):
        self.assertEqual(self.lookup().answer(10.01, 20.01, False), {"state": "missing"})
        self.assertEqual(self.lookup("none").answer(10.01, 20.01, True), {"state": "missing"})
        self.assertEqual(self.calls, [])

    def test_downloads_once_then_answers_from_saved_squares(self):
        self.rows = [item("Far Shop", 10.013, 20.01), item("Near Shop", 10.0101, 20.01),
                     item("near shop", 10.0102, 20.01), item("Too far", 10.0145, 20.01),
                     item("", 10.0103, 20.01, "address", "102 Example St"),
                     item("", 10.0109, 20.01, "address", "110 Example St")]
        lookup = self.lookup()
        answer = self.settle(lookup, 10.01, 20.01)
        self.assertEqual([p["name"] for p in answer["places"]], ["Near Shop", "Far Shop"])
        self.assertEqual(answer["places"][0]["meters"], 11)
        self.assertEqual(answer["address"], {"address": "102 Example St", "meters": 33})
        # Another stop in the same square, with downloads not allowed.
        self.assertEqual(lookup.answer(10.012, 20.01, False)["state"], "ready")
        self.assertEqual(len(self.calls), 1)

    def test_only_the_square_is_passed_on_never_the_stop(self):
        self.settle(self.lookup(), 10.01 + NUDGE / 3, 20.01 + NUDGE / 3)
        host, _, areas = self.calls[0]
        self.assertEqual(host, "amazon")
        self.assertEqual([[round(v, 6) for v in a] for a in areas], [[20.0, 10.0, 20.02, 10.02]])

    def test_edge_downloads_only_the_missing_neighbour(self):
        lookup = self.lookup()
        self.rows = [item("This side", 10.0005, 20.01)]
        self.settle(lookup, 10.01, 20.01)
        self.rows = [item("Other side", 9.9995, 20.01), item("Not asked for", 10.0006, 20.01)]
        answer = self.settle(lookup, 10 + NUDGE, 20.01)
        self.assertEqual({p["name"] for p in answer["places"]}, {"This side", "Other side"})
        self.assertEqual([round(v, 6) for v in self.calls[1][2][0]], [20.0, 9.98, 20.02, 10.0])

    def test_empty_area_is_an_answer_and_failure_is_not(self):
        self.assertEqual(self.settle(self.lookup(), 10.01, 20.01), {"state": "ready", "places": [], "address": None})
        lookup = self.lookup()
        self.rows = places.FetchError("timed out")
        with self.assertLogs(places.LOG, "WARNING") as logs:
            self.assertEqual(self.settle(lookup, 30.01, 20.01), {"state": "failed"})
        self.assertNotRegex("".join(logs.output), r"30\.|20\.0")
        # Not hammered, not remembered as "nothing here", and tried again later.
        self.assertEqual(lookup.answer(30.01, 20.01, True), {"state": "failed"})
        self.assertEqual(lookup.answer(30.01, 20.01, False), {"state": "missing"})
        self.assertEqual(len(self.calls), 2)
        self.rows = [item("Back again", 30.01, 20.01)]
        with patch.object(places, "FAILURE_PAUSE", 0):
            self.assertEqual(self.settle(lookup, 30.01, 20.01)["places"][0]["name"], "Back again")

    def test_one_download_at_a_time(self):
        self.release.clear()
        lookup = self.lookup()
        for latitude in (10.01, 30.01, 10.01):
            self.assertEqual(lookup.answer(latitude, 20.01, True), {"state": "downloading"})
            self.assertTrue(self.started.wait(5))
        self.assertEqual(len(self.calls), 1)
        self.release.set()
        self.assertEqual(self.settle(lookup, 30.01, 20.01)["state"], "ready")
        self.assertEqual(self.settle(lookup, 10.01, 20.01)["state"], "ready")
        self.assertEqual(len(self.calls), 2)

    def test_old_squares_are_refreshed_only_when_a_download_is_allowed(self):
        lookup = self.lookup()
        self.rows = [item("Old Shop", 10.01, 20.01)]
        self.settle(lookup, 10.01, 20.01)
        with patch.object(places, "SQUARE_MAX_AGE", 0):
            self.assertEqual(lookup.answer(10.01, 20.01, False)["places"][0]["name"], "Old Shop")
            self.assertEqual(len(self.calls), 1)
            self.rows = places.FetchError("timed out")
            with self.assertLogs(places.LOG, "WARNING"):
                self.assertEqual(self.settle(lookup, 10.01, 20.01)["places"][0]["name"], "Old Shop")
            self.assertEqual(len(self.calls), 2)

    def test_saved_squares_have_a_size_limit(self):
        lookup = self.lookup()
        with patch.object(places, "MAX_ITEMS", 5):
            for latitude in (10.01, 11.01, 12.01):
                self.rows = [item(f"Shop {i}", latitude, 20.01) for i in range(3)]
                self.settle(lookup, latitude, 20.01)
        states = [lookup.answer(latitude, 20.01, False)["state"] for latitude in (10.01, 11.01, 12.01)]
        self.assertEqual(states, ["missing", "missing", "ready"])


class HttpTests(ServiceBase):
    def setUp(self):
        super().setUp()
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), places.handler(self.lookup("microsoft"), "v0.01"))
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.server.server_port}"

    def post(self, body):
        raw = body if isinstance(body, bytes) else json.dumps(body).encode()
        try:
            with urlopen(Request(self.url + "/nearby", data=raw), timeout=5) as response:
                return response.status, json.load(response)
        except HTTPError as exc:
            with exc:
                return exc.code, json.load(exc)

    def test_health_and_lookup(self):
        with urlopen(self.url + "/health", timeout=5) as response:
            self.assertEqual(json.load(response), {"service": "mileage-places", "status": "ok",
                                                   "version": "v0.01", "host": "microsoft"})
        self.assertEqual(self.post({"host": "microsoft", "latitude": 10, "longitude": 20.01, "download": False}),
                         (200, {"state": "missing"}))

    def test_bad_requests(self):
        good = {"host": "microsoft", "latitude": 10.0, "longitude": 20.0, "download": True}
        for body in (b"", b"[]", b"x" * 2000, {**good, "latitude": "10"}, {**good, "latitude": 91},
                     {**good, "longitude": 181}, {**good, "download": 1}, {"host": "microsoft", "latitude": 1},
                     b'{"host": "microsoft", "latitude": NaN, "longitude": 1, "download": true}'):
            with self.subTest(body=body):
                self.assertEqual(self.post(body)[0], 400)
        self.assertEqual(self.calls, [])

    def test_never_uses_a_host_the_viewer_does_not_name(self):
        good = {"latitude": 10.0, "longitude": 20.0, "download": True}
        self.assertEqual(self.post(good)[0], 400)
        self.assertEqual(self.post({**good, "host": "amazon"})[0], 409)
        self.assertEqual(self.calls, [])

    def test_settings(self):
        self.assertEqual([places.setting(e) for e in ({}, {"NEARBY_PLACES": ""}, {"NEARBY_PLACES": "amazon"})],
                         ["none", "none", "amazon"])
        with self.assertRaises(ValueError):
            places.setting({"NEARBY_PLACES": "https://example.com"})


class ListingTests(unittest.TestCase):
    def listing(self, host, answers):
        asked = []

        class Reply:
            def __init__(self, body):
                self.body = body

            def __enter__(self):
                return self

            def __exit__(self, *args):
                pass

            def read(self, _limit):
                return self.body.encode()

        class Opener:
            def open(self, url, timeout):
                asked.append(url)
                return Reply(answers.pop(0))

        with patch.object(places, "build_opener", return_value=Opener()):
            return places.newest_release(host), asked

    def test_newest_complete_release_on_each_host(self):
        for host, root in (("amazon", "release/"), ("microsoft", "")):
            with self.subTest(host=host):
                folders = "".join(f"<Prefix>{root}{r}/</Prefix>" for r in ("2026-02-01.0", "2026-10-01.0", "2026-10-01.1", "notes"))
                files = [f"<Key>{root}2026-10-01.{n}/{theme}part-0.parquet</Key>"
                         for n in (1, 0) for theme in places.THEMES.values()]
                (release, found), asked = self.listing(host, [folders, files[0], "", files[2], files[3]])
                # The newest one is still being uploaded, so the one before it is used.
                self.assertEqual(release, "2026-10-01.0")
                self.assertEqual(found["place"], ["2026-10-01.0/theme=places/type=place/part-0.parquet"])
                self.assertTrue(all(url.startswith(places.HOSTS[host]) for url in asked))

    def test_unusable_listings(self):
        for answers in (["<Prefix>release/latest/</Prefix>"], ["<IsTruncated>true</IsTruncated>"],
                        ["<NextMarker>more</NextMarker>"]):
            with self.subTest(answers=answers), self.assertRaises(places.FetchError):
                self.listing("amazon", answers)


class RecordTests(unittest.TestCase):
    def test_labels(self):
        place = places.record("place", ("Placeholder  Diner\n", "100 Example St", "Sampletown", "US-AZ", "86000-1234",
                                        "US", 1.0, 2.0))
        self.assertEqual((place["name"], place["address"]),
                         ("Placeholder Diner", "100 Example St, Sampletown, AZ 86000"))
        address = places.record("address", ("102", "EXAMPLE Street NW", "B", "SAMPLETOWN", "AZ", "86000", "US", 1.0, 2.0))
        self.assertEqual(address["address"], "102 Example Street NW B, Sampletown, AZ 86000")
        abroad = places.record("place", ("Shop", None, "Exampleville", "ON", "A1A 1A1", "CA", 1.0, 2.0))
        self.assertEqual(abroad["address"], "Exampleville, ON, A1A 1A1, CA")
        self.assertIsNone(places.record("place", ("\x00", None, None, None, None, None, 1.0, 2.0)))


@unittest.skipUnless(HAS_DUCKDB, "needs duckdb (mileage-places/requirements.txt)")
class MapFileTests(ServiceBase):
    """The real reader and its child process, against small made-up map files."""

    def setUp(self):
        super().setUp()
        import duckdb

        self.host_root = (self.root / "host").as_posix() + "/"
        conn = duckdb.connect()
        self.files = {}
        for kind, theme in places.THEMES.items():
            self.files[kind] = []
            for number, west in enumerate((20, 120)):
                folder = self.root / "host/release/2026-01-01.0" / theme
                folder.mkdir(parents=True, exist_ok=True)
                name = f"part-{number}.parquet"
                self.files[kind].append(f"2026-01-01.0/{theme}{name}")
                conn.execute(self.sql(kind, west) + f" TO '{(folder / name).as_posix()}' (FORMAT parquet)")
        conn.close()
        for target, value in (("HOSTS", {"amazon": self.host_root}),
                              ("newest_release", lambda host: ("2026-01-01.0", self.files))):
            patcher = patch.object(places, target, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    @staticmethod
    def sql(kind, west):
        point = "{'xmin': x, 'xmax': x, 'ymin': y, 'ymax': y}::STRUCT(xmin FLOAT, xmax FLOAT, ymin FLOAT, ymax FLOAT)"
        if kind == "place":
            return f"""COPY (SELECT {{'primary': name}} AS names, confidence, operating_status,
                [{{'freeform': '100 Example St', 'locality': 'Sampletown', 'region': 'AZ',
                  'postcode': '86000', 'country': 'US'}}] AS addresses, {point} AS bbox
                FROM (VALUES ('Good Shop', 0.9, 'open', {west}.01, 10.01), ('No status', 0.9, NULL, {west}.011, 10.01),
                             ('Doubtful', 0.2, 'open', {west}.01, 10.01), ('Gone', 0.9, 'permanently_closed', {west}.01, 10.01),
                             (NULL, 0.9, 'open', {west}.01, 10.01), ('Elsewhere', 0.9, 'open', {west}.5, 10.5))
                     t(name, confidence, operating_status, x, y))"""
        return f"""COPY (SELECT number, 'EXAMPLE Street' AS street, NULL::VARCHAR AS unit, '86000' AS postcode,
            NULL::VARCHAR AS postal_city, levels AS address_levels,
            'US' AS country, {point} AS bbox
            FROM (VALUES ('102', {west}.0101, 10.01, [{{'value': 'AZ'}}, {{'value': 'Sampletown'}}]),
                         ('104', {west}.0102, 10.01, [{{'value': 'AZ'}}]),
                         (NULL, {west}.01, 10.01, [{{'value': 'AZ'}}])) t(number, x, y, levels))"""

    def test_reads_only_wanted_records_from_the_right_file(self):
        result = places.fetch("amazon", None, [[20.0, 10.0, 20.02, 10.02]])
        self.assertEqual({r["name"] for r in result["rows"]}, {"Good Shop", "No status", ""})
        self.assertEqual([r["address"] for r in result["rows"] if r["kind"] == "address"],
                         ["102 Example Street, Sampletown, AZ 86000", "104 Example Street, AZ 86000"])
        self.assertEqual(result["catalog"]["release"], "2026-01-01.0")
        # With the file index saved, a file for another region isn't opened at all.
        for kind in places.THEMES:
            (self.root / "host/release" / self.files[kind][1]).unlink()
        with patch.object(places, "newest_release", side_effect=AssertionError("listed again")):
            again = places.fetch("amazon", result["catalog"], [[20.0, 10.0, 20.02, 10.02]])
        self.assertEqual(again["rows"], result["rows"])
        self.assertEqual(places.fetch("amazon", result["catalog"], [[50.0, 50.0, 50.02, 50.02]])["rows"], [])

    def test_reader_refuses_every_other_location(self):
        import duckdb

        outside = self.root / "outside.csv"
        outside.write_text("a\n1\n", encoding="utf-8")
        conn = places.connect("amazon")
        with self.assertRaises(duckdb.Error):
            conn.execute(f"SELECT * FROM read_csv('{outside.as_posix()}')")
        with self.assertRaises(duckdb.Error):
            conn.execute("SET enable_external_access = true")
        with self.assertRaises(duckdb.Error):
            conn.execute("INSTALL spatial")

    def test_child_process_reports_failures_and_is_killed_at_the_deadline(self):
        with self.assertRaises(places.FetchError) as caught:
            places.run_fetch("nowhere", None, [])
        self.assertEqual(str(caught.exception), "KeyError")
        with patch.object(places, "FETCH_TIMEOUT", 0), self.assertRaises(places.FetchError) as caught:
            places.run_fetch("nowhere", None, [])
        self.assertEqual(str(caught.exception), "timed out")
