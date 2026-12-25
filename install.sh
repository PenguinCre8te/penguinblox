#!/usr/bin/env bash
# PenguinBlox installer.
#
#   curl -fsSL https://raw.githubusercontent.com/PenguinCre8te/penguinblox/main/install.sh | bash
#
# Builds the client from source (fetch the Roblox APK -> extract -> patch the
# ELF -> build the loader), then installs the runtime to /opt/penguinblox and
# registers the roblox:// scheme handler so xdg-open routes Roblox links here.
#
# Per-user state lives in the XDG directories, never in /opt:
#   ~/.local/share/penguinblox   session, engine files, caches, screenshots
#   ~/.config/penguinblox        config.toml (optional override)
#   ~/.cache/penguinblox         downloaded runtime inputs
#
# Environment:
#   PBX_PREFIX      install prefix            (default /opt/penguinblox)
#   PBX_BUILD_DIR   where to clone/build      (default ~/.cache/penguinblox-src)
#   PBX_APK_FILE    manually downloaded Roblox APK/APKM
#   PBX_SKIP_APT=1  do not apt-get install missing build dependencies
set -euo pipefail

PREFIX="${PBX_PREFIX:-/opt/penguinblox}"
BUILD_DIR="${PBX_BUILD_DIR:-$HOME/.cache/penguinblox-src}"
REPO="https://github.com/PenguinCre8te/penguinblox.git"
if [ -n "${PBX_APK_FILE:-}" ]; then
    PBX_APK_FILE="$(realpath "$PBX_APK_FILE")"
    export PBX_APK_FILE
fi

say() { printf '\n\033[1m==> %s\033[0m\n' "$*"; }
die() { printf 'install: %s\n' "$*" >&2; exit 1; }

case "$(uname -m)" in
    aarch64|x86_64) ;;
    *) die "PenguinBlox supports aarch64 and x86_64 hosts (got $(uname -m))" ;;
esac

# --- build dependencies -----------------------------------------------------
# The loader needs Wayland/X11/Freetype/Pulse and a JDK (CMake requires
# jni.h under /usr/lib/jvm); the embedded browser (GTK4 + WebKitGTK 6.0)
# is optional - without it the client falls back to xdg-open.
have() { command -v "$1" >/dev/null 2>&1; }
need_pkgconfig() { ! pkg-config --exists "$@" 2>/dev/null; }

missing=()
for tool in git cmake python3 pkg-config; do have "$tool" || missing+=("$tool"); done
if have pkg-config; then
    need_pkgconfig wayland-client wayland-egl && missing+=("wayland")
    need_pkgconfig x11 && missing+=("x11")
    need_pkgconfig freetype2 && missing+=("freetype")
    need_pkgconfig libpulse-simple && missing+=("pulseaudio")
fi
ls /usr/lib/jvm/*/include/jni.h >/dev/null 2>&1 || missing+=("jdk")

if [ "${#missing[@]}" -gt 0 ] && [ "${PBX_SKIP_APT:-0}" != "1" ] && have apt-get; then
    say "installing build dependencies (${missing[*]})"
    sudo apt-get update -qq
    sudo apt-get install -y -qq \
        git cmake build-essential pkg-config python3 \
        libwayland-dev wayland-protocols libx11-dev libfreetype-dev libpulse-dev \
        libegl1 libgles2 \
        libgtk-4-dev libwebkitgtk-6.0-dev libsoup-3.0-dev \
        default-jdk-headless xdg-utils
fi

for tool in git cmake python3 pkg-config; do have "$tool" || die "missing $tool (install it, or rerun with PBX_SKIP_APT=1 after installing by hand)"; done
if have pkg-config; then
    pkg-config --exists wayland-client wayland-egl || die "missing Wayland dev packages (libwayland-dev wayland-protocols)"
    pkg-config --exists x11 || die "missing libx11-dev"
    pkg-config --exists freetype2 || die "missing libfreetype-dev"
    pkg-config --exists libpulse-simple || die "missing libpulse-dev"
fi
ls /usr/lib/jvm/*/include/jni.h >/dev/null 2>&1 || die "missing JDK (jni.h not found under /usr/lib/jvm - install default-jdk-headless)"

# --- source tree ------------------------------------------------------------
if [ -x "./pbx" ] && [ -d "./runtime" ]; then
    say "building from the current checkout ($(pwd))"
    SRC="$(pwd)"
else
    say "cloning into $BUILD_DIR"
    if [ -d "$BUILD_DIR/.git" ]; then
        git -C "$BUILD_DIR" fetch --depth 1 origin main
        git -C "$BUILD_DIR" reset --hard origin/main
    else
        mkdir -p "$(dirname "$BUILD_DIR")"
        git clone --depth 1 "$REPO" "$BUILD_DIR"
    fi
    SRC="$BUILD_DIR"
fi

# --- pipeline: fetch APK, extract, patch, build, compat check ---------------
say "running the build pipeline (./pbx all)"
( cd "$SRC" && ./pbx all )

# --- runtime files ----------------------------------------------------------
say "installing to $PREFIX"
# Escalate only when the prefix (or its parent) is not writable - keeps test
# installs like PBX_PREFIX=$HOME/opt/prompt-free, and /opt installs working.
if [ "$(id -u)" = "0" ] || [ -w "$PREFIX" ] || [ -w "$(dirname "$PREFIX")" ]; then
    SUDO=""
