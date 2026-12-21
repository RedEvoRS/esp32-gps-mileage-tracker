"""Viewer-owned merge records; original files and annotations stay untouched."""

import errno
import json
import os
import re
import stat
import xml.etree.ElementTree as ET
from contextlib import contextmanager
from xml.parsers import expat
from datetime import datetime, timedelta, timezone
from pathlib import Path

from common.trip_summary import ARRIVED, parse_gpx, summarize, _parse_iso
import trip_log

MERGE_MAX_GAP = timedelta(minutes=15)
ANNOTATION_FIELDS = ("category", "purpose_note", "destination")
YM_RE = re.compile(r"[0-9]{4}-[0-9]{2}")
ID_RE = re.compile(r"[A-Za-z0-9_-]+")
TRIP_KEY_RE = re.compile(rf"({YM_RE.pattern})/({ID_RE.pattern})")
_SOURCE_UID = getattr(os, 'geteuid', lambda: None)()
_SOURCE_GROUPS = frozenset([getattr(os, 'getegid', lambda: None)(),
                           *getattr(os, 'getgroups', lambda: [])()])
DAMAGED_MERGE_PROBLEM = "A merge part is missing or unreadable."
SAFE_PATH_OPEN = (os.open in os.supports_dir_fd and hasattr(os, "O_NOFOLLOW")
                  and hasattr(os, "O_DIRECTORY"))


class MergeRefreshNeeded(Exception):
    """A read-only caller must restart under BEGIN IMMEDIATE and recheck."""


def init_schema(conn):
    # Caller holds BEGIN IMMEDIATE, including during concurrent worker startup.
    conn.execute("""CREATE TABLE IF NOT EXISTS trip_merges (
        trip_key TEXT PRIMARY KEY, summary TEXT NOT NULL, fingerprint TEXT NOT NULL,
        category TEXT, purpose_note TEXT, destination TEXT, updated_at TEXT
    )""")
    conn.execute("""CREATE TABLE IF NOT EXISTS trip_merge_parts (
        part_key TEXT PRIMARY KEY, merge_key TEXT NOT NULL, position INTEGER NOT NULL,
        UNIQUE(merge_key, position)
    )""")
    conn.execute("""CREATE TABLE IF NOT EXISTS trip_merge_aliases (
        alias_key TEXT PRIMARY KEY, merge_key TEXT NOT NULL
    )""")


def parts(conn, key):
    return [r[0] for r in conn.execute(
        "SELECT part_key FROM trip_merge_parts WHERE merge_key=? ORDER BY position", (key,)
    )]


def canonical_key(conn, key):
    row = conn.execute("SELECT merge_key FROM trip_merge_parts WHERE part_key=?", (key,)).fetchone()
    if row:
        return row[0]
    row = conn.execute("SELECT merge_key FROM trip_merge_aliases WHERE alias_key=?", (key,)).fetchone()
    return row[0] if row else key


def saved_summary(row):
    """Read a saved merge summary without consulting its source files."""
    try:
        summary = json.loads(row["summary"])
    except (TypeError, ValueError):
        return {}
    return summary if isinstance(summary, dict) else {}


def checked_path(root, path, *, preserve_final=False):
    """Check a trip path; optionally retain its final link for presence tests."""
    try:
        # Resolve the parent first so a linked DATA_ROOT still works. The
        # normalized prefix check is also understood by static path analysis.
        parent = os.path.realpath(path.parent)
        normalized = os.path.abspath(os.path.join(parent, path.name))
        prefix = os.path.join(str(root), "")
        if not normalized.startswith(prefix):
            raise ValueError("Invalid trip path")
        candidate = Path(normalized)
        resolved = candidate.resolve()
    except (OSError, RuntimeError) as exc:
        raise ValueError("Unreadable trip path") from exc
    if root not in resolved.parents:
        raise ValueError("Invalid trip path")
    # Python 3.13+ resolve() no longer raises on a symbolic link loop, so check
    # for one here, after containment: a loop is unreadable on every version, as
    # on 3.12. A missing file is still allowed (callers test presence themselves).
    try:
        os.stat(resolved)
    except OSError as exc:
        if exc.errno == errno.ELOOP:
            raise ValueError("Unreadable trip path") from exc
    # Keep the resolve/ancestor check: a lexical prefix cannot see final-file
    # symlinks. lexists callers retain a safe dangling link's own identity.
    return candidate if preserve_final else resolved


