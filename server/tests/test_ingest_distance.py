"""Distance model tests for mileage-ingest (audit N1, N2, N8).

Stdlib only:  python -m unittest discover -s server/tests -v
(needs flask + tzdata installed, as in mileage-ingest/requirements.txt)
"""

import importlib.util
import json
import math
import os
import random
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
SERVER = HERE.parent
_DATA = tempfile.mkdtemp()
os.environ.update(INGEST_AUTH_TOKEN="test-token", INGEST_DATA_ROOT=_DATA,
                  DISPLAY_TZ="America/Los_Angeles")
_spec = importlib.util.spec_from_file_location("ingest", SERVER / "mileage-ingest" / "app.py")
ing = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ing)

from common.trip_summary import (
    ARRIVED, METERS_PER_MILE, MPS_TO_MPH, SUMMARY_VERSION, _haversine_m, distance_sides,
)

LAT0, LON0 = 37.0, -122.0
# Degrees per metre on the same 6371 km sphere the haversine uses, so a
# synthetic "900 m" measures as 900 m.
M_LAT = 180.0 / (math.pi * 6371000.0)
M_LON = M_LAT / math.cos(math.radians(LAT0))
T0 = datetime(2026, 4, 14, 14, 30, 0, tzinfo=timezone.utc)


def pt(north_m, east_m, t, speed=None, hdop=0.9, kind=None):
    return {"n": north_m, "e": east_m, "t": t, "speed": speed, "hdop": hdop, "type": kind}


def gpx(segments, version="1.0"):
    """Build a GPX document. version "1.0" mirrors the firmware's format."""
    ns = "http://www.topografix.com/GPX/1/0" if version == "1.0" else "http://www.topografix.com/GPX/1/1"
    out = [f'<?xml version="1.0"?><gpx version="{version}" xmlns="{ns}"><trk>']
    for seg in segments:
        out.append("<trkseg>")
        for p in seg:
            lat, lon = LAT0 + p["n"] * M_LAT, LON0 + p["e"] * M_LON
            s = f'<trkpt lat="{lat:.6f}" lon="{lon:.6f}">'
            if p["t"] is not None:
                s += f"<time>{(T0 + timedelta(seconds=p['t'])).strftime('%Y-%m-%dT%H:%M:%SZ')}</time>"
            if p["speed"] is not None:
                s += f"<speed>{p['speed']:.2f}</speed>"
            if p["type"] is not None:
                s += f"<type>{p['type']}</type>"
            if p["hdop"] is not None:
                s += f"<hdop>{p['hdop']:.1f}</hdop>"
            out.append(s + "</trkpt>")
        out.append("</trkseg>")
    out.append("</trk></gpx>")
    return "".join(out).encode()


def summary(segments):
    return ing.summarize(ing.parse_gpx(gpx(segments)))


def meters(s):
    return s["distance_miles"] * METERS_PER_MILE


def drive(n0, t0, seconds, mps):
    """Straight north at mps, one fix per second, starting after (n0, t0)."""
    return [pt(n0 + mps * (i + 1), 0, t0 + i + 1, mps) for i in range(seconds)]


def parked(n, t0, seconds, wander=0.3, seed=1):
    """Stationary fixes with a random-walk wander (m per fix), speed 0."""
    rnd = random.Random(seed)
    x = y = 0.0
    out = []
    for i in range(seconds):
        x += rnd.gauss(0, wander)
        y += rnd.gauss(0, wander)
        out.append(pt(n + y, x, t0 + i + 1, 0.0))
    return out


