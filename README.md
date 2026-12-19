# PenguinBlox

Run the Roblox Android client natively on desktop Linux using a matching Android
ABI (the default configuration is x86_64).

PenguinBlox does not emulate Android. It loads the **real** `libroblox.so`
from the official APK into a normal glibc process and supplies the missing
Android pieces as shims: a fake JNI layer, Bionic → glibc compatibility
wrappers, the platform libraries (`ANativeWindow`, `AAssetManager`, OpenSLES,
MediaNDK, `liblog`), an EGL interposer, and a Wayland/X11 window + input layer.
The APK is only ever read.

The client boots its own UI, logs in with a stored session cookie, joins live
games, renders through Mesa (OpenGL ES 3), accepts mouse/keyboard input, and
plays game audio through PulseAudio.

## Requirements

* x86_64 or aarch64 Linux with glibc (developed on Ubuntu 25.04, Mesa 25.2, KDE/Wayland;
  also verified on x86_64 Ubuntu 24.04, see below)
* `git`, `cmake`, a C compiler, `pkg-config`, `python3`
* a JDK — CMake requires `jni.h` under `/usr/lib/jvm`
  (`default-jdk-headless` on Debian/Ubuntu)
* `libwayland-dev`, `wayland-protocols`, `libx11-dev`, `libfreetype-dev`,
  `libpulse-dev`
* optional, for the embedded browser: `libgtk-4-dev`,
  `libwebkitgtk-6.0-dev`, `libsoup-3.0-dev` (without them the client falls
  back to `xdg-open`)
* optional, for `./pbx shot`: ImageMagick (`convert`)
* an EGL/GLES driver (Mesa is fine; `libegl1` + `libgles2` on Debian/Ubuntu)
* Wayland (preferred) or X11 (`libX11` + Xwayland or a real X server)

## Install

```sh
./install.sh         # build + install to /opt/penguinblox, add a launcher
```

`install.sh` builds the client, installs it read-only under `/opt/penguinblox`
(override with `PBX_PREFIX=…`, e.g. `~/.local/lib/penguinblox` for a user-level
install without sudo), and registers a desktop launcher plus the `roblox://`
scheme handler. All per-user state goes to `~/.local/share/penguinblox`,
`~/.cache/penguinblox` and `~/.config/penguinblox`. There is also a one-liner:

```sh
curl -fsSL https://raw.githubusercontent.com/PenguinCre8te/penguinblox/main/install.sh | bash
```

After that `penguinblox login`, `penguinblox run` and `penguinblox open <url>`
work from anywhere, and Roblox links open in PenguinBlox.

## Build and run

```sh
make                 # fetch -> extract -> patch -> build -> compat check
./pbx login          # store a .ROBLOSECURITY session (one time)
./pbx run            # open the client window
```

`make run` builds if needed and launches in one step. Useful extras:

```sh
./pbx run --size 1600x900   # window size (default 1280x720)
./pbx join 1818             # boot straight into a place
./pbx open 'roblox://experiences/start?placeId=1818'   # what the scheme handler runs
./pbx open 'roblox://navigation/takeover?page=roblox-replay'  # app navigation link
./pbx shot                  # save the current frame
./pbx tap 485,50            # click at window coordinates
./pbx type "hello"          # type into the focused field
./pbx wheel -3              # scroll
```

The desktop UI profile is the default; touch/mobile is a config switch.
Architecture, bring-up sequence, configuration, reverse-engineering notes and
troubleshooting live in [implementation.md](implementation.md).

`./pbx status` shows which pipeline artefacts exist (APK cached/extracted/
patched, compat dir, loader, compat report) and whether a session is stored.
`./pbx all` runs fetch → extract → patch → build → compat → check in order,
and `./pbx probe` dlopens the engine and runs `JNI_OnLoad` without opening a
window, which is a quick smoke test before `./pbx run`.

## Verified on x86_64

Verified 2026-12-22 on x86_64 Ubuntu 24.04 (GCC 13.3, Mesa llvmpipe, no GPU)
with the Roblox APK **2.750.2046-25104** (base + `config.x86_64` split):

* `./pbx build` succeeds, `./pbx check` passes (1,065 undefined symbols,
  0 unresolved), and `./pbx probe` passes.
* `./pbx run` boots to the signed-out Roblox landing page (Create Account /
  Sign In). Logging in still needs `./pbx login` with your own session.

2.750 links `libGLESv2.so` directly and references `ALooper_wake`,
`AMediaCodec_createCodecByName` and the `AImageReader`/`AImage`/
`AHardwareBuffer` surface, so the shims provide those (codec/camera
creation fails gracefully) and `tools/gen_compat.py` aliases
`libGLESv2.so` to Mesa's `libGLESv2.so.2` in the compat dir.

One x86_64-specific detail: Bionic exports `__stack_chk_guard` and the
x86_64 engine references it directly, but x86_64 glibc does not export it
(aarch64 glibc does). The loader provides it from
`runtime/loader/bionic_compat.c`, randomised at startup like Bionic.

## Running headless

`./pbx run` needs a display; with neither Wayland nor X11 available it exits
with an error instead of opening a window. On a headless machine, run it
under Xvfb with software rendering:

```sh
LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a -s "-screen 0 1280x720x24" ./pbx run
```

This boots and renders through Mesa's llvmpipe (OpenGL ES 3.2), but expect it
to be slow in-game without a GPU.

## If APK fetching is blocked

`./pbx fetch` tries, in order: a local APK in the repository root matching
`com.roblox.client_*`, the configured APKMirror download URL, an APKMirror
scrape, then `$PBX_APK_URL`. Some networks get a Cloudflare 403 from
APKMirror, in which case fetch fails even though the URL is correct.

Workaround: download the APK yourself, verify it is genuinely signed by
Roblox Corporation (for example with `apksigner verify --print-certs`) and
that its published hashes match, then place it in the repository root as
`com.roblox.client_<version>_x86_64.apk` (matching your configured ABI) and
run `./pbx fetch` again — it will adopt the local file. The APK is only ever
read, never modified.
