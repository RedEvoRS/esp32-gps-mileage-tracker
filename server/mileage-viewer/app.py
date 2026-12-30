"""
Mileage Tracker Viewer + Export Service

Reads the GPX trips and JSON summaries written by mileage-ingest and
provides a small web UI to:

  - list every trip with its date, distance, and duration
  - open a trip on an OpenStreetMap map (Leaflet) to audit the track
    for GPS errors
  - annotate each trip with a purpose (business / personal / other) and
    a free-text note and destination
  - select a local calendar year and export trips and totals to CSV or XLSX
  - inspect device health and diagnostic history at /device-health
  - (admin) remove a trip from the log and restore it, at /admin/removed
  - (admin) review a year's log and close or reopen it for edits, at /admin/year/<YYYY>

Design notes:
  - The GPX/JSON files are the immutable source of truth and are mounted
    read-only. This service never writes to them.
  - This service owns annotations.db (SQLite), including annotations and
    merge membership keyed by relative path "YYYY-MM/<id>". If that DB is lost, every
    trip still lists and maps fine -- annotations and merges are gone.
  - Removing a trip from the log is a row in annotations.db (trip_removals),
    never a change under the data root: the files stay, and a restore is
    deleting the row. _load_trips() is the one place removed trips leave the
    log, so the list, totals, exports and merge suggestions all agree.
  - A closed year is a tax_years row. While it exists, annotate, merge,
    undo merge, remove and restore refuse trips in that year (409) for both
    roles; viewing, exports and place lookup are untouched.
  - Trips are identified in URLs by <ym>/<id> (e.g. 2026-04/2026-04-14...).
    Both components are strictly validated to prevent path traversal.

Authentication:
  - The environment login is the admin; everyday editor logins live in
    annotations.db. Roles are resolved from current server state on every
    request. All registered private endpoints declare their allowed roles.
    Passwords are stored only as hashes, never as plaintext.
  - Sessions are signed with VIEWER_SECRET_KEY. That key MUST be supplied
    from the environment and be stable: gunicorn runs 2 workers with 4
    threads each. A per-process random key would mean a session minted by
    worker A is rejected by worker B.
  - A session is tied to the password hash it logged in under, so setting
    a new VIEWER_PASSWORD_HASH logs out everyone already logged in.
  - Repeated failed logins lock out the source IP. The counter lives in
    SQLite rather than process memory so all workers and threads share it.
  - This remains a private-network tool. Direct HTTP is the default;
    HTTPS through a trusted reverse proxy can opt into Secure cookies.
"""

import csv
import errno
import hmac
import io
import ipaddress
import os
import stat
import re
import secrets
import sqlite3
import sys
import time
import json
import math
import unicodedata
from threading import Lock
from urllib.parse import quote_from_bytes, unquote, urlsplit
from xml.parsers import expat
from contextlib import closing, contextmanager
from datetime import datetime, timedelta, timezone
from pathlib import Path
from zlib import adler32
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError

from flask import (
    Flask,
    g,
    abort,
    jsonify,
    redirect,
    render_template_string,
    request,
    send_file,
    session,
    url_for,
)
from openpyxl import Workbook
from openpyxl.cell.cell import ILLEGAL_CHARACTERS_RE
from werkzeug.security import check_password_hash, generate_password_hash
from werkzeug.exceptions import HTTPException

# Support source-tree importlib tests and the container's flat /app layout.
for import_root in (Path(__file__).resolve().parent.parent, Path(__file__).resolve().parent):
    if str(import_root) not in sys.path:
        sys.path.insert(0, str(import_root))

from common.version import server_version
from common.settings import boolean, map_tiles, trusted_proxies, viewer_cookie_secure
from common.trip_publication import trip_publication_lock
from common.trip_summary import distance_sides

from common.diagnostics import CatalogError, is_device_retired, load_catalog, read_retired_devices
from geocoding import Geocoder, GeocodeError
from diagnostics_settings import DiagnosticsSettings, WARNING as SETTINGS_WARNING
import known_places
from nearby import Nearby, NearbyError
import trip_log
import trip_merges
import users

try:
    DIAGNOSTICS_CATALOG = load_catalog()
except CatalogError as exc:
    raise RuntimeError("Cannot start viewer: missing or invalid diagnostics catalog.json") from exc
DIAGNOSTICS_CODES = {row["code"]: row for row in DIAGNOSTICS_CATALOG["codes"]}
DIAGNOSTICS_SEVERITIES = ("info", "warning", "error", "critical")
DIAGNOSTICS_PAGE_SIZE = 50
TRIP_HISTORY_PAGE_SIZE = 50


# ---------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------
DATA_ROOT = Path(os.environ.get("INGEST_DATA_ROOT", "/data"))
DB_PATH = Path(os.environ.get("VIEWER_DB_PATH", "/db/annotations.db"))
DIAGNOSTICS_SETTINGS = DiagnosticsSettings(DB_PATH)
GEOCODER = Geocoder(DB_PATH)
NEARBY = Nearby()

# --- Display timezone -----------------------------------------------
# Trips are STORED in UTC (that's what the GPX carries and what the
# ingest summary records). Everything a human reads -- the trip list,
# the detail heading, both exports -- is rendered in local time, because
# the artifact this produces is an IRS mileage record and "what day was
# that drive" has to match the day you actually drove.
#
# Must be a named IANA zone, never a fixed offset: most zones observe
# DST, so a hardcoded -08:00 would be an hour wrong for half the year.
# It comes from DISPLAY_TZ in .env, which install.sh asks for. There's no
# default, because whichever zone was guessed would be wrong for someone.
DISPLAY_TZ_NAME = os.environ.get("DISPLAY_TZ", "").strip()
if not DISPLAY_TZ_NAME:
    raise RuntimeError(
        "DISPLAY_TZ is not set. Set it in .env to your IANA timezone, e.g. "
        "DISPLAY_TZ=America/Chicago (install.sh asks for it), then run "
        "docker compose up -d."
    )

try:
    DISPLAY_TZ = ZoneInfo(DISPLAY_TZ_NAME)
except ZoneInfoNotFoundError as exc:  # pragma: no cover - environment fault
    # Fail loudly at import. Silently falling back to UTC would reintroduce
    # the exact off-by-a-day bug this exists to prevent, and it would do it
    # invisibly.
    raise RuntimeError(
        f"Timezone database missing or {DISPLAY_TZ_NAME!r} is not a valid "
        "IANA zone. The 'tzdata' package is in requirements.txt for this "
        "reason -- rebuild the image (docker compose build mileage-viewer)."
    ) from exc

# --- Authentication -------------------------------------------------
VIEWER_USERNAME = os.environ.get("VIEWER_USERNAME", "").strip()
VIEWER_PASSWORD_HASH = os.environ.get("VIEWER_PASSWORD_HASH", "").strip()
VIEWER_SECRET_KEY = os.environ.get("VIEWER_SECRET_KEY", "").strip()
try:
    VIEWER_TRUSTED_PROXIES = trusted_proxies(os.environ.get("VIEWER_TRUSTED_PROXIES", ""))
    GEOCODER_AUTO_LOOKUP = boolean(
        {"VIEWER_GEOCODER_AUTO_LOOKUP": os.environ.get("VIEWER_GEOCODER_AUTO_LOOKUP", "") or "false"},
        "VIEWER_GEOCODER_AUTO_LOOKUP", "false")
    VIEWER_COOKIE_SECURE = viewer_cookie_secure(os.environ.get("VIEWER_COOKIE_SECURE", ""))
    MAP_TILE_URL, MAP_TILE_ATTRIBUTION = map_tiles(
        os.environ.get("MAP_TILE_URL", ""), os.environ.get("MAP_TILE_ATTRIBUTION", ""))
except ValueError as exc:
    raise RuntimeError("mileage-viewer refusing to start: " + str(exc)) from exc

# Per worker process: warn once for each of the first 256 untrusted peers.
# Stop adding/logging at the cap, so a flood cannot grow memory or logs forever.
_PROXY_WARNING_CAP = 256
_proxy_warning_peers = set()
_proxy_warning_lock = Lock()

# Lockout policy: after MAX_FAILS bad passwords from one IP, refuse that
# IP for LOCKOUT_MINUTES regardless of whether the next guess is correct.
# A quiet LOCKOUT_MINUTES without a failure resets the count on the next one.
MAX_FAILS = 5
LOCKOUT_MINUTES = 15

# Only /health and the login page itself are reachable without a session.
# /health stays open for Docker and reports the public server build version.
# Everything else -- including /static and GPX files -- needs a session.
PUBLIC_ENDPOINTS = {"health", "login"}

# Keep all role decisions here. New endpoints are denied until declared.
ENDPOINT_ROLES = {
    "static": {"admin", "editor"},
    "index": {"admin", "editor"},
    "trip_view": {"admin", "editor"},
    "trip_gpx": {"admin", "editor"},
    "annotate": {"admin", "editor"},
    "lookup_place": {"admin", "editor"},
    "nearby_places": {"admin", "editor"},
    "merge_trip": {"admin", "editor"},
    "split_trip": {"admin", "editor"},
    "undo_unused_merge": {"admin"},
    "discard_damaged_merge": {"admin"},
    "export_csv": {"admin", "editor"},
    "export_xlsx": {"admin", "editor"},
    "device_health": {"admin", "editor"},
    "logout": {"admin", "editor"},
    "admin": {"admin"},
    "admin_removed": {"admin"},
    "admin_history": {"admin"},
    "admin_year": {"admin"},
    "close_year": {"admin"},
    "reopen_year": {"admin"},
    "remove_trip": {"admin"},
    "restore_trip": {"admin"},
    "restore_moved_removal": {"admin"},
    "account_password": {"admin", "editor"},
}
DUMMY_PASSWORD_HASH = generate_password_hash(secrets.token_urlsafe(32))


def _startup_check():
    """Refuse to boot misconfigured rather than boot without a password.

    A viewer that silently starts with auth broken is worse than one that
    doesn't start at all, because you'd never notice.
    """
    problems = []
    if not VIEWER_USERNAME:
        problems.append("VIEWER_USERNAME is not set.")
    if not VIEWER_PASSWORD_HASH:
        problems.append("VIEWER_PASSWORD_HASH is not set.")
    elif "$" not in VIEWER_PASSWORD_HASH:
        # A werkzeug hash always contains '$' separators. If they're gone,
        # something ate them -- almost always shell or Compose variable
        # expansion on an unquoted value in viewer.env.
        problems.append(
            "VIEWER_PASSWORD_HASH looks mangled (no '$' found). Wrap the "
            "value in single quotes in viewer.env, e.g. "
            "VIEWER_PASSWORD_HASH='scrypt:32768:8:1$...'"
        )
    if len(VIEWER_SECRET_KEY) < 32:
        problems.append(
            "VIEWER_SECRET_KEY must be set to at least 32 characters "
            "(generate with: openssl rand -hex 32)."
        )
    if problems:
        raise RuntimeError(
            "mileage-viewer refusing to start:\n  - " + "\n  - ".join(problems)
        )

# These are user classifications for recordkeeping, not tax determinations.
CATEGORIES = ("business", "personal", "other")

# Display-only threshold: trips below this counted distance get a "Short"
# badge so driveway moves and GPS false starts are easy to spot.
SHORT_TRIP_MILES = 0.1
SHORT_TRIP_TITLE = (
    f"Under {SHORT_TRIP_MILES:g} mi. This may not be a real drive; remove it if it isn't."
)

# A note or destination is a sentence, not a document. The cap also keeps every
# saved value inside one XLSX cell (32,767 characters) with room to spare.
ANNOTATION_MAX_CHARS = 2000
XLSX_CELL_MAX_CHARS = 32767
# What XML 1.0 can't hold: openpyxl's own list of control characters, plus
# lone surrogates and U+FFFE/U+FFFF, which openpyxl lets through into a
# workbook that then can't be opened.
XML_ILLEGAL_RE = re.compile(ILLEGAL_CHARACTERS_RE.pattern + r"|[\ud800-\udfff\ufffe\uffff]")


def _annotation_text_problem(label, text):
    """Why a typed note or destination can't be saved, or None.

    It never strips anything: the user is told, so nothing they typed changes
    without them knowing.
    """
    if len(text) > ANNOTATION_MAX_CHARS:
        return (f"The {label} is {len(text)} characters long; the limit is "
                f"{ANNOTATION_MAX_CHARS}. Shorten it and save again.")
    bad = XML_ILLEGAL_RE.search(text)
    if bad:
        return (f"The {label} contains a control character (U+{ord(bad.group()):04X}) that "
                "spreadsheets can't hold. Remove it (often a stray paste from another "
                "program) and save again.")
    return None

_startup_check()

app = Flask(__name__)
app.secret_key = VIEWER_SECRET_KEY
app.config.update(
    SESSION_COOKIE_NAME="mileage_session",
    SESSION_COOKIE_HTTPONLY=True,
    SESSION_COOKIE_SAMESITE="Lax",
    # Direct HTTP on the LAN remains the default.
    # For HTTPS through a reverse proxy, opt in with VIEWER_COOKIE_SECURE=true.
    SESSION_COOKIE_SECURE=VIEWER_COOKIE_SECURE,
    PERMANENT_SESSION_LIFETIME=timedelta(days=30),
    # POST bodies hold login fields or short trip annotations. Anything larger
    # is either a mistake or an attack.
    MAX_CONTENT_LENGTH=64 * 1024,
)


# ---------------------------------------------------------------------
# Annotations database (the only thing this service writes)
# ---------------------------------------------------------------------


def init_db():
    DB_PATH.parent.mkdir(parents=True, exist_ok=True)
    # closing() actually closes the connection on exit; sqlite3's own
    # context manager only commits/rolls back the transaction.
    # Match the other viewer writers: concurrent requests may queue behind a
    # merge refresh, so use 30 s consistently rather than SQLite's 5 s default.
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        # Multiple Gunicorn workers can start together. Serialize the schema
        # check and migration so neither tries to add the same column twice.
        conn.execute("BEGIN IMMEDIATE")
        conn.execute(
            """
            CREATE TABLE IF NOT EXISTS annotations (
                trip_key    TEXT PRIMARY KEY,
                category    TEXT,
                purpose_note TEXT,
                updated_at  TEXT
            )
            """
        )
        columns = {row[1] for row in conn.execute("PRAGMA table_info(annotations)")}
        if "destination" not in columns:
            conn.execute("ALTER TABLE annotations ADD COLUMN destination TEXT NOT NULL DEFAULT ''")
        users.init_schema(conn)
        DiagnosticsSettings.init_schema(conn)
        Geocoder.init_schema(conn)
        known_places.init_schema(conn)
        trip_merges.init_schema(conn)
        trip_log.init_schema(conn)
        # Failed-login tracking. This lives in SQLite, not in a module
        # global, because gunicorn runs 2 workers with 4 threads each. A counter
        # per worker would give an attacker MAX_FAILS attempts per worker and
        # reset every restart.
        conn.execute(
            """
            CREATE TABLE IF NOT EXISTS login_attempts (
                ip           TEXT PRIMARY KEY,
                fails        INTEGER NOT NULL DEFAULT 0,
                locked_until TEXT
            )
            """
        )
        columns = {row[1] for row in conn.execute("PRAGMA table_info(login_attempts)")}
        if "last_failed_at" not in columns:
            # Existing failures have no known age. Treat them as stale at the
            # next failure, but preserve any active lock until its expiry.
            conn.execute("ALTER TABLE login_attempts ADD COLUMN last_failed_at TEXT")
        # Which usernames the failures in login_attempts.fails were against.
        # A success may only subtract its own username's share; login_attempts
        # stays the per-IP count and lock, so clearing it unlocks everyone.
        conn.execute(
            """
            CREATE TABLE IF NOT EXISTS login_attempt_names (
                ip    TEXT NOT NULL,
                name  TEXT NOT NULL,
                fails INTEGER NOT NULL,
                PRIMARY KEY (ip, name)
            )
            """
        )


def get_annotations():
    """Return categories, notes and destinations keyed by trip path."""
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        conn.row_factory = sqlite3.Row
        rows = conn.execute(
            "SELECT trip_key, category, purpose_note, destination FROM annotations"
        ).fetchall()
    return {r["trip_key"]: dict(r) for r in rows}


def upsert_annotation(trip_key, category, purpose_note, destination=""):
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.execute(
            """
            INSERT INTO annotations (trip_key, category, purpose_note, destination, updated_at)
            VALUES (?, ?, ?, ?, ?)
            ON CONFLICT(trip_key) DO UPDATE SET
                category = excluded.category,
                purpose_note = excluded.purpose_note,
                destination = excluded.destination,
                updated_at = excluded.updated_at
            """,
            (trip_key, category, purpose_note, destination, datetime.now(timezone.utc).isoformat()),
        )


# ---------------------------------------------------------------------
# Authentication
# ---------------------------------------------------------------------


def _client_ip():
    """Use XFF only from a trusted peer, stopping at the rightmost outsider.

    Ignore invalid entries. Missing/invalid/all-trusted chains fall back to
    the direct peer, preserving a stable lockout key instead of trusting a
    caller-supplied leftmost value. Cache per request to warn at most once.
    """
    if "client_ip" in g:
        return g.client_ip
    peer = request.remote_addr or "unknown"
    forwarded = request.headers.getlist("X-Forwarded-For")
    try:
        peer_addr = ipaddress.ip_address(peer)
    except ValueError:
        peer_addr = None
    trusted = peer_addr is not None and _trusted_proxy(peer_addr)
    if forwarded and not trusted and peer_addr is not None:
        with _proxy_warning_lock:
            warn = (peer not in _proxy_warning_peers
                    and len(_proxy_warning_peers) < _PROXY_WARNING_CAP)
            if warn:
                _proxy_warning_peers.add(peer)
        if warn:
            app.logger.warning(
                "Ignoring X-Forwarded-For from untrusted peer %s; add it to "
                "VIEWER_TRUSTED_PROXIES if it is your proxy", peer)
    resolved = peer
    if trusted:
        for item in reversed(",".join(forwarded).split(",")):
            try:
                if "%" in item:
                    continue
                addr = ipaddress.ip_address(item.strip())
            except ValueError:
                continue
            if not _trusted_proxy(addr):
                resolved = str(addr)
                break
    g.client_ip = resolved
    return resolved


def _trusted_proxy(addr):
    return any(addr in network for network in VIEWER_TRUSTED_PROXIES)


def _lock_seconds_remaining(ip):
    """Seconds this IP is still locked out for; 0 if it may try again."""
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        row = conn.execute(
            "SELECT locked_until FROM login_attempts WHERE ip = ?", (ip,)
        ).fetchone()
    if not row or not row[0]:
        return 0
    try:
        until = datetime.fromisoformat(row[0])
    except ValueError:
        return 0
    remaining = (until - datetime.now(timezone.utc)).total_seconds()
    return int(remaining) if remaining > 0 else 0


def _failure_name(username):
    # Case-insensitive, and bounded so a flood of long names can't grow a row.
    return (username or "").casefold()[:128]


def _record_failure(ip, username=""):
    """Count a bad password and lock the IP once it hits MAX_FAILS.

    The lock and total are per IP, whichever username was tried; the name
    is kept only so a later success can subtract its own failures. A pause of
    LOCKOUT_MINUTES since the last failure starts the count and names afresh.
    """
    name = _failure_name(username)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        # Reserve the writer before reading: workers must not both read
        # the same count, then overwrite each other's increment.
        conn.execute("BEGIN IMMEDIATE")
        now = datetime.now(timezone.utc)
        row = conn.execute(
            "SELECT fails, locked_until, last_failed_at FROM login_attempts WHERE ip = ?", (ip,)
        ).fetchone()
        # Another request may have established the lock while this request
        # was checking its password. Its failure must not clear that lock.
        if row and row[1] and datetime.fromisoformat(row[1]) > now:
            return
        if row and (row[2] is None or datetime.fromisoformat(row[2]) <=
                    now - timedelta(minutes=LOCKOUT_MINUTES)):
            row = None
        if not row:
            # Name counts only describe a login_attempts row. A manual
            # DELETE FROM login_attempts leaves them behind; drop them so
            # they can't be subtracted from failures counted after the unlock.
            # The same applies when the whole count expires after a quiet gap.
            conn.execute("DELETE FROM login_attempt_names WHERE ip = ?", (ip,))
        fails = (row[0] if row else 0) + 1
        if fails >= MAX_FAILS:
            locked_until = (now + timedelta(minutes=LOCKOUT_MINUTES)).isoformat()
            fails = 0  # start a fresh count once the lock expires
            conn.execute("DELETE FROM login_attempt_names WHERE ip = ?", (ip,))
        else:
            locked_until = None
            conn.execute(
                """
                INSERT INTO login_attempt_names (ip, name, fails) VALUES (?, ?, 1)
                ON CONFLICT(ip, name) DO UPDATE SET fails = fails + 1
                """,
                (ip, name),
            )
        conn.execute(
            """
            INSERT INTO login_attempts (ip, fails, locked_until, last_failed_at)
            VALUES (?, ?, ?, ?)
            ON CONFLICT(ip) DO UPDATE SET
                fails = excluded.fails,
                locked_until = excluded.locked_until,
                last_failed_at = excluded.last_failed_at
            """,
            (ip, fails, locked_until, now.isoformat()),
        )


def _clear_failures(ip, username, *, conn=None):
    """Forget this IP's failures against `username` only.

    Anyone who holds one valid login could otherwise reset the count between
    guesses at another account's password. Failures against other names (or
    unknown ones) keep counting toward the IP's lock.

    Returns False, clearing nothing, if the IP is locked: the lock can appear
    while a login's slow password hash is running, and that login must not
    still get a session. Password changes pass their writer transaction so
    that the lock check, clearing and password update happen together.
    """
    if conn is None:
        with closing(sqlite3.connect(DB_PATH, timeout=30)) as writer, writer:
            writer.execute("BEGIN IMMEDIATE")
            return _clear_failures(ip, username, conn=writer)

    name = _failure_name(username)
    row = conn.execute(
        "SELECT fails, locked_until FROM login_attempts WHERE ip = ?", (ip,)
    ).fetchone()
    if not row:
        conn.execute("DELETE FROM login_attempt_names WHERE ip = ?", (ip,))
        return True
    if row[1] and datetime.fromisoformat(row[1]) > datetime.now(timezone.utc):
        return False  # a lock set by a concurrent request stands
    own = conn.execute(
        "SELECT fails FROM login_attempt_names WHERE ip = ? AND name = ?", (ip, name)
    ).fetchone()
    if not own:
        return True
    conn.execute("DELETE FROM login_attempt_names WHERE ip = ? AND name = ?", (ip, name))
    fails = max(0, row[0] - own[0])
    if fails:
        conn.execute("UPDATE login_attempts SET fails = ? WHERE ip = ?", (fails, ip))
    else:
        conn.execute("DELETE FROM login_attempts WHERE ip = ?", (ip,))
        conn.execute("DELETE FROM login_attempt_names WHERE ip = ?", (ip,))
    return True


def _safe_equal(a, b):
    """Constant-time string comparison that accepts any input.

    hmac.compare_digest raises TypeError on str containing non-ASCII
    characters, which turned a username like "phíl" into a 500. Comparing
    the UTF-8 bytes keeps it constant-time and makes it a plain mismatch.
    """
    return hmac.compare_digest(a.encode("utf-8"), b.encode("utf-8"))


def _csrf_token():
    """Per-session CSRF token, minted lazily and reused."""
    token = session.get("csrf")
    if not token:
        token = secrets.token_urlsafe(32)
        session["csrf"] = token
    return token


def _password_tag():
    """Short HMAC of the password hash, stored in the session at login.

    A session counts only while its tag matches, so a new
    VIEWER_PASSWORD_HASH logs out every existing session, not just future
    logins. Keyed with the secret key because the session cookie is signed
    but readable, and it shouldn't carry anything derived from the hash
    alone. The signature already stops forgery, so 128 bits is plenty.
    """
    return hmac.new(
        VIEWER_SECRET_KEY.encode("utf-8"),
        VIEWER_PASSWORD_HASH.encode("utf-8"),
        "sha256",
    ).hexdigest()[:32]


def _is_logged_in():
    # The cookie identifies a session, never grants a role on its own.
    g.role = None
    g.user = None
    if session.get("kind") == "editor":
        username = session.get("user", "")
        try:
            users.validate_username(username, VIEWER_USERNAME)
        except users.UserError:
            return False
        user = users.get_user(DB_PATH, username)
        if (user is not None and not user["disabled"]
                and _safe_equal(session.get("pw_tag", ""), users.session_tag(VIEWER_SECRET_KEY, user))):
            g.role, g.user = "editor", user["username"]
            return True
        return False
    if (bool(VIEWER_USERNAME) and session.get("user") == VIEWER_USERNAME
            and _safe_equal(session.get("pw_tag", ""), _password_tag())):
        g.role, g.user = "admin", VIEWER_USERNAME
        return True
    return False


def _valid_csrf():
    sent = request.form.get("csrf_token", "")
    expected = session.get("csrf", "")
    # Empty strings must not authenticate a request with no prior session.
    # Compare bytes so malformed non-ASCII input is rejected, not a 500.
    return bool(sent and expected) and _safe_equal(sent, expected)


def _safe_next(target):
    """Only allow same-site relative redirects after login.

    Rejects absolute URLs, protocol-relative '//evil.com', backslashes and
    control characters (raw or percent-encoded). Werkzeug builds the Location
    header with urlsplit(), which silently drops tabs and newlines, so
    a tab after the first slash would otherwise become '//evil.com'. The result is
    parsed the same way and must be a plain path with no scheme or host.
    """
    if not target:
        return None
    for text in (target, unquote(target)):
        if "\\" in text or any(unicodedata.category(c) == "Cc" or (c.isspace() and c != " ") for c in text):
            return None
    if not target.startswith("/") or target.startswith("//"):
        return None
    parts = urlsplit(target)
    if parts.scheme or parts.netloc or not parts.path.startswith("/") or parts.path.startswith("//"):
        return None
    return target


@app.after_request
def _security_headers(response):
    """Refuse framing (clickjacking) and content sniffing on every response.

    A page from the same site (another app on this host, or the same home
    domain) would otherwise be able to frame a viewer page under the admin's
    session cookie and steer their clicks onto its real forms. An existing
    Content-Security-Policy is kept: frame-ancestors is merged into it.
    """
    policy = response.headers.get("Content-Security-Policy", "")
    directives = [d.strip() for d in policy.split(";")
                  if d.strip() and d.strip().split()[0].lower() != "frame-ancestors"]
    directives.append("frame-ancestors 'none'")
    response.headers["Content-Security-Policy"] = "; ".join(directives)
    response.headers["X-Frame-Options"] = "DENY"
    response.headers["X-Content-Type-Options"] = "nosniff"
    return response


@app.before_request
def _require_login():
    _client_ip()  # Resolve once, including discovery warnings on public GETs.
    if request.endpoint in PUBLIC_ENDPOINTS:
        return None
    # Unknown endpoint (404) -- let Flask produce the 404 itself, but only
    # for logged-in users, so an anonymous caller can't probe for paths.
    if _is_logged_in():
        return None
    if request.method == "GET":
        return redirect(url_for("login", next=request.full_path.rstrip("?")))
    abort(401)


@app.before_request
def _require_role():
    if request.endpoint in PUBLIC_ENDPOINTS or request.endpoint is None:
        return None
    if g.role not in ENDPOINT_ROLES.get(request.endpoint, set()):
        abort(403)


@app.before_request
def _csrf_protect():
    """Reject state-changing requests without a matching session token.

    Registered after _require_login and _require_role, so it only ever sees authenticated
    requests. /login validates its own token inside the view, where it can
    show a friendly message instead of a bare 400.
    """
    # No route matched, so no view will run and there is nothing to
    # protect: let Flask answer 404 (or 405) instead of a misleading 400.
    # Anonymous callers never get here, so this can't be used to probe.
    if request.endpoint is None:
        return None
    if request.method == "POST" and request.endpoint not in PUBLIC_ENDPOINTS:
        if not _valid_csrf():
            abort(400)


# ---------------------------------------------------------------------
# Reading trips off disk
# ---------------------------------------------------------------------


TRIP_NOT_FOUND = (
    "No trip at this address. It may have been removed from the "
    "log; ask the admin if you expected to see it."
)


def _validate_trip_address(ym, trip_id):
    """Reject malformed addresses without consulting the filesystem."""
    if not trip_merges.YM_RE.fullmatch(ym or "") or not trip_merges.ID_RE.fullmatch(trip_id or ""):
        abort(404)


def _safe_trip_paths(ym, trip_id, *, refused_description=None):
    """Validate URL components and return (gpx_path, json_path) under DATA_ROOT.

    Aborts with 404 on anything that doesn't match the strict patterns or
    that would resolve outside DATA_ROOT.
    """
    _validate_trip_address(ym, trip_id)
    try:
        return next(trip_merges.source_file_pairs(DATA_ROOT, [f"{ym}/{trip_id}"]))
    except ValueError:
        abort(404, description=refused_description)


def _trip_file_exists(root, path):
    try:
        return trip_merges.checked_path(root, path).exists()
    except (OSError, ValueError):
        return False


# The summary fields the pages and exports read. read_summary() keeps only
# these, so a new column that reads another summary field must add it here.
SUMMARY_TEXT_FIELDS = (
    "trip_id", "device_id", "gpx_file", "start_time", "end_time",
    "timing_status", "timed_from", "recorded_until",
)
SUMMARY_NUMBER_FIELDS = (
    "distance_miles", "duration_seconds", "avg_speed_mph", "max_speed_mph", "num_points",
)


def _is_number(value):
    """A finite int or float. Python counts bool as an int; this doesn't."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(value)
    except OverflowError:  # an int too big to be a float
        return False


def _summary_problem(summary):
    """Why a parsed summary can't be used, or None if it can."""
    if not isinstance(summary, dict):
        return "not a JSON object"
    for field in SUMMARY_TEXT_FIELDS:
        if summary.get(field) is not None and not isinstance(summary[field], str):
            return f"{field} is not text"
    for field in SUMMARY_NUMBER_FIELDS:
        if summary.get(field) is not None and not _is_number(summary[field]):
            return f"{field} is not a finite number"
    if summary.get("timing_status") not in (None, "complete", "partial", "untimed"):
        return "timing_status is not recognized"
    # Valid JSON that lacks the fields every ingest-written summary has (a hand
    # edit, a partial restore, "{}") must not pass for a 0-mile trip that
    # silently drops out of every year. Ingest's _stored_summary() is stricter
    # about the IDs; the viewer takes them from the file name, so it asks only
    # for what it files and totals the trip by.
    if not _is_number(summary.get("distance_miles")):
        return "distance_miles is missing"
    if "start_time" not in summary and "timing_status" not in summary:
        return "neither start_time nor timing_status is present"
    return None


def read_summary(json_path, *, root=None):
    """Load a summary: (summary, problem), retaining identity on rejected JSON.

    Ingest writes summaries atomically, so a bad one means disk damage or
    a hand edit. One bad file must not 500 the trip list and both exports,
    so callers leave its miles out and report the trip as unreadable.
    """
    summary = None
    root = DATA_ROOT.resolve() if root is None else root
    try:
        json_path = trip_merges.checked_path(root, json_path)
    except ValueError:
        app.logger.warning("Unreadable trip summary path %s", json_path)
        return None, "the file could not be read"
    try:
        with trip_merges.open_checked_file(root, json_path, "r", encoding="utf-8") as fh:
            summary = json.load(fh)
    except FileNotFoundError:
        problem = "the file is missing"
    except OSError:
        app.logger.warning("Failed to read trip summary %s", json_path, exc_info=True)
        problem = "the file could not be read"
    except ValueError as exc:  # bad JSON or bad UTF-8
        problem = str(exc)
    else:
        problem = _summary_problem(summary)
    if problem:
        app.logger.warning("Unreadable trip summary %s: %s", json_path, problem)
        # Preserve only usable adjacency evidence, never rejected mileage or
        # other summary values. Non-object/unparseable JSON has no identity.
        identity = {field: summary[field] for field in ("device_id", "start_time")
                    if isinstance(summary, dict) and isinstance(summary.get(field), str)}
        return identity or None, problem
    kept = {
        field: summary[field]
        for field in SUMMARY_TEXT_FIELDS + SUMMARY_NUMBER_FIELDS
        if field in summary
    }
    # When ingest first stored the trip. Only read to tell a trip that arrived
    # after its year was closed; a summary without it (or with junk in it) is
    # simply never "late", and is never rejected for it.
    if isinstance(summary.get("_received_at"), str):
        kept["received_at"] = summary["_received_at"]
    return kept, None


# Per worker, shared by its gthread requests. Values contain only the validated
# scalar fields above; callers always get a new dictionary. Never cache DB data.
_summary_cache = {}
_summary_cache_lock = Lock()


def _summary_stamp(path):
    st = path.stat()
    return st.st_ino, st.st_size, st.st_mtime_ns


