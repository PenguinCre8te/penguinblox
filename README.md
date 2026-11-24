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

* x86_64 or aarch64 Linux with glibc (developed on Ubuntu 25.04, Mesa 25.2, KDE/Wayland)
* `cmake`, a C compiler, `python3`
* `libwayland-dev`, `wayland-protocols`, `libx11-dev`, `libfreetype-dev`,
  `libpulse-dev`
* an EGL/GLES driver (Mesa is fine)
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
./pbx shot                  # save the current frame
./pbx tap 485,50            # click at window coordinates
./pbx type "hello"          # type into the focused field
./pbx wheel -3              # scroll
```

The desktop UI profile is the default; touch/mobile is a config switch.
Architecture, bring-up sequence, configuration, reverse-engineering notes and
troubleshooting live in [implementation.md](implementation.md).
