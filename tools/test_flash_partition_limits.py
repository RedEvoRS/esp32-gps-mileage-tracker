"""Keep standalone flash safety fences in sync with the sketch partition table."""

import csv
import hashlib
from pathlib import Path
import re
import struct
import unittest


ROOT = Path(__file__).resolve().parents[1]
# ESP-IDF's ESP32-S3 defaults: the ROM loads the second-stage bootloader from
# 0x0, and CONFIG_PARTITION_TABLE_OFFSET places the one-sector (4 KiB)
# partition table at 0x8000. These are platform defaults, not entries in
# partitions.csv.
# https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32s3/api-guides/partition-tables.html
BOOTLOADER_OFFSET = 0x0
PARTITION_TABLE_OFFSET = 0x8000
PARTITION_TABLE_SIZE = 0x1000


def csv_partitions():
    # These names are ESP-IDF CSV aliases. New aliases or flags must be mapped
    # explicitly so a layout change cannot silently pass this check.
    types = {"app": 0, "data": 1}
    subtypes = {0: {"factory": 0}, 1: {"ota": 0, "nvs": 2, "coredump": 3, "spiffs": 0x82}}

    def number(value):
        suffix = value[-1:].upper()
        return int(value[:-1], 0) * {"K": 1024, "M": 1024**2}[suffix] if suffix in ("K", "M") else int(value, 0)

    with (ROOT / "firmware/04_trip_logger/partitions.csv").open(encoding="utf-8") as source:
        rows = csv.reader(line for line in source if line.strip() and not line.lstrip().startswith("#"))
        for row in rows:
            name, kind, subtype, offset, size, *flags = (cell.strip() for cell in row)
            ptype = types[kind]
            if any(flags):
                raise AssertionError("Update the supported table for changed partition flags.")
            yield name, ptype, subtypes[ptype][subtype], number(offset), number(size)


def partition_regions():
    return {name: (offset, offset + size) for name, _, _, offset, size in csv_partitions()}


def build_partition_table(entries, *, include_md5=True, pad_to=0xC00):
    raw = bytearray()
    for name, ptype, subtype, offset, size, *flags in entries:
        label = name.encode("ascii")
        flags_word = flags[0] if flags else 0
        raw += struct.pack("<2sBBII16sI", b"\xaa\x50", ptype, subtype, offset, size, label, flags_word)
    if include_md5:
        digest = hashlib.md5(raw).digest()
        raw += b"\xeb\xeb" + (b"\xff" * 14) + digest
    return bytes(raw).ljust(pad_to, b"\xff")


def expected_limits():
    regions = partition_regions()
    return {
        "bootloader": (BOOTLOADER_OFFSET, PARTITION_TABLE_OFFSET),
        "partitions": (PARTITION_TABLE_OFFSET, PARTITION_TABLE_OFFSET + PARTITION_TABLE_SIZE),
        "boot_app0": regions["otadata"],
        "app": regions["factory"],
    }


def script_limits(source, powershell=False):
    """Parse whole fence lines; unknown syntax must fail, never omit a fence."""
    number = r"(0x[0-9a-fA-F]+|[0-9]+)"
    result = {}
    for name in expected_limits():
        start_op = "-eq" if name in ("bootloader", "boot_app0", "app") else "-ge"
        if powershell:
            start = rf"\$start\s+{start_op}\s+" + number + r"\s+-and\s+"
            end = r"\$end\s+-le\s+" + number
            extra = r"\s+-and\s+\$part\.offset\s+-ceq\s+\$m\.app_offset" if name == "app" else ""
            pattern = rf"\s*'{name}'\s*\{{\s*" + start + end + extra + r"\s*\}\s*"
        else:
            start = rf'\[\s*"\$start"\s+{start_op}\s+\$\(\(' + number + r"\)\)\s*\]\s*&&\s*"
            end = r'\[\s*"\$end"\s+-le\s+\$\(\(' + number + r"\)\)\s*\]"
            pattern = rf"\s*{name}\)\s*" + start + end + r"\s*\|\|\s*return\s+1\s*;;\s*"
        matches = [re.fullmatch(pattern, line) for line in source.splitlines()]
        matches = [match for match in matches if match]
        if len(matches) != 1:
            raise AssertionError(f"Expected one recognizable {name} fence; found {len(matches)}. Update the fence parser if syntax changed.")
        result[name] = tuple(int(value, 0) for value in matches[0].groups())
    return result


