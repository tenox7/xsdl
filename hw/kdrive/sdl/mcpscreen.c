/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - what the agent sees: screen changes, screenshots, recent
 * frames, and the waits on the screen.
 *
 * A damage record tells which areas the X clients drew into. A copy of the
 * screen from the last look tells which pixels changed in fact. A small
 * area that goes back and forth between two pictures is a blinking cursor,
 * and is not a change.
 */
#include "mcpint.h"

#include <math.h>

#include "inputstr.h"
#include "mipointer.h"
#include "servermd.h"

#define ANALYZE_MS       40     /* look at changes at most this often */
#define BLINK_MAX_SIZE   64     /* a blinking cursor is not larger */
#define BLINK_CONFIRM_MS 750    /* it must go back in this time */
#define BLINK_EXPIRE_MS  3000   /* no blink for this long: forget it */
#define MAX_BLINK        16
#define MAX_TENT         16
#define MAX_RECTS        48

#define MAX_FRAMES       24
#define FRAME_BYTES_MAX  (48u << 20)
#define FRAME_QUIET_MS   150    /* keep a frame after this quiet time */
#define FRAME_MAX_MS     600    /* or this long after the first change */

#define SHOT_MAX_PIXELS  (16 * 1024 * 1024)

typedef struct {
    Bool used;
    BoxRec box;
    uint32_t hashA, hashB;      /* the two pictures */
    CARD32 last;
} Blinker;

/**
 * A small change. A blink, if the area goes back.
 * Not reported: the change is new, and waits do not count it yet (but a
 * wait for a stable screen does not end while one is open).
 * Reported: the change stayed, and waits got it. It is kept for some time
 * to find a slow blink.
 */
typedef struct {
    Bool used;
    Bool reported;
    BoxRec box;
    uint32_t before, after;
    CARD32 since;
} Tentative;

typedef struct {
    int id;
    CARD32 time;
    BoxRec changed;             /* what changed since the frame before */
    char *png;
    size_t len;
} Frame;

static struct {
    ScreenPtr pScreen;
    DamagePtr damage;
    const SdlHostFb *fb;
    Bool armed;
    uint8_t *prev;              /* the screen at the last look */
    CARD32 lastAnalysis;
    unsigned long looks;        /* count of looks that found a difference */

    Blinker blink[MAX_BLINK];
    Tentative tent[MAX_TENT];

    Frame frames[MAX_FRAMES];
    int nFrames;
    int nextFrameId;
    size_t frameBytes;
    Bool frameDirty;
    CARD32 frameFirst, frameLast;
    BoxRec frameBox;
} scr;

/* ---- small helpers ---- */

static Bool
boxEqual(const BoxRec *a, const BoxRec *b)
{
    return a->x1 == b->x1 && a->y1 == b->y1 && a->x2 == b->x2 &&
        a->y2 == b->y2;
}

static Bool
boxOverlap(const BoxRec *a, const BoxRec *b, int margin)
{
    return a->x1 < b->x2 + margin && b->x1 < a->x2 + margin &&
        a->y1 < b->y2 + margin && b->y1 < a->y2 + margin;
}

static Bool
boxInside(const BoxRec *inner, const BoxRec *outer, int margin)
{
    return inner->x1 >= outer->x1 - margin && inner->y1 >= outer->y1 - margin &&
        inner->x2 <= outer->x2 + margin && inner->y2 <= outer->y2 + margin;
}

static void
boxUnion(BoxRec *a, const BoxRec *b)
{
    a->x1 = min(a->x1, b->x1);
    a->y1 = min(a->y1, b->y1);
    a->x2 = max(a->x2, b->x2);
    a->y2 = max(a->y2, b->y2);
}

static long
boxArea(const BoxRec *b)
{
    return (long) (b->x2 - b->x1) * (b->y2 - b->y1);
}

int
mcpScreenWidth(void)
{
    return scr.fb ? scr.fb->width : 0;
}

int
mcpScreenHeight(void)
{
    return scr.fb ? scr.fb->height : 0;
}

int
mcpScreenDepth(void)
{
    /* not the depth of scr.fb: for a screen with two layers that is the
       picture of the two layers, with 24 bit colour */
    return scr.fb && scr.pScreen ? scr.pScreen->rootDepth : 0;
}

Bool
mcpScreenClip(BoxRec *box)
{
    if (!scr.fb)
        return FALSE;
    box->x1 = max(box->x1, 0);
    box->y1 = max(box->y1, 0);
    box->x2 = min(box->x2, scr.fb->width);
    box->y2 = min(box->y2, scr.fb->height);
    return box->x1 < box->x2 && box->y1 < box->y2;
}

Bool
mcpParseRect(const JVal *v, BoxRec *box)
{
    int r[4];

    if (!jsonInts(v, r, 4) || r[2] <= 0 || r[3] <= 0 ||
        r[0] < -32000 || r[1] < -32000 || r[0] > 32000 || r[1] > 32000 ||
        r[2] > 32000 || r[3] > 32000)
        return FALSE;
    box->x1 = r[0];
    box->y1 = r[1];
    box->x2 = min(r[0] + r[2], 32767);
    box->y2 = min(r[1] + r[3], 32767);
    return TRUE;
}

/* ---- pixels ---- */

static void
loadPalette(uint8_t *pal)
{
    unsigned i, r, g, b;

    for (i = 0; i < 256; i++) {
        sdlHostGetColor(i, &r, &g, &b);
        pal[i * 3] = (uint8_t) r;
        pal[i * 3 + 1] = (uint8_t) g;
        pal[i * 3 + 2] = (uint8_t) b;
    }
}

