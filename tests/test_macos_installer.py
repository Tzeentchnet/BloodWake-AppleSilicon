"""The Mac installer's rules: what it ships, uses, replaces and removes.

Nothing here downloads, builds the game or needs a disc.
"""
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
MACOS = ROOT / "installer" / "macos"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


setup = load("mac_setup", MACOS / "mac_setup.py")
windows = load("build_installer", ROOT / "installer" / "build_installer.py")
build_from_disc = load("build_from_disc_for_setup", ROOT / "tools" / "build_from_disc.py")


class MacInstallerTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.data = self.root / "with a space" / "data"
        self.apps = self.root / "Applications"

    def run_setup(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = setup.main(["--data-dir", str(self.data), "--app-dir", str(self.apps),
                               "--progress", "json", *args])
        return code, [json.loads(line) for line in out.getvalue().splitlines()]

    def fake_app(self, name, identifier):
        contents = self.apps / (name + ".app") / "Contents"
        contents.mkdir(parents=True)
        (contents / "Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": identifier}))
        return contents.parent

    def installed(self):
        """A data folder and two apps as an install leaves them."""
        self.data.mkdir(parents=True)
        for name in ("game/disc", "source", "tools", "work/logs", "run/original"):
            (self.data / name).mkdir(parents=True)
        (self.data / "game/disc/default.xbe").write_bytes(b"synthetic")
        apps = [str(self.fake_app(name, setup.BUNDLE_ID + edition)) for edition, name, _ in setup.APPS]
        (self.data / setup.MARKER).write_text(json.dumps({"version": "0", "apps": apps}))
        return [Path(a) for a in apps]

    def test_ships_the_sources_a_build_needs_and_nothing_else(self):
        files = setup.source_files(str(ROOT))
        for needed in ("CMakeLists.txt", "tools/build_from_disc.py", "tools/run_pipeline.py", "LICENSE", "NOTICE.md",
                       "fingerprints/retail.json", "fingerprints/generated.json", "src/bw_macos_main.c",
                       "cmake/macos_modules/FindOpenSSL.cmake", "installer/macos/setup.sh"):
            self.assertIn(needed, files)
        allowed = [f for f in files if not f.startswith("installer/macos/")]
        self.assertEqual(windows.refuse(str(ROOT), allowed), [])
        self.assertFalse([f for f in files if f.startswith(("docs/images/", "game/", "build/", ".git", "tests/"))])
        copy = self.root / "copy"
        setup.copy_source(str(ROOT), str(copy))
        self.assertEqual(setup.source_files(str(copy)), files)          # the packaged copy ships the same

    def test_every_download_is_pinned(self):
        for name, (url, size, digest) in setup.PINS.items():
            self.assertTrue(url.startswith("https://") and url.endswith("/" + name), name)
            self.assertRegex(digest, r"^[0-9a-f]{64}$")
            self.assertGreater(size, 0)
        self.assertEqual(setup.PACKAGES["capstone"], build_from_disc.CAPSTONE)
        script = (MACOS / "setup.sh").read_text()
        self.assertRegex(script, r"(?m)^PY_SHA256=[0-9a-f]{64}$")
        self.assertIn('PY_URL="https://', script)
        self.assertIn("PY_VERSION=%d.%d." % build_from_disc.PYTHON_PIN, script)

    def test_a_download_that_is_not_the_pinned_file_is_not_used(self):
        with mock.patch.dict(setup.PINS, {"thing.whl": ("https://example.invalid/thing.whl", 5, "0" * 64)}):
            def curl(cmd, **_):
                Path(cmd[cmd.index("--output") + 1]).write_bytes(b"wrong")
                return subprocess.CompletedProcess(cmd, 0, "", "")
            with mock.patch.object(setup.subprocess, "run", side_effect=curl), self.assertRaises(setup.Fail):
                setup.download("thing.whl", str(self.root / "d"), {})
        self.assertEqual(os.listdir(self.root / "d"), [])

    def test_owning_the_game_and_a_copy_of_it_are_asked_for_first(self):
        code, said = self.run_setup("--disc", str(self.root))
        self.assertEqual((code, said[-1]["error"]), (3, True))
        self.assertIn("own Blood Wake", said[-1]["msg"])
        code, said = self.run_setup("--own-the-game")
        self.assertEqual(code, 3)
        self.assertIn("--disc", said[-1]["msg"])
        code, _ = self.run_setup("--own-the-game", "--disc", str(self.root / "missing.iso"))
        self.assertEqual(code, 2)
        self.assertFalse(self.data.exists())

    def test_a_folder_or_app_that_is_not_ours_is_left_alone(self):
        self.data.mkdir(parents=True)
        (self.data / "thesis.txt").write_text("mine")
        code, said = self.run_setup("--own-the-game", "--disc", str(self.root))
        self.assertEqual(code, 3)
        self.assertIn("already holds something else", said[-1]["msg"])
        self.assertEqual(self.run_setup("--uninstall")[0], 3)
        self.assertEqual(os.listdir(self.data), ["thesis.txt"])

        (self.data / "thesis.txt").unlink()
        other = self.fake_app("Blood Wake", "com.example.other")
        code, said = self.run_setup("--own-the-game", "--disc", str(self.root))
        self.assertEqual(code, 8)
        self.assertIn("isn't this project's", said[-1]["msg"])
        self.assertTrue(other.is_dir())

    def test_uninstall_removes_only_what_was_installed(self):
        apps = self.installed()
        (self.data / "my notes.txt").write_text("mine")
        neighbour = self.fake_app("Other Game", "com.example.other")
        code, said = self.run_setup("--uninstall")
        self.assertEqual(code, 0)
        self.assertEqual(sorted(said[-1]["apps"]), sorted(map(str, apps)))
        self.assertFalse(any(a.exists() for a in apps))
        self.assertEqual(os.listdir(self.data), ["my notes.txt"])
        self.assertTrue(neighbour.is_dir())
        self.assertIn("saves and settings are still in", said[-1]["msg"])

    def test_uninstall_leaves_no_folder_behind(self):
        self.installed()
        self.assertEqual(self.run_setup("--uninstall")[0], 0)
        self.assertFalse(self.data.exists())

    def test_uninstall_leaves_an_app_that_took_the_name(self):
        apps = self.installed()
        shutil.rmtree(apps[0])
        other = self.fake_app("Blood Wake", "com.example.other")
        self.assertEqual(self.run_setup("--uninstall")[0], 0)
        self.assertTrue(other.is_dir())

    def test_a_wrong_disc_does_not_harm_the_installed_copy(self):
        """tools/build_from_disc.py itself, given folders that are not the game."""
        def build(name):
            wrong = self.root / name
            wrong.mkdir()
            (wrong / "default.xbe").write_bytes(b"not the game")
            with mock.patch.object(setup, "copy_source",
                                   lambda _, dest: os.symlink(ROOT, dest, target_is_directory=True)), \
                    self.assertRaises(setup.Fail) as caught:
                setup.build_game(str(self.data), str(wrong), dict(os.environ), 1, setup.Progress(True))
            self.assertEqual(caught.exception.code, 2, caught.exception.msg)

        self.data.mkdir(parents=True)
        with mock.patch.object(setup, "SPAN", dict(setup.SPAN)), redirect_stdout(io.StringIO()):
            if not (ROOT / "build" / "xboxrecomp").is_dir():
                self.skipTest("the toolkit would be downloaded")
            real = setup.build_from_disc
            toolkit = ("--toolkit", str(ROOT / "build" / "xboxrecomp"))
            with mock.patch.object(setup, "build_from_disc", lambda *a: real(*a, *toolkit)):
                build("first try")
                self.assertFalse((self.data / "game").exists())         # nothing useless is left behind
                os.unlink(self.data / "source")
                (self.data / "game/disc").mkdir(parents=True)
                (self.data / "game/disc/Default.xbe").write_bytes(b"the good copy")
                build("second try")
        self.assertEqual((self.data / "game/disc/Default.xbe").read_bytes(), b"the good copy")

    def test_builds_do_not_inherit_the_users_environment(self):
        with mock.patch.dict(os.environ, {"CFLAGS": "-O0", "CMAKE_PREFIX_PATH": "/opt/homebrew", "BW_FIX": "x",
                                          "PYTHONPATH": "/x", "https_proxy": "http://proxy.invalid"}):
            env = setup.clean_env("/data")
        self.assertFalse({"CFLAGS", "PYTHONPATH", "BW_FIX"} & set(env))
        self.assertEqual(env["CMAKE_PREFIX_PATH"], "/data/tools/" + setup.SDL)
        self.assertNotIn("homebrew", env["PATH"])
        self.assertEqual(env["https_proxy"], "http://proxy.invalid")

    @unittest.skipUnless(sys.platform == "darwin", "macOS apps")
    def test_an_app_starts_the_game_with_its_switches_and_keeps_its_log(self):
        """The real launcher, with a shell script in the game's place."""
        disc = self.data / "game" / "disc"
        disc.mkdir(parents=True)
        (self.data / "work").mkdir()
        self.apps.mkdir()
        (disc / "default.xbe").write_bytes(b"synthetic")
        launcher = self.root / "launcher"
        subprocess.run(["xcrun", "clang", "-Os", "-fobjc-arc", "-Wall", "-Wextra", "-Werror", "-framework", "AppKit",
                        str(MACOS / "launcher.m"), "-o", str(launcher)], check=True)
        game = self.root / "bloodwake"
        game.write_text("#!/bin/sh\necho \"in $PWD\"\nenv | grep '^BW_' >&2\n")
        game.chmod(0o755)
        for edition, name, own in setup.APPS:
            app = Path(setup.make_app(str(game), str(launcher), "", edition, name, own, str(self.data), str(self.apps)))
            subprocess.run(["codesign", "--verify", "--strict", str(app)], check=True)
            env = {k: v for k, v in os.environ.items() if not k.startswith("BW_")}
            for _ in range(2):                              # the second start keeps the first one's log
                subprocess.run([str(app / "Contents" / "MacOS" / "launcher")], check=True,
                               env=dict(env, BW_METAL_QUINCUNX_APPROX="0"), timeout=60)
            run = self.data / "run" / edition
            self.assertEqual(sorted(os.listdir(run)), ["last-run.log", "previous-run.log"])
            log = (run / "last-run.log").read_text()
            self.assertIn("in " + str(run.resolve()), log)
            self.assertIn("BW_EDITION=%s\n" % edition, log)
            self.assertIn("BW_GAME_DIR=%s\n" % disc, log)
            self.assertIn("BW_MACOS_KEYBOARD_HOOK=1\n", log)
            self.assertIn("BW_METAL_QUINCUNX_APPROX=0\n", log)          # one that is already set wins
            self.assertEqual("BW_METAL_RENDER_SCALE=auto\n" in log, edition == "original")

    @unittest.skipUnless(sys.platform == "darwin", "macOS script")
    def test_setup_script_says_when_apples_tools_are_missing(self):
        got = subprocess.run(["/bin/bash", str(MACOS / "setup.sh"), "--data-dir", str(self.data), "--progress", "json"],
                             env=dict(os.environ, BW_SETUP_TEST_NO_TOOLS="1"), capture_output=True, text=True)
        said = json.loads(got.stdout)
        self.assertEqual((got.returncode, said["exit"], said["need"]), (3, 3, "tools"))
        self.assertFalse(self.data.exists())

    @unittest.skipUnless(sys.platform == "darwin", "macOS script")
    def test_setup_script_leaves_a_folder_that_is_not_ours(self):
        self.data.mkdir(parents=True)
        (self.data / "thesis.txt").write_text("mine")
        got = subprocess.run(["/bin/bash", str(MACOS / "setup.sh"), "--data-dir", str(self.data)],
                             capture_output=True, text=True)
        self.assertEqual(got.returncode, 3)
        self.assertIn("already holds something else", got.stderr)
        self.assertEqual(os.listdir(self.data), ["thesis.txt"])

    def test_messages_in_the_script_are_plain_json(self):
        script = (MACOS / "setup.sh").read_text()
        for text in re.findall(r'^\s*(?:stop|say) \w+ (?:\d+ )?"([^"]*)"', script, re.M):
            self.assertNotIn("\\", text)
            json.loads('"%s"' % text)

    def test_digest(self):
        path = self.root / "f"
        path.write_bytes(b"abc")
        self.assertEqual(setup.sha256(str(path)), hashlib.sha256(b"abc").hexdigest())


if __name__ == "__main__":
    unittest.main()
