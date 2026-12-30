"""Optional nearby places lookup from Overture Maps open data.

The viewer sends one stop to this private service. The service answers from
map squares it already holds, or downloads the squares around the stop from
the one configured host. The exact stop never leaves this container: the map
host sees only which parts of its public files were read.

Each download runs in a short-lived child process. Killing it is a complete
deadline (DNS, TLS and reads included), and its memory is returned afterwards.
"""

from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import logging
import math
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import sys
import threading
import time
from urllib.parse import quote
from urllib.request import HTTPRedirectHandler, ProxyHandler, build_opener


LOG = logging.getLogger("mileage-places")

# The same records are published on both. Only the configured one is contacted.
HOSTS = {
    "amazon": "https://overturemaps-us-west-2.s3.us-west-2.amazonaws.com/",
    "microsoft": "https://overturemapswestus2.blob.core.windows.net/release/",
}
THEMES = {"place": "theme=places/type=place/", "address": "theme=addresses/type=address/"}
RELEASE_RE = re.compile(r"\d{4}-\d{2}-\d{2}\.\d+")
FILE_RE = re.compile(r"[A-Za-z0-9=_./-]+\.parquet")

PORT = 8080
CELL = 0.02                    # map squares, in degrees (about 1.4 miles north to south)
RADIUS_M = 400                 # how far from the stop to list places
MAX_PLACES = 8
MIN_CONFIDENCE = 0.5           # Overture's own 0-1 score that the place exists
MAX_ROWS = 300_000             # one download; the densest squares hold far fewer
MAX_ITEMS = 1_000_000          # all saved squares together, roughly 200 MB
FETCH_TIMEOUT = 180
FAILURE_PAUSE = 60
RELEASE_CHECK = 24 * 3600
SQUARE_MAX_AGE = 90 * 86400    # refresh older squares when a download is allowed
CA_BUNDLE = "/etc/ssl/certs/ca-certificates.crt"
MAX_LISTING = 4 * 1024 * 1024
METERS_PER_DEGREE = 111_320


def setting(env):
    value = (env.get("NEARBY_PLACES") or "none").strip()
    if value not in ("none", *HOSTS):
        raise ValueError("NEARBY_PLACES must be none, amazon or microsoft")
    return value


# --- Map squares --------------------------------------------------------

def cell_of(latitude, longitude):
    return math.floor(longitude / CELL), math.floor(latitude / CELL)