/** Convert a part of one line of the screen to R, G, B bytes. */
static void
rowToRGB(const uint8_t *pal, int y, int x1, int x2, uint8_t *dst)
{
    const SdlHostFb *fb = scr.fb;
    const uint8_t *row = fb->pixels + (size_t) y * fb->byteStride;
    int x;

    switch (fb->bitsPerPixel) {
    case 32:
        for (x = x1; x < x2; x++) {
            uint32_t p = ((const uint32_t *) (const void *) row)[x];

            *dst++ = (uint8_t) (p >> 16);
            *dst++ = (uint8_t) (p >> 8);
            *dst++ = (uint8_t) p;
        }
        break;
    case 16:
        for (x = x1; x < x2; x++) {
            uint16_t p = ((const uint16_t *) (const void *) row)[x];
            unsigned r, g, b;

            if (fb->greenMask == 0x07e0) {
                r = (p >> 11) & 0x1f;
                g = (p >> 5) & 0x3f;
                b = p & 0x1f;
                *dst++ = (uint8_t) ((r << 3) | (r >> 2));
                *dst++ = (uint8_t) ((g << 2) | (g >> 4));
                *dst++ = (uint8_t) ((b << 3) | (b >> 2));
            }
            else {
                r = (p >> 10) & 0x1f;
                g = (p >> 5) & 0x1f;
                b = p & 0x1f;
                *dst++ = (uint8_t) ((r << 3) | (r >> 2));
                *dst++ = (uint8_t) ((g << 3) | (g >> 2));
                *dst++ = (uint8_t) ((b << 3) | (b >> 2));
            }
        }
        break;
    case 8:
        for (x = x1; x < x2; x++) {
            const uint8_t *c = pal + row[x] * 3;

            *dst++ = c[0];
            *dst++ = c[1];
            *dst++ = c[2];
        }
        break;
    default:                   /* 1 */
        for (x = x1; x < x2; x++) {
#if BITMAP_BIT_ORDER == LSBFirst
            unsigned bit = (row[x >> 3] >> (x & 7)) & 1;
#else
            unsigned bit = (row[x >> 3] >> (7 - (x & 7))) & 1;
#endif
            const uint8_t *c = pal + bit * 3;

            *dst++ = c[0];
            *dst++ = c[1];
            *dst++ = c[2];
        }
        break;
    }
}

uint32_t
mcpScreenPixel(int x, int y)
{
    uint8_t pal[768], rgb[3];

    if (!scr.fb || x < 0 || y < 0 || x >= scr.fb->width ||
        y >= scr.fb->height)
        return 0;
    if (scr.fb->bitsPerPixel <= 8)
        loadPalette(pal);
    rowToRGB(pal, y, x, x + 1, rgb);
    return ((uint32_t) rgb[0] << 16) | ((uint32_t) rgb[1] << 8) | rgb[2];
}

/** First and last byte of an area in a line of the framebuffer. */
static void
byteRange(const BoxRec *box, int *b1, int *b2)
{
    int bytesPP = scr.fb->bitsPerPixel >> 3;

    if (bytesPP == 0) {
        *b1 = box->x1 >> 3;
        *b2 = (box->x2 + 7) >> 3;
    }
    else {
        *b1 = box->x1 * bytesPP;
        *b2 = box->x2 * bytesPP;
    }
}

static uint32_t
hashBox(const uint8_t *pixels, const BoxRec *box)
{
    uint32_t h = 2166136261u;
    int b1, b2, y, i;

    byteRange(box, &b1, &b2);
    for (y = box->y1; y < box->y2; y++) {
        const uint8_t *row = pixels + (size_t) y * scr.fb->byteStride;

        for (i = b1; i < b2; i++)
            h = (h ^ row[i]) * 16777619u;
    }
    return h;
}

uint32_t
mcpScreenHash(const BoxRec *box)
{
    return scr.fb ? hashBox(scr.fb->pixels, box) : 0;
}

/**
 * Compare the screen with the copy inside `in`.
 * Returns FALSE if there is no difference, else the smallest box around
 * the pixels that are different.
 */
static Bool
diffBox(const BoxRec *in, BoxRec *out)
{
    const SdlHostFb *fb = scr.fb;
    int bytesPP = fb->bitsPerPixel >> 3;
    int b1, b2, y, minY = -1, maxY = -1, minB, maxB;

    byteRange(in, &b1, &b2);
    minB = b2;
    maxB = b1 - 1;

    for (y = in->y1; y < in->y2; y++) {
        const uint8_t *c = fb->pixels + (size_t) y * fb->byteStride;
        const uint8_t *p = scr.prev + (size_t) y * fb->byteStride;
        int a, b;

        if (memcmp(c + b1, p + b1, (size_t) (b2 - b1)) == 0)
            continue;
        if (minY < 0)
            minY = y;
        maxY = y;
        for (a = b1; a < minB && c[a] == p[a]; a++)
            ;
        if (a < minB)
            minB = a;
        for (b = b2 - 1; b > maxB && c[b] == p[b]; b--)
            ;
        if (b > maxB)
            maxB = b;
    }
    if (minY < 0)
        return FALSE;

    out->y1 = minY;
    out->y2 = maxY + 1;
    if (bytesPP == 0) {
        out->x1 = minB << 3;
        out->x2 = min((maxB + 1) << 3, fb->width);
    }
    else {
        out->x1 = minB / bytesPP;
        out->x2 = maxB / bytesPP + 1;
    }
    return TRUE;
}

static void
copyToPrev(const BoxRec *box)
{
    int b1, b2, y;

    byteRange(box, &b1, &b2);
    for (y = box->y1; y < box->y2; y++) {
        size_t off = (size_t) y * scr.fb->byteStride + b1;

        memcpy(scr.prev + off, scr.fb->pixels + off, (size_t) (b2 - b1));
    }
}

/* ---- recent frames ---- */

static void
frameDropOldest(void)
{
    if (scr.nFrames == 0)
        return;
    scr.frameBytes -= scr.frames[0].len;
    free(scr.frames[0].png);
    memmove(&scr.frames[0], &scr.frames[1],
            (size_t) (scr.nFrames - 1) * sizeof(Frame));
    scr.nFrames--;
}

static void
frameCapture(CARD32 now)
{
    BoxRec all = { 0, 0, scr.fb->width, scr.fb->height };
    Frame *f;
    JBuf png;

    scr.frameDirty = FALSE;
    jbInit(&png);
    if (!mcpScreenEncode(&png, &all, scr.fb->width, scr.fb->height, FALSE)) {
        jbFree(&png);
        return;
    }

    while (scr.nFrames >= MAX_FRAMES ||
           (scr.nFrames > 0 && scr.frameBytes + png.len > FRAME_BYTES_MAX))
        frameDropOldest();

    f = &scr.frames[scr.nFrames++];
    f->id = ++scr.nextFrameId;
    f->time = now;
    f->changed = scr.frameBox;
    f->png = png.data;          /* the frame owns the buffer now */
    f->len = png.len;
    scr.frameBytes += png.len;
}

