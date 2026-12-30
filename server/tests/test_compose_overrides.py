"""Compose defaults stay unchanged for production while test stacks override names/ports."""

import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


SERVER = Path(__file__).resolve().parents[1]
COMPOSE = SERVER / "docker-compose.yml"
ENV_EXAMPLE = SERVER / ".env.example"


def interpolate(text, env):
    """Evaluate Docker Compose ${VAR:-default} and ${VAR} expressions (including nested)."""
    def find_close(s, start):
        depth = 0
        for i in range(start, len(s)):
            if s[i:i + 2] == "${":
                depth += 1
            elif s[i] == "}":
                depth -= 1
                if depth == 0:
                    return i
        raise AssertionError(f"Unclosed variable reference in {s!r}")

    out = []
    i = 0
    while i < len(text):
        if text[i:i + 2] == "${":
            end = find_close(text, i)
            expr = text[i + 2:end]
            if ":-" in expr:
                name, default = expr.split(":-", 1)
                value = env.get(name, "")
                out.append(value if value else interpolate(default, env))
            else:
                out.append(env.get(expr, ""))
            i = end + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def parse_top_sections(text):
    """Split top-level YAML blocks by column-0 keys (ignoring comments/blank lines)."""
    sections = {}
    current = None
    for line in text.splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        if not line[0].isspace() and line.endswith(":"):
            current = line[:-1]
            sections[current] = []
        elif current is not None:
            sections[current].append(line)
    return sections


def parse_services(service_lines):
    """Extract each service's indented lines from the services: section."""
    services = {}
    current = None
    for line in service_lines:
        if re.match(r"^  [a-z0-9_-]+:$", line):
            current = line.strip()[:-1]
            services[current] = []
        elif current is not None:
            services[current].append(line)
    return services


def unquote(value):
    value = value.strip()
    if len(value) >= 2 and value[0] == value[-1] and value[0] in ('"', "'"):
        return value[1:-1]
    return value


def extract_ports(lines, env):
    """Extract short-form and long-form port mappings from a service block."""
    ports = []
    in_ports = False
    long_item = None
    for line in lines:
        if re.match(r"^    [a-z_]+:", line):
            if long_item is not None:
                ports.append(long_item)
                long_item = None
            in_ports = line.strip() == "ports:"
            continue
        if not in_ports:
            continue
        stripped = line.strip()
        if stripped.startswith("- "):
            if long_item is not None:
                ports.append(long_item)
                long_item = None
            rest = stripped[2:].strip()
            if ":" in rest and not rest.startswith(('"', "'")):
                key, value = rest.split(":", 1)
                long_item = {key.strip(): interpolate(unquote(value), env)}
            else:
                ports.append(interpolate(unquote(rest), env))
        elif long_item is not None and ":" in stripped:
            key, value = stripped.split(":", 1)
            long_item[key.strip()] = interpolate(unquote(value), env)
    if long_item is not None:
        ports.append(long_item)
    return ports


def extract_scalar(lines, key, env):
    prefix = f"    {key}:"
    for line in lines:
        if line.startswith(prefix):
            return interpolate(unquote(line[len(prefix):]), env)
    return None


