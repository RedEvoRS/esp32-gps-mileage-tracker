"""Places from earlier trips, the unfinished queue, and leaving saved trips alone."""

import json
import re
import sqlite3
from contextlib import closing
from html import unescape
from unittest.mock import patch

from test_viewer_years import YearTestBase


class KnownPlaceBase(YearTestBase):
    def trip(self, name, start, end=(0.0, 0.0), **options):
        """A synthetic trip that ends at the given (latitude, longitude)."""
        key = self.add_trip(name, start, **options)
        path = self.data / f"{key}.gpx"
        summary = json.loads((self.data / f"{key}.json").read_text(encoding="utf-8"))
        points = [(end[0] + 0.05, end[1], summary["start_time"]), (*end, summary["end_time"])]
        path.write_text("<gpx><trk><trkseg>" + "".join(
            f'<trkpt lat="{lat}" lon="{lon}"><time>{at}</time></trkpt>' for lat, lon, at in points)
            + "</trkseg></trk></gpx>", encoding="utf-8")
        return key

    def page(self, key, query="", client=None):
        response = (client or self.admin).get(f"/trip/{key}{query}")
        self.assertEqual(response.status_code, 200)
        return response.get_data(as_text=True)

    def destination(self, page):
        field = re.search(r'<input[^>]*id="destination"[^>]*>', page).group()
        return unescape(re.search(r' value="([^"]*)"', field).group(1)), 'data-autofill="true"' in field

    def choices(self, page):
        return [unescape(name) for name in re.findall(r'data-place="([^"]*)"', page)]


