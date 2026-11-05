/* P4 input: translate window events into the engine's exported JNI entry
 * points. The Java client normally does this in android.view.View.onTouchEvent
 * -> NativeInputInterface.nativePassInput; we call the same natives directly. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Resolve the engine's input natives on the dlopen'd libroblox handle and
 * install the window input sink. Safe to call with a NULL handle (no-op). */
void pbx_input_attach(void *handle);

/* Tell the input layer the current surface size in pixels; it is forwarded as
 * nativePassInput's trailing view-width/height arguments (which the engine's
 * native implementation currently ignores, but the Java layer always sends). */
void pbx_input_set_viewport(int w, int h);

/* Optional headless self-test: $PBX_AUTO_TAP="x,y@t[;x,y@t...]" emits a
 * synthetic press+release (up to 8 taps) at window-pixel coordinates once the
 * loop reaches time t in seconds (default 12). Coordinates are converted with
 * the same density scale as real window events ($PBX_INPUT_SCALE, default
 * 1/dpiScale). */
void pbx_input_auto_tap_tick(int frame);

/* Diagnostic (only called while tracing): prints the engine's input-context
 * state, including the window/input pointer that nativePassInput consults. */
void pbx_input_probe_gate(void);

/* Synthesize a click at window-pixel (x,y): press now, release on a later
 * frame. Used by `./pbx tap X,Y` (the loader writes a request file). */
void pbx_input_click(float x, float y);

/* Scroll by `d` notches at the current pointer. Used by `./pbx wheel DY`. */
void pbx_input_wheel(float d);

/* Type `text` into the focused TextBox (synthetic key events). Used by
 * `./pbx type TEXT`. Only characters without a modifier are supported. */
void pbx_input_type(const char *text);

/* Nudge the pointer by a couple of pixels. The shell repaints on hover
 * changes, so `./pbx shot` uses this to make a static screen produce a new
 * frame (the engine otherwise only swaps when something changes). */
void pbx_input_nudge(void);

/* Periodic maintenance: delete transient capture files produced within a
 * short window after a plain '1' press when PBX_BLOCK_CAPTURE is active. */
void pbx_capture_cleanup_tick(void);

#ifdef __cplusplus
}
#endif