static void
framesFree(void)
{
    while (scr.nFrames > 0)
        frameDropOldest();
    scr.frameDirty = FALSE;
}

void
mcpFramesTool(McpCall *call, const JVal *args)
{
    CARD32 now = GetTimeInMillis();
    int i;

    if (scr.nFrames == 0) {
        mcpText(call, "No frames are kept yet.\n");
        return;
    }
    mcpText(call, "Recent screens, oldest first. Get one with screenshot "
            "and `frame`.\n");
    for (i = 0; i < scr.nFrames; i++) {
        const Frame *f = &scr.frames[i];

        mcpText(call, "frame %d: %.1f s ago, changed area x=%d y=%d w=%d "
                "h=%d\n", f->id, (now - f->time) / 1000.0, f->changed.x1,
                f->changed.y1, f->changed.x2 - f->changed.x1,
                f->changed.y2 - f->changed.y1);
    }
    if (scr.frameDirty)
        mcpText(call, "The screen changed after the last frame: a plain "
                "screenshot gives the current screen.\n");
}

/* ---- changes ---- */

/**
 * Report areas that changed.
 * @param when the time of the change; it can be before `now` for a small
 *             change that was held back
 */
static void
reportChange(const BoxRec *rects, int n, CARD32 now, CARD32 when)
{
    int i;

    if (n <= 0)
        return;

    if (!scr.frameDirty) {
        scr.frameDirty = TRUE;
        scr.frameFirst = now;
        scr.frameBox = rects[0];
    }
    scr.frameLast = now;
    for (i = 0; i < n; i++)
        boxUnion(&scr.frameBox, &rects[i]);

    mcpRecordScreenChanged(now);
    mcpSrvScreenChanged(rects, n, when);
}

/** From now on this area is a blinker. */
static void
learnBlinker(const BoxRec *box, uint32_t hashA, uint32_t hashB, CARD32 now)
{
    int j;

    for (j = 0; j < MAX_BLINK; j++) {
        if (!scr.blink[j].used) {
            scr.blink[j].used = TRUE;
            scr.blink[j].box = *box;
            scr.blink[j].hashA = hashA;
            scr.blink[j].hashB = hashB;
            scr.blink[j].last = now;
            return;
        }
    }
}

/**
 * Decide if a small change is a blink.
 * Returns TRUE if the change is real and must be reported now.
 */
static Bool
classifySmall(const BoxRec *box, uint32_t before, uint32_t after, CARD32 now)
{
    int i, freeSlot = -1;

    for (i = 0; i < MAX_BLINK; i++) {
        Blinker *b = &scr.blink[i];

        if (!b->used || !boxEqual(&b->box, box))
            continue;
        if (after == b->hashA || after == b->hashB) {
            b->last = now;
            return FALSE;       /* one more blink */
        }
        b->used = FALSE;        /* a new picture: it is not a blink */
        return TRUE;
    }

    for (i = 0; i < MAX_TENT; i++) {
        Tentative *t = &scr.tent[i];

        if (!t->used) {
            if (freeSlot < 0)
                freeSlot = i;
            continue;
        }
        if (!boxEqual(&t->box, box))
            continue;
        if (after == t->before) {
            /* it went back: a blink. If it was reported, that one report
               was wrong; there are no more from now on */
            t->used = FALSE;
            learnBlinker(box, t->before, t->after, now);
            return FALSE;
        }
        if (t->reported) {
            /* a new picture in the same place: wait and see again */
            t->reported = FALSE;
            t->before = before;
            t->after = after;
            t->since = now;
            return FALSE;
        }
        t->used = FALSE;
        return TRUE;
    }

    if (freeSlot < 0)
        return TRUE;
    scr.tent[freeSlot].used = TRUE;
    scr.tent[freeSlot].reported = FALSE;
    scr.tent[freeSlot].box = *box;
    scr.tent[freeSlot].before = before;
    scr.tent[freeSlot].after = after;
    scr.tent[freeSlot].since = now;
    return FALSE;               /* wait and see */
}

/** The small changes of this moment are part of a larger change. */
static int
flushTentatives(BoxRec *rects, int n)
{
    int i;

    for (i = 0; i < MAX_TENT; i++) {
        Tentative *t = &scr.tent[i];

        if (!t->used || t->reported)
            continue;
        t->used = FALSE;
        if (n < MAX_RECTS)
            rects[n++] = t->box;
        else
            boxUnion(&rects[MAX_RECTS - 1], &t->box);
    }
    return n;
}

static void
analyze(CARD32 now)
{
    RegionPtr region = DamageRegion(scr.damage);
    int nbox = RegionNumRects(region);
    BoxPtr pbox = RegionRects(region);
    BoxRec real[MAX_RECTS];
    int nreal = 0, i, j;
    Bool any = FALSE, merged;

    if (nbox > MAX_RECTS) {
        nbox = 1;
        pbox = RegionExtents(region);
    }

    for (i = 0; i < nbox; i++) {
        BoxRec box = pbox[i], tight;
        uint32_t before, after;

        if (!mcpScreenClip(&box) || !diffBox(&box, &tight))
            continue;
        any = TRUE;

        before = hashBox(scr.prev, &tight);
        copyToPrev(&tight);

        if (tight.x2 - tight.x1 <= BLINK_MAX_SIZE &&
            tight.y2 - tight.y1 <= BLINK_MAX_SIZE) {
            after = hashBox(scr.prev, &tight);
            if (!classifySmall(&tight, before, after, now))
                continue;
        }
        real[nreal++] = tight;
    }
    DamageEmpty(scr.damage);
    if (any)
        scr.looks++;

    if (nreal == 0)
        return;

    /* a real change near a blinker: learn the blinker again */
    for (i = 0; i < MAX_BLINK; i++) {
        if (!scr.blink[i].used)
            continue;
        for (j = 0; j < nreal; j++) {
            if (boxOverlap(&scr.blink[i].box, &real[j], 0)) {
                scr.blink[i].used = FALSE;
                break;
            }
        }
    }
    /* the small changes of the same moment are part of this change */
    nreal = flushTentatives(real, nreal);

    /* join areas that touch */
    do {
        merged = FALSE;
        for (i = 0; i < nreal && !merged; i++) {
            for (j = i + 1; j < nreal; j++) {
                if (boxOverlap(&real[i], &real[j], 2)) {
                    boxUnion(&real[i], &real[j]);
                    real[j] = real[--nreal];
                    merged = TRUE;
                    break;
                }
            }
        }
    } while (merged);

    reportChange(real, nreal, now, now);
}