def source_file_pairs(data_root, keys):
    """Yield both checked source paths, preserving the original file pairing."""
    root = data_root.resolve()
    # Keys originate from validated trip paths, but validate persisted keys too.
    for key in keys:
        if not TRIP_KEY_RE.fullmatch(key):
            raise ValueError("Invalid merge part")
        yield tuple(checked_path(root, data_root / (key + suffix)) for suffix in (".gpx", ".json"))


@contextmanager
def checked_directory(root, path, *, listing=False):
    """Open a resolved directory, rejecting links introduced after resolution."""
    parts = path.relative_to(root).parts
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
    # Traversal needs search permission only, including for an archive
    # directory that has no read permission but contains a readable month.
    traverse = flags | getattr(os, "O_PATH", 0)
    fd = os.open(root, flags if listing and not parts else traverse)
    try:
        for index, part in enumerate(parts, 1):
            child = os.open(part, flags if listing and index == len(parts) else traverse, dir_fd=fd)
            os.close(fd)
            fd = child
        yield fd
    finally:
        os.close(fd)


def open_checked_file(root, path, mode="rb", *, encoding=None):
    """Open an already resolved file without following replacement links."""
    if not SAFE_PATH_OPEN:
        return open(path, mode, encoding=encoding)
    with checked_directory(root, path.parent) as parent:
        def opener(_name, flags):
            return os.open(path.name, flags | os.O_NOFOLLOW, dir_fd=parent)

        return open(path, mode, encoding=encoding, opener=opener)


def source_paths(data_root, keys):
    for gpx, _ in source_file_pairs(data_root, keys):
        yield gpx


def fingerprint(data_root, keys):
    """The stamps of the source files a merged summary was built from.

    It deliberately leaves out SUMMARY_VERSION. Plain trips keep the summary
    ingest stored under the rules of the day, so a merged trip must too: a
    later change to the distance rules reaches merges only when a source
    file changes (or the merge is undone and redone), not on first view.

    It also leaves out the inode number. An inode belongs to the disk, not to
    the content, so a restore or migration changes every one and would
    rebuild every merged trip although no file changed. Name, modification
    time and size are what a copy with times preserved keeps.
    """
    stamps = []
    for pair in source_file_pairs(data_root, keys):
        for source in pair:
            st = source.stat()
            # Reuse the metadata already needed for the stamp. Losing read
            # permission need not change size/mtime; never treat that cached
            # merge as healthy. No extra file probes or reads on healthy scans.
            if _SOURCE_UID not in (None, 0):
                bit = (stat.S_IRUSR if st.st_uid == _SOURCE_UID else
                       stat.S_IRGRP if st.st_gid in _SOURCE_GROUPS else stat.S_IROTH)
                if not st.st_mode & bit:
                    raise PermissionError("A merge source cannot be read")
            stamps.append((source.name, st.st_mtime_ns, st.st_size))
    return json.dumps(stamps)


def same_sources(fresh, stored):
    """Whether two fingerprints name the same source files and stamps.

    Rows saved before the rule version was dropped start with that number;
    it is ignored, so upgrading does not rebuild every merge under new rules.
    Rows saved by v1.06-v1.15 carry an inode as a fourth field; it is ignored
    too, since it changes whenever the files move to another disk.
    """
    def stamps(text):
        try:
            value = json.loads(text)
        except (TypeError, ValueError):
            return None
        if not isinstance(value, list):
            return None
        return value[1:] if value and isinstance(value[0], int) else value
    left, right = stamps(fresh), stamps(stored)
    if left is None or right is None or len(left) != len(right):
        return False
    # Only name, modification time and size decide. Any extra field in a
    # stored stamp (the version prefix above, or an old inode) is ignored.
    return all(isinstance(a, (list, tuple)) and isinstance(b, (list, tuple))
               and len(a) >= 3 and len(b) >= 3 and list(a[:3]) == list(b[:3])
               for a, b in zip(left, right, strict=True))


