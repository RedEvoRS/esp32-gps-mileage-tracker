"""Client for the optional private mileage-places service."""

import json
import os
from urllib.error import URLError
from urllib.request import ProxyHandler, Request, build_opener

SOURCES = {"amazon": "Amazon", "microsoft": "Microsoft"}


class NearbyError(Exception):
    """A fixed message suitable for display."""


class Nearby:
    # A private name on the Compose network. The service publishes no port.
    URL = "http://mileage-places:8080/nearby"
    # It answers at once and downloads in the background, so this is short.
    TIMEOUT = 10
    MAX_RESPONSE = 65536

    def __init__(self, env=os.environ):
        self.source = (env.get("NEARBY_PLACES") or "none").strip()
        if self.source not in ("none", *SOURCES):
            raise RuntimeError("NEARBY_PLACES must be none, amazon or microsoft.")

    @property
    def enabled(self):
        return self.source != "none"

    @property
    def source_name(self):
        return SOURCES.get(self.source, "")

    def lookup(self, latitude, longitude, *, download):
        body = json.dumps({"host": self.source, "latitude": latitude, "longitude": longitude,
                           "download": download}).encode()
        request = Request(self.URL, data=body, headers={"Content-Type": "application/json"})
        try:
            with build_opener(ProxyHandler({})).open(request, timeout=self.TIMEOUT) as response:
                data = json.loads(response.read(self.MAX_RESPONSE + 1))
            if data["state"] not in ("ready", "missing", "downloading", "failed"):
                raise ValueError("state")
            return data
        except (OSError, URLError, ValueError, KeyError, TypeError):
            raise NearbyError("The nearby places service isn't answering. Try again later.") from None