def _cached_summary(path, *, root=None):
    root = DATA_ROOT.resolve() if root is None else root
    try:
        checked = trip_merges.checked_path(root, path)
    except ValueError:
        # Always check before stamps or cache lookup: a cached regular file
        # may since have been replaced by a symlink outside the data mount.
        app.logger.warning("Unreadable trip summary path %s", path)
        with _summary_cache_lock:
            _summary_cache.pop(path, None)
        return None, "the file could not be read"
    with _summary_cache_lock:
        try:
            stamp = _summary_stamp(checked)
        except OSError:
            _summary_cache.pop(path, None)
            return read_summary(path, root=root)
        cached = _summary_cache.get(path)
        if cached is not None and cached[0] == stamp:
            summary, problem = cached[1:]
            if problem:
                app.logger.warning("Unreadable trip summary %s: %s", path, problem)
            return dict(summary) if summary is not None else None, problem
        summary, problem = read_summary(path, root=root)
        # Do not pin a read raced by an atomic ingest rewrite (or hand edit).
        # This request can show either complete file, as before; the next read
        # must not mistake the older parsed content for the newer file.
        try:
            unchanged = _summary_stamp(trip_merges.checked_path(root, path)) == stamp
        except (OSError, ValueError):
            unchanged = False
        if unchanged and problem not in ("the file could not be read", "the file is missing"):
            _summary_cache[path] = (stamp, dict(summary) if summary is not None else None, problem)
        else:
            _summary_cache.pop(path, None)
        return summary, problem


@contextmanager
def _trip_snapshot(load):
    """Yield a consistent DB snapshot, reserving a writer only for refresh."""
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        # A single read snapshot keeps membership, annotations and removals
        # consistent without reserving the DB's writer. Never promote a stale
        # SQLite read snapshot: restart, then recheck everything under the lock.
        conn.execute("BEGIN")
        try:
            result = load(conn, False)
        except trip_merges.MergeRefreshNeeded:
            conn.rollback()
            conn.execute("BEGIN IMMEDIATE")
            result = load(conn, True)
        yield conn, result


@contextmanager
def _trip_read(include_removed=False, trip_key=None):
    def load(conn, refresh):
        return _load_trips(conn, include_removed, refresh_merges=refresh, trip_key=trip_key)

    with _trip_snapshot(load) as (conn, (trips, unreadable)):
        yield conn, trips, unreadable


def load_trips(conn=None, include_removed=False):
    if conn is not None:
        return _load_trips(conn, include_removed)
    with _trip_read(include_removed) as (_, trips, unreadable):
        return trips, unreadable


# Both services run as the same user. Cache process identity once, not per
# folder; Windows development has no POSIX identity and uses the shipped UID.
_MONTH_SERVICE_UID = getattr(os, 'geteuid', lambda: 1000)()
_MONTH_SERVICE_GROUPS = frozenset([getattr(os, 'getegid', lambda: 1000)(),
                                 *getattr(os, 'getgroups', lambda: [])()])


def _month_mode_writable(metadata):
    """Judge ingest's mode access without testing the viewer's read-only mount.

    POSIX selects owner, group or other bits in that order; an owner's missing
    write bit cannot be rescued by a group/other write bit. ACLs and the ingest
    mount's actual flags are outside the metadata available to this viewer.
    """
    if _MONTH_SERVICE_UID == 0:
        return True
    if metadata.st_uid == _MONTH_SERVICE_UID:
        return bool(metadata.st_mode & stat.S_IWUSR)
    if metadata.st_gid in _MONTH_SERVICE_GROUPS:
        return bool(metadata.st_mode & stat.S_IWGRP)
    return bool(metadata.st_mode & stat.S_IWOTH)


_month_names_cache = {}
_month_names_lock = Lock()
# A folder's mtime/ctime only moves once per filesystem clock tick (milliseconds
# on kernels without multigrain timestamps, 2 s on some filesystems), so a trip
# published in the same tick as a listing can leave the stamp unchanged. Cache a
# listing only when it started this long after the folder's last change; any
# later change then gets a newer stamp. Busy folders are simply listed again.
_MONTH_NAMES_SETTLE_NS = 3_000_000_000
_month_names_clock = time.time_ns


def _month_trip_names(checked_month):
    """Reuse names only while a settled directory's entry stamp is unchanged."""
    # Listing an empty directory can succeed without search permission. One
    # metadata-class check per counted month catches that case without a walk.
    # access() can also fail on a race or I/O error, not only permissions;
    # conservative reporting is acceptable because the tracker keeps retrying.
    if trip_merges.SAFE_PATH_OPEN and os.scandir in os.supports_fd:
        with trip_merges.checked_directory(DATA_ROOT.resolve(), checked_month, listing=True) as fd:
            if not os.access(".", os.R_OK | os.X_OK, dir_fd=fd):
                raise PermissionError(errno.EACCES, "Month folder cannot be read or entered")
            before = os.fstat(fd)
            stamp = (before.st_dev, before.st_ino, before.st_mtime_ns, before.st_ctime_ns)
            with _month_names_lock:
                cached = _month_names_cache.get(checked_month)
            if cached is not None and cached[0] == stamp:
                return cached[1]
            listed_at = _month_names_clock()
            with os.scandir(fd) as entries:
                names = tuple(entry.name for entry in entries)
            after = os.fstat(fd)
            settled = listed_at - max(before.st_mtime_ns, before.st_ctime_ns) > _MONTH_NAMES_SETTLE_NS
            if settled and stamp == (after.st_dev, after.st_ino, after.st_mtime_ns, after.st_ctime_ns):
                with _month_names_lock:
                    if len(_month_names_cache) >= 256:
                        _month_names_cache.clear()
                    _month_names_cache[checked_month] = stamp, names
            return names
    # Windows has no fd scandir; callers still check containment before listing.
    if not os.access(checked_month, os.R_OK | os.X_OK):
        raise PermissionError(errno.EACCES, "Month folder cannot be read or entered")
    return [path.name for path in checked_month.iterdir()]


FOLDER_PROBLEMS = {
    "outside": "the folder links outside the data folder",
    "dangling": "the folder link target is missing",
    "loop": "the folder link forms a loop",
    "unreadable": "the folder could not be read or entered",
    "duplicate": "the folder is a link to another folder that is already counted",
    "saved_keys": "several month names for this folder have saved trip data",
    "ingest_refused": "trips are shown and counted",
    "link_not_folder": "the month name is a link to something other than a folder",
    "not_folder": "the month name is a file, not a folder",
    "unused_merge": "saved merge under an unused month name",
    "unwritable": "trips are shown and counted, but the folder's owner or mode prevents the server writing to it",
}

MONTH_UPLOAD_REFUSAL = ("The tracker cannot upload new trips for this month until the link is {repair}; "
                        "the tracker keeps them queued")
ALL_UPLOADS_REFUSAL = ("All of the tracker's trip uploads are refused until the month folder problems below are fixed; "
                      "the tracker keeps them queued.")


def _month_blocks_all_uploads(month, root):
    """Mirror ingest's _stored_trip_directories LinkedMonthError conditions.

    Called only for a folder problem, never on an ordinary healthy scan.
    A dangling inside link is not the same as a dangling outside link.
    Permission failures refuse every upload too; I/O/resource faults stay 500.
    """
    try:
        # Use ingest's resolution rule here. checked_path converts every
        # resolve OSError to ValueError, which would overstate the 503 cases.
        parent = os.path.realpath(month.parent)
        normalized = os.path.abspath(os.path.join(parent, month.name))
        if not normalized.startswith(os.path.join(str(root), "")):
            return True
        target = Path(normalized).resolve()
    except RuntimeError:
        return True
    except PermissionError:
        return True
    except OSError:
        return False
    if root not in target.parents:
        return True
    try:
        mode = target.stat().st_mode
    except PermissionError:
        return True
    except OSError as exc:
        return exc.errno == errno.ELOOP
    return stat.S_ISDIR(mode) and not os.access(target, os.R_OK | os.X_OK)


def _month_refuses_new_uploads(month, root):
    """Use ingest's final-target-name rule even when that target is absent."""
    try:
        return month.is_symlink() and trip_merges.checked_path(root, month).name != month.name
    except (OSError, ValueError):
        return False  # Unsafe/permission failures have their own global refusal.


def _month_link_problem(month, root):
    # stat reports ELOOP consistently even where Path.resolve changed behavior.
    # This probes metadata only; no target is listed or opened here.
    try:
        mode = month.lstat().st_mode
    except OSError:
        return "unreadable"
    if not stat.S_ISLNK(mode):
        return None
    try:
        month.stat()
    except OSError as exc:
        return {errno.ELOOP: "loop", errno.ENOENT: "dangling", errno.ENOTDIR: "link_not_folder"}.get(exc.errno, "unreadable")
    try:
        target = month.resolve()
    except (OSError, RuntimeError):
        return "unreadable"
    if target == root or target in root.parents:
        return "ancestor"
    return None


def _month_sort_key(month):
    try:
        return month.is_symlink(), month.name
    except OSError:
        # Let the scan report an unavailable entry instead of failing the page.
        return False, month.name


def folder_description(entry):
    if entry["folder_reason"] == "unused_merge":
        names = ", ".join(name + "/" for name in entry["saved_months"])
        miles = entry.get("saved_summary", {}).get("distance_miles")
        distance = f"{miles:.3f} mi" if _is_number(miles) else "unknown"
        text = (f"This merge is saved under a month name no longer in use ({names}). "
                f"Saved miles: {distance}; purpose: {entry.get('category') or 'unclassified'}; "
                f"purpose note: {entry.get('purpose_note') or 'none'}. "
                "These saved miles and this purpose are not in the totals shown. "
                "The trips it was made from are counted separately. "
                "Its affected tax years cannot be closed until this saved merge is resolved")
    elif entry["folder_reason"] == "saved_keys":
        names = ", ".join(name + "/" for name in entry["saved_months"])
        if entry.get("moved_saved"):
            counted = ", ".join(name + "/" for name in entry["counted_months"])
            return (f"Warning: saved trip data under {names} no longer applies to trips now under {counted}. "
                    "Affected tax years cannot be closed until this folder warning is resolved")
        text = (f"Warning: saved trip data exists under {names}. Trips are shown and counted under "
                f"{entry['counted_as']}/; saved data under the other names is not applied")
        text += (". Years cannot be closed until this conflict is resolved. "
                 "Healthy trips can still be merged under the name in use")
    elif entry["folder_reason"] == "duplicate":
        text = f"This is a link to {entry['counted_as']}/, whose trips are counted there"
    else:
        text = entry["problem"]
    if entry.get("uploads_refused") or entry["folder_reason"] in ("ingest_refused", "unwritable"):
        if entry["folder_reason"] == "unwritable":
            text += (". The tracker cannot upload new trips for this month until the folder's owner or mode is fixed; "
                     "the tracker keeps them queued")
        elif entry["folder_reason"] == "not_folder":
            text += ". The tracker cannot upload new trips for this month until this name is a folder; the tracker keeps them queued"
        else:
            repair = "removed" if entry["folder_reason"] in ("duplicate", "link_not_folder") else "replaced by a real folder"
            text += ". " + MONTH_UPLOAD_REFUSAL.format(repair=repair)
    if entry.get("all_uploads_refused"):
        text += ". " + ALL_UPLOADS_REFUSAL.rstrip(".")
    return text


def unused_merge_undo_effect(entry):
    names = entry.get('counted_months') or [entry.get('counted_as', '')]
    counted = ', '.join(name + '/' for name in names)
    unused = ', '.join(name + '/' for name in entry['saved_months'])
    return (f"The trips stay counted under {counted} with only the annotations saved under "
            f"{'that name' if len(names) == 1 else 'those names'}. "
            f"Annotations saved under {unused} are kept in the database but not applied. "
            "The former parts' purposes saved under the old name will need entering again before their year can close. "
            "The merged trip's saved miles and purpose stay out of the totals and are kept in history and the year review.")


def folder_hint(entry, role):
    if entry["folder_reason"] == "unused_merge":
        if role != "admin":
            return ("Please ask the admin to restore the original month name, as a link or by renaming the folder back, "
                    "or to undo the saved merge. " + unused_merge_undo_effect(entry))
        return ("To use this merge again, restore the original month name, as a link or by renaming the folder back, "
                "and leave that name in use. Or use Undo saved merge on the trip list. " + unused_merge_undo_effect(entry))
    if role != "admin":
        return "Please ask the admin to fix it."
    if entry.get("moved_saved"):
        return (f"Rename the folder back to {entry['ym']}, or move those trips' files back into a folder named {entry['ym']}. "
                "Or save purpose, notes or destination again, or remove the trip again, under the new month name, as needed. "
                "To keep a trip with an old removal, use Keep trip in log on the admin year review; "
                "it deletes the old removal and records the choice in history. "
                "See that review for the affected trips and what was saved.")
    if entry["folder_reason"] == "duplicate":
        if entry.get("saved_months"):
            return "Follow the saved-name conflict steps before removing any link; choose which name's saved data to use."
        return "Remove the extra link."
    if entry["folder_reason"] == "saved_keys":
        return ("Choose which name's saved data to use and keep only that link. "
                "Removing a link leaves its saved data unapplied; removing the name in use quietly orphans that data. "
                "A new merge is saved under the name in use; choosing another name leaves that merge unapplied too. "
                "Nothing is deleted from the database. Recreate the same link to get back; "
                "competing saved names bring the conflict back. See DEPLOY_DEBIAN.md, Troubleshooting, for steps.")
    if entry["folder_reason"] == "ingest_refused":
        return "Replace the link with a real folder containing these trips, or mount the disk there, so queued trips can upload."
    if entry["folder_reason"] == "link_not_folder":
        return "Remove only the link, keeping its target; ingest can then create a real month folder for queued trips."
    if entry["folder_reason"] == "not_folder":
        return "Move the file to a safe place outside the month names; ingest can then create a real month folder for queued trips."
    if entry["folder_reason"] == "unwritable":
        return "Give the ingest service's user (UID 1000) write and search permission on the real month folder; check its owner and permissions."
    if entry["folder_reason"] == "unreadable":
        return "Check the folder's owner and permissions; the viewer container runs as UID 1000 and reads data/ read-only."
    return "Replace the link with the real folder, or mount the other disk at that path."


DAMAGED_MERGE_DISCARD_EFFECT = (
    "Parts whose trip summaries can still be read return as separate trips with the annotations saved under their names. "
    "Parts without readable summaries do not return. "
    "The merged trip's saved miles and purpose stay out of the totals and are kept in history and the year review."
)


def folder_message(entry, role):
    """Complete sentences shared by the list, year review and both exports."""
    if entry.get("damaged_merge"):
        miles = entry.get("saved_summary", {}).get("distance_miles")
        distance = f"{miles:.3f} mi" if _is_number(miles) else "unknown miles"
        text = (f"A merge part is missing or unreadable. Saved merge: {distance}; "
                f"purpose: {entry.get('category') or 'unclassified'}. "
                "Its saved miles are not in the totals. Restore missing or unreadable files from backups. ")
        if role == "admin":
            return text + "Or use Discard damaged merge. " + DAMAGED_MERGE_DISCARD_EFFECT
        return text + "Please ask the admin to restore the files or discard this damaged merge. " + DAMAGED_MERGE_DISCARD_EFFECT
    description = folder_description(entry)
    sentences = [description[0].upper() + description[1:].rstrip(".") + "."]
    if missing_mileage(entry):
        sentences.append("None of its trips are shown or counted.")
    if role == "admin":
        for name, counts in entry.get("saved_counts", {}).items():
            if entry.get("moved_saved"):
                sentences.append(f"Saved purposes/notes no longer applied: {counts['annotations']}. "
                                 f"Saved removals no longer applied: {counts['removals']}. "
                                 f"History entries saved for these trips under {name}/: {counts['history entries']}.")
                continue
            status = "in use" if name == entry["counted_as"] else "not applied"
            singulars = {"annotations": "annotation", "removals": "removal", "merges": "merge",
                         "merge parts": "merge part", "old merge addresses": "old merge address",
                         "history entries": "history entry", "closed-year trip entries": "closed-year trip entry"}
            amounts = ", ".join(f"{count} {singulars[label] if count == 1 else label}"
                                for label, count in counts.items())
            sentences.append(f"{name}/ ({status}): {amounts}.")
    sentences.append(folder_hint(entry, role))
    return " ".join(sentences)


def missing_mileage(entry):
    return entry.get("folder_reason") not in ("duplicate", "saved_keys", "ingest_refused", "unused_merge",
                                             "not_folder", "link_not_folder", "unwritable")


def _folder_row_type(entry):
    if entry.get("folder_reason") == "saved_keys":
        return "folder_warning"
    return "unreadable_folder" if missing_mileage(entry) else "folder_notice"


app.jinja_env.globals.update(folder_message=folder_message, all_uploads_refusal=ALL_UPLOADS_REFUSAL,
                            missing_mileage=missing_mileage, damaged_merge_discard_effect=DAMAGED_MERGE_DISCARD_EFFECT,
                            unused_merge_undo_effect=unused_merge_undo_effect)
app.jinja_env.tests["missing_mileage"] = missing_mileage


def _saved_month_names(conn, names):
    """One query per link-only conflict, using existing trip-key indexes.

    Closed-year snapshots also retain trip keys. They are small year records,
    not an indexed trip table; inspect them only for these unusual conflicts.
    """
    indexed_keys = (("annotations", "trip_key"), ("trip_removals", "trip_key"),
                    ("trip_history", "trip_key"), ("trip_merges", "trip_key"),
                    ("trip_merge_parts", "part_key"), ("trip_merge_parts", "merge_key"),
                    ("trip_merge_aliases", "alias_key"))
    tests = [f"EXISTS (SELECT 1 FROM {table} WHERE {column} >= low AND {column} < high)"
             for table, column in indexed_keys]
    tests.append("""EXISTS (SELECT 1 FROM tax_years,
            json_each(CASE WHEN json_valid(snapshot) THEN snapshot ELSE '{}' END, '$.trip_keys')
            WHERE json_each.value >= low AND json_each.value < high)""")
    values = ",".join("(?,?,?)" for _ in names)
    params = [value for name in names for value in (name, name + "/", name + "0")]
    query = f"WITH candidates(name, low, high) AS (VALUES {values}) SELECT name FROM candidates WHERE "
    return sorted(row[0] for row in conn.execute(query + " OR ".join(tests), params))


def _saved_month_counts(conn, names):
    """Inventory only an actual saved-name conflict; ordinary scans do no work."""
    counts = {
        "annotations": "SELECT count(*) FROM annotations WHERE trip_key >= low AND trip_key < high",
        "removals": "SELECT count(*) FROM trip_removals WHERE trip_key >= low AND trip_key < high",
        "merges": "SELECT count(*) FROM trip_merges WHERE trip_key >= low AND trip_key < high",
        "merge parts": """SELECT count(*) FROM trip_merge_parts WHERE
            (part_key >= low AND part_key < high) OR (merge_key >= low AND merge_key < high)""",
        "old merge addresses": "SELECT count(*) FROM trip_merge_aliases WHERE alias_key >= low AND alias_key < high",
        "history entries": "SELECT count(*) FROM trip_history WHERE trip_key >= low AND trip_key < high",
        "closed-year trip entries": """SELECT count(*) FROM tax_years,
            json_each(CASE WHEN json_valid(snapshot) THEN snapshot ELSE '{}' END, '$.trip_keys')
            WHERE json_each.value >= low AND json_each.value < high""",
    }
    values = ",".join("(?,?,?)" for _ in names)
    params = [value for name in names for value in (name, name + "/", name + "0")]
    query = f"WITH candidates(name, low, high) AS (VALUES {values}) SELECT name, "
    query += ", ".join(f"({sql})" for sql in counts.values()) + " FROM candidates ORDER BY name"
    return {row[0]: dict(zip(counts, row[1:], strict=True)) for row in conn.execute(query, params)}


def _moved_saved_items(conn, annotations, removed, counted, originals, current, allocations):
    """Warn only for unapplied ordinary saved rows whose recordings moved.

    Match already-scanned recordings first. Healthy scans and deleted-folder
    leftovers need no extra SQL or filesystem work.
    """
    blocked = {t['ym'] for t in originals if t.get('folder') and
               (missing_mileage(t) or t['folder_reason'] in ('not_folder', 'link_not_folder'))}
    by_id = {}
    present = set()
    for trip in originals:
        if not trip.get('folder'):
            present.add(trip['trip_key'])
            by_id.setdefault(trip['id'], []).append(trip)
    # A moved part is edited/removed through its current merge, not its part key.
    merged = {part: t for t in current if t.get('parts') and not t.get('unused_merge') for part in t['parts']}
    candidates = []
    for rows, label in ((annotations, 'annotations'), (removed, 'removals')):
        for key in sorted(rows.keys() - present):
            if not trip_merges.TRIP_KEY_RE.fullmatch(key):
                continue
            month, trip_id = key.split('/')
            if month in blocked or counted.get(month, month) != month:
                continue
            matches = {}
            for original in by_id.get(trip_id, ()):
                trip = merged.get(original['trip_key'], original)
                key_now = trip['trip_key']
                if label == 'annotations':
                    if (key_now in removed or 'problem' in trip or
                            (trip_merges.annotated(trip) if trip.get('parts') else key_now in annotations)):
                        continue
                elif key_now in removed:
                    continue
                matches[key_now] = trip
            if matches:
                candidates.append((month, key, label, dict(rows[key]), matches))
    if not candidates:
        return []  # Deleting a folder, or history alone, never warns.
    # Old merge keys, parts and addresses keep their existing diagnostics.
    merge_keys = {row[0] for row in conn.execute("""SELECT trip_key FROM trip_merges
        UNION SELECT part_key FROM trip_merge_parts UNION SELECT merge_key FROM trip_merge_parts
        UNION SELECT alias_key FROM trip_merge_aliases UNION SELECT merge_key FROM trip_merge_aliases""")}
    moved = {}
    for month, key, label, saved, matches in candidates:
        if key in merge_keys:
            continue
        for current_key, trip in matches.items():
            if 'problem' not in trip:
                if current_key not in allocations:
                    allocations[current_key] = _year_allocation(trip)
                matches[current_key] = {**trip, **allocations[current_key]}
        entry = moved.setdefault(month, {'annotations': 0, 'removals': 0, 'trips': {}, 'items': []})
        entry[label] += 1
        entry['trips'].update(matches)
        entry['items'].append({'old_key': key, 'kind': label, 'saved': saved, 'trips': list(matches.values())})
    if not moved:
        return []
    old_keys = sorted({item['old_key'] for data in moved.values() for item in data['items']})
    history = dict(conn.execute(f"""SELECT trip_key, COUNT(*) FROM trip_history
        WHERE trip_key IN ({','.join('?' for _ in old_keys)}) GROUP BY trip_key""", old_keys))
    warnings = []
    for month, data in moved.items():
        counts = {label: data[label] for label in ('annotations', 'removals')}
        counts['history entries'] = sum(history.get(key, 0) for key in {item['old_key'] for item in data['items']})
        warnings.append({'folder': True, 'folder_reason': 'saved_keys', 'moved_saved': True,
                         'ym': month, 'id': '', 'trip_key': month + '/', 'has_gpx': False,
                         'problem': 'saved trip data under an old month name is not applied',
                         'saved_months': [month], 'saved_counts': {month: counts},
                         'counted_months': sorted({t['ym'] for t in data['trips'].values()}),
                         'saved_items': data['items'],
                         'affected_trips': list(data['trips'].values())})
    return warnings


def _month_choices(conn, root):
    """Resolve month identities without listing any month's trip files."""
    try:
        if trip_merges.SAFE_PATH_OPEN and os.listdir in os.supports_fd:
            with trip_merges.checked_directory(root, root, listing=True) as fd:
                names = os.listdir(fd)
        else:
            names = os.listdir(root)
        months = [DATA_ROOT / name for name in names if trip_merges.YM_RE.fullmatch(name)]
    except OSError:
        months = []
    groups, problems, counted = {}, [], {}
    for month in sorted(months, key=_month_sort_key):
        cause = _month_link_problem(month, root)
        if cause:
            problems.append((month.name, cause, None, ()))
            continue
        try:
            target = trip_merges.checked_path(root, month)
            if stat.S_ISDIR(target.stat().st_mode):
                groups.setdefault(target, []).append(month)
            else:
                reason = "link_not_folder" if month.is_symlink() else "not_folder"
                problems.append((month.name, reason, None, (), True))
        except ValueError as exc:
            reason = "unreadable" if isinstance(exc.__cause__, PermissionError) else "outside"
            problems.append((month.name, reason, None, ()))
        except OSError:
            problems.append((month.name, "unreadable", None, ()))
    for target, candidates in groups.items():
        saved = []
        # Sorted real folders always win. Only competing links need DB work.
        if len(candidates) > 1 and candidates[0].is_symlink():
            saved = _saved_month_names(conn, [p.name for p in candidates])
        chosen = next((p for p in candidates if saved and p.name == saved[0]), candidates[0])
        for month in candidates:
            counted[month.name] = chosen.name
            # Same rule as ingest upload_trip for a new ID. The final target
            # name matters, including chains and a same-named nested target.
            uploads_refused = month.is_symlink() and target.name != month.name
            if month != chosen:
                problems.append((month.name, "duplicate", chosen.name, saved if len(saved) > 1 else (), uploads_refused))
            else:
                chosen_refused = uploads_refused
        if len(saved) > 1:
            problems.append((chosen.name, "saved_keys", chosen.name, saved, chosen_refused))
        elif chosen_refused:
            problems.append((chosen.name, "ingest_refused", chosen.name, (), True))
    return counted, problems


@app.before_request
def _require_counted_month_address():
    """Apply the list's month identity to every trip endpoint before it runs."""
    address = request.view_args or {}
    if "ym" not in address or "trip_id" not in address:
        return None
    ym, trip_id = address["ym"], address["trip_id"]
    _validate_trip_address(ym, trip_id)
    # Ordinary trip addresses need no folder scan or extra DB query.
    if not (DATA_ROOT / ym).is_symlink():
        return None
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        counted, _ = _month_choices(conn, DATA_ROOT.resolve())
        if (request.endpoint == 'trip_view' and request.method in ('GET', 'HEAD') and
                conn.execute('SELECT 1 FROM trip_merges WHERE trip_key=?', (f'{ym}/{trip_id}',)).fetchone()):
            return None  # Diagnose the saved merge itself, not a nonexistent alias address.
    chosen = counted.get(ym, ym)
    if chosen == ym:
        return None
    if request.method not in ("GET", "HEAD"):
        message = "This month address is an extra link. Reopen the trip from the trip list before making changes."
        if request.endpoint in ("lookup_place", "nearby_places"):
            return jsonify(error=message), 409
        abort(409, description=message)
    target = url_for(request.endpoint, **{**address, "ym": chosen})
    if request.query_string:
        # Keep existing escapes and delimiters; encode raw bytes without a
        # latin-1 -> UTF-8 round trip. Location must be an ASCII URI.
        target += "?" + quote_from_bytes(request.query_string, safe="!$&'()*+,-./:;=?@_%~")
    return redirect(target)


def _load_trips(conn, include_removed=False, refresh_merges=True, trip_key=None, check_moved_saved=True,
                full_fallback=None):
    """Scan DATA_ROOT for trips and join annotations.

    Returns (trips, unreadable). trips is sorted by its date anchor descending,
    and each dict carries the summary fields plus: id, ym, trip_key,
    category, purpose_note, destination, has_gpx. unreadable holds the
    trips whose summary read_summary() rejected or couldn't find, sorted
    by trip_key, retaining usable device/start identity but no mileage, plus
    problem. Their miles are unknown, so they're reported, never counted.
    Duplicate folder notices also live here; their trips are counted elsewhere.

    Trips the admin removed from the log are left out of both lists. With
    include_removed (the admin's views) they stay, each carrying a "removal"
    dict (reason, removed_by, removed_at); callers that feed totals, exports
    or merge suggestions must not ask for them.

    A targeted merge may need a full scan to diagnose unused names; that
    fallback disables the ordinary saved-item inventory too.
    """
    annotations = {r["trip_key"]: dict(r) for r in conn.execute("SELECT * FROM annotations")}
    trips, unreadable = [], []
    root = DATA_ROOT.resolve()

    # A GPX with no summary next to it is a trip too. Ingest writes the GPX
    # first, so a failed or lost summary write leaves one behind. (A page
    # load in the middle of an upload can catch one for a moment, too.)
    if trip_key is None:
        json_paths = []
        refused_months = set()

        def refuse_month(ym, reason="outside", counted_as=None, saved_months=(), uploads_refused=False,
                         all_uploads_refused=None):
            if ym not in refused_months:
                if missing_mileage({"folder_reason": reason}):
                    refused_months.add(ym)
                    unreadable[:] = [u for u in unreadable if u["ym"] != ym]
                problem = FOLDER_PROBLEMS.get(reason)
                if reason == "ancestor":
                    reason = "outside"
                    problem = "the folder link points at the data folder itself or above it"
                if all_uploads_refused is None:
                    all_uploads_refused = (missing_mileage({"folder_reason": reason}) and
                                           _month_blocks_all_uploads(DATA_ROOT / ym, root))
                unreadable.append({"folder": True, "ym": ym, "id": "", "trip_key": f"{ym}/",
                                   "has_gpx": False, "problem": problem,
                                   "folder_reason": reason, "counted_as": counted_as,
                                   "saved_months": saved_months,
                                   "saved_counts": _saved_month_counts(conn, saved_months) if reason == "saved_keys" else {},
                                   "uploads_refused": (uploads_refused or
                                                       reason in ("not_folder", "link_not_folder") or
                                                       (reason == "dangling" and _month_refuses_new_uploads(DATA_ROOT / ym, root))),
                                   "all_uploads_refused": all_uploads_refused,
                                   "refused_file": "folder", "problem_file": "folder"})

        counted, problems = _month_choices(conn, root)
        for problem in problems:
            refuse_month(*problem)
        for name, chosen in counted.items():
            if name != chosen:
                continue
            month = DATA_ROOT / name
            try:
                checked_month = trip_merges.checked_path(root, month)
            except ValueError:
                refuse_month(month.name)
                continue
            try:
                month_stat = checked_month.stat()
                if not stat.S_ISDIR(month_stat.st_mode):
                    continue
                names = _month_trip_names(checked_month)
            except OSError as exc:
                # A denied list/search already proves ingest must refuse. Do
                # not repeat the access check to discover the same fact.
                refuse_month(month.name, "unreadable", all_uploads_refused=True if isinstance(exc, PermissionError) else None)
                continue
            if not _month_mode_writable(month_stat):
                refuse_month(month.name, 'unwritable', uploads_refused=True)
            for name in names:
                stem, _, suffix = name.rpartition(".")
                if stem and suffix in ("json", "gpx"):
                    json_paths.append(month / (stem + ".json"))
        json_paths = list(dict.fromkeys(json_paths))
        with _summary_cache_lock:
            live = set(json_paths)
            for path in _summary_cache.keys() - live:
                del _summary_cache[path]
    else:
        trip_key = trip_merges.canonical_key(conn, trip_key)
        merge_parts = trip_merges.parts(conn, trip_key)
        keys = merge_parts or [trip_key]
        part_months = {key.split('/')[0] for key in merge_parts if trip_merges.TRIP_KEY_RE.fullmatch(key)}
        if part_months and any((DATA_ROOT / month).is_symlink() or
                               not (DATA_ROOT / month).is_dir() for month in part_months):
            # Only unusual merge addresses need the full counted-name evidence.
            # Use exactly the list/undo classifier, retaining only this merge.
            loaded = (full_fallback() if full_fallback is not None else
                      _load_trips(conn, include_removed=include_removed, refresh_merges=refresh_merges,
                                  check_moved_saved=False))
            return tuple([t for t in entries if t['trip_key'] == trip_key] for entries in loaded)
        # Keep the lexical identity even for escaping/unreadable sources so
        # the trip can be reported. Never construct paths from invalid keys.
        json_paths = [DATA_ROOT / f"{key}.json" for key in keys if trip_merges.TRIP_KEY_RE.fullmatch(key)]
        with _summary_cache_lock:
            # Targeted reads do not enumerate the data tree. Evict only the
            # entries this read asked for whose file has gone: checking every
            # cached file here cost a full pass on each lookup. The full scan
            # still clears all vanished entries, which bounds the cache.
            for path in json_paths:
                if path in _summary_cache and not _trip_file_exists(root, path):
                    del _summary_cache[path]
    only_merge_key = trip_key
    for json_path in json_paths:
        if only_merge_key is not None:
            try:
                presence_path = trip_merges.checked_path(root, json_path, preserve_final=True)
            except ValueError:
                pass  # Keep unsafe paths so _cached_summary reports them.
            else:
                # Check containment before lexists: it follows month links,
                # but never the final file link (including a dangling link).
                if not (os.path.lexists(presence_path) or os.path.lexists(presence_path.with_suffix(".gpx"))):
                    continue
        ym = json_path.parent.name
        if only_merge_key is None:
            try:
                trip_merges.checked_path(root, json_path.parent)
            except ValueError:
                if trip_merges.YM_RE.fullmatch(ym):
                    refuse_month(ym)
                continue
        trip_id = json_path.stem
        trip_key = f"{ym}/{trip_id}"
        ann = annotations.get(trip_key, {})
        summary, problem = _cached_summary(json_path, root=root)
        refused_file = None
        problem_file = "json"
        try:
            gpx_path = trip_merges.checked_path(root, json_path.with_suffix(".gpx"))
        except ValueError:
            refused_file = "gpx"
            # A missing summary is normal during ingest; keep any real summary error.
            if not problem or problem == "the file is missing":
                problem_file = "gpx"
                problem = "the file could not be read"
            # A refused track makes the recording unreadable; a missing one
            # still lets its summary count. Keep only usable identity.
            summary = {field: summary[field] for field in ("device_id", "start_time")
                       if summary and isinstance(summary.get(field), str)}
            has_gpx = False
        else:
            try:
                has_gpx = gpx_path.exists()
            except OSError:
                has_gpx = False
        if only_merge_key is None and (problem or refused_file):
            # Fold a refusal after a month swap into one folder warning.
            try:
                trip_merges.checked_path(root, json_path.parent)
            except ValueError:
                if trip_merges.YM_RE.fullmatch(ym):
                    refuse_month(ym)
                continue
        if only_merge_key is not None and problem == "the file is missing" and not has_gpx:
            continue
        trip = {
            **(summary or {}),
            "id": trip_id,
            "ym": ym,
            "trip_key": trip_key,
            "category": ann.get("category", ""),
            "purpose_note": ann.get("purpose_note", ""),
            "destination": ann.get("destination", ""),
            "has_gpx": has_gpx,
        }
        if problem:
            unreadable.append({**trip, "problem": problem, "refused_file": refused_file,
                               "problem_file": problem_file})
        else:
            trips.append(trip)

    if only_merge_key is None:
        trips = [t for t in trips if t["ym"] not in refused_months]
        unreadable = [t for t in unreadable if t.get("folder") or t["ym"] not in refused_months]
        if check_moved_saved:
            originals = trips + unreadable
    trips, unreadable = trip_merges.apply_merges(
        conn, DATA_ROOT, trips, unreadable, refresh=refresh_merges, only_key=only_merge_key,
        counted_months=counted if only_merge_key is None else None)
    # Removal is keyed by the canonical key the list shows (a merged trip's
    # merge key, a part never), so filtering here, after the merges, hides a
    # merged trip as a whole. This is the only place that filters: the list,
    # totals, exports and next_trip all take their input from this function.
    # An unreadable trip that is removed also leaves next_trip's "an
    # unreadable trip may fall between" guard. That is intended: removing
    # it is how the admin clears that warning.
    removed = trip_log.removals(conn)
    allocations = {}
    if only_merge_key is None and check_moved_saved:
        unreadable += _moved_saved_items(conn, annotations, removed, counted, originals, trips + unreadable,
                                        allocations)
    if include_removed:
        trips = [{**t, "removal": removed[t["trip_key"]]} if t["trip_key"] in removed else t
                 for t in trips]
        unreadable = [{**t, "removal": removed[t["trip_key"]]} if t["trip_key"] in removed else t
                      for t in unreadable]
    else:
        trips = [t for t in trips if t["trip_key"] not in removed]
        unreadable = [t for t in unreadable if t["trip_key"] not in removed]
    trips = [{**t, **(allocations[t["trip_key"]] if t["trip_key"] in allocations else _year_allocation(t))}
             for t in trips]
    trips.sort(key=lambda t: _trip_date_anchor(t) or "", reverse=True)
    unreadable.sort(key=lambda t: t["trip_key"])
    return trips, unreadable


