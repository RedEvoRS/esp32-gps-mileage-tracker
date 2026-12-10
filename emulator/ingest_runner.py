#!/usr/bin/env python3
"""Run the real server/mileage-ingest Flask app on 127.0.0.1 for the emulator."""

import os
import sys
from pathlib import Path

from werkzeug.serving import make_server


def main() -> int:
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    repo_root = Path(__file__).resolve().parent.parent
    ingest_dir = repo_root / "server" / "mileage-ingest"
    server_dir = repo_root / "server"
    for p in (str(ingest_dir), str(server_dir)):
        if p not in sys.path:
            sys.path.insert(0, p)

    import app as ingest_app  # noqa: E402

    srv = make_server("127.0.0.1", port, ingest_app.app, threaded=True)
    actual_port = srv.server_port
    print(f"INGEST_READY {actual_port}", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
    return 0


if __name__ == "__main__":
    os.environ.setdefault("DISPLAY_TZ", "UTC")
    sys.exit(main())
