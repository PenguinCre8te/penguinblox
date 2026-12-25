# PenguinBlox — implementation notes

How the loader works: bring-up sequence, the shims, configuration, reverse
engineering notes and troubleshooting. For the short version, see
[README.md](README.md).

Run the Roblox Android client natively on aarch64 (ARM64) desktop Linux.

`libroblox.so` is a Bionic/Android ELF that expects a Dalvik VM, an Android
`Surface`/EGL stack and the Android platform libraries. PenguinBlox does not
emulate Android: it loads the **real engine** into a normal glibc process and
supplies the missing pieces as shims —

* a **fake JNI** (JavaVM/JNIEnv tables, class/method/field registry) so the
  engine's `Java_*` natives run against a stand-in Java layer,
* **Bionic → glibc compatibility wrappers** for the libc surface Bionic apps
  actually use (`__sF`, `__fread_chk`, `sysconf`, pthread/TLS, linker globals…),
* **Android platform shims** for `ANativeWindow`, `AAssetManager`, `ALooper`,
  OpenSLES, MediaNDK, OpenMAXAL and `liblog`,
* an **EGL interposer** that unwraps the engine's `ANativeWindow` into the
  backend's native surface (`wl_egl_window` on Wayland, `Window` on X11),
* a **window + input layer** that binds the engine to a real Wayland/X11 window
  and feeds the engine's exported input natives.

The APK is only ever read: the original `libroblox.so` is kept pristine and a
copy with neutralised version references is what actually gets loaded.

## Status

| Phase | What | State |
|---|---|---|
| P0 | APK fetch/extract/patch + symbol audit | done |
| P1 | `dlopen` of the engine under glibc (`./pbx check` passes) | done |
| P2 | Engine boots under the fake JVM (own logs/state written) | done |
| P3 | **First frame**: Roblox window renders the live UI | done |
| P4 | Input (touch/mouse/keyboard), dumps, docs | done |
| P5 | Engine HTTP (DNS + trust store) | done — see *Engine HTTP* |
| P6 | Lua app bring-up: login + **home page** | done — see *Logging in* |
| P7 | **Join a game** from the loader (`./pbx join`) | done — see *Joining a game* |
| P8 | Real desktop window: titlebar, resize, HiDPI scaling | done — see *Window & scaling* |
| P9 | WebView: page URLs open in the embedded in-app browser (xdg-open fallback) | done — see *Web pages* |
| P10 | Desktop UI: desktop device profile, keyboard/mouse, cursor & scroll tuning | in progress — see *Device profile* |
| P11 | Embedded browser: the verification challenge calls back | done — see *Web pages* |
| P12 | Play button launches through the app's message bus | done — see *Joining a game* |
| P13 | Leaving a game restores a live app shell | done — see *Joining a game* |
| P14 | Audio output through FMOD's Java `AudioDevice` over PulseAudio | done — see *Audio* |
| P15 | Text overlay in every TextBox (search bar, in-game chat, …) | done — see *Input* |
| P16 | Installable app: XDG layout, desktop launcher, `roblox://` handler | done — see *Installing* |
| P17 | Plain place joins pick a public server (matchmaking is broken) | done — see *Joining a game* |

`./pbx run` boots the engine through the full bring-up sequence: the window
appears, the app shell starts, the DataModel loads
(`rbxasset://places/Mobile.rbxl`), the Lua VM runs (`ScriptContext` executes
`LuaAppStarterScript`) and HTTPS requests to `users.roblox.com`,
`apis.roblox.com`, `assetdelivery.roblox.com`, `thumbnails.roblox.com` and the
CDN all complete. Input is wired up: synthetic pointer events reach the
engine's exported `nativePassInput`.

With a valid session (see *Logging in*) the shell authenticates, leaves its
`LoginNative` route and renders the **logged-in home page** — navigation rail,
search, avatar, the friends list with thumbnails. `./pbx join <placeId>` then
takes that same client straight into a live game server (see *Joining a
game*); the engine authenticates, spawns the avatar and renders the world with
a working leaderboard, health bar and touch controls.


## Quickstart

```sh
make            # fetch -> extract -> patch -> build -> compat -> check
make run        # build (if needed) + launch the game window
```

or directly:

```sh
./pbx all                  # the whole pipeline, no launch
./pbx login                # store a .ROBLOSECURITY session (see Logging in)
./pbx run                  # launch (home page)
./pbx run --size 1920x1080 # extra args go to the loader
./pbx join 1818            # boot straight into a place (no UI clicking)
./pbx shot                 # grab the running window -> workspace/data/shots/latest.png
./pbx tap 427,253          # click at window pixel (x,y) in the running window
./pbx type "hello"         # type into the focused text box
./pbx wheel -3             # scroll at the current pointer
./pbx eval 'document.title' # run JS in the embedded page (debug aid)
./pbx scan Game.launch      # dump loader memory around a string (debug aid)
./pbx probe                # dlopen + JNI_OnLoad only, no window
./pbx inspect              # list JNI entry points of the patched engine
./pbx status | clean
```

Download a Roblox APK/APKM manually and place it in the checkout, or set
`PBX_APK_FILE` to its path. `./pbx all` selects and prepares it; no APK is
downloaded automatically.

Roblox 2.751.1590 (Samsung Galaxy APK, arm64) reached Home with an existing
session in a 35-second run. Android image-reader and hardware codec creation
remain unsupported by the Linux media shim; they fail rather than providing
video decoding. The WebView subsystem hook is specific to verified builds.

### Requirements

* aarch64 Linux with glibc (developed on Ubuntu 25.04, Mesa 25.2, KDE/Wayland)
* `cmake`, a C/C++ compiler, `python3`, `zlib`, `libwayland-client`
* an EGL/GLES driver (Mesa is fine; the Adreno `msm` driver is what the
  reference machine uses)
* for audio output: `libpulse` (`libpulse-simple` pkg-config module)
* for X11: `libX11` + Xwayland or a real X server

## Installing (desktop integration)

```sh
./install.sh                      # build + install to /opt/penguinblox (sudo)
PBX_PREFIX=~/.local/lib/penguinblox ./install.sh   # user-level, no sudo
```

or straight from the network:

```sh
curl -fsSL https://raw.githubusercontent.com/PenguinCre8te/penguinblox/main/install.sh | bash
```

`install.sh` runs the normal pipeline (`./pbx all`), copies the runtime to
`$PBX_PREFIX` (default `/opt/penguinblox`), drops a `.pbx-install` marker and
links a `penguinblox` command. From then on the application tree is read-only
and all state lives in the XDG directories:

| Path | Contents |
|---|---|
| `~/.local/share/penguinblox` | `.ROBLOSECURITY`/account files, engine files + logs, cached app data, screenshots |
| `~/.cache/penguinblox` | downloaded runtime inputs (client-settings document) |
| `~/.config/penguinblox/config.toml` | user override of the packaged config (created from `config/config.toml`) |

The marker is what switches `tools/common.py` and the loader over: in a checkout
they use `workspace/data` and `workspace/cache`, installed they use the XDG
roots. `PBX_DATA_DIR`, `PBX_CACHE_DIR` and `PBX_CONFIG` override them explicitly
(handy for side-by-side test installs). The loader receives `PBX_DATA_DIR` from
the CLI, so a running client and `./pbx tap`/`shot`/`open` always agree on the
directory.

**Desktop launcher.** The installer registers, under
`$XDG_DATA_HOME/applications`:

* `penguinblox.desktop` — name/comment/icon (`penguinblox.svg` installed into
  the hicolor theme), category Game, `Keywords`, and `StartupWMClass`. The
  window publishes the matching identity: Wayland
  `xdg_toplevel.set_app_id("penguinblox")` and X11
  `WM_CLASS = penguinblox/PenguinBlox`, so the shell groups the window with the
  launcher. `Exec`/`TryExec` are rewritten to the absolute `$PREFIX/pbx` because
  a desktop session does not reliably inherit `~/.local/bin`. The entry
  advertises `x-scheme-handler/roblox` and `x-scheme-handler/robloxmobile` and
  uses `penguinblox open %u`; without a URL, `open` starts the client normally.
* `penguinblox-roblox-scheme.desktop` — a compatible hidden link handler for
  existing desktop associations. New installs register `penguinblox.desktop`.

`desktop-file-validate` accepts both entries. If `/usr/local/bin` is not
writable without a password the `penguinblox` command is linked into
`~/.local/bin` instead; the desktop entries never depend on `PATH`.

**`./pbx open <url>`** parses `roblox://experiences/start?placeId=…&gameId=…&
gameInstanceId=…`, the legacy `roblox://placeId=…`, `robloxmobile://…` and
`https://www.roblox.com/games/start?…` into the `PBX_JOIN_*` variables. If a
client with the same data directory is already running, the URL is queued in
the `.join` request file and drained on the loader's main thread; otherwise a
new client boots straight into the join. Other Roblox-scheme links, such as
`roblox://navigation/takeover?page=roblox-replay`, are delivered to the
engine's `Linking.detectURL` message, matching Android's `LinkingProtocol`.
Cold-start navigation links are held until the Home page becomes interactive.
The engine must still support the requested destination; handing a link to it
does not guarantee the page exists in this APK version.

