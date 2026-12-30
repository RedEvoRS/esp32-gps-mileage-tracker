"""Places already saved on earlier trips, matched by where those trips ended.

Local records only: nothing here uses the network. A suggestion is just text
in the Destination box until someone saves it.
"""

from contextlib import closing
import json
import math
import sqlite3

import trip_merges

# Two parking spots at one place are often this far apart.
RADIUS_M = 100
METERS_PER_DEGREE = 111_320


def init_schema(conn):
    # Where each recording ends, so its GPX is parsed once. Derived data: a
    # changed file gets a new stamp, and deleting the table loses nothing.
    conn.execute("""CREATE TABLE IF NOT EXISTS track_ends (
        trip_key TEXT PRIMARY KEY, stamp TEXT NOT NULL, latitude REAL, longitude REAL
    )""")


def distance_m(a, b):
    dlon = (b[1] - a[1] + 180) % 360 - 180
    return METERS_PER_DEGREE * math.hypot(
        b[0] - a[0], dlon * math.cos(math.radians((a[0] + b[0]) / 2)))


def _merge_destination_is_final(conn, trip):
    """Whether a merged drive's destination names the place where it ends.

    Merging copies the annotation of whichever leg had one, so a destination
    typed on the first leg can sit on a drive that ends somewhere else. It
    counts when it was typed on a merged drive with this end, or came from the
    last original leg.
    """
    key, last = trip["trip_key"], trip["parts"][-1]
    try:
        while True:
            history = [(action, json.loads(details)) for action, details in conn.execute(
                "SELECT action, details FROM trip_history WHERE trip_key = ? "
                "AND action IN ('annotate', 'merge') ORDER BY id DESC", (key,))]
            merge = next(details for action, details in history if action == "merge")
            if merge["parts"][-1] != last:
                return False
            for action, details in history:
                # Saving only a purpose or note says nothing about the name.
                if action == "annotate" and details["before"]["destination"] != details["after"]["destination"]:
                    return details["after"]["destination"] == trip["destination"]
            if merge["annotation_from"] in merge["parts"]:
                return merge["annotation_from"] == last
            key = merge["annotation_from"]    # an earlier merge this one took in
    except (ValueError, KeyError, TypeError, IndexError, StopIteration):
        return False


def _ends(db_path, data_root, keys, read_end):
    """{key: (latitude, longitude)} for the recordings that have a usable end."""
    stamps = {}
    for key in keys:
        try:
            # Stat before parsing: a file replaced in between keeps the old
            # stamp, so the next page view reads it again.
            info = next(trip_merges.source_paths(data_root, [key])).stat()
        except (OSError, ValueError):
            continue
        stamps[key] = f"{info.st_mtime_ns}-{info.st_size}"
    with closing(sqlite3.connect(db_path, timeout=30)) as conn:
        known = {row[0]: row[1:] for row in conn.execute("SELECT * FROM track_ends")}
    fresh, result = [], {}
    for key, stamp in stamps.items():
        row = known.get(key)
        if row is None or row[0] != stamp:
            end = read_end(key)
            row = (stamp, *(end or (None, None)))
            fresh.append((key, *row))
        if row[1] is not None:
            result[key] = (row[1], row[2])
    if fresh:
        try:
            with closing(sqlite3.connect(db_path, timeout=5)) as conn, conn:
                conn.executemany("INSERT OR REPLACE INTO track_ends VALUES (?, ?, ?, ?)", fresh)
        except sqlite3.OperationalError:
            pass    # only a cache; the next page view tries again
    return result


def last_recording(trip):
    return trip["parts"][-1] if trip.get("parts") else trip["trip_key"]


def find(db_path, data_root, trip, trips, read_end):
    """Saved names near this trip's end: [{name, trips, meters}], nearest first.

    trips is the trip list (newest first, so a name's latest spelling wins).
    """
    with closing(sqlite3.connect(db_path, timeout=30)) as conn:
        sources = [t for t in trips
                   if t["trip_key"] != trip["trip_key"] and (t.get("destination") or "").strip()
                   and (not t.get("parts") or _merge_destination_is_final(conn, t))]
    if not sources:
        return []
    ends = _ends(db_path, data_root, {last_recording(t) for t in [trip, *sources]}, read_end)
    here = ends.get(last_recording(trip))
    if here is None:
        return []
    groups = {}
    for source in sources:
        end = ends.get(last_recording(source))
        if end is None or (meters := distance_m(here, end)) > RADIUS_M:
            continue
        name = " ".join(source["destination"].split())
        group = groups.setdefault(name.casefold(), {"name": name, "trips": 0, "meters": meters})
        group["trips"] += 1
        group["meters"] = min(group["meters"], meters)
    return sorted(groups.values(), key=lambda g: g["meters"])