def load_trips_for_merging(conn=None):
    """(trips, unreadable, removed) for merge suggestions and the merge route.

    trips and unreadable are the standard lists. removed holds the readable
    trips the admin removed, which next_trip must still see so a merge never
    bridges one. A removed unreadable trip is dropped: its miles are never
    counted, and removing it is how the admin clears the unreadable warning.
    """
    return split_removed(*load_trips(conn, include_removed=True))[:3]


def split_removed(trips, unreadable):
    """Split include_removed lists: (trips, unreadable, removed trips, removed unreadable)."""
    return ([t for t in trips if not t.get("removal")],
            [u for u in unreadable if not u.get("removal")],
            [t for t in trips if t.get("removal")],
            [u for u in unreadable if u.get("removal")])


# ---------------------------------------------------------------------
# Read-only diagnostics (ingest owns schema creation and all writes)
# ---------------------------------------------------------------------


def diagnostics_filters():
    # Bound integers before conversion (including Python's huge-int limit and
    # SQLite's signed offset limit). Reject duplicate/unknown parameters too.
    if set(request.args) - {"page", "code", "severity"} or any(
        len(request.args.getlist(key)) != 1 for key in request.args
    ):
        abort(400)
    page = request.args.get("page", "1")
    code = request.args.get("code", "")
    severity = request.args.get("severity", "")
    if not re.fullmatch(r"[1-9][0-9]{0,6}", page):
        abort(400)
    if code and not re.fullmatch(r"[1-7][0-9]{3}", code):
        abort(400)
    if severity and severity not in DIAGNOSTICS_SEVERITIES:
        abort(400)
    return int(page), int(code) if code else None, severity


def diagnostics_definition(code):
    return DIAGNOSTICS_CODES.get(code, {
        "code": code, "title": f"Unknown E{code}", "severity": None,
        "oled": [], "explanation": "This code is absent from the current server catalog.",
        "recovery": "Update the server catalog to learn its meaning.",
    })


def diagnostics_age(iso, now):
    stamp = _parse(iso)
    if stamp is None:
        raise ValueError("invalid diagnostics receipt timestamp")
    seconds = int((now - stamp).total_seconds())
    if seconds < 0:
        return "in the future (check server clock)"
    if seconds < 60:
        return f"{seconds} seconds ago"
    if seconds < 3600:
        return f"{seconds // 60} minutes ago"
    if seconds < 86400:
        return f"{seconds // 3600} hours ago"
    return f"{seconds // 86400} days ago"


def read_diagnostics(page, code, severity):
    """One consistent read, never initialize, migrate or recover this DB.

    mode=ro deliberately preserves SQLite locking and hot-journal checks;
    immutable=1 would skip those checks and could show inconsistent health.
    Closing is explicit: sqlite3's context manager does not close handles.
    """
    try:
        root = DATA_ROOT.resolve()
        directory = (root / "diagnostics").resolve()
        path = (directory / "events.db").resolve()
    except (OSError, RuntimeError) as exc:
        raise ValueError("Unreadable diagnostics database path") from exc
    if any(root not in candidate.parents for candidate in (directory, path)):
        raise ValueError("Diagnostics database path escapes data root")
    try:
        path.stat()
    except FileNotFoundError:
        return {"state": "absent"}
    now = datetime.now(timezone.utc)
    with closing(sqlite3.connect(path.as_uri() + "?mode=ro",
                                 uri=True, timeout=2)) as db:
        db.row_factory = sqlite3.Row
        db.execute("BEGIN")
        versions = db.execute("SELECT singleton, version FROM schema_version").fetchall()
        if [tuple(row) for row in versions] != [(1, 1)]:
            raise ValueError("unsupported diagnostics database schema version")
        retired = read_retired_devices(db)
        devices, retired_devices = [], []
        for row in db.execute("SELECT * FROM devices ORDER BY device_id"):
            device = dict(row)
            device["contact_age"] = diagnostics_age(row["last_contact_at"], now)
            if is_device_retired(row["last_contact_at"], retired.get(row["device_id"])):
                retired_devices.append(device)
                continue
            snapshot = json.loads(row["snapshot_json"]) if row["snapshot_json"] is not None else None
            if snapshot is not None and not isinstance(snapshot, dict):
                raise ValueError("invalid diagnostics snapshot")
            if snapshot is not None and not isinstance(snapshot.get("counters", {}), dict):
                raise ValueError("invalid diagnostics counters")
            device["snapshot"] = snapshot
            device["snapshot_age"] = diagnostics_age(row["snapshot_received_at"], now) if snapshot is not None else None
            conditions = {r["code"]: dict(r) for r in db.execute(
                "SELECT code, state, episode_id FROM device_conditions WHERE device_id=? ORDER BY code",
                (row["device_id"],))}
            # Never-observed continuing conditions are unknown, not clear.
            # 7xxx codes are raised by the server monitor, not device conditions.
            for number, definition in DIAGNOSTICS_CODES.items():
                if definition["journal"] == "transitions" and number < 7000:
                    conditions.setdefault(number, {"code": number, "state": "unknown", "episode_id": None})
            groups = {state: [] for state in ("active", "unknown", "clear")}
            for number, condition in sorted(conditions.items()):
                groups[condition["state"]].append({**diagnostics_definition(number), **condition})
            device["groups"] = groups
            devices.append(device)

        clauses, params = [], []
        if code is not None:
            clauses.append("code=?")
            params.append(code)
        if severity:
            codes = [n for n, definition in DIAGNOSTICS_CODES.items() if definition["severity"] == severity]
            clauses.append("code IN (" + ",".join("?" for _ in codes) + ")" if codes else "0")
            params.extend(codes)
        where = " WHERE " + " AND ".join(clauses) if clauses else ""
        rows = db.execute(
            "SELECT device_id, boot_id, sequence, code, received_at, canonical_json FROM events" + where +
            " ORDER BY received_at DESC, device_id DESC, boot_id DESC, sequence DESC LIMIT ? OFFSET ?",
            (*params, DIAGNOSTICS_PAGE_SIZE + 1, (page - 1) * DIAGNOSTICS_PAGE_SIZE)).fetchall()
        events = []
        for row in rows[:DIAGNOSTICS_PAGE_SIZE]:
            event = json.loads(row["canonical_json"])
            if not isinstance(event, dict) or not isinstance(event.get("context", {}), dict):
                raise ValueError("invalid diagnostics event")
            diagnostics_age(row["received_at"], now)
            device_time = None
            if event.get("utc_ms") is not None and event.get("time_source") != "unknown":
                # Avoid floating-point rounding at the protocol's year-9999 bound.
                stamp = datetime(1970, 1, 1, tzinfo=timezone.utc) + timedelta(milliseconds=event["utc_ms"])
                device_time = fmt_date(stamp.isoformat())
            events.append({**event, **dict(row), "definition": diagnostics_definition(row["code"]),
                           "device_time": device_time})
        return {"state": "normal", "devices": devices, "retired_devices": retired_devices,
                "events": events, "has_next": len(rows) > DIAGNOSTICS_PAGE_SIZE}


# ---------------------------------------------------------------------
# Display helpers (exposed to templates)
# ---------------------------------------------------------------------


def fmt_date(iso):
    """Render a stored UTC timestamp in the display timezone, labeled.

    The %Z suffix resolves to PST or PDT depending on the date, which is
    why it's rendered from the zone rather than hardcoded -- it also makes
    the offset self-evident on the exported record.
    """
    dt = _to_local(_parse(iso))
    return dt.strftime("%Y-%m-%d %H:%M %Z") if dt else "—"


def fmt_day(iso):
    """A stored UTC timestamp's date in the display timezone."""
    dt = _to_local(_parse(iso))
    return dt.strftime("%Y-%m-%d") if dt else "—"


def _trip_date_anchor(trip):
    """Year/sort anchor; a partial trip's observed date is not its start."""
    if _parse(trip.get("start_time")):
        return trip["start_time"]
    if trip.get("timing_status") == "partial":
        return trip.get("timed_from")
    return None


def fmt_trip_date(trip):
    if not _parse(trip.get("start_time")) and trip.get("timing_status") == "partial":
        return "Timed from " + fmt_date(trip.get("timed_from"))
    return fmt_date(trip.get("start_time"))


def year_basis(trip):
    if _parse(trip.get("start_time")):
        return "trip_start"
    if trip.get("timing_status") == "partial" and _parse(trip.get("timed_from")):
        return "first_recorded_time"
    return "unknown"


def fmt_local_iso(iso):
    """Full ISO-8601 in the display timezone, offset included.

    Used for the export's start_time/end_time columns. Keeping the offset
    means the value is still unambiguous -- a reader (or a spreadsheet)
    can recover the exact instant without knowing our conventions.
    """
    dt = _to_local(_parse(iso))
    return dt.isoformat() if dt else ""


def fmt_duration(seconds):
    if not seconds:
        return "—"
    seconds = int(seconds)
    m, s = divmod(seconds, 60)
    h, m = divmod(m, 60)
    if h:
        return f"{h}h {m}m"
    return f"{m}m {s}s"


def fmt_speed(value):
    return "—" if value is None else f"{value:.1f}"


def fmt_uptime(ms):
    """Device uptime from a snapshot, in the trip-duration style.

    The protocol guarantees a non-negative integer, but a damaged/edited DB
    may hold anything: show such a value as stored text (autoescaped).
    """
    if type(ms) is not int or ms < 0:
        return str(ms)
    seconds = ms // 1000
    m, s = divmod(seconds, 60)
    h, m = divmod(m, 60)
    d, h = divmod(h, 24)
    if d:
        return f"{d}d {h}h"
    if h:
        return f"{h}h {m}m"
    if m:
        return f"{m}m {s}s"
    return f"{s}s"


STORAGE_LABELS = {"sd": "SD card", "littlefs": "Internal flash", "ram": "RAM only", "none": "None"}


def storage_label(value):
    return STORAGE_LABELS.get(value, value) if isinstance(value, str) else str(value)


def split_version(stamp):
    """('v1.03', '+5c8ae745cf') so the commit can be muted; joined text is unchanged."""
    text = str(stamp)
    release, plus, commit = text.partition("+")
    return release, plus + commit


def snapshot_counters(snapshot):
    """Boot-local counters, numerically sorted, with current-catalog titles."""
    rows = []
    for key, count in (snapshot or {}).get("counters", {}).items():
        number = int(key) if isinstance(key, str) and key.isascii() and key.isdigit() else None
        title = diagnostics_definition(number)["title"] if number is not None else "Unknown counter"
        rows.append({"label": f"E{key}" if number is not None else key, "title": title,
                     "count": count, "sort": (number is None, number or 0, str(key))})
    return sorted(rows, key=lambda row: row["sort"])


def _parse(iso):
    if not iso:
        return None
    try:
        return datetime.fromisoformat(str(iso).replace("Z", "+00:00"))
    except ValueError:
        return None


def _to_local(dt):
    """Convert an instant to the display timezone.

    A naive datetime is treated as UTC. That's the storage convention, and
    guessing "local" for a bare timestamp is how dates silently drift. An
    instant with no representable local time returns None, like a missing one.
    """
    if dt is None:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    try:
        return dt.astimezone(DISPLAY_TZ)
    except (OverflowError, ValueError):
        # Year 1 west of UTC, year 9999 east of it: no local time exists.
        # Treat the stamp as unknown (the trip is undated) rather than 500
        # every page that lists it.
        return None


def _history_trip_keys(conn, trip_key, parts=()):
    """Keys that identify the current trip and its live merge aliases."""
    canonical = trip_merges.canonical_key(conn, trip_key)
    keys = {trip_key, canonical, *parts}
    if not parts:
        keys.update(trip_merges.parts(conn, canonical))
    for (alias_key,) in conn.execute("SELECT alias_key FROM trip_merge_aliases"):
        if trip_merges.canonical_key(conn, alias_key) == canonical:
            keys.add(alias_key)
    return canonical, keys


def _history_row_dict(row):
    fields = ("id", "trip_key", "actor", "actor_role", "at", "action", "details")
    return dict(row) if isinstance(row, sqlite3.Row) else dict(zip(fields, row, strict=True))


def _history_order(value):
    stamp = _parse(value)
    if stamp is None:
        return datetime.min.replace(tzinfo=timezone.utc)
    if stamp.tzinfo is None:
        stamp = stamp.replace(tzinfo=timezone.utc)
    return stamp.astimezone(timezone.utc)


def _related_history_rows(conn, trip_key, parts=()):
    """History rows for a trip, its parts, aliases, and merge/split events."""
    _, keys = _history_trip_keys(conn, trip_key, parts)
    rows_by_id = {}
    ordered_keys = sorted(keys)
    # A merge can contain many recordings. Keep each IN list below SQLite's
    # conservative parameter limit instead of relying on a build-time limit.
    for start in range(0, len(ordered_keys), 400):
        chunk = ordered_keys[start:start + 400]
        placeholders = ",".join("?" for _ in chunk)
        for row in conn.execute(
            f"SELECT id, trip_key, actor, actor_role, at, action, details FROM trip_history "
            f"WHERE trip_key IN ({placeholders})", chunk,
        ):
            item = _history_row_dict(row)
            rows_by_id[item["id"]] = item
    for row in conn.execute(
        "SELECT id, trip_key, actor, actor_role, at, action, details FROM trip_history "
        "WHERE action IN ('merge', 'split')"
    ):
        item = _history_row_dict(row)
        try:
            details = json.loads(item["details"])
        except (TypeError, ValueError):
            details = {}
        item["parsed_details"] = details
        if set(details.get("parts") or ()) & keys:
            rows_by_id[item["id"]] = item
    result = list(rows_by_id.values())
    for item in result:
        if "parsed_details" not in item:
            try:
                item["parsed_details"] = json.loads(item["details"])
            except (TypeError, ValueError):
                item["parsed_details"] = {}
    result.sort(key=lambda item: (_history_order(item["at"]), item["id"]), reverse=True)
    return result


def _last_edited_lookup(conn):
    """Return a function mapping a trip to its latest edit, from one read of the tables.

    The merge tables and the history are read once here, whatever the number of
    trips, so an export costs the same few queries for 30 trips or 3,000. The
    function resolves a trip exactly like _related_history_rows: its own key,
    its parts and its live merge aliases, plus merge/split rows whose parts
    include one of those keys. Without any history row it falls back to the
    annotation and merge timestamps of older data.
    """
    part_rows = conn.execute(
        "SELECT merge_key, part_key FROM trip_merge_parts ORDER BY merge_key, position").fetchall()
    part_to_merge = {part: merge for merge, part in part_rows}
    merge_parts = {}
    for merge, part in part_rows:
        merge_parts.setdefault(merge, []).append(part)
    alias_to_merge = dict(conn.execute("SELECT alias_key, merge_key FROM trip_merge_aliases"))

    def canonical(key):
        return part_to_merge.get(key) or alias_to_merge.get(key) or key

    aliases = {}
    for alias_key in alias_to_merge:
        aliases.setdefault(canonical(alias_key), set()).add(alias_key)

    newest = {}  # key -> (instant, id, actor, role, at) of the latest row touching it

    def note(key, entry):
        if key not in newest or entry[:2] > newest[key][:2]:
            newest[key] = entry

    for row_id, key, actor, role, at, action, details in conn.execute(
        "SELECT id, trip_key, actor, actor_role, at, action, "
        "CASE WHEN action IN ('merge', 'split') THEN details END FROM trip_history"
    ):
        entry = (_history_order(at), row_id, actor, role, at)
        note(key, entry)
        if action in ("merge", "split"):
            try:
                details = json.loads(details)
            except (TypeError, ValueError):
                details = {}
            for part in set(details.get("parts") or ()) if isinstance(details, dict) else ():
                note(part, entry)

    stamps = {}  # key -> latest annotation or merge updated_at, for pre-history data
    for table in ("annotations", "trip_merges"):
        for key, stamp in conn.execute(
            f"SELECT trip_key, updated_at FROM {table} WHERE updated_at IS NOT NULL AND updated_at != ''"
        ):
            if _parse(stamp) and (key not in stamps or _history_order(stamp) > _history_order(stamps[key])):
                stamps[key] = stamp

    def lookup(trip):
        parts = trip.get("parts", ())
        merge = canonical(trip["trip_key"])
        keys = {trip["trip_key"], merge, *parts, *aliases.get(merge, ())}
        if not parts:
            keys.update(merge_parts.get(merge, ()))
        entries = [newest[key] for key in keys if key in newest]
        if entries:
            _, _, actor, role, at = max(entries, key=lambda entry: entry[:2])
            return {"actor": actor, "actor_role": role, "at": at, "pre_history": False}
        fallback = [stamps[key] for key in keys if key in stamps]
        if not fallback:
            return None
        return {"actor": None, "actor_role": None, "at": max(fallback, key=_history_order),
                "pre_history": True}

    return lookup


def _ever_annotated(conn, trip):
    # Current fields can be empty after a deliberate clear, so check history too.
    # A merge gets a new key, so look under the same keys "Last edited" uses:
    # the trip's own, its parts and its live merge aliases. Only 'annotate'
    # rows under those keys count, so ask for them directly rather than load
    # and parse the trip's whole related history on every page view.
    if trip_merges.annotated(trip):
        return True
    _, keys = _history_trip_keys(conn, trip["trip_key"], trip.get("parts", ()))
    ordered_keys = sorted(keys)
    # Same chunking as _related_history_rows: stay under SQLite's parameter limit.
    for start in range(0, len(ordered_keys), 400):
        chunk = ordered_keys[start:start + 400]
        placeholders = ",".join("?" for _ in chunk)
        if conn.execute(
            "SELECT 1 FROM trip_history "
            f"WHERE action = 'annotate' AND trip_key IN ({placeholders}) LIMIT 1",
            chunk,
        ).fetchone() is not None:
            return True
    return False


def _settled(conn, trip, closed):
    """Whether a trip is finished business: ever saved, or in a closed year.

    Nothing is looked up outside the home network on its own for these.
    """
    return _ever_annotated(conn, trip) or locked_year(trip, closed) is not None


def _unfinished_trips(conn, trips, year, closed):
    """Unsettled trips in list order. The same rule as _settled, for a whole list."""
    if year:
        trips, _ = year_members(trips, [], year)
    trips = [t for t in trips if not t.get("removal") and not trip_merges.annotated(t)]
    if not trips:
        return []
    saved = {row[0] for row in conn.execute(
        "SELECT DISTINCT trip_key FROM trip_history WHERE action = 'annotate'")}
    # A merge keeps the history of the keys that now lead to it.
    saved |= {trip_merges.canonical_key(conn, alias)
              for (alias,) in conn.execute("SELECT alias_key FROM trip_merge_aliases") if alias in saved}
    return [t for t in trips
            if not saved.intersection((t["trip_key"], *t.get("parts", ())))
            and not (closed and locked_year(t, closed))]


def _next_unfinished(trip_key, trips, unfinished):
    """The next unfinished trip down the list, starting again at the top."""
    order = {t["trip_key"]: index for index, t in enumerate(trips)}
    here = order.get(trip_key, -1)
    others = [t for t in unfinished if t["trip_key"] != trip_key]
    return next((t for t in others if order[t["trip_key"]] > here), others[0] if others else None)


def _known_places(trip, trips=None):
    """Places saved on other trips that end where this one does."""
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        if not conn.execute("SELECT EXISTS (SELECT 1 FROM annotations WHERE destination <> '') "
                            "OR EXISTS (SELECT 1 FROM trip_merges WHERE destination <> '')").fetchone()[0]:
            return []

    def read_end(key):
        ym, trip_id = key.split("/")
        ends = track_endpoints({"ym": ym, "id": trip_id})
        return (ends["end_latitude"], ends["end_longitude"]) if ends else None

    return known_places.find(DB_PATH, DATA_ROOT, trip, load_trips()[0] if trips is None else trips, read_end)


def _last_edited(conn, trip):
    """Find the latest edit across a trip's current and historical merge keys."""
    return _last_edited_lookup(conn)(trip)


def _set_export_last_edited(lookup, trip):
    info = lookup(trip)
    trip["last_edited"] = info
    trip["last_edited_by"] = (info["actor"] if info and not info["pre_history"] else
                              "unknown" if info else "")
    trip["last_edited_at"] = fmt_local_iso(info["at"]) if info else ""


def history_filters():
    """Validate bounded paging and a single optional canonical trip key."""
    if set(request.args) - {"page", "trip"} or any(
        len(request.args.getlist(key)) != 1 for key in request.args
    ):
        abort(400)
    raw_page = request.args.get("page", "1")
    if not re.fullmatch(r"[1-9][0-9]{0,6}", raw_page):
        abort(400)
    trip = request.args.get("trip", "")
    if trip and not trip_merges.TRIP_KEY_RE.fullmatch(trip):
        abort(400)
    return int(raw_page), trip or None


def valid_year(raw_year):
    """A four-digit calendar year (not 0000) as an int, else 400."""
    if not re.fullmatch(r"[0-9]{4}", raw_year or "") or int(raw_year) == 0:
        abort(400, description="Year must be a four-digit calendar year.")
    return int(raw_year)


def selected_year():
    raw_year = request.args.get("year", "")
    return valid_year(raw_year) if raw_year else None


def _may_start_in(ym, year):
    """Whether a trip filed under folder ym could have started in year.

    Ingest files each trip under its local END month, and a New Year's
    Eve drive can end in January. A trip with an unreadable summary has no
    start time, so its folder is the only clue to its year.
    """
    return ym.startswith(f"{year}-") or ym == f"{year + 1}-01"


def _folder_years(ym):
    """The years a trip with an unreadable summary may belong to, by folder."""
    if not trip_merges.YM_RE.fullmatch(ym):
        return set()  # not an ingest folder: no evidence of a year
    folder_year = int(ym[:4])
    return {folder_year, folder_year - 1} if ym.endswith("-01") else {folder_year}


def _trip_local_year(trip):
    """The local year of a trip's date anchor, or None (not its year shares)."""
    local = _to_local(_parse(_trip_date_anchor(trip)))
    return local.year if local else None


_year_distance_cache = {}
_year_distance_cache_lock = Lock()


def _crossing_years(trip):
    start = _trip_local_year(trip)
    until = _to_local(_parse(trip.get("recorded_until")) or _parse(trip.get("end_time")))
    return (start, until.year) if start and until and start != until.year else None


def _year_distances(keys, cut):
    """Cache track distances only, never summaries, annotations or year locks.

    Recheck containment before every lookup, and stamps after parsing, just
    like _cached_summary. Failed reads are retried on the next request.
    """
    def stamps():
        result = []
        for pair in trip_merges.source_file_pairs(DATA_ROOT, keys):
            for path in pair:
                stamp = _summary_stamp(path)
                if not os.access(path, os.R_OK):
                    raise PermissionError("Trip source cannot be read")
                result.append((path, stamp))
        return tuple(result)

    cache_key = (DATA_ROOT.resolve(), tuple(keys), cut)
    with _year_distance_cache_lock:
        stamp = stamps()
        cached = _year_distance_cache.get(cache_key)
        if cached and cached[0] == stamp:
            return cached[1]
        segments = [seg for parsed in trip_merges.parsed_parts(DATA_ROOT, keys) for seg in parsed["segments"]]
        sides = distance_sides({"segments": segments}, cut)
        if stamps() == stamp:
            if len(_year_distance_cache) >= 256:
                _year_distance_cache.clear()  # Entries for deleted trips never match again.
            _year_distance_cache[cache_key] = (stamp, sides)
        else:
            _year_distance_cache.pop(cache_key, None)
        return sides


def _year_allocation(trip):
    """Viewer-only shares of the saved total; ordinary reads need no GPX."""
    if trip.get("timing_status") == "untimed":
        return {}
    crossing = _crossing_years(trip)
    if not crossing:
        return {}
    old_year, new_year = crossing

    def whole(reason):
        return {"year_split_note": f"Crosses New Year; kept whole in {old_year}: {reason}."}

    if trip.get("timing_status") != "complete":
        return whole("the summary does not have complete timing")
    if new_year != old_year + 1:
        return whole("the recording spans more than one year end")
    cut = datetime(new_year, 1, 1, tzinfo=DISPLAY_TZ).astimezone(timezone.utc)
    keys = trip.get("parts") or [trip["trip_key"]]
    try:
        before, after = _year_distances(keys, cut)
    except (OSError, ValueError):
        return whole("the GPX is missing, unreadable, invalid or cannot be opened safely")
    if not after:
        return {}  # Only stationary cooldown recording passed midnight.
    total = trip.get("trip_distance_miles", trip["distance_miles"])
    old = round(total * before / (before + after), 3)
    new = round(total - old, 3)
    if new <= 0:
        return {}  # Nothing after midnight survives rounding: all of it is the start year's.
    if old <= 0:
        # Every counted mile is after midnight, so the new year owns the whole
        # drive. It is moved, not split: the full-miles export column stays blank.
        return {"year_shares": {new_year: total},
                "year_split_note": f"Starts in {old_year}; all of its counted miles are in {new_year}."}
    return {"year_shares": {old_year: old, new_year: new}, "trip_distance_miles": total}


def _mileage_years(trip):
    """Years with counted miles, falling back to the existing date anchor."""
    year = _trip_local_year(trip)
    return set(trip.get("year_shares") or ({year} if year else ()))


def year_distance_note(trip):
    if trip.get("other_year"):
        return (f"{trip['distance_miles']:.3f} of {trip['trip_distance_miles']:.3f} mi, "
                f"rest in {trip['other_year']}")
    if len(trip.get("year_shares") or ()) > 1:
        return "; ".join(f"{year}: {miles:.3f} mi" for year, miles in trip["year_shares"].items())
    return trip.get("year_split_note", "")


def year_members(trips, unreadable, year):
    """The trips of one local year: the single rule behind list, exports and review."""
    members = []
    for trip in trips:
        shares = trip.get("year_shares", {})
        if year in shares:
            other = next((y for y in shares if y != year), None)
            members.append({**trip, "distance_miles": shares[year], **({"other_year": other} if other else {})})
        elif not shares and _trip_local_year(trip) == year:
            members.append(trip)
    return (members,
            [t for t in unreadable if (_moved_saved_in_year(t, year) if t.get("moved_saved") else
                                      _saved_merge_in_year(t, year) if t.get("unused_merge") or t.get("damaged_merge") else
                                      any(_may_start_in(ym, year)
                                          for ym in (t.get("saved_months") or [t["ym"]])))])


def _saved_merge_years(trip):
    """Known years affected by a damaged or unused-name merge."""
    summary = trip.get("saved_summary", {})
    saved_year = _trip_local_year(summary)
    if trip.get("damaged_merge"):
        crossing = _crossing_years(summary)
        if crossing:
            return set(range(min(crossing), max(crossing) + 1))
    years = {saved_year} if saved_year is not None else set()
    for part in trip.get("counted_parts", ()):
        years |= _mileage_years({**part, **_year_allocation(part)})
    return years


def _saved_merge_in_year(trip, year):
    return _trip_local_year(trip.get("saved_summary", {})) is None or year in _saved_merge_years(trip)


def _moved_saved_in_year(entry, year):
    readable = [t for t in entry['affected_trips'] if 'problem' not in t]
    unreadable = [t for t in entry['affected_trips'] if 'problem' in t]
    members, broken = year_members(readable, unreadable, year)
    return any(_trip_local_year(t) is None for t in readable) or bool(members or broken)


MOVED_SAVED_CLOSE_REFUSAL = ("Saved purposes, notes or removals under an old month name no longer apply. "
                           "Resolve the folder warning on the trip list or year review before closing this year.")
MOVED_SAVED_CLOSED_NOTICE = ("This year is closed. Saved purposes, notes or removals under an old month name no longer apply. "
                           "The saved-versus-current comparison on this page shows the difference. "
                           "Reopen any closed year that locks the current trip before saving an annotation, "
                           "removing a trip again or choosing Keep trip in log.")


UNUSED_MERGE_CLOSE_REFUSAL = ("A saved merge under an unused month name has miles and purpose outside the totals. "
                              "Restore its original month name or use Undo saved merge before closing this year. "
                              "See Saved merges under unused month names on the year review.")
UNUSED_MERGE_CLOSED_NOTICE = ("This year is closed. A saved merge under an unused month name has miles and purpose outside the totals. "
                            "The saved-versus-current comparison on this page shows the difference. "
                            "Reopen this year before undoing the saved merge.")


def trip_neighbours(trip_key, trips, year=None):
    """Return (older, newer): Next goes down the list, Previous goes up.

    load_trips has already combined merged parts and separated unreadable
    summaries. Inside-merge recordings still have their own Map / Edit link.
    """
    live = [t for t in trips if not t.get("removal")]
    if year:
        live, _ = year_members(live, [], year)
    for index, trip in enumerate(live):
        if trip["trip_key"] == trip_key:
            return (live[index + 1] if index + 1 < len(live) else None,
                    live[index - 1] if index else None)
    return None, None


def _flag_trips_inside_merges(trips):
    """Give each trip a live merged trip already covers an "inside_merge" entry.

    The list and the year review show it so the double count can be undone.
    The totals and exports are not changed: which trips count is the
    admin's call (undo the merge, or remove the later recording).
    """
    by_key = {t["trip_key"]: t for t in trips}
    for key, cover in trip_merges.trips_inside_merges(trips).items():
        by_key[key]["inside_merge"] = {"ym": cover["ym"], "id": cover["id"], "trip_key": cover["trip_key"]}