def parsed_parts(data_root, keys):
    root = data_root.resolve()
    for path in source_paths(data_root, keys):
        with open_checked_file(root, path) as source:
            raw = source.read()
        # Reject DTDs before ElementTree can expand entities. Ingest only writes
        # valid GPX, but older files or damaged storage must fail closed here.
        def reject_doctype(*args):
            raise ValueError("GPX document types are not supported")
        parser = expat.ParserCreate()
        parser.StartDoctypeDeclHandler = reject_doctype
        try:
            parser.Parse(raw, True)
        except expat.ExpatError as exc:
            raise ValueError("Invalid GPX XML") from exc
        parsed = parse_gpx(raw)
        if not parsed["segments"]:
            raise ValueError("A merge part has no track points")
        yield parsed


def combined_summary(data_root, keys):
    segments = [seg for parsed in parsed_parts(data_root, keys) for seg in parsed["segments"]]
    result = summarize({"segments": segments})
    return {key: value for key, value in result.items() if not key.startswith("_")}


def combined_gpx(data_root, keys):
    # Build an in-memory response, never a file in the read-only data mount.
    # Keep every original segment separate so the map visibly breaks at gaps.
    root = ET.Element("gpx", version="1.0", creator="mileage-viewer")
    track = ET.SubElement(root, "trk")
    for parsed in parsed_parts(data_root, keys):
        for segment in parsed["segments"]:
            seg = ET.SubElement(track, "trkseg")
            for p in segment:
                pt = ET.SubElement(seg, "trkpt", lat=str(p["lat"]), lon=str(p["lon"]))
                if p["time"] is not None:
                    ET.SubElement(pt, "time").text = p["time"].isoformat()
                if p["speed_mps"] is not None:
                    ET.SubElement(pt, "speed").text = str(p["speed_mps"])
                if p["arrived"]:
                    ET.SubElement(pt, "type").text = ARRIVED
                if p["hdop"] is not None:
                    ET.SubElement(pt, "hdop").text = str(p["hdop"])
    return ET.tostring(root, encoding="utf-8", xml_declaration=True)


def unused_merge_months(conn, data_root, keys, counted_months, originals, stored_stamp):
    """Require all recordings under another counted name, never just absence.

    A surviving alias must reach that same folder. After a link is removed,
    the database retains no folder identity: require an unambiguous replacement
    folder for each old month, with both files' saved names, sizes and mtimes.
    IDs alone cannot distinguish a lost folder from unrelated recordings.
    Only inactive merges pay for the replacement search and source checks.
    """
    if not keys or any(not TRIP_KEY_RE.fullmatch(key) for key in keys):
        return []
    months = sorted({key.split("/")[0] for key in keys})
    if any(counted_months.get(month) == month for month in months):
        return []  # Healthy merges need no path or replacement probes.
    replacements = {}
    root = data_root.resolve()
    for month in months:
        if month in counted_months:
            try:
                if checked_path(root, data_root / month) != checked_path(root, data_root / counted_months[month]):
                    return []
            except ValueError:
                return []
            replacements[month] = [counted_months[month]]
        else:
            try:
                (data_root / month).lstat()
            except FileNotFoundError:
                replacements[month] = sorted({name for name, chosen in counted_months.items() if name == chosen})
                continue
            except OSError:
                return []
            return []
    try:
        stamps = json.loads(stored_stamp)
        if not isinstance(stamps, list):
            return []
        if stamps and isinstance(stamps[0], int):
            stamps = stamps[1:]  # Legacy summary-rule prefix.
        if len(stamps) != 2 * len(keys):
            return []
        removed = trip_log.removals(conn)
        in_use = {}
        for month in months:
            indices = [i for i, key in enumerate(keys) if key.split('/')[0] == month]
            saved = json.dumps([stamp for i in indices for stamp in stamps[2 * i:2 * i + 2]])
            matches = []
            for candidate in replacements[month]:
                alternate = [candidate + '/' + keys[i].split('/')[1] for i in indices]
                if any(key not in originals or canonical_key(conn, key) in removed for key in alternate):
                    continue
                # A readable summary alone counts on ordinary pages, but this
                # exception also needs every source GPX present and readable.
                if not all(os.access(path, os.R_OK) for pair in source_file_pairs(data_root, alternate) for path in pair):
                    continue
                if same_sources(fingerprint(data_root, alternate), saved):
                    matches.append(candidate)
            if len(matches) != 1:
                return []
            in_use[month] = matches[0]
    except (OSError, ValueError, TypeError, IndexError):
        return []
    return in_use


