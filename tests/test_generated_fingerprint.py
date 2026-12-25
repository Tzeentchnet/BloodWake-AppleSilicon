"""The published generated-code hashes must belong to the pinned toolkit.

A toolkit update once changed toolkit_commit here and kept the old version's
file hashes, so every new preparation failed its check.
"""
import json
from pathlib import Path
import re
import unittest

from tools import build_from_disc, guest_memory_inventory, macos_diagnostic, run_pipeline


ROOT = Path(__file__).resolve().parents[1]


class GeneratedFingerprintTests(unittest.TestCase):
    def setUp(self):
        self.manifest = json.loads(
            (ROOT / "fingerprints" / "generated.json").read_text(encoding="utf-8"))

    def test_hashes_were_made_with_the_pinned_toolkit(self):
        pinned = build_from_disc.TOOLKIT_COMMIT
        self.assertEqual(self.manifest["toolkit_commit"], pinned)
        self.assertEqual(run_pipeline.PINNED_COMMIT, pinned)
        self.assertEqual(guest_memory_inventory.PINNED_TOOLKIT, pinned)
        self.assertEqual(macos_diagnostic.TOOLKIT_COMMIT, pinned)
        self.assertGreaterEqual(len(self.manifest["runs"]), 2)
        for run in self.manifest["runs"]:
            self.assertEqual(run.get("toolkit_commit"), pinned)
            self.assertEqual(run["total_sha256"], self.manifest["total_sha256"])

    def test_totals_describe_the_listed_files(self):
        files = self.manifest["files"]
        self.assertEqual(self.manifest["file_count"], len(files))
        self.assertEqual(self.manifest["total_bytes"],
                         sum(record["size"] for record in files.values()))
        self.assertEqual(self.manifest["total_sha256"], build_from_disc.total_digest(
            (name, record["sha256"]) for name, record in files.items()))
        self.assertEqual(self.manifest["total_sha256"],
                         guest_memory_inventory.PUBLISHED_GENERATED)

    def test_translator_inputs_are_the_ones_in_the_repository(self):
        for name in ("tools/run_pipeline.py", "tools/xbr_patches.py",
                     "names/icall_seeds.json"):
            data = (ROOT / name).read_bytes().replace(b"\r\n", b"\n")
            with self.subTest(file=name):
                self.assertEqual(self.manifest["inputs"][name],
                                 build_from_disc.hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    unittest.main()