class KnownPlaceTests(KnownPlaceBase):
    def test_one_known_name_is_filled_and_not_saved(self):
        for day, name in ((1, "Placeholder Supply Depot"), (2, "placeholder  supply depot")):
            saved = self.trip(f"old{day}", f"2026-03-0{day}T12:00:00Z")
            self.annotate(saved, category="business", destination=name)
        new = self.trip("new", "2026-03-05T12:00:00Z", end=(0.0004, 0.0))
        page = self.page(new)
        # The latest spelling of one name, counted once.
        self.assertEqual(self.destination(page), ("placeholder supply depot", False))
        self.assertIn("Been here before", page)
        self.assertRegex(page, r"Saved on 2 trips, 150 ft away")
        # Nobody chose a purpose, and nothing was stored.
        self.assertIn('name="category" value="" checked', page)
        self.assertEqual([r["destination"] for r in self.csv_rows() if r["trip_id"] == "new"], [""])

    def test_distance_limit(self):
        self.annotate(self.trip("old", "2026-03-01T12:00:00Z"), category="other", destination="Example Hall")
        near = self.trip("near", "2026-03-02T12:00:00Z", end=(0.00089, 0.0))
        far = self.trip("far", "2026-03-03T12:00:00Z", end=(0.00091, 0.0))
        self.assertEqual(self.destination(self.page(near))[0], "Example Hall")
        self.assertEqual(self.destination(self.page(far)), ("", True))

    def test_several_names_are_offered_and_none_is_filled(self):
        self.annotate(self.trip("a", "2026-03-01T12:00:00Z", end=(0.0005, 0.0)), category="other", destination="Far <Cafe>")
        self.annotate(self.trip("b", "2026-03-02T12:00:00Z", end=(0.0001, 0.0)), category="other", destination="Near Shop")
        page = self.page(self.trip("new", "2026-03-03T12:00:00Z"))
        self.assertEqual(self.destination(page), ("", False))
        self.assertEqual(self.choices(page), ["Near Shop", "Far <Cafe>"])
        self.assertNotIn("Far <Cafe>", page)

    def test_saved_cleared_and_closed_trips_get_no_suggestion(self):
        self.annotate(self.trip("old", "2026-03-01T12:00:00Z"), category="other", destination="Example Hall")
        new = self.trip("new", "2026-03-02T12:00:00Z")
        self.annotate(new, category="personal")
        self.assertEqual(self.destination(self.page(new)), ("", False))
        self.annotate(new, category="")
        self.assertEqual(self.destination(self.page(new)), ("", False))
        other = self.trip("other", "2026-03-03T12:00:00Z")
        self.close_year(2026)
        self.assertNotIn("Been here before", self.page(other))

    def test_removed_and_unreadable_trips_teach_nothing(self):
        old = self.trip("old", "2026-03-01T12:00:00Z")
        self.annotate(old, category="other", destination="Example Hall")
        new = self.trip("new", "2026-03-02T12:00:00Z")
        self.assertIn("Been here before", self.page(new))
        self.post(f"/trip/{old}/remove", reason="Example reason")
        self.assertNotIn("Been here before", self.page(new))
        self.post(f"/trip/{old}/restore")
        self.assertIn("Been here before", self.page(new))
        (self.data / f"{old}.json").write_text("[not a summary]", encoding="utf-8")
        self.assertNotIn("Been here before", self.page(new))

    def merge(self, first, second):
        response = self.post(f"/trip/{first}/merge", next_trip=second)
        self.assertEqual(response.status_code, 302, response.get_data(as_text=True)[-600:])
        return response.headers["Location"].split("/trip/")[1].split("?")[0]

    def test_merged_trip_teaches_only_a_destination_for_its_own_end(self):
        first = self.trip("first", "2026-03-01T12:00:00Z", end=(1.0, 0.0))
        second = self.trip("second", "2026-03-01T12:03:00Z")
        self.annotate(first, category="business", destination="First stop")
        merged = self.merge(first, second)
        new = self.trip("new", "2026-03-05T12:00:00Z")
        # "First stop" was copied from the first leg; the merged drive ends elsewhere.
        self.assertNotIn("First stop", self.page(new))
        self.annotate(merged, category="business", destination="Last stop")
        self.assertEqual(self.destination(self.page(new))[0], "Last stop")

    def test_merged_trip_keeps_a_destination_from_its_last_leg(self):
        first = self.trip("first", "2026-03-01T12:00:00Z", end=(1.0, 0.0))
        second = self.trip("second", "2026-03-01T12:03:00Z")
        self.annotate(second, category="business", destination="Last stop")
        self.merge(first, second)
        self.assertEqual(self.destination(self.page(self.trip("new", "2026-03-05T12:00:00Z")))[0], "Last stop")

    def test_changing_only_the_purpose_of_a_merge_keeps_where_its_name_came_from(self):
        first = self.trip("first", "2026-03-01T12:00:00Z", end=(1.0, 0.0))
        merged = self.merge_after(first, "First stop")
        self.annotate(merged, category="personal", destination="First stop")
        self.assertNotIn("First stop", self.page(self.trip("new", "2026-03-05T12:00:00Z")))

    def merge_after(self, first, destination):
        second = self.trip("second", "2026-03-01T12:03:00Z")
        self.annotate(first, category="business", destination=destination)
        return self.merge(first, second)

    def test_merging_a_merge_keeps_the_last_leg_destination(self):
        a = self.trip("a", "2026-03-01T12:00:00Z", end=(1.0, 0.0))
        b = self.trip("b", "2026-03-01T12:03:00Z", end=(2.0, 0.0))
        c = self.trip("c", "2026-03-01T12:06:00Z")
        self.annotate(c, category="business", destination="Last stop")
        self.merge(a, self.merge(b, c))
        self.assertEqual(self.destination(self.page(self.trip("new", "2026-03-05T12:00:00Z")))[0], "Last stop")

    def test_merging_a_merge_drops_a_name_for_an_earlier_end(self):
        a = self.trip("a", "2026-03-01T12:00:00Z", end=(1.0, 0.0))
        b = self.trip("b", "2026-03-01T12:03:00Z", end=(2.0, 0.0))
        c = self.trip("c", "2026-03-01T12:06:00Z")
        ab = self.merge(a, b)
        self.annotate(ab, category="business", destination="Middle stop")
        self.merge(ab, c)
        self.assertNotIn("Middle stop", self.page(self.trip("new", "2026-03-05T12:00:00Z")))

    def test_track_ends_are_read_once_and_follow_a_changed_file(self):
        old = self.trip("old", "2026-03-01T12:00:00Z")
        self.annotate(old, category="other", destination="Example Hall")
        new = self.trip("new", "2026-03-02T12:00:00Z")
        self.page(new)
        with patch.object(self.viewer, "track_endpoints", side_effect=AssertionError("parsed again")):
            self.assertIn("Example Hall", self.page(new))
        self.trip("old", "2026-03-01T12:00:00Z", end=(2.123456, 0.0))
        self.assertNotIn("Example Hall", self.page(new))

    def test_a_recording_without_points_is_harmless(self):
        old = self.trip("old", "2026-03-01T12:00:00Z")
        self.annotate(old, category="other", destination="Example Hall")
        new = self.trip("new", "2026-03-02T12:00:00Z")
        (self.data / f"{old}.gpx").write_text("<gpx/>", encoding="utf-8")
        self.assertNotIn("Been here before", self.page(new))
        (self.data / f"{new}.gpx").unlink()
        self.assertNotIn("Been here before", self.page(new))