def apply_merges(conn, data_root, trips, unreadable, *, refresh=True, only_key=None, counted_months=None):
    """Use persisted summaries, reparsing only when a source stamp changes.

    A broken/missing part makes the whole merged trip unreadable, rather than
    silently reverting to individual parts or counting an old cached distance.
    Caller owns a database transaction for a consistent membership/annotation
    view. With refresh=False, request a fresh write transaction only if needed.
    """
    rows = (conn.execute("SELECT * FROM trip_merges WHERE trip_key=?", (only_key,)).fetchall()
            if only_key is not None else conn.execute("SELECT * FROM trip_merges").fetchall())
    originals = {t["trip_key"]: t for t in trips}
    identities = {t["trip_key"]: t for t in trips + unreadable}
    hidden = set()
    merged, broken = [], []
    for row in rows:
        row = dict(row)
        key = row["trip_key"]
        keys = parts(conn, key)
        ym, trip_id = key.split("/")
        unused = (unused_merge_months(conn, data_root, keys, counted_months, originals, row['fingerprint'])
                  if counted_months is not None else [])
        if unused:
            broken.append({"folder": True, "folder_reason": "unused_merge", "unused_merge": True,
                           "ym": ym, "id": trip_id, "trip_key": key, "parts": keys,
                           "saved_summary": saved_summary(row),
                           **{f: row[f] or "" for f in ANNOTATION_FIELDS},
                           "saved_months": list(unused), "counted_months": sorted(set(unused.values())),
                           "counted_parts": [originals[unused[k.split('/')[0]] + '/' + k.split('/')[1]] for k in keys],
                           "has_gpx": False, "problem": "saved merge under an unused month name"})
            continue
        hidden.update(keys)
        t = {"ym": ym, "id": trip_id, "trip_key": key, "parts": keys,
             "has_gpx": True, **{f: row[f] or "" for f in ANNOTATION_FIELDS}}
        if keys:
            first = identities.get(keys[0], {})
            t.update(trip_id=first.get("trip_id") or keys[0].split("/")[1],
                     gpx_file="; ".join(k + ".gpx" for k in keys),
                     device_id=first.get("device_id"), start_time=first.get("start_time"))
        try:
            if not keys or any(k not in originals for k in keys):
                raise ValueError("A merge part's summary is unavailable")
            stamp = fingerprint(data_root, keys)
            if not same_sources(stamp, row["fingerprint"]):
                if not refresh:
                    raise MergeRefreshNeeded()
                summary = combined_summary(data_root, keys)
                if fingerprint(data_root, keys) != stamp:
                    raise ValueError("Merge part changed during refresh")
                conn.execute("UPDATE trip_merges SET summary=?, fingerprint=? WHERE trip_key=?",
                             (json.dumps(summary), stamp, key))
            else:
                summary = json.loads(row["summary"])
                # Rewrite a stamp that differs only in form (a version prefix
                # or an old inode field) without changing the stored summary's
                # rules. This is a one-time cache upgrade.
                if stamp != row["fingerprint"]:
                    if not refresh:
                        raise MergeRefreshNeeded()
                    conn.execute("UPDATE trip_merges SET fingerprint=? WHERE trip_key=?", (stamp, key))
            t = {**summary, **t, "start_time": summary.get("start_time")}
            # The merged trip arrived when its last part did.
            received = trip_log.latest_stamp(originals[k].get("received_at") for k in keys)
            if received:
                t["received_at"] = received
            merged.append(t)
        except (OSError, ValueError):
            broken.append({**t, "damaged_merge": True, "saved_summary": saved_summary(row),
                           "problem": DAMAGED_MERGE_PROBLEM})
    return ([t for t in trips if t["trip_key"] not in hidden] + merged,
            [t for t in unreadable if t["trip_key"] not in hidden] + broken)