def selected_trips(include_history=False, loaded=None, include_merge_history=False):
    """Use local year shares, or the date anchor when a trip cannot be split.

    Returns (trips, unreadable, year, years). Unreadable trips have no
    start time, so they're the exception: they go by folder.
    """
    year = selected_year()
    trips, unreadable = load_trips() if loaded is None else loaded
    _flag_trips_inside_merges(trips)
    years = {y for t in trips for y in _mileage_years(t)}
    years |= {y for t in unreadable if t.get('unused_merge') or t.get('damaged_merge')
              for y in _saved_merge_years(t)}
    selected = trips
    if year:
        years.add(year)
        selected, unreadable = year_members(trips, unreadable, year)
    if include_history:
        with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
            conn.row_factory = sqlite3.Row
            lookup = _last_edited_lookup(conn)
            closed = trip_log.closed_years(conn)
            relevant_closed = closed if year is None else {year: closed[year]} if year in closed else {}
            for trip in selected + unreadable:
                _set_export_last_edited(lookup, trip)
            for trip in selected:
                trip["received_after_close"] = "yes" if closed and late_in_closed_year(
                    trip, relevant_closed if trip.get("year_shares") else closed) else ""
            if include_merge_history:
                unreadable += [{**row, 'merge_history': True} for row in _merge_history_rows(conn, year, trips)]
    return selected, unreadable, year, sorted(years, reverse=True)


def mileage_totals(trips):
    """Include unset classifications so every selected mile is accounted for."""
    totals = {category: 0.0 for category in (*CATEGORIES, "unclassified")}
    for trip in trips:
        category = trip.get("category")
        bucket = category if category in CATEGORIES else "unclassified"
        totals[bucket] += trip.get("distance_miles") or 0
    # Sum before rounding: per-trip display rounding must not lose mileage.
    totals["all"] = sum(totals.values())
    return {category: round(miles, 3) for category, miles in totals.items()}


# ---------------------------------------------------------------------
# Closed years
# ---------------------------------------------------------------------


def received_after(trip, closed_at):
    """True if ingest stored the trip after closed_at (both are UTC stamps).

    A summary with no usable _received_at (written before ingest recorded it,
    or damaged) is never late: there is no evidence it arrived after the close.
    """
    received, closed = trip_log.parse_utc(trip.get("received_at")), trip_log.parse_utc(closed_at)
    return bool(received and closed and received > closed)


def late_in_closed_year(trip, closed):
    """True if trip belongs to a closed year and arrived after that year's close."""
    return any(received_after(trip, closed[year]["closed_at"])
               for year in trip_years(trip) & closed.keys())


def year_figures(members, unreadable):
    """What a year's totals are made of: the figures the review and exports show.

    members are the readable trips of the year, unreadable the ones whose miles
    can't be counted. trip_keys lets a later review name the trips that joined
    or left the year since a snapshot was taken.
    """
    totals = mileage_totals(members)
    counts = {category: 0 for category in totals}
    counts["all"] = len(members)
    for trip in members:
        counts[trip.get("category") if trip.get("category") in CATEGORIES else "unclassified"] += 1
    # A duplicate alias loses no mileage, so it is not missing at year close.
    return {"trips": len(members), "unreadable": sum(missing_mileage(t) for t in unreadable), "totals": totals, "counts": counts,
            "trip_keys": sorted(t["trip_key"] for t in members)}


def _live_year_members(conn, year):
    """(readable, unreadable) trips of one year, without removed ones. Caller holds the transaction."""
    trips, unreadable = _load_trips(conn, include_removed=True)
    return year_members([t for t in trips if "removal" not in t],
                        [t for t in unreadable if "removal" not in t], year)


def _recording_years(key):
    """Years the original recording filed under key may belong to.

    A merged trip hides its parts from the loaded lists, so a part's year has
    to come from its own summary file, by the same rule as any other trip.
    """
    if not trip_merges.TRIP_KEY_RE.fullmatch(key or ""):
        return set()
    summary, problem = _cached_summary(DATA_ROOT / f"{key}.json")
    if problem:
        return _folder_years(key.split("/")[0])
    return _mileage_years({**summary, **_year_allocation({**summary, "trip_key": key})})


def trip_years(trip):
    """Every year a trip counts as belonging to, for the closed-year lock.

    A readable trip belongs to each year with a share of its miles (or its
    date anchor when unsplit). An unreadable one goes by its folder.
    A merged trip also counts as belonging to the year of each of its parts,
    so a merge can't be used to edit a trip in a closed year. A trip with no
    date anchor has no year here, so it is never locked: the list and the
    exports file it only under "All years" either.
    """
    if "problem" in trip:
        years = _folder_years(trip["ym"])
    else:
        years = _mileage_years(trip)
    for part in trip.get("parts", ()):
        years |= _recording_years(part)
    return years


def locked_years(trip, closed):
    """Closed years blocking an edit, including a saved merge's existing locks."""
    hit = trip_years(trip) & closed.keys()
    if trip.get("unused_merge") or trip.get("damaged_merge"):
        hit |= {y for y in closed if _saved_merge_in_year(trip, y)}
    return hit


def locked_year(trip, closed):
    """The earliest closed year the trip belongs to, or None. closed: closed_years()."""
    hit = locked_years(trip, closed)
    return min(hit) if hit else None


def _abort_if_year_closed(closed, *trips):
    """409 for an edit that touches a trip in a closed year."""
    for trip in trips:
        year = locked_year(trip, closed)
        if year:
            abort(409, description=(
                f"{year} is closed for edits. The admin can reopen it on the year review page."))


def _abort_if_key_in_closed_year(conn, *keys):
    """The same refusal for routes that only have the trip's canonical key.

    Caller holds its BEGIN IMMEDIATE transaction and has set conn.row_factory
    to sqlite3.Row. A key that matches no trip is left to the route's own
    404/409, and with no closed year nothing is loaded.
    """
    closed = trip_log.closed_years(conn)
    if not closed:
        return
    trips, unreadable = load_trips(conn, include_removed=True)
    by_key = {t["trip_key"]: t for t in trips + unreadable}
    _abort_if_year_closed(closed, *(by_key[key] for key in keys if key in by_key))


def is_short_trip(trip):
    """True when a readable trip's counted distance is below SHORT_TRIP_MILES."""
    if not isinstance(trip, dict) or trip.get("folder") or trip.get("problem"):
        return False
    distance = (trip.get("trip_distance_miles", trip.get("distance_miles"))
                if trip.get("other_year") else trip.get("distance_miles"))
    return _is_number(distance) and 0 <= distance < SHORT_TRIP_MILES


def saved_on(count):
    return f"Saved on {count} trip{'' if count == 1 else 's'}"


def fmt_feet(meters):
    # Parking spots and GPS are not exact; tens of feet are honest.
    return f"{max(10, round(meters * 3.28084, -1)):.0f} ft"


app.jinja_env.globals.update(
    fmt_date=fmt_date, fmt_day=fmt_day, fmt_trip_date=fmt_trip_date, fmt_duration=fmt_duration,
    fmt_speed=fmt_speed, csrf_token=_csrf_token, annotation_max=ANNOTATION_MAX_CHARS,
    fmt_uptime=fmt_uptime, storage_label=storage_label, split_version=split_version,
    snapshot_counters=snapshot_counters,
    year_distance_note=year_distance_note,
    is_short_trip=is_short_trip, saved_on=saved_on, fmt_feet=fmt_feet,
    short_trip_title=SHORT_TRIP_TITLE,
)


# ---------------------------------------------------------------------
# Templates
# ---------------------------------------------------------------------

THEME_HEAD = """
<meta name="viewport" content="width=device-width, initial-scale=1">
<script id="theme-init">
  (function () {
    var root = document.documentElement;
    var mode;
    try { mode = localStorage.getItem('viewer-theme'); } catch (e) {}
    if (mode === 'light' || mode === 'dark') root.dataset.theme = mode;
    document.addEventListener('DOMContentLoaded', function () {
      var menu = document.querySelector('[data-header-menu]');
      var actions = document.querySelector('.header-actions');
      if (menu && actions) {
        menu.hidden = false;
        actions.id = 'header-actions';
        menu.setAttribute('aria-controls', actions.id);
        menu.addEventListener('click', function () {
          var expanded = menu.getAttribute('aria-expanded') !== 'true';
          menu.setAttribute('aria-expanded', String(expanded));
          actions.classList.toggle('menu-open', expanded);
        });
        document.addEventListener('keydown', function (event) {
          if (event.key === 'Escape' && menu.getAttribute('aria-expanded') === 'true') {
            menu.setAttribute('aria-expanded', 'false');
            actions.classList.remove('menu-open');
            menu.focus();
          }
        });
      }
      var button = document.querySelector('[data-theme-toggle]');
      function label() {
        var current = root.dataset.theme || 'auto';
        button.textContent = 'Theme: ' + current[0].toUpperCase() + current.slice(1);
      }
      label();
      button.addEventListener('click', function () {
        var next = {auto: 'light', light: 'dark', dark: 'auto'}[root.dataset.theme || 'auto'];
        try {
          if (next === 'auto') localStorage.removeItem('viewer-theme');
          else localStorage.setItem('viewer-theme', next);
        } catch (e) { next = 'auto'; }
        if (next === 'auto') delete root.dataset.theme;
        else root.dataset.theme = next;
        label();
      });
    });
  }());
</script>
"""

THEME_BUTTON = '<button type="button" class="theme-toggle" data-theme-toggle>Theme: Auto</button>'

ACCOUNT_BUTTON = """
{% if g.role %}
<span class="account-name">{{ g.user }} ({{ 'Admin' if g.role == 'admin' else 'Everyday' }})</span>
{% if g.role == 'admin' %}<a class="account-link" href="{{ url_for('admin') }}">Admin</a>
{% else %}<a class="account-link" href="{{ url_for('account_password') }}">Change password</a>{% endif %}
{% endif %}
"""

DEVICE_HEALTH_BUTTON = """
{% if request.endpoint == 'device_health' %}
<span class="device-health" aria-current="page">Device health</span>
{% else %}
<a class="device-health" href="{{ url_for('device_health') }}">Device health</a>
{% endif %}
"""

# Reuse the dark palette for OS preference and the explicit override.
DARK_THEME_CSS = """
    --auto-on-bg: #183d25; --auto-on-text: #b2f2bb;
    --auto-off-bg: #252c34; --auto-off-text: #e9ecef;
    --nav-bg: #fb923c; --nav-text: #15191e; --nav-hover: #fdba74;
    --page-bg: #15191e; --text: #e9ecef; --header-bg: #123b60;
    --table-head-bg: #252c34; --border: #414b57; --row-hover-bg: #20262d;
    --tag-bg: #343e49; --business-bg: #183d25; --business-text: #b2f2bb;
    --personal-bg: #173952; --personal-text: #a5d8ff;
    --other-bg: #493916; --other-text: #ffe69c; --muted: #adb5bd;
    --warn-bg: #421e24; --warn-text: #ffc9c9; --warn-border: #88434e;
    --button-bg: #1864ab; --secondary-bg: #495057;
    --input-bg: #20262d; --input-text: #e9ecef; --input-border: #66717e;
    --login-bg: #15191e; --card-bg: #20262d; --heading: #a5d8ff;
    --card-shadow: rgba(0,0,0,.35); --login-input-border: #66717e;
    --map-bg: #20262d; --map-border: #414b57;
    --tile-filter: invert(1) hue-rotate(180deg) brightness(.95) contrast(.9);
    --map-control-bg: #252c34; --map-control-text: #e9ecef;
    --map-control-hover: #343e49; --map-control-disabled: #adb5bd;
    --map-control-border: #66717e; --attribution-bg: rgba(32,38,45,.95);
    --attribution-text: #e9ecef; --map-link: #a5d8ff;
"""

THEME_CSS = """
  :root {
    --auto-on-bg: #d3f9d8; --auto-on-text: #145523;
    --auto-off-bg: #f1f3f5; --auto-off-text: #343a40;
    --nav-bg: #c2410c; --nav-text: #fff; --nav-hover: #9a3412;
    color-scheme: light dark;
    --page-bg: #fff; --text: #1a1a1a; --header-bg: #1864ab; --header-text: #fff;
    --header-button-bg: rgba(0,0,0,.18); --header-button-text: #fff;
    --header-button-border: rgba(255,255,255,.55); --header-button-hover: rgba(0,0,0,.30);
    --table-head-bg: #f1f3f5; --border: #e0e0e0; --row-hover-bg: #f8f9fa;
    --tag-bg: transparent; --business-bg: #d3f9d8; --business-text: #277c38;
    --personal-bg: #e7f5ff; --personal-text: #1971c2;
    --other-bg: #fff3bf; --other-text: #ac5900; --muted: #6c747c;
    --warn-bg: #fff5f5; --warn-text: #c92a2a; --warn-border: #ffc9c9;
    --button-bg: #1864ab; --button-text: #fff; --secondary-bg: #495057;
    --input-bg: #fff; --input-text: #000; --input-border: #767676;
    --login-bg: #f1f3f5; --card-bg: #fff; --heading: #1864ab;
    --card-shadow: rgba(0,0,0,.10); --login-input-border: #ced4da;
    --map-bg: #ddd; --map-border: #ced4da; --tile-filter: none;
    --map-control-bg: #fff; --map-control-text: #000; --map-control-hover: #f4f4f4;
    --map-control-disabled: #707070; --map-control-border: #ccc;
    --attribution-bg: rgba(255,255,255,.8); --attribution-text: #333; --map-link: #005d83;
  }
  @media (prefers-color-scheme: dark) {
    :root:not([data-theme="light"]) {
""" + DARK_THEME_CSS + """
    }
  }
  :root[data-theme="dark"] {
    color-scheme: dark;
""" + DARK_THEME_CSS + """
  }
  :root[data-theme="light"] { color-scheme: light; }
  .server-version { color: var(--muted); font-size: 12px; text-align: center;
                    padding: 16px; overflow-wrap: anywhere; }
"""

BASE_CSS = THEME_CSS + """
  body { font-family: system-ui, sans-serif; margin: 0; color: var(--text); background: var(--page-bg); }
  header { background: var(--header-bg); color: var(--header-text); padding: 14px 22px;
           display: flex; align-items: center; justify-content: space-between; flex-wrap: wrap; gap: 12px; }
  header a { color: var(--header-text); text-decoration: none; font-weight: 600; }
  .header-menu { display: none; background: var(--header-button-bg); color: var(--header-button-text);
    border: 1px solid var(--header-button-border); border-radius: 5px; padding: 5px 12px; font: inherit; cursor: pointer; }
  @media (max-width: 599px) {
    header { padding: 10px 16px; gap: 8px; }
    .header-menu:not([hidden]) { display: block; margin-left: auto; }
    .header-menu:not([hidden]) + .header-actions { display: none; }
    .header-menu:not([hidden]) + .header-actions.menu-open { display: flex; flex-basis: 100%; }
    body .wrap { padding: 14px 16px; }
    .trip-title h2 { font-size: 20px; margin: 12px 0 2px; }
    .trip-title p { font-size: 13px; margin: 0 0 8px; }
    .trip-info .stats { flex-wrap: nowrap; gap: 12px; margin: 8px 0; }
    .trip-info .stat { min-width: 0; }
    .trip-info .stat b { font-size: 16px; }
    .trip-info .stat span { font-size: 11px; }
  }
  .header-actions { display: flex; gap: 8px; align-items: center; flex-wrap: wrap;
                    justify-content: flex-end; margin-left: auto; }
  .header-version { color: var(--header-text); opacity: .85; font-size: 12px; white-space: nowrap; }
  header form.logout { margin: 0; }
  header form.logout button, header .theme-toggle, header .device-health, header .account-link {
           background: var(--header-button-bg); color: var(--header-button-text);
           border: 1px solid var(--header-button-border); padding: 5px 12px;
           border-radius: 5px; font: 13px/1.4 system-ui, sans-serif; white-space: nowrap; }
  header form.logout button, header .theme-toggle, header a.device-health, header .account-link { cursor: pointer; }
  header form.logout button:hover, header .theme-toggle:hover, header a.device-health:hover, header .account-link:hover {
           background: var(--header-button-hover); }
  header form.logout button:focus-visible, header .theme-toggle:focus-visible, header a.device-health:focus-visible, header .account-link:focus-visible {
           outline: 2px solid var(--header-text); outline-offset: 3px; }
  header .device-health[aria-current="page"] {
           background: var(--header-text); color: var(--header-bg); }
  .wrap { padding: 22px; }
  table { border-collapse: collapse; width: 100%; }
  .trip-table { overflow-x: auto; }
  th, td { text-align: left; padding: 8px 10px; border-bottom: 1px solid var(--border); }
  th { background: var(--table-head-bg); font-size: 13px; text-transform: uppercase; letter-spacing: .03em; }
  tr:hover td { background: var(--row-hover-bg); }
  .tag { background: var(--tag-bg); font-size: 12px; padding: 2px 8px; border-radius: 10px; }
  .short-trip { display: inline-block; font-weight: 600; white-space: nowrap; }
  .c-dist .short-trip { margin-left: 4px; }
  /* Phones: each trip-list row becomes a card, so Map / Edit is on screen without a sideways swipe. */
  @media (max-width: 599px) {
    .trip-table { overflow-x: visible; }
    .trip-table table, .trip-table tbody, .trip-table tr, .trip-table td { display: block; }
    .trip-table .trip-head { display: none; }
    .trip-table .trip-row { display: grid; grid-template-columns: auto auto auto 1fr auto;
      grid-template-areas: "date date date date open" "dist dur avg avg avg"
                           "purpose purpose purpose purpose purpose" "dest dest dest dest dest"
                           "note note note note note";
      gap: 4px 14px; align-items: baseline; padding: 10px 12px; margin: 0 0 10px;
      border: 1px solid var(--border); border-radius: 8px; background: var(--card-bg); }
    .trip-table .trip-row td { padding: 0; border: 0; background: none; min-width: 0; overflow-wrap: anywhere; }
    .trip-table .c-date { grid-area: date; font-weight: 600; }
    .trip-table .c-dist { grid-area: dist; }
    .trip-table .c-dur { grid-area: dur; }
    .trip-table .c-avg { grid-area: avg; }
    .trip-table .c-avg::after { content: " avg mph"; color: var(--muted); }
    .trip-table .c-purpose { grid-area: purpose; }
    .trip-table .c-purpose::before { content: "Purpose: "; color: var(--muted); }
    .trip-table .c-dest { grid-area: dest; }
    .trip-table .c-dest::before { content: "Destination: "; color: var(--muted); }
    .trip-table .c-note { grid-area: note; }
    .trip-table .c-note::before { content: "Note: "; color: var(--muted); }
    .trip-table .c-dest:empty, .trip-table .c-note:empty { display: none; }
    .trip-table .c-dist, .trip-table .c-dur, .trip-table .c-avg, .trip-table .c-open .btn { white-space: nowrap; }
    .trip-table .c-open { grid-area: open; align-self: center; }
  }
  .business { background: var(--business-bg); color: var(--business-text); }
  .personal { background: var(--personal-bg); color: var(--personal-text); }
  .other    { background: var(--other-bg); color: var(--other-text); }
  .muted { color: var(--muted); }
  .warn { background: var(--warn-bg); color: var(--warn-text); border: 1px solid var(--warn-border);
          padding: 10px 14px; border-radius: 6px; margin-bottom: 16px; font-size: 14px; }
  .warn ul { margin: 6px 0 0; padding-left: 20px; }
  .btn { display: inline-block; background: var(--button-bg); color: var(--button-text); padding: 8px 14px;
         border-radius: 6px; text-decoration: none; border: none; cursor: pointer; font-size: 14px; }
  .btn[hidden] { display: none; }
  .btn.secondary { background: var(--secondary-bg); }
  .trip-nav { display: flex; flex-wrap: wrap; gap: 10px; }
  .trip-nav .btn { background: var(--nav-bg); color: var(--nav-text); }
  .trip-nav a:hover { background: var(--nav-hover); }
  .trip-nav a:focus-visible { outline: 2px solid var(--text); outline-offset: 3px;
                             background: var(--nav-hover); }
  .trip-nav .auto-lookup { background: var(--auto-off-bg); color: var(--auto-off-text);
    border: 2px solid currentColor; border-radius: 24px; }
  .trip-nav .auto-lookup[aria-pressed="true"] { background: var(--auto-on-bg); color: var(--auto-on-text); }
  .trip-nav .auto-lookup[hidden] { display: none; }
  .trip-nav button:focus-visible { outline: 2px solid var(--text); outline-offset: 3px; }
  .trip-nav [aria-disabled="true"] { opacity: .65; cursor: default; }
  button.btn:disabled, button.btn[aria-disabled="true"] { opacity: .65; cursor: default; }
  .endpoint-place { margin: 16px 0; overflow-wrap: anywhere; }
  .toolbar { margin-bottom: 16px; display: flex; gap: 10px; align-items: center; flex-wrap: wrap; }
  .stats { display: flex; gap: 26px; flex-wrap: wrap; margin: 12px 0; }
  .stat b { display: block; font-size: 22px; }
  .stat span { color: var(--muted); font-size: 13px; }
  #map { height: 460px; border: 1px solid var(--map-border); border-radius: 8px; background: var(--map-bg); }
  .leaflet-tile-pane { filter: var(--tile-filter); }
  .leaflet-bar a { background: var(--map-control-bg); color: var(--map-control-text);
                   border-bottom-color: var(--map-control-border); }
  .leaflet-bar a:hover, .leaflet-bar a:focus { background: var(--map-control-hover); }
  .leaflet-bar a.leaflet-disabled { background: var(--map-control-hover); color: var(--map-control-disabled); }
  .leaflet-container .leaflet-control-attribution { background: var(--attribution-bg); color: var(--attribution-text); }
  .leaflet-control-attribution a { color: var(--map-link); }
  @media (min-width: 900px) {
    .trip-top.has-nav { display: flex; flex-wrap: wrap; align-items: center; gap: 16px 24px; }
    .trip-top.has-nav .trip-nav { flex: none; }
    .trip-top.has-nav .trip-info { border-left: 1px solid var(--border); padding-left: 24px; min-width: 0; }
    .trip-top.has-nav .trip-title { display: flex; flex-wrap: wrap; align-items: baseline; gap: 6px 16px; }
    .trip-top.has-nav h2 { margin: 0; }
    .trip-top.has-nav .trip-title p { margin: 0; font-size: 14px; }
    .trip-top.has-nav .stats { margin: 6px 0 0; }
  }
  .end-suggestion { display: flex; align-items: center; gap: 8px; margin-top: 6px; font-size: 13px; overflow-wrap: anywhere; }
  .end-suggestion .btn { padding: 4px 10px; flex: none; white-space: nowrap; }
  .to-finish { align-self: center; font-weight: 600; }
  .to-finish a { color: var(--text); }
  @media (max-width: 599px) {
    /* Moving between trips on the first line, the lookup switches on the next. */
    .trip-nav { row-gap: 5px; }    /* counted twice around the line break */
    .trip-nav .to-finish { order: 1; }
    .trip-nav::after { content: ""; order: 2; flex-basis: 100%; }
    .trip-nav .auto-lookup { order: 3; }
  }
  .place-source { margin: 6px 0 0; font-size: 13px; overflow-wrap: anywhere; }
  .place-source b { color: var(--auto-on-text); }
  .place-source:empty { display: none; }
  .place-choices { display: grid; gap: 5px; margin-top: 6px; }
  .place-choices:empty { display: none; }
  .place-choices button { display: flex; justify-content: space-between; align-items: center; gap: 10px;
    padding: 7px 10px; border: 1px solid var(--input-border); border-radius: 6px; background: var(--input-bg);
    color: var(--input-text); font: inherit; font-size: 14px; text-align: left; cursor: pointer; overflow-wrap: anywhere; }
  .place-choices button[hidden] { display: none; }
  .place-choices button:hover { background: var(--row-hover-bg); }
  .place-choices button[aria-pressed="true"] { outline: 2px solid var(--auto-on-text); outline-offset: -2px; }
  .place-choices button:focus-visible, .link-button:focus-visible { outline: 3px solid var(--text); outline-offset: 2px; }
  .place-choices small { display: block; color: var(--muted); font-size: 13px; }
  .place-choices i { font-style: normal; font-size: 13px; white-space: nowrap; }
  .link-button { background: none; border: 0; padding: 4px 0; color: var(--text); font: inherit; font-size: 13px;
    text-decoration: underline; cursor: pointer; }
  .link-button[hidden] { display: none; }
  .nearby-credit { font-size: 12px; margin: 6px 0 0; }
  .save-row { display: flex; flex-wrap: wrap; gap: 8px; }
  .autofill-note { margin: 4px 0 0; font-size: 13px; font-weight: 600; color: var(--auto-on-text); }
  .purpose-choices { border: 0; padding: 0; margin: 10px 0 0; display: flex; gap: 6px; flex-wrap: wrap; }
  .purpose-choices legend { font-size: 14px; font-weight: 600; margin-bottom: 4px; }
  .purpose-choice { position: relative; margin: 0; cursor: pointer; }
  .purpose-choice input { position: absolute; opacity: 0; width: 1px; height: 1px; }
  .purpose-choice span { display: block; padding: 7px 10px; border: 1px solid var(--input-border);
    border-radius: 6px; background: var(--input-bg); color: var(--input-text); font-weight: normal; }
  .purpose-choice input:checked + span { outline: 2px solid currentColor; outline-offset: -2px; font-weight: 700; }
  .purpose-choice input:checked + .business { background: var(--business-bg); color: var(--business-text); }
  .purpose-choice input:checked + .personal { background: var(--personal-bg); color: var(--personal-text); }
  .purpose-choice input:checked + .other { background: var(--other-bg); color: var(--other-text); }
  .purpose-choice input:focus-visible + span { outline: 3px solid var(--text); outline-offset: 3px; }
  .purpose-none span { font-size: 12px; }
  .trip-layout { display: grid; gap: 18px; margin-top: 14px; }
  .annotation-panel { background: var(--card-bg); border: 1px solid var(--border);
    border-radius: 8px; padding: 4px 16px 12px; min-width: 0; }
  .annotation-panel form.annotate { margin-top: 0; max-width: none; }
  .trip-map { min-width: 0; }
  @media (min-width: 900px) {
    .trip-layout { grid-template-columns: 360px minmax(0, 1fr); }
    .annotation-panel { grid-column: 1; grid-row: 1; }
    .trip-map { grid-column: 2; grid-row: 1; }
  }
  form.annotate { margin-top: 18px; max-width: 520px; }
  label { display: block; margin: 10px 0 4px; font-weight: 600; font-size: 14px; }
  select, textarea, input[type=text], input[type=password] { width: 100%; padding: 8px; font-size: 14px; box-sizing: border-box;
      background: var(--input-bg); color: var(--input-text);
      border: 1px solid var(--input-border); border-radius: 4px; }
"""

@app.context_processor
def version_context():
    return {"server_version": server_version()}


@app.context_processor
def map_context():
    return {"map_tile_url": MAP_TILE_URL, "map_tile_attribution": MAP_TILE_ATTRIBUTION}


VERSION_FOOTER = '<footer class="server-version">Server {{ server_version }}</footer>'
VERSION_HEADER = '<div class="header-version">Server {{ server_version }}</div>'


ACCOUNT_HEADER = """
{% if g.role %}<header><a href="{{ url_for('index') }}">Trips</a><button type="button" class="header-menu" data-header-menu aria-expanded="false" hidden>Menu</button><div class="header-actions">
""" + VERSION_HEADER + DEVICE_HEALTH_BUTTON + ACCOUNT_BUTTON + THEME_BUTTON + """
<form class="logout" method="post" action="{{ url_for('logout') }}">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}"><button type="submit">Log out</button>
</form></div></header>{% endif %}
"""

PASSWORD_FIELDS = """
<label>New password <input type="password" name="password" minlength="8" maxlength="1024" autocomplete="new-password" required></label>
<label>Confirm new password <input type="password" name="confirm_password" minlength="8" maxlength="1024" autocomplete="new-password" required></label>
"""

ACCOUNT_HTML = """
<!doctype html><html><head><meta charset="utf-8">
<title>{{ title }}</title>""" + THEME_HEAD + """<style>""" + BASE_CSS + """
.login-form { max-width: 420px; margin-bottom: 20px; }
.login-table { overflow-x: auto; }
.login-table td { vertical-align: top; }
.login-table form { margin: 8px 0; }
.login-table input[type=password] { min-width: 180px; }
.account-name { overflow-wrap: anywhere; }
</style></head><body>
""" + ACCOUNT_HEADER + """<main class="wrap"><h1>{{ title }}</h1>
{% if message %}<p role="status">{{ message }}</p>{% endif %}
{% if title == 'Admin' %}<p>{{ admin_username }}: Admin (set in viewer.env)</p>
<p><a class="btn secondary" href="{{ url_for('admin_removed') }}">Removed trips</a></p>
<p><a class="btn secondary" href="{{ url_for('admin_history') }}">Change history</a></p>
<h2>Diagnostics history</h2>
<p>Events older than the number of days below are deleted. Current device health is kept.
Older events are deleted the next time the tracker uploads diagnostics.</p>
{% if retention_warning %}<p role="alert">{{ retention_warning }}</p>{% endif %}
<form method="post" class="login-form">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<input type="hidden" name="action" value="diagnostics-retention">
<label>Days of diagnostics events to keep
<input type="number" name="events_retention_days" min="30" max="3650" step="1" value="{{ retention.days }}" required></label>
<p class="muted">Whole days, 30 to 3650. Deleted events cannot be recovered except from a backup.</p>
<button class="btn" type="submit">Save diagnostics retention</button></form>
{% if retention.updated_at %}<p class="muted">Last changed by {{ retention.updated_by }} on {{ fmt_date(retention.updated_at) }} ({{ timezone }}).</p>{% endif %}
<h2>Year review</h2>
<p class="muted">Check a year's log before filing, then close it so nothing in it changes by accident.</p>
<table class="year-table"><tr><th>Year</th><th>Status</th><th></th></tr>
{% for item in year_list %}<tr><td>{{ item.year }}</td>
<td>{% if item.closed %}Closed by {{ item.closed.closed_by }} on {{ fmt_day(item.closed.closed_at) }}{% else %}Open{% endif %}</td>
<td><a class="btn secondary" href="{{ url_for('admin_year', year=item.year) }}">Review {{ item.year }}</a></td></tr>
{% else %}<tr><td colspan="3" class="muted">No trips yet.</td></tr>{% endfor %}</table>
<h2>Everyday logins</h2><div class="login-table">
<table><tr><th>Everyday login</th><th>Status</th><th>Created ({{ timezone }})</th><th>Actions</th></tr>
{% for user in logins %}<tr><td>{{ user.username }}</td><td>{{ 'disabled' if user.disabled else 'enabled' }}</td>
<td>{{ fmt_date(user.created_at) }}</td><td>
<form method="post">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<input type="hidden" name="username" value="{{ user.username }}">
<input type="hidden" name="action" value="reset-password">
""" + PASSWORD_FIELDS + """<button class="btn" type="submit">Reset password for {{ user.username }}</button></form>
<form method="post">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<input type="hidden" name="username" value="{{ user.username }}">
<input type="hidden" name="action" value="{{ 'enable' if user.disabled else 'disable' }}">
<button class="btn secondary" type="submit">{{ 'Enable' if user.disabled else 'Disable' }} {{ user.username }}</button></form>
<form method="post">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<input type="hidden" name="username" value="{{ user.username }}">
<input type="hidden" name="action" value="remove">
<label><input type="checkbox" name="confirm" value="yes" required> Confirm removing {{ user.username }}</label>
<button class="btn secondary" type="submit">Remove {{ user.username }}</button></form>
</td></tr>{% else %}<tr><td colspan="4">No everyday logins.</td></tr>{% endfor %}</table></div>
<h2>Add everyday login</h2><form method="post" class="login-form">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}"><input type="hidden" name="action" value="add">
<label>Username <input type="text" name="username" maxlength="64" autocomplete="off" required></label>
""" + PASSWORD_FIELDS + """<button class="btn" type="submit">Add everyday login</button></form>
{% elif g.role == 'admin' %}<p>The admin password lives in viewer.env. Rerun <code>bash install.sh</code> and answer n to keeping the login to change it.</p>
{% else %}<form method="post" class="login-form">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<label>Current password <input type="password" name="current_password" autocomplete="current-password" required></label>
""" + PASSWORD_FIELDS + """<button class="btn" type="submit">Change password</button></form>{% endif %}
</main></body></html>
"""


ERROR_HTML = """
<!doctype html><html><head><meta charset="utf-8"><title>{{ error.name }}</title>
""" + THEME_HEAD + """<style>""" + BASE_CSS + """</style></head><body>
""" + ACCOUNT_HEADER + """<main class="wrap"><h1>{{ error.code }} {{ error.name }}</h1>
<p>{{ error.description }}</p></main>
{% if not g.role %}""" + VERSION_FOOTER + """{% endif %}</body></html>
"""


@app.errorhandler(HTTPException)
def http_error(error):
    # Keep status and headers (such as Allow on 405), and include the footer
    # on error pages as well as the normal templates.
    response = error.get_response()
    response.set_data(render_template_string(ERROR_HTML, error=error))
    return response


