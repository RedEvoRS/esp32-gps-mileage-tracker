"""Framework-independent diagnostics catalog and protocol v1 validation."""

from datetime import datetime

from .catalog import CatalogError, load_catalog, validate_catalog
from .protocol import ProtocolError, parse_request, validate_device_id, validate_request


def _utc_timestamp(value):
    if not isinstance(value, str):
        raise ValueError("invalid diagnostics timestamp")
    stamp = datetime.fromisoformat(value)
    if stamp.utcoffset() is None or stamp.utcoffset().total_seconds() != 0:
        raise ValueError("invalid diagnostics timestamp")
    return stamp


def read_retired_devices(db):
    """Read the additive retired_devices table, or {} when absent (older DBs)."""
    exists = db.execute(
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name='retired_devices'"
    ).fetchone()
    if not exists:
        return {}
    return {
        row[0]: {"last_contact_at": row[1], "retired_at": row[2]}
        for row in db.execute(
            "SELECT device_id, last_contact_at, retired_at FROM retired_devices"
        )
    }


def is_device_retired(last_contact_at, retired_contact_at):
    """True only while a retirement record exists and contact is no newer."""
    if retired_contact_at is None or last_contact_at is None:
        return False
    if isinstance(retired_contact_at, dict):
        retired_contact_at = retired_contact_at.get("last_contact_at")
        if retired_contact_at is None:
            return False
    return _utc_timestamp(last_contact_at) <= _utc_timestamp(retired_contact_at)


__all__ = [
    "CatalogError", "ProtocolError", "load_catalog", "validate_catalog",
    "parse_request", "validate_device_id", "validate_request",
    "read_retired_devices", "is_device_retired",
]
