/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl - text for the connection dialog, with a font of this computer.
 *
 * SDL has only an 8x8 font. The dialog shows it two times as large, so the
 * letters are blocks. This file draws the letters of a font file of the
 * operating system with FreeType. The font library of the X server uses
 * FreeType too, so Xsdl needs no new library for this.
 *
 * The letters are drawn one time, in the pixels of the screen, into one
 * texture. Each letter is there at some parts of a pixel to the right
 * also: a letter of a text does not always start on a full pixel, and with
 * only full pixels the spaces between the letters are not equal. A capital
 * letter is as high as one of the 8x8 font, so the dialog keeps its rows.
 * The letters of each font get almost the same mean width (see
 * WIDTH_TARGET), so the dialog is not much wider with a wide font.
 * If there is no font file, or the build has no FreeType, the text is in
 * the 8x8 font.
 *
 * This file uses no X server headers.
 */
#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdltext.h"

#define FALLBACK_GLYPH SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE

#ifdef XSDL_FREETYPE

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_MULTIPLE_MASTERS_H

#define FIRST_CHAR 32
#define LAST_CHAR  126
#define NUM_CHARS  (LAST_CHAR - FIRST_CHAR + 1)
#define ATLAS_COLS 16
#define ATLAS_ROWS ((NUM_CHARS + ATLAS_COLS - 1) / ATLAS_COLS)
/* each letter at 0, 1/4, 2/4 and 3/4 of a pixel to the right */
#define SUB_STEPS  4

/*
 * The mean width of a small letter or a digit, in units, for capital
 * letters of SDL_TEXT_CAP_HEIGHT. A font with wider letters is made
 * narrower: with its width axis if it has one (the system font of macOS),
 * and if not, the letters are pressed together, but not more than
 * WIDTH_MIN_SCALE. A font with narrower letters stays as it is.
 * Examples of the mean width: macOS system font 4.99, Arial 4.97,
 * Tahoma 4.86, DejaVu Sans and Verdana 5.6.
 */
#ifndef WIDTH_TARGET
#define WIDTH_TARGET    4.65f
#endif
#define WIDTH_MIN_SCALE 0.88f

/* The font of the user interface of each system comes first. */
static const char *const fontFiles[] = {
#if defined(__APPLE__)
    "/System/Library/Fonts/SFNS.ttf",
    "/System/Library/Fonts/HelveticaNeue.ttc",
    "/System/Library/Fonts/Helvetica.ttc",
    "/System/Library/Fonts/Geneva.ttf",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
    "/Library/Fonts/Arial.ttf",
#elif defined(_WIN32)
    /* in the Fonts directory of Windows */
    "segoeui.ttf",
    "tahoma.ttf",
    "arial.ttf",
#else
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf",
    "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
    "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
    "/usr/local/share/fonts/dejavu/DejaVuSans.ttf",
    "/usr/pkg/share/fonts/X11/TTF/DejaVuSans.ttf",
    "/usr/X11R7/lib/X11/fonts/TTF/DejaVuSans.ttf",
    "/usr/X11R6/lib/X11/fonts/TTF/DejaVuSans.ttf",
#endif
};

typedef struct {
    SDL_FRect src;              /* in the texture, pixels */
    float left, top;            /* from the pen on the base line, pixels */
} Glyph;

static struct {
    FT_Library lib;
    FT_Face face;               /* NULL: the 8x8 font */
    float em;                   /* font size, units */
    float xScale;               /* 1, or less: the letters are narrower */
    float advance[NUM_CHARS];   /* units */
    SDL_Texture *atlas;
    SDL_Renderer *renderer;     /* the atlas is for this one */
    float scale;                /* pixels for each unit */
    Glyph glyphs[SUB_STEPS][NUM_CHARS];
} font;

/** @return the mean width of a small letter or a digit, in font units */
static float
meanAdvance(FT_Face face)
{
    static const char sample[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    float sum = 0;
    size_t i;

    for (i = 0; i < sizeof(sample) - 1; i++)
        if (!FT_Load_Char(face, (FT_ULong) sample[i], FT_LOAD_NO_SCALE))
            sum += (float) face->glyph->metrics.horiAdvance;
    return sum / (float) (sizeof(sample) - 1);
}

/**
 * A font with a width axis: set the width that gives the mean width
 * `target` (font units), or the nearest that the font has.
 */
static void
setWidthAxis(FT_Face face, float target)
{
    FT_MM_Var *mm = NULL;
    FT_Fixed coords[16];
    FT_UInt i, axis;
    float w0, w1, m0, m1;
    int step;

    if (FT_Get_MM_Var(face, &mm))
        return;
    for (axis = 0; axis < mm->num_axis; axis++)
        if (mm->axis[axis].tag == FT_MAKE_TAG('w', 'd', 't', 'h'))
            break;
    if (axis < mm->num_axis && mm->num_axis <= SDL_arraysize(coords)) {
        float lo = (float) mm->axis[axis].minimum / 65536.0f;
        float hi = (float) mm->axis[axis].def / 65536.0f;

        for (i = 0; i < mm->num_axis; i++)
            coords[i] = mm->axis[i].def;
        /* the mean width is not in proportion to the value of the axis:
           go along the line through the last two points */
        w0 = hi;
        m0 = meanAdvance(face);
        w1 = SDL_clamp(w0 * target / m0, lo, hi);
        for (step = 0; step < 3 && m0 > target && w1 < w0; step++) {
            float next;

            coords[axis] = (FT_Fixed) (w1 * 65536.0f);
            if (FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords))
                break;
            m1 = meanAdvance(face);
            if (m1 >= m0)
                break;
            next = w1 - (m1 - target) * (w0 - w1) / (m0 - m1);
            w0 = w1;
            m0 = m1;
            w1 = SDL_clamp(next, lo, hi);
        }
    }
    FT_Done_MM_Var(font.lib, mm);
}

