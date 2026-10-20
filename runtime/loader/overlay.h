/* Loader side of the text overlay: turns the IME state into a coverage tile. */
#pragma once

/* Logical (window) coordinates, as the engine reports the TextBox rect in
 * NativeTextBoxInfo. font is the field's font size in the same units. */
typedef struct PbxOverlayStyle {
    int active;
    float x, y, w, h, font;
    unsigned color;   /* 0xAARRGGBB, as NativeTextBoxInfo.textColor */
} PbxOverlayStyle;

/* Re-render the overlay and publish it to the EGL wrapper. text is UTF-8 with
 * cursor as a byte offset; secure masks every character with a bullet. */
void pbx_overlay_update(const PbxOverlayStyle *st, const char *text, int cursor,
                        int secure);
void pbx_overlay_clear(void);
