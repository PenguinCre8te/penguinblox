# PenguinBlox — Native ARM64 Linux Runtime for the Roblox Android APK

**Goal:** one-command pipeline that fetches/caches the latest `arm64-v8a` Roblox APK, extracts
`libroblox.so` + assets, and executes it natively on a glibc aarch64 Linux host via a
Bionic→glibc compatibility layer, a minimal fake-JNI environment, and a Wayland/X11+EGL
window shim.

**Priority (per user):** *get the app working first*. A ready-made APK already exists in the
repo root and is the highest-priority source; the APKMirror download URL is wired in as the
automated source. Phases below are ordered by bring-up criticality, not by architectural
purity.

---

## 1. Host survey (verified)

| Item | Result |
|---|---|
| Arch / OS | `aarch64`, Ubuntu 25.10, kernel 7.1, glibc (Ubuntu 2.41-era) |
| Toolchain | gcc 15.2, clang, cmake 3.31, meson, ninja, make, python 3.13, rustc/cargo |
| Display | Wayland session (`wayland-0`) + Xwayland (`DISPLAY=:1`) |
| Graphics | Mesa EGL 1.5, GLESv2, Vulkan loaders — `libEGL.so.1`, `libGLESv2.so.2` present; dev symlinks exist |
| Libraries | `wayland-client 1.24`, `x11 1.8`, `egl 1.5`, `vulkan 1.4` pkg-config available |
| Java / unzip | `java`, `unzip`, `zipinfo`, `readelf`, `objdump` present; **no** aapt/apksigner/patchelf (not needed) |
| Android pkgs | `android-liblog:arm64`, `android-libbase:arm64` installed at `/usr/lib/aarch64-linux-gnu/android/` (fallback only) |
| Network | Works; APKMirror `download.php` verified → HTTP 302 to a signed R2 URL (1 h expiry, follow with `curl -L`) |
| Rejected sources | APKPure & apkpure API (Cloudflare challenge), F-Droid (not published), uptodown (HTML only), roblox.com download endpoint (redirects to Windows installer) |

**Key hazard found:** `/usr/lib/aarch64-linux-gnu/libc.so` and `libm.so` are **linker scripts
(text)** — unusable as `DT_NEEDED` targets. The compat directory must contain real-ELF
symlinks (`libc.so → libc.so.6`, `libm.so → libm.so.6`, `libdl.so → libdl.so.2`).

## 2. APK survey (verified — `com.roblox.client_2.742.1059-3222`, 234 MB, 2379 entries)

- `lib/arm64-v8a/libroblox.so` — 111,411,576 bytes, ELF64 aarch64 `DYN`, `SONAME libroblox.so`,
  **`BIND_NOW` / `DF_1_NOW`** → every undefined symbol must resolve at `dlopen`.
- `DT_NEEDED`: `libandroid.so, liblog.so, libOpenMAXAL.so, libmediandk.so, libGLESv2.so,
  libEGL.so, libOpenSLES.so, libm.so, libdl.so, libc.so`
- **Entry point: `JNI_OnLoad@@LIBROBLOX` (2840 bytes) is exported** — no need to emulate the
  Java/Kotlin layer to start the engine.
- 555 exported `Java_com_roblox.*` natives (JNI functions the Java side would call).
- **568 undefined symbols**, all versioned against bionic versions
  (`LIBC`, `LIBC_N`, `LIBC_O` in `.gnu.version_r`) → naive `dlopen` on glibc fails with
  *“version LIBC not found”*.
- Undefined-symbol groups → shim ownership:
  - `ANativeWindow_*`, `AAssetManager_*`, `AAsset_*`, `AConfiguration_*`, `ALooper_*` → **libandroid shim**
  - `__android_log_*`, `__android_log_assert` → **liblog shim**
  - `AMediaCodec_*`, `AMediaFormat_*`, `AMEDIAFORMAT_KEY_*` (data symbols), `AMediaExtractor_*` → **libmediandk shim**
  - `slCreateEngine` & friends → **libOpenSLES shim**
  - OpenMAX AL symbols → **libOpenMAXAL shim**
  - `__system_property_get`, `android_set_abort_message` (bionic libc) → **libandroid/liblog shim**
  - 91 `egl*`/`gl*` imports (standard GLES2/3 + EGL) → **Mesa** (aliased) + **EGL wrapper**
  - `pthread_*`, `dlopen`, `gettid`, `strlcpy/strlcat` (glibc ≥2.38 has these), etc. → **glibc**
- Other APK libs (`libtrampoline.so`, `libbacktrace-native.so`, `libzstd-jni…`) — loaded lazily
  or not at all; handled by the same compat dir when needed.

## 3. Architecture

```
                 ┌────────────────────────────────────────────────────┐
                 │ pbx CLI / Makefile  (single entry point)           │
                 └────────────┬───────────────────────────────────────┘
   fetch ──► extract ──► patch+audit ──► build ──► run
                              │              │        │
   ┌──────────────────────────▼──┐   ┌───────▼────────▼─────────────────────┐
   │ Pipeline (Python)           │   │ runtime (C/CMake)                   │
   │  fetch_apk   local→apkmirr  │   │  loader/penguinblox-run             │
   │  cache       sha256+version │   │   ├─ fake JavaVM/JNIEnv (555 natives│
   │  extract     arm64+assets   │   │   │   routed to a stub registry w/  │
   │  patch_elf   strip bionic   │   │   │   logging of unimplemented calls)│
   │              verneed        │   │   ├─ entry: JNI_OnLoad + bootstrap   │
   │  check_compat symbol audit  │   │   │   native-call sequence           │
   └─────────────────────────────┘   │   ├─ window: Wayland (primary) / X11 │
                                     │   │   → ANativeWindow + touch input  │
                                     │   └─ main loop: events→engine→swap   │
                                     │  shims (built .so with Android SONAMEs):│
                                     │   libandroid liblog libOpenSLES      │
                                     │   libmediandk libOpenMAXAL           │
                                     │   libEGL (wrapper→Mesa)              │
                                     │  compat/ (runtime lib dir):          │
                                     │   libc.so→libc.so.6, libm.so→libm.so.6,│
                                     │   libdl.so→libdl.so.2,               │
                                     │   libGLESv2.so→Mesa, + built shims    │
                                     └──────────────────────────────────────┘
```

**Load model:** `LD_LIBRARY_PATH=compat:build/shims` → `dlopen("libroblox.so")`. The dynamic
linker resolves `libc.so` etc. through compat symlinks (reusing the already-loaded glibc
objects via SONAME dedup) and the Android SONAMEs through our shims. The only ELF-level
surgery is **neutralizing bionic symbol versions** (`.gnu.version` entries for `SHN_UNDEF`
symbols set to `*global*`), so references bind to glibc default versions. VERDEF/`LIBROBLOX`
exports left intact.