int
mcpScreenTick(CARD32 now)
{
    int next = -1, i;

    if (!scr.armed || !scr.damage)
        return -1;

    if (RegionNotEmpty(DamageRegion(scr.damage))) {
        CARD32 elapsed = now - scr.lastAnalysis;

        if (elapsed >= ANALYZE_MS) {
            analyze(now);
            scr.lastAnalysis = now;
        }
        else {
            next = (int) (ANALYZE_MS - elapsed);
        }
    }

    for (i = 0; i < MAX_TENT; i++) {
        Tentative *t = &scr.tent[i];
        int left;

        if (!t->used)
            continue;
        if (t->reported) {
            if (now - t->since > BLINK_EXPIRE_MS)
                t->used = FALSE;
            continue;
        }
        left = (int) (BLINK_CONFIRM_MS - (now - t->since));
        if (left <= 0) {
            /* it stayed: a real change, at the time that it was made */
            t->reported = TRUE;
            reportChange(&t->box, 1, now, t->since);
        }
        else if (next < 0 || left < next) {
            next = left;
        }
    }
    for (i = 0; i < MAX_BLINK; i++)
        if (scr.blink[i].used && now - scr.blink[i].last > BLINK_EXPIRE_MS)
            scr.blink[i].used = FALSE;

    if (scr.frameDirty) {
        if (now - scr.frameLast >= FRAME_QUIET_MS ||
            now - scr.frameFirst >= FRAME_MAX_MS) {
            frameCapture(now);
        }
        else {
            int left = (int) (FRAME_QUIET_MS - (now - scr.frameLast));

            if (next < 0 || left < next)
                next = max(left, 1);
        }
    }
    return next;
}

void
mcpScreenArm(Bool on)
{
    if (!scr.damage || !scr.fb || on == scr.armed)
        return;

    if (on) {
        size_t size = (size_t) scr.fb->byteStride * scr.fb->height;

        scr.prev = malloc(size);
        if (!scr.prev)
            return;
        memcpy(scr.prev, scr.fb->pixels, size);
        DamageEmpty(scr.damage);
        memset(scr.blink, 0, sizeof(scr.blink));
        memset(scr.tent, 0, sizeof(scr.tent));
        scr.lastAnalysis = GetTimeInMillis();
        scr.armed = TRUE;
        scr.frameBox.x1 = scr.frameBox.y1 = 0;
        scr.frameBox.x2 = scr.fb->width;
        scr.frameBox.y2 = scr.fb->height;
        frameCapture(scr.lastAnalysis);
    }
    else {
        scr.armed = FALSE;
        free(scr.prev);
        scr.prev = NULL;
        framesFree();
    }
}

/** A screen with two layers: a part of the picture changed. The damage
 *  record is on the first layer only, so add that part here. */
void
mcpScreenChanged(RegionPtr region)
{
    if (scr.damage)
        DamageReportDamage(scr.damage, region);
}

/** The framebuffer has a new size: the copy of the old one is no good. */
void
mcpScreenResized(void)
{
    if (scr.armed) {
        mcpScreenArm(FALSE);
        mcpScreenArm(TRUE);
    }
}

Bool
mcpScreenInit(ScreenPtr pScreen)
{
    PixmapPtr pPixmap = (*pScreen->GetScreenPixmap) (pScreen);

    memset(&scr, 0, sizeof(scr));
    scr.pScreen = pScreen;
    scr.fb = sdlHostGetFb();
    if (!scr.fb)
        return FALSE;

    scr.damage = DamageCreate((DamageReportFunc) 0, (DamageDestroyFunc) 0,
                              DamageReportNone, TRUE, pScreen, pScreen);
    if (!scr.damage)
        return FALSE;
    DamageRegister(&pPixmap->drawable, scr.damage);
    return TRUE;
}

void
mcpScreenFini(void)
{
    mcpScreenArm(FALSE);
    if (scr.damage) {
        DamageDestroy(scr.damage);
        scr.damage = NULL;
    }
    scr.fb = NULL;
}

/* ---- screenshots ---- */

static inline void
blendPixel(uint8_t *rgb, const BoxRec *r, int x, int y, unsigned red,
           unsigned green, unsigned blue, unsigned alpha)
{
    uint8_t *p;

    if (x < r->x1 || y < r->y1 || x >= r->x2 || y >= r->y2)
        return;
    p = rgb + ((size_t) (y - r->y1) * (r->x2 - r->x1) + (x - r->x1)) * 3;
    p[0] = (uint8_t) ((red * alpha + p[0] * (255 - alpha)) / 255);
    p[1] = (uint8_t) ((green * alpha + p[1] * (255 - alpha)) / 255);
    p[2] = (uint8_t) ((blue * alpha + p[2] * (255 - alpha)) / 255);
}

/** Draw the cursor and, if `ring`, a ring around the hot spot. */
static void
overlayPointer(uint8_t *rgb, const BoxRec *r, Bool ring)
{
    const CARD32 *argb;
    int px = 0, py = 0, w, h, xhot, yhot, x, y;

    if (!inputInfo.pointer)
        return;
    miPointerGetPosition(inputInfo.pointer, &px, &py);

    /* with a software cursor, the cursor is in the framebuffer already */
    if (sdlCursorGetImage(&argb, &w, &h, &xhot, &yhot)) {
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                CARD32 p = argb[y * w + x];

                if (p >> 24)
                    blendPixel(rgb, r, px - xhot + x, py - yhot + y,
                               (p >> 16) & 0xff, (p >> 8) & 0xff, p & 0xff,
                               p >> 24);
            }
        }
    }

    for (y = -20; ring && y <= 20; y++) {
        for (x = -20; x <= 20; x++) {
            int d2 = x * x + y * y;

            if (d2 >= 16 * 16 && d2 < 18 * 18)
                blendPixel(rgb, r, px + x, py + y, 255, 0, 255, 255);
            else if ((d2 >= 15 * 15 && d2 < 16 * 16) ||
                     (d2 >= 18 * 18 && d2 < 19 * 19))
                blendPixel(rgb, r, px + x, py + y, 0, 0, 0, 255);
        }
    }
}

