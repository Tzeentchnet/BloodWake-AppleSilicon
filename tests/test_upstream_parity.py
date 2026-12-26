import json
from pathlib import Path
import shutil
import tempfile
import unittest

from tools import check_upstream_parity


ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "fingerprints" / "upstream_baseline.json"


class UpstreamParityTests(unittest.TestCase):
    def test_recorded_baseline(self):
        result = check_upstream_parity.check(ROOT, MANIFEST)
        self.assertTrue(result["ok"], result["errors"])
        self.assertEqual(result["registry"]["entry_count"], 43)
        self.assertEqual(result["registry"]["ported_fixes"], ["HIFPS_EYE"])
        self.assertEqual(len(result["classified_commits"]), 2)
        self.assertFalse(result["classified_commits"][0]["merged"])
        self.assertFalse(result["classified_commits"][1]["merged"])

    def _registry_errors(self, edit):
        """Errors for a copy of the tree whose fix registry was edited."""
        with tempfile.TemporaryDirectory() as temp:
            fixture = Path(temp)
            manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
            for source in ["src/bw_settings.c", *manifest["native_fix_sources"]]:
                target = fixture / source
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("/* synthetic fixture */\n", encoding="utf-8")
            (fixture / "CMakeLists.txt").write_text(
                "\n".join(manifest["native_fix_sources"]) + "\n", encoding="utf-8"
            )
            registry = (ROOT / "src" / "bw_fixes.def").read_text(encoding="utf-8")
            edited = edit(registry)
            (fixture / "src" / "bw_fixes.def").write_text(edited, encoding="utf-8")
            return check_upstream_parity.check(fixture, MANIFEST)["errors"]

    def test_ported_fix_is_checked_apart_from_the_baseline(self):
        self.assertEqual(self._registry_errors(lambda text: text), [])
        self.assertEqual(
            self._registry_errors(lambda text: text.replace("BW_HIFPS_EYE=0", "BW_EYE=0")),
            ["ported fix HIFPS_EYE differs from its recorded entry"],
        )
        block = check_upstream_parity._registry_block(
            (ROOT / "src" / "bw_fixes.def").read_text(encoding="utf-8"), "HIFPS_EYE"
        )
        self.assertEqual(
            self._registry_errors(lambda text: text.replace(block, "")),
            [
                "ported fix HIFPS_EYE is not in the registry",
                "fix registry has 42 entries; expected 43",
            ],
        )
        self.assertEqual(
            self._registry_errors(lambda text: text.replace("Mission 20 map edge", "Edge")),
            ["src/bw_fixes.def does not match the recorded upstream hash"],
        )

    def test_unknown_settings_fix_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            fixture = Path(temp)
            (fixture / "src").mkdir()
            (fixture / "src" / "gpu").mkdir()
            manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
            shutil.copy2(ROOT / "src" / "bw_fixes.def", fixture / "src" / "bw_fixes.def")
            settings = (ROOT / "src" / "bw_settings.c").read_text(encoding="utf-8")
            (fixture / "src" / "bw_settings.c").write_text(
                settings + '\nstatic const char *bad_fix = "fix:+NOT_REGISTERED";\n',
                encoding="utf-8",
            )
            for source in manifest["native_fix_sources"]:
                target = fixture / source
                target.parent.mkdir(parents=True, exist_ok=True)
                if not target.exists():
                    target.write_text("/* synthetic fixture */\n", encoding="utf-8")
            (fixture / "CMakeLists.txt").write_text(
                "\n".join(manifest["native_fix_sources"]) + "\n",
                encoding="utf-8",
            )
            result = check_upstream_parity.check(fixture, MANIFEST)
            self.assertFalse(result["ok"])
            self.assertIn(
                "settings reference unregistered fixes: NOT_REGISTERED",
                result["errors"],
            )


if __name__ == "__main__":
    unittest.main()