class ComposeOverrideTests(unittest.TestCase):
    def setUp(self):
        self.text = COMPOSE.read_text(encoding="utf-8")
        self.sections = parse_top_sections(self.text)
        self.services = parse_services(self.sections["services"])

    def test_production_defaults_unchanged_when_unset_or_empty(self):
        self.assertEqual(set(self.services),
                         {"mileage-ingest", "mileage-viewer", "mileage-monitor", "mileage-places", "ntfy"})
        for env in ({}, {
            "INGEST_CONTAINER_NAME": "", "VIEWER_CONTAINER_NAME": "",
            "INGEST_PORT": "", "VIEWER_PORT": "",
            "MONITOR_PORT": "", "NTFY_PORT": "",
            "BIND_ADDR": "", "VIEWER_BIND_ADDR": "",
        }):
            with self.subTest(env=bool(env)):
                self.assertEqual(extract_scalar(self.services["mileage-ingest"], "container_name", env),
                                 "mileage-ingest")
                self.assertEqual(extract_ports(self.services["mileage-ingest"], env),
                                 ["0.0.0.0:8090:8090"])
                self.assertEqual(extract_scalar(self.services["mileage-viewer"], "container_name", env),
                                 "mileage-viewer")
                self.assertEqual(extract_ports(self.services["mileage-viewer"], env),
                                 [{"target": "8091", "published": "8091", "host_ip": "0.0.0.0"}])
                self.assertIsNone(extract_scalar(self.services["mileage-monitor"], "container_name", env))
                self.assertEqual(extract_ports(self.services["mileage-monitor"], env),
                                 ["0.0.0.0:8093:8093"])
                self.assertIsNone(extract_scalar(self.services["ntfy"], "container_name", env))
                self.assertEqual(extract_ports(self.services["ntfy"], env),
                                 ["0.0.0.0:8092:80"])

    def test_overrides_resolve_to_different_names_and_host_ports(self):
        env = {
            "BIND_ADDR": "192.0.2.10",
            "INGEST_CONTAINER_NAME": "mileage-ingest-test",
            "VIEWER_CONTAINER_NAME": "mileage-viewer-test",
            "INGEST_PORT": "8094",
            "VIEWER_PORT": "8095",
            "MONITOR_PORT": "8097",
            "NTFY_PORT": "8096",
        }
        ingest_name = extract_scalar(self.services["mileage-ingest"], "container_name", env)
        viewer_name = extract_scalar(self.services["mileage-viewer"], "container_name", env)
        self.assertEqual(ingest_name, "mileage-ingest-test")
        self.assertEqual(viewer_name, "mileage-viewer-test")
        self.assertNotEqual(ingest_name, "mileage-ingest")
        self.assertNotEqual(viewer_name, "mileage-viewer")
        self.assertNotEqual(ingest_name, viewer_name)

        # Host ports change; container-internal ports and healthchecks stay fixed.
        self.assertEqual(extract_ports(self.services["mileage-ingest"], env),
                         ["192.0.2.10:8094:8090"])
        self.assertEqual(extract_ports(self.services["mileage-viewer"], env),
                         [{"target": "8091", "published": "8095", "host_ip": "192.0.2.10"}])
        self.assertEqual(extract_ports(self.services["mileage-monitor"], env),
                         ["192.0.2.10:8097:8093"])
        self.assertEqual(extract_ports(self.services["ntfy"], env),
                         ["192.0.2.10:8096:80"])
        self.assertIn("http://localhost:8090/health", "\n".join(self.services["mileage-ingest"]))
        self.assertIn("http://localhost:8091/health", "\n".join(self.services["mileage-viewer"]))

    def test_volumes_and_networks_are_project_scoped(self):
        volume_lines = self.sections["volumes"]
        volume_names = [line.strip()[:-1] for line in volume_lines if re.match(r"^  [a-z0-9_-]+:$", line)]
        self.assertEqual(set(volume_names), {"ingest-settings", "viewer-db", "places-cache", "monitor-state", "ntfy-state"})
        self.assertFalse(any(re.match(r"^\s+name:", line) for line in volume_lines),
                         "Named volumes must stay project-scoped without a fixed name:")
        self.assertNotIn("networks", self.sections)
        # Default stack runs ingest + viewer only; the optional services stay profile-gated.
        self.assertIsNone(extract_scalar(self.services["mileage-ingest"], "profiles", {}))
        self.assertIsNone(extract_scalar(self.services["mileage-viewer"], "profiles", {}))
        self.assertEqual(extract_scalar(self.services["mileage-monitor"], "profiles", {}), '["monitor"]')
        self.assertEqual(extract_scalar(self.services["ntfy"], "profiles", {}), '["ntfy"]')
        self.assertEqual(extract_scalar(self.services["mileage-places"], "profiles", {}), '["places"]')

    def test_nearby_places_is_private_and_off_by_default(self):
        places = "\n".join(self.services["mileage-places"])
        for forbidden in ("ports:", "env_file", "./data", "viewer-db", "container_name"):
            self.assertNotIn(forbidden, places)
        for service in ("mileage-places", "mileage-viewer"):
            self.assertIn("NEARBY_PLACES=${NEARBY_PLACES:-none}", "\n".join(self.services[service]))

    def test_env_example_documents_commented_override_keys(self):
        example = ENV_EXAMPLE.read_text(encoding="utf-8")
        for key, default in (
            ("INGEST_CONTAINER_NAME", "mileage-ingest"),
            ("VIEWER_CONTAINER_NAME", "mileage-viewer"),
            ("INGEST_PORT", "8090"),
            ("VIEWER_PORT", "8091"),
            ("MONITOR_PORT", "8093"),
            ("NTFY_PORT", "8092"),
        ):
            self.assertIn(f"# {key}={default}", example)

    @unittest.skipUnless(shutil.which("docker"), "Docker Compose is required")
    def test_docker_compose_config_defaults_and_overrides(self):
        if subprocess.run(["docker", "compose", "version"], capture_output=True).returncode:
            self.skipTest("Docker Compose is required")
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            for source, target in (("docker-compose.yml", "docker-compose.yml"),
                                   ("viewer.env.example", "viewer.env"),
                                   ("monitor.env.example", "monitor.env.example")):
                shutil.copyfile(SERVER / source, root / target)
            base_env = {k: v for k, v in os.environ.items() if k not in {
                "INGEST_CONTAINER_NAME", "VIEWER_CONTAINER_NAME",
                "INGEST_PORT", "VIEWER_PORT", "MONITOR_PORT", "NTFY_PORT",
                "BIND_ADDR", "VIEWER_BIND_ADDR",
            }}
            base_env.update(INGEST_AUTH_TOKEN="synthetic-token", DISPLAY_TZ="UTC",
                            MONITOR_ENV_FILE="./monitor.env.example")

            (root / ".env").write_text("", encoding="utf-8")
            default_cfg = json.loads(subprocess.run(
                ["docker", "compose", "config", "--format", "json"],
                cwd=root, env=base_env, capture_output=True, text=True, check=True).stdout)
            self.assertEqual(set(default_cfg["services"]), {"mileage-ingest", "mileage-viewer"})
            self.assertEqual(default_cfg["services"]["mileage-ingest"]["container_name"], "mileage-ingest")
            self.assertEqual(default_cfg["services"]["mileage-viewer"]["container_name"], "mileage-viewer")
            self.assertEqual(default_cfg["services"]["mileage-ingest"]["ports"][0]["published"], "8090")
            self.assertEqual(default_cfg["services"]["mileage-ingest"]["ports"][0]["target"], 8090)
            self.assertEqual(default_cfg["services"]["mileage-viewer"]["ports"][0]["published"], "8091")
            self.assertEqual(default_cfg["services"]["mileage-viewer"]["ports"][0]["target"], 8091)

            (root / ".env").write_text(
                "INGEST_CONTAINER_NAME=mileage-ingest-test\n"
                "VIEWER_CONTAINER_NAME=mileage-viewer-test\n"
                "INGEST_PORT=8094\n"
                "VIEWER_PORT=8095\n"
                "MONITOR_PORT=8097\n"
                "NTFY_PORT=8096\n",
                encoding="utf-8",
            )
            test_cfg = json.loads(subprocess.run(
                ["docker", "compose", "--profile", "monitor", "--profile", "ntfy", "config", "--format", "json"],
                cwd=root, env=base_env, capture_output=True, text=True, check=True).stdout)
            self.assertEqual(test_cfg["services"]["mileage-ingest"]["container_name"], "mileage-ingest-test")
            self.assertEqual(test_cfg["services"]["mileage-viewer"]["container_name"], "mileage-viewer-test")
            self.assertEqual(test_cfg["services"]["mileage-ingest"]["ports"][0]["published"], "8094")
            self.assertEqual(test_cfg["services"]["mileage-ingest"]["ports"][0]["target"], 8090)
            self.assertEqual(test_cfg["services"]["mileage-viewer"]["ports"][0]["published"], "8095")
            self.assertEqual(test_cfg["services"]["mileage-viewer"]["ports"][0]["target"], 8091)
            self.assertEqual(test_cfg["services"]["mileage-monitor"]["ports"][0]["published"], "8097")
            self.assertEqual(test_cfg["services"]["mileage-monitor"]["ports"][0]["target"], 8093)
            self.assertEqual(test_cfg["services"]["ntfy"]["ports"][0]["published"], "8096")
            self.assertEqual(test_cfg["services"]["ntfy"]["ports"][0]["target"], 80)


if __name__ == "__main__":
    unittest.main()