LOGIN_HTML = """
<!doctype html><html><head><meta charset="utf-8"><title>Sign in · Mileage Tracker</title>
""" + THEME_HEAD + """<style>""" + THEME_CSS + """
  body { font-family: system-ui, sans-serif; background: var(--login-bg); color: var(--input-text); margin: 0;
         display: flex; min-height: 100vh; align-items: center; justify-content: center; }
  .card { background: var(--card-bg); padding: 30px 32px; border-radius: 10px; width: 320px;
          box-shadow: 0 2px 14px var(--card-shadow); }
  h1 { font-size: 19px; margin: 0 0 20px; color: var(--heading); }
  label { display: block; font-size: 13px; font-weight: 600; margin: 12px 0 4px; }
  input { width: 100%; padding: 9px; font-size: 14px; box-sizing: border-box;
          border: 1px solid var(--login-input-border); border-radius: 5px;
          background: var(--input-bg); color: var(--input-text); }
  button { width: 100%; margin-top: 20px; background: var(--button-bg); color: var(--button-text); border: none;
           padding: 10px; border-radius: 6px; font-size: 15px; cursor: pointer; }
  .theme-toggle { width: auto; margin-top: 14px; padding: 5px 10px; font-size: 13px;
                  background: transparent; color: var(--muted);
                  border: 1px solid var(--login-input-border); border-radius: 6px; }
  .theme-toggle:hover { background: var(--row-hover-bg); border-color: var(--muted); }
  .err { background: var(--warn-bg); color: var(--warn-text); border: 1px solid var(--warn-border);
         padding: 9px 11px; border-radius: 5px; font-size: 13px; margin-bottom: 4px; }
</style></head><body>
  <div class="card">
    <h1>🚗 Mileage Tracker</h1>
    {% if error %}<p class="err">{{ error }}</p>{% endif %}
    <form method="post">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <label for="username">Username</label>
      <input id="username" name="username" autocomplete="username" autofocus required>
      <label for="password">Password</label>
      <input id="password" name="password" type="password"
             autocomplete="current-password" required>
      <button type="submit">Sign in</button>
    </form>
    """ + THEME_BUTTON + VERSION_FOOTER + """
  </div>
</body></html>
"""

LIST_HTML = """
<!doctype html><html><head><meta charset="utf-8"><title>Mileage Trips</title>
""" + THEME_HEAD + """<style>""" + BASE_CSS + """</style></head><body>
<header><a href="{{ url_for('index') }}">🚗 Mileage Tracker</a>
  <button type="button" class="header-menu" data-header-menu aria-expanded="false" hidden>Menu</button><div class="header-actions">
    """ + VERSION_HEADER + DEVICE_HEALTH_BUTTON + ACCOUNT_BUTTON + THEME_BUTTON + """
    <form class="logout" method="post" action="{{ url_for('logout') }}">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <button type="submit">Log out</button>
    </form>
  </div>
</header>
<div class="wrap">
  {% if upload_blocks %}
  <div class="warn" role="alert"><b>Uploads are blocked.</b> {{ all_uploads_refusal }}
    Folders: {% for entry in upload_blocks %}<code>{{ entry.trip_key }}</code>{% if not loop.last %}, {% endif %}{% endfor %}.
    {% if g.role == 'admin' %}<a href="{{ url_for('index') }}">Review the folder warnings in All years and follow their repair steps.</a>
    {% else %}Please tell the admin about these folders.{% endif %}
  </div>
  {% endif %}
  {% if unreadable %}
  <div class="warn" role="alert">
    {% set missing = unreadable|select('missing_mileage')|list %}
    {% set files = missing|rejectattr("folder")|list %}
    {% set folders = missing|selectattr("folder")|list %}
    {% if missing %}<b>{% if files %}{{ files|length }} trip file(s) can't be read.{% endif %}{% if folders %} {{ folders|length }} month folder(s) can't be read.{% endif %}</b>
    Their miles can't be counted, so the totals below may be short.
    The exports list these entries as unreadable, without miles.
    {% if files %}To rebuild a damaged summary from its GPX, see DEPLOY_DEBIAN.md → Troubleshooting.{% endif %}
    {% endif %}
    <ul>
      {% for u in unreadable %}
      {% if u.get('folder') %}
      <li><code>{{ u.trip_key }}</code> ({% if u.get('unused_merge') %}saved merge{% else %}month folder{% endif %}): {{ folder_message(u, g.role) }}
        {% if u.get('unused_merge') and g.role == 'admin' %}
        <form method="post" action="{{ url_for('undo_unused_merge', ym=u.ym, merge_id=u.id) }}">
          <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
          <label><input type="checkbox" name="confirm" value="yes" required>
            Remove this unused merge and its merged annotation. {{ unused_merge_undo_effect(u) }}</label>
          <button class="btn" type="submit">Undo saved merge</button>
        </form>
        {% endif %}
      </li>
      {% else %}
      <li><code>{% if u.get('parts') %}{{ u.gpx_file }}{% else %}{{ u.trip_key }}.{{ u.get('problem_file') or 'json' }}{% endif %}</code>{% if not u.get('parts') and u.get('refused_file') == 'gpx' and u.get('problem_file') == 'json' %} (its GPX links outside the data folder){% elif not u.has_gpx and (u.get('parts') or not u.get('refused_file')) %} (no GPX either){% endif %}: {{ folder_message(u, g.role) if u.get('damaged_merge') else u.problem }}
        {% if u.get('damaged_merge') and g.role == 'admin' %}
        <form method="post" action="{{ url_for('discard_damaged_merge', ym=u.ym, merge_id=u.id) }}">
          <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
          <label><input type="checkbox" name="confirm" value="yes" required>
            {{ damaged_merge_discard_effect }}</label>
          <button class="btn" type="submit">Discard damaged merge</button>
        </form>
        {% endif %}
        {% if g.role == 'admin' %}
        <form method="post" action="{{ url_for('remove_trip', ym=u.ym, trip_id=u.id, year=year or '') }}">
          <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
          <label>Reason for removing it from the log
            <input type="text" name="reason" maxlength="500" required></label>
          <button class="btn secondary" type="submit">Remove from log</button>
        </form>
        {% endif %}
      </li>
      {% endif %}
      {% endfor %}
    </ul>
  </div>
  {% endif %}
  <div class="toolbar">
    <form method="get">
      <label for="year">Year (local time in {{ timezone }})</label>
      <select name="year" id="year">
        <option value="">All years</option>
        {% for y in years %}<option value="{{ y }}" {% if year == y %}selected{% endif %}>{{ y }}</option>{% endfor %}
      </select>
      <button class="btn" type="submit">Apply</button>
    </form>
    {% if year_closed %}<span class="tag other">Closed for edits</span>{% endif %}
    {% if year and g.role == 'admin' %}<a class="btn secondary" href="{{ url_for('admin_year', year=year) }}">{{ year }} year review</a>{% endif %}
    <a class="btn" href="{{ url_for('export_csv', year=year or '') }}">Export CSV</a>
    <a class="btn secondary" href="{{ url_for('export_xlsx', year=year or '') }}">Export XLSX</a>
    <span class="muted">{{ trips|length }} trip(s) · {{ "%.3f"|format(totals.all) }} mi total</span>
  </div>
  <div class="stats" aria-label="Mileage totals for selected trips">
    {% for category, miles in totals.items() %}{% if category != 'all' %}
    <div class="stat"><b>{{ "%.3f"|format(miles) }}</b><span>{{ category }} miles</span></div>
    {% endif %}{% endfor %}
  </div>
  <p class="muted">Totals cover recorded trips in this selection. Partly timed trips use their first recorded timestamp
    for year selection; their actual start can be in an earlier year. Trips with no usable date appear only under All years.
    A drive split at New Year counts once in each year, with only that year's miles; All years counts it once in full.</p>
  <div class="trip-table"><table>
    <tr class="trip-head"><th>Date</th><th>Distance</th><th>Duration</th><th>Avg mph</th>
        <th>Purpose</th><th>Destination</th><th>Note</th><th></th></tr>
    {% for t in trips %}
    <tr class="trip-row">
      <td class="c-date">{{ fmt_trip_date(t) }}{% if t.get('timing_status') == 'partial' %}<br><span class="muted">Partial timing</span>{% endif %}{% if t.get('inside_merge') %}<br><span class="tag other">Inside a merged trip</span> <a href="{{ url_for('trip_view', ym=t.inside_merge.ym, trip_id=t.inside_merge.id, year=year or '') }}">counted twice: undo that merge</a>{% endif %}{% if t.get('parts') %}<br><code>{{ t.gpx_file }}</code>{% endif %}{% if year_distance_note(t) %}<br><span class="muted">{{ year_distance_note(t) }}</span>{% endif %}</td>
      <td class="c-dist">{{ "%.2f"|format(t.distance_miles or 0) }} mi{% if is_short_trip(t) %} <span class="tag other short-trip" title="{{ short_trip_title }}">Short</span>{% endif %}</td>
      <td class="c-dur">{{ fmt_duration(t.duration_seconds) }}</td>
      <td class="c-avg">{{ fmt_speed(t.get('avg_speed_mph')) }}</td>
      <td class="c-purpose">{% if t.category %}<span class="tag {{ t.category }}">{{ t.category }}</span>
          {% else %}<span class="muted">—</span>{% endif %}</td>
      <td class="c-dest">{{ t.destination or "" }}</td><td class="c-note">{{ t.purpose_note or "" }}</td>
      <td class="c-open"><a class="btn" href="{{ url_for('trip_view', ym=t.ym, trip_id=t.id, year=year or '') }}">Map / Edit</a></td>
    </tr>
    {% endfor %}
    {% if not trips %}
    <tr><td colspan="8" class="muted">No trips in this selection.</td></tr>
    {% endif %}
  </table></div>
</div></body></html>
"""

TRIP_HTML = """
<!doctype html><html><head><meta charset="utf-8"><title>Trip {{ t.get('trip_id') or t.id }}</title>
""" + THEME_HEAD + """
{% if geocoder_auto_lookup and places and not removal %}
<script>
  try {
    if (localStorage.getItem('viewer-auto-lookup') !== 'off')
      document.documentElement.classList.add('auto-places');
  } catch (_) { document.documentElement.classList.add('auto-places'); }
</script>
<style>.auto-places #lookup-both-places, .auto-places [data-place-lookup] button { visibility: hidden; }</style>
{% endif %}
<link rel="stylesheet" href="{{ url_for('static', filename='leaflet.css') }}">
<style>""" + BASE_CSS + """</style></head><body>
<header><a href="{{ url_for('index', year=year or '') }}">← {{ year or 'All' }} trips</a>
  <button type="button" class="header-menu" data-header-menu aria-expanded="false" hidden>Menu</button><div class="header-actions">
    """ + VERSION_HEADER + DEVICE_HEALTH_BUTTON + ACCOUNT_BUTTON + THEME_BUTTON + """
    <form class="logout" method="post" action="{{ url_for('logout') }}">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <button type="submit">Log out</button>
    </form>
  </div>
</header>
<div class="wrap">
  <div class="trip-top{% if not removal %} has-nav{% endif %}">
  {% if not removal %}
  <nav class="trip-nav" aria-label="Trip navigation">
    {% if previous_trip %}<a class="btn" href="{{ url_for('trip_view', ym=previous_trip.ym, trip_id=previous_trip.id, year=year or '') }}">← Previous</a>
    {% else %}<span class="btn" aria-disabled="true">← Previous</span>{% endif %}
    {% if geocoder_auto_lookup or nearby %}
    <button id="auto-lookup" class="btn auto-lookup" type="button" aria-pressed="true" hidden>Auto lookup: On</button>
    {% endif %}
    {% if nearby %}
    <button id="outside-lookup" class="btn auto-lookup" type="button" aria-pressed="false" hidden
      title="When nothing on this server knows the place, download map data for the area around the trip's end">Outside lookup: Off</button>
    {% endif %}
    {% if next_trip %}<a class="btn" href="{{ url_for('trip_view', ym=next_trip.ym, trip_id=next_trip.id, year=year or '') }}">Next →</a>
    {% else %}<span class="btn" aria-disabled="true">Next →</span>{% endif %}
    {% if unfinished %}<span class="to-finish">{% if next_unfinished and settled %}<a href="{{ url_for('trip_view', ym=next_unfinished.ym, trip_id=next_unfinished.id, year=year or '') }}">{{ unfinished|length }} to finish</a>{% else %}{{ unfinished|length }} to finish{% endif %}</span>{% endif %}
  </nav>
  {% endif %}
  <div class="trip-info"><div class="trip-title">
  <h2>{{ fmt_trip_date(t) }}</h2>
  {% if is_short_trip(t) %}<span class="tag other short-trip" title="{{ short_trip_title }}">Short</span>{% endif %}
  {% if last_edited %}
  <p class="muted">{% if last_edited.pre_history %}Edited before the change history began ({{ fmt_date(last_edited.at) }})
    {% else %}Last edited by {{ last_edited.actor }} on {{ fmt_date(last_edited.at) }}{% endif %}</p>
  {% endif %}
  </div>
  <div class="stats">
    <div class="stat"><b>{{ "%.2f"|format(t.distance_miles or 0) }}</b><span>miles</span></div>
    <div class="stat"><b>{{ fmt_duration(t.duration_seconds) }}</b><span>duration</span></div>
    <div class="stat"><b>{{ fmt_speed(t.get('avg_speed_mph')) }}</b><span>avg mph</span></div>
    <div class="stat"><b>{{ "%.1f"|format(t.max_speed_mph or 0) }}</b><span>max mph</span></div>
    <div class="stat"><b>{{ t.num_points or 0 }}</b><span>points</span></div>
  </div>

  {% if year_distance_note(t) %}<p class="muted">{{ year_distance_note(t) }}</p>{% endif %}
  </div></div>
  {% if year_lock %}
  <div class="warn" role="status">{{ year_lock.year }} is closed for edits (closed by {{ year_lock.closed_by }} on {{ fmt_day(year_lock.closed_at) }}).
    Nobody can change, merge, remove or restore this trip until the admin reopens {{ year_lock.year }} on the year review page.</div>
  {% endif %}
  {% if removal %}
  <div class="warn" role="status">
    <b>Removed from the log</b> by {{ removal.removed_by }} on {{ fmt_date(removal.removed_at) }}: {{ removal.reason }}
    {% if not year_lock %}
    <form method="post" action="{{ url_for('restore_trip', ym=t.ym, trip_id=t.id, year=year or '') }}">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <button class="btn" type="submit">Restore to the log</button>
    </form>
    {% endif %}
  </div>
  {% endif %}
  {% if t.get('timing_status') == 'partial' %}
  <p class="muted">Partial timing: some points have no timestamp. Full-trip dates,
    duration and average speed are unknown. Recorded timestamps run from
    {{ fmt_date(t.timed_from) }} to {{ fmt_date(t.recorded_until) }}. Recorded distance is retained.
    Year selection uses the first recorded timestamp; the actual start can be in an earlier year.</p>
  {% endif %}
  {% if not removal %}<div class="trip-layout"><div class="annotation-panel">
  {% if year_lock %}
  <section aria-labelledby="annotation-heading">
    <h3 id="annotation-heading">Purpose, destination and note</h3>
    <p>{{ t.category or '—' }}, {{ t.destination or '—' }}, {{ t.purpose_note or '—' }}</p>
  </section>
  {% else %}
  <form class="annotate" method="post"
        action="{{ url_for('annotate', ym=t.ym, trip_id=t.id, year=year or '') }}">
    <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
    <fieldset class="purpose-choices"><legend>Purpose</legend>
      {% for c in categories %}
      <label class="purpose-choice"><input type="radio" name="category" value="{{ c }}" {% if t.category == c %}checked{% endif %}><span class="{{ c }}">{{ c|capitalize }}</span></label>
      {% endfor %}
      <label class="purpose-choice purpose-none"><input type="radio" name="category" value="" {% if not t.category %}checked{% endif %}><span>None</span></label>
    </fieldset>
    <label for="destination">Destination / place</label>
    <input type="text" name="destination" id="destination"{% if destination_autofill %} data-autofill="true"{% endif %} maxlength="{{ annotation_max }}" value="{{ t.destination or (known[0].name if known|length == 1 else '') }}">
    {% if known|length == 1 %}
    <p class="place-source" id="known-place"><b>Been here before</b>
      <span class="muted">{{ saved_on(known[0].trips) }}, {{ fmt_feet(known[0].meters) }} away. Check it, then Save.</span>
      <button type="button" class="link-button" id="other-place" hidden>Change</button></p>
    {% elif known %}
    <div id="known-place"><p class="place-source">You've saved {{ known|length }} places close by. Which one?</p>
    <div class="place-choices">{% for place in known %}
      <button type="button" data-place="{{ place.name }}"><span><b>{{ place.name }}</b><small>{{ saved_on(place.trips) }}</small></span><i>{{ fmt_feet(place.meters) }}</i></button>{% endfor %}
    </div>
    <button type="button" class="link-button" id="other-place" hidden>Somewhere else</button></div>
    {% endif %}
    <div id="other-places"{% if known %} data-after-known="true"{% endif %}>
    {% if geocoder_enabled and 'end' in places %}
    <div class="end-suggestion"><span role="status" id="end-suggestion">End: {% if places['end'] is none %}not looked up yet{% elif places['end'] %}{{ places['end'] }}{% else %}no mapped address found{% endif %}</span>
    <button type="button" class="btn secondary" id="use-end-place"
      {% if not places.get('end') %}disabled{% endif %}>Use</button></div>
    <p class="autofill-note" id="destination-autofill" role="status" hidden>Filled from the end suggestion. Check it, then Save.</p>
    {% endif %}
    {% if nearby %}
    <div id="nearby-places" data-url="{{ url_for('nearby_places', ym=t.ym, trip_id=t.id) }}"
      data-csrf="{{ csrf_token() }}" data-automatic="{{ 'false' if settled or known else 'true' }}"
      data-end="{% if not geocoder_enabled or places.get('end') == '' %}empty{% elif places.get('end') %}found{% else %}waiting{% endif %}">
      <p class="place-source" role="status" data-nearby-status></p>
      <div class="place-choices" data-nearby-choices></div>
      <button type="button" class="link-button" data-nearby-more hidden></button>
      <button type="button" class="link-button" data-nearby-button hidden>Look nearby outside</button>
      <p class="muted nearby-credit" data-nearby-credit hidden>Nearby data:
        <a href="https://docs.overturemaps.org/attribution/" target="_blank" rel="noopener noreferrer">© Overture Maps Foundation and its sources</a>. It can be wrong or out of date.</p>
    </div>
    {% endif %}
    </div>
    <label for="purpose_note">Note (e.g. "Client visit — Acme Corp")</label>
    <textarea name="purpose_note" id="purpose_note" rows="3" maxlength="{{ annotation_max }}">{{ t.purpose_note or "" }}</textarea>
    <p class="save-row">{% if not settled and next_unfinished %}
      <button class="btn" type="submit" name="next" value="1" data-needs-purpose>Save &amp; next unfinished</button>
      <button class="btn secondary" type="submit">Save</button>
      <a class="btn secondary" href="{{ url_for('trip_view', ym=next_unfinished.ym, trip_id=next_unfinished.id, year=year or '') }}">Skip</a>
      {% else %}<button class="btn" type="submit">Save</button>{% endif %}</p>
  </form>
  {% endif %}
  </div><div class="trip-map">
  {% endif %}
  {% if t.has_gpx %}
  <div id="map"></div>
  {% else %}
  <p class="muted">GPX file missing — cannot draw the track.</p>
  {% endif %}

  {% if not removal %}</div></div>{% endif %}

  {% if removal %}
  <p class="muted">This trip is out of the trip list, totals and exports, and can't be edited
    until it is restored. Its purpose, destination and note were: {{ t.category or '—' }},
    {{ t.destination or '—' }}, {{ t.purpose_note or '—' }}.</p>
  {% else %}
  <section aria-labelledby="places-heading">
    <h3 id="places-heading">Recorded endpoint places</h3>
    <p class="muted">Suggestions describe nearby mapped objects, not verified businesses or
      corrected parking locations. Check them before using them in a mileage record.</p>
    {% if nearby %}
    <p>When nothing on this server knows the place, Nearby places can read open map data from {{ nearby.source_name }}.
      Your exact stop, trips and notes are never sent. {{ nearby.source_name }} sees this server's internet address and
      roughly which area was read. A saved trip is never looked up this way unless you click.</p>
    {% endif %}
    {% if geocoder_enabled %}
    <p>Each lookup sends only that endpoint's coordinates to the address provider configured
      by your server administrator. Results are saved locally. <span data-auto-lookup-status>{% if geocoder_auto_lookup %}Uncached endpoints are looked up when a trip opens.{% else %}Nothing is sent until you click.{% endif %}</span></p>
    {% if 'start' in places and 'end' in places %}
    <button id="lookup-both-places" class="btn" type="button" disabled>Look up both places</button>
    {% endif %}
    {% for endpoint, title in [('start', 'Start'), ('end', 'End')] %}
    <div class="endpoint-place" data-endpoint="{{ endpoint }}">
      <b>{{ title }}</b>
      {% if endpoint in places %}
      <p data-place-label role="status">{% if places[endpoint] is none %}Not looked up yet.{% elif places[endpoint] %}{{ places[endpoint] }}{% else %}No mapped address found.{% endif %}</p>
      <form data-place-lookup data-place-cached="{{ 'true' if places[endpoint] is not none else 'false' }}" method="post" action="{{ url_for('lookup_place', ym=t.ym, trip_id=t.id) }}">
        <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
        <input type="hidden" name="endpoint" value="{{ endpoint }}">
        <button class="btn" type="submit" disabled>Look up {{ endpoint }} place</button>
      </form>
      {% else %}<p class="muted">No valid recorded endpoint is available.</p>{% endif %}
    </div>
    {% endfor %}
    <p class="muted">Address data: <a href="https://www.openstreetmap.org/copyright"
      target="_blank" rel="noopener noreferrer">© OpenStreetMap contributors (ODbL)</a>.</p>
    <noscript>Enable JavaScript to look up places. You can still enter a destination in the form.</noscript>
    {% else %}
    <p class="muted">Address lookup is not configured. Ask your server administrator to set up
      a supported address provider, or enter a destination in the form.</p>
    {% endif %}
  </section>

  {% if year_lock %}
  {% if t.get('parts') %}
  <p>Merged from {{ t.parts|length }} recordings. Source GPX files: <code>{{ t.gpx_file }}</code></p>
  {% endif %}
  {% else %}
  <section aria-labelledby="merge-heading">
    <h3 id="merge-heading">Join a split drive</h3>
    {% if t.get('parts') %}
    <p>Merged from {{ t.parts|length }} recordings. Track breaks show unrecorded gaps;
      mileage bridges gaps using the same straight-line estimate as ingest.</p>
    <p>Source GPX files: <code>{{ t.gpx_file }}</code></p>
    <form method="post" action="{{ url_for('split_trip', ym=t.ym, trip_id=t.id, year=year or '') }}">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <p><label><input type="checkbox" name="confirm" value="yes" required>
        Restore each original trip and annotation, removing the current merged annotation.</label></p>
      <button class="btn" type="submit">Undo merge (split back)</button>
    </form>
    {% endif %}
    {% if merge_next and t.has_gpx and merge_next.has_gpx %}
    <p>Next trip from this device: <a href="{{ url_for('trip_view', ym=merge_next.ym, trip_id=merge_next.id, year=year or '') }}">{{ fmt_trip_date(merge_next) }}</a>.
      Its start is within 15 minutes of this recording's end.</p>
    {% if merge_conflict %}
    <p>Both trips have annotations. Clear the purpose, note and destination on one trip and save before merging.</p>
    {% else %}
    <form method="post" action="{{ url_for('merge_trip', ym=t.ym, trip_id=t.id, year=year or '') }}">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <input type="hidden" name="next_trip" value="{{ merge_next.trip_key }}">
      <p>Save any annotation edits before merging. The saved annotation is kept;
        each original annotation is preserved for Undo.</p>
      <button class="btn" type="submit">Merge with next trip</button>
    </form>
    {% endif %}
    {% elif merge_block_reason %}
    <p class="warn" role="alert">{{ merge_block_reason }}</p>
    {% else %}
    <p class="muted">No eligible next trip. Both recordings need a known device and start time,
      with the next start no more than 15 minutes after this recording ends.</p>
    {% endif %}
  </section>
  {% endif %}

  {% if g.role == 'admin' and not year_lock %}
  <section aria-labelledby="remove-heading">
    <h3 id="remove-heading">Remove from log</h3>
    <p>Takes this trip out of the trip list, totals and exports for everyone. The GPX and
      summary files stay on the server, and you can restore the trip from the Removed trips page.</p>
    <form method="post" action="{{ url_for('remove_trip', ym=t.ym, trip_id=t.id, year=year or '') }}">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <label for="remove-reason">Reason (required)</label>
      <textarea name="reason" id="remove-reason" rows="2" maxlength="500" required></textarea>
      <p><button class="btn secondary" type="submit">Remove from log</button></p>
    </form>
  </section>
  {% endif %}
  {% endif %}
</div>

<script src="{{ url_for('static', filename='trip-annotation.js') }}"></script>
{% if nearby %}
<script src="{{ url_for('static', filename='nearby-places.js') }}"></script>
{% endif %}
{% if geocoder_enabled or nearby %}
<script src="{{ url_for('static', filename='endpoint-places.js') }}"{% if geocoder_auto_lookup %} data-auto-lookup="true"{% elif nearby %} data-auto-switch="true"{% endif %}></script>
{% endif %}
{% if t.has_gpx %}
<script src="{{ url_for('static', filename='leaflet.js') }}"></script>
<script src="{{ url_for('static', filename='gpx.js') }}"></script>
<script>
  var map = L.map('map');
  var tileUrl = {{ map_tile_url|tojson }};
  if (tileUrl) L.tileLayer(tileUrl, {
    maxZoom: 19,
    attribution: {{ map_tile_attribution|tojson }}
  }).addTo(map);
  new L.GPX("{{ url_for('trip_gpx', ym=t.ym, trip_id=t.id) }}", {
    async: true,
    // Mileage maps need paths only. The GPX plugin renders waypoint
    // name/description as popup HTML, so never parse uploaded waypoints.
    gpx_options: { parseElements: ['track', 'route'], joinTrackSegments: false },
    marker_options: { startIconUrl: '', endIconUrl: '', shadowUrl: '' },
    polyline_options: { color: '#d9480f', weight: 4, opacity: 0.85 }
  }).on('loaded', function (e) {
    map.fitBounds(e.target.getBounds());
  }).on('error', function (e) {
    // textContent (not innerHTML) so the error string can't inject markup
    var p = document.createElement('p');
    p.style.padding = '1em';
    p.textContent = 'Could not load track: ' + e.err;
    var el = document.getElementById('map');
    el.replaceChildren(p);
  }).addTo(map);
</script>
{% endif %}
</body></html>
"""


# ---------------------------------------------------------------------
# Device health uses the same autoescaped inline templates as the trip pages.
# No stored value is markup, including JSON strings from a damaged/edited DB.
# ---------------------------------------------------------------------

DEVICE_HEALTH_HTML = """
<!doctype html><html><head><meta charset="utf-8"><title>Device health</title>
""" + THEME_HEAD + """<style>""" + BASE_CSS + """
  .health-table { overflow-x: auto; }
  .health-table td { vertical-align: top; overflow-wrap: anywhere; }
  .oled { white-space: pre-wrap; }
  .condition { border-bottom: 1px solid var(--border); padding: 8px 0; }
  summary > h2, summary > h3 { display: inline; }
  .retired-devices { margin: 16px 0; }
  .retired-devices summary { cursor: pointer; }
  .retired-devices h2 { font-size: 16px; }
  /* Snapshot: small label/value boxes, side by side when they fit, stacked on phones. */
  .snapshot { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 220px), 1fr));
              gap: 10px; margin: 12px 0 18px; }
  .snapshot-group { border: 1px solid var(--border); border-radius: 6px; padding: 8px 12px; min-width: 0; }
  .snapshot-group h3 { margin: 0 0 6px; font-size: 12px; font-weight: 600; text-transform: uppercase;
                       letter-spacing: .05em; color: var(--muted); }
  .snapshot-group dl { display: grid; grid-template-columns: max-content minmax(0, 1fr);
                       gap: 4px 14px; margin: 0; font-size: 14px; }
  .snapshot-group dt { color: var(--muted); }
  .snapshot-group dd { margin: 0; overflow-wrap: anywhere; }
  .snapshot-group .commit { color: var(--muted); font-size: 12px; }
  .snapshot-group .not-reported { color: var(--muted); font-style: italic; margin: 0; font-size: 14px; }
  .snapshot-group .count { font-weight: 600; white-space: nowrap; }
</style></head><body>
<header><a href="{{ url_for('index') }}">← Trips</a>
  <button type="button" class="header-menu" data-header-menu aria-expanded="false" hidden>Menu</button><div class="header-actions">
    """ + VERSION_HEADER + DEVICE_HEALTH_BUTTON + ACCOUNT_BUTTON + THEME_BUTTON + """
    <form class="logout" method="post" action="{{ url_for('logout') }}">
      <input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
      <button type="submit">Log out</button>
    </form>
  </div>
</header><main class="wrap"><h1>Device health</h1>
{% if retention_days is not none %}<p class="muted">Events older than {{ retention_days }} days are deleted; the newest event and current device health are kept.</p>{% endif %}
{% if state == 'absent' %}
  <p>No diagnostics yet. No device diagnostics or identified trip contact has arrived.</p>
{% elif state == 'unavailable' %}
  <p class="warn" role="alert">Diagnostics unavailable. The diagnostics database could not be read.
    Current device health is unknown. Try again later; check the viewer logs if this persists.</p>
{% else %}
  <p class="muted">Times shown in {{ timezone }}. Contact can be recent while a snapshot is stale.
    Unknown means the condition has not been observed in the latest snapshot; it does not prove recovery.</p>
  {% macro not_reported() %}<span class="not-reported">Not reported</span>{% endmacro %}
  {% macro version(stamp) %}{% if stamp is none %}{{ not_reported() }}{% else %}{% set parts = split_version(stamp) %}{{ parts[0] }}{% if parts[1] %}<span class="commit">{{ parts[1] }}</span>{% endif %}{% endif %}{% endmacro %}
  {% macro reported(s, key, fmt=none) %}{% if key in s %}{{ fmt(s[key]) if fmt else s[key] }}{% else %}{{ not_reported() }}{% endif %}{% endmacro %}
  {% for d in devices %}
  <section><h2>{{ d.device_id }}</h2>
    <p>Last server contact: {{ fmt_date(d.last_contact_at) }} ({{ d.contact_age }})</p>
    {% if d.snapshot is not none %}
    <p>Snapshot received: {{ fmt_date(d.snapshot_received_at) }} ({{ d.snapshot_age }}).
      Snapshot age measures staleness; contact does not refresh it.</p>
    {% else %}<p>No health snapshot received. Contact alone does not establish device health.</p>{% endif %}
    {% set s = d.snapshot or {} %}
    <div class="snapshot">
      <div class="snapshot-group"><h3 class="snapshot-title">Software</h3><dl>
        {% if d.snapshot is not none %}<dt>Firmware</dt><dd>{{ version(s.get('firmware_version')) }}</dd>{% endif %}
        <dt>Server</dt><dd>{{ version(server_version) }}</dd>
      </dl></div>
      {% if d.snapshot is not none %}
      <div class="snapshot-group"><h3 class="snapshot-title">Device</h3><dl>
        <dt>Uptime</dt><dd>{{ reported(s, 'uptime_ms', fmt_uptime) }}</dd>
        <dt>Boot counter</dt><dd>{{ reported(s, 'boot_counter') }}</dd>
        <dt>Storage</dt><dd>{{ reported(s, 'storage_backend', storage_label) }}</dd>
      </dl></div>
      <div class="snapshot-group"><h3 class="snapshot-title">Event journal</h3><dl>
        <dt>Pending</dt><dd>{{ reported(s, 'pending_events') }}</dd>
        <dt>Dropped</dt><dd>{{ reported(s, 'dropped_events') }}</dd>
        <dt>Status revision</dt><dd>{{ d.status_sequence }}</dd>
      </dl></div>
      <div class="snapshot-group"><h3 class="snapshot-title">Counters (since boot)</h3>
        {% set counters = snapshot_counters(s) %}
        {% if counters %}<dl>
        {% for c in counters %}<dt>{{ c.label }}</dt><dd>{{ c.title }} <span class="count">×{{ c.count }}</span></dd>{% endfor %}
        </dl>{% else %}<p class="not-reported">{{ 'None' if 'counters' in s else 'Not reported' }}</p>{% endif %}
      </div>
      {% endif %}
    </div>
    {% for state_name, conditions in d.groups.items() %}
    {# Unknown and Clear can fill most of the catalog; fold both so Active stays prominent. #}
    {% if state_name in ('unknown', 'clear') %}<details><summary>{% endif %}
    <h3>{{ state_name|capitalize }} conditions ({{ conditions|length }})</h3>
    {% if state_name in ('unknown', 'clear') %}</summary>{% endif %}
    {% for c in conditions %}
      <div class="condition"><b>E{{ c.code }} · {{ c.title }}</b>
        {% if c.severity %}<span class="tag">{{ c.severity }}</span>{% endif %}
        {% if c.episode_id %}<div>Episode: {{ c.episode_id }}</div>{% endif %}
        {% if c.oled %}<div>OLED: <span class="oled">{{ c.oled|join('\n') }}</span></div>{% endif %}
        <p>{{ c.explanation }} Recovery: {{ c.recovery }}</p>
      </div>
    {% else %}<p class="muted">None recorded.</p>{% endfor %}
    {% if state_name in ('unknown', 'clear') %}</details>{% endif %}
    {% endfor %}
  </section>
  {% else %}<p>{{ 'No active devices.' if retired_devices else 'No devices recorded yet.' }}</p>{% endfor %}
  {% if retired_devices %}
  <details class="retired-devices"><summary><h2>Retired devices ({{ retired_devices|length }})</h2></summary>
    <ul>
    {% for d in retired_devices %}
      <li><b>{{ d.device_id }}</b> — Last server contact: {{ fmt_date(d.last_contact_at) }} ({{ d.contact_age }})</li>
    {% endfor %}
    </ul>
  </details>
  {% endif %}
  <h2>Event history</h2>
  <form method="get" class="toolbar">
    <div><label for="code">Code (digits, e.g. 4005)</label>
      <input type="text" name="code" id="code" value="{{ code or '' }}" maxlength="4"></div>
    <div><label for="severity">Severity (current catalog)</label><select name="severity" id="severity">
      <option value="">All severities</option>
      {% for level in severities %}<option value="{{ level }}" {% if severity == level %}selected{% endif %}>{{ level }}</option>{% endfor %}
    </select></div><button class="btn" type="submit">Filter</button>
  </form>
  <div class="health-table"><table>
    <thead><tr><th>Device / code</th><th>Event identity</th><th>Context</th><th>Device time</th><th>Server receipt</th></tr></thead>
    <tbody>{% for e in events %}<tr class="diagnostic-event">
      <td>{{ e.device_id }}<br>E{{ e.code }} · {{ e.definition.title }}
        {% if e.definition.severity %}<br>{{ e.definition.severity }}{% endif %}</td>
      <td>{{ e.transition }}<br>Episode: {{ e.episode_id or '—' }}
        <br>Boot: {{ e.boot_id[:8] }}…<br>Sequence: {{ e.sequence }}</td>
      <td>{% for key, value in e.get('context', {}).items() %}<div>{{ key }} = {{ value }}</div>{% else %}—{% endfor %}</td>
      <td>{% if e.device_time %}{{ e.device_time }}<br>Source: {{ e.time_source }}
        <br>Sync age: {% if e.sync_age_ms is not none %}{{ e.sync_age_ms }} ms{% else %}unknown{% endif %}
        {% else %}Device clock unknown{% endif %}</td>
      <td>{{ fmt_date(e.received_at) }}</td>
    </tr>{% else %}<tr><td colspan="5">No events in this selection.</td></tr>{% endfor %}</tbody>
  </table></div>
  <p>Page {{ page }}</p><nav aria-label="Event history pages">
    {% if page > 1 %}<a class="btn" href="{{ url_for('device_health', page=page-1, code=code or '', severity=severity) }}">Newer</a>{% endif %}
    {% if has_next %}<a class="btn" href="{{ url_for('device_health', page=page+1, code=code or '', severity=severity) }}">Older</a>{% endif %}
  </nav>
{% endif %}</main></body></html>
"""


