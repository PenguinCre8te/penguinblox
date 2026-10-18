/* Shared contract between the loader (window backend), libandroid shim and
 * libEGL wrapper. Kept in pure C so every module sees the same layout. */
#ifndef PBX_ANW_CONTRACT_H
#define PBX_ANW_CONTRACT_H

#ifdef __cplusplus
extern "C" {
#endif

/* Our ANativeWindow object. Opaque to callers, but the layout is shared:
 * libEGL needs `egl_native`, the loader needs to keep sizes up to date. */
typedef struct PbxWindow {
    void *egl_native; /* wl_egl_window* (Wayland) or (void*)(uintptr_t)Window (X11) */
    int width;
    int height;
    int format;      /* android window format, default RGBA_8888 */
    int refcount;
    int req_width;   /* last setBuffersGeometry request */
    int req_height;
} PbxWindow;

/* libandroid exports: loader publishes the EGL-native handle once its display
 * backend has created the surface/window. */
void pbx_anw_bind(void *egl_native, int width, int height);
void pbx_anw_resize(int width, int height);
void pbx_anw_get_singleton(PbxWindow **out_window);

/* Buffer scale (physical pixels per logical pixel) negotiated with the
 * compositor. The engine's density (PlatformParams.dpiScale) is reported as
 * baseDensity * bufferScale so its UI keeps a constant logical size on HiDPI
 * displays; input stays a plain logical -> engine-units mapping. */
void pbx_anw_set_buffer_scale(float scale);
float pbx_anw_buffer_scale(void);

/* The display-server connection (wl_display* / X11 Display*) the window was
 * created on. Mesa's EGL must be initialized on the *same* connection, else
 * libwayland aborts with "Proxy and queue point to different wl_displays". */
void pbx_anw_bind_display(void *native_display);
void *pbx_anw_native_display(void);

/* libEGL wrapper resolves this from libandroid to unwrap ANativeWindow*
 * into the display-server native window type. */
void *pbx_anw_egl_native(void *anative_window);

/* Assets root (extracted APK assets/) published by the loader. */
void pbx_set_assets_dir(const char *path);
const char *pbx_get_assets_dir(void);

#ifdef __cplusplus
}
#endif
#endif /* PBX_ANW_CONTRACT_H */
