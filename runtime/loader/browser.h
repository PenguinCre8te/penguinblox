/* Embedded in-app browser (pbx-browser helper). */
#pragma once

/* The engine handle, so the cookie push can reach nativeSetMultipleCookies. */
void pbx_browser_attach_engine(void *handle);

/* Open url in the embedded window. Returns 0 when the helper is unavailable
 * (the caller then falls back to xdg-open). */
int pbx_browser_open(const char *url);
void pbx_browser_navigate(const char *url);
void pbx_browser_close(void);
void pbx_browser_shutdown(void);
int pbx_browser_running(void);

/* Hand a URL to the desktop (xdg-open): the fallback when the helper is
 * missing, and deep links the browser cannot navigate. */
void pbx_open_external(const char *url);

/* Take a pending game join from a roblox:// deep link (server-list Join).
 * Returns 1 and fills out when one is queued; consume it on the main thread. */
struct PbxJoinRequest;
int pbx_browser_take_join(struct PbxJoinRequest *out);

/* Desktop-initiated join (./pbx open / xdg-open roblox://...): parse the URL
 * (roblox://experiences/start?..., roblox://placeId=... or a
 * games/start web link) and queue the same join the embedded page would have
 * produced. Returns 1 when the URL was a join link. Main thread only. */
int pbx_browser_open_url(const char *url);

/* Debug aid: dump the memory around `needle` (see ./pbx scan). */
void pbx_debug_scan(const char *needle);

/* Run JavaScript in the page (the engine's answer to a bridge command, e.g.
 * the nativeCallback(callbackID, status, params) snippet). */
void pbx_browser_eval(const char *js);

/* Drain work queued by the browser's reader thread (cookie pushes and the
 * window-closed message). Engine calls are only safe on the loader's main
 * thread, so the main loop must call this every iteration. */
void pbx_browser_tick(void);

/* After a successful sign-in the engine's CookieJar holds the new
 * .ROBLOSECURITY; request that the main loop copies it to the session file
 * (JNI is only safe there). Safe from the engine's notification thread. */
void pbx_browser_request_persist(void);

/* Do the copy now, on the main thread. Returns 1 when a session was written. */
int pbx_browser_persist_session(void);
