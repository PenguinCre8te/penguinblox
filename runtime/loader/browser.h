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
