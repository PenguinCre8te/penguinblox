/* Text overlay: the loader renders the text of a focused TextBox.
 *
 * Why this exists: the engine (Android build) deliberately draws no glyphs for
 * a TextBox that has focus -- it hands that job to the platform, which on
 * Android is RbxKeyboard (an EditText laid over the field) and on the desktop
 * launchers is a native text overlay. Our loader plays the platform, so it has
 * to provide the overlay: this module shapes the IME buffer with FreeType into
 * an 8-bit coverage tile, and the libEGL wrapper composites the tile into the
 * engine's back buffer right before the swap (see overlay_contract.h).
 *
 * Geometry comes from NativeTextBoxInfo, which the engine fills in when it
 * calls showKeyboard: x/y/width/height/fontSize are logical window units,
 * textColor is 0xAARRGGBB, and textInputType 5 means a password field (masked
 * with bullets here, exactly like the platform EditText's transformation). */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include "anw_contract.h"
#include "overlay.h"
#include "overlay_contract.h"

#define PBX_BULLET 0x2022u

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static FT_Library g_ft;
static FT_Face g_face;
static int g_font_tried;

static PbxOverlayBox g_pub;      /* published snapshot */
static unsigned char *g_tile;
static size_t g_tile_cap;
static unsigned long g_serial;

/* ---- font --------------------------------------------------------------- */

static void ensure_font(void) {
    if (g_font_tried) return;
    g_font_tried = 1;
    const char *dir = getenv("PBX_ASSETS_DIR");
    char path[4096];
    snprintf(path, sizeof path, "%s/content/fonts/Roboto-Regular.ttf",
             dir && *dir ? dir : ".");
    if (FT_Init_FreeType(&g_ft)) {
        fprintf(stderr, "[text] overlay: FT_Init_FreeType failed\n");
        return;
    }
    if (FT_New_Face(g_ft, path, 0, &g_face)) {
        fprintf(stderr, "[text] overlay: cannot open %s\n", path);
        g_face = NULL;
        return;
    }
    if (getenv("PBX_TRACE_TEXT"))
        fprintf(stderr, "[text] overlay font: %s\n", path);
}

/* ---- UTF-8 -------------------------------------------------------------- */