/** Scale an RGB image. Each output pixel is the mean of its source area. */
static uint8_t *
scaleRGB(const uint8_t *src, int w, int h, int ow, int oh)
{
    uint8_t *dst = malloc((size_t) ow * oh * 3);
    int ox, oy;

    if (!dst)
        return NULL;
    for (oy = 0; oy < oh; oy++) {
        int sy0 = (int) ((long) oy * h / oh);
        int sy1 = max(sy0 + 1, (int) ((long) (oy + 1) * h / oh));

        for (ox = 0; ox < ow; ox++) {
            int sx0 = (int) ((long) ox * w / ow);
            int sx1 = max(sx0 + 1, (int) ((long) (ox + 1) * w / ow));
            unsigned long r = 0, g = 0, b = 0, n;
            uint8_t *d = dst + ((size_t) oy * ow + ox) * 3;
            int sx, sy;

            if (sx1 - sx0 == 1 && sy1 - sy0 == 1) {
                const uint8_t *s = src + ((size_t) sy0 * w + sx0) * 3;

                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
                continue;
            }
            for (sy = sy0; sy < sy1; sy++) {
                const uint8_t *s = src + ((size_t) sy * w + sx0) * 3;

                for (sx = sx0; sx < sx1; sx++) {
                    r += s[0];
                    g += s[1];
                    b += s[2];
                    s += 3;
                }
            }
            n = (unsigned long) (sx1 - sx0) * (sy1 - sy0);
            d[0] = (uint8_t) (r / n);
            d[1] = (uint8_t) (g / n);
            d[2] = (uint8_t) (b / n);
        }
    }
    return dst;
}

Bool
mcpScreenEncode(JBuf *png, const BoxRec *region, int outW, int outH,
                int pointer)
{
    const SdlHostFb *fb = scr.fb;
    int w = region->x2 - region->x1, h = region->y2 - region->y1;
    uint8_t pal[768];
    uint8_t *rgb, *scaled;
    Bool ok;
    int y;

    if (!fb || w <= 0 || h <= 0 || outW <= 0 || outH <= 0)
        return FALSE;
    if (fb->bitsPerPixel <= 8)
        loadPalette(pal);

    /* 256 colours with no change: keep the palette, the file is small */
    if (fb->bitsPerPixel == 8 && !pointer && outW == w && outH == h)
        return mcpPngEncode(png, fb->pixels +
                            (size_t) region->y1 * fb->byteStride + region->x1,
                            w, h, fb->byteStride, 1, pal);

    rgb = malloc((size_t) w * h * 3);
    if (!rgb)
        return FALSE;
    for (y = 0; y < h; y++)
        rowToRGB(pal, region->y1 + y, region->x1, region->x2,
                 rgb + (size_t) y * w * 3);
    if (pointer)
        overlayPointer(rgb, region, pointer == MCP_POINTER_MARK);

    if (outW != w || outH != h) {
        scaled = scaleRGB(rgb, w, h, outW, outH);
        free(rgb);
        if (!scaled)
            return FALSE;
        rgb = scaled;
    }
    ok = mcpPngEncode(png, rgb, outW, outH, outW * 3, 3, NULL);
    free(rgb);
    return ok;
}

/** Read the screenshot arguments. `args` can be NULL. */
static Bool
shotArgs(const JVal *args, const char *regionKey, BoxRec *region,
         double *scale, int *outW, int *outH, char *err, size_t errSize)
{
    const JVal *r = jsonGet(args, regionKey);

    region->x1 = region->y1 = 0;
    region->x2 = mcpScreenWidth();
    region->y2 = mcpScreenHeight();
    if (r) {
        if (!mcpParseRect(r, region)) {
            snprintf(err, errSize, "`%s` must be [x, y, width, height] with "
                     "a width and a height larger than 0.", regionKey);
            return FALSE;
        }
        if (!mcpScreenClip(region)) {
            snprintf(err, errSize, "`%s` is outside the screen (%dx%d).",
                     regionKey, mcpScreenWidth(), mcpScreenHeight());
            return FALSE;
        }
    }

    *scale = jsonNum(args, "scale", 1.0);
    if (!(*scale >= 0.05 && *scale <= 8.0)) {
        snprintf(err, errSize, "`scale` must be 0.05 to 8.");
        return FALSE;
    }
    {
        double w = floor((region->x2 - region->x1) * *scale + 0.5);
        double h = floor((region->y2 - region->y1) * *scale + 0.5);

        *outW = max(1, (int) w);
        *outH = max(1, (int) h);
    }
    if ((long) *outW * *outH > SHOT_MAX_PIXELS) {
        snprintf(err, errSize, "The image is too large (%dx%d). Use a "
                 "smaller `scale` or a `region`.", *outW, *outH);
        return FALSE;
    }
    return TRUE;
}

Bool
mcpScreenshotCheck(const JVal *args, Bool afterWait, char *err,
                   size_t errSize)
{
    BoxRec region;
    double scale;
    int w, h;

    if (!scr.fb) {
        snprintf(err, errSize, "The screen is not ready.");
        return FALSE;
    }
    if (!afterWait && jsonGet(args, "frame"))
        return TRUE;
    return shotArgs(args, afterWait ? "region_shot" : "region", &region,
                    &scale, &w, &h, err, errSize);
}

