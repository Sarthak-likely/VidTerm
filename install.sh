#!/usr/bin/env bash
# Install VidTerm globally (or under a custom prefix) with its bundled engine.
#
#   ./install.sh                 install under /usr/local (uses sudo if needed)
#   ./install.sh --user          install under ~/.local (no sudo)
#   ./install.sh --prefix DIR    install under DIR
#   ./install.sh --uninstall     remove the installed editor
#
# The executable keeps its dependencies in PREFIX/lib/vidterm so the bundled
# Vidterminal engine is found relative to the real binary, even through the
# PREFIX/bin/vidterm symlink.
set -euo pipefail

APP=vidterm
SRC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)

PREFIX="${PREFIX:-/usr/local}"
DESTDIR="${DESTDIR:-}"
BUILD=1
DOCTOR=1
NARRATION=0
UNINSTALL=0

die() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }
say() { printf '[install] %s\n' "$*"; }

usage() {
    cat <<'EOF'
Install VidTerm with its bundled Vidterminal engine.

Usage: ./install.sh [options]

Options:
  --prefix DIR       install under DIR (default: /usr/local)
  --user             install under ~/.local without sudo
  --system           install under /usr/local (default)
  --no-build         use the existing ./vidterm instead of running make
  --no-doctor        skip the post-install audit
  --with-narration   also set up optional Supertonic narration
  --uninstall        remove the installed editor
  -h, --help         show this help

Environment:
  PREFIX=/path       same as --prefix
  DESTDIR=/path      stage files for packaging; the runtime prefix is unchanged
  CC, CFLAGS         forwarded to make when building

The bundled dependencies are required at runtime and are installed next to the
binary in PREFIX/lib/vidterm. User settings live in ~/.config/vidterm and are
never touched by this script.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --prefix)
            [ $# -ge 2 ] || die "--prefix needs a directory"
            PREFIX=$2; shift ;;
        --prefix=*) PREFIX=${1#--prefix=} ;;
        --user) [ -n "${HOME:-}" ] || die "--user needs HOME to be set"; PREFIX="$HOME/.local" ;;
        --system) PREFIX=/usr/local ;;
        --no-build) BUILD=0 ;;
        --no-doctor) DOCTOR=0 ;;
        --with-narration) NARRATION=1 ;;
        --uninstall) UNINSTALL=1 ;;
        *) die "unknown option: $1 (try --help)" ;;
    esac
    shift
done

