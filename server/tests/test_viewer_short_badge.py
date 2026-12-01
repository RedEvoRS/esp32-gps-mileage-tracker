"""Display-only "Short" badge for trips under SHORT_TRIP_MILES."""

import html
import json
import re
import unittest
from datetime import datetime, timedelta

from test_viewer_years import YearTestBase

BADGE_RE = re.compile(
    r'<span class="tag other short-trip" title="([^"]*)">Short</span>'
)


class ShortTripBadgeTests(YearTestBase):
    def body_of(self, page):
        return page.split("<body>", 1)[1]

    def row_for(self, page, key):
        pattern = (
            r'<tr class="trip-row">.*?href="/trip/'
            + re.escape(key)
            + r'(?:\?[^"]*)?".*?</tr>'
        )
        match = re.search(pattern, page, re.S)
        self.assertIsNotNone(match, f"Missing trip row for {key}")
        return match.group()

    def write_timed_trip(self, name, start, lon_steps, ym=None, device="device-a", step_seconds=10):
        """Write a trip whose GPX and summary agree on counted distance."""
        ym = ym or start[:7]
        folder = self.data / ym
        folder.mkdir(exist_ok=True)
        begin = datetime.fromisoformat(start.replace("Z", "+00:00"))
        deg_per_step = 0.00015
        points = "".join(
            f'<trkpt lat="0" lon="{step * deg_per_step:.6f}"><time>'
            f'{(begin + timedelta(seconds=i * step_seconds)).isoformat()}'
            f"</time><speed>10</speed><hdop>1</hdop></trkpt>"
            for i, step in enumerate(lon_steps)
        )
        gpx = "<gpx><trk><trkseg>" + points + "</trkseg></trk></gpx>"
        (folder / f"{name}.gpx").write_text(gpx, encoding="utf-8")
        raw = self.viewer.trip_merges.summarize(
            self.viewer.trip_merges.parse_gpx(gpx.encode("utf-8"))
        )
        summary = {
            **{k: v for k, v in raw.items() if not k.startswith("_")},
            "trip_id": name,
            "device_id": device,
            "gpx_file": f"{ym}/{name}.gpx",
        }
        (folder / f"{name}.json").write_text(json.dumps(summary), encoding="utf-8")
        return f"{ym}/{name}", summary["distance_miles"]

    def test_threshold_constant_and_helper_boundaries(self):
        self.assertEqual(self.viewer.SHORT_TRIP_MILES, 0.1)
        self.assertTrue(self.viewer.is_short_trip({"distance_miles": 0}))
        self.assertTrue(self.viewer.is_short_trip({"distance_miles": 0.0}))
        self.assertTrue(self.viewer.is_short_trip({"distance_miles": 0.0999}))
        self.assertFalse(self.viewer.is_short_trip({"distance_miles": 0.1}))
        self.assertFalse(self.viewer.is_short_trip({"distance_miles": 0.1001}))

        for unknown in (
            {},
            {"distance_miles": None},
            {"distance_miles": ""},
            {"distance_miles": "0.05"},
            {"distance_miles": float("nan")},
            {"distance_miles": float("inf")},
            {"distance_miles": float("-inf")},
            {"distance_miles": True},
            {"distance_miles": False},
            {"distance_miles": -0.05},
            {"distance_miles": 0.05, "problem": "the file is missing"},
            {"distance_miles": 0.05, "folder": True},
        ):
            with self.subTest(trip=unknown):
                self.assertFalse(self.viewer.is_short_trip(unknown))

    def test_rendered_at_boundary_on_list_and_trip_page(self):
        under = self.add_trip("under", "2026-04-01T12:00:00Z", miles=0.0999)
        at_limit = self.add_trip("at_limit", "2026-04-02T12:00:00Z", miles=0.1)

        for client in (self.admin, self.editor):
            listing = client.get("/").get_data(as_text=True)
            under_row = self.row_for(listing, under)
            limit_row = self.row_for(listing, at_limit)

            match = BADGE_RE.search(under_row)
            self.assertIsNotNone(match)
            self.assertEqual(html.unescape(match.group(1)), self.viewer.SHORT_TRIP_TITLE)
            self.assertNotIn("short-trip", limit_row)

            under_page = client.get(f"/trip/{under}").get_data(as_text=True)
            page_match = BADGE_RE.search(under_page)
            self.assertIsNotNone(page_match)
            self.assertEqual(html.unescape(page_match.group(1)), self.viewer.SHORT_TRIP_TITLE)

            limit_page = client.get(f"/trip/{at_limit}").get_data(as_text=True)
            self.assertIsNone(BADGE_RE.search(limit_page))
            self.assertNotIn("short-trip", self.body_of(limit_page))

    def test_unreadable_folder_and_unknown_distance_have_no_badge(self):
        broken = self.add_broken("broken", "2026-04")
        # A regular file occupying a YYYY-MM month name produces a folder notice row.
        (self.data / "2026-05").write_text("not a directory", encoding="utf-8")

        listing = self.admin.get("/").get_data(as_text=True)
        self.assertIn("broken.json", listing)
        self.assertIn("2026-05", listing)
        self.assertIsNone(BADGE_RE.search(listing))
        self.assertNotIn("short-trip", self.body_of(listing))

        # Removing an unreadable trip lets admin open its trip page with unknown distance.
        response = self.post(f"/trip/{broken}/remove", reason="Damaged")
        self.assertEqual(response.status_code, 302)
        removed_page = self.admin.get(f"/trip/{broken}").get_data(as_text=True)
        self.assertIn("Removed from the log", removed_page)
        self.assertIsNone(BADGE_RE.search(removed_page))
        self.assertNotIn("short-trip", self.body_of(removed_page))

    def test_merged_trip_uses_merged_total(self):
        # Two short recordings (~0.062 mi each) whose merged total is >= 0.1 mi.
        part1, d1 = self.write_timed_trip("part1", "2026-04-01T12:00:00Z", (0, 3, 6))
        part2, d2 = self.write_timed_trip("part2", "2026-04-01T12:02:00Z", (6, 9, 12))
        self.assertLess(d1, 0.1)
        self.assertLess(d2, 0.1)

        before = self.admin.get("/").get_data(as_text=True)
        self.assertIsNotNone(BADGE_RE.search(self.row_for(before, part1)))
        self.assertIsNotNone(BADGE_RE.search(self.row_for(before, part2)))

        response = self.post(f"/trip/{part1}/merge", next_trip=part2)
        self.assertEqual(response.status_code, 302)
        merged_long = response.headers["Location"].split("/trip/")[1].split("?")[0]

        after_long = self.admin.get("/").get_data(as_text=True)
        self.assertNotIn("short-trip", self.row_for(after_long, merged_long))
        merged_long_page = self.admin.get(f"/trip/{merged_long}").get_data(as_text=True)
        self.assertIsNone(BADGE_RE.search(merged_long_page))
        self.assertNotIn("short-trip", self.body_of(merged_long_page))

        # Two tiny recordings (~0.021 mi each) whose merged total stays under 0.1 mi.
        tiny1, t1 = self.write_timed_trip("tiny1", "2026-04-02T12:00:00Z", (0, 1, 2))
        tiny2, t2 = self.write_timed_trip("tiny2", "2026-04-02T12:02:00Z", (2, 3, 4))
        self.assertLess(t1 + t2, 0.1)

        response = self.post(f"/trip/{tiny1}/merge", next_trip=tiny2)
        self.assertEqual(response.status_code, 302)
        merged_short = response.headers["Location"].split("/trip/")[1].split("?")[0]

        after_short = self.admin.get("/").get_data(as_text=True)
        self.assertIsNotNone(BADGE_RE.search(self.row_for(after_short, merged_short)))
        self.assertIsNotNone(BADGE_RE.search(self.admin.get(f"/trip/{merged_short}").get_data(as_text=True)))

    def test_new_year_split_trip_uses_full_trip_distance(self):
        # 2027-01-01T07:59:50Z is 2026-12-31 23:59:50 in America/Los_Angeles (UTC-8).
        # ~0.041 mi before midnight, ~0.33 mi after midnight (~0.37 mi total).
        key, total = self.write_timed_trip(
            "midnight",
            "2027-01-01T07:59:50Z",
            (0, 4, 20, 36),
            ym="2026-12",
            step_seconds=10,
        )
        self.assertGreater(total, 0.1)
        year_2026 = self.admin.get("/?year=2026").get_data(as_text=True)
        row_2026 = self.row_for(year_2026, key)
        self.assertIn("rest in 2027", row_2026)
        self.assertNotIn("short-trip", row_2026)
        page_2026 = self.admin.get(f"/trip/{key}?year=2026").get_data(as_text=True)
        self.assertIsNone(BADGE_RE.search(page_2026))
        self.assertNotIn("short-trip", self.body_of(page_2026))

    def test_badge_is_display_only_totals_and_exports_unchanged(self):
        short_key = self.add_trip("driveway", "2026-04-01T12:00:00Z", miles=0.05)
        self.add_trip("errand", "2026-04-02T12:00:00Z", miles=1.25)

        listing = self.admin.get("/").get_data(as_text=True)
        self.assertIn("2 trip(s) · 1.300 mi total", listing)
        self.assertIsNotNone(BADGE_RE.search(self.row_for(listing, short_key)))

        rows = self.csv_rows()
        trip_rows = [r for r in rows if r["row_type"] == "trip"]
        self.assertEqual([float(r["distance_miles"]) for r in trip_rows], [1.25, 0.05])
        total_row = next(r for r in rows if r["row_type"] == "total" and r["category"] == "all")
        self.assertEqual(float(total_row["distance_miles"]), 1.3)
        for row in rows:
            for value in row.values():
                self.assertNotIn("short-trip", str(value))


if __name__ == "__main__":
    unittest.main()