static void
shotRun(McpCall *call, const JVal *args, const char *regionKey)
{
    Bool pointer = jsonBool(args, "pointer", false);
    BoxRec region;
    double scale;
    char err[200];
    int w, h, rw, rh;
    JBuf png;

    if (!strcmp(regionKey, "region") && jsonGet(args, "frame")) {
        int id = jsonInt(args, "frame", -1), i;

        for (i = 0; i < scr.nFrames; i++) {
            if (scr.frames[i].id == id) {
                mcpText(call, "Frame %d, %.1f s old, full screen %dx%d.\n",
                        id, (GetTimeInMillis() - scr.frames[i].time) / 1000.0,
                        mcpScreenWidth(), mcpScreenHeight());
                mcpImage(call, (const uint8_t *) scr.frames[i].png,
                         scr.frames[i].len);
                return;
            }
        }
        mcpFail(call, "There is no frame %d. Use `frames` for the list.\n",
                id);
        return;
    }

    if (!shotArgs(args, regionKey, &region, &scale, &w, &h, err,
                  sizeof(err))) {
        mcpFail(call, "%s\n", err);
        return;
    }
    rw = region.x2 - region.x1;
    rh = region.y2 - region.y1;

    jbInit(&png);
    if (!mcpScreenEncode(&png, &region, w, h, pointer)) {
        jbFree(&png);
        mcpFail(call, "Cannot make the screenshot (out of memory).\n");
        return;
    }

    if (w == rw && h == rh && rw == mcpScreenWidth() &&
        rh == mcpScreenHeight()) {
        mcpText(call, "Screenshot %dx%d: image pixels are screen pixels.\n",
                w, h);
    }
    else if (w == rw && h == rh) {
        mcpText(call, "Screenshot %dx%d of the area x=%d y=%d: "
                "screen x = image x + %d, screen y = image y + %d.\n",
                w, h, region.x1, region.y1, region.x1, region.y1);
    }
    else {
        mcpText(call, "Screenshot %dx%d of the area x=%d y=%d w=%d h=%d, "
                "scale %g: screen x = %d + image x / %g, "
                "screen y = %d + image y / %g.\n",
                w, h, region.x1, region.y1, rw, rh, scale,
                region.x1, scale, region.y1, scale);
    }
    if (pointer && inputInfo.pointer) {
        int px, py;

        miPointerGetPosition(inputInfo.pointer, &px, &py);
        mcpText(call, "The pointer is at screen x=%d y=%d (magenta ring).\n",
                px, py);
    }
    mcpImage(call, (const uint8_t *) png.data, png.len);
    jbFree(&png);
}

void
mcpScreenshotTool(McpCall *call, const JVal *args)
{
    shotRun(call, args, "region");
}

/* In the arguments of a wait, `region` is the area to watch. The area of
   the screenshot after the wait is `region_shot`. */
void
mcpScreenshotAfterWait(McpCall *call, const JVal *args)
{
    shotRun(call, args, "region_shot");
}

/* ---- waits ---- */

enum { W_CHANGE, W_STABLE, W_CHANGE_STABLE, W_COLOR, W_TEXT };

#define MAX_IGNORE 8
#define MAX_HOT    8
#define ANIMATION_COUNT 3       /* this many changes: it is an animation */

typedef struct {
    BoxRec box;
    int count;
    CARD32 last;
} HotArea;

struct McpWait {
    int until;
    CARD32 timeoutMs, stableMs;
    Bool hasRegion;
    BoxRec region;
    BoxRec ignore[MAX_IGNORE];
    int nIgnore;
    Bool ignoreAnimation, gone;
    uint32_t rgb;
    int tolerance;
    Bool hasAt;
    int atX, atY;
    char *text;

    /* run time */
    Bool started;
    CARD32 startTime, lastChange;
    int changes;
    BoxRec changedBox;
    HotArea hot[MAX_HOT];
    int nHot;
    unsigned long checkedLooks;
    Bool checked, present;
    BoxRec found;
};

static Bool
parseColor(const char *s, uint32_t *rgb)
{
    char *end;
    unsigned long v;

    if (!s)
        return FALSE;
    if (*s == '#')
        s++;
    if (strlen(s) != 6)
        return FALSE;
    v = strtoul(s, &end, 16);
    if (*end)
        return FALSE;
    *rgb = (uint32_t) v;
    return TRUE;
}

McpWait *
mcpWaitParse(const JVal *args, const char *defUntil, double defTimeout,
             int defStableMs, char *err, size_t errSize)
{
    const char *until = jsonStr(args, "until", defUntil);
    double timeout = jsonNum(args, "timeout_s", defTimeout);
    const JVal *v;
    McpWait *w = calloc(1, sizeof(McpWait));

    if (!w) {
        snprintf(err, errSize, "Out of memory.");
        return NULL;
    }

    if (!strcmp(until, "change"))
        w->until = W_CHANGE;
    else if (!strcmp(until, "stable"))
        w->until = W_STABLE;
    else if (!strcmp(until, "change-then-stable"))
        w->until = W_CHANGE_STABLE;
    else if (!strcmp(until, "color") || !strcmp(until, "colour"))
        w->until = W_COLOR;
    else if (!strcmp(until, "text"))
        w->until = W_TEXT;
    else {
        snprintf(err, errSize, "`until` must be change, stable, "
                 "change-then-stable, color or text.");
        goto fail;
    }

    if (!(timeout >= 0))
        timeout = 0;
    if (timeout > MCP_MAX_WAIT_S)
        timeout = MCP_MAX_WAIT_S;
    w->timeoutMs = (CARD32) (timeout * 1000);
    w->stableMs = (CARD32) max(50, min(jsonInt(args, "stable_ms",
                                               defStableMs), 600000));
    w->ignoreAnimation = jsonBool(args, "ignore_animation", false);
    w->gone = jsonBool(args, "gone", false);
    w->tolerance = max(0, min(jsonInt(args, "tolerance", 8), 255));

    if ((v = jsonGet(args, "region"))) {
        if (!mcpParseRect(v, &w->region) || !mcpScreenClip(&w->region)) {
            snprintf(err, errSize, "`region` must be [x, y, width, height] "
                     "on the screen (%dx%d).", mcpScreenWidth(),
                     mcpScreenHeight());
            goto fail;
        }
        w->hasRegion = TRUE;
    }
    if ((v = jsonGet(args, "ignore"))) {
        const JVal *item;

        if (v->type != J_ARR) {
            snprintf(err, errSize, "`ignore` must be a list of "
                     "[x, y, width, height].");
            goto fail;
        }
        for (item = v->child; item; item = item->next) {
            if (w->nIgnore >= MAX_IGNORE) {
                snprintf(err, errSize, "`ignore` can have %d areas.",
                         MAX_IGNORE);
                goto fail;
            }
            if (!mcpParseRect(item, &w->ignore[w->nIgnore++])) {
                snprintf(err, errSize, "Each `ignore` area must be "
                         "[x, y, width, height].");
                goto fail;
            }
        }
    }

    if (w->until == W_COLOR) {
        int at[2];

        if (!parseColor(jsonStr(args, "color", NULL), &w->rgb)) {
            snprintf(err, errSize, "until=color needs `color` as #rrggbb.");
            goto fail;
        }
        if ((v = jsonGet(args, "at"))) {
            if (!jsonInts(v, at, 2) || at[0] < 0 || at[1] < 0 ||
                at[0] >= mcpScreenWidth() || at[1] >= mcpScreenHeight()) {
                snprintf(err, errSize, "`at` must be [x, y] on the screen "
                         "(%dx%d).", mcpScreenWidth(), mcpScreenHeight());
                goto fail;
            }
            w->hasAt = TRUE;
            w->atX = at[0];
            w->atY = at[1];
        }
    }
    if (w->until == W_TEXT) {
        const char *text = jsonStr(args, "text", NULL);

        if (!text || !*text) {
            snprintf(err, errSize, "until=text needs `text`.");
            goto fail;
        }
        w->text = strdup(text);
    }
    return w;

 fail:
    mcpWaitFree(w);
    return NULL;
}