case "$PREFIX" in
    /*) ;;
    *) die "prefix must be an absolute path: $PREFIX" ;;
esac

INSTALL_ROOT="${DESTDIR}${PREFIX}"
LIBDIR="$PREFIX/lib/vidterm"

# Decide whether writing to the prefix needs root.
SUDO=()
need_root() {
    [ -n "$DESTDIR" ] && return 1
    [ "$(id -u)" -eq 0 ] && return 1
    local d
    for d in "$PREFIX/bin" "$PREFIX/lib" "$PREFIX/share/doc"; do
        if [ -e "$d" ] && [ ! -w "$d" ]; then return 0; fi
    done
    d=$PREFIX
    while [ ! -e "$d" ]; do
        local parent
        parent=$(dirname -- "$d")
        [ "$parent" = "$d" ] && break
        d=$parent
    done
    [ -w "$d" ] && return 1
    return 0
}
if need_root; then
    command -v sudo >/dev/null 2>&1 || die "$PREFIX is not writable and sudo is unavailable; try --user"
    SUDO=(sudo)
    say "using sudo to write to $PREFIX"
fi
as_root() {
    if [ ${#SUDO[@]} -gt 0 ]; then "${SUDO[@]}" "$@"; else "$@"; fi
}

if [ "$UNINSTALL" = 1 ]; then
    say "removing $INSTALL_ROOT/lib/vidterm"
    as_root rm -rf "$LIBDIR"
    as_root rm -f "$INSTALL_ROOT/bin/$APP"
    as_root rm -rf "$INSTALL_ROOT/share/doc/$APP"
    say "removed the editor; settings in ${XDG_CONFIG_HOME:-$HOME/.config}/$APP were kept"
    exit 0
fi

[ -f "$SRC_DIR/vidterm.c" ] || die "run this script from the VidTerm checkout"
[ -d "$SRC_DIR/dependencies/vidterminal" ] || die "dependencies/vidterminal is missing from the checkout"

if [ "$BUILD" = 1 ]; then
    command -v make >/dev/null 2>&1 || die "make is required; install it or pass --no-build"
    say "building $APP"
    ( cd "$SRC_DIR" && make )
fi
[ -x "$SRC_DIR/$APP" ] || die "$SRC_DIR/$APP is missing; run make first or drop --no-build"

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/vidterm-install.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT INT TERM
mkdir -p "$STAGE/lib/vidterm" "$STAGE/bin" "$STAGE/share/doc/$APP"

say "staging files"
install -m 0755 "$SRC_DIR/$APP" "$STAGE/lib/vidterm/$APP"

# Copy the engine and the small sources it needs. The speech model is a
# per-user cache and is not part of a global install.
if command -v rsync >/dev/null 2>&1; then
    rsync -a \
        --exclude='vidterminal/supertonic/model/' \
        --exclude='__pycache__/' \
        --exclude='*.pyc' \
        "$SRC_DIR/dependencies/" "$STAGE/lib/vidterm/dependencies/"
else
    tar -C "$SRC_DIR" -cf - dependencies | tar -C "$STAGE/lib/vidterm" -xf -
fi
rm -rf "$STAGE/lib/vidterm/dependencies/vidterminal/supertonic/model"
find "$STAGE/lib/vidterm/dependencies" -type d -name __pycache__ -prune -exec rm -rf {} + 2>/dev/null || true
find "$STAGE/lib/vidterm/dependencies" -type f -name '*.pyc' -delete 2>/dev/null || true

if [ -f "$SRC_DIR/README.md" ]; then
    install -m 0644 "$SRC_DIR/README.md" "$STAGE/share/doc/$APP/README.md"
fi
if [ -f "$SRC_DIR/storyboard.film" ]; then
    install -m 0644 "$SRC_DIR/storyboard.film" "$STAGE/share/doc/$APP/storyboard.film"
fi
ln -s "$LIBDIR/$APP" "$STAGE/bin/$APP"

say "installing to $INSTALL_ROOT"
as_root mkdir -p "$INSTALL_ROOT/lib" "$INSTALL_ROOT/bin" "$INSTALL_ROOT/share/doc"
as_root rm -rf "$INSTALL_ROOT/lib/vidterm" "$INSTALL_ROOT/share/doc/$APP"
as_root mkdir -p "$INSTALL_ROOT/lib/vidterm" "$INSTALL_ROOT/share/doc/$APP"
as_root cp -R "$STAGE/lib/vidterm/." "$INSTALL_ROOT/lib/vidterm/"
as_root cp -R "$STAGE/share/doc/$APP/." "$INSTALL_ROOT/share/doc/$APP/"
as_root ln -sfn "$LIBDIR/$APP" "$INSTALL_ROOT/bin/$APP"
[ -f "$INSTALL_ROOT/lib/vidterm/dependencies/vidterminal/vidterminal.py" ] ||
    die "the bundled engine was not installed"

if [ "$NARRATION" = 1 ] && [ -z "$DESTDIR" ]; then
    say "setting up optional Supertonic narration"
    if ! bash "$INSTALL_ROOT/lib/vidterm/dependencies/vidterminal/supertonic/setup.sh"; then
        say "narration setup did not finish; the editor itself is installed"
    fi
fi

say "installed $APP to $INSTALL_ROOT/bin/$APP"
if [ -z "$DESTDIR" ] && [ "$DOCTOR" = 1 ]; then
    printf '\n'
    doctor_status=0
    doctor_out=$(env -u VIDTERMINAL XDG_CONFIG_HOME="$STAGE/doctor-config" \
        "$INSTALL_ROOT/bin/$APP" --doctor 2>&1) || doctor_status=$?
    printf '%s\n' "$doctor_out"
    if [ "$doctor_status" -ne 0 ]; then
        printf '\n'
        say "the editor is installed, but the audit found tools or features to fix"
    fi
    case "$doctor_out" in
        *"(bundled)"*) ;;
        *) say "warning: the installed executable did not resolve its bundled engine" ;;
    esac
fi

printf '\n'
case ":$PATH:" in
    *":$PREFIX/bin:"*) ;;
    *) say "add $PREFIX/bin to PATH to run '$APP' from anywhere" ;;
esac
say "try: $APP --doctor"
say "open the sample: $APP \"$INSTALL_ROOT/share/doc/$APP/storyboard.film\""