**JNI model:** we become the JVM. `JavaVM`/`JNIEnv` function tables are static C structs
pointing at our implementations; unknown classes/methods are auto-registered as returning
safe defaults (0/NULL) and logged to `logs/jni_unimplemented.log` for fast iteration.

**Display model:** `ANativeWindow_fromSurface()` returns our own window object. `libEGL`
wrapper interposes `eglCreateWindowSurface`/`eglSwapBuffers` and unwraps our object into the
native type (`wl_egl_window*` on Wayland, `Window` on X11) before forwarding to Mesa.

## 4. Project structure

```
penguinblox/
├── plan.md                    # this file
├── README.md                  # introduction + build/run instructions
├── implementation.md          # architecture, config, RE notes, troubleshooting
├── Makefile                   # ENTRY POINT: make fetch|extract|patch|build|check|run|all
├── pbx                        # thin CLI wrapper (./pbx run, ./pbx fetch …)
├── config/config.toml         # apk sources, window size, backend, dirs
├── tools/                     # Python orchestration
│   ├── common.py              # paths, logging, subprocess helpers
│   ├── cache.py               # sha256/version metadata (workspace/cache/state.json)
│   ├── fetch_apk.py           # source priority: local APK → apkmirror direct URL
│   │                          #   → apkmirror HTML scrape → $PBX_APK_URL
│   ├── extract_apk.py         # selective unzip: lib/arm64-v8a/**, assets/**, manifest
│   ├── patch_elf.py           # zero version refs for SHN_UNDEF in .gnu.version;
│   │                          #   unpack Android APS2 .rela.dyn -> standard RELA
│   ├── check_compat.py        # UND audit vs glibc + shim exports; exit≠0 if unresolved
│   └── inspect_entrypoints.py # lists JNI_OnLoad / Java_* natives / bootstrap candidates
├── runtime/
│   ├── CMakeLists.txt
│   ├── loader/                # executable: penguinblox-run
│   │   ├── main.c             # argv/env, setup dirs, dlopen, bootstrap, main loop
│   │   ├── jni/fake_jvm.c|.h  # JavaVM/JNIEnv tables (pure C, no NDK required)
│   │   ├── jni/stubs.c        # FindClass/GetMethodID/Call* impls + registry
│   │   ├── jni/bootstrap.c    # ordered native-call sequence (files, settings, GL init)
│   │   ├── jni/app_bridge.c   # app-shell Java objects/fields (PlatformParams, DeviceStaticParams)
│   │   ├── jni/join.c         # StartGameParams + nativeAppBridgeV2StartGameWithParam
│   │   ├── window/window.h    # backend-agnostic surface interface
│   │   ├── window/wayland.c   # wl_display + xdg-shell + wl_seat (primary)
│   │   ├── window/x11.c       # XCreateWindow fallback (Xwayland)
│   │   └── window/input.c     # pointer/touch/keyboard → Android key/motion mapping
│   ├── shims/
│   │   ├── common/anw_contract.h  # shared PbxWindow layout w/ EGL accessor
│   │   ├── libandroid/        # ANativeWindow, AAsset(+Manager), ALooper(epoll), AConfiguration,
│   │   │                      #   __system_property_get, android_set_abort_message
│   │   ├── liblog/            # __android_log_* → stderr + journald tag "pbx"
│   │   ├── libEGL/            # wrapper: exports egl*, DT_NEEDED libEGL.so.1 (Mesa),
│   │   │                      #   unwraps ANativeWindow → wl_egl_window/Window
│   │   ├── libOpenSLES/       # slCreateEngine etc.: valid vtables, silent/no-op audio
│   │   ├── libmediandk/       # AMediaFormat real dict; AMediaCodec_* error stubs;
│   │   │                      #   AMEDIAFORMAT_KEY_* exported as real char[] strings
│   │   └── libOpenMAXAL/      # engine/player interface vtables → no-op
│   └── compat_gen/            # (generated) symlinks: libc.so, libm.so, libdl.so,
│                              #   libz.so, libGLESv2.so, liblog.so … 
├── workspace/                 # generated
│   ├── cache/apk/*.apk + state.json
│   ├── apk/{lib/arm64-v8a,assets,AndroidManifest.xml}
│   ├── patched/libroblox.so   # version-stripped copy (original kept pristine)
│   └── data/                  # fake /data/data + external dirs (logs land here)
└── logs/
```

## 5. Single entry point

```sh
make            # = fetch → extract → patch → build → compat → check  (everything but launch)
make run        # = make + ./pbx run  (launches the game home page)
./pbx fetch|extract|patch|build|compat|check|run|join|probe|clean|status
```

`make` with the pre-placed APK skips download entirely (cache hit by sha256/version).
`./pbx run` fetches/caches the client-settings document first; `./pbx join <placeId>`
boots straight into a game.

## 6. Phased bring-up (priority order — each phase has an acceptance test)

**P0 — Pipeline against the local APK (day 1, unblocks everything)**
1. `fetch_apk.py`: adopt `com.roblox.client_*.apk` in repo root → sha256 into
   `workspace/cache/state.json`; if absent, fetch via configured APKMirror URL
   (`curl -L -A <browser>` follows the 302; handle 1 h key expiry by falling back to HTML
   scrape of the APKMirror release page for a fresh `id`+`key`).
2. `extract_apk.py`: selective extract; verify `lib/arm64-v8a/libroblox.so` present.
3. `patch_elf.py`: copy → `workspace/patched/libroblox.so`, neutralize UND versions.
4. ✅ *Accept:* re-`readelf -V` shows all UND versyms `*global*`; cache reused on 2nd run.

**P1 — Clean `dlopen` (the compatibility floor)**
1. `compat_gen`: libc/libm/libdl/libz/GLESv2 symlinks (real ELF, not linker scripts).
2. Shims: `liblog`, `libandroid` (AAsset backed by extracted `assets/`), `libOpenSLES`,
   `libmediandk`, `libOpenMAXAL` minimal.
3. `check_compat.py`: parse patched `.dynsym` UND list → subtract symbols exported by
   glibc (`ctypes`/`dlsym` probe), our shims (readelf), and Mesa → report/exit code.
   Iteratively add missing symbols to the right shim (put bionic-libc leftovers in libandroid).
   The patched engine has no section table (see P1 note below), so its symbols are
   read from `PT_DYNAMIC` (`DT_SYMTAB`/`DT_STRTAB`, count via `DT_GNU_HASH`).
4. ✅ *Accept:* `penguinblox-run --probe` = `dlopen` succeeds + `dlsym(JNI_OnLoad)` works.
   The audit covers the engine itself (567 undefined symbols in `libroblox.so`, all
   resolving), not just its sibling libraries — and it stays valid while a loader is
   running (read-only `Elf64`).