static unsigned utf8_next(const unsigned char *s, size_t *adv) {
    unsigned c = s[0];
    if (c < 0x80) { *adv = 1; return c; }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *adv = 2; return ((c & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *adv = 3;
        return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
        (s[3] & 0xC0) == 0x80) {
        *adv = 4;
        return ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
               ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *adv = 1;
    return '?';
}

/* ---- rendering ---------------------------------------------------------- */

static void ensure_tile(size_t need) {
    if (need <= g_tile_cap) return;
    size_t cap = g_tile_cap ? g_tile_cap : 8192;
    while (cap < need) cap *= 2;
    unsigned char *p = realloc(g_tile, cap);
    if (!p) return;
    g_tile = p;
    g_tile_cap = cap;
}

static void blit_glyph(const FT_Bitmap *bm, int dx, int dy, int w, int h) {
    for (unsigned row = 0; row < bm->rows; row++) {
        int y = dy + (int)row;
        if (y < 0 || y >= h) continue;
        const unsigned char *src = bm->buffer + (size_t)row * bm->pitch;
        for (unsigned col = 0; col < bm->width; col++) {
            int x = dx + (int)col;
            if (x < 0 || x >= w) continue;
            unsigned char a = src[col];
            if (!a) continue;
            unsigned char *dst = &g_tile[((size_t)y * w + x) * 4];
            dst[0] = dst[1] = dst[2] = 255;
            unsigned v = (unsigned)dst[3] + a;
            dst[3] = (unsigned char)(v > 255 ? 255 : v);
        }
    }
}

static void publish_locked(const PbxOverlayStyle *st, const char *text,
                           int cursor, int secure) {
    ensure_font();
    if (!st || !st->active) {
        g_pub.active = 0;
        return;
    }

    float s = pbx_anw_buffer_scale();
    if (!(s > 0.f)) s = 1.f;
    int x = (int)lroundf(st->x * s);
    int y = (int)lroundf(st->y * s);
    int w = (int)lroundf(st->w * s);
    int h = (int)lroundf(st->h * s);
    if (w < 2 || h < 2 || w > 8192 || h > 4096) { g_pub.active = 0; return; }

    size_t tile_bytes = (size_t)w * (size_t)h * 4;
    ensure_tile(tile_bytes);
    if (!g_tile || g_tile_cap < tile_bytes) { g_pub.active = 0; return; }
    memset(g_tile, 0, tile_bytes);

    int px = (int)lroundf(st->font * s);
    if (px < 8) px = 8;
    if (px > 256) px = 256;
    if (g_face && FT_Set_Pixel_Sizes(g_face, 0, (FT_UInt)px)) { /* keep old size */ }

    int pad = (int)lroundf(2.f * s);
    if (pad < 1) pad = 1;
    int avail = w - 2 * pad;

    int asc = 0, desc = 0, line_h = px;
    if (g_face && g_face->size) {
        asc = (int)(g_face->size->metrics.ascender >> 6);
        desc = (int)(g_face->size->metrics.descender >> 6);
        line_h = (int)(g_face->size->metrics.height >> 6);
        if (line_h < px) line_h = px;
    }
    int baseline = (h - (asc - desc)) / 2 + asc;   /* single line, vertically centred */

    /* Pass 1: layout -- where the caret sits and how far the text runs. */
    int pen = 0, caret_x = 0, max_x = 0, line = 0;
    size_t i = 0;
    if (text) {
        while (text[i]) {
            if ((int)i == cursor) { caret_x = pen; }
            size_t adv;
            unsigned cp = utf8_next((const unsigned char *)text + i, &adv);
            if (cp == '\n' && !secure) {
                if (pen > max_x) max_x = pen;
                pen = 0;
                line++;
                i += adv;
                continue;
            }
            if (secure) cp = PBX_BULLET;
            int step = px;
            if (g_face && FT_Load_Char(g_face, cp, FT_LOAD_DEFAULT) == 0)
                step = (int)(g_face->glyph->advance.x >> 6);
            pen += step;
            i += adv;
        }
        if ((int)i == cursor) caret_x = pen;
    }
    if (pen > max_x) max_x = pen;

    /* Long values scroll horizontally so the caret stays in view. */
    int offset = 0;
    if (caret_x > avail) offset = caret_x - avail;
    else if (max_x > avail) offset = max_x - avail;

    /* Pass 2: draw. */
    pen = 0;
    line = 0;
    i = 0;
    if (text) {
        while (text[i]) {
            size_t adv;
            unsigned cp = utf8_next((const unsigned char *)text + i, &adv);
            if (cp == '\n' && !secure) {
                pen = 0;
                line++;
                i += adv;
                continue;
            }
            if (secure) cp = PBX_BULLET;
            if (g_face && FT_Load_Char(g_face, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) == 0) {
                FT_GlyphSlot g = g_face->glyph;
                int gx = pad + pen - offset + g->bitmap_left;
                int gy = baseline + line * line_h - g->bitmap_top;
                blit_glyph(&g->bitmap, gx, gy, w, h);
                pen += (int)(g->advance.x >> 6);
            } else {
                pen += px;
            }
            i += adv;
        }
    }

    /* Caret: 2px (scaled) bar in the text colour. */
    int cw = (int)lroundf(2.f * s);
    if (cw < 1) cw = 1;
    int cx = pad + caret_x - offset;
    int cy0 = baseline + line * line_h - asc + 2;
    int cy1 = baseline + line * line_h - desc - 2;
    for (int yy = cy0; yy < cy1; yy++) {
        if (yy < 0 || yy >= h) continue;
        for (int xx = cx; xx < cx + cw; xx++) {
            if (xx < 0 || xx >= w) continue;
            unsigned char *px = &g_tile[((size_t)yy * w + xx) * 4];
            px[0] = px[1] = px[2] = px[3] = 255;
        }
    }

    g_pub.active = 1;
    g_pub.x = x;
    g_pub.y = y;
    g_pub.w = w;
    g_pub.h = h;
    g_pub.tile_w = w;
    g_pub.tile_h = h;
    g_pub.rgba = g_tile;
    g_pub.color = st->color & 0x00FFFFFFu;
    g_pub.serial = ++g_serial;
    if (getenv("PBX_TRACE_TEXT")) {
        size_t nz = 0;
        for (size_t k = 0; k < tile_bytes; k += 4) nz += g_tile[k + 3] != 0;
        fprintf(stderr, "[text] overlay tile %dx%d pad=%d offset=%d caret=%d "
                "secure=%d text=\"%s\" ink=%zu\n", w, h, pad, offset, caret_x,
                secure, text ? text : "", nz);
    }
}

/* ---- API ---------------------------------------------------------------- */

void pbx_overlay_update(const PbxOverlayStyle *st, const char *text, int cursor,
                        int secure) {
    pthread_mutex_lock(&g_lock);
    publish_locked(st, text, cursor, secure);
    pthread_mutex_unlock(&g_lock);
}

void pbx_overlay_clear(void) {
    pthread_mutex_lock(&g_lock);
    g_pub.active = 0;
    pthread_mutex_unlock(&g_lock);
}

int pbx_overlay_begin(PbxOverlayBox *out) {
    pthread_mutex_lock(&g_lock);
    if (!g_pub.active || !g_pub.rgba || g_pub.tile_w <= 0 || g_pub.tile_h <= 0) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    *out = g_pub;
    return 1;
}

void pbx_overlay_end(void) {
    pthread_mutex_unlock(&g_lock);
}