class UnfinishedQueueTests(KnownPlaceBase):
    def setUp(self):
        super().setUp()
        self.keys = [self.trip(f"t{day}", f"2026-03-0{day}T12:00:00Z", end=(day, 0.0)) for day in range(1, 5)]

    def save_next(self, key, query="", **fields):
        response = self.post(f"/trip/{key}/annotate{query}", next="1", **fields)
        self.assertEqual(response.status_code, 302)
        return response.headers["Location"].split("/trip/")[1].split("?")[0]

    def test_saving_moves_down_the_list_and_wraps(self):
        t1, t2, t3, t4 = self.keys
        self.annotate(t2, category="other")
        self.assertIn("3 to finish", self.page(t3))
        self.assertEqual(self.save_next(t3, category="business"), t1)
        self.assertEqual(self.save_next(t1, category="business"), t4)
        page = self.page(t4)
        # The last one has nowhere to go next.
        self.assertIn("1 to finish", page)
        self.assertNotIn("next unfinished", page)
        self.assertNotIn(">Skip<", page)
        self.assertEqual(self.save_next(t4, category="business"), t4)
        self.assertNotIn("to finish", self.page(t4))

    def test_without_a_purpose_it_saves_and_stays(self):
        self.assertEqual(self.save_next(self.keys[3], destination="Example Hall"), self.keys[3])
        self.assertEqual(self.destination(self.page(self.keys[3]))[0], "Example Hall")

    def test_skip_and_saved_trips_link_to_the_next_unfinished(self):
        t1, t2, t3, t4 = self.keys
        self.assertRegex(self.page(t4), rf'href="/trip/{t3}\?year=">Skip</a>')
        self.annotate(t4, category="other")
        page = self.page(t4)
        self.assertRegex(page, rf'<a href="/trip/{t3}\?year=">3 to finish</a>')
        self.assertNotIn(">Skip<", page)

    def test_queue_respects_year_removals_and_closed_years(self):
        old = self.trip("old", "2025-06-01T12:00:00Z")
        self.post(f"/trip/{self.keys[2]}/remove", reason="Example reason")
        self.assertIn("4 to finish", self.page(self.keys[3]))
        self.assertIn("3 to finish", self.page(self.keys[3], "?year=2026"))
        self.assertEqual(self.save_next(self.keys[0], "?year=2026", category="other"), self.keys[3])
        self.close_year(2025)
        self.assertIn("2 to finish", self.page(self.keys[3]))
        self.assertNotIn(old, self.page(self.keys[1]).split("Skip")[0].split("save-row")[1])

    def test_queue_rule_matches_the_single_trip_rule(self):
        t1, t2, t3, t4 = self.keys
        self.annotate(t1, category="other")
        self.annotate(t1, category="")    # cleared on purpose: still settled
        with closing(sqlite3.connect(self.db)) as conn:
            conn.row_factory = sqlite3.Row
            trips = self.viewer.load_trips()[0]
            unfinished = {t["trip_key"] for t in self.viewer._unfinished_trips(conn, trips, None, {})}
            self.assertEqual(unfinished, {t2, t3, t4})
            for trip in trips:
                self.assertEqual(self.viewer._settled(conn, trip, {}), trip["trip_key"] not in unfinished)

    def test_merging_keeps_a_cleared_trip_settled(self):
        first = self.trip("first", "2026-04-01T12:00:00Z")
        second = self.trip("second", "2026-04-01T12:03:00Z")
        self.annotate(first, category="other")
        self.annotate(first, category="")
        merged = self.post(f"/trip/{first}/merge", next_trip=second).headers["Location"].split("/trip/")[1].split("?")[0]
        self.assertIn("4 to finish", self.page(merged))
        self.assertNotIn(">Skip<", self.page(merged))