def _known_device(value):
    return isinstance(value, str) and value.strip().lower() not in ("", "unknown")


def _timestamp_id(trip):
    """The UTC second a timestamp trip ID names, or None for any other ID."""
    # Firmware timestamp IDs are UTC. Month buckets and upload times cannot
    # establish chronology. Legacy/non-timestamp IDs give no timing evidence.
    key = trip.get("parts", [trip["trip_key"]])[0]
    trip_id = key.split("/")[-1]
    if re.fullmatch(r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}-[0-9]{2}-[0-9]{2}Z", trip_id):
        try:
            return datetime.strptime(trip_id, "%Y-%m-%dT%H-%M-%SZ").replace(tzinfo=timezone.utc)
        except ValueError:
            pass
    return None


def _unreadable_start(trip):
    return _parse_iso(trip.get("start_time")) or _timestamp_id(trip)


def _partial_start(trip):
    """The latest time a partly timed trip's recording can have begun, or None.

    Ingest names a partly timed trip from its first timed point, which the
    summary keeps as timed_from. When the two agree, the recording began at
    that point or, through untimed points before it, earlier. A trip with no
    timed point, an ID that isn't a timestamp, or an ID and summary that
    disagree cannot be placed in time.
    """
    if trip.get("timing_status") != "partial":
        return None
    first, named = _parse_iso(trip.get("timed_from")), _timestamp_id(trip)
    if first is None or named is None:
        return None
    first = first.astimezone(timezone.utc)
    return first if first.replace(microsecond=0) == named else None


REMOVED_BETWEEN = ("A trip removed from the log lies between these recordings. "
                   "Restore it to merge them, or leave them separate.")


def _timing_block_reason(other):
    """Why a same-device trip without a full start time blocks this merge."""
    which = "a removed trip from this device" if other.get("removal") else "a trip from this device"
    if _partial_start(other) is not None:
        return f"Cannot establish the next trip: {which} with partial timing may fall between these recordings."
    return (f"Cannot establish the next trip: {which} has no usable start time, "
            "so it may fall between these recordings.")


