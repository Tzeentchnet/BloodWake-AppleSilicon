#!/usr/bin/env python3
"""Install, update or remove Blood Wake Recomp for Apple Silicon.

    setup.sh --own-the-game --disc <folder or image> [--app-dir <folder>]
             [--data-dir <folder>] [--jobs N] [--progress json]
    setup.sh --uninstall [--app-dir <folder>] [--data-dir <folder>]

Run it through setup.sh, which checks this Mac and fetches the private Python
this needs. "Blood Wake Setup" runs the same script behind a window.

  --own-the-game  you own Blood Wake and made this copy from your own disc
  --disc          a folder of the disc's files, an Xbox ISO or a full disc
                  image. Leave it out to update: the copy already installed is
                  checked and used again.
  --app-dir       where the two apps go (default /Applications, or your own
                  Applications folder if you can't write there)
  --data-dir      where the game's files and the build tools go (default
                  ~/Library/Application Support/Blood Wake Recomp)

What it does:
  1. downloads CMake, capstone and SDL2 from their official sources, each
     checked against the SHA-256 below, and builds SDL2. Nothing is installed
     outside the data folder, and Homebrew is neither needed nor used;
  2. runs tools/build_from_disc.py, which checks your copy, translates its
     program and builds the game;
  3. makes "Blood Wake" (as it shipped) and "Blood Wake Remastered".

Uninstalling removes the apps and the data folder. Your saves and settings
stay where the game keeps them.

Exit codes: 0 ok; 2 not a supported retail copy; 3 something is missing;
4 to 7 as tools/build_from_disc.py; 8 the apps couldn't be made; 130 stopped.
"""
import argparse
import glob
import hashlib
import json
import os
import plistlib
import shutil
import signal
import subprocess
import sys
import tempfile
import time

VERSION = "0.1.0"
HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = os.path.dirname(os.path.dirname(HERE))
HOME = os.path.expanduser("~")
DATA = os.path.join(HOME, "Library", "Application Support", "Blood Wake Recomp")
MARKER = "bloodwake-setup.json"         # this folder is ours; setup.sh writes the first one
# Everything the data folder holds, so that nothing else is ever removed.
OURS = ("game", "source", "tools", "work", "build", "run", "install.json", MARKER)
SAVES = ("~/.local/share/xboxrecomp", "~/.config/BloodWake")

PINS = {        # file: (address, bytes, SHA-256)
    "capstone-5.0.9-py3-none-macosx_11_0_arm64.whl": (
        "https://files.pythonhosted.org/packages/42/9a/4eecfbc94961cda70301fd13de69042be1943bee456e37bc1369840601b1/capstone-5.0.9-py3-none-macosx_11_0_arm64.whl",
        1202361, "fc269c5082e17d7f9f265cd6980e2fdc6ab572df913951d76db0357e06b8001d"),
    "cmake-4.4.4-py3-none-macosx_10_10_universal2.whl": (
        "https://files.pythonhosted.org/packages/3f/02/86b484e16c91de4bdf90dfab37a33c3e5512bc30d3a494759976df0943b9/cmake-4.4.4-py3-none-macosx_10_10_universal2.whl",
        54404900, "883962a72b1b3a16ff445427f24c8caca9797dd9e563bbe208cbcd89e877f9d3"),
    "SDL2-2.32.10.tar.gz": (
        "https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz",
        7630262, "5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165"),
}
PACKAGES = {"capstone": "5.0.9", "cmake": "4.4.4"}
SDL = "SDL2-2.32.10"
GB = 1 << 30
NEED = int(3.4 * GB)                    # the game 2.0, the build 0.4, the tools 0.4, and room

BUNDLE_ID = "io.github.tzeentchnet.bloodwake-applesilicon."
SWITCHES = {"BW_MACOS_KEYBOARD_HOOK": "1", "BW_METAL_QUINCUNX_APPROX": "1"}
APPS = (        # edition, app name, its own switches
    ("original", "Blood Wake", {"BW_METAL_RENDER_SCALE": "auto"}),
    ("remastered", "Blood Wake Remastered", {}),
)
SPAN = {"check": (0, 1), "tools": (1, 6), "sdl": (6, 9), "game": (9, 97), "apps": (97, 100),
        "remove": (0, 100), "done": (100, 100)}