# ---------------------------------------------------------------------
# Routes
# ---------------------------------------------------------------------


@app.route("/health")
def health():
    return jsonify({"status": "ok", "service": "mileage-viewer", "version": server_version()}), 200


@app.route("/device-health")
def device_health():
    page, code, severity = diagnostics_filters()
    try:
        data = read_diagnostics(page, code, severity)
    except (OSError, sqlite3.Error, ValueError, TypeError, KeyError, OverflowError) as exc:
        # Do not log stored JSON or device identifiers (even a damaged DB may
        # contain private text). Keep enough detail to diagnose schema/I/O faults.
        app.logger.warning("Diagnostics unavailable (%s)", type(exc).__name__)
        data = {"state": "unavailable"}
    try:
        retention_days = DIAGNOSTICS_SETTINGS.current()["days"]
    except (OSError, sqlite3.Error) as exc:
        # The optional policy label must not hide diagnostics or break their
        # existing unavailable page when annotations cannot be read.
        app.logger.warning("Diagnostics retention setting unavailable (%s)", type(exc).__name__)
        retention_days = None
    return render_template_string(
        DEVICE_HEALTH_HTML, **data, page=page, code=code, severity=severity,
        severities=DIAGNOSTICS_SEVERITIES, timezone=DISPLAY_TZ_NAME,
        retention_days=retention_days,
    ), 503 if data["state"] == "unavailable" else 200


def _locked_login_response(seconds):
    minutes = max(1, round(seconds / 60))
    error = f"Too many failed attempts. Try again in {minutes} minute(s)."
    return render_template_string(LOGIN_HTML, error=error), 429


@app.route("/login", methods=["GET", "POST"])
def login():
    if _is_logged_in():
        return redirect(url_for("index"))

    error = None
    if request.method == "POST":
        ip = _client_ip()
        locked = _lock_seconds_remaining(ip)
        if locked:
            return _locked_login_response(locked)

        # Validated here rather than in the global hook so an expired
        # session shows "please try again" instead of a bare 400.
        if not _valid_csrf():
            session.clear()
            return (
                render_template_string(
                    LOGIN_HTML, error="Session expired — please try again."
                ),
                400,
            )

        username = request.form.get("username", "")
        password = request.form.get("password", "")

        # Always run the hash comparison, even when the username is wrong,
        # so response time doesn't reveal whether the username exists.
        name_ok = _safe_equal(username, VIEWER_USERNAME)
        user = None if name_ok else users.get_user(DB_PATH, username)
        chosen_hash = VIEWER_PASSWORD_HASH if name_ok else (user["password_hash"] if user else DUMMY_PASSWORD_HASH)
        pass_ok = check_password_hash(chosen_hash, password)
        editor_ok = user is not None and not user["disabled"]
        if editor_ok:
            try:
                users.validate_username(user["username"], VIEWER_USERNAME)
            except users.UserError:
                editor_ok = False

        if pass_ok and (name_ok or editor_ok):
            if not _clear_failures(ip, VIEWER_USERNAME if name_ok else user["username"]):
                # Other guesses from this address locked it while this
                # password was being checked: even a correct one waits.
                return _locked_login_response(_lock_seconds_remaining(ip) or 1)
            session.clear()  # new session id on privilege change
            session["user"] = VIEWER_USERNAME
            session["pw_tag"] = _password_tag()
            if not name_ok:
                session["kind"] = "editor"
                session["user"] = user["username"]
                session["pw_tag"] = users.session_tag(VIEWER_SECRET_KEY, user)
            session["csrf"] = secrets.token_urlsafe(32)
            session.permanent = True
            return redirect(_safe_next(request.args.get("next")) or url_for("index"))

        _record_failure(ip, username)
        app.logger.warning("Failed login for %r from %s", username[:40], ip)
        error = "Incorrect username or password."
        return render_template_string(LOGIN_HTML, error=error), 401

    return render_template_string(LOGIN_HTML, error=error)


def _confirmed_password():
    password = request.form.get("password", "")
    if password != request.form.get("confirm_password", ""):
        raise users.UserError("Passwords don't match.")
    users.validate_password(password)
    return password


@app.route("/admin", methods=["GET", "POST"])
def admin():
    if request.method == "POST":
        if request.form.get("action") == "diagnostics-retention":
            try:
                mirrored = DIAGNOSTICS_SETTINGS.save(request.form.get("events_retention_days", ""), g.user)
                session["account_message"] = ("Diagnostics retention saved." if mirrored else
                                               "Diagnostics retention saved. " + SETTINGS_WARNING)
            except ValueError as exc:
                session["account_message"] = str(exc)
            return redirect(url_for("admin"))
        try:
            action = request.form.get("action", "")
            username = request.form.get("username", "")
            password = _confirmed_password() if action in {"add", "reset-password"} else None
            if action == "remove" and request.form.get("confirm") != "yes":
                raise users.UserError("Confirm removing this login.")
            users.change_user(DB_PATH, action, username, password, VIEWER_USERNAME)
            session["account_message"] = "Everyday login updated."
        except users.UserError as exc:
            session["account_message"] = str(exc)
        return redirect(url_for("admin"))
    retention = DIAGNOSTICS_SETTINGS.current()
    return render_template_string(ACCOUNT_HTML, title="Admin", admin_username=VIEWER_USERNAME,
                                  retention=retention, retention_warning=DIAGNOSTICS_SETTINGS.warning(retention["days"]),
                                  logins=users.list_users(DB_PATH), timezone=DISPLAY_TZ_NAME,
                                  year_list=_year_list(),
                                  message=session.pop("account_message", None))


REMOVED_HTML = """
<!doctype html><html><head><meta charset="utf-8">
<title>Removed trips</title>""" + THEME_HEAD + """<style>""" + BASE_CSS + """
.removed-table { overflow-x: auto; }
.removed-table td { vertical-align: top; }
</style></head><body>
""" + ACCOUNT_HEADER + """<main class="wrap"><h1>Removed trips</h1>
<p class="muted">The original files remain on the server. Restoring a trip returns it to the list,
totals, exports and merge suggestions.</p>
<div class="removed-table"><table>
<thead><tr><th>Date / folder</th><th>Distance</th><th>Reason</th><th>Removed by</th><th>Removed at ({{ timezone }})</th><th>Trip</th><th></th></tr></thead>
<tbody>{% for entry in entries %}<tr>
<td>{{ entry.date }}</td><td>{% if entry.unreadable %}unreadable{% else %}{{ "%.2f"|format(entry.distance or 0) }} mi{% endif %}</td>
<td>{{ entry.removal.reason }}</td><td>{{ entry.removal.removed_by }}</td><td>{{ fmt_date(entry.removal.removed_at) }}</td>
<td><a href="{{ url_for('trip_view', ym=entry.trip.ym, trip_id=entry.trip.id) }}">{{ entry.trip.trip_key }}</a></td>
<td><form method="post" action="{{ url_for('restore_trip', ym=entry.trip.ym, trip_id=entry.trip.id) }}">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}"><button class="btn" type="submit">Restore</button></form></td>
</tr>{% else %}<tr><td colspan="7" class="muted">No removed trips.</td></tr>{% endfor %}</tbody>
</table></div></main></body></html>
"""


@app.route("/admin/removed")
def admin_removed():
    trips, unreadable = load_trips(include_removed=True)
    entries = []
    for trip in trips:
        removal = trip.get("removal")
        if removal:
            entries.append({"trip": trip, "removal": removal,
                            "date": fmt_trip_date(trip), "distance": trip.get("distance_miles"),
                            "unreadable": False})
    for trip in unreadable:
        removal = trip.get("removal")
        if removal:
            entries.append({"trip": trip, "removal": removal, "date": trip["ym"],
                            "distance": None, "unreadable": True})
    entries.sort(key=lambda entry: entry["removal"]["removed_at"], reverse=True)
    return render_template_string(REMOVED_HTML, entries=entries, timezone=DISPLAY_TZ_NAME)


HISTORY_HTML = """
<!doctype html><html><head><meta charset="utf-8">
<title>Change history</title>""" + THEME_HEAD + """<style>""" + BASE_CSS + """
.history-table { overflow-x: auto; }
.history-table td { vertical-align: top; overflow-wrap: anywhere; }
</style></head><body>
""" + ACCOUNT_HEADER + """<main class="wrap"><h1>Change history</h1>
<p class="muted">Times shown in {{ timezone }}. Newest changes appear first.</p>
<form method="get" class="toolbar">
  <label for="trip">Trip key (YYYY-MM/ID)</label>
  <input type="text" id="trip" name="trip" value="{{ trip_filter or '' }}" maxlength="80">
  <button class="btn" type="submit">Filter</button>
  {% if trip_filter %}<a class="btn secondary" href="{{ url_for('admin_history') }}">Clear</a>{% endif %}
</form>
<div class="history-table"><table>
<thead><tr><th>When ({{ timezone }})</th><th>Actor</th><th>Action</th><th>Trip</th><th>Change</th></tr></thead>
<tbody>{% for row in rows %}<tr class="history-row">
  <td>{{ fmt_date(row.at) }}</td><td>{{ row.actor }}<br><span class="muted">{{ row.actor_role }}</span></td>
  <td>{{ row.action_label }}</td><td><a href="{{ row.trip_url }}">{{ row.trip_label }}</a></td><td>{{ row.summary }}</td>
</tr>{% else %}<tr><td colspan="5" class="muted">No changes in this selection.</td></tr>{% endfor %}</tbody>
</table></div>
<div class="toolbar" aria-label="History pages">
  {% if has_newer %}<a class="btn secondary" href="{{ url_for('admin_history', page=page - 1, trip=trip_filter) }}">Newer</a>{% endif %}
  <span class="muted">Page {{ page }} · {{ total }} change(s)</span>
  {% if has_older %}<a class="btn secondary" href="{{ url_for('admin_history', page=page + 1, trip=trip_filter) }}">Older</a>{% endif %}
</div></main></body></html>
"""


def _annotation_words(values):
    """A stored annotation in one line for the history page: purpose, destination, note."""
    values = values if isinstance(values, dict) else {}
    shown = [str(values[field]) for field in ("category", "destination", "purpose_note")
             if values.get(field)]
    return ", ".join(shown) if shown else "none"


def _history_summary(row):
    details = row["parsed_details"]
    action = row["action"]
    if action == "annotate":
        before, after = details.get("before", {}), details.get("after", {})
        labels = (("category", "Purpose"), ("purpose_note", "Note"), ("destination", "Destination"))
        changes = [f"{label}: {before.get(field) or 'unset'} → {after.get(field) or 'unset'}"
                   for field, label in labels if before.get(field) != after.get(field)]
        return "; ".join(changes) or "Annotation saved"
    if action == "merge":
        merged = ", ".join(details.get("merged_from", ()))
        source = details.get("annotation_from")
        return f"Merged {merged}; kept annotation from {source}."
    if action == "split":
        if details.get('unused_name'):
            return "Unused-name merge undone. " + _merge_history_undo_effect(row)
        text = "Restored original recordings: " + ", ".join(details.get("parts", ())) + "."
        # Older rows carry only the parts.
        if "dropped" in details:
            text += f" Dropped the merged annotation: {_annotation_words(details['dropped'])}."
        if "restored" in details:
            text += " Restored: " + "; ".join(
                f"{part}: {_annotation_words(values)}" for part, values in details["restored"].items()) + "."
        return text
    if action == "discard_damaged_merge":
        summary = details.get('saved_summary', {})
        miles = summary.get('distance_miles')
        distance = f"{miles:.3f} mi" if _is_number(miles) else "unknown miles"
        return (f"Discarded damaged merge with {distance}; saved annotation: {_annotation_words(details.get('dropped'))}. "
                "Parts with readable trip summaries can be counted separately with the annotations saved under their names. "
                "Missing or unreadable summaries need recovery from backups. "
                "The merged trip's saved miles and purpose are not in the totals and are kept in this history record.")
    if action == "remove":
        return "Removed from the log: " + str(details.get("reason", ""))
    if action == "restore":
        return "Restored to the log. Removal reason: " + str(details.get("reason", ""))
    if action == "year_close":
        return "Closed for edits." + _snapshot_words(details.get("snapshot"), "Saved totals")
    if action == "year_reopen":
        return "Reopened for edits." + _snapshot_words(details.get("discarded_snapshot"), "Discarded totals")
    label = action.replace("_", " ").capitalize()
    return f"{label}: {json.dumps(details, ensure_ascii=False, sort_keys=True)}"


def _snapshot_words(snapshot, label):
    """One sentence for the totals a close saved (or a reopen discarded), or ""."""
    try:
        totals, counts = snapshot["totals"], snapshot["counts"]
        words = ", ".join(f"{name} {totals[name]:.3f} mi" for name in (*CATEGORIES, "unclassified")
                          if counts.get(name))
        return f" {label}: {snapshot['trips']} trips, {totals['all']:.3f} mi" + (f" ({words})." if words else ".")
    except (TypeError, KeyError, ValueError, AttributeError):
        return ""


def _history_action_label(action):
    return {
        "annotate": "Annotation saved", "merge": "Merge", "split": "Undo merge",
        "discard_damaged_merge": "Damaged merge discarded",
        "remove": "Removed from log", "restore": "Restored to log",
        "year_close": "Year closed", "year_reopen": "Year reopened",
    }.get(action, action.replace("_", " ").capitalize())


def _history_trip_link(conn, row):
    key = row["trip_key"]
    details = row["parsed_details"]
    year_key = re.fullmatch(r"year/([0-9]{4})", key)
    if year_key:
        year = int(year_key.group(1))
        return url_for("index", year=year), f"Year {year}"
    target = key
    parts = details.get("parts") or ()
    if parts:
        target = parts[0]
    else:
        canonical = trip_merges.canonical_key(conn, key)
        if canonical != key:
            target = canonical
        else:
            old_merge = conn.execute(
                "SELECT details FROM trip_history WHERE trip_key=? AND action IN ('merge', 'split') "
                "ORDER BY at DESC, id DESC LIMIT 1", (key,),
            ).fetchone()
            if old_merge:
                try:
                    old_parts = json.loads(old_merge[0]).get("parts") or ()
                except (TypeError, ValueError):
                    old_parts = ()
                if old_parts:
                    target = old_parts[0]
    match = trip_merges.TRIP_KEY_RE.fullmatch(target)
    if not match:
        return url_for("index"), key
    return url_for("trip_view", ym=match.group(1), trip_id=match.group(2)), key


@app.route("/admin/history")
def admin_history():
    page, trip_filter = history_filters()
    offset = (page - 1) * TRIP_HISTORY_PAGE_SIZE
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        conn.row_factory = sqlite3.Row
        if trip_filter:
            canonical = trip_merges.canonical_key(conn, trip_filter)
            parts = trip_merges.parts(conn, canonical)
            history_rows = _related_history_rows(conn, canonical, parts)
            total = len(history_rows)
            history_rows = history_rows[offset:offset + TRIP_HISTORY_PAGE_SIZE]
        else:
            total = conn.execute("SELECT count(*) FROM trip_history").fetchone()[0]
            history_rows = [_history_row_dict(row) for row in conn.execute(
                "SELECT id, trip_key, actor, actor_role, at, action, details FROM trip_history "
                "ORDER BY at DESC, id DESC LIMIT ? OFFSET ?", (TRIP_HISTORY_PAGE_SIZE, offset),
            )]
            for row in history_rows:
                try:
                    row["parsed_details"] = json.loads(row["details"])
                except (TypeError, ValueError):
                    row["parsed_details"] = {}
        unused_rows = [row for row in history_rows if row['parsed_details'].get('unused_name')]
        if unused_rows:
            _merge_history_counted_parts(conn, unused_rows, load_trips(include_removed=True)[0])
        for row in history_rows:
            row["action_label"] = _history_action_label(row["action"])
            row["summary"] = _history_summary(row)
            row["trip_url"], row["trip_label"] = _history_trip_link(conn, row)
    return render_template_string(
        HISTORY_HTML, rows=history_rows, page=page, total=total,
        has_newer=page > 1, has_older=offset + len(history_rows) < total,
        trip_filter=trip_filter, timezone=DISPLAY_TZ_NAME,
    )


def _year_list():
    """The years the admin can review, newest first, each with its closed record."""
    trips, unreadable = load_trips(include_removed=True)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        closed = trip_log.closed_years(conn)
    years = {y for t in trips for y in _mileage_years(t)} | closed.keys()
    for trip in unreadable:
        if trip.get('unused_merge') or trip.get('damaged_merge'):
            years |= _saved_merge_years(trip)
            if _trip_local_year(trip.get('saved_summary', {})) is not None:
                continue
        years |= _folder_years(trip["ym"])
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        for row in _merge_history_rows(conn, trips=trips):
            if row['saved_year']:
                years.add(row['saved_year'])
            years |= row['part_years']
    return [{"year": year, "closed": closed.get(year)} for year in sorted(years, reverse=True)]


YEAR_HTML = """
<!doctype html><html><head><meta charset="utf-8">
<title>{{ year }} year review</title>""" + THEME_HEAD + """<style>""" + BASE_CSS + """
.review-table { overflow-x: auto; }
.review-table td { vertical-align: top; overflow-wrap: anywhere; }
.changed { font-weight: 700; }
</style></head><body>
""" + ACCOUNT_HEADER + """<main class="wrap">
{% macro trip_link(t) %}{% if t.get('folder') %}<code>{{ t.trip_key }}</code> ({% if t.get('unused_merge') %}saved merge{% else %}month folder{% endif %}){% else %}<a href="{{ url_for('trip_view', ym=t.ym, trip_id=t.id, year=year) }}">{% if t.problem %}{{ t.trip_key }}{% else %}{{ fmt_trip_date(t) }}{% endif %}</a>{% endif %}{% endmacro %}
<h1>{{ year }} year review</h1>
<p class="muted">Times shown in {{ timezone }}. A drive split at New Year counts in both years, with only each year's
share of its miles. A drive with all counted miles after midnight counts only in the new year.
Other trips use their start (or, if partly timed, their first recorded time), the same as the trip list and exports.</p>
<div class="toolbar">
  <a class="btn secondary" href="{{ url_for('index', year=year) }}">{{ year }} trips</a>
  <a class="btn" href="{{ url_for('export_csv', year=year) }}">Export CSV</a>
  <a class="btn secondary" href="{{ url_for('export_xlsx', year=year) }}">Export XLSX</a>
</div>

<section aria-labelledby="status-heading">
<h2 id="status-heading">Status</h2>
{% if upload_blocks %}<p class="warn" role="alert"><b>Uploads are blocked.</b> {{ all_uploads_refusal }}
Folders: {% for entry in upload_blocks %}<code>{{ entry.trip_key }}</code>{% if not loop.last %}, {% endif %}{% endfor %}.
<a href="{{ url_for('index') }}">Review the folder warnings in All years and follow their repair steps.</a></p>{% endif %}
{% for entry in saved_conflicts %}<p class="warn" role="alert">{{ folder_message(entry, g.role) }}</p>
{% if entry.moved_saved %}
<div class="review-table"><table>
<caption>Saved items under the old month name for {{ year }}</caption>
<thead><tr><th>Current trip</th><th>Old address</th><th>Kind</th><th>What was saved</th></tr></thead>
<tbody>{% for item in entry.details %}<tr>
<td>{% for t in item.trips %}{% if 'problem' in t %}<code>{{ t.trip_key }}</code>
({{ 'merge has missing or unreadable parts' if t.damaged_merge else 'trip is unreadable' }})
{% else %}<a href="{{ url_for('trip_view', ym=t.ym, trip_id=t.id, year=year) }}">{{ t.trip_key }}</a>{% endif %}{% if not loop.last %}, {% endif %}{% endfor %}</td>
<td><code>{{ item.old_key }}</code></td><td>{{ 'Purpose/notes' if item.kind == 'annotations' else 'Removal' }}</td>
<td>{% if item.kind == 'annotations' %}Category: {{ item.saved.category or '—' }};
purpose note: {{ item.saved.purpose_note or '—' }}; destination: {{ item.saved.destination or '—' }}
{% else %}Reason: {{ item.saved.reason }}; removed by {{ item.saved.removed_by }}
on {{ fmt_date(item.saved.removed_at) }} ({{ timezone }})
{% if item.can_restore %}<form method="post" action="{{ url_for('restore_moved_removal', year=year, ym=entry.ym, saved_id=item.old_key.split('/')[1]) }}">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<p>{% if item.has_unreadable %}Readable trips stay listed and counted; unreadable trips stay flagged until repaired.
The old removal is deleted and the action is recorded in history.
{% else %}The trip stays listed and counted; the old removal is deleted and the action is recorded in history.{% endif %}</p>
<button class="btn secondary" type="submit" name="confirm" value="yes">Keep trip in log</button></form>
{% elif item.reopen_years %}<p>Reopen {{ item.reopen_years[:-1]|join(', ') }}{% if item.reopen_years|length > 1 %} and {% endif %}{{ item.reopen_years[-1] }} to keep this trip in the log.</p>{% endif %}
{% endif %}</td>
</tr>{% endfor %}</tbody></table></div>
{% endif %}{% endfor %}
{% if moved_saved_closed_notice %}<p class="warn" role="alert">{{ moved_saved_closed_notice }}</p>{% endif %}
{% if closed %}
<p><span class="tag other">Closed for edits</span> by {{ closed.closed_by }} on {{ fmt_date(closed.closed_at) }}.
Nobody can annotate, merge, undo a merge, remove or restore a trip in {{ year }} until you reopen it.
Viewing and exporting still work.</p>
<p class="muted">Closing saved this year's totals (see "Saved totals" below). A trip the tracker uploads after the close
still joins the year's list, totals and exports, so it is listed under "Received after this year was closed" and
marked in the exports. To categorize it, reopen the year and close it again: that saves fresh totals.</p>
<form method="post" action="{{ url_for('reopen_year', year=year) }}">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<label><input type="checkbox" name="confirm" value="yes" required> Confirm reopening {{ year }}</label>
<button class="btn secondary" type="submit">Reopen {{ year }}</button></form>
{% else %}
<p>{{ year }} is open. Close it once its return is filed, so its trips can't change by accident.</p>
{% if saved_conflicts or unused_merges %}
<button class="btn" disabled>Close {{ year }}</button>
{% else %}
<form method="post" action="{{ url_for('close_year', year=year) }}">
<input type="hidden" name="csrf_token" value="{{ csrf_token() }}">
<p class="muted">Closing also saves this year's trip count and miles, so any later change to them shows on this page.</p>
<label><input type="checkbox" name="confirm" value="yes" required> Confirm closing {{ year }} for edits</label>
<button class="btn" type="submit">Close {{ year }}</button></form>
{% endif %}
{% endif %}
</section>

{% if unused_merges %}
<section aria-labelledby="unused-merges-heading">
<h2 id="unused-merges-heading">Saved merges under unused month names ({{ unused_merges|length }})</h2>
<p class="warn" role="alert">{{ unused_merge_close_refusal }}</p>
<ul>{% for t in unused_merges %}<li><code>{{ t.trip_key }}</code>: {{ folder_message(t, g.role) }}</li>{% endfor %}</ul>
<p><a href="{{ url_for('index', year=year) }}">Review saved merges on the trip list</a></p>
</section>
{% endif %}

<section aria-labelledby="totals-heading">
<h2 id="totals-heading">Totals by category</h2>
<p class="muted">The same figures as the {{ year }} CSV and XLSX exports.</p>
<div class="review-table"><table>
<thead><tr><th>Category</th><th>Trips</th><th>Miles</th></tr></thead>
<tbody>{% for category, miles in totals.items() %}<tr>
<td>{{ category }}</td><td>{{ counts[category] }}</td><td>{{ "%.3f"|format(miles) }}</td></tr>{% endfor %}</tbody>
</table></div>
</section>

{% if new_year_trips %}
<section aria-labelledby="new-year-heading">
<h2 id="new-year-heading">Drives crossing New Year ({{ new_year_trips|length }})</h2>
<p class="muted">The cut is the start of 1 January in {{ timezone }}. Both shares add up to the drive's full miles.
    The recording and purpose stay together; closing either year of a split drive locks the whole drive. These drives can explain a
difference from totals saved before the viewer divided miles at New Year.</p>
<ul>{% for t in new_year_trips %}<li>{{ trip_link(t) }} (<code>{{ t.trip_key }}</code>): {{ year_distance_note(t) }}</li>{% endfor %}</ul>
</section>
{% endif %}

{% if closed %}
<section aria-labelledby="snapshot-heading">
<h2 id="snapshot-heading">Saved totals (taken when {{ year }} was closed)</h2>
{% if not comparison %}
<p>No totals were saved for {{ year }}: it was closed before the viewer saved totals at the close (or the saved
text couldn't be read). Nothing here can say whether its numbers have changed since. Reopening and closing it again
saves its totals as they are then.</p>
{% else %}
<p class="muted">Saved at the close on {{ fmt_date(closed.closed_at) }} next to the figures now. A row in bold
differs. Late uploads are not hidden: the current totals include them.</p>
{% if comparison.differs %}<p class="warn" role="status">The totals now differ from the ones saved at the close.
The sections below name the trips behind the difference.</p>
{% elif joined or left %}<p class="warn" role="status">The totals match the ones saved at the close, but they are made of
different trips. See "Other changes since the close" below.</p>
{% else %}<p>The totals match the ones saved at the close.</p>{% endif %}
<div class="review-table"><table>
<thead><tr><th>Category</th><th>Saved trips</th><th>Saved miles</th><th>Trips now</th><th>Miles now</th><th>Difference</th></tr></thead>
<tbody>{% for r in comparison.rows %}<tr{% if r.differs %} class="changed"{% endif %}>
<td>{{ r.category }}</td>
<td>{{ r.saved_trips if r.saved_trips is not none else "unknown" }}</td>
<td>{{ "%.3f"|format(r.saved_miles) if r.saved_miles is not none else "unknown" }}</td>
<td>{{ r.trips }}</td><td>{{ "%.3f"|format(r.miles) }}</td>
<td>{% if r.miles_diff is none %}unknown{% elif r.differs %}{{ "%+d"|format(r.trip_diff) }} trips, {{ "%+.3f"|format(r.miles_diff) }} mi{% else %}none{% endif %}</td></tr>{% endfor %}</tbody>
</table></div>
{% if comparison.unreadable_saved is not none and comparison.unreadable_saved != comparison.unreadable %}
<p class="warn">Trips whose files can't be read: {{ comparison.unreadable_saved }} at the close, {{ comparison.unreadable }} now.</p>
{% endif %}
{% if joined or left %}
<h3>Other changes since the close</h3>
<p class="muted">Trips that count in {{ year }} now but did not at the close (and weren't received after it), or the
other way round. This happens when the display time zone was changed (which can move a trip across New Year) or when a summary was rebuilt.</p>
<ul>
{% for t in joined %}<li>Now counted: {{ trip_link(t) }} ({{ "%.2f"|format(t.distance_miles or 0) }} mi)</li>{% endfor %}
{% for key in left %}<li>No longer counted: {{ key }}</li>{% endfor %}
</ul>
{% endif %}
{% endif %}
</section>

<section aria-labelledby="after-close-heading">
<h2 id="after-close-heading">Received after this year was closed ({{ late|length }}, {{ "%.3f"|format(late_miles) }} mi)</h2>
<p class="muted">Trips with miles in {{ year }} that reached the server after {{ fmt_date(closed.closed_at) }}, the close.
They are in the totals above and marked <code>received_after_close</code> in the CSV and XLSX exports. They can't be
categorized until you reopen {{ year }}; close it again afterwards to save fresh totals.</p>
<div class="review-table"><table>
<thead><tr><th>Trip</th><th>Received ({{ timezone }})</th><th>Distance</th><th>Category</th></tr></thead>
<tbody>{% for t in late %}<tr><td>{{ trip_link(t) }}</td><td>{{ fmt_date(t.received_at) }}</td>
<td>{{ "%.2f"|format(t.distance_miles or 0) }} mi{% if year_distance_note(t) %}<br>{{ year_distance_note(t) }}{% endif %}</td><td>{{ t.category or "—" }}</td></tr>
{% else %}<tr><td colspan="4" class="muted">No trip arrived after the close.</td></tr>{% endfor %}</tbody>
</table></div>
</section>
{% endif %}

<section aria-labelledby="undated-heading">
<h2 id="undated-heading">Undated trips ({{ undated|length }}, {{ "%.3f"|format(undated_miles) }} mi)</h2>
<p class="muted">Trips with no usable start time (the GPS clock wasn't set, or the stored time can't be shown in
{{ timezone }}). They count in no year: not in the totals above, not in this year's exports and not in the
close, so a closed year doesn't lock them. They appear under "All years". Open each to categorize it or, as admin, remove it
before you file.</p>
<div class="review-table"><table>
<thead><tr><th>Trip</th><th>Distance</th><th>Category</th></tr></thead>
<tbody>{% for t in undated %}<tr><td><a href="{{ url_for('trip_view', ym=t.ym, trip_id=t.id, year=year) }}">{{ t.trip_key }}</a></td>
<td>{{ "%.2f"|format(t.distance_miles or 0) }} mi</td><td>{{ t.category or "—" }}</td></tr>
{% else %}<tr><td colspan="3" class="muted">Every trip has a date.</td></tr>{% endfor %}</tbody>
</table></div>
</section>

<section aria-labelledby="inside-merge-heading">
<h2 id="inside-merge-heading">Trips inside a merged trip ({{ inside_merge|length }})</h2>
<p class="muted">A merge joins its recordings with a straight line across the gap, so a recording from inside that
gap that was uploaded after the merge is counted a second time. Open the merged trip and undo the merge
(or, as admin, remove the later recording) so the drive is counted once.</p>
<div class="review-table"><table>
<thead><tr><th>Trip</th><th>Distance</th><th>Merged trip that covers it</th></tr></thead>
<tbody>{% for item in inside_merge %}<tr><td>{{ trip_link(item.trip) }}</td>
<td>{{ "%.2f"|format(item.trip.distance_miles or 0) }} mi</td>
<td><a href="{{ url_for('trip_view', ym=item.merge.ym, trip_id=item.merge.id, year=year) }}">{{ item.merge.trip_key }}</a></td></tr>
{% else %}<tr><td colspan="3" class="muted">No trip is covered by a merge.</td></tr>{% endfor %}</tbody>
</table></div>
</section>

<section aria-labelledby="uncategorized-heading">
<h2 id="uncategorized-heading">Trips with no category ({{ uncategorized|length }})</h2>
<div class="review-table"><table>
<thead><tr><th>Trip</th><th>Distance</th></tr></thead>
<tbody>{% for t in uncategorized %}<tr><td>{{ trip_link(t) }}</td><td>{{ "%.2f"|format(t.distance_miles or 0) }} mi</td></tr>
{% else %}<tr><td colspan="2" class="muted">Every trip has a category.</td></tr>{% endfor %}</tbody>
</table></div>
</section>

<section aria-labelledby="incomplete-heading">
<h2 id="incomplete-heading">Business trips missing a note or destination ({{ incomplete|length }})</h2>
<div class="review-table"><table>
<thead><tr><th>Trip</th><th>Distance</th><th>Missing</th></tr></thead>
<tbody>{% for item in incomplete %}<tr><td>{{ trip_link(item.trip) }}</td>
<td>{{ "%.2f"|format(item.trip.distance_miles or 0) }} mi</td><td>{{ item.missing|join(' and ') }}</td></tr>
{% else %}<tr><td colspan="3" class="muted">Every business trip has a purpose note and a destination.</td></tr>{% endfor %}</tbody>
</table></div>
</section>

<section aria-labelledby="unreadable-heading">
{% set missing = unreadable|select('missing_mileage')|list %}
<h2 id="unreadable-heading">Trips whose files can't be read ({{ missing|length }}){% if unreadable|selectattr('folder')|list %} and folder notices{% endif %}</h2>
{% if missing %}<p class="muted">Their miles can't be counted, so the totals above may be short.</p>{% endif %}
<div class="review-table"><table>
<thead><tr><th>Trip</th><th>Problem</th></tr></thead>
<tbody>{% for t in unreadable %}<tr><td>{{ trip_link(t) }}{% if not t.get('folder') and not t.get('parts') %} <code>{{ t.trip_key }}.{{ t.get('problem_file') or 'json' }}</code>{% if t.get('refused_file') == 'gpx' and t.get('problem_file') == 'json' %} (its GPX links outside the data folder){% endif %}{% endif %}</td><td>{% if t.get("folder") or t.get("damaged_merge") %}{{ folder_message(t, g.role) }}{% else %}{{ t.problem }}{% endif %}</td></tr>
{% else %}<tr><td colspan="2" class="muted">All trip files can be read.</td></tr>{% endfor %}</tbody>
</table></div>
</section>

{% if discarded_merges %}
<section aria-labelledby="discarded-merges-heading">
<h2 id="discarded-merges-heading">Discarded or undone saved merges ({{ discarded_merges|length }})</h2>
<p class="warn">These saved merge records remain visible after the year is closed.
Check each row before using saved miles: its trips may already be counted again.</p>
<div class="review-table"><table>
<thead><tr><th>Saved merge</th><th>History and current log</th></tr></thead>
<tbody>{% for row in discarded_merges %}<tr><td><code>{{ row.trip_key }}</code><br>
Parts: {{ row.parsed_details.parts|join(', ') }}</td><td>{{ merge_history_message(row) }}</td></tr>{% endfor %}</tbody>
</table></div>
</section>
{% endif %}

<section aria-labelledby="removed-heading">
<h2 id="removed-heading">Removed trips ({{ removed|length }})</h2>
<div class="review-table"><table>
<thead><tr><th>Trip</th><th>Reason</th><th>Removed by</th><th>Removed at ({{ timezone }})</th></tr></thead>
<tbody>{% for t in removed %}<tr><td>{{ trip_link(t) }}</td><td>{{ t.removal.reason }}</td>
<td>{{ t.removal.removed_by }}</td><td>{{ fmt_date(t.removal.removed_at) }}</td></tr>
{% else %}<tr><td colspan="4" class="muted">No trips were removed.</td></tr>{% endfor %}</tbody>
</table></div>
</section>

<section aria-labelledby="late-heading">
<h2 id="late-heading">Trip edits after the year ended ({{ edits|length }})</h2>
<p class="muted">Changes to a {{ year }} trip made on or after {{ year_end }} ({{ timezone }}).</p>
<div class="review-table"><table>
<thead><tr><th>When ({{ timezone }})</th><th>Actor</th><th>Action</th><th>Trip</th><th>Change</th></tr></thead>
<tbody>{% for row in edits %}<tr>
<td>{{ fmt_date(row.at) }}</td><td>{{ row.actor }}<br><span class="muted">{{ row.actor_role }}</span></td>
<td>{{ row.action_label }}</td><td><a href="{{ row.trip_url }}">{{ row.trip_label }}</a></td><td>{{ row.summary }}</td>
</tr>{% else %}<tr><td colspan="5" class="muted">No trip edits after the year ended.</td></tr>{% endfor %}</tbody>
</table></div>
</section>

<section aria-labelledby="close-history-heading">
<h2 id="close-history-heading">Closed and reopened ({{ close_events|length }})</h2>
<p class="muted">Every time {{ year }} was closed or reopened, whenever it happened.</p>
<div class="review-table"><table>
<thead><tr><th>When ({{ timezone }})</th><th>Actor</th><th>Action</th><th>Change</th></tr></thead>
<tbody>{% for row in close_events %}<tr>
<td>{{ fmt_date(row.at) }}</td><td>{{ row.actor }}<br><span class="muted">{{ row.actor_role }}</span></td>
<td>{{ row.action_label }}</td><td>{{ row.summary }}</td>
</tr>{% else %}<tr><td colspan="4" class="muted">{{ year }} has not been closed or reopened.</td></tr>{% endfor %}</tbody>
</table></div>
</section>
</main></body></html>
"""


