#!/usr/bin/env python3
"""Make "Blood Wake Setup" for macOS and the disk image it is published in.

    python3 installer/macos/build_setup.py [--out <folder>] [--allow-changes]

The app holds this repository's tracked files and setup.sh. The files are
checked with the Windows installer's own list of what must never ship: game
files, disc images, programs, generated C, and anything over 2 MB. The commit
is recorded in the app; uncommitted changes are refused unless you allow them.

The app is signed for local use only ("ad hoc"), because the project has no
Apple Developer ID. A downloaded copy is therefore blocked until the person
allows it in System Settings; docs/BUILDING.md says how.

Needs an Apple Silicon Mac with the Command Line Tools.
"""
import argparse
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.dont_write_bytecode = True
sys.path[:0] = [HERE, os.path.dirname(HERE)]

import build_installer                      # noqa: E402  (the Windows installer's checks)
import mac_setup                            # noqa: E402

NAME = "Blood Wake Setup"


def git(*args):
    return subprocess.run(["git", "-C", REPO, *args], capture_output=True, text=True, check=True).stdout.strip()


def refused(root, files):
    """The Windows installer's rules, which know this folder as one that never ships."""
    ours = [f for f in files if f.startswith("installer/macos/")]
    return (build_installer.refuse(root, [f for f in files if f not in ours])
            + [b for b in build_installer.refuse(root, ours) if not b.endswith("(folder that never ships)")])


def make_app(stage):
    app = os.path.join(stage, NAME + ".app")
    macos, resources = os.path.join(app, "Contents", "MacOS"), os.path.join(app, "Contents", "Resources")
    os.makedirs(macos)
    os.makedirs(resources)
    files = mac_setup.copy_source(REPO, os.path.join(resources, "source"))
    bad = refused(REPO, files)
    if bad:
        sys.exit("Refusing to package these; they must never ship:\n  " + "\n  ".join(bad))
    program = os.path.join(macos, NAME)
    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=13.0", "-Os", "-fobjc-arc", "-Wall",
                    "-Wextra", "-framework", "AppKit", os.path.join(HERE, "SetupApp.m"), "-o", program], check=True)
    iconset = os.path.join(stage, "icon.iconset")
    os.makedirs(iconset)
    subprocess.run([program, "--iconset", iconset], check=True)
    subprocess.run(["iconutil", "-c", "icns", iconset, "-o", os.path.join(resources, "AppIcon.icns")], check=True)
    shutil.rmtree(iconset)
    shutil.copy2(os.path.join(HERE, "disclaimer.txt"), resources)
    with open(os.path.join(app, "Contents", "Info.plist"), "wb") as f:
        plistlib.dump({
            "CFBundleIdentifier": mac_setup.BUNDLE_ID + "setup", "CFBundleName": NAME, "CFBundleExecutable": NAME,
            "CFBundlePackageType": "APPL", "CFBundleInfoDictionaryVersion": "6.0", "CFBundleIconFile": "AppIcon",
            "CFBundleShortVersionString": mac_setup.VERSION, "CFBundleVersion": mac_setup.VERSION,
            "LSMinimumSystemVersion": "13.0", "NSHighResolutionCapable": True}, f)
    return app, files


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(os.path.dirname(HERE), "out"), help="default installer/out")
    ap.add_argument("--allow-changes", action="store_true", help="package uncommitted changes too (for testing)")
    a = ap.parse_args()
    changed = git("status", "--porcelain", "--untracked-files=no")
    if changed and not a.allow_changes:
        sys.exit("Commit these first, so that the installer matches a commit:\n" + changed)
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    image = os.path.join(out, "Blood-Wake-Setup-macOS-%s.dmg" % mac_setup.VERSION)
    with tempfile.TemporaryDirectory() as stage:
        app, files = make_app(stage)
        with open(os.path.join(app, "Contents", "Resources", "build.json"), "w", encoding="utf-8") as f:
            json.dump({"version": mac_setup.VERSION, "commit": git("rev-parse", "HEAD"),
                       "uncommitted_changes": bool(changed)}, f, indent=1)
        subprocess.run(["codesign", "--force", "--sign", "-", app], check=True)
        subprocess.run(["codesign", "--verify", "--strict", app], check=True)
        subprocess.run(["hdiutil", "create", "-quiet", "-ov", "-volname", NAME, "-srcfolder", stage,
                        "-fs", "APFS", "-format", "ULFO", image], check=True)
    h = hashlib.sha256()
    with open(image, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    print("%d files, commit %s%s" % (len(files), git("rev-parse", "--short", "HEAD"),
                                     " with uncommitted changes" if changed else ""))
    print("%s\n  %.1f MB, SHA-256 %s" % (image, os.path.getsize(image) / 1048576.0, h.hexdigest()))


if __name__ == "__main__":
    main()