class DistanceModel(unittest.TestCase):
    def test_sample_gpx_unchanged(self):
        s = ing.summarize(ing.parse_gpx((SERVER / "sample.gpx").read_bytes()))
        self.assertEqual(s["distance_miles"], 0.295)
        self.assertEqual(s["num_points"], 4)
        self.assertEqual(s["summary_version"], SUMMARY_VERSION)

    def test_parked_jitter_adds_nothing(self):  # N1
        s = summary([[pt(0, 0, 0, 0.0)] + parked(0, 0, 180)])
        self.assertEqual(meters(s), 0.0)

    def test_drive_stop_drive(self):  # N1: red light mid-trip
        a = [pt(0, 0, 0, 15.0)] + drive(0, 0, 60, 15.0)          # 900 m
        light = parked(900, 60, 60)                               # 60 s at a light
        b = drive(900, 120, 60, 15.0)                             # 900 m more
        s = summary([a + light + b])
        # Both drives, plus the step into and out of the light (|wander| small).
        self.assertAlmostEqual(meters(s), 1800, delta=8)

    def test_end_of_trip_cooldown_trimmed(self):  # N1 + N8
        a = [pt(0, 0, 0, 15.0)] + drive(0, 0, 60, 15.0)
        cooldown = parked(900, 60, 181)
        s = summary([a + cooldown])
        self.assertAlmostEqual(meters(s), 900, delta=4)
        self.assertEqual(s["end_time"], (T0 + timedelta(seconds=60)).isoformat())
        self.assertEqual(s["recorded_until"], (T0 + timedelta(seconds=241)).isoformat())
        self.assertEqual(s["duration_seconds"], 60)
        self.assertAlmostEqual(s["avg_speed_mph"], 15 * MPS_TO_MPH, delta=0.2)

    def test_tunnel_gap_is_bridged(self):  # N2
        a = [pt(0, 0, 0, 25.0)] + drive(0, 0, 40, 25.0)          # 0..1000 m
        # 40 s in a tunnel at 25 m/s: no fixes, firmware starts a new trkseg
        b = [pt(2000 + 25 * i, 0, 80 + i, 25.0) for i in range(41)]  # 2000..3000 m
        s = summary([a, b])
        self.assertAlmostEqual(meters(s), 3000, delta=3)

    def test_gap_while_parked_adds_nothing(self):  # N2: garage, GPS lost
        a = [pt(0, 0, 0, 0.0), pt(0.5, 0, 1, 0.0)]
        b = [pt(4, 3, 600, 0.0), pt(4.2, 3, 601, 0.0)]           # reacquired 5 m off
        self.assertEqual(meters(summary([a, b])), 0.0)

    def test_implausible_gap_jump_not_counted(self):  # N2 guard
        a = [pt(0, 0, 0, 20.0), pt(20, 0, 1, 20.0)]
        b = [pt(5020, 0, 6, 20.0), pt(5040, 0, 7, 20.0)]         # 5 km in 5 s
        self.assertAlmostEqual(meters(summary([a, b])), 40, delta=1)

    def test_gap_without_timestamps_not_bridged(self):  # N2 guard
        a = [pt(0, 0, None, 20.0), pt(20, 0, None, 20.0)]
        b = [pt(1020, 0, None, 20.0), pt(1040, 0, None, 20.0)]
        self.assertAlmostEqual(meters(summary([a, b])), 40, delta=1)

    def test_single_glitch_fix_not_counted(self):  # plausibility
        seg = [pt(0, 0, 0, 15.0)] + drive(0, 0, 20, 15.0)
        seg[10] = pt(seg[10]["n"], 1500, seg[10]["t"], 15.0)      # 1.5 km sideways
        s = summary([seg])
        self.assertLess(meters(s), 300 + 1)                       # never the 3 km loop
        self.assertGreater(meters(s), 300 - 31)                   # loses ~2 steps at most

    def test_high_hdop_fix_skipped(self):  # N1: multipath
        seg = [pt(0, 0, 0, 15.0)] + drive(0, 0, 20, 15.0)
        seg[10] = pt(seg[10]["n"], 200, seg[10]["t"], 15.0, hdop=12.0)  # 200 m off, bad
        self.assertAlmostEqual(meters(summary([seg])), 300, delta=1)

    def test_no_device_speed_falls_back_to_distance_over_time(self):
        # Third-party GPX without <speed>: distance/time is the only signal,
        # and independent ~0.3 m scatter exceeds 2 mph on ~11% of 1 s steps.
        # So the fallback removes most jitter, not all of it; firmware files
        # carry Doppler speed and aren't affected (test_parked_jitter...).
        moving = [pt(15 * i, 0, i, None) for i in range(61)]     # 900 m
        rnd = random.Random(2)
        still = [pt(900 + rnd.gauss(0, 0.3), rnd.gauss(0, 0.3), 61 + i, None) for i in range(120)]
        unfiltered = sum(_haversine_m(LAT0 + a["n"] * M_LAT, LON0 + a["e"] * M_LON,
                                     LAT0 + b["n"] * M_LAT, LON0 + b["e"] * M_LON)
                         for a, b in zip(still, still[1:], strict=False))
        excess = meters(summary([moving + still])) - 900
        self.assertGreaterEqual(excess, -2)
        self.assertLess(excess, unfiltered * 0.35, f"{excess:.1f} m of {unfiltered:.1f} m jitter kept")

    def test_zero_second_trip_has_zero_duration(self):  # audit Low item
        s = summary([[pt(0, 0, 0, 5.0), pt(1, 0, 0, 5.0)]])
        self.assertEqual(s["duration_seconds"], 0)

    def test_partial_timing_retains_distance_without_claiming_trip_bounds(self):
        for missing in ({0, 1}, {2}, {4}):
            with self.subTest(missing=missing):
                points = [pt(i * 15, 0, None if i in missing else i, 15) for i in range(5)]
                s = summary([points])
                self.assertAlmostEqual(meters(s), 60, delta=1)
                self.assertEqual(s["timing_status"], "partial")
                for field in ("start_time", "end_time", "duration_seconds", "avg_speed_mph"):
                    self.assertIsNone(s[field], field)
                observed = [i for i in range(5) if i not in missing]
                self.assertEqual(s["timed_from"], (T0 + timedelta(seconds=min(observed))).isoformat())
                self.assertEqual(s["recorded_until"], (T0 + timedelta(seconds=max(observed))).isoformat())

    def test_complete_and_untimed_timing_are_distinct(self):
        timed = summary([[pt(0, 0, 0, 15), pt(15, 0, 1, 15)]])
        self.assertEqual(timed["timing_status"], "complete")
        self.assertEqual(timed["duration_seconds"], 1)
        self.assertAlmostEqual(timed["avg_speed_mph"], 15 * MPS_TO_MPH, delta=.2)
        untimed = summary([[pt(0, 0, None, 15), pt(15, 0, None, 15)]])
        self.assertEqual(untimed["timing_status"], "untimed")
        self.assertIsNone(untimed["timed_from"])
        self.assertIsNone(untimed["recorded_until"])
        self.assertIsNone(untimed["duration_seconds"])
        self.assertIsNone(untimed["avg_speed_mph"])
        self.assertAlmostEqual(meters(untimed), 15, delta=1)

    def test_gpx_11_with_garmin_extension_still_read(self):
        doc = (SERVER / "sample.gpx").read_bytes()
        self.assertIn(b"gpxtpx:speed", doc)
        s = ing.summarize(ing.parse_gpx(doc))
        self.assertGreater(s["max_speed_mph"], 23)