class Fail(Exception):
    def __init__(self, code, step, msg):
        Exception.__init__(self, msg)
        self.code, self.step, self.msg = code, step, msg


class Progress:
    def __init__(self, as_json):
        self.json, self.last = as_json, 0

    def __call__(self, step, part, msg, **extra):
        low, high = SPAN[step]
        self.last = max(self.last, int(low + (high - low) * max(0.0, min(1.0, part))))
        if self.json:
            print(json.dumps(dict({"step": step, "pct": self.last, "msg": msg}, **extra)), flush=True)
        elif extra.get("error"):
            print(msg, file=sys.stderr, flush=True)
        else:
            print("[%3d%%] %-8s %s" % (self.last, step, msg), flush=True)


# ── The source that is installed and published ──────────────────────────

def source_files(root):
    """The project's files a build needs, as relative paths: what Git tracks in
    a clone, or every file of the copy inside "Blood Wake Setup"."""
    if os.path.exists(os.path.join(root, ".git")):
        listed = subprocess.run(["git", "-C", root, "ls-files", "-z"], capture_output=True, check=True)
        files = [f for f in listed.stdout.decode("utf-8").split("\0") if f]
        files = [f for f in files if os.path.isfile(os.path.join(root, f))]
    else:
        files = [os.path.relpath(os.path.join(d, n), root) for d, _, names in os.walk(root) for n in names]
    return sorted(f for f in files
                  if not f.startswith((".git", "docs/images/", "tests/"))
                  and os.path.basename(f) != ".DS_Store"
                  and (not f.startswith("installer/") or f.startswith("installer/macos/")))


def copy_source(root, dest):
    files = source_files(root)
    for rel in files:
        target = os.path.join(dest, rel)
        os.makedirs(os.path.dirname(target), exist_ok=True)
        shutil.copy2(os.path.join(root, rel), target)
    return files


# ── Running things ──────────────────────────────────────────────────────

def clean_env(data):
    """This process's environment without anything that points a build elsewhere."""
    keep = ("HOME", "USER", "LOGNAME", "TMPDIR", "LANG", "LC_ALL", "DEVELOPER_DIR", "SSL_CERT_FILE",
            "http_proxy", "https_proxy", "no_proxy", "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY")
    env = {k: os.environ[k] for k in keep if k in os.environ}
    env.update(PATH="/usr/bin:/bin:/usr/sbin:/sbin", PYTHONNOUSERSITE="1", PYTHONDONTWRITEBYTECODE="1",
               CMAKE_PREFIX_PATH=os.path.join(data, "tools", SDL))
    if os.path.isfile("/private/etc/ssl/cert.pem"):
        env.setdefault("SSL_CERT_FILE", "/private/etc/ssl/cert.pem")
    return env


def run(cmd, log, env, cwd=None):
    """Run cmd with its output added to a log. Returns True if it worked."""
    os.makedirs(os.path.dirname(log), exist_ok=True)
    with open(log, "a", encoding="utf-8") as f:
        f.write("$ %s\n" % " ".join(cmd))
        f.flush()
        return subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT,
                              env=env, cwd=cwd).returncode == 0


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def download(name, folder, env):
    """One of PINS, checked. A file that isn't the pinned one is never used."""
    url, size, want = PINS[name]
    path = os.path.join(folder, name)
    if os.path.isfile(path) and sha256(path) == want:
        return path
    os.makedirs(folder, exist_ok=True)
    part = path + ".part"
    got = subprocess.run(["/usr/bin/curl", "--fail", "--location", "--silent", "--show-error", "--retry", "3",
                          "--proto", "=https", "--max-filesize", str(size), "--output", part, url],
                         env=env, capture_output=True, text=True)
    if got.returncode != 0:
        raise Fail(3, "tools", "%s couldn't be downloaded (%s). Check the internet connection and try again."
                   % (name, got.stderr.strip() or "curl error %d" % got.returncode))
    if sha256(part) != want:
        os.remove(part)
        raise Fail(3, "tools", "The download of %s is not the expected file, so it was not used." % name)
    os.replace(part, path)
    return path


# ── The steps ───────────────────────────────────────────────────────────