**A fresh install and `login`.** The app shell decides whether it is signed in
from its own AppStorage mirror (`UserId`, `Username`, `DisplayName`,
`PreviousAccountsList`, …), which on a device the Java account manager writes
after login — not from the cookie jar. `./pbx login` therefore writes those
fields into `files/appData/LocalStorage/appStorage.json`. Before the engine has
run for the first time that file does not exist, so `login` seeds it from
`config/appStorage.fresh.json`, the 7 default keys a real client creates on its
first run (tracked in the repo because `workspace/` is not).

## Architecture

```
 ./pbx  (python orchestrator)
   fetch/extract/patch  -> workspace/{cache,apk,patched}
   build                -> workspace/bin/loader  +  runtime shims
   compat               -> workspace/compat/*.so   (symlinks + shims)

 workspace/bin/loader                                     runtime/
   main.c      argv/env, dirs, dlopen, bootstrap, loop    loader/bionic_compat.c
   jni/fake_jvm.c   JavaVM/JNIEnv tables, registry        shims/libandroid/
   jni/stubs.c      FindClass/GetMethodID/Call*/arrays    shims/libEGL/eglwrap.c
   jni/bootstrap.c  ordered native-call sequence          shims/liblog|OpenSLES|
   jni/app_bridge.c app-shell Java objects/fields         shims/libmediandk|OpenMAXAL
   jni/join.c       StartGameParams + join trigger
   jni/webview.c    Java side of the WebView message bus
   browser.c        embedded-browser plumbing (socketpair, cookie push)
   jni/input.c      window events -> engine input natives
   jni/audio.c      org.fmod.AudioDevice -> PulseAudio (game audio)
   window/wayland.c xdg-shell + xdg-decoration + wl_seat + wl_egl_window
                    + fractional-scale/viewporter   compat_gen (symlinks)
   window/x11.c     X11 fallback: WM hints + pointer/key events
```

Bring-up sequence (`jni/bootstrap.c`, gated by `PBX_BOOT_LEVEL`):

1. `JNI_OnLoad`
2. directory/settings natives (`nativeSetFilesDirectory`, `nativeSetCacheDirectory`,
   `nativeSetBaseUrl`, `nativeSetPreferencesFile`, …) + assets
3. lifecycle (`nativeInitClientSettings`, flag bootstrap, `nativeGameGlobalInit`)
4. app-bridge parameter object (surface + `PlatformParams` fields)
5. app-bridge V2 (`nativeAppBridgeV2InitWithParams` →
   `nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams` →
   `nativeAppBridgeV2StartAppWithParams` → `nativeAppBridgeStartLuaAppDM`)

Reverse-engineering notes that matter if the engine version changes:

* `MarkFlagsLoaded` is triggered by **instruction fingerprint**, not by symbol
  (the symbol is stripped); see `runtime/loader/flags.c`.
* `nativeGameGlobalInit()` must run *before* the V2 app-bridge calls, otherwise
  the DataModel/ContentProvider setup walks a null intrusive pointer and panics.
* The engine reads `PlatformParams` fields **directly by field id**
  (`GetFloatField`/`GetIntField`), so the fake JVM has to serve
  `dpiScale`, `viewportWidthMm`, `viewportHeightMm`, `assetFolderPath`, … from a
  value table — getters alone are not enough.
* `ANativeWindow_fromSurface()` in our shim ignores the Java `Surface` object
  and returns the window the loader bound, which is how the engine ends up
  rendering into the real Wayland/X11 surface.
* The engine's `.rela.dyn` is an **Android `APS2` packed relocation** blob that
  glibc's linker cannot read, so the patcher decodes it and appends a standard
  `Elf64_Rela` array, then retags `DT_ANDROID_RELA` → `DT_RELA`. That append
  extends the last `PT_LOAD` over the file's former section-header table (which
  sits in the `.bss` gap and therefore *must* be zeroed), so the patched engine
  has **no readable section table**. Tools that need its symbols (`./pbx check`,
  `./pbx inspect`) read `DT_SYMTAB`/`DT_STRTAB` through `PT_DYNAMIC` and count
  the table via `DT_GNU_HASH`, not through sections.

## Device profile (desktop UI vs phone UI)

The universal client picks its whole UI from what the platform tells it the
device is, so PenguinBlox answers as a **desktop** by default and the app renders
its desktop layout (side nav rail, mouse-hover menus, no touch affordances).

* **`config/config.toml`**
  ```toml
  [runtime]
  platform = "desktop"   # or "mobile"
  ```
  `PBX_PLATFORM=desktop|mobile` in the environment overrides the config (the
  same override works for `./pbx run`, `./pbx join` and a bare
  `workspace/bin/loader`).
* The profile flips the platform answers the engine reads —
  `Activity.isTouchDevice()` / `isMouseDevice()`, the `PlatformParams` fields —
  **and** the matching input/mouse defaults:

  | | `desktop` (default) | `mobile` |
  |---|---|---|
  | `TouchEnabled` / `MouseEnabled` in Lua | false / true | true / false |
  | density (`dpiScale`) | `1.0` (1 logical px = 1 physical px) | `2.0` |
  | default `PBX_INPUT_MODE` | `mouse` | `touch` |
  | keyboard | on | off |
  | OS pointer | **hidden** (the engine draws its own cursor) | **visible** |

* **The OS cursor.** In the desktop profile the engine paints its own
  cursor textures, so the compositor arrow would be a double cursor: the loader
  hides it (`wl_pointer_set_cursor(…, NULL, …)` on Wayland, a 1×1 transparent
  pixmap cursor on X11). In the `mobile` profile there is no engine cursor, so
  the OS pointer is left alone. `PBX_HIDE_OS_CURSOR=1`/`0` forces either way.
  The run log states what was chosen:
  ```
  [loader] platform=desktop (dpiScale x1.00, os cursor hidden)
  ```
* **Scrolling.** Desktop scroll directions are the *inverse* of Android touch
  drags, and a wheel notch is much larger than a finger flick, so a wheel event
  is sent as `delta × PBX_WHEEL_SIGN × PBX_WHEEL_SCALE` (defaults `-1` and `1/3`).

## Input

The Java client does not forward `android.view.MotionEvent` codes verbatim: its
touch handler (`Lmk/e;->onTouch`) rewrites them into the engine's own input
states before calling the natives, and it divides every coordinate by the
display density. Both facts are reproduced by the loader:

* **Coordinates** are surface-local pixels divided by the reported density
  (`PBX_DPI_SCALE`, default `1.0` on the desktop profile and `2.0` on mobile),
  so with a 900×600 desktop window the engine sees a 900×600 logical space.
  Override with `PBX_INPUT_SCALE`. On a scaled display
  the density the engine is told already includes the compositor's buffer scale
  (see *Window & scaling*), so this mapping is unaffected by HiDPI.
* **Actions**: `ACTION_DOWN` → `0` (*Begin*), `ACTION_MOVE` → `1` (*Change*),
  `ACTION_UP` → `2` (*End*), `ACTION_CANCEL` → `3`. Sending the raw MotionEvent
  codes leaves GUI buttons latched (a press looks like *Begin* + *Change*).
  `PBX_ACTION_MAP="android=engine,…"` overrides individual entries.

`PBX_INPUT_MODE` selects what a pointer does: `mouse` on the desktop profile
(its default), `touch` on the mobile profile, or `both`. Keyboard events are
delivered on the desktop profile (`mobile` leaves them off; `PBX_INPUT_KEYS=1`
or `=0` forces it either way). Wayland/X11 hand the loader a **Linux evdev
scancode** and that is what the engine wants, so it is forwarded unchanged:
`nativePassKeyEvent` looks the key up in its own 128-entry table which is indexed
by scancode (`T[44] → 'z'`, `T[57] → ' '`, `T[1] → ESC`) and maps it to an
internal key plus a character. Translating to `android.view.KeyEvent` codes
instead lands every key on an unrelated one (evdev 44 *is* the Android code 54,
which the engine reads back as `KEY_RIGHTSHIFT`). `PBX_TRACE_INPUT=1` logs every
translated event, and for keys it resolves the engine's own table, so a mistyped
key prints what the engine will actually see:

```
[input] key down=1 scancode=44 meta=0 repeat=0  engine: key=29 char='z'
```

`[runtime] disable_capture_shortcut = true` (the default, including existing
configs without the key) suppresses Roblox's Alt+1 capture shortcut while
still forwarding 1 for gameplay. Set it to `false` to restore that shortcut;
`PBX_DISABLE_CAPTURE_SHORTCUT=0` also overrides it. This only affects the
keyboard shortcut, not captures initiated by game scripts or the capture UI.
Focus loss releases held keys to avoid a stuck Alt. The former
`PBX_BLOCK_CAPTURE` file-deletion workaround is removed; it could delete
existing captures and did not prevent the capture action.