void
mcpWaitFree(McpWait *w)
{
    if (!w)
        return;
    free(w->text);
    free(w);
}

void
mcpWaitBegin(McpWait *w, CARD32 now)
{
    if (w->started)
        return;
    w->started = TRUE;
    w->startTime = now;
    w->lastChange = now;
}

/** Cut a changed area to the part that the wait looks at. */
static Bool
waitSees(const McpWait *w, BoxRec *r)
{
    int j;

    if (w->hasRegion) {
        r->x1 = max(r->x1, w->region.x1);
        r->y1 = max(r->y1, w->region.y1);
        r->x2 = min(r->x2, w->region.x2);
        r->y2 = min(r->y2, w->region.y2);
        if (r->x1 >= r->x2 || r->y1 >= r->y2)
            return FALSE;
    }
    for (j = 0; j < w->nIgnore; j++)
        if (boxInside(r, &w->ignore[j], 0))
            return FALSE;
    return TRUE;
}

/**
 * Small changes that are not decided yet (a blink, or real?).
 * Returns TRUE if the wait sees one; `since` gets the time of the newest.
 */
static Bool
waitOpenChanges(const McpWait *w, CARD32 *since)
{
    Bool any = FALSE;
    int i;

    for (i = 0; i < MAX_TENT; i++) {
        const Tentative *t = &scr.tent[i];
        BoxRec r;

        if (!t->used || t->reported ||
            (int) (t->since - w->startTime) < 0)
            continue;
        r = t->box;
        if (!waitSees(w, &r))
            continue;
        if (!any || (int) (t->since - *since) > 0)
            *since = t->since;
        any = TRUE;
    }
    return any;
}

/** The wait ends: the open small changes stayed long enough to count. */
static void
waitAdoptOpenChanges(McpWait *w)
{
    int i;

    for (i = 0; i < MAX_TENT; i++) {
        const Tentative *t = &scr.tent[i];

        if (t->used && !t->reported && (int) (t->since - w->startTime) >= 0)
            mcpWaitNote(w, &t->box, 1, t->since);
    }
}

void
mcpWaitNote(McpWait *w, const BoxRec *rects, int n, CARD32 now)
{
    long screenArea = (long) mcpScreenWidth() * mcpScreenHeight();
    int i, j;

    /* `now` is the time of the change: not a change from before the wait */
    if (!w->started || (int) (now - w->startTime) < 0)
        return;

    for (i = 0; i < n; i++) {
        BoxRec r = rects[i];
        HotArea *hot = NULL;

        if (!waitSees(w, &r))
            continue;

        /* count how many times the same area changes */
        for (j = 0; j < w->nHot; j++) {
            if (boxInside(&r, &w->hot[j].box, 8) ||
                boxInside(&w->hot[j].box, &r, 8)) {
                hot = &w->hot[j];
                break;
            }
        }
        if (hot) {
            boxUnion(&hot->box, &r);
            hot->count++;
            hot->last = now;
        }
        else {
            if (w->nHot < MAX_HOT) {
                hot = &w->hot[w->nHot++];
            }
            else {
                hot = &w->hot[0];
                for (j = 1; j < MAX_HOT; j++)
                    if (w->hot[j].count < hot->count)
                        hot = &w->hot[j];
            }
            hot->box = r;
            hot->count = 1;
            hot->last = now;
        }

        if (w->ignoreAnimation && hot->count >= ANIMATION_COUNT &&
            boxArea(&hot->box) * 4 <= screenArea)
            continue;

        if (w->changes == 0)
            w->changedBox = r;
        else
            boxUnion(&w->changedBox, &r);
        w->changes++;
        if ((int) (now - w->lastChange) > 0)
            w->lastChange = now;
    }
}

static Bool
colorNear(uint32_t a, uint32_t b, int tol)
{
    int dr = (int) ((a >> 16) & 0xff) - (int) ((b >> 16) & 0xff);
    int dg = (int) ((a >> 8) & 0xff) - (int) ((b >> 8) & 0xff);
    int db = (int) (a & 0xff) - (int) (b & 0xff);

    return abs(dr) <= tol && abs(dg) <= tol && abs(db) <= tol;
}

static Bool
colorPresent(McpWait *w)
{
    BoxRec r = { 0, 0, mcpScreenWidth(), mcpScreenHeight() };
    uint8_t pal[768];
    uint8_t *line;
    Bool found = FALSE;
    int x, y;

    if (w->hasAt) {
        w->found.x1 = w->atX;
        w->found.y1 = w->atY;
        return colorNear(mcpScreenPixel(w->atX, w->atY), w->rgb,
                         w->tolerance);
    }
    if (w->hasRegion)
        r = w->region;
    if (scr.fb->bitsPerPixel <= 8)
        loadPalette(pal);
    line = malloc((size_t) (r.x2 - r.x1) * 3);
    if (!line)
        return FALSE;
    for (y = r.y1; y < r.y2 && !found; y++) {
        rowToRGB(pal, y, r.x1, r.x2, line);
        for (x = 0; x < r.x2 - r.x1; x++) {
            uint32_t p = ((uint32_t) line[x * 3] << 16) |
                ((uint32_t) line[x * 3 + 1] << 8) | line[x * 3 + 2];

            if (colorNear(p, w->rgb, w->tolerance)) {
                w->found.x1 = r.x1 + x;
                w->found.y1 = y;
                found = TRUE;
                break;
            }
        }
    }
    free(line);
    return found;
}

