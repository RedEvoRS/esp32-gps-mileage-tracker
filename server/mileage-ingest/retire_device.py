"""Retire or unretire a diagnostics device ID; run inside the ingest image."""

import argparse
import os
import sys
from pathlib import Path

from common.diagnostics import load_catalog, validate_device_id
from diag_store import DiagnosticsStore


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    retire = sub.add_parser("retire", help="Retire a device ID until it contacts the server again")
    retire.add_argument("device_id")
    unretire = sub.add_parser("unretire", help="Return a retired device ID to active monitoring")
    unretire.add_argument("device_id")
    sub.add_parser("list", help="List currently retired device IDs")
    args = parser.parse_args(argv)
    try:
        store = DiagnosticsStore(Path(os.environ.get("INGEST_DATA_ROOT", "/data")), load_catalog())
        if args.command == "list":
            rows = store.list_retired_devices()
            if not rows:
                print("No retired devices.")
            else:
                for row in rows:
                    print(f"{row['device_id']}\tlast_contact={row['last_contact_at']}\tretired_at={row['retired_at']}")
        elif args.command == "retire":
            device = validate_device_id(args.device_id)
            row = store.retire_device(device)
            print(f"Retired {device} (last contact {row['last_contact_at']}); "
                  "any new contact makes it active again.")
        else:
            device = validate_device_id(args.device_id)
            store.unretire_device(device)
            print(f"Unretired {device}.")
    except ValueError as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    sys.stdout.reconfigure(newline="\n")
    main()