def next_trip(trip, trips, unreadable, removed=()):
    """Return (eligible next trip, blocking reason) for a known device.

    Damage blocks adjacency only for an unidentified device or a same-device
    trip whose start could fall between this trip and the next visible one.
    `removed` holds the readable trips the admin removed from the log. They
    still count as recordings here: joining the trips on either side of one
    would bridge its stretch with a straight line and count it twice once it
    is restored. Removed unreadable trips are left out on purpose; their
    miles are never counted, and removing one is how the admin clears the
    unreadable-summary warning.

    A readable trip without a full start time (partial or untimed timing)
    can't take part in the ordering. A partly timed one is placed by
    _partial_start() and blocks only if it may have begun between the two
    recordings; one that can't be placed blocks every merge for its device.
    Removed ones count the same way, since their miles come back on restore.
    """
    device = trip.get("device_id")
    # Ingest uses the literal "unknown" when neither header nor GPX creator
    # identifies a device; two such recordings do not establish one device.
    if not _known_device(device):
        return None, ""
    current_start = _parse_iso(trip.get("start_time"))
    if current_start is None:
        return None, ""
    same = [t for t in [*trips, *removed] if t.get("device_id") == device]
    ordered = sorted((t for t in same if _parse_iso(t.get("start_time"))),
                     key=lambda t: (_parse_iso(t["start_time"]), t["trip_key"]))
    index = next(i for i, t in enumerate(ordered) if t["trip_key"] == trip["trip_key"])
    if index + 1 == len(ordered):
        return None, ""
    candidate = ordered[index + 1]
    # Legacy summaries predate recorded_until. end_time is the best available
    # boundary; never substitute the upload time, which can be days later.
    end = _parse_iso(trip.get("recorded_until")) or _parse_iso(trip.get("end_time"))
    start = _parse_iso(candidate.get("start_time"))
    if end and timedelta(0) <= start - end <= MERGE_MAX_GAP:
        if candidate.get("removal"):
            return None, REMOVED_BETWEEN
        # Untimed points before a partly timed trip's first timed point can
        # reach back before it, so the margin runs to the end of the next
        # trip's recording. One tracker records one trip at a time: a trip
        # first timed after that end can't have begun in the gap without
        # spanning the whole next trip.
        next_end = max([start, *(e for e in (_parse_iso(candidate.get("recorded_until")),
                                            _parse_iso(candidate.get("end_time"))) if e)])
        for other in same:
            if _parse_iso(other.get("start_time")):
                continue
            first = _partial_start(other)
            if first is None or current_start <= first <= next_end:
                return None, _timing_block_reason(other)
        for damaged in unreadable:
            if damaged.get("folder_reason") in ("duplicate", "ingest_refused", "saved_keys", "unused_merge",
                                                "not_folder", "link_not_folder", "unwritable"):
                continue  # No recordings are missing because of this notice.
            if damaged.get("folder"):
                return None, f"Cannot establish the next trip: a month folder has a problem ({damaged['problem']}). Fix it before merging."
            damaged_device = damaged.get("device_id")
            if _known_device(damaged_device) and damaged_device != device:
                continue
            # A damaged summary usually has no readable device, so its
            # timestamp ID is the evidence: one provably outside this gap
            # can't be the trip in between, whatever device recorded it.
            damaged_start = _unreadable_start(damaged)
            if damaged_start is not None and not current_start <= damaged_start <= start:
                continue
            if not _known_device(damaged_device):
                return None, "Cannot establish the next trip: an unreadable trip with an unknown device may fall between these recordings. Repair its files before merging."
            return None, "Cannot establish the next trip: an unreadable trip from this device may fall between these recordings. Repair its files before merging."
        return candidate, ""
    return None, ""


def recorded_span(trip):
    """(start, end) of a readable trip's recording, or None without both.

    A partly timed trip that _partial_start() can place gives the span of
    its timed points. Untimed points may lie outside it, so an overlap found
    with it is real, though one can be missed.
    """
    start = _parse_iso(trip.get("start_time")) or _partial_start(trip)
    ends = [e for e in (_parse_iso(trip.get("recorded_until")), _parse_iso(trip.get("end_time"))) if e]
    return (start, max(ends)) if start and ends else None


def covering_merge(removed_trip, trips):
    """A live merged trip whose recorded span overlaps a removed trip's, or None.

    Only data from before merge suggestions saw removed trips can have one.
    """
    span = recorded_span(removed_trip)
    if span is None:
        return None
    for t in trips:
        if not t.get("parts") or t.get("removal") or t.get("device_id") != removed_trip.get("device_id"):
            continue
        other = recorded_span(t)
        if other and other[0] <= span[1] and span[0] <= other[1]:
            return t
    return None


def trips_inside_merges(trips):
    """{trip_key: merged trip} for each unmerged trip a live merged trip already covers.

    The merge joined its parts with a straight line across any gap, so a
    same-device recording from inside that gap that was uploaded after the
    merge is counted a second time. Same overlap rule as covering_merge(),
    but each span is worked out once: this runs on every list page, and it
    reads only the stored summaries, never a GPX file.
    """
    merged = [(t, recorded_span(t)) for t in trips if t.get("parts") and not t.get("removal")]
    merged = [(t, span) for t, span in merged if span]
    inside = {}
    if not merged:
        return inside
    for trip in trips:
        if trip.get("parts"):
            continue
        span = recorded_span(trip)
        if span is None:
            continue
        for cover, other in merged:
            if cover.get("device_id") == trip.get("device_id") and other[0] <= span[1] and span[0] <= other[1]:
                inside[trip["trip_key"]] = cover
                break
    return inside


def annotated(trip):
    return any(trip.get(f) for f in ANNOTATION_FIELDS)