def claim(data):
    """Make the data folder ours, or refuse one that holds anything else."""
    if os.path.isdir(data) and os.listdir(data) and not os.path.isfile(os.path.join(data, MARKER)):
        raise Fail(3, "check", "%s already holds something else. Choose an empty folder with --data-dir." % data)
    os.makedirs(data, exist_ok=True)
    marker = os.path.join(data, MARKER)
    if not os.path.isfile(marker):
        with open(marker, "w", encoding="utf-8") as f:
            f.write("{}\n")


def check_compiler(env):
    """Compile and run one small program. A Mac's newest SDK can be newer than
    its linker understands, so try the older installed ones before giving up."""
    developer = subprocess.run(["/usr/bin/xcode-select", "-p"], capture_output=True, text=True).stdout.strip()
    sdks = [s for d in (developer + "/SDKs", developer + "/Platforms/MacOSX.platform/Developer/SDKs",
                        "/Library/Developer/CommandLineTools/SDKs") for s in glob.glob(d + "/MacOSX[0-9]*.sdk")]
    sdks.sort(key=lambda s: [int(n) for n in os.path.basename(s)[6:-4].split(".")], reverse=True)
    first = ""
    with tempfile.TemporaryDirectory() as tmp:
        source, program = os.path.join(tmp, "t.m"), os.path.join(tmp, "t")
        with open(source, "w") as f:
            f.write("#import <Metal/Metal.h>\nint main(void) { return NSClassFromString(@\"NSObject\") ? 0 : 1; }\n")
        for sdk in [None] + sdks:
            trial = dict(env, SDKROOT=sdk) if sdk else env
            got = subprocess.run(["/usr/bin/xcrun", "clang", "-arch", "arm64", source, "-o", program,
                                  "-framework", "Foundation"], env=trial, capture_output=True, text=True)
            if got.returncode == 0 and subprocess.run([program], env=trial).returncode == 0:
                return trial
            first = first or got.stderr.strip()
    raise Fail(3, "check", "Apple's compiler doesn't work on this Mac. Update the Command Line Tools in "
               "System Settings > General > Software Update, then try again.\n" + "\n".join(first.splitlines()[-4:]))


def install_tools(data, log, env, prog):
    """CMake and capstone into the private Python. Returns CMake's own folder."""
    ask = ("import importlib.metadata as m, json, sys\n"
           "def v(n):\n    try: return m.version(n)\n    except m.PackageNotFoundError: return None\n"
           "print(json.dumps({n: v(n) for n in sys.argv[1:]}))")
    have = json.loads(subprocess.run([sys.executable, "-I", "-c", ask, *PACKAGES], env=env,
                                     capture_output=True, text=True, check=True).stdout)
    if have != PACKAGES:
        wheels = [n for n in PINS if n.endswith(".whl")]
        for i, name in enumerate(wheels):
            prog("tools", 0.1 + 0.7 * i / len(wheels), "downloading %s" % name.split("-py3")[0].replace("-", " "))
            download(name, os.path.join(data, "tools", "downloads"), env)
        if not run([sys.executable, "-I", "-m", "pip", "install", "--no-index", "--no-deps", "--force-reinstall",
                    "--disable-pip-version-check",
                    *(os.path.join(data, "tools", "downloads", n) for n in wheels)], log, env):
            raise Fail(3, "tools", "The build tools couldn't be installed. Log: %s" % log)
    where = subprocess.run([sys.executable, "-I", "-c", "import cmake; print(cmake.CMAKE_BIN_DIR)"],
                           env=env, capture_output=True, text=True).stdout.strip()
    if not os.access(os.path.join(where, "cmake"), os.X_OK):
        raise Fail(3, "tools", "CMake wasn't installed properly. Log: %s" % log)
    prog("tools", 1, "the build tools are ready")
    return where