For desktop first person and other centered mouse-lock modes, the loader queries
the engine's `nativeGetMainWindowIsMouseLockedCenter` and locks the Wayland
pointer while the window is focused. Relative motion continues past the window
edge. This requires the compositor's `relative-pointer` and
`pointer-constraints` protocols; otherwise input remains absolute. X11 uses a
pointer grab and recenters while locked. Touch/mobile mode does not grab or
hide the OS cursor.

**Text boxes (the IME).** The Android engine does not read TextBox characters
from key events. Focusing a box calls Java's
`NativeGLJavaInterface.showKeyboard(id, multiline, utf8Text, NativeTextBoxInfo)`
and the Java client (`com.roblox.client.RbxKeyboard`, an `EditText`) hosts the
soft keyboard, pushing edits back with
`NativeGLInterface.syncTextboxTextAndCursorPosition2(text, cursor)` and
`nativePassText(id, text, commit, cursor)` (plus
`nativeReturnPressedFromOnScreenKeyboard(id)` for Enter). The loader implements
the Java half of that contract (`runtime/loader/jni/textinput.c`): it keeps the
focused box's text, runs host keys through a small US-layout editor (shift,
caps, backspace, enter, UTF-8 aware) and syncs the result into the engine.
The engine paints **no glyphs** in a focused box: that is the platform's job
(on Android the `RbxKeyboard` `EditText` sits over the field; the desktop
launchers use a native overlay too), and the engine only keeps the value. So the
loader has to supply the overlay as well:

* `runtime/loader/overlay.c` shapes the IME buffer with FreeType (the APK's
  `content/fonts/Roboto-Regular.ttf`) into an RGBA tile, using the geometry and
  style the engine passes in `NativeTextBoxInfo` — `x/y/width/height/fontSize`
  are logical window units, `textColor` is `0xAARRGGBB`, and `textInputType 5`
  (Password) is masked with bullets. Long values scroll to keep the caret in
  view, and the caret is drawn as part of the tile.
* `runtime/shims/libEGL/eglwrap.c` composites that tile into the engine's back
  buffer just before `eglSwapBuffers`, so it works on Wayland and X11 with no
  extra surface and always lands on top of the engine's frame.

One quirk of the engine's focus flow matters for every field except the login
page: focusing a box produces **two** `showKeyboard` calls. The first carries
the laid-out rect (`326,34 358x36` for the Home search bar); the second is a
re-focus with a fresh id whose `NativeTextBoxInfo` is still all zeroes. An
empty rect is never meaningful, so `textinput.c` keeps the last non-empty rect
together with the field's style (`fontSize` + `textColor`) for
`RECT_REUSE_WINDOW` (3 s) and reuses it when the follow-up arrives empty —
otherwise the second call would switch the overlay off for the rest of the
focus, which is exactly what used to happen outside the login page. A field
with a different style is still treated as a new field.

```
[text] field rect 326,34 358x36 font=20 type=1 color=0xff202227 overlay=1
[text] empty rect, reusing 326,34 358x36
[text] field rect 326,34 358x36 font=20 type=1 color=0xff202227 overlay=1
```

The tile is re-rendered whenever the text, caret or geometry changes, so typed
text now appears per keystroke. Because the overlay owns the painting,
`nativePassText(commit=true)` is no longer needed: that call ends the IME
session (the field blurs), and it used to run on a typing pause. The loader now
never commits unless asked to, which is also what fixes the field losing focus
while typing.

`PBX_TRACE_TEXT=1` logs focus, buffer, pushes and tiles; `PBX_TEXT_COMMIT_MS`
re-enables the idle paint-commit (milliseconds, default off); `PBX_TEXT_IME=0`
disables the shim and leaves keys to the engine.

## Window & scaling

The loader's window is a normal decorated desktop toplevel, not a bare surface.

* **Wayland** (`runtime/loader/window/wayland.c`): on top of `xdg-shell` the
  loader binds `zxdg_decoration_manager_v1` and asks for **server-side
  decorations**, so KWin/GNOME draw a real titlebar with close/minimise/
  maximise, drag and edge-resize (the loader logs the negotiated mode:
  `[wayland] decoration mode: server-side`). A minimum content size of 320×240
  is advertised so the window cannot collapse.
* **X11** (`runtime/loader/window/x11.c`, used under Xwayland or a real X
  session): the window is created undecorated-by-us and the WM decorates it, with
  `WM_CLASS`, `_NET_WM_NAME`, `_NET_WM_PID` and `WM_NORMAL_HINTS` (min size)
  published so it gets a titlebar, taskbar entry and sane resizing.

**Resizing.** The engine caches the surface geometry — it calls
`ANativeWindow_getWidth/Height` and `eglQuerySurface(EGL_WIDTH/HEIGHT)` exactly
once, when the app shell hands it the `Surface`. A compositor-driven resize
therefore leaves it rendering its old layout into the new buffer (visible as
stale bands). On every size change the loader re-issues
`NativeGLInterface.nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams` (the
`Game` variant while a join is active) with the same `Surface`, which is exactly
what the real activity's `SurfaceHolder.Callback.surfaceChanged` path does: the
engine re-reads the geometry, re-lays-out and redraws at the new size.

**Scaling.** The buffer scale is negotiated, not guessed:

* `wl_surface.preferred_buffer_scale` (integer, `wl_compositor` v6) and
  `wp_fractional_scale_manager_v1.preferred_scale` (120ths, with
  `wp_viewporter` mapping the buffer back to the logical size) are both handled;
  the EGL buffer is rendered at `logical × scale`.
* The density handed to the engine (`PlatformParams.dpiScale`) is
  `PBX_DPI_SCALE × bufferScale`, so the engine's logical UI size stays constant
  on a HiDPI output while the render happens at native resolution. Input
  therefore stays a plain `1/PBX_DPI_SCALE` mapping (no per-scale input fudge).

`PBX_TEST_SCALE=<s>` locks the buffer scale to `s` so the HiDPI path can be
exercised on a scale-1 desktop, and `PBX_TEST_RESIZE="<sec>:fullscreen"` (or
`"<sec>:<W>x<H>"`) forces a resize without a mouse. `PBX_TRACE_ANW=1` logs the
geometry handoff.

## Audio

The APK ships no audio library. FMOD is linked into `libroblox.so`, and on
Android its output goes through one of two platform paths, both reached by
calling into the Java half (`org/fmod/FMOD`, `org/fmod/AudioDevice`):

* **AAudio** (`libaaudio.so`, API 26+) — preferred on modern devices;
* **`android.media.AudioTrack`**, wrapped by `org.fmod.AudioDevice`.

The runtime takes the second: AAudio is a *platform* library that an APK never
ships, so the loader answers `FMOD.supportsAAudio() = false` and implements
`AudioDevice` over PulseAudio (`runtime/loader/jni/audio.c`). `checkInit()`
returns true (on the device it is just `gContext != null`, i.e.
`FMOD.init(Context)` ran) and `supportsLowLatency()` returns false.

```
[audio] AudioDevice.init channels=2 rate=48000 frames=512 count=4
        -> pulseaudio 17.0.0 (11520 bytes buffered)
```

`AudioDevice.write([BI)V` is the mixer's pacing clock, exactly like
`AudioTrack.write`: it blocks until the sink has room, so no extra thread or
ring buffer is involved. The stream is PCM16 at the engine's requested rate and
channel count (stereo 48 kHz in practice) with a 60 ms target latency. If
PulseAudio cannot be reached, the loader logs `pa_simple_new failed` once and
FMOD keeps rendering silently.

`pactl list sink-inputs` should show the loader's stream while a game is
running:

```
Sink Input #231
        Sample Specification: s16le 2ch 48000Hz
        Corked: no
                application.name = "PenguinBlox"
```

The OpenSLES and OpenMAX AL shims remain silent no-ops — nothing on the
bring-up path uses them.

## Engine HTTP

The engine's HTTP stack is **statically linked inside `libroblox.so`** (libcurl
+ OpenSSL + nghttp2 behind Roblox's own `RbxTransport`/`HttpRequestCurl`
layer), so there are no `curl_*`/`SSL_*` dynamic symbols to interpose from a
shim. Two host-side details decide whether it works:

* **Name resolution.** `libroblox.so` imports bionic's `getaddrinfo`; the
  loader's interposer fixes the `struct addrinfo` layout difference and then
  hands the call to glibc (`runtime/loader/bionic_compat.c`). The old, broken
  behaviour can be reproduced with `PBX_ADDRINFO_LEGACY=1`, which makes the
  engine log `HttpError: DnsResolve`.