def _late_edit_rows(conn, year, trips, *, current_trips=None):
    """History rows that touch one of trips on or after local Jan 1 00:00 of year + 1.

    trips are every trip of the year (removed ones too). A trip is touched
    through its own key, its parts and its merge aliases, like its own
    history. One pass over the rows after the boundary serves all the trips,
    instead of one history scan per trip.
    """
    keys = set()
    aliases = {}
    for alias_key, merge_key in conn.execute("SELECT alias_key, merge_key FROM trip_merge_aliases"):
        aliases.setdefault(merge_key, []).append(alias_key)
    for trip in trips:
        keys.add(trip["trip_key"])
        keys.update(trip.get("parts", ()))
        keys.update(aliases.get(trip["trip_key"], ()))
    rows = {}
    try:
        boundary = datetime(year + 1, 1, 1, tzinfo=DISPLAY_TZ).astimezone(timezone.utc)
    except (ValueError, OverflowError):  # year 9999: nothing can happen after it
        boundary = None
    if boundary:
        # The string compare only narrows the scan (a day of margin); the
        # real comparison below is on parsed instants.
        for raw in conn.execute(
            "SELECT id, trip_key, actor, actor_role, at, action, details FROM trip_history WHERE at >= ?",
            ((boundary - timedelta(days=1)).isoformat(),),
        ):
            row = _history_row_dict(raw)
            if _history_order(row["at"]) < boundary:
                continue
            try:
                details = json.loads(row["details"])
            except (TypeError, ValueError):
                details = {}
            row["parsed_details"] = details
            touched = row["trip_key"] in keys or (
                row["action"] in ("merge", "split") and set(details.get("parts") or ()) & keys)
            if touched:
                rows[row["id"]] = row
    result = sorted(rows.values(), key=lambda r: (_history_order(r["at"]), r["id"]), reverse=True)
    unused_rows = [row for row in result if row['parsed_details'].get('unused_name')]
    if unused_rows:
        _merge_history_counted_parts(conn, unused_rows, current_trips if current_trips is not None else trips)
    for row in result:
        row["action_label"] = _history_action_label(row["action"])
        row["summary"] = _history_summary(row)
        row["trip_url"], row["trip_label"] = _history_trip_link(conn, row)
    return result


def _year_close_rows(conn, year):
    """Close and reopen history rows for year, newest first, regardless of date."""
    rows = []
    for raw in conn.execute(
        "SELECT id, trip_key, actor, actor_role, at, action, details FROM trip_history WHERE trip_key=?",
        (f"year/{year}",),
    ):
        row = _history_row_dict(raw)
        try:
            row["parsed_details"] = json.loads(row["details"])
        except (TypeError, ValueError):
            row["parsed_details"] = {}
        rows.append(row)
    rows.sort(key=lambda r: (_history_order(r["at"]), r["id"]), reverse=True)
    for row in rows:
        row["action_label"] = _history_action_label(row["action"])
        row["summary"] = _history_summary(row)
    return rows


def _merge_history_missing_years(summary, month):
    """A missing part is bounded by the saved merge's local start and end."""
    times = [_to_local(_parse(summary.get(field))) for field in ('start_time', 'end_time')]
    years = [time.year for time in times if time is not None]
    if not years:
        return _folder_years(month)
    saved_years = set(range(min(years), max(years) + 1))
    return saved_years & _folder_years(month) or saved_years


def _merge_history_counted_parts(conn, rows, trips):
    """Only history-bearing reviews/exports inspect current part membership.

    Count live summaries, including parts of current merges, never file presence
    alone. Saved summary stamps also identify a part after a month rename.
    """
    current = {key: t for t in trips if not t.get('removal')
               for key in (t.get('parts') or [t['trip_key']])}

    def counted_years(address, saved_summary):
        summary = current[address]
        if summary.get('parts'):
            summary, _ = read_summary(DATA_ROOT / (address + '.json'), root=DATA_ROOT.resolve())
        part_year = _trip_local_year(summary or {})
        shares = _year_allocation({**summary, 'trip_key': address}).get('year_shares') if summary else None
        return (set(shares) if shares else {part_year} if part_year else
                _merge_history_missing_years(saved_summary, address.split('/')[0]))

    counted, _ = _month_choices(conn, DATA_ROOT.resolve())
    for row in rows:
        details = row['parsed_details']
        try:
            stamps = json.loads(details.get('fingerprint', 'null'))
            if stamps and isinstance(stamps[0], int):
                stamps = stamps[1:]
        except (TypeError, ValueError):
            stamps = None
        again, at_address, absent = [], [], []
        current_keys, inside_merge = {}, False
        part_years = set()
        for index, part in enumerate(details.get('parts', [])):
            month, name = part.split('/')
            alternate = counted.get(month, month) + '/' + name
            recorded = details.get('counted_part_keys', {}).get(part, part)
            match = next((key for key in (part, recorded, alternate) if key in current), None)
            matches = []
            if match is None and isinstance(stamps, list) and len(stamps) > 2 * index + 1:
                saved = json.dumps([stamps[2 * index + 1]])  # readable JSON suffices for ordinary totals
                for candidate in current:
                    if candidate.split('/')[1] != name:
                        continue
                    try:
                        source = trip_merges.checked_path(DATA_ROOT.resolve(), DATA_ROOT / (candidate + '.json'))
                        metadata = source.stat()
                        fresh = json.dumps([[source.name, metadata.st_mtime_ns, metadata.st_size]])
                        if trip_merges.same_sources(fresh, saved):
                            matches.append(candidate)
                    except (OSError, ValueError):
                        continue
                if len(matches) == 1:
                    match = matches[0]
            if match is None:
                addresses = [key for key in current if key.split('/')[1] == name]
                if not addresses:
                    absent.append(part)
                    part_years |= _merge_history_missing_years(details.get('saved_summary', {}), month)
                for address in addresses:
                    at_address.append((address, len(matches) > 1))
                    part_years |= counted_years(address, details.get('saved_summary', {}))
                continue
            current_keys[part] = match
            if current[match].get('parts'):
                inside_merge = True
            part_years |= counted_years(match, details.get('saved_summary', {}))
            label = part if match == part else f'{part} as {match}'
            if current[match].get('parts'):
                label += f" (inside {current[match]['trip_key']})"
            again.append(label)
        row['counted_again'], row['not_counted'] = again, absent
        row['counted_at_address'] = at_address
        row['part_years'] = part_years
        row['current_part_keys'], row['parts_in_merge'] = current_keys, inside_merge


def _merge_history_current_statement(row):
    if not row['counted_again'] and not row['counted_at_address']:
        return "None of its trips are in the log; these saved miles are not in the totals."
    text = ("Now counted again: " + ', '.join(row['counted_again']) + "; do not add these saved miles by hand."
            if row['counted_again'] else '')
    for address, ambiguous in row['counted_at_address']:
        text += (' ' if text else '') + f"A trip is counted at {address}"
        text += "." if ambiguous else ", but its files differ from the ones this merge was made from."
    if not row['counted_again']:
        text += " Do not add these saved miles by hand."
    if row['not_counted']:
        text += " Not currently counted: " + ', '.join(row['not_counted']) + "."
    return text


def _merge_history_undo_effect(row):
    details = row['parsed_details']
    if not details.get('parts') or 'current_part_keys' not in row:
        return details.get('undo_effect', '')  # Legacy text only when current evidence is unavailable.
    keys = row['current_part_keys']
    if (not row['not_counted'] and not row['counted_at_address'] and not row['parts_in_merge']
            and all(part != key for part, key in keys.items())):
        return unused_merge_undo_effect({
            'counted_months': sorted({key.split('/')[0] for key in keys.values()}),
            'saved_months': sorted({key.split('/')[0] for key in details['parts']}),
        })
    return _merge_history_current_statement(row)


def merge_history_message(row):
    """One saved record and current-count statement for review and exports."""
    details = row['parsed_details']
    annotation = details.get('dropped', {})
    label = 'Unused-name merge undone' if details.get('unused_name') else 'Damaged merge discarded'
    text = (f"{label}. Saved miles: {row['saved_miles']}; "
            f"purpose: {annotation.get('category') or 'unclassified'}; "
            f"purpose note: {annotation.get('purpose_note') or 'none'}; "
            f"trip date: {fmt_date(details.get('saved_summary', {}).get('start_time'))}. "
            f"Recorded at: {fmt_date(row['at'])}; login: {row['actor']}. ")
    current = _merge_history_current_statement(row)
    if details.get('unused_name'):
        effect = _merge_history_undo_effect(row)
        if effect and effect != current:
            text += effect + ' '
    text += current
    if row.get('review_year') and row.get('saved_year') and row['review_year'] != row['saved_year']:
        text += f" The saved summary belongs to tax year {row['saved_year']}."
    return text


app.jinja_env.globals['merge_history_message'] = merge_history_message


def _merge_history_rows(conn, year=None, trips=None):
    """Permanent loss records, even after every source and merge row is gone."""
    rows = []
    for raw in conn.execute(
        "SELECT id, trip_key, actor, actor_role, at, action, details FROM trip_history "
        "WHERE action IN ('discard_damaged_merge', 'split') ORDER BY at DESC, id DESC"
    ):
        row = _history_row_dict(raw)
        try:
            details = json.loads(row['details'])
        except (TypeError, ValueError):
            continue
        if row['action'] == 'split' and not details.get('unused_name'):
            continue
        summary = details.get('saved_summary', {})
        saved_year = _trip_local_year(summary)
        miles = summary.get('distance_miles')
        row.update(parsed_details=details, saved_year=saved_year, review_year=year,
                   part_years=set().union(*(_merge_history_missing_years(summary, part.split('/')[0])
                                           for part in details.get('parts', []))),
                   saved_miles=f'{miles:.3f} mi' if _is_number(miles) else 'unknown miles')
        if (year is not None and saved_year is not None and saved_year != year and year not in row['part_years']
                and not any(year in _mileage_years(t) for t in trips or ())):
            continue
        rows.append(row)
    if rows and trips is not None:
        _merge_history_counted_parts(conn, rows, trips)
    return [row for row in rows if year is None or year == row['saved_year'] or year in row['part_years']]


@app.route("/admin/year/<year>")
def admin_year(year):
    year = valid_year(year)
    with _trip_read(include_removed=True) as (conn, trips, unreadable):
        closed_years = trip_log.closed_years(conn)
        closed = closed_years.get(year)
        # Totals and the problem lists come from the same selection the list
        # and exports use, applied to the log without its removed trips.
        live = [t for t in trips if "removal" not in t]
        live_unreadable = [t for t in unreadable if "removal" not in t]
        saved_conflicts = [t for t in live_unreadable if t.get("folder_reason") == "saved_keys"
                           and (not t.get("moved_saved") or _moved_saved_in_year(t, year))]
        upload_blocks = [t for t in live_unreadable if t.get("all_uploads_refused")]
        members, broken = year_members(live, live_unreadable, year)
        unused_merges = [t for t in broken if t.get("unused_merge")]
        gone, gone_unreadable = year_members(
            [t for t in trips if "removal" in t], [t for t in unreadable if "removal" in t], year)
        edits = _late_edit_rows(conn, year, members + broken + gone + gone_unreadable, current_trips=trips)
        close_events = _year_close_rows(conn, year)
        discarded_merges = _merge_history_rows(conn, year, trips)
    current = year_figures(members, broken)
    totals, counts = current["totals"], current["counts"]
    late, comparison, joined, left = [], None, [], []
    if closed:
        late = [t for t in members if received_after(t, closed["closed_at"])]
        snapshot = closed["snapshot"]
        if snapshot:
            comparison = _compare_snapshot(snapshot, current)
            if isinstance(snapshot.get("trip_keys"), list):
                saved_keys = set(snapshot["trip_keys"])
                late_keys = {t["trip_key"] for t in late}
                joined = [t for t in members if t["trip_key"] not in saved_keys | late_keys]
                left = sorted(saved_keys - {t["trip_key"] for t in members})
    incomplete = []
    for t in members:
        if t.get("category") == "business":
            missing = [label for label, field in (("purpose note", "purpose_note"), ("destination", "destination"))
                       if not (t.get(field) or "").strip()]
            if missing:
                incomplete.append({"trip": t, "missing": missing})
    removed = sorted(gone + gone_unreadable, key=lambda t: t["removal"]["removed_at"], reverse=True)
    # No year owns these, so every year's review lists the same ones. They
    # still count only under "All years"; this just stops them going unseen.
    undated = [t for t in trips if "removal" not in t and _trip_local_year(t) is None]
    covered = trip_merges.trips_inside_merges(live)
    inside_merge = [{"trip": t, "merge": covered[t["trip_key"]]} for t in members if t["trip_key"] in covered]
    new_year_trips = [t for t in live if t.get("year_shares") or t.get("year_split_note")
                      if year in _mileage_years(t) or
                      ((crossing := _crossing_years(t)) and min(crossing) <= year <= max(crossing))]
    for entry in saved_conflicts:
        details = []
        for item in entry.get('saved_items', ()):
            affected = [t for t in item['trips'] if _moved_saved_in_year({'affected_trips': [t]}, year)]
            if affected:
                reopen_years = sorted({y for t in item['trips'] for y in locked_years(t, closed_years)})
                details.append({**item, 'trips': affected,
                                'has_unreadable': any('problem' in t for t in item['trips']),
                                'reopen_years': reopen_years,
                                'can_restore': item['kind'] == 'removals' and not reopen_years})
        entry['details'] = details
    return render_template_string(
        YEAR_HTML, year=year, closed=closed, saved_conflicts=saved_conflicts, upload_blocks=upload_blocks,
        moved_saved_closed_notice=(MOVED_SAVED_CLOSED_NOTICE
                                   if closed and any(t.get('moved_saved') for t in saved_conflicts) else ''),
        unused_merges=unused_merges,
        unused_merge_close_refusal=UNUSED_MERGE_CLOSED_NOTICE if closed else UNUSED_MERGE_CLOSE_REFUSAL,
        discarded_merges=discarded_merges,
        totals=totals, counts=counts, edits=edits, close_events=close_events, new_year_trips=new_year_trips,
        inside_merge=inside_merge, late=late, late_miles=sum(t.get("distance_miles") or 0 for t in late),
        comparison=comparison, joined=joined, left=left, undated=undated, undated_miles=sum(t.get("distance_miles") or 0 for t in undated),
        uncategorized=[t for t in members if t.get("category") not in CATEGORIES],
        incomplete=incomplete, unreadable=[t for t in broken if not t.get("unused_merge") and t.get("folder_reason") != "saved_keys"],
        removed=removed, timezone=DISPLAY_TZ_NAME,
        year_end=f"{year + 1}-01-01 00:00",
    )


def _compare_snapshot(snapshot, current):
    """Rows of saved vs current trips and miles per category, with the difference.

    A snapshot that lacks a figure (damaged, or from an older shape) shows it
    as unknown rather than as zero, and counts as different.
    """
    rows = []
    for category in (*CATEGORIES, "unclassified", "all"):
        saved_trips = (snapshot.get("counts") or {}).get(category)
        saved_miles = (snapshot.get("totals") or {}).get(category)
        known = _is_number(saved_trips) and _is_number(saved_miles)
        now_trips, now_miles = current["counts"][category], current["totals"][category]
        rows.append({
            "category": category, "saved_trips": saved_trips if known else None,
            "saved_miles": saved_miles if known else None, "trips": now_trips, "miles": now_miles,
            "trip_diff": now_trips - saved_trips if known else None,
            "miles_diff": round(now_miles - saved_miles, 3) if known else None,
            "differs": not known or now_trips != saved_trips or round(now_miles - saved_miles, 3) != 0,
        })
    return {"rows": rows, "differs": any(r["differs"] for r in rows),
            "unreadable_saved": snapshot.get("unreadable"), "unreadable": current["unreadable"]}


def _change_year(raw_year, closing_it):
    """Close or reopen a year: a tax_years row and its history row, in one transaction."""
    year = valid_year(raw_year)
    if request.form.get("confirm") != "yes":
        abort(400, description=f"Confirm {'closing' if closing_it else 'reopening'} {year}.")
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN IMMEDIATE")
        closed = trip_log.closed_years(conn)
        is_closed = year in closed
        if is_closed == closing_it:
            abort(409, description=f"{year} is already {'closed' if closing_it else 'open'}.")
        details = {}
        if closing_it:
            # Save the totals as they stand, so a later change can't go unseen.
            # The history row carries the figures; the key list stays in tax_years.
            with trip_publication_lock(DATA_ROOT):
                all_trips, all_unreadable = _load_trips(conn)
                if any(t.get("unused_merge") and _saved_merge_in_year(t, year) for t in all_unreadable):
                    abort(409, description=UNUSED_MERGE_CLOSE_REFUSAL)
                if any(t.get("moved_saved") and _moved_saved_in_year(t, year) for t in all_unreadable):
                    abort(409, description=MOVED_SAVED_CLOSE_REFUSAL)
                if any(t.get("folder_reason") == "saved_keys" and not t.get("moved_saved") for t in all_unreadable):
                    abort(409, description="Several month names for one folder have saved trip data. Resolve the folder warning on the trip list before closing a year.")
                snapshot = year_figures(*year_members(all_trips, all_unreadable, year))
                trip_log.close_year(conn, year, g.user, snapshot)
            details = {"snapshot": {k: v for k, v in snapshot.items() if k != "trip_keys"}}
        else:
            discarded = closed[year]["snapshot"]
            trip_log.reopen_year(conn, year)
            if discarded:
                details = {"discarded_snapshot": {k: v for k, v in discarded.items() if k != "trip_keys"}}
        trip_log.record(conn, f"year/{year}", "year_close" if closing_it else "year_reopen", details,
                        actor=g.user, actor_role=g.role)
    return redirect(url_for("admin_year", year=year))


@app.route("/admin/year/<year>/close", methods=["POST"])
def close_year(year):
    return _change_year(year, True)


@app.route("/admin/year/<year>/reopen", methods=["POST"])
def reopen_year(year):
    return _change_year(year, False)


@app.route("/trip/<ym>/<trip_id>/remove", methods=["POST"])
def remove_trip(ym, trip_id):
    year = selected_year()
    _validate_trip_address(ym, trip_id)
    reason = request.form.get("reason", "").strip()
    if not 1 <= len(reason) <= 500:
        abort(400, description="Reason must be between 1 and 500 characters.")
    requested_key = f"{ym}/{trip_id}"
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN IMMEDIATE")
        key = trip_merges.canonical_key(conn, requested_key)
        if key != requested_key:
            abort(409, description="This recording is part of a merged trip; remove the merged trip instead.")
        if trip_log.removal(conn, key):
            abort(409, description="This trip is already removed from the log.")
        trips, unreadable = load_trips(conn, include_removed=True)
        trip = next((t for t in trips + unreadable if t["trip_key"] == key), None)
        if trip is None:
            abort(404)
        _abort_if_year_closed(trip_log.closed_years(conn), trip)
        trip_log.add_removal(conn, key, reason, g.user)
        trip_log.record(conn, key, "remove", {"reason": reason}, actor=g.user, actor_role=g.role)
    # A successful change needs a landing page that can show refused files.
    try:
        next(trip_merges.source_file_pairs(DATA_ROOT, [f"{ym}/{trip_id}"]))
    except ValueError:
        return redirect(url_for("index", year=year or ""))
    return redirect(url_for("trip_view", ym=ym, trip_id=trip_id, year=year or ""))


@app.route("/trip/<ym>/<trip_id>/restore", methods=["POST"])
def restore_trip(ym, trip_id):
    year = selected_year()
    _validate_trip_address(ym, trip_id)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN IMMEDIATE")
        key = trip_merges.canonical_key(conn, f"{ym}/{trip_id}")
        removal = trip_log.removal(conn, key)
        if not removal:
            abort(409, description="This trip is not removed from the log.")
        _abort_if_key_in_closed_year(conn, key)
        # Defense in depth: a merge made before merge suggestions saw removed
        # trips can already bridge this recording. Restoring it then counts
        # its stretch twice. A removed unreadable trip has no counted miles
        # and no reliable span, so it never blocks.
        trips, entries = load_trips(conn, include_removed=True)
        # An old address has no trip for _abort_if_key_in_closed_year to lock.
        # Hand-made restore requests must respect the current trip's years too.
        for entry in entries:
            for item in entry.get('saved_items', ()):
                if item['kind'] == 'removals' and item['old_key'] == key:
                    _abort_if_year_closed(trip_log.closed_years(conn), *item['trips'])
        removed_trip = next((t for t in trips if t["trip_key"] == key), None)
        if removed_trip and trip_merges.covering_merge(removed_trip, trips):
            abort(409, description="A merged trip now covers this recording's time. "
                                   "Undo that merge first, then restore this trip.")
        trip_log.delete_removal(conn, key)
        trip_log.record(conn, key, "restore", {"reason": removal["reason"]},
                        actor=g.user, actor_role=g.role)
    # The trip page can't show an unreadable trip (damaged summary, broken
    # merge part, or a file that links outside the data folder), so after a
    # successful restore land where the admin can see it worked (#716, #722).
    if removed_trip is None:
        return redirect(url_for("admin_removed", year=year or ""))
    return redirect(url_for("trip_view", ym=ym, trip_id=trip_id, year=year or ""))


@app.route('/admin/year/<year>/moved-removal/<ym>/<saved_id>/restore', methods=['POST'])
def restore_moved_removal(year, ym, saved_id):
    year = valid_year(year)
    _validate_trip_address(ym, saved_id)
    if request.form.get('confirm') != 'yes':
        abort(400, description='Confirm keeping this trip in the log and deleting its old removal.')
    key = f'{ym}/{saved_id}'
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute('BEGIN IMMEDIATE')
        _, entries = _load_trips(conn, include_removed=True)
        item = next((item for entry in entries if entry.get('moved_saved')
                     for item in entry['saved_items'] if item['old_key'] == key and item['kind'] == 'removals'), None)
        if item is None or not _moved_saved_in_year({'affected_trips': item['trips']}, year):
            abort(409, description='This saved removal is no longer unresolved here. Reopen the year review.')
        _abort_if_year_closed(trip_log.closed_years(conn), *item['trips'])
        # The current trip (or merge) already counts. Deleting only this old
        # removal cannot add a recording or duplicate a covering merge's miles.
        trip_log.delete_removal(conn, key)
        trip_log.record(conn, key, 'restore', {'reason': item['saved']['reason']}, actor=g.user, actor_role=g.role)
    return redirect(url_for('admin_year', year=year))


class PasswordChangeLocked(Exception):
    pass


@app.route("/account/password", methods=["GET", "POST"])
def account_password():
    if request.method == "POST" and g.role == "editor":
        ip = _client_ip()
        lockout_message = "Too many failed attempts. Try again later."
        if _lock_seconds_remaining(ip):
            return render_template_string(ACCOUNT_HTML, title="Change password", message=lockout_message), 429
        user = users.get_user(DB_PATH, g.user)
        # A concurrent removal still takes one hash check and fails closed.
        valid = check_password_hash(user["password_hash"] if user else DUMMY_PASSWORD_HASH,
                                    request.form.get("current_password", ""))
        if not valid or user is None:
            _record_failure(ip, g.user)
            session["account_message"] = "Incorrect current password."
        else:
            def check_lockout(conn):
                if not _clear_failures(ip, g.user, conn=conn):
                    raise PasswordChangeLocked

            try:
                password = _confirmed_password()
                updated = users.change_user(DB_PATH, "reset-password", g.user, password, VIEWER_USERNAME,
                                             expected_tag=session["pw_tag"], secret_key=VIEWER_SECRET_KEY,
                                             before_update=check_lockout)
                session["pw_tag"] = users.session_tag(VIEWER_SECRET_KEY, updated)
                session["account_message"] = "Password changed. Other sessions for this login have ended."
            except PasswordChangeLocked:
                return render_template_string(ACCOUNT_HTML, title="Change password", message=lockout_message), 429
            except users.UserError as exc:
                session["account_message"] = str(exc)
        return redirect(url_for("account_password"))
    if request.method == "POST":
        return redirect(url_for("account_password"))
    return render_template_string(ACCOUNT_HTML, title="Change password",
                                  message=session.pop("account_message", None))


@app.route("/logout", methods=["POST"])
def logout():
    session.clear()
    return redirect(url_for("login"))


@app.route("/")
def index():
    loaded = load_trips()
    upload_blocks = [t for t in loaded[1] if t.get("all_uploads_refused")]
    trips, unreadable, year, years = selected_trips(loaded=loaded)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        year_closed = year in trip_log.closed_years(conn)
    return render_template_string(
        LIST_HTML, trips=trips, unreadable=unreadable, year=year, years=years, upload_blocks=upload_blocks,
        totals=mileage_totals(trips), timezone=DISPLAY_TZ_NAME, year_closed=year_closed,
    )


def _trip_page_snapshot(conn, refresh, address, year):
    full = None

    def load_chronology():
        nonlocal full
        if full is None:
            full = _load_trips(conn, include_removed=True, refresh_merges=refresh,
                               check_moved_saved=False)
        return full

    targeted = _load_trips(conn, include_removed=True, refresh_merges=refresh,
                           trip_key=address, full_fallback=load_chronology)
    key = trip_merges.canonical_key(conn, address)
    removed = trip_log.removal(conn, key)
    if key == address:
        trip = next((t for t in targeted[0] if t["trip_key"] == key and not t.get("removal")), None)
        if trip is not None and (trip_merges._known_device(trip.get("device_id")) or
                                 year is None or year in _mileage_years(trip)):
            load_chronology()
    return key, removed, targeted, full