def install_sdl(data, log, env, jobs, prog):
    """SDL2, built here as a static library so the apps need nothing else."""
    dest = os.path.join(data, "tools", SDL)
    if os.path.isfile(os.path.join(dest, "lib", "libSDL2.a")):
        return
    prog("sdl", 0, "downloading SDL2")
    archive = download(SDL + ".tar.gz", os.path.join(data, "tools", "downloads"), env)
    prog("sdl", 0.3, "building SDL2")
    with tempfile.TemporaryDirectory() as tmp:
        new = dest + ".new"
        shutil.rmtree(new, ignore_errors=True)
        if not (run(["/usr/bin/tar", "-xzf", archive, "-C", tmp], log, env)
                and run(["cmake", "-S", os.path.join(tmp, SDL), "-B", os.path.join(tmp, "build"),
                         "-G", "Unix Makefiles", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_OSX_ARCHITECTURES=arm64",
                         "-DSDL_SHARED=OFF", "-DSDL_STATIC=ON", "-DSDL_TEST=OFF",
                         "-DCMAKE_INSTALL_PREFIX=" + new], log, env)
                and run(["cmake", "--build", os.path.join(tmp, "build"), "--parallel", str(jobs)], log, env)
                and run(["cmake", "--install", os.path.join(tmp, "build")], log, env)):
            raise Fail(3, "sdl", "SDL2 couldn't be built. Log: %s" % log)
        shutil.rmtree(dest, ignore_errors=True)
        os.rename(new, dest)
    prog("sdl", 1, "SDL2 is ready")


def build_from_disc(data, disc, env, prog, *options):
    """tools/build_from_disc.py, with its progress passed on."""
    source = os.path.join(data, "source")
    cmd = [sys.executable, "-u", os.path.join(source, "tools", "build_from_disc.py"), "--disc", disc,
           "--install-dir", data, "--progress", "json", *options]
    fault, other = None, []
    with subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          env=env, cwd=source, text=True, encoding="utf-8", errors="replace") as p:
        for line in p.stdout:
            try:
                said = json.loads(line)
                step, pct, msg = said["step"], said["pct"], said["msg"]
            except (ValueError, KeyError, TypeError):
                other.append(line.rstrip())
                continue
            if said.get("error"):
                fault = msg
            elif step != "done":        # its last line says how to start the game from Terminal
                prog("game", pct / 100.0, msg)
        code = p.wait()
    if code != 0:
        raise Fail(code if 2 <= code <= 7 else 6, "game", fault or "\n".join(other[-8:])
                   or "The build stopped without saying why (code %d)." % code)


def build_game(data, disc, env, jobs, prog):
    """Check the copy, then translate and build it. Returns the program."""
    source, game = os.path.join(data, "source"), os.path.join(data, "game")
    installed = os.path.join(game, "disc")
    had_one = os.path.isdir(installed)
    shutil.rmtree(source, ignore_errors=True)
    copy_source(SOURCE, source)
    # The script copies a folder's files before it has compared them all, so a
    # wrong one must not get that far when a good copy is installed.
    if had_one and not os.path.samefile(disc, installed):
        build_from_disc(data, disc, env, lambda step, part, msg: prog(step, 0, msg), "--check-only")
    try:
        build_from_disc(data, disc, env, prog, "--jobs", str(jobs))
    except Fail as f:
        if f.code == 2 and not had_one:
            shutil.rmtree(game, ignore_errors=True)     # what was copied of it is no use
        raise
    return os.path.join(data, "build", "Release", "bloodwake")


def bundle_id(app):
    try:
        with open(os.path.join(app, "Contents", "Info.plist"), "rb") as f:
            return str(plistlib.load(f).get("CFBundleIdentifier", ""))
    except (OSError, plistlib.InvalidFileException, ValueError):
        return ""


def check_app_dir(app_dir):
    """Refuse now, not after the build, if the apps can't go there."""
    os.makedirs(app_dir, exist_ok=True)
    if not os.access(app_dir, os.W_OK):
        raise Fail(8, "check", "The apps can't be put in %s. Choose another folder with --app-dir." % app_dir)
    for _, name, _ in APPS:
        app = os.path.join(app_dir, name + ".app")
        if os.path.lexists(app) and not bundle_id(app).startswith(BUNDLE_ID):
            raise Fail(8, "check", "%s is there already and isn't this project's. Move it away, or choose "
                       "another folder with --app-dir." % app)