class FlashPartitionLimitsTests(unittest.TestCase):
    def test_supreme_layout_fills_flash_and_preserves_update_addresses(self):
        regions = partition_regions()
        self.assertEqual(regions["nvs"], (0x9000, 0xE000))
        self.assertEqual(regions["otadata"], (0xE000, 0x10000))
        self.assertEqual(regions["factory"], (0x10000, 0x190000))
        self.assertEqual(regions["spiffs"][0], regions["factory"][1])
        self.assertEqual(regions["spiffs"][1], regions["coredump"][0])
        self.assertEqual(regions["coredump"], (0x7F0000, 0x800000))
        for name, (start, end) in regions.items():
            with self.subTest(partition=name):
                self.assertGreater(end, start)
                self.assertEqual(start % (0x10000 if name == "factory" else 0x1000), 0)
                self.assertEqual(end % 0x1000, 0)

    def test_both_scripts_match_partition_table(self):
        regions = partition_regions()
        self.assertLessEqual(PARTITION_TABLE_OFFSET + PARTITION_TABLE_SIZE, min(start for start, _ in regions.values()))
        for filename in ("flash.sh", "flash.ps1"):
            with self.subTest(script=filename):
                source = (ROOT / "install" / filename).read_text(encoding="utf-8")
                self.assertEqual(script_limits(source, filename.endswith("ps1")), expected_limits())

    def test_both_scripts_recognise_the_complete_current_csv(self):
        digest = hashlib.sha256(build_partition_table(csv_partitions())).hexdigest()
        for filename, pattern in (
            ("flash.sh", r"""([0-9a-f]{64})\) printf 'large\\n' ;;"""),
            ("flash.ps1", r"'([0-9a-f]{64})' \{ return 'large' \}"),
        ):
            with self.subTest(script=filename):
                source = (ROOT / "install" / filename).read_text(encoding="utf-8")
                self.assertEqual(re.findall(pattern, source), [digest])

    def test_every_changed_limit_is_detected(self):
        for filename in ("flash.sh", "flash.ps1"):
            source = (ROOT / "install" / filename).read_text(encoding="utf-8")
            for line in source.splitlines():
                if not re.match(r"\s*(?:'(?:bootloader|partitions|boot_app0|app)'\s*\{|(?:bootloader|partitions|boot_app0|app)\))", line):
                    continue
                for match in re.finditer(r"0x[0-9a-fA-F]+", line):
                    changed = line[:match.start()] + hex(int(match[0], 0) + 4096) + line[match.end():]
                    with self.subTest(script=filename, fence=line.strip(), limit=match[0]):
                        self.assertNotEqual(script_limits(source.replace(line, changed), filename.endswith("ps1")), expected_limits())

    def test_unrecognized_or_missing_fence_fails_loudly(self):
        for filename in ("flash.sh", "flash.ps1"):
            source = (ROOT / "install" / filename).read_text(encoding="utf-8")
            for name in ("bootloader", "boot_app0", "app"):
                fence_line = next(
                    line for line in source.splitlines()
                    if re.match(rf"\s*(?:'{name}'\s*\{{|{name}\))", line)
                )
                variants = [
                    re.sub(r"0x[0-9a-fA-F]+", "FENCE_LIMIT", fence_line),
                    fence_line.replace("-eq", "-ge", 1),
                ]
                if name == "bootloader":
                    variants.append(
                        re.sub(
                            r"\$start\s+-eq\s+0x0\s+-and\s+" if filename.endswith("ps1")
                            else r'\[\s*"\$start"\s+-eq\s+\$\(\(0x0\)\)\s*\]\s*&&\s*',
                            "",
                            fence_line,
                            count=1,
                        )
                    )
                for variant in variants:
                    self.assertNotEqual(variant, fence_line)
                    with (
                        self.subTest(script=filename, part=name, variant=variant.strip()),
                        self.assertRaisesRegex(AssertionError, f"recognizable {name} fence"),
                    ):
                        script_limits(source.replace(fence_line, variant), filename.endswith("ps1"))