@app.route("/trip/<ym>/<trip_id>")
def trip_view(ym, trip_id):
    year = selected_year()
    _safe_trip_paths(ym, trip_id, refused_description=(
        "This trip's files can't be opened: its summary, track or month folder is a link that leads "
        "outside the data folder or can't be followed safely, so the viewer won't read them. "
        "If it is in the log, the trip list and exports flag it. "
        "Replace the link with the real file or folder to show the trip again."
    ) if g.role == "admin" else TRIP_NOT_FOUND)
    address = f"{ym}/{trip_id}"
    # A merged address may need the chronology just to resolve its own parts.
    # Reuse that result for navigation and suggestions in the same snapshot.
    with _trip_snapshot(lambda conn, refresh: _trip_page_snapshot(conn, refresh, address, year)) as (_, loaded):
        key, removed, targeted, full = loaded
    trips, unreadable, removed_trips, removed_unreadable = split_removed(*targeted)
    t = next((t for t in trips if t["trip_key"] == key or key in t.get("parts", [])), None)
    if t is None and g.role == "admin" and removed is not None:
        t = next((t for t in removed_trips + removed_unreadable if t["trip_key"] == key), None)
    if t is None:
        unused = next((u for u in unreadable if u['trip_key'] == key and u.get('unused_merge')), None)
        if unused is not None:
            abort(404, description=folder_message(unused, g.role))
        problem = next((folder_message(u, g.role) if u.get('damaged_merge') else u['problem']
                        for u in unreadable if u['trip_key'] == key), None)
        if problem is None:
            # A removed trip (for an everyday login) and an address that
            # matches no trip get the same words, so the page does not say
            # which one it is. Neither has a damaged file to repair.
            abort(404, description=TRIP_NOT_FOUND)
        abort(404, description=(
            f"This trip's summary file can't be read ({problem}), so its "
            "miles can't be counted. The trip list and exports flag it. To "
            "rebuild it from the GPX, see DEPLOY_DEBIAN.md → Troubleshooting."
        ))
    if t["trip_key"] != address:
        return redirect(url_for("trip_view", ym=t["ym"], trip_id=t["id"], year=year or ""))
    if full is not None and not t.get("removal"):
        trips, unreadable, removed_trips, _ = split_removed(*full)
        if trip_merges._known_device(t.get("device_id")):
            current = next((trip for trip in trips if trip["trip_key"] == key), None)
            if current is None:
                app.logger.warning("Trip missing from full log: %s", key)
                abort(404, description="This trip is no longer available. Return to the trip list and reopen it.")
            t = current
    elif full is None:
        trips, unreadable, removed_trips = [], [], []
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        conn.row_factory = sqlite3.Row
        last_edited = _last_edited(conn, t)
        closed = trip_log.closed_years(conn)
        settled = _settled(conn, t, closed)
        unfinished = [] if t.get("removal") else _unfinished_trips(conn, trips, year, closed)
    lock_year = locked_year(t, closed) if closed else None
    year_lock = {"year": lock_year, **closed[lock_year]} if lock_year else None
    if t.get("removal"):
        return render_template_string(TRIP_HTML, t=t, removal=t["removal"], categories=CATEGORIES,
                                      year=year, geocoder_enabled=False, last_edited=last_edited,
                                      year_lock=year_lock)
    merge_next, merge_block_reason = trip_merges.next_trip(t, trips, unreadable, removed_trips)
    older_trip, newer_trip = trip_neighbours(t["trip_key"], trips, year)
    # Local records come first, and only for a trip nobody has saved yet.
    known = []
    if not settled:
        known = _known_places(t, trips if full is not None else None)
    places = {}
    endpoints = track_endpoints(t) if GEOCODER.enabled or NEARBY.enabled else {}
    if GEOCODER.enabled:
        for endpoint in ("start", "end"):
            if f"{endpoint}_latitude" in endpoints:
                places[endpoint] = GEOCODER.cached(
                    endpoints[f"{endpoint}_latitude"], endpoints[f"{endpoint}_longitude"]
                )
    return render_template_string(TRIP_HTML, t=t, categories=CATEGORIES, year=year,
                                  previous_trip=newer_trip, next_trip=older_trip,
                                  geocoder_enabled=GEOCODER.enabled, places=places, merge_next=merge_next,
                                  geocoder_auto_lookup=GEOCODER.enabled and GEOCODER_AUTO_LOOKUP and not (
                                      GEOCODER.outside and (settled or known)),
                                  settled=settled, known=known, unfinished=unfinished,
                                  next_unfinished=_next_unfinished(t["trip_key"], trips, unfinished),
                                  nearby=NEARBY if NEARBY.enabled and "end_latitude" in endpoints else None,
                                  merge_block_reason=merge_block_reason,
                                  last_edited=last_edited, year_lock=year_lock, destination_autofill=not settled and not known,
                                  merge_conflict=bool(merge_next and trip_merges.annotated(t) and trip_merges.annotated(merge_next)))


def _trip_for_lookup(ym, trip_id):
    """The live trip a place lookup is for; removed and unknown trips stop here."""
    _safe_trip_paths(ym, trip_id)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        if g.role == "admin":
            _abort_if_removed(conn, f"{ym}/{trip_id}")
        elif trip_log.removal(conn, trip_merges.canonical_key(conn, f"{ym}/{trip_id}")):
            # An everyday lookup must not reveal whether this address was removed.
            abort(404)
    return resolved_trip(ym, trip_id)


@app.route("/trip/<ym>/<trip_id>/lookup-place", methods=["POST"])
def lookup_place(ym, trip_id):
    # Coordinates and provider are always server-selected. This is not an
    # arbitrary geocoding proxy, even for an authenticated browser.
    t = _trip_for_lookup(ym, trip_id)
    if request.form.get("auto") == "1" and GEOCODER.outside:
        # The page doesn't ask in these cases; an old tab still might.
        with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
            conn.row_factory = sqlite3.Row
            settled = _settled(conn, t, trip_log.closed_years(conn))
        if settled:
            return jsonify(error=SETTLED_LOOKUP), 409
        if _known_places(t):
            return jsonify(error=KNOWN_PLACE), 409
    endpoint = request.form.get("endpoint", "")
    if endpoint not in ("start", "end"):
        return jsonify(error="Choose the start or end endpoint."), 400
    endpoints = track_endpoints(t)
    if f"{endpoint}_latitude" not in endpoints:
        return jsonify(error="This recording has no valid endpoint to look up."), 422
    try:
        label = GEOCODER.lookup(endpoints[f"{endpoint}_latitude"], endpoints[f"{endpoint}_longitude"])
    except GeocodeError as exc:
        if exc.retry_after is not None:
            return (jsonify(error=str(exc), retry_after=exc.retry_after), exc.status,
                    {"Retry-After": str(math.ceil(exc.retry_after))})
        return jsonify(error=str(exc)), exc.status
    return jsonify(label=label)


KNOWN_PLACE = "A place you saved before is close by."
SETTLED_LOOKUP = "This trip is already saved, so it isn't looked up outside automatically."


@app.route("/trip/<ym>/<trip_id>/nearby-places", methods=["POST"])
def nearby_places(ym, trip_id):
    """Overture places near the trip's end, from saved map squares or a download.

    mode "local" never leaves this server, "auto" may download for an
    unfinished trip once every local source has come up empty, and "manual" is
    a person's click. The order is enforced here, not only by the page.
    """
    mode = request.form.get("mode", "")
    if mode not in ("local", "auto", "manual"):
        return jsonify(error="Choose how to look up nearby places."), 400
    t = _trip_for_lookup(ym, trip_id)
    if not NEARBY.enabled:
        return jsonify(error="Nearby places is not turned on."), 503
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        conn.row_factory = sqlite3.Row
        closed = trip_log.closed_years(conn)
        lock_year = locked_year(t, closed)
        settled = _settled(conn, t, closed)
    if lock_year:
        return jsonify(error=f"{lock_year} is closed for edits."), 409
    end = track_endpoints(t)
    if "end_latitude" not in end:
        return jsonify(error="This recording has no valid endpoint to look up."), 422
    latitude, longitude = end["end_latitude"], end["end_longitude"]
    if mode != "manual":
        if settled:
            return jsonify(error=SETTLED_LOOKUP), 409
        # An empty saved label means the address server has no map there. No
        # saved label means it hasn't answered yet, or its lookup failed.
        if GEOCODER.enabled and GEOCODER.cached(latitude, longitude) != "":
            return jsonify(error="The address lookup comes first."), 409
        if _known_places(t):
            return jsonify(error=KNOWN_PLACE), 409
    try:
        return jsonify(NEARBY.lookup(latitude, longitude, download=mode != "local"))
    except NearbyError as exc:
        return jsonify(error=str(exc)), 503


@app.route("/gpx/<ym>/<trip_id>")
def trip_gpx(ym, trip_id):
    gpx_path, _ = _safe_trip_paths(ym, trip_id)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
        removed = trip_log.removal(conn, trip_merges.canonical_key(conn, f"{ym}/{trip_id}"))
    # The track of a removed trip is the admin's to look at, nobody else's;
    # without this check the plain-file path below would still serve it.
    if removed and g.role != "admin":
        abort(404)
    t = resolved_trip(ym, trip_id, allow_original=True, include_removed=bool(removed))
    if t and t.get("parts"):
        try:
            raw = trip_merges.combined_gpx(DATA_ROOT, t["parts"])
        except (OSError, ValueError):
            abort(404, description="Merged track unavailable.")
        return send_file(io.BytesIO(raw), mimetype="application/gpx+xml", download_name=t["id"] + ".gpx")
    if not trip_merges.SAFE_PATH_OPEN:
        if not gpx_path.exists():
            abort(404)
        return send_file(gpx_path, mimetype="application/gpx+xml")
    try:
        source = trip_merges.open_checked_file(DATA_ROOT.resolve(), gpx_path)
    except (OSError, ValueError):
        abort(404)
    try:
        metadata = os.fstat(source.fileno())
        # Preserve send_file's path-based ETag, Last-Modified and range support
        # while streaming the already-open file through the WSGI file wrapper.
        etag = f"{metadata.st_mtime}-{metadata.st_size}-{adler32(os.fsencode(gpx_path))}"
        response = send_file(source, mimetype="application/gpx+xml", download_name=gpx_path.name,
                             last_modified=metadata.st_mtime, conditional=False, etag=etag,
                             max_age=app.get_send_file_max_age(str(gpx_path)))
        response.content_length = metadata.st_size
        return response.make_conditional(request.environ, accept_ranges=True,
                                         complete_length=metadata.st_size)
    except BaseException:
        source.close()
        raise


@app.route("/trip/<ym>/<trip_id>/annotate", methods=["POST"])
def annotate(ym, trip_id):
    year = selected_year()
    _, json_path = _safe_trip_paths(ym, trip_id)
    category = request.form.get("category", "").strip()
    if category not in CATEGORIES:
        category = ""
    note = request.form.get("purpose_note", "").strip()
    destination = request.form.get("destination", "").strip()
    for label, text in (("note", note), ("destination", destination)):
        problem = _annotation_text_problem(label, text)
        if problem:
            abort(400, description=problem)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN IMMEDIATE")
        key = f"{ym}/{trip_id}"
        canonical = trip_merges.canonical_key(conn, key)
        if canonical != key:
            abort(409, description="This part has been merged. Reopen the merged trip before editing.")
        _abort_if_removed(conn, key)
        _abort_if_key_in_closed_year(conn, key)
        merged = conn.execute("SELECT * FROM trip_merges WHERE trip_key=?", (key,)).fetchone()
        after = {"category": category, "purpose_note": note, "destination": destination}
        if merged:
            before = {field: merged[field] or "" for field in trip_merges.ANNOTATION_FIELDS}
        else:
            if not json_path.exists():
                abort(404)
            annotation = conn.execute("SELECT * FROM annotations WHERE trip_key=?", (key,)).fetchone()
            before = ({field: annotation[field] or "" for field in trip_merges.ANNOTATION_FIELDS}
                      if annotation else {field: "" for field in trip_merges.ANNOTATION_FIELDS})
        if before != after:
            stamp = trip_log.now_utc()
            if merged:
                conn.execute("""UPDATE trip_merges SET category=?, purpose_note=?, destination=?, updated_at=?
                                WHERE trip_key=?""",
                             (category, note, destination, stamp, key))
            else:
                conn.execute("""INSERT INTO annotations (trip_key, category, purpose_note, destination, updated_at)
                    VALUES (?, ?, ?, ?, ?) ON CONFLICT(trip_key) DO UPDATE SET
                    category=excluded.category, purpose_note=excluded.purpose_note,
                    destination=excluded.destination, updated_at=excluded.updated_at""",
                             (key, category, note, destination, stamp))
            trip_log.record(conn, key, "annotate", {"before": before, "after": after},
                            actor=g.user, actor_role=g.role)
    # Without a purpose the trip isn't finished, so stay on it.
    if request.form.get("next") and category:
        trips, _ = load_trips()
        with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn:
            conn.row_factory = sqlite3.Row
            unfinished = _unfinished_trips(conn, trips, year, trip_log.closed_years(conn))
        following = _next_unfinished(key, trips, unfinished)
        if following:
            return redirect(url_for("trip_view", ym=following["ym"], trip_id=following["id"], year=year or ""))
    return redirect(url_for("trip_view", ym=ym, trip_id=trip_id, year=year or ""))


def _abort_if_removed(conn, key):
    """409 for anything that would change a trip the admin removed from the log."""
    if trip_log.removal(conn, trip_merges.canonical_key(conn, key)):
        abort(409, description="This trip is removed from the log. The admin has to restore it first.")


def resolved_trip(ym, trip_id, allow_original=False, include_removed=False):
    key = f"{ym}/{trip_id}"
    # Read only this trip's own sources (or its merge's parts), not every
    # trip, and resolve the alias in the same DB snapshot as the read.
    with _trip_read(include_removed=include_removed, trip_key=key) as (conn, trips, _):
        key = trip_merges.canonical_key(conn, key)
    t = next((t for t in trips if t["trip_key"] == key or key in t.get("parts", [])), None)
    if t is None and not allow_original:
        abort(404)
    return t


@app.route("/trip/<ym>/<trip_id>/merge", methods=["POST"])
def merge_trip(ym, trip_id):
    year = selected_year()
    _safe_trip_paths(ym, trip_id)
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN IMMEDIATE")
        _abort_if_removed(conn, f"{ym}/{trip_id}")
        trips, unreadable, removed_trips = load_trips_for_merging(conn)
        current = next((t for t in trips if t["trip_key"] == f"{ym}/{trip_id}"), None)
        if current is None:
            abort(409, description="Trip changed or is unavailable. Reopen the trip list.")
        closed = trip_log.closed_years(conn)
        _abort_if_year_closed(closed, current)
        following, block_reason = trip_merges.next_trip(current, trips, unreadable, removed_trips)
        if block_reason:
            abort(409, description=block_reason)
        if following is None or request.form.get("next_trip") != following["trip_key"]:
            abort(409, description="Only the next trip from the same device within 15 minutes can be merged. Reopen this trip.")
        _abort_if_year_closed(closed, following)
        if not current["has_gpx"] or not following["has_gpx"]:
            abort(409, description="Both recordings are required to merge.")
        if trip_merges.annotated(current) and trip_merges.annotated(following):
            abort(409, description="Both trips have annotations. Clear one annotation before merging; original annotations are restored by Undo.")
        keys = current.get("parts", [current["trip_key"]]) + following.get("parts", [following["trip_key"]])
        try:
            stamp = trip_merges.fingerprint(DATA_ROOT, keys)
            summary = trip_merges.combined_summary(DATA_ROOT, keys)
            if trip_merges.fingerprint(DATA_ROOT, keys) != stamp:
                raise ValueError("Source changed")
        except (OSError, ValueError):
            abort(409, description="A recording is unavailable or changed. Reopen this trip.")
        key = f"{current['ym']}/merge-{secrets.token_hex(12)}"
        annotation = current if trip_merges.annotated(current) else following
        for old in (current, following):
            conn.execute("UPDATE trip_merge_aliases SET merge_key=? WHERE merge_key=?", (key, old["trip_key"]))
            if old.get("parts"):
                conn.execute("INSERT INTO trip_merge_aliases (alias_key, merge_key) VALUES (?, ?)",
                             (old["trip_key"], key))
            conn.execute("DELETE FROM trip_merge_parts WHERE merge_key=?", (old["trip_key"],))
            conn.execute("DELETE FROM trip_merges WHERE trip_key=?", (old["trip_key"],))
        # `stamp` is the source fingerprint apply_merges compares on every list
        # load; the time of the merge needs its own name or the row looks stale.
        merged_at = trip_log.now_utc()
        conn.execute("""INSERT INTO trip_merges
            (trip_key, summary, fingerprint, category, purpose_note, destination, updated_at)
            VALUES (?, ?, ?, ?, ?, ?, ?)""",
                     (key, json.dumps(summary), stamp, *(annotation.get(f, "") for f in trip_merges.ANNOTATION_FIELDS),
                      merged_at))
        conn.executemany("INSERT INTO trip_merge_parts (part_key, merge_key, position) VALUES (?, ?, ?)",
                         [(part, key, index) for index, part in enumerate(keys)])
        trip_log.record(conn, key, "merge", {
            "parts": keys,
            "merged_from": [current["trip_key"], following["trip_key"]],
            "annotation_from": annotation["trip_key"],
        }, actor=g.user, actor_role=g.role)
    ym, trip_id = key.split("/")
    return redirect(url_for("trip_view", ym=ym, trip_id=trip_id, year=year or ""))


def _undo_merge(conn, key, keys, *, damaged=False, unused=None):
    """Database-only undo; caller holds BEGIN IMMEDIATE and checks edit locks."""
    merged = conn.execute("SELECT * FROM trip_merges WHERE trip_key=?", (key,)).fetchone()
    dropped = {field: (merged[field] or "") if merged else ""
               for field in trip_merges.ANNOTATION_FIELDS}
    restored = {part: {field: "" for field in trip_merges.ANNOTATION_FIELDS} for part in keys}
    for row in conn.execute(
        f"SELECT * FROM annotations WHERE trip_key IN ({','.join('?' * len(keys))})", keys
    ):
        restored[row["trip_key"]] = {field: row[field] or "" for field in trip_merges.ANNOTATION_FIELDS}
    if damaged or unused is not None:
        details = {
            'parts': keys, 'saved_summary': trip_merges.saved_summary(merged),
            'saved_summary_raw': merged['summary'], 'dropped': dropped,
            'fingerprint': merged['fingerprint'],
            'original_annotations': restored,
        }
        if unused is not None:
            details.update(unused_name=True,
                           counted_part_keys=dict(zip(keys, [t['trip_key'] for t in unused['counted_parts']], strict=True)))
        trip_log.record(conn, key, 'discard_damaged_merge' if damaged else 'split', details,
                        actor=g.user, actor_role=g.role)
    else:
        trip_log.record(conn, key, "split", {"parts": keys, "dropped": dropped, "restored": restored},
                        actor=g.user, actor_role=g.role)
    conn.execute("DELETE FROM trip_merge_aliases WHERE merge_key=?", (key,))
    conn.execute("DELETE FROM trip_merge_parts WHERE merge_key=?", (key,))
    conn.execute("DELETE FROM trip_merges WHERE trip_key=?", (key,))


def _abort_if_saved_merge_closed(conn, key, keys):
    """Saved dates and old snapshots survive the loss of a folder address."""
    _abort_if_key_in_closed_year(conn, key)
    row = conn.execute('SELECT summary FROM trip_merges WHERE trip_key=?', (key,)).fetchone()
    saved_year = _trip_local_year(trip_merges.saved_summary(row))
    for year, record in trip_log.closed_years(conn).items():
        snapshot = record['snapshot'] or {}
        if saved_year is None or saved_year == year or {key, *keys} & set(snapshot.get('trip_keys', [])):
            abort(409, description=f'{year} is closed for edits. The admin can reopen it on the year review page.')


@app.route('/admin/damaged-merge/<ym>/<merge_id>/discard', methods=['POST'])
def discard_damaged_merge(ym, merge_id):
    _validate_trip_address(ym, merge_id)
    if request.form.get('confirm') != 'yes':
        abort(400, description='Confirm discarding this damaged merge. ' + DAMAGED_MERGE_DISCARD_EFFECT)
    key = f'{ym}/{merge_id}'
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute('BEGIN IMMEDIATE')
        # Exact saved key only: never follow month aliases or touch trip files.
        _, entries = _load_trips(conn, include_removed=True)
        damaged = next((t for t in entries if t['trip_key'] == key and t.get('damaged_merge')), None)
        if damaged is None:
            abort(409, description='This is no longer a damaged merge. Reopen the trip list.')
        _abort_if_removed(conn, key)
        _abort_if_saved_merge_closed(conn, key, damaged['parts'])
        _undo_merge(conn, key, damaged['parts'], damaged=True)
    return redirect(url_for('index'))


@app.route("/admin/unused-merge/<ym>/<merge_id>/undo", methods=["POST"])
def undo_unused_merge(ym, merge_id):
    _validate_trip_address(ym, merge_id)
    key = f"{ym}/{merge_id}"
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN IMMEDIATE")
        # Recheck the exact stored key. This route never follows a month alias
        # or constructs a file path from the merge address.
        trips, entries = _load_trips(conn, include_removed=True)
        unused = next((entry for entry in entries if entry["trip_key"] == key and entry.get("unused_merge")), None)
        if request.form.get('confirm') != 'yes':
            effect = ' ' + unused_merge_undo_effect(unused) if unused is not None else ''
            abort(400, description='Confirm removing this unused merge and its merged annotation.' + effect)
        if unused is None:
            abort(409, description="This saved merge is no longer under an unused month name. Reopen the trip list.")
        _abort_if_removed(conn, key)
        keys = unused["parts"]
        _abort_if_saved_merge_closed(conn, key, keys)
        _undo_merge(conn, key, keys, unused=unused)
    return redirect(url_for("index"))


@app.route("/trip/<ym>/<trip_id>/split", methods=["POST"])
def split_trip(ym, trip_id):
    year = selected_year()
    _safe_trip_paths(ym, trip_id)
    if request.form.get("confirm") != "yes":
        abort(400, description="Confirm restoring original annotations and removing the merged annotation.")
    key = f"{ym}/{trip_id}"
    with closing(sqlite3.connect(DB_PATH, timeout=30)) as conn, conn:
        conn.row_factory = sqlite3.Row
        conn.execute("BEGIN IMMEDIATE")
        _abort_if_removed(conn, key)
        keys = trip_merges.parts(conn, key)
        if not keys:
            abort(409, description="This merge no longer exists. Reopen the trip list.")
        trips, entries = _load_trips(conn, trip_key=key)
        if entries or not any(t['trip_key'] == key for t in trips):
            advice = ('Restore its files from backups or review the saved merge on the trip list.' if g.role == 'admin' else
                      'Ask the admin to restore its files from backups or review the saved merge on the trip list.')
            abort(409, description='This merge has missing or unreadable parts. ' + advice)
        _abort_if_key_in_closed_year(conn, key)
        _undo_merge(conn, key, keys)
    first_ym, first_id = keys[0].split("/")
    return redirect(url_for("trip_view", ym=first_ym, trip_id=first_id, year=year or ""))


# ---------------------------------------------------------------------
# Export
# ---------------------------------------------------------------------

EXPORT_COLUMNS = [
    ("date", fmt_trip_date),
    ("trip_id", lambda t: t.get("trip_id", t.get("id"))),
    ("device_id", lambda t: t.get("device_id", "")),
    ("distance_miles", lambda t: t.get("distance_miles") or 0),
    ("duration_minutes", lambda t: round(t["duration_seconds"] / 60, 1)
     if t.get("duration_seconds") is not None else ""),
    ("category", lambda t: t.get("category", "")),
    ("purpose_note", lambda t: t.get("purpose_note", "")),
    ("start_time", lambda t: fmt_local_iso(t.get("start_time"))),
    ("end_time", lambda t: fmt_local_iso(t.get("end_time"))),
    ("max_speed_mph", lambda t: t.get("max_speed_mph") or 0),
    ("avg_speed_mph", lambda t: t.get("avg_speed_mph") if t.get("avg_speed_mph") is not None else ""),
    ("gpx_file", lambda t: t.get("gpx_file", "")),
    ("destination", lambda t: t.get("destination", "")),
    ("start_latitude", lambda t: t.get("start_latitude", "")),
    ("start_longitude", lambda t: t.get("start_longitude", "")),
    ("end_latitude", lambda t: t.get("end_latitude", "")),
    ("end_longitude", lambda t: t.get("end_longitude", "")),
    ("timing_status", lambda t: t.get("timing_status") or "unknown"),
    ("timed_from", lambda t: fmt_local_iso(t.get("timed_from"))),
    ("recorded_until", lambda t: fmt_local_iso(t.get("recorded_until"))),
    ("year_basis", year_basis),
    ("last_edited_by", lambda t: t.get("last_edited_by", "")),
    ("last_edited_at", lambda t: t.get("last_edited_at", "")),
]


# Appended after every other column (after row_type in the CSV) so existing
# spreadsheets that read columns by position keep working.
LATE_COLUMN = "received_after_close"
TRIP_DISTANCE_COLUMN = "trip_distance_miles"


def track_endpoints(trip):
    """First/last recorded track coordinates, including legacy GPX files.

    Stream without constructing an XML tree, reject DTDs/entities, and ignore
    waypoints. Invalid or absent tracks yield blanks rather than invented
    coordinates. These are recorded endpoints, not reverse-geocoded places.
    """
    if trip.get("parts"):
        start_ym, start_id = trip["parts"][0].split("/")
        end_ym, end_id = trip["parts"][-1].split("/")
        first = track_endpoints({"ym": start_ym, "id": start_id})
        last = track_endpoints({"ym": end_ym, "id": end_id})
        return {**{k: v for k, v in first.items() if k.startswith("start_")},
                **{k: v for k, v in last.items() if k.startswith("end_")}}
    try:
        path = next(trip_merges.source_paths(DATA_ROOT, [f"{trip['ym']}/{trip['id']}"]))
    except ValueError:
        return {}
    parser = expat.ParserCreate(namespace_separator="}")
    stack = []
    first = last = None

    def start(name, attrs):
        nonlocal first, last
        stack.append(name.rsplit("}", 1)[-1])
        if stack == ["gpx", "trk", "trkseg", "trkpt"]:
            lat, lon = float(attrs["lat"]), float(attrs["lon"])
            if not (math.isfinite(lat) and math.isfinite(lon)
                    and -90 <= lat <= 90 and -180 <= lon <= 180):
                raise ValueError("Invalid track coordinates")
            if first is None:
                first = (lat, lon)
            last = (lat, lon)

    def reject_doctype(*args):
        raise ValueError("GPX document types are not supported")

    parser.StartElementHandler = start
    parser.EndElementHandler = lambda name: stack.pop()
    parser.StartDoctypeDeclHandler = reject_doctype
    try:
        with trip_merges.open_checked_file(DATA_ROOT.resolve(), path) as source:
            parser.ParseFile(source)
    except (OSError, expat.ExpatError, ValueError, KeyError):
        return {}
    if first is None:
        return {}
    return dict(zip(
        ("start_latitude", "start_longitude", "end_latitude", "end_longitude"),
        (*first, *last),
        strict=True,
    ))


def _csv_safe(value):
    """Neutralize spreadsheet formula injection in CSV text cells.

    Spreadsheet readers can interpret cells starting with = + - @ or
    control characters as formulas. Notes are user-entered free text and this
    export is the IRS artifact, so prefix risky cells with a quote. Only
    strings are touched, so negative numbers stay numbers. XLSX has its own
    guard in _xlsx_literal_text().
    """
    if isinstance(value, str) and value[:1] in ("=", "+", "-", "@", "\t", "\r", "\n"):
        return "'" + value
    return value


def _xlsx_clean(values):
    """Make a row of export values safe for a workbook.

    Control characters XML can't hold are dropped (openpyxl raises on most
    and writes an unreadable file for U+FFFE), and a value longer than one
    cell holds is cut with a visible marker instead of silently. Both only
    affect values that predate the save-time checks or came from an upload.
    """
    cleaned = []
    for value in values:
        if isinstance(value, str):
            value = XML_ILLEGAL_RE.sub("", value)
            if len(value) > XLSX_CELL_MAX_CHARS:
                marker = (f" [TRUNCATED: {len(value)} characters; an Excel cell holds "
                          f"{XLSX_CELL_MAX_CHARS}. The full text is in the viewer and the CSV.]")
                value = value[:XLSX_CELL_MAX_CHARS - len(marker)] + marker
        cleaned.append(value)
    return cleaned


def _xlsx_literal_text(row):
    """Force every string cell in an openpyxl row to be stored as text.

    openpyxl turns any string starting with "=" into a live formula, so a
    note like "=-Client visit" exported as #NAME?. No export column is ever
    a formula, so mark them all as plain strings. Unlike the CSV guard this
    adds no quote: the cell shows exactly what was typed.
    """
    for cell in row:
        if isinstance(cell.value, str):
            cell.data_type = "s"


UNREADABLE_COLUMNS = (
    "trip_id", "gpx_file", "category", "purpose_note", "destination",
    "last_edited_by", "last_edited_at", "distance_miles",
)


def _unreadable_values(t):
    """Export fields for a trip whose files can't be read (summary or refused link).

    Just what identifies it and what was typed for it. Its miles are
    unknown, so they stay blank rather than reading as zero.
    """
    if t.get('merge_history'):
        values = dict.fromkeys(UNREADABLE_COLUMNS, '')
        values.update(trip_id=t['trip_key'], purpose_note=merge_history_message(t))
        return values
    if t.get("folder"):
        values = dict.fromkeys(UNREADABLE_COLUMNS, "")
        values["trip_id"] = t["trip_key"]
        values["purpose_note"] = folder_message(t, g.role)
        if t.get("unused_merge"):
            values["category"] = t.get("category", "")
        return values
    return {
        "trip_id": t.get("trip_id") or t["id"],
        "gpx_file": t.get("gpx_file") or (f"{t['id']}.gpx" if t["has_gpx"] else ""),
        "category": t["category"],
        "purpose_note": ((t['purpose_note'] + ' ' if t['purpose_note'] else '') + folder_message(t, g.role)
                         if t.get('damaged_merge') else t['purpose_note']),
        "destination": t["destination"],
        "last_edited_by": t.get("last_edited_by", ""),
        "last_edited_at": t.get("last_edited_at", ""),
        "distance_miles": "",
    }


@app.route("/export.csv")
def export_csv():
    trips, unreadable, year, _ = selected_trips(include_history=True, include_merge_history=True)
    buf = io.StringIO()
    writer = csv.writer(buf)
    writer.writerow([name for name, _ in EXPORT_COLUMNS] + ["row_type", LATE_COLUMN, TRIP_DISTANCE_COLUMN])
    for t in trips:
        t = {**t, **track_endpoints(t)}
        writer.writerow([_csv_safe(fn(t)) for _, fn in EXPORT_COLUMNS]
                        + ["trip", t["received_after_close"], t.get("trip_distance_miles", "")])
    for t in unreadable:
        values = _unreadable_values(t)
        writer.writerow(
            [_csv_safe(values.get(name, "")) for name, _ in EXPORT_COLUMNS] + [_folder_row_type(t) if t.get("folder") else "unreadable", "", ""]
        )
    for category, miles in mileage_totals(trips).items():
        # Keep the CSV rectangular and mark totals explicitly, so consumers
        # can select row_type=trip without double-counting summary rows.
        values = {"category": category, "distance_miles": miles}
        writer.writerow([values.get(name, "") for name, _ in EXPORT_COLUMNS] + ["total", "", ""])
    data = buf.getvalue().encode("utf-8")
    return send_file(
        io.BytesIO(data),
        mimetype="text/csv",
        as_attachment=True,
        download_name=f"mileage-{year}.csv" if year else "mileage.csv",
    )


@app.route("/export.xlsx")
def export_xlsx():
    trips, unreadable, year, _ = selected_trips(include_history=True, include_merge_history=True)
    wb = Workbook()
    ws = wb.active
    ws.title = "Mileage"
    ws.append([name for name, _ in EXPORT_COLUMNS] + [LATE_COLUMN, TRIP_DISTANCE_COLUMN])
    for t in trips:
        t = {**t, **track_endpoints(t)}
        ws.append(_xlsx_clean([fn(t) for _, fn in EXPORT_COLUMNS]
                              + [t["received_after_close"], t.get("trip_distance_miles", "")]))
        _xlsx_literal_text(ws[ws.max_row])
    totals = wb.create_sheet("Totals")
    totals.append(["year", "timezone", "category", "distance_miles"])
    for category, miles in mileage_totals(trips).items():
        totals.append(_xlsx_clean([year or "All years", DISPLAY_TZ_NAME, category, miles]))
        _xlsx_literal_text(totals[totals.max_row])
    if unreadable:
        # A sheet of their own: Mileage has no row_type column, so a row
        # with blank miles there would pass for a real trip.
        sheet = wb.create_sheet("Unreadable trips")
        sheet.append(list(UNREADABLE_COLUMNS))
        for t in unreadable:
            values = _unreadable_values(t)
            if t.get('merge_history'):
                values['trip_id'] += (' (unused-name merge undone)' if t['parsed_details'].get('unused_name')
                                      else ' (damaged merge discarded)')
            if t.get("folder"):
                suffix = {
                    "duplicate": " (extra link, trips counted elsewhere)",
                    "ingest_refused": " (link blocks new uploads; existing trips counted)",
                    "saved_keys": " (conflicting saved data; trips counted)",
                    "unused_merge": " (saved merge under unused month name)",
                    "not_folder": " (notice: month name is a file; new uploads refused)",
                    "link_not_folder": " (notice: month link is not a folder; new uploads refused)",
                    "unwritable": " (notice: folder not writable; existing trips counted)",
                }.get(t["folder_reason"], " (whole month folder)")
                if t.get('moved_saved'):
                    suffix = " (saved data under an old month name no longer applied)"
                values["trip_id"] += suffix
            sheet.append(_xlsx_clean([values[name] for name in UNREADABLE_COLUMNS]))
            _xlsx_literal_text(sheet[sheet.max_row])
    buf = io.BytesIO()
    wb.save(buf)
    buf.seek(0)
    return send_file(
        buf,
        mimetype="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
        as_attachment=True,
        download_name=f"mileage-{year}.xlsx" if year else "mileage.xlsx",
    )


init_db()
DIAGNOSTICS_SETTINGS.mirror()


if __name__ == "__main__":
    app.run(host="0.0.0.0", port=8091, debug=False)
