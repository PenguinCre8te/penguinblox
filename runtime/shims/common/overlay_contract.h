/* Shared contract between the loader and the libEGL wrapper for the text
 * overlay.
 *
 * The engine never paints a focused TextBox's text: on Android the platform's
 * EditText (RbxKeyboard) sits on top of the field and draws it, and the desktop
 * launchers do the same with a native overlay. Our loader plays the platform,
 * so it renders the text itself: the loader (which owns the IME state) prepares
 * an 8-bit coverage tile, and the EGL wrapper draws it into the engine's back
 * buffer just before eglSwapBuffers -- the engine's own frame is already there,
 * so the text appears on top of the field without another surface.
 *
 * All rectangles are in framebuffer (buffer) pixels; the loader scales the
 * engine's logical TextBox rect with the buffer scale before publishing. */
#ifndef PBX_OVERLAY_CONTRACT_H
#define PBX_OVERLAY_CONTRACT_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PbxOverlayBox {
    int active;              /* 0: draw nothing */
    int x, y, w, h;          /* destination rect */
    int tile_w, tile_h;      /* coverage tile size (== w,h today) */
    const unsigned char *rgba;  /* tile_w * tile_h * 4, RGBA8888; alpha carries
                                 * the glyph coverage (GL_ALPHA textures are not
                                 * reliable on ES3 drivers) */
    unsigned int color;      /* 0x00RRGGBB */
    unsigned long serial;    /* changes whenever the tile is re-rendered */
} PbxOverlayBox;

/* Implemented by the loader (exported from the executable). begin() locks the
 * snapshot and fills *out; the caller must call end() when done with it. */
int pbx_overlay_begin(PbxOverlayBox *out);
void pbx_overlay_end(void);

#ifdef __cplusplus
}
#endif
#endif /* PBX_OVERLAY_CONTRACT_H */
