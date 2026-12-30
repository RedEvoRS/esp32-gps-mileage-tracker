"""Nearby places installer paths, using temporary files and a fake Docker Compose."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SERVER = Path(__file__).resolve().parents[1]
HARNESS = r'''
source <(sed '$d' "$INSTALL")
SCRIPT_DIR=$SERVER
cd "$WORK"
trap settings_stop EXIT
MODE=${TEST_MODE:-install}
sleep() { SECONDS=$((SECONDS + 100)); }
service_state() { printf '%s' "${TEST_STATE:-missing}"; }
compose() {
    printf 'COMPOSE %s\n' "$*" >> calls
    case "$*" in
        *"exec -T mileage-viewer"*) return "${TEST_VIEWER_STATUS:-0}" ;;
        *"exec -T mileage-places"*) return "${TEST_HOST_STATUS:-0}" ;;
        *" up "*) return "${TEST_UP_STATUS:-0}" ;;
    esac
}
for step in $TEST_STEPS; do "$step"; done
printf 'FAILURES=%s\n' "$FAILURES"
'''


@unittest.skipIf(os.name == "nt" or shutil.which("bash") is None, "needs a POSIX shell")
class InstallerNearbyTests(unittest.TestCase):
    def run_steps(self, steps="setup_nearby", initial="", answers=None, **env_extra):
        """The result, .env afterwards and the Compose commands that ran."""
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / ".env"
            path.write_text("KEEP=unchanged\n" + initial)
            path.chmod(0o600)
            env = {k: v for k, v in os.environ.items() if not k.startswith("INSTALL_")}
            env.update(INSTALL=str(SERVER / "install.sh"), SERVER=str(SERVER), WORK=root, TEST_STEPS=steps, **env_extra)
            options = dict(env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
            if answers is None:
                result = subprocess.run(["bash", "-c", HARNESS], stdin=subprocess.DEVNULL, **options)
            else:
                import pty
                master, slave = pty.openpty()
                try:
                    os.write(master, answers.encode())
                    result = subprocess.run(["bash", "-c", HARNESS], stdin=slave, **options)
                finally:
                    os.close(master)
                    os.close(slave)
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            text = path.read_text()
            self.assertIn("KEEP=unchanged\n", text)
            calls = Path(root) / "calls"
            return result, text, calls.read_text() if calls.exists() else ""

    def test_off_unless_chosen(self):
        for name, answers in (("unattended", None), ("answered no", "n\n"), ("just Enter", "\n")):
            with self.subTest(name):
                result, text, _ = self.run_steps(answers=answers)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertNotIn("NEARBY_PLACES=amazon", text)
                self.assertNotIn("NEARBY_PLACES=microsoft", text)

    def test_explains_before_asking_and_offers_both_hosts(self):
        for answers, expected in (("y\namazon\n", "amazon"), ("y\n\n", "amazon"), ("y\nMicrosoft\n", "microsoft"),
                                  ("y\ngoogle\nmicrosoft\n", "microsoft")):
            with self.subTest(answers=answers):
                result, text, _ = self.run_steps(answers=answers)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn(f"NEARBY_PLACES={expected}\n", text)
                said = " ".join(result.stdout.split())
                for part in ("Optional.", "never sent", "internet address", "Only the one you pick is used",
                             "Saved trips are never looked up automatically"):
                    self.assertIn(part, said)

    def test_presets_and_reruns(self):
        result, text, _ = self.run_steps(INSTALL_NEARBY_PLACES="microsoft")
        self.assertIn("NEARBY_PLACES=microsoft\n", text)
        for name, options in (("unattended rerun", {}), ("keep", {"answers": "\n"})):
            with self.subTest(name):
                result, text, _ = self.run_steps(initial="NEARBY_PLACES=microsoft\n", **options)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("NEARBY_PLACES=microsoft\n", text)
        result, text, _ = self.run_steps(initial="NEARBY_PLACES=microsoft\n", INSTALL_NEARBY_PLACES="none")
        self.assertIn("NEARBY_PLACES=none\n", text)
        result, text, _ = self.run_steps(initial="NEARBY_PLACES=amazon\n", answers="y\nn\n")
        self.assertIn("NEARBY_PLACES=none\n", text)
        for bad in ("yes", "Amazon", "https://example.com", ""):
            with self.subTest(bad=bad):
                result, text, _ = self.run_steps(INSTALL_NEARBY_PLACES=bad)
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn("NEARBY_PLACES", text)

    def test_a_bad_saved_setting_is_named(self):
        result, _, _ = self.run_steps(initial="NEARBY_PLACES=google\n")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("must be none, amazon or microsoft", result.stdout)
        result, text, _ = self.run_steps(initial="NEARBY_PLACES=google\n", TEST_MODE="check")
        self.assertIn("FAILURES=1", result.stdout)
        self.assertIn("NEARBY_PLACES=google\n", text)

    def test_the_service_follows_the_setting(self):
        result, _, calls = self.run_steps("apply_nearby", "NEARBY_PLACES=amazon\n")
        self.assertEqual(calls, "COMPOSE --profile places up -d --build --no-deps mileage-places\n")
        result, _, calls = self.run_steps("apply_nearby", "NEARBY_PLACES=none\n", TEST_STATE="running")
        self.assertEqual(calls, "COMPOSE --profile places rm -s -f mileage-places\n")
        for initial in ("", "NEARBY_PLACES=\n", "NEARBY_PLACES=none\n"):
            with self.subTest(initial=initial):
                result, _, calls = self.run_steps("apply_nearby check_nearby", initial)
                self.assertEqual(calls, "")
                self.assertIn("FAILURES=0", result.stdout)
        result, _, _ = self.run_steps("apply_nearby", "NEARBY_PLACES=amazon\n", TEST_UP_STATUS="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("INSTALL_NEARBY_PLACES=none", result.stdout)

    def test_checks(self):
        amazon = "NEARBY_PLACES='amazon'\n"
        for mode in ("install", "check"):
            with self.subTest(mode=mode):
                result, _, _ = self.run_steps("check_nearby", amazon, TEST_MODE=mode)
                self.assertIn("can use nearby places (Amazon)", result.stdout)
                self.assertIn("FAILURES=0", result.stdout)
                for status in ("1", "3"):
                    result, _, _ = self.run_steps("check_nearby", amazon, TEST_MODE=mode, TEST_VIEWER_STATUS=status)
                    self.assertIn("The viewer can't use nearby places", result.stdout)
                    # An install stops at a problem; a check counts it and goes on.
                    self.assertIn("Install stopped" if mode == "install" else "FAILURES=1", result.stdout)
                # No internet is worth a warning; the rest works without it.
                result, _, _ = self.run_steps("check_nearby", amazon, TEST_MODE=mode, TEST_HOST_STATUS="1")
                self.assertIn("can't read the map list", result.stdout)
                self.assertIn("FAILURES=0", result.stdout)
        result, _, _ = self.run_steps("check_nearby", "", TEST_MODE="check", TEST_STATE="running")
        self.assertIn("still running", result.stdout)
        self.assertIn("FAILURES=0", result.stdout)


if __name__ == "__main__":
    unittest.main()