/** Open one font file and measure it. No pixels yet. */
static bool
openFace(const char *path)
{
    FT_Face face;
    float mean, target;
    int c;

    if (FT_New_Face(font.lib, path, 0, &face))
        return false;
    if (!FT_IS_SCALABLE(face) || face->units_per_EM <= 0 ||
        FT_Load_Char(face, 'H', FT_LOAD_NO_SCALE) ||
        face->glyph->metrics.height <= 0) {
        FT_Done_Face(face);
        return false;
    }
    /* the size that makes a capital letter SDL_TEXT_CAP_HEIGHT high */
    font.em = (float) SDL_TEXT_CAP_HEIGHT * (float) face->units_per_EM /
        (float) face->glyph->metrics.height;

    /* not wider than WIDTH_TARGET */
    target = WIDTH_TARGET * (float) face->units_per_EM / font.em;
    if (meanAdvance(face) > target)
        setWidthAxis(face, target);
    mean = meanAdvance(face);
    font.xScale = mean > target ? SDL_max(target / mean, WIDTH_MIN_SCALE) : 1;

    /* the widths do not depend on the pixels of the screen: the dialog
       has the same layout on each screen */
    for (c = FIRST_CHAR; c <= LAST_CHAR; c++) {
        if (FT_Load_Char(face, (FT_ULong) c, FT_LOAD_NO_SCALE)) {
            FT_Done_Face(face);
            return false;
        }
        font.advance[c - FIRST_CHAR] =
            (float) face->glyph->metrics.horiAdvance * font.em *
            font.xScale / (float) face->units_per_EM;
    }
    font.face = face;
    return true;
}

void
sdlTextOpen(void)
{
    size_t i;

    if (font.face || FT_Init_FreeType(&font.lib))
        return;
    for (i = 0; i < SDL_arraysize(fontFiles) && !font.face; i++) {
#ifdef _WIN32
        const char *root = SDL_getenv("SystemRoot");
        char path[512];

        SDL_snprintf(path, sizeof(path), "%s\\Fonts\\%s",
                     root ? root : "C:\\Windows", fontFiles[i]);
        openFace(path);
#else
        openFace(fontFiles[i]);
#endif
    }
    if (!font.face) {
        FT_Done_FreeType(font.lib);
        font.lib = NULL;
    }
}

static void
freeAtlas(void)
{
    if (font.atlas)
        SDL_DestroyTexture(font.atlas);
    font.atlas = NULL;
    font.renderer = NULL;
    font.scale = 0;
}

void
sdlTextClose(void)
{
    freeAtlas();
    if (font.face)
        FT_Done_Face(font.face);
    if (font.lib)
        FT_Done_FreeType(font.lib);
    font.face = NULL;
    font.lib = NULL;
}