else
    SUDO="sudo"
fi
sb() { $SUDO "$@"; }

sb mkdir -p "$PREFIX/workspace/bin" "$PREFIX/workspace/compat" \
            "$PREFIX/workspace/patched" "$PREFIX/workspace/apk"
sb cp "$SRC/pbx" "$PREFIX/pbx"
sb cp -r "$SRC/tools" "$PREFIX/tools"
sb cp -r "$SRC/config" "$PREFIX/config"
sb cp "$SRC/workspace/bin/loader" "$PREFIX/workspace/bin/"
[ -f "$SRC/workspace/bin/pbx-browser" ] && sb cp "$SRC/workspace/bin/pbx-browser" "$PREFIX/workspace/bin/"
# compat entries are symlinks: the engine's own shims (relative links into
# build/shims) ship as real files, links to system libs stay links.
for f in "$SRC"/workspace/compat/*; do
    base=$(basename "$f")
    case "$(readlink "$f" 2>/dev/null || echo x)" in
        /*) sb cp -P "$f" "$PREFIX/workspace/compat/$base" ;;
        *)  sb cp -L "$f" "$PREFIX/workspace/compat/$base" ;;
    esac
done
# Only the per-ABI libs the loader dlopens; the root libroblox.so is the patch
# cache (a build input) and would double the installed size.
sb mkdir -p "$PREFIX/workspace/patched"
sb cp -r "$SRC/workspace/patched/lib" "$PREFIX/workspace/patched/"
# The engine reads the APK's assets and versionName at runtime; pristine native
# libs under workspace/apk/lib are build inputs only and stay behind.
sb cp -r "$SRC/workspace/apk/assets" "$PREFIX/workspace/apk/assets"
sb cp "$SRC/workspace/apk/AndroidManifest.xml" "$PREFIX/workspace/apk/"
sb ln -sfn assets/android "$PREFIX/workspace/apk/android"
sb chmod -R a+rX "$PREFIX"
sb touch "$PREFIX/.pbx-install"          # marks the tree read-only: pbx then
                                         # sends all writes to the XDG dirs
# Global `penguinblox` command. /usr/local/bin first, else the per-user
# ~/.local/bin (always on PATH via the session environment, and needs no
# root).  The desktop entries below use the absolute $PREFIX/pbx path anyway,
# so the launcher never depends on PATH.
mkdir -p "$HOME/.local/bin"
if ln -sfn "$PREFIX/pbx" /usr/local/bin/penguinblox 2>/dev/null; then
    BIN_LINK=/usr/local/bin/penguinblox
elif sudo -n ln -sfn "$PREFIX/pbx" /usr/local/bin/penguinblox 2>/dev/null; then
    BIN_LINK=/usr/local/bin/penguinblox
else
    ln -sfn "$PREFIX/pbx" "$HOME/.local/bin/penguinblox"
    BIN_LINK=$HOME/.local/bin/penguinblox
fi

# --- per-user integration (no root) -----------------------------------------
say "registering the desktop entry and the roblox:// handler"
XDG_DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-$HOME/.config}"
mkdir -p "$XDG_DATA_HOME/applications" "$XDG_DATA_HOME/icons/hicolor/scalable/apps" \
         "$XDG_CONFIG_HOME/penguinblox" "$HOME/.local/share/penguinblox"
# Rewrite Exec/TryExec to the absolute installed path: desktop sessions do not
# reliably inherit ~/.local/bin, so the launcher must not depend on PATH.
for d in penguinblox.desktop penguinblox-roblox-scheme.desktop; do
    sed -e "s|^Exec=penguinblox |Exec=$PREFIX/pbx |" -e "s|^TryExec=.*|TryExec=$PREFIX/pbx|" \
        "$SRC/desktop/$d" > "$XDG_DATA_HOME/applications/$d"
done
cp "$SRC/desktop/penguinblox.svg" "$XDG_DATA_HOME/icons/hicolor/scalable/apps/"
if have xdg-mime; then
    xdg-mime default penguinblox.desktop x-scheme-handler/roblox >/dev/null 2>&1 || true
    xdg-mime default penguinblox.desktop x-scheme-handler/robloxmobile >/dev/null 2>&1 || true
fi
if have update-desktop-database; then
    update-desktop-database "$XDG_DATA_HOME/applications" >/dev/null 2>&1 || true
fi
if have gtk-update-icon-cache; then
    gtk-update-icon-cache -q -t "$XDG_DATA_HOME/icons/hicolor" >/dev/null 2>&1 || true
fi
# A starter config to edit; pbx also works without it (packaged defaults).
if [ ! -f "$XDG_CONFIG_HOME/penguinblox/config.toml" ]; then
    cp "$SRC/config/config.toml" "$XDG_CONFIG_HOME/penguinblox/config.toml"
fi

say "done"
cat <<EOF
PenguinBlox is installed.

  penguinblox login        store a .ROBLOSECURITY session (one time)
  penguinblox run          open the client window
  penguinblox open <url>   join the experience a roblox:// link names
  penguinblox --help       every subcommand (shot, tap, join, ...)

  app:      $PREFIX
  command:  $BIN_LINK
  roblox:// links anywhere on the system now open with PenguinBlox
  (xdg-open -> $PREFIX/pbx open)
  config:   $XDG_CONFIG_HOME/penguinblox/config.toml
  data:     ~/.local/share/penguinblox
EOF