*Note:* the engine's `.rela.dyn` is an Android APS2 packed-relocation blob that
glibc cannot read; `patch_elf` decodes it and appends a standard `Elf64_Rela`
array, extending the last `PT_LOAD` over the file's former section-header table
(which lives in the `.bss` gap and is zeroed on purpose). That is why tools must
use `PT_DYNAMIC`, not sections.

**P2 — Engine boots under fake JNI**
1. `fake_jvm.c`: `GetEnv`/`FindClass`/`GetMethodID`/`Call*Method`/`New*/Get*String*`/
   `Get/Set*Array*`/`RegisterNatives`/`NewGlobalRef`/`GetObjectClass`/exceptions (no-op).
2. `bootstrap.c` sequence (discover exact names with `inspect_entrypoints.py`, then call):
   `JNI_OnLoad` → `nativeSetFilesDirectory(workspace/data)` →
   `nativeSetExternalDirectory` → settings natives → GL-surface natives once window exists.
3. Asset/config dirs set up; `ALooper` implemented (epoll) since it's imported.
4. ✅ *Accept:* log shows JNI_OnLoad returns JNI_VERSION_1_6, engine writes its own
   log/config files under `workspace/data/`, no unresolved symbols/crash.

**P3 — First frame (the visible milestone)**
1. Wayland backend (`wl_compositor`+`xdg_shell`+`wl_seat`, `wl_egl_window`), X11 fallback.
2. `libEGL` wrapper: `eglGetDisplay→eglInitialize→eglChooseConfig→eglCreateWindowSurface`
   (unwrap window) → `eglSwapBuffers` with damage; forward everything else incl.
   `eglGetProcAddress` to Mesa.
3. Drive surface callbacks into the engine from the main loop; forward resize.
4. ✅ *Accept:* a Roblox window appears on the Wayland session and swaps frames
   (render may be black/garbled initially — iterate via `jni_unimplemented.log`).

**P4 — Interaction & polish**
1. Touch/pointer/keyboard mapping (touch-first game → synthesize motion events; then
   `wl_touch`), audio check (OpenSLES stubs → optional PipeWire backend later),
   mediandk video (stubs → real only if login/videos require it), input focus, crash
   watchdog + `logs/` rotation, implementation.md troubleshooting matrix.
2. ✅ *Accept (input):* a synthetic tap on the connection-error dialog's Retry
   button produces the app's own "Retry in: 2" countdown. The two facts the
   mapping rests on are taken from the client DEX (`Lmk/e;->onTouch`): the action
   argument is the engine's own state code (0 Begin / 1 Change / 2 End), not the
   raw `MotionEvent` action, and every coordinate is divided by the display
   density before it is handed over (`PBX_INPUT_SCALE`, default `1/dpiScale`).
3. ✅ *Accept (docs):* `README.md` (introduction, build/run) and
   `implementation.md` (architecture, config reference,
   troubleshooting matrix, known limitations); `./pbx status|clean` added.
   Verification harness: `./pbx shot` (on-demand PNG of the rendered frame),
   `PBX_DUMP_FRAME` + `PBX_DUMP_AT` + `PBX_DUMP_CROP` (per-frame pixel hashes)
   and `PBX_AUTO_TAP` (timed synthetic taps).
4. ⚠ *Not met:* audio is stubbed, mediandk video is stubbed, and there is no
   crash watchdog / log rotation. These are independent of P4's
   input/polish scope.

**P5 — Engine networking (done)**
1. `bionic_compat.c`: bionic↔glibc `struct addrinfo` ABI fix
   (`PBX_ADDRINFO_LEGACY=1` reproduces the old `HttpError: DnsResolve`).
2. `bootstrap.c`: provision the trust store the engine's statically linked
   libcurl expects (`<filesDir>/exe/cacert.pem`, unpacked from the APK's
   `assets/ssl/cacert.pem`) — without it every request failed with curl 12
   (`CURLE_SSL_CACERT_BADFILE`) reported as `HttpError: Unknown`.
3. Diagnostics: `PBX_POKE` raises a `DFLog` category's level word at runtime and
   `tools/dflog_names.py` recovers the offsets, which is how the abort was
   traced (`[DFLog::HttpTraceError] CURLOPT_ERRORBUFFER: error adding trust
   anchors from file: …`).
4. ✅ *Accept:* `DFLog::HttpTrace` shows `HttpResponse(#… status:401/200 …)`
   with real bodies; `grep -c HttpError` over the engine log is 0; `strace`
   shows TLS/HTTP reads of kilobytes (previously a single 5-byte record header
   per connection, then `close`). The remaining `401`s are the server's answer
   to an unauthenticated client, not transport failures.

**P6 — Lua app bring-up: login + home page (done)**
1. The window renders, the DataModel loads `rbxasset://places/Mobile.rbxl`, the
   Lua VM runs (`ScriptContext` resumes `LuaAppStarterScript`) and the app shell
   reaches `(stage:LuaApp)`. It then routes
   `PlatformAccountRouter → Startup → LoginNative` and idles on Roblox's grey
   login backdrop.
2. Cause: the engine has no authenticated session.
   `users.roblox.com/v1/users/authenticated/app-launch-info` answers
   `401` (*"Authentication token is missing"*, 82 B) at t≈1.2 s, and ~130 ms
   later the shell switches to `LoginNative` — a Java/WebView page this runtime
   cannot render, so it waits forever.
3. Fixed at the call-site level:
   * the session cookie is pushed into the engine's `CookieJar` the way the Java
     shell does it (`nativeSetMultipleCookies`), from `PBX_COOKIE_FILE`
     (default `workspace/data/auth/roblosecurity.txt`); *see*
     implementation.md "Logging in";
   * `./pbx login [value|--file export]` imports a `.ROBLOSECURITY` value
     (bare, header, `Cookie:` line, EditThisCookie JSON, or Netscape
     `cookies.txt`), verifies it against
     `users.roblox.com/v1/users/authenticated`, writes the file above with mode
     `0600`, and stores the account id/name in
     `workspace/data/auth/account.json` so `./pbx run` reports the right user;
     `./pbx logout` forgets both files;
   * `./pbx login` also mirrors the account into the shell's AppStorage
     (`workspace/data/files/appData/LocalStorage/appStorage.json`:
     `UserId`/`Username`/`DisplayName`/`PreviousAccountsList`), because the
     account picker reads that file, not the cookie; without it the shell sits
     on *Signed out* forever. `loader_env()` re-applies the mirror before every
     launch, so a reset does not strand the next boot;
   * the **client-settings document** is fetched by `./pbx` and handed to the
     engine as the JSON it actually parses (`nativeInitClientSettings(settings,
     overrides, signature)` from `workspace/cache/clientsettings.json` + `.sig`).