class AutomaticLookupTests(KnownPlaceBase):
    """An address provider outside the home network never sees a saved trip on its own."""

    def setUp(self):
        super().setUp()
        self.key = self.trip("trip", "2026-03-01T12:00:00Z")
        self.viewer.GEOCODER_AUTO_LOOKUP = True

    def lookup(self, **data):
        with patch.object(self.viewer.GEOCODER, "lookup", return_value="100 Example St") as lookup:
            return self.post(f"/trip/{self.key}/lookup-place", endpoint="end", **data).status_code, lookup.called

    def test_outside_provider(self):
        self.viewer.GEOCODER.url = "https://geocoder.example.com/reverse"
        self.assertTrue(self.viewer.GEOCODER.outside)
        self.assertIn('data-auto-lookup="true"', self.page(self.key))
        self.assertEqual(self.lookup(auto="1"), (200, True))
        # Another trip saved here since the page was opened.
        other = self.trip("other", "2026-02-01T12:00:00Z")
        self.annotate(other, category="other", destination="Example Hall")
        self.assertEqual(self.lookup(auto="1"), (409, False))
        self.annotate(other, category="other")
        self.annotate(self.key, category="personal")
        self.assertNotIn('data-auto-lookup="true"', self.page(self.key))
        self.assertEqual(self.lookup(auto="1"), (409, False))
        self.assertEqual(self.lookup(), (200, True))

    def test_own_server_keeps_looking_up(self):
        self.viewer.GEOCODER.url = "http://nominatim:8080/reverse"
        self.assertFalse(self.viewer.GEOCODER.outside)
        self.annotate(self.key, category="personal")
        self.assertIn('data-auto-lookup="true"', self.page(self.key))
        self.assertEqual(self.lookup(auto="1"), (200, True))