int
mcpWaitCheck(McpWait *w, CARD32 now, int *msLeft)
{
    CARD32 elapsed, quiet, open = 0;
    int left;

    mcpWaitBegin(w, now);
    elapsed = now - w->startTime;
    quiet = now - w->lastChange;
    left = (int) (w->timeoutMs > elapsed ? w->timeoutMs - elapsed : 0);
    /* a small change that can be a blink: the screen is not stable from
       that moment, but it is not a change yet */
    if (waitOpenChanges(w, &open) && (int) (open - w->lastChange) > 0)
        quiet = now - open;

    switch (w->until) {
    case W_CHANGE:
        if (w->changes > 0)
            return MCP_WAIT_MET;
        break;
    case W_CHANGE_STABLE:
        if (w->changes == 0)
            break;
        /* fall through */
    case W_STABLE:
        if (quiet >= w->stableMs) {
            waitAdoptOpenChanges(w);
            return MCP_WAIT_MET;
        }
        left = min(left, (int) (w->stableMs - quiet));
        break;
    case W_COLOR:
    case W_TEXT:
        /* look again only after the screen changed */
        if (!w->checked || w->checkedLooks != scr.looks) {
            w->checked = TRUE;
            w->checkedLooks = scr.looks;
            w->present = w->until == W_COLOR ? colorPresent(w) :
                mcpTextFind(w->text, w->hasRegion ? &w->region : NULL,
                            &w->found);
        }
        if (w->present != w->gone)
            return MCP_WAIT_MET;
        break;
    }

    if (elapsed >= w->timeoutMs)
        return MCP_WAIT_TIMEOUT;
    *msLeft = max(left, 1);
    return MCP_WAIT_PENDING;
}

static void
describeHot(McpWait *w, JBuf *out)
{
    Bool any = FALSE;
    int i;

    for (i = 0; i < w->nHot; i++) {
        const HotArea *h = &w->hot[i];

        if (h->count < 2)
            continue;
        jbPrintf(out, "%s[%d, %d, %d, %d] changed %d times",
                 any ? "; " : " Areas that kept changing, as "
                 "[x, y, width, height]: ",
                 h->box.x1, h->box.y1, h->box.x2 - h->box.x1,
                 h->box.y2 - h->box.y1, h->count);
        any = TRUE;
    }
    if (any)
        jbPuts(out, ". Put them in `ignore`, or set ignore_animation, if "
               "they are not what you wait for.");
}

void
mcpWaitDescribe(McpWait *w, int result, CARD32 now, JBuf *out)
{
    double secs = (now - w->startTime) / 1000.0;

    if (result == MCP_WAIT_MET) {
        jbPrintf(out, "Wait met after %.1f s: ", secs);
        switch (w->until) {
        case W_CHANGE:
            jbPrintf(out, "the screen changed in the area x=%d y=%d w=%d "
                     "h=%d.", w->changedBox.x1, w->changedBox.y1,
                     w->changedBox.x2 - w->changedBox.x1,
                     w->changedBox.y2 - w->changedBox.y1);
            break;
        case W_STABLE:
        case W_CHANGE_STABLE:
            if (w->changes > 0)
                jbPrintf(out, "the screen changed %d times in the area "
                         "x=%d y=%d w=%d h=%d and then was stable for "
                         "%u ms.", w->changes, w->changedBox.x1,
                         w->changedBox.y1,
                         w->changedBox.x2 - w->changedBox.x1,
                         w->changedBox.y2 - w->changedBox.y1,
                         (unsigned) w->stableMs);
            else
                jbPrintf(out, "the screen did not change for %u ms.",
                         (unsigned) w->stableMs);
            break;
        case W_COLOR:
            if (w->gone)
                jbPrintf(out, "the colour #%06x is not shown.",
                         (unsigned) w->rgb);
            else
                jbPrintf(out, "the colour #%06x is shown at x=%d y=%d.",
                         (unsigned) w->rgb, w->found.x1, w->found.y1);
            break;
        case W_TEXT:
            if (w->gone)
                jbPuts(out, "the text is not shown.");
            else
                jbPrintf(out, "the text is shown at x=%d y=%d w=%d h=%d.",
                         w->found.x1, w->found.y1,
                         w->found.x2 - w->found.x1,
                         w->found.y2 - w->found.y1);
            break;
        }
        return;
    }

    jbPrintf(out, "Wait NOT met: timeout after %.1f s. ", secs);
    switch (w->until) {
    case W_CHANGE:
        jbPuts(out, "The screen did not change.");
        break;
    case W_CHANGE_STABLE:
        if (w->changes == 0) {
            jbPuts(out, "The screen did not change.");
            break;
        }
        /* fall through */
    case W_STABLE:
        jbPrintf(out, "The screen did not become stable (%d changes, the "
                 "last one %u ms ago).", w->changes,
                 (unsigned) (now - w->lastChange));
        describeHot(w, out);
        break;
    case W_COLOR:
        jbPrintf(out, "The colour #%06x %s.", (unsigned) w->rgb,
                 w->gone ? "is still shown" : "was not shown");
        if (w->hasAt)
            jbPrintf(out, " The colour at x=%d y=%d is #%06x.", w->atX,
                     w->atY, (unsigned) mcpScreenPixel(w->atX, w->atY));
        break;
    case W_TEXT:
        jbPrintf(out, "The text %s. screen-text shows the text that the "
                 "session can read.",
                 w->gone ? "is still shown" : "was not shown");
        break;
    }
}

void
mcpWaitProgress(McpWait *w, CARD32 now, JBuf *out)
{
    jbPrintf(out, "waiting %u s, %d screen changes",
             (unsigned) ((now - w->startTime) / 1000), w->changes);
}