def make_app(program, launcher, icon, edition, name, own, data, app_dir):
    """One app: the launcher, the game, and the switches the launcher sets."""
    app = os.path.join(app_dir, name + ".app")
    with tempfile.TemporaryDirectory(dir=os.path.join(data, "work")) as tmp:
        new = os.path.join(tmp, name + ".app")
        macos, resources = os.path.join(new, "Contents", "MacOS"), os.path.join(new, "Contents", "Resources")
        os.makedirs(macos)
        os.makedirs(resources)
        shutil.copy2(launcher, os.path.join(macos, "launcher"))
        shutil.copy2(program, os.path.join(macos, "bloodwake"))
        info = {
            "CFBundleIdentifier": BUNDLE_ID + edition, "CFBundleName": name, "CFBundleDisplayName": name,
            "CFBundleExecutable": "launcher", "CFBundlePackageType": "APPL",
            "CFBundleShortVersionString": VERSION, "CFBundleVersion": VERSION,
            "CFBundleInfoDictionaryVersion": "6.0", "LSMinimumSystemVersion": "13.0",
            "LSApplicationCategoryType": "public.app-category.games",
            "LSUIElement": True, "NSHighResolutionCapable": True, "NSSupportsAutomaticGraphicsSwitching": True,
            "BWEnvironment": dict(SWITCHES, BW_EDITION=edition,
                                  BW_GAME_DIR=os.path.join(data, "game", "disc"), **own),
            "BWRunFolder": os.path.join(data, "run", edition),
        }
        if os.path.isfile(icon):
            shutil.copy2(icon, os.path.join(resources, "AppIcon.icns"))
            info["CFBundleIconFile"] = "AppIcon"
        with open(os.path.join(new, "Contents", "Info.plist"), "wb") as f:
            plistlib.dump(info, f)
        signed = subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", os.path.join(macos, "bloodwake")],
                                capture_output=True, text=True)
        if signed.returncode == 0:
            signed = subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", new],
                                    capture_output=True, text=True)
        if signed.returncode != 0:
            raise Fail(8, "apps", "%s couldn't be signed for this Mac: %s" % (name, signed.stderr.strip()))
        try:
            if os.path.lexists(app):
                shutil.rmtree(app)
            shutil.move(new, app)
        except OSError as e:
            raise Fail(8, "apps", "%s couldn't be put in %s (%s). Close the game if it is open, and if macOS asks, "
                       "allow Blood Wake Setup to change apps." % (name, app_dir, e.strerror or e))
    return app


def install(a, prog):
    data, jobs = a.data_dir, a.jobs
    installed = os.path.join(data, "game", "disc")
    if not a.own_the_game:
        raise Fail(3, "check", "Say that you own Blood Wake and made this copy from your own disc: --own-the-game")
    if not a.disc and not os.path.isfile(os.path.join(installed, "default.xbe")):
        raise Fail(3, "check", "Say where your copy of the game is: --disc <folder or image>")
    disc = os.path.abspath(os.path.expanduser(a.disc)) if a.disc else installed
    if not os.path.exists(disc):
        raise Fail(2, "check", "%s doesn't exist." % disc)
    claim(data)
    check_app_dir(a.app_dir)
    held = sum(os.path.getsize(os.path.join(d, n)) for d, _, names in os.walk(installed) for n in names)
    free = shutil.disk_usage(data).free
    if free + held < NEED:
        raise Fail(7, "check", "Not enough free space: %.1f GB is free and %.1f GB is needed."
                   % (free / GB, (NEED - held) / GB))
    prog("check", 0.5, "checking Apple's compiler")
    env = check_compiler(clean_env(data))
    log = os.path.join(data, "work", "logs", "tools.log")
    os.makedirs(os.path.dirname(log), exist_ok=True)
    started = time.time()
    cmake = install_tools(data, log, env, prog)
    env["PATH"] = cmake + ":" + env["PATH"]
    install_sdl(data, log, env, jobs, prog)
    program = build_game(data, disc, env, jobs, prog)

    prog("apps", 0, "making the apps")
    launcher = os.path.join(data, "work", "launcher")
    if not run(["/usr/bin/xcrun", "clang", "-arch", "arm64", "-Os", "-fobjc-arc", "-Wall", "-framework", "AppKit",
                os.path.join(HERE, "launcher.m"), "-o", launcher], log, env):
        raise Fail(8, "apps", "The apps couldn't be made. Log: %s" % log)
    # Beside the source tree in "Blood Wake Setup"; a clone has none, which is fine.
    icon = os.path.join(os.path.dirname(SOURCE), "AppIcon.icns")
    apps = [make_app(program, launcher, icon, edition, name, own, data, a.app_dir) for edition, name, own in APPS]
    with open(os.path.join(data, MARKER), "w", encoding="utf-8") as f:
        json.dump({"version": VERSION, "apps": apps}, f, indent=1)
    # What only the build needed. The tools stay, for the next update.
    shutil.rmtree(os.path.join(data, "build"), ignore_errors=True)
    shutil.rmtree(os.path.join(data, "tools", "downloads"), ignore_errors=True)
    for name in os.listdir(os.path.join(data, "work")):
        path = os.path.join(data, "work", name)
        if name != "logs":
            shutil.rmtree(path, ignore_errors=True) if os.path.isdir(path) else os.remove(path)
    prog("done", 1, "Blood Wake is ready in %s (%d min)." % (a.app_dir, round((time.time() - started) / 60)),
         apps=apps)