class NearbyRouteTests(KnownPlaceBase):
    READY = {"state": "ready", "places": [{"name": "Placeholder Diner", "address": "100 Example St", "meters": 29}],
             "address": None}

    def setUp(self):
        super().setUp()
        self.key = self.trip("trip", "2026-03-01T12:00:00Z", end=(10.0, 20.0))
        self.viewer.NEARBY.source = "amazon"

    def ask(self, mode, key=None, client=None):
        """(status, whether a download was allowed, or None when the service wasn't asked)."""
        with patch.object(self.viewer.NEARBY, "lookup", return_value=self.READY) as lookup:
            status = self.post(f"/trip/{key or self.key}/nearby-places", client, mode=mode).status_code
        if not lookup.called:
            return status, None
        self.assertEqual(lookup.call_args.args, (10.0, 20.0))
        return status, lookup.call_args.kwargs["download"]

    def test_unfinished_trip(self):
        for client in (self.admin, self.editor):
            self.assertEqual(self.ask("local", client=client), (200, False))
            self.assertEqual(self.ask("auto", client=client), (200, True))
            self.assertEqual(self.ask("manual", client=client), (200, True))
        self.assertEqual(self.ask("anything"), (400, None))
        self.assertIn('data-automatic="true"', self.page(self.key))
        self.assertIn('data-end="empty"', self.page(self.key))

    def test_saved_trip_is_only_looked_up_by_a_click(self):
        self.annotate(self.key, category="personal")
        self.assertEqual(self.ask("local"), (409, None))
        self.assertEqual(self.ask("auto"), (409, None))
        self.assertEqual(self.ask("manual"), (200, True))
        self.assertIn('data-automatic="false"', self.page(self.key))

    def test_closed_year_removed_and_unknown_trips_are_never_looked_up(self):
        self.close_year(2026)
        self.assertNotIn('id="nearby-places"', self.page(self.key))
        for mode in ("local", "auto", "manual"):
            self.assertEqual(self.ask(mode), (409, None))
        self.reopen_year(2026)
        self.post(f"/trip/{self.key}/remove", reason="Example reason")
        for mode in ("auto", "manual"):
            self.assertEqual(self.ask(mode), (409, None))
            self.assertEqual(self.ask(mode, client=self.editor), (404, None))
            self.assertEqual(self.ask(mode, "2026-03/missing"), (404, None))

    def test_known_place_comes_first(self):
        old = self.trip("old", "2026-02-01T12:00:00Z", end=(10.0, 20.0))
        self.annotate(old, category="other", destination="Example Hall")
        self.assertEqual(self.ask("auto"), (409, None))
        self.assertEqual(self.ask("manual"), (200, True))

    def test_address_server_comes_first(self):
        self.viewer.GEOCODER.url = "http://nominatim:8080/reverse"
        for cached, state, expected in ((None, "waiting", (409, None)), ("100 Example St", "found", (409, None)),
                                        ("", "empty", (200, True))):
            with self.subTest(cached=cached), patch.object(self.viewer.GEOCODER, "cached", return_value=cached):
                self.assertEqual(self.ask("auto"), expected)
                self.assertIn(f'data-end="{state}"', self.page(self.key))

    def test_a_recording_with_only_a_start_is_a_plain_message(self):
        with patch.object(self.viewer, "track_endpoints", return_value={"start_latitude": 1.0, "start_longitude": 2.0}):
            self.assertEqual(self.ask("manual"), (422, None))
            self.assertNotIn('id="nearby-places"', self.page(self.key))

    def test_off_by_default(self):
        self.assertFalse(self.viewer.Nearby({}).enabled)
        self.assertFalse(self.viewer.Nearby({"NEARBY_PLACES": ""}).enabled)
        with self.assertRaisesRegex(RuntimeError, "none, amazon or microsoft"):
            self.viewer.Nearby({"NEARBY_PLACES": "example"})
        self.viewer.NEARBY.source = "none"
        for mode in ("local", "auto", "manual"):
            self.assertEqual(self.ask(mode), (503, None))
        page = self.page(self.key)
        for text in ("nearby-places", "outside-lookup", "Overture"):
            self.assertNotIn(text, page.split("<body>")[1])

    def test_needs_login_and_csrf(self):
        path = f"/trip/{self.key}/nearby-places"
        self.assertEqual(self.viewer.app.test_client().post(path, data={"mode": "manual"}).status_code, 401)
        self.assertEqual(self.admin.post(path, data={"mode": "manual"}).status_code, 400)

    def test_the_request_names_the_chosen_host(self):
        with patch("nearby.build_opener", side_effect=OSError) as opener, patch("nearby.Request") as request:
            self.post(f"/trip/{self.key}/nearby-places", mode="manual")
        self.assertTrue(opener.called)
        self.assertEqual(json.loads(request.call_args.kwargs["data"]),
                         {"host": "amazon", "latitude": 10.0, "longitude": 20.0, "download": True})

    def test_service_trouble_is_a_plain_message(self):
        with patch.object(self.viewer.NEARBY, "URL", "http://127.0.0.1:9/nearby"):
            response = self.post(f"/trip/{self.key}/nearby-places", mode="manual")
        self.assertEqual(response.status_code, 503)
        self.assertIn("isn't answering", json.loads(response.data)["error"])