* **Trust store.** The engine passes `CURLOPT_CAINFO=<filesDir>/exe/cacert.pem`
  to libcurl. On a device the Java layer unpacks `assets/ssl/cacert.pem` to that
  path; under PenguinBlox nobody did, so every request died with curl error 12
  (`CURLE_SSL_CACERT_BADFILE`, `error adding trust anchors from file`) and the
  engine reported `HttpError: Unknown` for all of them — even though the TCP
  connect and the TLS `ClientHello` had already gone out. `bootstrap.c` now
  provisions that file at boot (APK bundle first, host trust store as fallback).

Verification that the transport really works:

```sh
PBX_POKE=0x6aa7e08:406 ./pbx run        # enable DFLog::HttpTrace
grep -E 'HttpResponse\(|CURLOPT_ERRORBUFFER' \
    workspace/data/files/appData/logs/*_last.log | tail -5
```

Expect `HttpResponse(#… status:200/401 bodySize:<n> ip:<addr>)` lines and no
`CURLOPT_ERRORBUFFER` errors; `strace -e recvfrom` shows TLS/HTTP reads of
kilobytes instead of a single 5-byte record header.

## Logging in (session cookie)

### One command (recommended)

```sh
./pbx login                     # paste the value when asked
./pbx login '_|WARNING:-DO-NOT-SHARE-THIS...|_...'
./pbx login --file cookies.json # or a browser cookie export
xclip -o | ./pbx login          # or from the clipboard on stdin
```

`./pbx login` normalises whatever you give it (a bare value, a
`.ROBLOSECURITY=...` header, a full `Cookie:` line, an EditThisCookie /
Cookie-Editor JSON export, or a Netscape `cookies.txt`), checks it against
`users.roblox.com/v1/users/authenticated` — the exact endpoint the app uses to
decide whether to show its login page — and writes it to
`workspace/data/auth/roblosecurity.txt` (mode `0600`). The verified account
id/name are kept next to it in `workspace/data/auth/account.json`, so
`./pbx run` reports the right user to the engine without extra variables:

```sh
$ ./pbx login --file cookies.json
login: session saved to workspace/data/auth/roblosecurity.txt (1178 B)
login: signed in as penguin (@babftpenguin, id 7406854450)
login: `./pbx run` will boot the app as @babftpenguin
```

A `401` is refused (a dead token only produces the grey login screen), while a
network failure only warns and still saves the value, so it can be imported
offline (`--no-verify` skips the check entirely). `./pbx logout` forgets the
stored session; `./pbx status` shows whether one is present and for whom.

In an installed copy these files live under `~/.local/share/penguinblox/auth`
(or `$PBX_DATA_DIR/auth`). The embedded browser and login refresh persist the
session there too, using an atomic mode-0600 file replacement; previously they
wrote under the install prefix instead, so an in-app login was lost on restart.
An already-lost session must be signed in again after updating.

`login` also mirrors the verified account into the app shell's own state
(`workspace/data/files/appData/LocalStorage/appStorage.json`: `UserId`,
`Username`, `DisplayName`, `Membership`, `CredentialValue` and the
`PreviousAccountsList` entry). That file — not the cookie — is what the account
picker reads to decide whether a row is "Signed out"; with only the cookie
pushed the shell shows the picker with "Signed out" forever and never routes to
Home. The mirror is re-applied on every `run`/`join`, so a reset or an in-app
sign-out does not strand the next boot; `./pbx logout` clears it again (and
leaves the usual sign-out timestamp on the account entry).

### What the loader does with it

The engine's authenticated endpoints read their session out of its `CookieJar`,
and that jar is normally filled by the Java shell, not by the engine itself. On a
device `Lsg/y0;->S0()` pushes the WebView's cookies in with

```java
NativeSettingsInterface.nativeSetMultipleCookies(url, cookies)
```

where `cookies` is exactly what `android.webkit.CookieManager.getCookie(url)`
returns, i.e. a `"name=value; name2=value2"` list, and `url` is
`"https://" + <configured cookie domain>`. With no Java layer nothing calls it,
so every authenticated request goes out anonymous: `app-launch-info` answers
`401` (82 B, *"Authentication token is missing"*) and the app shell routes to its
Java-side `LoginNative` page, which this runtime cannot show.

`bootstrap.c` therefore performs that one call itself, from a session supplied in
the environment. It runs after `PBX_POKE` and before `nativeGameGlobalInit`, so
the jar is populated before the app shell's first request:

| variable | meaning |
|---|---|
| `PBX_COOKIE_FILE` | file holding the session: either a bare `.ROBLOSECURITY` value or a full `k=v; k2=v2` list. Defaults to `$PBX_DATA_DIR/auth/roblosecurity.txt` (the development tree uses `workspace/data/auth/roblosecurity.txt`) |
| `PBX_ROBLOSECURITY` | the `.ROBLOSECURITY` value directly; wrapped as `.ROBLOSECURITY=<value>` |
| `PBX_COOKIES` | additional cookies, `k=v; k2=v2`, appended to whatever the above produce |
| `PBX_COOKIE_URL` | engine argument 1 (default `https://www.roblox.com`) |
| `PBX_COOKIE_PROBE` | URL passed to `nativeGetCookiesForDomain` for the boot-time readback (default the app-launch-info URL) |
| `PBX_BROWSER_TRACKER_ID` | numeric id injected as the `RBXEventTrackerV2` cookie (set automatically by `./pbx`, see below) |
| `PBX_USER_ID` / `PBX_USERNAME` | what the fake Java layer reports from `NativeUserJavaInterface`/`SessionReporterJavaInterface` (defaults `1`/`PenguinBlox`); should match the account inside the cookie. `./pbx login` fills both from the verified account, so they are only needed for an unusual setup |
| `PBX_DISPLAY_NAME` | display name reported by `NativeUserJavaInterface.getDisplayName`; `./pbx login` sets it from the account's `displayName` (falls back to `PBX_USERNAME`) |