def cells_around(latitude, longitude, radius=RADIUS_M):
    """Every square within the radius, so a stop near an edge sees next door."""
    dlat = radius / METERS_PER_DEGREE
    dlon = dlat / max(math.cos(math.radians(latitude)), 0.05)
    x0, y0 = cell_of(latitude - dlat, longitude - dlon)
    x1, y1 = cell_of(latitude + dlat, longitude + dlon)
    columns = round(360 / CELL)
    # Wrap across the 180th meridian.
    return sorted({((x + columns // 2) % columns - columns // 2, y)
                   for x in range(x0, x1 + 1) for y in range(y0, y1 + 1)})


def boxes(cells):
    """Bounding boxes (west, south, east, north) covering the squares.

    Squares either side of the 180th meridian are not neighbours in the files,
    so they get their own box instead of one spanning the world.
    """
    result = []
    for side in ([c for c in cells if c[0] * CELL < -90], [c for c in cells if c[0] * CELL >= -90]):
        if side:
            xs, ys = [x for x, _ in side], [y for _, y in side]
            result.append((min(xs) * CELL, min(ys) * CELL, (max(xs) + 1) * CELL, (max(ys) + 1) * CELL))
    return result


def distance_m(lat1, lon1, lat2, lon2):
    dlon = (lon2 - lon1 + 180) % 360 - 180
    return METERS_PER_DEGREE * math.hypot(
        lat2 - lat1, dlon * math.cos(math.radians((lat1 + lat2) / 2)))


# --- Saved squares ------------------------------------------------------

class Store:
    """Downloaded squares. Everything here can be deleted and fetched again."""

    def __init__(self, path):
        self.path = path
        with closing(self._connect()) as conn, conn:
            conn.executescript("""
                CREATE TABLE IF NOT EXISTS cells (
                    x INTEGER NOT NULL, y INTEGER NOT NULL, release TEXT NOT NULL,
                    fetched_at REAL NOT NULL, PRIMARY KEY (x, y));
                CREATE TABLE IF NOT EXISTS items (
                    x INTEGER NOT NULL, y INTEGER NOT NULL, kind TEXT NOT NULL,
                    name TEXT NOT NULL, address TEXT NOT NULL,
                    latitude REAL NOT NULL, longitude REAL NOT NULL);
                CREATE INDEX IF NOT EXISTS items_cell ON items (x, y);
                CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
            """)

    def _connect(self):
        return sqlite3.connect(self.path, timeout=30)

    def catalog(self, host):
        with closing(self._connect()) as conn:
            row = conn.execute("SELECT value FROM meta WHERE key = ?", ("catalog-" + host,)).fetchone()
        return json.loads(row[0]) if row else None

    def ages(self, cells):
        with closing(self._connect()) as conn:
            rows = [conn.execute("SELECT fetched_at FROM cells WHERE x = ? AND y = ?", c).fetchone()
                    for c in cells]
        now = time.time()
        return {c: None if r is None else now - r[0] for c, r in zip(cells, rows, strict=True)}

    def save(self, host, cells, result):
        wanted = set(cells)
        rows = [(*cell, r["kind"], r["name"], r["address"], r["latitude"], r["longitude"])
                for r in result["rows"]
                if (cell := cell_of(r["latitude"], r["longitude"])) in wanted]
        now = time.time()
        with closing(self._connect()) as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            conn.execute("INSERT OR REPLACE INTO meta VALUES (?, ?)",
                         ("catalog-" + host, json.dumps(result["catalog"])))
            conn.executemany("DELETE FROM items WHERE x = ? AND y = ?", cells)
            conn.executemany("INSERT INTO items VALUES (?, ?, ?, ?, ?, ?, ?)", rows)
            conn.executemany("INSERT OR REPLACE INTO cells VALUES (?, ?, ?, ?)",
                             [(*c, result["catalog"]["release"], now) for c in cells])
            # SQLite reuses the freed pages, so the file stops growing here.
            while conn.execute("SELECT count(*) FROM items").fetchone()[0] > MAX_ITEMS:
                oldest = conn.execute(
                    "SELECT x, y FROM cells WHERE fetched_at < ? ORDER BY fetched_at LIMIT 1", (now,)
                ).fetchone()
                if oldest is None:
                    break
                conn.execute("DELETE FROM items WHERE x = ? AND y = ?", oldest)
                conn.execute("DELETE FROM cells WHERE x = ? AND y = ?", oldest)

    def nearby(self, cells, latitude, longitude):
        with closing(self._connect()) as conn:
            rows = [r for c in cells for r in conn.execute(
                "SELECT kind, name, address, latitude, longitude FROM items WHERE x = ? AND y = ?", c)]
        found = sorted(
            ((distance_m(latitude, longitude, lat, lon), kind, name, address)
             for kind, name, address, lat, lon in rows))
        places, seen, nearest = [], set(), None
        for meters, kind, name, address in found:
            if meters > RADIUS_M:
                break
            if kind == "address":
                nearest = nearest or {"address": address, "meters": round(meters)}
            elif len(places) < MAX_PLACES and (key := (name.casefold(), address.casefold())) not in seen:
                seen.add(key)
                places.append({"name": name, "address": address, "meters": round(meters)})
        return {"state": "ready", "places": places, "address": nearest}


# --- Lookups ------------------------------------------------------------

class Lookup:
    """Answers one stop at a time; at most one download runs at once."""

    def __init__(self, host, store, fetch=None):
        self.host, self.store = host, store
        self.fetch = fetch or run_fetch
        self._lock = threading.Lock()
        self._thread = None
        self._failed = {}

    def answer(self, latitude, longitude, download):
        cells = cells_around(latitude, longitude)
        ages = self.store.ages(cells)
        missing = [c for c, age in ages.items() if age is None]
        stale = [c for c, age in ages.items() if age is not None and not 0 <= age < SQUARE_MAX_AGE]
        if self.host == "none" or not download:
            return {"state": "missing"} if missing else self.store.nearby(cells, latitude, longitude)
        if not missing and not stale:
            return self.store.nearby(cells, latitude, longitude)
        wanted = tuple(sorted(missing + stale))
        with self._lock:
            now = time.monotonic()
            self._failed = {k: at for k, at in self._failed.items() if now - at < FAILURE_PAUSE}
            if wanted in self._failed:
                # An old square is better than nothing when its refresh fails.
                return {"state": "failed"} if missing else self.store.nearby(cells, latitude, longitude)
            if self._thread is None or not self._thread.is_alive():
                self._thread = threading.Thread(target=self._download, args=(wanted,), daemon=True)
                self._thread.start()
        # Also when another area is downloading: the caller asks again, and
        # this one starts when that one ends.
        return {"state": "downloading"}

    def _download(self, cells):
        started = time.monotonic()
        try:
            result = self.fetch(self.host, self.store.catalog(self.host), boxes(cells))
            self.store.save(self.host, list(cells), result)
        except Exception as exc:
            with self._lock:
                self._failed[cells] = time.monotonic()
            # Never the squares: they would put the area of a stop in the log.
            LOG.warning("Map download failed after %.0f s (%s)", time.monotonic() - started,
                        exc if isinstance(exc, FetchError) else type(exc).__name__)
        else:
            LOG.info("Map download finished in %.0f s (%d records, release %s)",
                     time.monotonic() - started, len(result["rows"]), result["catalog"]["release"])


class FetchError(Exception):
    """A fixed message that is safe to log."""


def run_fetch(host, catalog, areas):
    process = subprocess.Popen(
        [sys.executable, "-I", os.path.abspath(__file__), "--fetch"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        output, _ = process.communicate(
            json.dumps({"host": host, "catalog": catalog, "areas": areas}).encode(), FETCH_TIMEOUT)
    except subprocess.TimeoutExpired:
        raise FetchError("timed out") from None
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        process.stdin.close()
        process.stdout.close()
    if process.returncode:
        raise FetchError("the map reader stopped")
    result = json.loads(output)
    if "error" in result:
        raise FetchError(result["error"])
    return result


# --- Child process: the only code that uses the network -----------------

class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _list(host, prefix, *, folders=False):
    """Names under a prefix of the public bucket, relative to the release root."""
    root = "release/" if host == "amazon" else ""
    query = ("?list-type=2" if host == "amazon" else "?restype=container&comp=list")
    query += ("&delimiter=/" if folders else "") + "&prefix=" + quote(root + prefix, safe="")
    # No ambient proxy and no redirects: only the chosen host is contacted.
    with build_opener(ProxyHandler({}), NoRedirect()).open(HOSTS[host] + query, timeout=20) as response:
        raw = response.read(MAX_LISTING + 1)
    if len(raw) > MAX_LISTING:
        raise FetchError("the file list is too large")
    text = raw.decode("utf-8")
    if "<IsTruncated>true<" in text or re.search(r"<NextMarker>[^<]", text):
        raise FetchError("the file list is incomplete")
    names = re.findall(r"<(?:Key|Name|Prefix)>([^<]+)</(?:Key|Name|Prefix)>", text)
    return [n[len(root):] for n in names if n.startswith(root)]


def newest_release(host):
    """(release, {type: [file, ...]}) for the newest complete release."""
    releases = {n.rstrip("/") for n in _list(host, "", folders=True)}
    releases = sorted((r for r in releases if RELEASE_RE.fullmatch(r)),
                      key=lambda r: tuple(int(p) for p in re.split(r"[-.]", r)), reverse=True)
    for release in releases[:3]:
        files = {kind: sorted(n for n in _list(host, f"{release}/{theme}") if FILE_RE.fullmatch(n))
                 for kind, theme in THEMES.items()}
        if all(files.values()):
            return release, files
    raise FetchError("no usable map release was found")


def connect(host):
    import duckdb

    config = {
        # httpfs is installed when the image is built. Nothing is fetched here.
        "autoinstall_known_extensions": "false", "autoload_known_extensions": "false",
        "allow_community_extensions": "false",
        "allow_persistent_secrets": "false",
        "memory_limit": "768MB", "threads": "4", "temp_directory": "",
    }
    if os.environ.get("DUCKDB_EXTENSIONS"):
        config["extension_directory"] = os.environ["DUCKDB_EXTENSIONS"]
    conn = duckdb.connect(config=config)
    if HOSTS[host].startswith("https://"):
        conn.execute("LOAD httpfs")
        conn.execute("SET http_timeout = 30")
        conn.execute("SET ca_cert_file = ?", [CA_BUNDLE])
    # DuckDB itself then refuses every other address and every local file.
    conn.execute("SET allowed_directories = ?", [[HOSTS[host]]])
    conn.execute("SET allowed_paths = ?", [[CA_BUNDLE]])
    conn.execute("SET enable_external_access = false")
    conn.execute("SET enable_progress_bar = false")
    conn.execute("SET lock_configuration = true")
    return conn


def index_files(conn, host, files):
    """[file, west, south, east, north] for each file, from the file footers."""
    def bound(edge, stat):
        pick = "min" if stat == "min" else "max"
        return (f"{pick}(CASE WHEN path_in_schema = 'bbox, {edge}' "
                f"THEN stats_{stat}_value::DOUBLE END)")

    rows = conn.execute(
        f"SELECT file_name, {bound('xmin', 'min')}, {bound('ymin', 'min')}, "
        f"{bound('xmax', 'max')}, {bound('ymax', 'max')} "
        "FROM parquet_metadata(?) GROUP BY file_name ORDER BY file_name",
        [[HOSTS[host] + _remote(host, f) for f in files]]).fetchall()
    if len(rows) != len(files) or any(None in r for r in rows):
        raise FetchError("the map files have an unexpected layout")
    root = HOSTS[host] + _remote(host, "")
    return [[r[0][len(root):], *r[1:]] for r in rows]


def _remote(host, name):
    return ("release/" if host == "amazon" else "") + name


QUERIES = {
    # A place without a street still has a name and a town.
    "place": """
        SELECT names.primary, addresses[1].freeform, addresses[1].locality,
               addresses[1].region, addresses[1].postcode, addresses[1].country,
               (bbox.ymin + bbox.ymax) / 2, (bbox.xmin + bbox.xmax) / 2
        FROM read_parquet(?)
        WHERE bbox.xmin BETWEEN ? AND ? AND bbox.ymin BETWEEN ? AND ?
          AND names.primary IS NOT NULL AND confidence >= {confidence}
          AND operating_status IS DISTINCT FROM 'permanently_closed'
        LIMIT {limit}""",
    "address": """
        SELECT number, street, unit,
               coalesce(postal_city, CASE WHEN len(address_levels) > 1 THEN address_levels[-1].value END),
               address_levels[1].value, postcode, country,
               (bbox.ymin + bbox.ymax) / 2, (bbox.xmin + bbox.xmax) / 2
        FROM read_parquet(?)
        WHERE bbox.xmin BETWEEN ? AND ? AND bbox.ymin BETWEEN ? AND ?
          AND number IS NOT NULL AND street IS NOT NULL
        LIMIT {limit}""",
}


def read_area(conn, host, kind, index, area):
    west, south, east, north = area
    names = [f for f, w, s, e, n in index if w <= east and e >= west and s <= north and n >= south]
    if not names:
        return []
    pad = 1e-6    # a point stored exactly on an edge belongs to either square
    query = QUERIES[kind].format(confidence=MIN_CONFIDENCE, limit=MAX_ROWS + 1)
    rows = conn.execute(query, [[HOSTS[host] + _remote(host, f) for f in names],
                                west - pad, east + pad, south - pad, north + pad]).fetchall()
    if len(rows) > MAX_ROWS:
        raise FetchError("the area holds too many records")
    return [r for r in (record(kind, row) for row in rows) if r]


def clean(value, limit=200):
    """One line of plain text; Overture values come from many sources."""
    if value is None:
        return ""
    text = "".join(c if c.isprintable() else " " for c in str(value))
    return " ".join(text.split())[:limit]


def calm(text):
    """Address sources often shout: HISTORIC HIGHWAY becomes Historic Highway."""
    return " ".join(w.capitalize() if len(w) > 2 and w.isupper() else w for w in text.split())


def address_line(street, city, region, postcode, country):
    region = region.rpartition("-")[2] if re.fullmatch(r"[A-Z]{2}-[A-Z0-9]{1,3}", region) else region
    if country == "US":
        tail = [city, f"{region} {postcode[:5]}".strip()]
    else:
        tail = [city, region, postcode, country]
    return ", ".join(part for part in [street, *tail] if part)


def record(kind, row):
    *text, latitude, longitude = row
    text = [clean(v) for v in text]
    if kind == "place":
        name, street, city, region, postcode, country = text
        address = address_line(street, city, region, postcode, country)
    else:
        number, street, unit, city, region, postcode, country = text
        name = ""
        line = calm(f"{number} {street}") + (f" {unit}" if unit else "")
        address = address_line(line, calm(city), region, postcode, country)
    if (kind == "place" and not name) or latitude is None or longitude is None:
        return None
    return {"kind": kind, "name": name, "address": address, "latitude": latitude, "longitude": longitude}


def fetch(host, catalog, areas):
    """Download the areas. Returns their rows and the release details to keep."""
    conn = connect(host)
    if not catalog or not 0 <= time.time() - catalog["checked_at"] < RELEASE_CHECK:
        release, files = newest_release(host)
        if catalog and catalog["release"] == release:
            catalog = {**catalog, "checked_at": time.time()}
        else:
            catalog = {"release": release, "checked_at": time.time(),
                       "files": {kind: index_files(conn, host, names) for kind, names in files.items()}}
    rows = [row for kind in THEMES for area in areas
            for row in read_area(conn, host, kind, catalog["files"][kind], area)]
    return {"catalog": catalog, "rows": rows}


def fetch_main():
    """Private pipes only: positions never enter arguments or logs."""
    request = json.load(sys.stdin)
    try:
        result = fetch(request["host"], request["catalog"], request["areas"])
    except FetchError as exc:
        result = {"error": str(exc)}
    except Exception as exc:
        # DuckDB and HTTP messages can name the file read; keep the type only.
        result = {"error": type(exc).__name__}
    json.dump(result, sys.stdout)


# --- HTTP ---------------------------------------------------------------

def handler(lookup, version):
    class Handler(BaseHTTPRequestHandler):
        timeout = 15

        def reply(self, status, body):
            raw = json.dumps(body).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self):
            if self.path != "/health":
                return self.reply(404, {"error": "not found"})
            self.reply(200, {"service": "mileage-places", "status": "ok",
                             "version": version, "host": lookup.host})

        def do_POST(self):
            if self.path != "/nearby":
                return self.reply(404, {"error": "not found"})
            try:
                size = int(self.headers.get("Content-Length", ""))
                if not 0 < size <= 1024:
                    raise ValueError
                body = json.loads(self.rfile.read(size))
                position = body["latitude"], body["longitude"]
                if (any(isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v)
                        for v in position)
                        or abs(position[0]) > 85 or abs(position[1]) > 180
                        or not isinstance(body["download"], bool)):
                    raise ValueError
                wanted = body["host"]
            except (ValueError, KeyError, TypeError):
                return self.reply(400, {"error": "bad request"})
            if wanted != lookup.host:
                # One of the two containers has an old setting. Never use a
                # host the trip page doesn't name.
                return self.reply(409, {"error": "different map host"})
            try:
                self.reply(200, lookup.answer(*position, body["download"]))
            except sqlite3.Error as exc:
                LOG.error("Saved map squares are unavailable (%s)", type(exc).__name__)
                self.reply(503, {"error": "storage"})

        def log_message(self, *args):
            pass    # request lines are not needed, and failures are logged above

    return Handler


def main():
    logging.basicConfig(level=logging.INFO, format="%(asctime)s | %(levelname)s | %(message)s")
    from common.version import server_version

    host = setting(os.environ)
    store = Store(Path(os.environ.get("PLACES_CACHE", "/cache")) / "places.db")
    LOG.info("Nearby places: %s", "off" if host == "none" else f"on, map host {host}")
    ThreadingHTTPServer(("0.0.0.0", PORT), handler(Lookup(host, store), server_version())).serve_forever()


if __name__ == "__main__":
    fetch_main() if sys.argv[1:] == ["--fetch"] else main()