4. ✅ *Accept:* with a valid `.ROBLOSECURITY`, `app-launch-info` returns `200`
   and the shell leaves `LoginNative` for the logged-in app shell — the home
   page renders (nav rail, search, avatar, friends list with thumbnails).

**P7 — Join a game (done)**
1. Joining on Android is a Java action: the activity builds
   `com.roblox.engine.jni.autovalue.StartGameParams` and calls
   `NativeGLInterface.nativeAppBridgeV2StartGameWithParam(params)`. UI clicks
   are not delivered in this runtime, so the loader plays Java instead
   (`runtime/loader/jni/join.c`, driven by `./pbx join <placeId>`).
2. **Root cause of the old disconnect reason 257** was the missing
   client-settings document: without it the join-transport rollout flags
   (`DFFlagEnableJoinTicketV22`, `DFIntJoinTicketV2RolloutHundredthsPercentage`,
   `DFFlagJoinTicketAPIsecurityToken`) stayed at their compiled-in defaults, so
   the client presented a legacy ticket the modern `RCC` rejects
   (*"authentication failure … please upgrade"*). Fixing P6's settings hand-off
   fixed the join.
3. `join.c` serves the 22 `StartGameParams` getters from `PBX_JOIN_*` and calls
   `nativeAppBridgeV2StartGameWithParam` at boot (`PBX_JOIN_AT`, default 0).
4. ✅ *Accept:* `./pbx join 1818` reaches a live server —
   `! Joining game '<guid>' place 1818 …` → RakNet `OpenReq`/`OpenRep` →
   `App Level connection accepted!` → `RakNetPasswordAccepted` →
   `Replicator created` → `Server Prefix: 0.743.0.7431129_…`, the world renders
   (avatar, leaderboard, health bar, touch controls), and the log carries **no**
   disconnect reason 257.

**P8 — Proper desktop window (titlebar + scaling) — done**
1. ~~Replace the borderless surface with a real toplevel~~ — Wayland requests
   server-side decorations via `zxdg_decoration_manager_v1` (fallback: whatever
   the compositor does by default) and advertises a 320×240 minimum;
   X11 publishes `WM_CLASS` / `_NET_WM_NAME` / `_NET_WM_PID` /
   `WM_NORMAL_HINTS` and lets the WM decorate.
2. ~~Scaling~~ — `wl_surface.preferred_buffer_scale` (integer) and
   `wp_fractional_scale_manager_v1` + `wp_viewporter` (fractional) are handled;
   the EGL buffer is `logical × scale`, and `PlatformParams.dpiScale` is
   reported as `PBX_DPI_SCALE × bufferScale` so the engine's logical UI size is
   constant on HiDPI while rendering happens at native resolution. Input stays a
   plain `1/PBX_DPI_SCALE` mapping.
3. *Resize* — the engine reads the surface geometry exactly once (measured:
   `ANativeWindow_getWidth`/`eglQuerySurface` once each), so a resize left it
   painting the old layout into the new buffer. Fixed by re-issuing
   `nativeAppBridgeV2UpdateSurface{App,Game}WithPlatformParams` on every size
   change, mirroring the real activity's `surfaceChanged`.
4. Also fixed: the X11 backend had **no input translation at all** (event mask
   set, events discarded) — pointer motion/enter/leave/buttons/wheel, keys
   (X keycode − 8 = evdev) and focus are now forwarded.
5. *Accept:* met — titlebar renders, dragging/resizing re-lays-out the UI
   correctly, mouse/touch land where aimed, and the HiDPI path was validated
   with `PBX_TEST_SCALE=1.5` (identical layout, 1.5× render resolution).

**P9 — WebView (page URLs open in the host browser) — done**
1. Roblox's UI hands many flows to the platform webview — the **server list**,
   `GenericWebPage`, purchases, some settings. It is not a native Java call the
   engine makes and not HTTP from Lua either: it is a **message-bus protocol**.
   The engine's `WebViewService` publishes `openWindow`/`mutateWindow`/
   `closeWindow` on `MessageBus`, and the app's Java `WebViewProtocol` hosts an
   `android.webkit.WebView` on the other end. Measured on a tap: **no** new JNI
   call, **no** HTTP, no `openNativeOverlay` — only bus traffic. With nothing on
   the other half of the bus the whole app is covered by the engine's empty
   webview overlay, i.e. a blank white screen.
2. The engine exports the `Java_com_roblox_protocols_webview_WebViewProtocol_*`
   natives, so the loader plays Java directly
   (`runtime/loader/jni/webview.c`): call them for the protocol's keys,
   `doSubscribeRaw` the three window channels, answer the `isAvailable` request,
   call `initializeAndroidWebViewProtocol()`, and hand each URL in the payload
   to `xdg-open`. When the page has been handed off it publishes
   `handleWindowClose`, which is what the Java `WebViewProtocol.v()` does, so the
   engine drops its overlay and the shell navigates back.
3. Root cause of "we captured nothing": the bus is keyed by
   `MessageBus.getMessageId(protocol, method)`, **not** by the method name. The
   first version subscribed under `"openWindow"`, so the engine's messages landed
   on a key nobody listened to and vanished without a trace.
4. ✅ *Accept:* met — tapping a game's **Servers / View ›** row (or letting the
   shell restore that route) delivers
   `{"url":"https://www.roblox.com/games/servers-section/<placeId>","title":"Servers"}`
   to the loader, the host browser opens the server list, and the app window
   returns to the game page instead of the blank overlay.
5. Not done: the internal path (a real WebKitGTK/CEF engine in a Wayland
   subsurface, JS↔native bridge, cookies shared both ways). The external path is
   the smallest first step the plan called for.

