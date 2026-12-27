#!/bin/bash
# Blood Wake Recomp for Apple Silicon: install, update or uninstall.
#
#   installer/macos/setup.sh --own-the-game --disc <folder or image>
#   installer/macos/setup.sh --uninstall
#   installer/macos/setup.sh --help
#
# "Blood Wake Setup" runs this same script. It needs an Apple Silicon Mac and
# Apple's Command Line Tools, checks both, fetches a private copy of Python
# (checked against the SHA-256 below) and hands over to mac_setup.py, which
# does the rest and explains every option.
set -u

PY_VERSION=3.13.18
PY_URL="https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.13.18%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz"
PY_SHA256=d48c41b0e03bb060c3a87e18b00e4b1947671fb0286fa6c9066e1637f40c82c8
MIN_MACOS=13

here=$(cd "$(dirname "$0")" && pwd)
data="$HOME/Library/Application Support/Blood Wake Recomp"
json=0
next=""
for arg in "$@"; do
    case "$next" in
        data) data=$arg ;;
        progress) [ "$arg" = json ] && json=1 ;;
    esac
    next=""
    case "$arg" in
        --data-dir) next=data ;;
        --data-dir=*) data=${arg#*=} ;;
        --progress) next=progress ;;
        --progress=json) json=1 ;;
    esac
done

# The messages here hold no quotes or backslashes, so they are JSON as they are.
say() {     # step, percent, message
    if [ $json = 1 ]; then printf '{"step": "%s", "pct": %s, "msg": "%s"}\n' "$1" "$2" "$3"
    else printf '[%3s%%] %-8s %s\n' "$2" "$1" "$3"; fi
}
stop() {    # step, message, extra JSON
    if [ $json = 1 ]; then
        printf '{"step": "%s", "pct": 0, "msg": "%s", "error": true, "exit": 3%s}\n' "$1" "$2" "${3:-}"
    else printf '%s\n' "$2" >&2; fi
    exit 3
}

if [ "$(/usr/bin/uname -s)" != Darwin ]; then
    stop check "This installs on macOS only."
fi
if [ "$(/usr/sbin/sysctl -in hw.optional.arm64)" != 1 ]; then
    stop check "This needs a Mac with Apple Silicon (M1 or newer). Intel Macs are not supported."
fi
if [ "$(/usr/bin/sw_vers -productVersion | /usr/bin/cut -d. -f1)" -lt $MIN_MACOS ]; then
    stop check "This needs macOS $MIN_MACOS or newer."
fi

# Asked this way because clang and xcrun themselves open Apple's install window.
developer=$(/usr/bin/xcode-select -p 2>/dev/null) || developer=""
if [ -n "${BW_SETUP_TEST_NO_TOOLS:-}" ] ||
   { [ ! -x "$developer/usr/bin/clang" ] &&
     [ ! -x "$developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang" ]; }; then
    stop check "Apple's Command Line Tools are needed. Install them with: xcode-select --install" ', "need": "tools"'
fi

python="$data/tools/python/bin/python3.13"
if [ "$(/bin/cat "$data/tools/python/.sha256" 2>/dev/null)" != $PY_SHA256 ]; then
    say python 0 "downloading Python $PY_VERSION"
    # A folder that is not this installer's is refused before anything is put in it.
    if [ -d "$data" ] && [ -n "$(/bin/ls -A "$data")" ] && [ ! -f "$data/bloodwake-setup.json" ]; then
        stop check "The install folder already holds something else. Choose an empty one with --data-dir."
    fi
    /bin/mkdir -p "$data/tools" && printf '{}\n' > "$data/bloodwake-setup.json.new" &&
        { [ -f "$data/bloodwake-setup.json" ] || /bin/mv "$data/bloodwake-setup.json.new" "$data/bloodwake-setup.json"; } ||
        stop python "The install folder could not be written."
    /bin/rm -f "$data/bloodwake-setup.json.new"
    work=$(/usr/bin/mktemp -d "$data/tools/python-new.XXXXXX") || stop python "The install folder could not be written."
    trap '/bin/rm -rf "$work"' EXIT
    /usr/bin/curl --fail --location --silent --show-error --proto '=https' --retry 3 \
        --output "$work/python.tar.gz" "$PY_URL" ||
        stop python "Python could not be downloaded. Check the internet connection and try again."
    if [ "$(/usr/bin/shasum -a 256 "$work/python.tar.gz" | /usr/bin/cut -d' ' -f1)" != $PY_SHA256 ]; then
        stop python "The Python download is not the expected file, so it was not used. Try again."
    fi
    /usr/bin/tar -xzf "$work/python.tar.gz" -C "$work" && printf '%s' $PY_SHA256 > "$work/python/.sha256" &&
        /bin/rm -rf "$data/tools/python" && /bin/mv "$work/python" "$data/tools/python" ||
        stop python "Python could not be unpacked. Check the free disk space."
    /bin/rm -rf "$work"
    trap - EXIT
fi

exec "$python" -I -u -B "$here/mac_setup.py" "$@"