def uninstall(a, prog):
    data = a.data_dir
    apps = [os.path.join(a.app_dir, name + ".app") for _, name, _ in APPS]
    try:
        with open(os.path.join(data, MARKER), encoding="utf-8") as f:
            apps += [p for p in json.load(f).get("apps", []) if p not in apps]
    except (OSError, ValueError):
        if not any(bundle_id(p).startswith(BUNDLE_ID) for p in apps):
            raise Fail(3, "remove", "Blood Wake isn't installed in %s." % data)
    removed = []
    try:
        for app in apps:
            if bundle_id(app).startswith(BUNDLE_ID):
                shutil.rmtree(app)
                removed.append(app)
        if os.path.isfile(os.path.join(data, MARKER)):
            for name in OURS:               # the marker is last: a failed removal can be tried again
                path = os.path.join(data, name)
                if os.path.isdir(path) and not os.path.islink(path):
                    shutil.rmtree(path)
                elif os.path.lexists(path):
                    os.remove(path)
            if os.listdir(data) in ([], [".DS_Store"]):
                shutil.rmtree(data)
    except OSError as e:
        raise Fail(7, "remove", "Something couldn't be removed: %s" % e)
    prog("done", 1, "Blood Wake is removed. Your saves and settings are still in %s and %s." % SAVES, apps=removed)


def main(argv=None):
    ap = argparse.ArgumentParser(prog="setup.sh", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--own-the-game", action="store_true", help="required to install")
    ap.add_argument("--disc", help="a folder of the disc's files, an Xbox ISO or a full disc image")
    ap.add_argument("--app-dir", help="where the apps go")
    ap.add_argument("--data-dir", default=DATA, help="where the game's files go")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4, help="parallel build jobs")
    ap.add_argument("--uninstall", action="store_true", help="remove the apps and the data folder")
    ap.add_argument("--progress", choices=("text", "json"), default="text")
    ap.add_argument("--version", action="version", version=VERSION)
    a = ap.parse_args(argv)
    a.data_dir = os.path.abspath(os.path.expanduser(a.data_dir))
    if a.app_dir:
        a.app_dir = os.path.abspath(os.path.expanduser(a.app_dir))
    else:
        a.app_dir = "/Applications" if os.access("/Applications", os.W_OK) else os.path.join(HOME, "Applications")
    prog = Progress(a.progress == "json")
    try:
        (uninstall if a.uninstall else install)(a, prog)
        return 0
    except Fail as f:
        prog(f.step, 0, f.msg, error=True, exit=f.code)
        return f.code
    except OSError as e:
        prog("check", 0, "File error: %s" % e, error=True, exit=7)
        return 7


def stopped(*_):
    """Stop everything this started, compilers included: they share its group."""
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    os.killpg(0, signal.SIGTERM)
    os._exit(130)


if __name__ == "__main__":
    # From a window there is no Ctrl-C: it sends SIGTERM here, and the group is
    # this process's own. In Terminal the group is the terminal's already.
    if not sys.stdin.isatty() and os.getpgrp() != os.getpid():
        os.setpgid(0, 0)
    if os.getpgrp() == os.getpid():
        signal.signal(signal.SIGTERM, stopped)
        signal.signal(signal.SIGINT, stopped)
    sys.exit(main())