A second cookie matters for the *unauthenticated* plumbing of authenticated
requests: the engine copies a **browser tracker id** (normally the web
`RBXEventTrackerV2` cookie's `browserid`, or a Java app-storage value) into its
HTTP request context, and at least `apis.roblox.com/user-settings-api/v1/user-settings`
rejects requests without it (`400 Request Context BrowserTrackerID is missing`).
`./pbx` generates one on first use, keeps it in
`workspace/data/auth/browsertrackerid.txt`, and passes it as
`PBX_BROWSER_TRACKER_ID`; the loader injects it as
`RBXEventTrackerV2=browserid=<id>` alongside the session.

```sh
./pbx login                                # writes the file below for you
./pbx run                                  # found automatically
PBX_COOKIE_FILE=/elsewhere/session.txt ./pbx run   # or point at another file
```

Without the helper, the file is
`workspace/data/auth/roblosecurity.txt` (bare value, or a full `k=v; k2=v2`
list) and the `PBX_COOKIE_FILE` / `PBX_ROBLOSECURITY` variables work too.

Boot prints a readback so a mismatched injection is obvious without reading the
cookie value back out:

```
[boot] nativeSetMultipleCookies(https://www.roblox.com, 725B) ok
[boot] jar readback for https://users.roblox.com/v1/users/authenticated/app-launch-info: 761B, has .ROBLOSECURITY=yes
```

The response body distinguishes the three cases, which makes this easy to test
end-to-end (`bodySize` comes from `DFLog::HttpTrace`, see above):

| state | status | body |
|---|---|---|
| no cookie at all | `401` 82 B | `Authentication token is missing` (subcode 0) |
| cookie present but stale | `401` 76 B | `User is not authenticated` (subcode 3) |
| valid session | `200` | the app-launch payload |

So a stale token shows up as the engine reading `bodySize:76` instead of `82`:
that alone proves the cookie reached the server, and anything still stuck after
that is the credential, not the shim. `.ROBLOSECURITY` values are revoked by
Roblox whenever the account logs in again, logs out, or uses "log out of all
other sessions", so a token copied a while ago commonly reads as subcode 3.

## Client settings

The Android Java layer fetches a per-platform **client-settings document** and
hands it to the engine through
`NativeGLInterface.nativeInitClientSettings(settings, overrides, signature)`.
That document (about 1.4 MB of `applicationSettings` JSON) is the *server-side*
configuration of the client — the join-transport rollout, prefetch limits, and
hundreds of fast flags. Without it every setting silently keeps its compiled-in
default.

This is not cosmetic: the modern `RCC` game server rejects the default legacy
join ticket with disconnect reason **257** (*authentication failure*). The
engine only builds the accepted V2 ticket once the rollout flags from the
document are in force. `./pbx` therefore fetches and caches it:

* URL: `https://clientsettingscdn.roblox.com/v2/settings/application/AndroidApp`
  (the host-path form; the `?applicationName=` query form answers `404`)
* cache: `workspace/cache/clientsettings.json` + `clientsettings.sig` (the
  `X-Signature-Ed25519` response header), reused for 6 h; offline, the last
  cached copy is used
* `loader_env()` passes the paths as `PBX_CLIENT_SETTINGS_FILE` /
  `PBX_CLIENT_SETTINGS_SIG`; `bootstrap.c` reads the file and calls
  `nativeInitClientSettings`

Boot logs `nativeInitClientSettings(settings=1387777B, overrides=2B, sig=88B) ok`.
`PBX_CLIENT_SETTINGS` (inline JSON) stays as a debug override and wins when set.

## Joining a game

**The blue Play button on the experience page starts the game.** It does not
call Java: the app shell publishes a launch request on the message bus under
the id returned by the native `JNIExperienceProtocol.getLaunchId()` — a
constant, `Game.launch`. On Android the Java class `Lcm/a;`
(ExperienceProtocol) is the only subscriber; it parses the JSON and drives
`sg/p → ExperienceSession → wh/h0.C → nativeAppBridgeV2StartGameWithParam`.
The fake JVM never runs that class, so the publish used to land on an empty
bus and the button did nothing at all — no JNI call, no HTTP request, not even
a log line.

The loader plays that subscriber (`runtime/loader/jni/launch.c`): it subscribes
with `MessageBus.doSubscribeRaw` at boot and queues every payload as a join
request, which the main loop drains through the same path as a deep link:

```
[launch] subscribed Game.launch (conn=0x…)
[launch] request: {"placeId":1818,"joinAttemptOrigin":"ExperienceDetailsPage","joinAttemptId":"568baf91-…"}
[launch] queued join: place=1818 user=0 instance=(any)
[join] resolved server ad67b479-a3ac-4524-b5cf-ab7395d86390 for place 1818
[join] nativeAppBridgeV2StartGameWithParam(placeId=1818, userId=0, universe=0, instance=ad67b479-…, type=3) -> 2
```

The payload carries `placeId`, `joinAttemptId` and `joinAttemptOrigin` (the
page the click came from) — no user id, no universe and no server, so the
joining account comes from the session. The subscription is independent of
`PBX_WEBVIEW`: it is registered from `bootstrap.c` next to
`pbx_webview_init()`, and the message reaches the same handler whether the
engine resolves the callback on our own `pbx/LaunchCallback` class or on
`RawCallback`.

A payload with only a place would be a matchmake request (`joinRequestType 2`),
which does not complete in this build, so the loader resolves a server before
arming the join: `join.c` runs `python3 "$PBX_ROOT/pbx" server <placeId>` (the
`pbx` process that started the loader), takes the GUID it prints on stdout and
joins that server (`joinRequestType 3`) — the same choice the Servers tab
makes. Diagnostics go to stderr, a forced `type=` in the environment skips the
lookup, and any failure (offline, private place, no python3) falls back to
matchmaking unchanged.

A join can also be started from the command line — that is how scripted runs
and boot-time joins work:

```sh
./pbx join 1818                       # a public server of the place (like Play)
./pbx join 1818 user=7406854450       # override the joining user id
./pbx join 1818 at=0                  # join immediately at boot (default)
./pbx join 920587237 universe=383310974 instance=<server-guid>  # that server
./pbx join 1818 type=2                # force the engine's own matchmaking
./pbx server 1818                     # the server id the Play button would use
```

`join.c` builds the same `com.roblox.engine.jni.autovalue.StartGameParams`
object the activity would (`placeId`, `universeId`, `userId`, `accessCode`,
`launchData`, …) and calls `nativeAppBridgeV2StartGameWithParam`. Options are
`key=value` pairs: `instance` (server GUID), `universe`, `user`, `username`,
`at` (seconds, default 0 = at boot), `type`, `access-code`, `link-code`,
`launch-data`.

`instance=` is the difference between "matchmake me into this place" and "put
me on that server": the loader returns it from the `gameId` getter and reports
`joinRequestType 3`, which is exactly what a server-list entry or a
`gameInstanceId` deep link carries. The engine's own matchmaking
(`joinRequestType 2`, when no instance is named) does **not** complete in this
build: the join task stops before issuing a request and the app ends on
"Unknown Status" after ~20 s. Server-backed joins go through immediately.

So a plain `./pbx join <placeId>` makes the same choice the Servers tab offers:
`pbx` reads `games.roblox.com/v1/games/<place>/servers/Public` (and
`apis.roblox.com/universes/v1/places/<place>/universe` when `universe=` was not
given), skips full servers, picks the lowest-ping one and passes its id as
`instance=`. `./pbx open` does the same for a link without a `gameInstanceId`
and adds the parameter to the URL before handing it to a running client.
`type=2` forces the old matchmaking path, and if the server list cannot be
reached the join falls back to it with a warning. The loader repeats the
lookup for a launch payload that names only a place (the Play button) by
calling `./pbx server`, so both UI entry points use the same resolution.

On success the engine log shows the whole path —
`! Joining game '<guid>' place 1818 …` → RakNet `OpenReq`/`OpenRep` →
`App Level connection accepted!` → `RakNetPasswordAccepted` →
`Replicator created` → `Server Prefix: 0.743.0.7431129_…` — and the world
renders (avatar, leaderboard, health bar, touch controls). `nativeAppBridge*`
requires the session cookie (*Logging in*) and the client-settings document
(*Client settings*) above; with both present the join reports **no** disconnect
reason.

### Leaving a game: the app shell must come back live

Starting a game covers the app shell — on the device the framework destroys the
app fragment's surface and the client answers
`wh/e.G() → nativeAppBridgeV2PauseApp`; after `gameDidLeave` the app fragment
is un-hidden (`wh/a.P0(false) → wh/e.F` = `StartAppWithParams`) and its
`surfaceChanged` re-runs `UpdateSurfaceAppWithPlatformParams`. The loader
replays that pairing (`join.c`, `bootstrap.c`), because **without it Home
renders but ignores every tap**: pointer events still reach the engine and its
input gates stay populated, yet nothing responds — the app-side input context
was never paused, so the later `StartApp` is a no-op.

```
[app] gameDidLeave -> queueing app restore
[boot] app restart (StartAppWithParams) after leave
[boot] app surface restored after gameDidLeave
```

The game-side half runs on a detached worker thread, mirroring the client's
executor: `applicationForegrounded`, `gameBackgrounded`,
`nativeOnExperienceSessionPause`, `nativeAppBridgeV2LeaveGame`,
`nativeAppBridgeV2PauseGame`. `LeaveGame` must not be called on the loader's
loop thread — it waits for the main thread, i.e. itself, and deadlocks.

## Web pages (WebView)

The client does not draw its web pages (server list, purchases, some settings)
itself. It is a **message-bus protocol**: the engine's `WebViewService`
publishes `openWindow` / `mutateWindow` / `closeWindow` messages, and the Java
platform is expected to host an `android.webkit.WebView`, feed it the URL and
answer "is a webview available?". Without that platform the page is a blank
white overlay over the whole app.

PenguinBlox plays the Java side (`runtime/loader/jni/webview.c`): the engine
exports the `Java_com_roblox_protocols_webview_WebViewProtocol_*` natives, so
the loader calls them to learn the protocol's keys, subscribes with
`MessageBus.doSubscribeRaw`, and shows each page URL in the **embedded
browser**: `runtime/browser/main.c`, a small GTK4/WebKitGTK window that runs as
its own process (GTK wants to own a main loop, and the loader's is a
Wayland/EGL one) and talks to the loader over a socketpair. When the window is
closed the loader publishes `handleWindowClose`, exactly like the Java
`WebViewProtocol.v()`, so the engine takes its (empty) overlay down and the
shell navigates back.

The embedded window is what makes the **login verification challenge** work.
The challenge runs as a WebView page and sets session cookies inside it, and
the Android Java layer then hands those cookies to the engine with
`NativeSettingsInterface.nativeSetMultipleCookies(url, cookies)`. PenguinBlox
does the same: every committed navigation in the helper reports the
`www.roblox.com` / `apis.roblox.com` cookies back, the loader pushes them into
the engine's `CookieJar` at runtime and persists `.ROBLOSECURITY`. An external
browser cannot do that, which is why completing the challenge there never
called back into the app.

The one subtlety worth remembering: **the bus is keyed by
`MessageBus.getMessageId(protocol, method)`, not by the method name.**
Subscribing under `"openWindow"` registers a key the engine never publishes to
and every message is dropped silently — the fix is one call, and the log line
to check is `subscribed openWindow -> messageId=WebView.openWindow`.

A run that opens the server list looks like this on stderr:

```
[webview] protocol=WebView urlKey=url availableKey=available
[webview] subscribed openWindow -> messageId=WebView.openWindow (conn=…)
[webview] bus callback: {"url":"https://www.roblox.com/games/servers-section/13058","title":"Servers"}
[webview] opening https://www.roblox.com/games/servers-section/13058 in the embedded browser
[browser] opened embedded window for https://… (pid 12345)
[browser] nav https://www.roblox.com/games/servers-section/13058
[browser] cookies for https://www.roblox.com: 412B
[browser] pushed 412B of cookies into the engine jar
```

**Join on the server list.** Clicking *Join* in that page does not navigate
the app: the page emits a `roblox://experiences/start?placeId=…` deep link.
The loader parses it (`placeId`, `gameInstanceId`, `joinAttemptId`,
`joinAttemptOrigin`, `launchData`, `accessCode`, `linkCode`,
`reservedServerAccessCode`) and starts the game through the very same
`nativeAppBridgeV2StartGameWithParam` call as `./pbx join`, instead of handing
it to `xdg-open` (which merely opened a browser on the Roblox homepage):

```
[browser] deep link join: place=4924922222 instance=2aa61c04-… 
[join] deep link: place=4924922222 instance=2aa61c04-… origin=publicServerListJoin
[join] nativeAppBridgeV2StartGameWithParam(placeId=4924922222, …, universe=0) -> 1
```

The engine then matchmakes into the place (the deep link's server instance is
logged but not yet forwarded — the params object exposes no instance field).
Any other external scheme still goes to `xdg-open`.

| Variable | Meaning |
|---|---|
| `PBX_WEBVIEW` | `embedded` (default, in-app WebKitGTK) \| `external` (`xdg-open`) \| `log` (record URLs only) \| `off` (no platform at all) |
| `PBX_BROWSER_BIN` | path to the helper (default: `pbx-browser` next to the loader) |
| `PBX_WEBVIEW_SELFTEST` | publish a synthetic `openWindow` at boot to prove the subscription key round-trips |
| `PBX_WEBVIEW_KEEP` | do **not** report the window closed — leaves the engine's blank overlay up (debugging) |
| `PBX_JS_ROUTE` | page→engine callback channel: `bus` (default, what Android does), `dms`, `mem`, `all` |
| `PBX_TRACE_BUS` | log every message the engine publishes/consumes on the WebView bus |

`./pbx eval '<js>'` is the ad-hoc counterpart: the snippet runs inside the
embedded page and its result is logged as `[pbx-browser] eval: …` (useful for
clicking a page control that the engine's native input path cannot reach).

The challenge callback needs one wire the loader must hold up: the engine's
`WebViewProtocolCore` (the subscriber of `WebView.handleJavascriptCallback`) is
owned by `Subsystem<IWebViewProtocol>`, and `initializeAndroidWebViewProtocol()`
drops its handle as soon as it returns. `pbx_keep_protocol()` grabs a handle of
its own for the process lifetime, so the core (and its `handleWindowClose`
subscription) stays alive and the shell actually retries the login.

The helper is optional at build time: if GTK4/WebKitGTK 6.0 development files
are missing, CMake skips `pbx-browser` and the loader falls back to `xdg-open`
(the same behaviour P9 shipped). Everything else that opens a URL — the
`openNativeOverlay` handler and the external fallback — goes through
`xdg-open`.

## Configuration

`config/config.toml` controls the pipeline. The file that is read is resolved
in this order (see `config_path()` in `tools/common.py`):

1. `$PBX_CONFIG`
2. `$XDG_CONFIG_HOME/penguinblox/config.toml` (`~/.config/penguinblox/…`) when
   it exists — the installer puts a starter copy there
3. the packaged `config/config.toml` (`$PREFIX/config/config.toml` when
   installed, the checkout otherwise)

The file contents:

```toml
[apk]
# APK selection uses PBX_APK_FILE or a manually downloaded file in the checkout.

[runtime]
abis           = ["arm64-v8a"]
display        = "auto"                      # auto | wayland | x11
platform       = "desktop"                   # desktop | mobile (device profile / UI)
window_width   = 1280
window_height  = 720
window_title   = "PenguinBlox"

[paths]
cache_dir   = "workspace/cache"
apk_dir     = "workspace/apk"
patched_dir = "workspace/patched"
data_dir    = "workspace/data"
log_dir     = "logs"
```

Everything else is environment-driven (all optional):

| Variable | Default | Meaning |
|---|---|---|
| `PBX_BOOT_LEVEL` | `5` for `run`, `2` for `probe` | how far through the bring-up sequence to go (1–5); 5 is needed for rendering |
| `PBX_BACKEND` | from config | `auto` \| `wayland` \| `x11` |
| `PBX_PLATFORM` | from config (`desktop`) | `desktop` (desktop UI) \| `mobile` (touch UI); see *Device profile* |
| `PBX_ROOT` | repo root (`$PREFIX` when installed) | base for all relative paths |
| `PBX_DATA_DIR` | `workspace/data` (dev) / `~/.local/share/penguinblox` (installed) | writable data root: session, engine files, app-data cache, screenshots; the loader derives `PBX_FILES_DIR`/`PBX_EXTERNAL_DIR`/`PBX_CACHE_DIR` underneath it |
| `PBX_CACHE_DIR` | `workspace/cache` (dev) / `~/.cache/penguinblox` (installed) | CLI cache of downloaded runtime inputs (client-settings document); the loader's own storage cache always lives under `PBX_DATA_DIR/cache` |
| `PBX_CONFIG` | resolved as above | explicit config file |
| `PBX_ROBLOX_VERSION` | from cache state | version string reported to the engine |
| `PBX_CONTENT_DIR` | `workspace/apk/assets/content` | where the engine's content roots live |
| `PBX_ASSETS_DIR` | `$PBX_CONTENT_DIR/assets` | `AAssetManager` root |
| `PBX_FILES_DIR` / `PBX_EXTERNAL_DIR` / `PBX_CACHE_DIR` | `workspace/data/…` | fake Android storage dirs (logs/config land here) |
| `PBX_PREFERENCES_FILE` | `…/prefs` | `nativeSetPreferencesFile` |
| `PBX_BASE_URL` | Roblox production | `nativeSetBaseUrl` |
| `PBX_API_BASE_URL` | derived from `PBX_BASE_URL` | `nativeSetApiBaseUrl` (host swap) |
| `PBX_HTTP_PROXY_HOST` / `PBX_HTTP_PROXY_PORT` | unset | `nativeSetHttpClientProxy` |
| `PBX_DPI_SCALE` | from profile (`1.0` desktop, `2.0` mobile) | density reported to the engine; also drives the input scale |
| `PBX_VIEWPORT_W_MM` / `PBX_VIEWPORT_H_MM` | `64` / `114` | physical viewport size reported in `PlatformParams` |
| `PBX_OS_VERSION` | `34` | Android API level the engine sees as `DeviceStaticParams.osVersion` (must be numeric, **not** a release name); below `26` the app shows the "no longer supports Android 6 and 7" takeover |
| `PBX_DEVICE_MODEL` | `PenguinBlox` | `deviceName` / `deviceSku` / `socModel` in `DeviceStaticParams` |

Input:

| Variable | Default | Meaning |
|---|---|---|
| `PBX_INPUT_MODE` | from profile (`mouse` desktop, `touch` mobile) | `touch` \| `mouse` \| `both` |
| `PBX_INPUT_SCALE` | `1/PBX_DPI_SCALE` | surface px → logical unit multiplier |
| `PBX_ACTION_MAP` | (see above) | override MotionEvent → engine-state mapping |
| `PBX_INPUT_KEYS` | from profile (on desktop, off mobile) | forward keyboard events |
| `PBX_HIDE_OS_CURSOR` | from profile (hidden on desktop, visible on mobile) | `1`/`0` force the compositor pointer |
| `PBX_WHEEL_SIGN` | `-1` | wheel direction (desktop reverses Android's touch-drag scroll) |
| `PBX_WHEEL_SCALE` | `1/3` | wheel travel multiplier |
| `PBX_TEST_KEY` | unset | synthetic typing for self tests: `"35,18,38,38,24@16"` presses the listed scancodes at 16 s |
| `PBX_AUTO_TAP` | unset | `"x,y@t[;x,y@t…]"` — synthetic taps in **window pixels** at `t` seconds (max 8) |
| `PBX_TEST_SCALE` | unset | lock the buffer scale (test the HiDPI path on a scale-1 desktop) |
| `PBX_TEST_RESIZE` | unset | `"<sec>:fullscreen"` \| `"<sec>:<W>x<H>"` — force a resize without a mouse |
| `PBX_TRACE_ANW` | off | log `ANativeWindow`/`eglQuerySurface` geometry handoffs |

Diagnostics and test harnesses:

| Variable | Meaning |
|---|---|
| `PBX_TRACE_INPUT` | log input translation + engine input-context gate |
| `PBX_TRACE_TEXT` | log TextBox focus, text buffer, overlay tiles (`showKeyboard`/`hideKeyboard`) |
| `PBX_TRACE_OVERLAY` | log the EGL overlay composite (rect, tile, GL error) |
| `PBX_TEXT_COMMIT_MS` | idle paint-commit in ms (default off; it also blurs the field) |
| `PBX_TRACE_EGL` | log every EGL call (switch creation, buffer sizes, …) |
| `PBX_TRACE_GL` | log GL entry points resolved through `eglGetProcAddress` |
| `PBX_TRACE_DNS` / `PBX_TRACE_THREADS` / `PBX_TRACE_LOOPER` / `PBX_TRACE_JNI` | resolver, pthread, `ALooper` and JNI call tracing |
| `PBX_TRACE_URLS` | log any Java call whose string argument looks like a URL (finds the platform seam for in-app browser pages) |
| `PBX_DEBUG_JNI` / `PBX_DEBUG_MMAP` / `PBX_DEBUG_SYSCONF` / `PBX_DEBUG_TLS` | fake-JVM dispatch, allocator `mmap`s, `sysconf` calls, pthread TLS |
| `PBX_DUMP_FRAME` | path prefix for in-process frame capture; `./pbx shot` needs it (set by `./pbx run`) |
| `PBX_DUMP_AT` | which swaps to dump: `"120,500"` or a range `"400-700"`; empty means only `./pbx shot`; unset uses `"120,500,1000"` |
| `PBX_DUMP_CROP` | `"x,y,w,h"` in top-left window coordinates; dumps a crop instead of the full frame |
| `PBX_EXTRA_CALLS` | extra zero-argument engine natives to invoke after the app-bridge V2 sequence, e.g. `"NativeReportingInterface_applicationForegrounded"` |
| `PBX_FLAG_NAMES` | comma-separated fast-flag names to resolve through the engine's flag provider at bootstrap (diagnostics) |
| `PBX_COOKIE_FILE` / `PBX_ROBLOSECURITY` / `PBX_COOKIES` | session cookie(s) pushed into the engine's `CookieJar` at boot, before its first request (see "Logging in") |
| `PBX_BROWSER_TRACKER_ID` | numeric browser tracker id, injected as the `RBXEventTrackerV2` cookie; set by `./pbx run` |
| `PBX_CLIENT_SETTINGS_FILE` / `PBX_CLIENT_SETTINGS_SIG` | path to the cached client-settings document and its `X-Signature-Ed25519` value; set by `./pbx run` (see "Client settings") |
| `PBX_CLIENT_SETTINGS` | inline settings JSON — debug override, wins over the file; `{` `}` when unset |
| `PBX_CLIENT_FLAGS` | inline overrides JSON (`applicationSettings` delta) handed to `nativeInitClientSettings` |
| `PBX_JOIN_PLACE` / `PBX_JOIN_UNIVERSE` / `PBX_JOIN_USER` / `PBX_JOIN_AT` | join target; normally set by `./pbx join` (see "Joining a game") |
| `PBX_POKE` | `"<offset>:<value>,…"` (hex) — write 16-bit words into the engine's image at boot; used to raise a DFLog category's level |
| `PBX_WEBVIEW` / `PBX_WEBVIEW_SELFTEST` / `PBX_WEBVIEW_KEEP` | WebView platform: `external` (default) \| `log` \| `off`; round-trip self-test; keep the engine's overlay up (see "Web pages") |

`./pbx shot [out.png]` is the main verification tool: it asks the running
loader for a picture of exactly what the engine rendered (no compositor or
desktop capture involved). The loader's `libEGL` shim grabs the back buffer on
the next swap and writes `<PBX_DUMP_FRAME>.latest.ppm`; the command waits for
it and converts it to a PNG. Because a static screen may not swap at all, the
loader nudges the pointer and re-issues the surface after a request, which
makes the shell repaint first.

Automatic capture is still available with `PBX_DUMP_FRAME` + `PBX_DUMP_AT`
(swap counts, or `from-to` ranges) for a frame series; each dump logs
`dumped swap <n> WxH at x,y -> path (nz=<non-zero bytes> hash=<fnv32>)`, so a
series can be diffed numerically straight from the log. Set `PBX_DUMP_AT` to an
empty string to keep the automatic dumps off while still allowing
`./pbx shot`.

Engine logs are *not* on stderr: the engine writes its own `FLog` output to
`workspace/data/files/appData/logs/<version>_<timestamp>_Player_<hash>_last.log`.
Most `DFLog::*` categories are compiled in but quiet at retail. Each one has a
descriptor in `.bss` holding a packed level word, and every log site re-reads
that word and drops the message unless its low byte is `>= 6` (`0x0300` = off,
`0x0406` = on). `python3 tools/dflog_names.py` lists the categories with the
offset to hand to `PBX_POKE`, e.g.

```sh
# turn on the engine's HTTP state machine trace
PBX_POKE=0x6aa7e08:406 ./pbx run
# turn on Lua/DataModel/AppShell tracing
PBX_POKE=0x6c5fa80:406,0x6c5fae0:406,0x6d31468:406 ./pbx run
```

The offsets are per engine build; re-run the tool after changing
`libroblox.so`.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `run: loader not built` | `./pbx build` (or `make`) first |
| `run: compat dir missing` | `./pbx compat` |
| `undefined symbol: <x>` at startup | the shims are missing an export: `./pbx check` lists what is unresolved and from which library; add it to the matching shim |
| `check` reports unresolved symbols | the `check` gate is a hard requirement — never launch past a failing report (`logs/compat-report.json`) |
| Window never appears | try `PBX_BACKEND=x11` (Xwayland) or `WAYLAND_DEBUG=1 ./pbx run`; check `[wayland]` lines for missing globals |
| Window appears but stays black | look at the EGL trace (`PBX_TRACE_EGL=1`) and the engine log; `MESA_GL_VERSION_OVERRIDE=3.3` / `MESA_GLES_VERSION_OVERRIDE=3.2` help with picky drivers |
| Engine log shows `CURLOPT_ERRORBUFFER: error adding trust anchors from file: …/exe/cacert.pem` / `HttpError: Unknown` | the CA bundle is missing: the loader unpacks the APK's `assets/ssl/cacert.pem` into `<PBX_FILES_DIR>/exe/cacert.pem` at boot (clean `workspace/data` if it is stale) |
| Window renders, but the app sits on its loading screen | usually a login problem: check the readback (`has .ROBLOSECURITY=yes`) and the `app-launch-info` status; a `401` means no/invalid session (*Logging in*) |
| Home page loads but pressing **Play** does nothing | the app publishes `Game.launch` on its message bus and `launch.c` subscribes to it at boot. If the loader log has no `[launch] request:`, the payload never arrived (check `[launch] subscribed`); a payload with no `placeId` is ignored (*Joining a game*) |
| A join ends on **Unknown Status** | the request named no server (`joinRequestType 2`), which stalls the engine's matchmaking. `./pbx join`, `./pbx open` and the Play button resolve a public server first (`join: server …` / `[join] resolved server …`); if the loader log has neither line the lookup failed (offline, private place, `type=` forced) — retry or pass `instance=<guid>` (*Joining a game*) |
| Typed text is invisible in a search bar / chat box | the overlay needs the field rect from `NativeTextBoxInfo`: run with `PBX_TRACE_TEXT=1` and look for `[text] field rect … overlay=1` and `empty rect, reusing …` (*Input*) |
| `./pbx join` disconnects with reason `257` | the client-settings document is missing/stale: `rm workspace/cache/clientsettings.json*` and retry so `./pbx` re-fetches it (*Client settings*) |
| App shows the "Roblox no longer supports Android 6 and 7" takeover | the engine read a `DeviceStaticParams.osVersion` below `26`; check `PBX_OS_VERSION` is a numeric API level (default `34`), not a release name |
| Window appears but does nothing | check `[loader] … boot_level=` — anything below 5 stops before the render view; `PBX_BOOT_LEVEL=5` (the default for `./pbx run`) |
| Clicks do nothing | check `PBX_INPUT_MODE` matches the device model and that `PBX_INPUT_SCALE` has not been overridden (1.0 makes every hit-test miss) |
| Window has no titlebar | the compositor refused server-side decorations — check the `[wayland] decoration mode:` line; on X11 confirm `WM_CLASS`/`WM_NORMAL_HINTS` are set (the WM decides) |
| After resizing, the UI is stretched/torn/stale | the resize notification did not reach the engine — check `[wayland] resize ->` followed by a fresh `eglQuerySurface` under `PBX_TRACE_ANW=1` (*Window & scaling*) |
| UI is blurry on a HiDPI display | the buffer scale was not negotiated; `PBX_TEST_SCALE=1.5 Wayland run` shows what a scaled render looks like, and the `[wayland] window ready … (scale …)` line reports what was negotiated |
| Button stays latched after a click | the action codes are wrong; re-check the MotionEvent → engine-state mapping against the current APK |
| Something crashed in the allocator / `sysconf` / TLS | re-run with `PBX_DEBUG_MMAP=1 PBX_DEBUG_SYSCONF=1 PBX_DEBUG_TLS=1` — the interposers log their inputs |
| Need to see what the engine is doing | tail `workspace/data/files/appData/logs/*_last.log`; it is the engine's own log, not stderr |
| Unimplemented Java callback noticed | the fake JVM prints `[jni] call -> unimplemented <class>.<method> <sig>` and a summary `[jni] report: methods=… unimplemented_calls=…`; implement the ones on the failing path in `jni/*.c` |
| Stale/corrupt workspace | `make clean` then `make` (APK download is cached by sha256) |

## Known limitations

### Diagnosing graphics depth and loading hitches

`PBX_PROFILE_EGL=1 ./pbx run` prints the selected **window** EGL config's
depth/stencil/sample sizes, the requested swap interval, and a summary every
120 swaps: intervals between swap starts and time spent inside each swap call.
The interval includes CPU work, driver waits and presentation pacing; swap-call
time is CPU wall time, not a GPU timer. An idle app can legitimately stop
swapping. Do not use `./pbx shot`, `PBX_DUMP_AT`, `PBX_TRACE_GL`, or overlay
pixel probes while measuring: readbacks or verbose logs can introduce stalls.

Compare the same route twice (cold and warm caches) without deleting any user
data. Sustained long intervals indicate low frame rate; occasional >50 ms
intervals amid ~16.7 ms frames indicate hitching. Long swap calls are consistent
with vsync/backpressure but do not prove GPU saturation. Short swaps with long
intervals suggest work before presentation; correlate with CPU samples, engine
logs, network/storage activity, and GPU counters. For example:

```sh
PBX_PROFILE_EGL=1 ./pbx run 2> /tmp/opencode/gfx-profile.log
grep '\[profile\]\|eglSwapInterval' /tmp/opencode/gfx-profile.log
perf stat -p "$(pgrep -x Main | head -1)" -- sleep 20
```

The `perf` command may require kernel permission. Capture the same problematic
scene in RenderDoc (GLES support depends on its build): inspect the draw's
actual depth attachment and format, depth compare/write and range, clip-control
state, projection/vertex output, and polygon-offset enable/factor/units. The
window EGL depth size is **not** necessarily the depth attachment of an
offscreen scene framebuffer. Inspect the event/API timeline for `glReadPixels`,
fences, `glFinish`, shader compile/link and texture uploads, and compare with
the engine log's shader cache and errors. Trace tools can themselves perturb
timings; don't infer dma-buf zero-copy or GPU execution time from swap timings.

On the observed Adreno X1-45/Freedreno run, Vulkan instance creation failed and
the engine used GLES 3.2; it reported `MinusOneToOneDepth 1`, support for
Depth16/24/float, `eglSwapInterval(1)`, and a missing/truncated shader program
cache. It also logged many shader compilation failures (numeric operand type
errors) and missing variants. These observations warrant investigation but do
not establish the actual scene depth format, depth-bias behavior, or hitch
cause. GL calls obtained via `eglGetProcAddress` are forwarded by Mesa unless
explicitly listed in `trace_gl_lookup`; no Vulkan depth-bias shim is active.
An instrumented draw saw a 32-bit depth attachment and enabled polygon offset
in a game framebuffer; this does not identify every draw in a problematic scene.
The loader intercepts direct `glShaderSource` calls and repairs the exact
generated unsigned index suffix `u) * 1 + 0]` to `u) * 1u + 0u]`. This fixes
GLES type errors observed in Grass and SmoothCluster shaders without modifying
the engine. Set `PBX_FIX_SHADER_INDICES=0` to disable the workaround. In one
25-second place 11765852158 run, shader creation/link failures dropped to zero;
some missing-variant warnings remain. Visual depth artifacts require in-game
verification, not just successful compilation.
In one walk-around profile, the window config reported depth/stencil 0/0;
the scene attachment is still unknown. Later 120-swap windows averaged
18–23 ms, with occasional 47–438 ms gaps and typically sub-2 ms average swap
calls. Loading windows were much slower. This indicates uneven frame delivery,
but the swap probe alone cannot attribute the work to CPU, GPU or streaming.

The capture `microprofile-20261215-195206.x.html` contained two 533–553 ms
frames one second apart: `TimerTickerJob` → `TS::JobStep` on a worker, while
other workers were mostly sleeping. That scope does not by itself identify the
underlying operation. A separate `perf record` join profile revealed a concrete
loader bottleneck: the `pthread_getspecific` diagnostic wrapper called `getenv`
on every TLS lookup even with tracing disabled; `getenv` and `strncmp` on one
worker accounted for roughly 47% of sampled cycles. The debug setting is now
read once at startup. In a subsequent unattended 40-second join, after loading,
120-swap windows averaged roughly 16.7 ms with no >50 ms gaps; this does not
yet prove the original walk-around stutter is gone. `PBX_DEBUG_TLS` still enables
logging when set before launch.

The later `microprofile-20261217-185828.x.html` showed 295–302 ms frames with
`TimerTickerJob` running concurrently with lighting upload or present. A live
CPU profile showed the same worker spending roughly 29% of sampled cycles in
glibc `int_mallinfo`, called from the engine's Android `mallinfo` import. glibc
walks and locks allocator arenas, so the operation grows more expensive as the
heap fragments. There is also an ABI mismatch: Android's ten fields are
`size_t`, whereas glibc's legacy `mallinfo` fields are `int`. At startup the
loader rebinds **only the engine's** PLT entry to an Android-ABI function that
reads `/proc/self/statm` instead. The returned `arena` and `uordblks` are an
approximation of process anonymous resident memory, not exact glibc heap
statistics; other fields are zero. Native glibc callers remain untouched.
The loader logs `[mallinfo]` when this is installed. A short test no longer
sampled `int_mallinfo` in the engine; long-session verification is still needed.
`python3 -m unittest discover -s tests` checks the ABI and targeted rebinding.

* **The engine's own matchmaking does not complete.** A join that names no
  server (`joinRequestType 2`) enters the game stage but never issues its join
  request and ends on the app's "Unknown Status" dialog. Every UI and CLI entry
  point therefore names a server: server-list entries and `gameInstanceId`
  links carry one, and `./pbx join`, `./pbx open` and the Play button resolve
  one automatically from the public server list (see *Joining a game*). From
  the command line:

  ```sh
  ./pbx join 920587237 universe=383310974 instance=<server-guid>
  ```

  `type=2` still forces the broken matchmake path for experiments.
* **Fast flags are still resolved from the settings document, not from Java.**
  The engine's Java-side flag provider is empty
  (`NativeFlagsInitResult.<init>(I)` is not implemented), so runtime FFlag
  *overrides* are not settable from the Java side. The bulk of the server-side
  configuration now comes in through the client-settings document instead
  (*Client settings*).
* **No in-app login.** There is no login, QR, passkey or cross-device flow: a
  session is supplied out of band with `PBX_COOKIE_FILE`/`.ROBLOSECURITY` (see
  *Logging in*). The app shell's own login page is the Java/WebView
  `LoginNative`, which this runtime has no equivalent for.
* **Web pages open in the host browser, not in the app window.** The client's
  web views (server list, `GenericWebPage`, purchases, some settings) are a
  message-bus protocol the loader satisfies by handing the URL to `xdg-open`
  (see *Web pages*); the app window shows the engine's empty overlay only until
  the page is reported closed. There is no embedded browser and no JS↔native
  bridge, so pages cannot call back into the client.
* **Audio output uses PulseAudio through FMOD's Java `AudioDevice` path** (see
  *Audio*); the OpenSLES/OpenMAX AL shims are still silent no-ops, and mediaNDK
  video is stubbed. FMOD may still log `FMOD_RESULT:28/51/67` for platform paths
  it probes but does not use.
* **A few assets are unresolved in the log** but do not affect bring-up:
  `LocalStorageManager is not available` (the Java-side app-storage protocol
  handler is not implemented; the browser tracker id that would live there is
  injected as a cookie instead, see *Logging in*), some
  `Default*VS/… shader is not available` warnings from the GLES/GL path (see
  *Diagnosing graphics depth and loading hitches*), a
  `rbxthumb://…&id=0` thumbnail failure, and the wrap-deformer mesh fetch.
  Vulkan is not activated (`Mode 6 failed: Android version is too old`); the
  engine falls back to GLES3, which renders correctly.
* **Version-pinned reverse engineering.** Many hooks use fixed link-time
  offsets or fingerprints for the pinned build `2.742.1059` (input context
  offsets, `MarkFlagsLoaded`, cached-function guards, the disconnect-reason
  table). A different `libroblox.so` will need those re-derived; they are
  documented at each use site.

## Repository layout

```
plan.md            phased bring-up notes and acceptance criteria
README.md          short introduction + build/run instructions
implementation.md  this file: architecture, config, RE notes, troubleshooting
pbx                CLI (fetch/extract/patch/build/compat/check/run/join/probe/inspect)
Makefile           make / make run wrappers around ./pbx
config/            config.toml
tools/             python steps: fetch_apk, extract_apk, patch_elf,
                   check_compat, gen_compat, inspect_entrypoints,
                   dflog_names, common
runtime/           loader (executable) + shims (shared objects)
build/             cmake build tree (generated)
workspace/         cache/apk, extracted apk, patched engine, data/, compat/, bin/
logs/              compat-report.json and other diagnostics
```