**P10 — desktop UI: device profile, desktop controls, keyboard — done**
 1. The universal client renders a *phone* UI (bottom tab bar, touch
    affordances) because the platform answers say so. Nothing in
    `GlobalBasicSettings_13.xml` (that is `UserGameSettings` — camera/controls)
    switches it: the lever is the **device profile** the engine reads at startup,
    so the loader answers `Activity.isTouchDevice() == false`,
    `isMouseDevice() == true` and reports `dpiScale` `1.0` (1 logical pixel per
    physical pixel). The shell then picks its desktop layout — the side
    navigation rail, hover menus and desktop scrollbars (confirmed on screen).
 2. Selection: `PBX_PLATFORM=desktop|mobile`, driven by `config/config.toml`
    `[runtime] platform` (default **desktop** — this is a desktop port); the
    environment variable overrides the config. The profile also picks the input
    mode (`mouse` vs `touch`), whether the keyboard is delivered, and whether the
    compositor cursor is hidden.
 3. Pointer density was the cursor-alignment bug: both backends defaulted the
    pointer density to a hardcoded `2.0` while the engine was told
    `dpiScale = 1.0`, so every real pointer coordinate was halved (correct at the
    top-left, sliding off toward the bottom-right). Both now use
    `pbx_default_dpi_scale()`, and the same constant is reported from the
    `dpiScale`/`isTouchDevice` JNI answers.
 4. **OS cursor**: the engine paints its own cursor from
    `assets/content/textures/Cursors/KeyboardMouse/*`, so the compositor arrow
    was a second cursor. Wayland now unsets it
    (`wl_pointer_set_cursor(…, NULL, …)`) and X11 installs a 1×1 transparent
    pixmap cursor; both only on the desktop profile (a touch profile has no
    engine cursor, so the OS one stays).
 5. **Keyboard**: the translation existed but was gated off by default
    (`PBX_INPUT_KEYS` unset ⇒ every key dropped in `do_key()`). The desktop
    profile enables it. The engine's `nativePassKeyEvent` wants the **evdev
    scancode** — its own 128-entry table (0xd2cb28, → an internal key enum, then
    0xd2d24c → character) is indexed by scancode (`T[44] → 'z'`, `T[57] → ' '`,
    `T[1] → ESC`) — so the scancode is forwarded unchanged. The first version
    translated to `android.view.KeyEvent` codes, which put every key on an
    unrelated one: evdev 44 (z) *is* the Android code 54, and the table reads 54
    back as `KEY_RIGHTSHIFT` — reported as "z is shift". `PBX_TRACE_INPUT=1` now
    resolves the engine's tables for every key it forwards.
 6. **Scroll**: a wheel notch is the *inverse* of an Android touch drag and far
    larger than a finger flick, so `do_wheel()` sends `delta × sign × scale`
    (`PBX_WHEEL_SIGN=-1`, `PBX_WHEEL_SCALE=1/3`).
 7. **TextBox text is an IME, not key events.** The engine forwards no
    `nativePassKeyEvent` for a focused TextBox: it calls Java's
    `NativeGLJavaInterface.showKeyboard(id, multiline, utf8Text,
    NativeTextBoxInfo)` and expects the Java `RbxKeyboard` (an `EditText`
    overlay) to push edits back via
    `NativeGLInterface.syncTextboxTextAndCursorPosition2(text, cursor)` /
    `nativePassText(id, text, commit, cursor)`. With no Java the login form
    accepted nothing. The loader now plays the IME (`jni/textinput.c`): focus
    state, a US-layout editor over host keys (shift/caps/backspace/enter),
    UTF-8 buffer, and the two engine calls. `nativePassText`'s commit path is
    the only one that makes the engine paint the value (and it also ends the
    IME session), so it is debounced to a typing pause instead of running per
    keystroke — committing per letter was what blurred the field after every
    character. The engine deliberately paints no glyphs in a focused box: the
    platform overlay owns that (the official launchers do the same), so the
    loader draws it — `loader/overlay.c` shapes the buffer with FreeType using
    `NativeTextBoxInfo`'s rect/font/colour (password fields, `textInputType 5`,
    are masked with bullets), and `shims/libEGL/eglwrap.c` composites the tile
    over the engine's back buffer before each swap. With the overlay painting,
    the paint-commit is no longer needed at all, so it is off by default and the
    field keeps focus while typing. Also fixed here: `pbx_jni_register()` now refreshes method ids
    the engine had already resolved, so a shim registered after bootstrap
    (this one, WebView's) actually binds.
 8. ✅ *Accept (partial):* the desktop layout renders, the pointer is aligned,
    the OS cursor is gone (engine cursor visible), scrolling is reversed and
    damped, and `./pbx join` runs a live game with the desktop profile. Still
    open at the time: the app-shell **Join** button — closed in P12 (it
    publishes a launch request on the message bus, and nothing was subscribed
    to it). TextBoxes now type live, with a caret and
    password masking, and no longer blur on a typing pause.

**P11 — embedded browser: verification challenge calls back — done**
 1. The login **verification challenge** ("are you a robot") is a WebView page.
    P9 handed the URL to the desktop browser, where the challenge *succeeds*
    but the app never hears about it: the challenge sets session cookies
    **inside the browser**, and the Android Java layer is what copies them into
    the engine's `CookieJar` (`NativeSettingsInterface.nativeSetMultipleCookies
    (url, cookies)`, the only caller is `Lsg/y0;->S0()`). An external browser
    cannot share its cookie store, so the shell keeps seeing a signed-out
    session.
 2. The platform is now an **in-app browser**: `runtime/browser/main.c`, a
    GTK4/WebKitGTK 6.0 window that runs as its own process (GTK wants to own a
    main loop; the loader's is the Wayland/EGL one) and talks to
    `runtime/loader/browser.c` over a socketpair — `READY`, `NAV <url>`,
    `COOKIES <url> <list>`, `DONE <url>`, and `NAV`/`CLOSE` back.
 3. Cookie flow: every committed navigation reports the `www.roblox.com` and
    `apis.roblox.com` cookies (WebKit's `get_cookies` includes HttpOnly, so
    `.ROBLOSECURITY` is there); the loader calls `nativeSetMultipleCookies` on
    the running engine and persists `.ROBLOSECURITY` to
    `workspace/data/auth/roblosecurity.txt` for the next boot.
 4. `handleWindowClose` is now deferred until the browser window closes (P9 sent
    it immediately, which navigated the shell away underneath the user), and an
    engine `closeWindow` message closes our window.
 5. `PBX_WEBVIEW=embedded` (default) | `external` (`xdg-open`, P9 behaviour) |
    `log` | `off`; `PBX_BROWSER_BIN` overrides the helper path. The helper is
    optional at build time — without GTK4/WebKitGTK dev files CMake skips it and
    the loader falls back to `xdg-open`.
 6. **xdg-open integration**: every other URL the app asks the host to open
    (`openNativeOverlay`, external fallback, deep links the browser refuses to
    navigate) goes through `xdg-open`, so desktop defaults are respected.
 7. *Accept:* the challenge completes in the PenguinBlox window, the loader
    logs the pushed cookies, and closing the window makes the shell retry and
    land signed in.
 8. **Fixed (2026-10-21): the app shell was never listening.** The hybrid
    bridge did emit `challengeCompleted`, and the native
    `signalJavascriptCallback` did publish `{"command": …}` on
    `WebView.handleJavascriptCallback`, but nothing consumed it. The consumer is
    `RBX::WebViewProtocolCore`, built lazily by
    `Subsystem<IWebViewProtocol>` and subscribed to that bus id (plus
    `WebView.handleWindowClose`) in its constructor.
    `initializeAndroidWebViewProtocol()` gets a subsystem handle, installs the
    platform object on the core, and then **releases the handle**; the subsystem
    only owns its instance while a handle is alive, so the core was destroyed
    before the call returned and its subscriptions with it. In the Android
    client a Java object keeps that handle; the loader now takes one itself
    (`pbx_keep_protocol()`, called before the init so the init fills in the same
    instance) and never releases it. With that, the engine logs
    `challenge-completed to WebViewService`, retries the login and lands on
    Home: `DID_LOG_IN {"userId":7406854450,…}` → `APP_READY Home` →
    `LUA_HOME_PAGE_LOADED`. The same wire also delivers `handleWindowClose`,
    so the overlay comes down on its own.
 9. Page callbacks take the Android route by default
    (`WebViewProtocol.u()` → `signalJavascriptCallback` → bus); `PBX_JS_ROUTE`
    can pin an older channel (`dms`, `mem`, `all`) for debugging. Other
    loader-side flags for this work: `PBX_WEBVIEW`, `PBX_WEBVIEW_KEEP`,
    `PBX_BROWSER_AUTOCLOSE`, `PBX_BROWSER_UA`, `PBX_BROWSER_SNAPSHOT`,
    `PBX_BROWSER_DUMP_DOM`, `PBX_TRACE_BUS` (see implementation.md).
 10. The browser's own confirmation is independent of the bus: the
    `challengeCompleted` page callback closes the embedded window 1.5 s after
    the bare `/challenge/cdn/hybrid` navigation
    (`PBX_BROWSER_AUTOCLOSE`), and the loader then publishes
    `WebView.handleWindowClose`.

**P12 — the Play button: launch over the message bus — done**
 1. The experience page's blue **Play** button did nothing in this runtime: taps
    produced only `[input]` lines — no JNI call, no HTTP request, not even a log
    line, while the `…` and join-with-friend buttons next to it responded. The
    button is not disabled and does not call Java: the app shell *publishes* a
    launch request on the message bus, under the id returned by the native
    `Java_com_roblox_universalapp_experience_JNIExperienceProtocol_getLaunchId`
    — a constant, `Game.launch`.
 2. On Android the only subscriber is the Java class `Lcm/a;`
    (ExperienceProtocol):
    `MessageBus.t(getLaunchId(), cb)` → `g(cb)` wraps it → `doSubscribeRaw`,
    then `Lcm/a$a.a(JSONObject)` hands the payload to `Lsg/p;->b`, which
    requires `placeId>0` (or `conversationId>0`) before `Lsg/p;->j`
    ("startLaunchGame") → `ExperienceSession` → `wh/h0.C` →
    `nativeAppBridgeV2StartGameWithParam`. The fake JVM never runs `Lcm/a;`, so
    no subscriber existed and the publish vanished silently — a missing
    subscriber, not a broken button.
 3. Fix, loader-side (`runtime/loader/jni/launch.c`): dlsym `getLaunchId()` and
    `doSubscribeRaw`, subscribe under the returned key and claim every payload.
    `getLaunchId()`'s string lives in `.bss`, so it has to be *called*; and
    `MessageBus.u()` hands its argument straight to `doSubscribeRaw` without
    `getMessageId()` — the return value already is the message id. Registered
    from `bootstrap.c` beside `pbx_webview_init()`, so it holds with
    `PBX_WEBVIEW=off`.
 4. Two delivery routes, one handler: the engine may resolve `run` either on
    our object's class (`pbx/LaunchCallback`, registered in launch.c) or on
    `com/roblox/universalapp/messagebus/RawCallback` — `doSubscribeRaw`'s
    declared parameter type. `webview.c` owns that class and now registers its
    impl table *before* the `PBX_WEBVIEW=off` early return; its handler forwards
    launch payloads to `pbx_launch_on_payload()` first, because a URL-less
    payload would otherwise read as the engine's close-window message and shut
    the browser. A message reaches exactly one of the two.
 5. The payload is queued under a mutex and drained by the main loop into
    `pbx_join_start_request()` — the same join path as a server-list deep link,
    so `StartGameParams` is built on the main thread. The launch JSON carries
    `placeId`, `joinAttemptId`, `joinAttemptOrigin` (no user, no universe), and
    `join.c`'s getters now prefer a dynamic request over the `PBX_JOIN_*`
    environment (`userId`, `accessCode`, `linkCode`, `launchData`,
    `joinAttemptId/Origin`, `reservedServerAccessCode`, plus the previously
    missing `gameIdToExclude`); the deep-link parser gained the three codes.
 6. ✅ *Accept:* on the Brookhaven page a tap on Play logs
    `[launch] request: {"placeId":4924922222,…}` →
    `[join] nativeAppBridgeV2StartGameWithParam(…) -> 1` →
    `onGameLoaded … placeId:4924922222`, and the world renders.
    `StartGameParams` does not expose an *instance field*, but the engine's
    join request takes the server instance through `gameId`; that is what the
    follow-up "joining wrong server" fix established: `jg_gameId` returns the
    link's `gameInstanceId` and `joinRequestType` becomes 3, so a server-list
    link joins that exact server (verified against a public server instance;
    a plain placeId join is type 2 and can still land on a bad matchmake
    assignment).

**P13 — leaving a game returns to a live app shell — done**
 1. Symptom: after leaving a game (menu → Leave → confirm) the Home page kept
    rendering and kept honoring window resizes, but **no input worked** — taps
    and typed text vanished. With `PBX_TRACE_INPUT=1` the loader showed every
    event being forwarded (`tap request`, `mouse.button`, `type request`), the
    engine's per-kind input gates (`ctx+2408/2424/2464`) staying populated, and
    the gate's subscriber list intact — i.e. the event entered the engine and
    was dropped downstream, not lost in the shim.
 2. Root cause: the app shell is a *fragment*. Starting a game covers it, the
    framework destroys its surface and the client answers
    `wh/e.G() → nativeAppBridgeV2PauseApp` (+`setTaskSchedulerBackgroundMode`).
    The loader never paused the app, so on leave the un-hide path
    (`wh/a.P0(false) → wh/e.F` = `StartAppWithParams`) had nothing to resume —
    the app-side input context stayed dead and Home ignored pointer events.
    `gameDidLeave` (the engine→Java callback that starts the whole dance) also
    had no fake-JVM implementation, so nothing happened at all.
 3. Fix, three pieces:
    - `fake_jvm.c`: implement `NativeGLJavaInterface.gameDidLeave()` — queue an
      app restore (`pbx_bootstrap_game_did_leave`).
    - `join.c`: call `nativeAppBridgeV2PauseApp` right before
      `nativeAppBridgeV2StartGameWithParam`, mirroring the app fragment's
      `surfaceDestroyed` (`wh/e.G`). Applied to both join routes (Play button
      and `./pbx join`), since both funnel through `pbx_join_start`.
    - `bootstrap.c`: after `gameDidLeave`, replay the client's own leave
      sequence — `applicationForegrounded`, `gameBackgrounded`,
      `nativeOnExperienceSessionPause`, `nativeAppBridgeV2LeaveGame`,
      `nativeAppBridgeV2PauseGame` (from `ExperienceSession.D(true)` + the game
      surface's `surfaceDestroyed`), then the app fragment un-hide
      (`StartAppWithParams`) and `UpdateSurfaceAppWithPlatformParams`. The
      `LeaveGame`/`PauseGame` pair runs on a detached worker: the client posts
      it to its executor, and calling it inline waits on the main thread —
      deadlock.
 4. ✅ *Accept:* after Leave the search field focuses and typed text produces
    suggestions (`brook`, `hat`); in-game input, the menu, and resize all keep
    working, and the fix reproduces across runs.
 5. False leads recorded for the next session: the engine "scale" object
    (`0x59db550`) returning null after leave only skips coordinate rescaling
    (`cbz x0` at `0x59dcbb8`), and the per-gate subscriber list post-leave is
    *identical* to a fresh boot — the drop was never in the shim or the
    subscriber dispatch.

**P14 — audio output: FMOD's Java AudioDevice over PulseAudio — done**
 1. Symptom: no game audio was audible and the client only offered
    **NoSound Driver** as the output device. `PBX_TRACE_JNI=1` showed the
    engine calling `org/fmod/FMOD.checkInit()Z`,
    `org/fmod/FMOD.supportsAAudio()Z`, `org/fmod/AudioDevice.<init>()V` and
    `org/fmod/AudioDevice.init(IIII)Z`; the fake JVM answered 0 to all of
    them, so every FMOD output backend failed and it fell back to NoSound.
 2. Reverse engineering: FMOD is linked **into `libroblox.so`** — no
    `libfmod.so` ships in the APK. Its Java half is in `classes.dex`:
    `checkInit()` = `gContext != null`; `supportsAAudio()` =
    `Build.VERSION.SDK_INT >= 27`; `AudioDevice.init(IIII)Z` takes
    `(channels, sampleRate, framesPerBuffer, bufferCount)`, allocates an
    `AudioTrack` with `getMinBufferSize` + PCM16 and starts it;
    `write([BI)V` = `mTrack.write(data, 0, len)`; `close()` = `stop()` +
    `release()`. AAudio is the *platform* library `libaaudio.so` (resolved
    with `dlopen` at run time), never an APK payload, so it cannot work here
    as-is.
 3. Fix (`runtime/loader/jni/audio.c`, registered from `pbx_jni_init`):
    - `checkInit() = true`, `supportsAAudio() = false`,
      `supportsLowLatency() = false` → FMOD selects the Java `AudioTrack`
      path instead of looking for AAudio;
    - `AudioDevice` is backed by `pa_simple` (`libpulse-simple`): `init`
      opens PCM16 playback at the requested rate/channels with a 60 ms
      target buffer, `write` blocks exactly like `AudioTrack.write` (that
      blocking is the mixer's pacing clock, so no extra thread or ring buffer
      is needed), `close` frees the stream;
    - `getOutputSampleRate` / `getOutputBlockSize` answer 48000 / 512 if a
      future build asks natively.
 4. ✅ *Accept:* game audio is audible; `pactl list sink-inputs` shows an
    uncorked `s16le 2ch 48000Hz` stream owned by `PenguinBlox`; the loader
    logs `[audio] AudioDevice.init … -> pulseaudio …` and no `NoSound`
    fallback. If PulseAudio is unreachable the loader logs
    `pa_simple_new failed` once and the engine keeps rendering silently.

**P15 — the text overlay in every TextBox: search bar, in-game chat — done**
 1. Symptom: typed text was visible only in the login page's field. The Home
    search bar, the in-game chat input and every other TextBox stayed blank
    while the loader's IME buffer did receive the characters (the engine's own
    value changed, the screen did not).
 2. Root cause: the engine draws no glyphs for a *focused* TextBox — on Android
    the platform IME (`RbxKeyboard`, an `EditText` laid over the field) owns
    that text, and this runtime substitutes the loader overlay
    (`runtime/loader/overlay.c`). The overlay's geometry comes from the
    `NativeTextBoxInfo` the engine passes to
    `NativeGLJavaInterface.showKeyboard`. Focusing a non-login field makes the
    engine call `showKeyboard` **twice**: first with the laid-out rect (e.g.
    `326,34 358x36`), then again for a re-focus with a fresh id whose
    `NativeTextBoxInfo` is still all zeroes. The zero rect set
    `t.ov.active = 0` and the overlay was switched off for the rest of the
    focus. The login page only performs the first call, which is why it always
    worked.
 3. Fix (`runtime/loader/jni/textinput.c`): remember the last non-empty rect
    with the field's style (`fontSize` + `textColor`) for 3 s
    (`RECT_REUSE_WINDOW`) and use it when the follow-up call arrives empty; a
    genuinely new field (different style) still switches the overlay off/on
    normally.
 4. ✅ *Accept:* with `PBX_TRACE_TEXT=1`, clicking the Home search bar logs
    `[text] empty rect, reusing 326,34 358x36` and keeps `overlay=1`; typing
    renders `hello world` in the field with a caret and refreshes the
    suggestions. The in-game chat box (`field rect 78,264 232x18`) renders
    `hello chat` with the caret and shows its send button. Verified by the
    loader tests and confirmed by the user on the installed client.

**P16 — installable application: XDG layout, desktop launcher, roblox:// handler — done**
 1. `install.sh` builds the runtime with `./pbx all` and installs it to
    `$PBX_PREFIX` (default `/opt/penguinblox`); `.pbx-install` next to `pbx`
    marks the tree read-only and switches the CLI to the XDG directories.
    Every mutable byte then lives in `~/.local/share/penguinblox` (session,
    engine files, app data, screenshots), `~/.cache/penguinblox` (downloaded
    settings) and `~/.config/penguinblox/config.toml`. `tools/common.py`
    resolves the same roots (`data_root()`, `cache_root()`, `config_path()`)
    and exports `PBX_DATA_DIR` to the loader; `PBX_DATA_DIR`, `PBX_CACHE_DIR`
    and `PBX_CONFIG` override each one for tests.
 2. `./pbx open <url>` is the scheme entry point: it maps
    `roblox://experiences/start?placeId=…&gameId=…&gameInstanceId=…`, the
    legacy `roblox://placeId=…`, `robloxmobile://…` and
    `https://www.roblox.com/games/start?…` links to the `PBX_JOIN_*`
    variables. With a client running, the URL is queued in the same `.join`
    request file `./pbx tap` uses and drained on the loader's main thread;
    otherwise a new client boots straight into the join.
 3. Desktop integration (all user-level, no root): `penguinblox.desktop`
    (category Game, `penguinblox.svg` icon, `Keywords`, `StartupWMClass`) and
    `penguinblox-roblox-scheme.desktop` are installed under
    `$XDG_DATA_HOME/applications`, with `Exec`/`TryExec` rewritten by the
    installer to the absolute `$PREFIX/pbx` (a desktop session does not
    reliably inherit `~/.local/bin`). The window advertises the matching
    identity: Wayland `xdg_toplevel.set_app_id("penguinblox")`, X11
    `WM_CLASS = penguinblox/PenguinBlox`, and the desktop entry sets
    `StartupWMClass=PenguinBlox`, so the taskbar groups them. `xdg-mime`
    registers the handler for both `x-scheme-handler/roblox` and
    `x-scheme-handler/robloxmobile`; `desktop-file-validate` passes.
 4. Fresh installs: the app shell decides "signed in" from its own AppStorage
    mirror, not from the cookie jar, so `login` writes the account fields into
    `appStorage.json`. Before the engine has ever run that file does not exist,
    so `config/appStorage.fresh.json` (the 7 default keys a real client creates
    on first run) is tracked and used as the seed.
 5. Installer details: `workspace/compat` entries are symlinks — relative links
    (the loader's own shims) are dereferenced with `cp -L`, absolute system-lib
    links stay links (`cp -P`); only `workspace/patched/lib` ships (the root
    `libroblox.so` is a 127 MB patch-cache input); `pbx-browser` is copied when
    present; the global command falls back to `~/.local/bin/penguinblox` when
    `/usr/local/bin` needs a password.
 6. ✅ *Accept:* `gtk-launch penguinblox` boots the installed client to the
    Home page in a window the shell groups under the PenguinBlox icon;
    `xdg-open 'roblox://experiences/start?placeId=…'` reaches the running
    client (`[join] deep link …`, `joinRequestType 3`) and cold-starts when
    none is running; every write lands under the XDG dirs; the installed tree
    is 220 MB and boots with `pbx-browser` and the shims as real files.

**P17 — a plain place join picks a server, like the Servers tab — done**
 1. Symptom: `./pbx join <placeId>` (and a Play button click on some pages)
    ended on the app's "Unknown Status" dialog. The loader printed
    `StartGameWithParam(..., instance=(any), type=2) -> 2`, the engine entered
    `stage:UGCGame` and logged `UgcExperienceController: submitStartGameTask`,
    then nothing: no join HTTP request was ever issued. Matchmaking never
    completed. The same place joined fine when the join named a server (a
    Servers-tab click / `gameInstanceId` deep link, `joinRequestType 3`).
 2. The type-2 path is the engine's own matchmake (`gamejoin.roblox.com/
    v1/join-game`) and it stalls before sending anything in this build;
    `type=0` (also matchmake) behaves the same, and the request type is not
    the problem (type 3 with the same params joins immediately). Server names
    are resolved by the app's public server list in both cases, so the CLI can
    make the same choice the user makes in the UI.
 3. Fix (`pbx`): when a join has neither `instance=` nor an explicit `type=`,
    `step_join` asks `games.roblox.com/v1/games/<place>/servers/Public` for
    the server list (filling in `universe=` from
    `apis.roblox.com/universes/v1/places/<place>/universe` when it was not
    given), sorts out full servers and by ping, and sets
    `PBX_JOIN_GAME_INSTANCE`; the engine then gets `gameId=<instance>` and
    `joinRequestType 3`. `./pbx open` does the same for links that carry no
    `gameInstanceId` and rewrites the URL before handing it to a running
    client. `type=2` still forces the old matchmake path for experiments, and
    an unavailable server list falls back to it with a warning.
 4. The Play button had the same problem for the same reason: its launch
    payload is `{"placeId":1818,"joinAttemptOrigin":"ExperienceDetailsPage",
    …}` — no server. `launch.c` forwarded it verbatim, so the engine got
    `joinRequestType 2` and "Unknown Status". Fix: `./pbx server <placeId>`
    prints just the GUID a server-list tap would use (stdout only;
    diagnostics on stderr), and `pbx_join_start_request()` in `join.c` runs it
    through `popen("python3 \"$PBX_ROOT/pbx\" server <place> 2>/dev/null")`
    when the request names no server and `PBX_JOIN_TYPE` is unset, copies the
    GUID into its local `PbxJoinRequest`, and validates the GUID shape before
    trusting it. Any failure leaves the request untouched (matchmaking), so
    the lookup can only improve a join.
 5. ✅ *Accept:* `./pbx join 1818` logs `join: server d8177083-… (3/15, ping
    145)`, then `[join] …(placeId=1818, universe=13058, instance=d8177083-…,
    type=3)`, the engine logs `! Joining game 'd8177083-…' place 1818 at
    10.33.2.223` → `Connection accepted`, and the world renders with the chat
    panel and the player list. `./pbx open
    'roblox://experiences/start?placeId=1818'` joins the same way (the URL is
    rewritten with `gameInstanceId` for a running client). A hand-written
    place-only deep link (`frame.join`) logs `[join] resolved server … for
    place 1818` → `type=3` → `Connection accepted`. A Play click on the
    experience page (launch payload above, `[launch] request: …`) resolves a
    server the same way, joins `type=3`, and renders the world — confirmed by
    the user.

## 7. Risks & mitigations

| Risk | Mitigation |
|---|---|
| glibc/bionic semantic differences in hot libc paths (`pthread_*` layout, `mmap` flags, `sigaction`) | ABI-level compatible on aarch64 for public APIs; `check_compat` + symbol-level run-time logging; wrap only where proven broken |
| BIND_NOW hard-fails on first missing symbol | `check_compat.py` is a hard gate before run; shims grown in response |
| Engine expects Android EGL extensions / `EGL_ANDROID_*` | Wrapper can advertise/alias extension strings; Mesa fallback; log `eglQueryString` diffs |
| Engine hard-requires real audio/video codecs | Audio output goes through FMOD's Java `AudioDevice` over PulseAudio (P14); OpenSLES/OpenMAX AL stay silent vtables; mediandk returns `AMEDIA_ERROR_UNKNOWN` → engine should fall back |
| APKMirror key expiry / HTML churn | Local APK is P0 source; direct URL + scrape fallback + `$PBX_APK_URL` override |
| Fake-JNI surface is 555 natives wide | Registry defaults are safe (0/NULL) and *logged*; fix only what the bring-up path touches |
| Storage: ~234 MB APK + 111 MB .so + extracted assets | Selective extract (arm64 libs + assets only); patched copy reflinked |

## 8. Docs deliverables

- `README.md`: short introduction, requirements and build/run commands.
- `implementation.md`: architecture summary, config reference,
  troubleshooting table (symbol-not-found → run `make check`; black window →
  `WAYLAND_DEBUG=1`/`logs/jni_unimplemented.log`; EGL errors → `MESA_GL_VERSION_OVERRIDE`
  notes; cache reset → `make clean`), reverse-engineering notes.
- Every tool supports `--verbose`; all phases log to `logs/pbx-<phase>.log`.