class UnseenLeg(unittest.TestCase):
    """#923: 900 m, a 10 s stop, a 300 m leg GPS missed, then parked fixes."""

    def track(self, kind=ARRIVED, marked=4, leg_m=300, leg_s=20, parked_fixes=30, **changes):
        first = [pt(0, 0, 0, 15.0)] + drive(0, 0, 60, 15.0) + [pt(900, 0, 61 + i, 0.0) for i in range(10)]
        second = [pt(900 + leg_m, 0, 71 + leg_s + i, 0.0) for i in range(parked_fixes)]
        second[marked] |= {"type": kind, **changes}
        return [first, second]

    def test_marked_leg_counts_and_unmarked_does_not(self):
        self.assertAlmostEqual(meters(summary(self.track())), 1200, delta=1)
        for kind in (None, "", "Arrived", "stop"):  # only the firmware's exact mark
            with self.subTest(kind=kind):
                self.assertAlmostEqual(meters(summary(self.track(kind))), 900, delta=1)

    def test_leg_counts_with_or_without_a_track_break(self):
        a, b = self.track()
        self.assertAlmostEqual(meters(summary([a + b])), 1200, delta=1)

    def test_trip_ends_at_the_arrival(self):
        s = summary(self.track())
        self.assertEqual(s["end_time"], (T0 + timedelta(seconds=95)).isoformat())
        self.assertEqual(s["duration_seconds"], 95)
        self.assertAlmostEqual(s["avg_speed_mph"], 1200 / 95 * MPS_TO_MPH, delta=0.2)
        self.assertAlmostEqual(s["max_speed_mph"], 15 * MPS_TO_MPH, delta=0.2)
        unmarked = summary(self.track(None))
        self.assertEqual(unmarked["duration_seconds"], 60)

    def test_mark_on_a_skipped_fix_moves_to_the_next(self):
        self.assertAlmostEqual(meters(summary(self.track(hdop=9.9))), 1200, delta=1)

    def test_implausible_or_untimed_leg_is_not_counted(self):
        self.assertAlmostEqual(meters(summary(self.track(leg_m=9000))), 900, delta=1)
        self.assertAlmostEqual(meters(summary(self.track(t=None))), 900, delta=1)

    def test_mark_on_the_drive_off_counts_the_leg_once(self):
        # A brief stop at 1200 m, then driving on: the mark is on the first moving fix.
        a, b = self.track(None, parked_fixes=5)
        on = drive(1200, 95, 20, 15.0)
        on[0] |= {"type": ARRIVED}
        self.assertAlmostEqual(meters(summary([a, b + on])), 1500, delta=1)

    def test_repeated_stop_keeps_both_ways_of_a_return_trip(self):
        # The car turns back after a brief stop: the firmware repeats that stop's last fix
        # with the mark. 900 m, 300 m out, then 260 m back.
        a, b = self.track(None, marked=0, parked_fixes=3)
        back = [pt(1200 - 245 - 5 * i, 0, 114 + i, 5.0) for i in range(4)]
        self.assertAlmostEqual(meters(summary([a, b + [b[-1] | {"type": ARRIVED}], back])), 1460, delta=1)

    def test_a_mark_never_lowers_the_miles(self):
        # A mark straight on the way back would otherwise replace 245 m with 55 m.
        a, b = self.track(None, marked=0, parked_fixes=3)
        back = [pt(1200 - 245 - 5 * i, 0, 114 + i, 5.0) for i in range(4)]
        plain = meters(summary([a, b, back]))
        for changes in ({}, {"t": None}):
            marked = [back[0] | {"type": ARRIVED} | changes] + back[1:]
            self.assertGreaterEqual(meters(summary([a, b + marked])), plain - 0.2)

    def test_another_jump_does_not_make_the_leg_implausible(self):
        # A 150 m leg, then a stray stopped fix 160 m away one second before the mark.
        a, b = self.track(leg_m=150)
        b[3] = pt(1210, 0, 94, 0.0)
        self.assertAlmostEqual(meters(summary([a, b])), 1050, delta=1)
        # Two missed legs with a brief stop between them, the second longer and faster.
        a, b = self.track(None, marked=0, leg_m=400, leg_s=40, parked_fixes=4)
        c = [pt(1750, 0, 128, 0.0, kind=ARRIVED)]
        self.assertAlmostEqual(meters(summary([a, b, c])), 1750, delta=1)
        # The last counted fix has no time, but the stopped ones after it do.
        a, b = self.track()
        a[60] |= {"t": None}
        self.assertAlmostEqual(meters(summary([a, b])), 1200, delta=1)

    def test_mark_on_the_first_point_adds_nothing(self):
        self.assertEqual(meters(summary([[pt(0, 0, 0, 0.0, kind=ARRIVED), pt(1, 0, 1, 0.0)]])), 0)

    def test_year_split_uses_the_same_leg(self):
        parsed = ing.parse_gpx(gpx(self.track()))
        total = meters(ing.summarize(parsed))
        for second in (30, 65, 75, 80, 94, 200):
            before, after = distance_sides(parsed, T0 + timedelta(seconds=second))
            self.assertAlmostEqual(before + after, total, delta=1)
        before, after = distance_sides(parsed, T0 + timedelta(seconds=80.5))  # halfway
        self.assertAlmostEqual(after, 150, delta=1)

    def test_year_split_leaves_the_wait_out_of_the_leg(self):
        # Midnight falls while the car is stopped: the whole leg is after it.
        before, after = distance_sides(ing.parse_gpx(gpx(self.track())), T0 + timedelta(seconds=69))
        self.assertAlmostEqual(before, 900, delta=1)
        self.assertAlmostEqual(after, 300, delta=1)
        # Midnight falls after it arrived, while the tracker waits for accurate fixes.
        track = self.track(marked=150, parked_fixes=160)
        before, after = distance_sides(ing.parse_gpx(gpx(track)), T0 + timedelta(seconds=120))
        self.assertAlmostEqual(before, 1200, delta=1)
        self.assertEqual(after, 0)


class UploadEndToEnd(unittest.TestCase):
    def test_firmware_style_trip(self):
        a = [pt(0, 0, 0, 15.0)] + drive(0, 0, 60, 15.0)
        body = gpx([a + parked(900, 60, 181)])
        c = ing.app.test_client()
        r = c.post("/upload", data=body, headers={"Authorization": "Bearer test-token"})
        self.assertEqual(r.status_code, 200, r.get_json())
        stored = Path(_DATA) / r.get_json()["stored_as"]
        rec = json.loads(stored.with_suffix(".json").read_text())
        # No X-Trip-Id, like the firmware: the id is the UTC start time,
        # and the summary, the response and the file name all agree (#11).
        self.assertEqual(stored.stem, "2026-04-14T14-30-00Z")
        self.assertEqual(rec["trip_id"], stored.stem)
        self.assertEqual(r.get_json()["trip_id"], stored.stem)
        self.assertAlmostEqual(rec["distance_miles"] * METERS_PER_MILE, 900, delta=4)
        self.assertEqual(rec["summary_version"], SUMMARY_VERSION)
        self.assertEqual(rec["duration_seconds"], 60)


if __name__ == "__main__":
    unittest.main()