/** Draw all letters into one texture, in the pixels of the screen. */
static bool
buildAtlas(SDL_Renderer *renderer, float scale)
{
    float px = font.em * scale;
    int cellW = (int) (px * 1.25f) + 4, cellH = (int) (px * 1.5f) + 4;
    SDL_Surface *surface;
    int i;

    freeAtlas();
    SDL_zeroa(font.glyphs);
    if (FT_Set_Char_Size(font.face,
                         (FT_F26Dot6) (px * font.xScale * 64.0f + 0.5f),
                         (FT_F26Dot6) (px * 64.0f + 0.5f), 72, 72))
        return false;
    surface = SDL_CreateSurface(cellW * ATLAS_COLS,
                                cellH * ATLAS_ROWS * SUB_STEPS,
                                SDL_PIXELFORMAT_ARGB8888);
    if (!surface)
        return false;
    SDL_ClearSurface(surface, 1.0f, 1.0f, 1.0f, 0.0f);

    for (i = 0; i < SUB_STEPS * NUM_CHARS; i++) {
        int sub = i / NUM_CHARS, n = i % NUM_CHARS;
        Glyph *g = &font.glyphs[sub][n];
        FT_GlyphSlot slot = font.face->glyph;
        int cellX = (n % ATLAS_COLS) * cellW;
        int cellY = (sub * ATLAS_ROWS + n / ATLAS_COLS) * cellH;
        const FT_Bitmap *bm;
        int x, y, w, h;

        /* light: the letters keep their widths, only the rows are
           aligned to the pixels */
        if (FT_Load_Char(font.face, (FT_ULong) (FIRST_CHAR + n),
                         FT_LOAD_TARGET_LIGHT) ||
            slot->format != FT_GLYPH_FORMAT_OUTLINE)
            continue;
        FT_Outline_Translate(&slot->outline, sub * 64 / SUB_STEPS, 0);
        if (FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL))
            continue;
        bm = &slot->bitmap;
        if (bm->pixel_mode != FT_PIXEL_MODE_GRAY)
            continue;
        /* one pixel between two letters stays empty */
        w = SDL_min((int) bm->width, cellW - 1);
        h = SDL_min((int) bm->rows, cellH - 1);
        for (y = 0; y < h; y++) {
            const unsigned char *in = bm->buffer + y * bm->pitch;
            Uint32 *out = (Uint32 *) ((Uint8 *) surface->pixels +
                                      (cellY + y) * surface->pitch) + cellX;

            /* white, and the letter is in the alpha value: the colour
               comes when the text is drawn */
            for (x = 0; x < w; x++)
                out[x] = ((Uint32) in[x] << 24) | 0x00ffffff;
        }
        g->src.x = (float) cellX;
        g->src.y = (float) cellY;
        g->src.w = (float) w;
        g->src.h = (float) h;
        g->left = (float) slot->bitmap_left;
        g->top = (float) slot->bitmap_top;
    }

    font.atlas = SDL_CreateTextureFromSurface(renderer, surface);
    SDL_DestroySurface(surface);
    if (!font.atlas)
        return false;
    SDL_SetTextureBlendMode(font.atlas, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(font.atlas, SDL_SCALEMODE_LINEAR);
    font.renderer = renderer;
    font.scale = scale;
    return true;
}

void
sdlTextPrepare(SDL_Renderer *renderer, int unitsW, int unitsH)
{
    int w = 0, h = 0;
    float scale;

    if (!font.face || unitsW <= 0 || unitsH <= 0)
        return;
    if (!SDL_GetRenderOutputSize(renderer, &w, &h) || w <= 0 || h <= 0)
        return;
    scale = SDL_min((float) w / (float) unitsW, (float) h / (float) unitsH);
    if (font.atlas && font.renderer == renderer && font.scale == scale)
        return;
    /* no texture: the 8x8 font. This does not occur with a renderer that
       works; the layout then still has the widths of the other font */
    if (!buildAtlas(renderer, scale))
        sdlTextClose();
}

float
sdlTextWidth(const char *text, size_t len)
{
    float w = 0;
    size_t i;

    if (!font.face)
        return (float) (SDL_strnlen(text, len) * FALLBACK_GLYPH);
    for (i = 0; i < len && text[i]; i++) {
        unsigned char c = (unsigned char) text[i];

        if (c < FIRST_CHAR || c > LAST_CHAR)
            c = '?';
        w += font.advance[c - FIRST_CHAR];
    }
    return w;
}

void
sdlTextDraw(SDL_Renderer *renderer, float x, float y, const char *text)
{
    Uint8 r, g, b, a;
    float s = font.scale, base;

    if (!font.face || !font.atlas || font.renderer != renderer) {
        SDL_RenderDebugText(renderer, x, y, text);
        return;
    }
    SDL_GetRenderDrawColor(renderer, &r, &g, &b, &a);
    SDL_SetTextureColorMod(font.atlas, r, g, b);
    /* the base line is on a row of pixels: the text stays sharp */
    base = SDL_roundf((y + SDL_TEXT_CAP_HEIGHT) * s);
    for (; *text; text++) {
        unsigned char c = (unsigned char) *text;
        /* the pen in pixels: a full pixel and a part of SUB_STEPS */
        float pos = SDL_floorf(x * s * SUB_STEPS + 0.5f);
        int pen = (int) pos;
        int pixel = pen >= 0 ? pen / SUB_STEPS : -((-pen + SUB_STEPS - 1) /
                                                   SUB_STEPS);
        const Glyph *gl;
        SDL_FRect dst;

        if (c < FIRST_CHAR || c > LAST_CHAR)
            c = '?';
        gl = &font.glyphs[pen - pixel * SUB_STEPS][c - FIRST_CHAR];
        if (gl->src.w > 0) {
            dst.x = ((float) pixel + gl->left) / s;
            dst.y = (base - gl->top) / s;
            dst.w = gl->src.w / s;
            dst.h = gl->src.h / s;
            SDL_RenderTexture(renderer, font.atlas, &gl->src, &dst);
        }
        x += font.advance[c - FIRST_CHAR];
    }
}

#else /* !XSDL_FREETYPE */

void
sdlTextOpen(void)
{
}

void
sdlTextClose(void)
{
}

void
sdlTextPrepare(SDL_Renderer *renderer, int unitsW, int unitsH)
{
}

float
sdlTextWidth(const char *text, size_t len)
{
    return (float) (SDL_strnlen(text, len) * FALLBACK_GLYPH);
}

void
sdlTextDraw(SDL_Renderer *renderer, float x, float y, const char *text)
{
    SDL_RenderDebugText(renderer, x, y, text);
}

#endif /* XSDL_FREETYPE */
