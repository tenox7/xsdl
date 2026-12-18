/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - the text on the screen, as text.
 *
 * X clients that use core fonts (xterm, Motif, CDE, twm) send the text
 * itself to the X server: "draw this string here with this font". This
 * file looks at those requests and keeps, for each character, where it is
 * and a hash of its pixels. When the agent reads the screen, a character
 * counts only if its pixels are still the same and nothing covers it.
 *
 * Text that a client draws as an image, or with client fonts (Xft, GTK,
 * Qt), has no characters in the protocol. This file cannot read it.
 */
#include "mcpint.h"

#include <X11/Xproto.h>

#include "dix/dix_priv.h"

#include "dixfont.h"
#include "dixfontstr.h"
#include "dixstruct.h"
#include "gcstruct.h"
#include "pixmapstr.h"
#include "resource.h"
#include "scrnintstr.h"
#include "windowstr.h"

#define BUCKETS          256
#define MAX_CELLS        20000  /* for one window or pixmap */
#define MAX_PLAN_CELLS   4096
#define PLAN_TIMEOUT_MS  3000
#define MAX_FIND_RESULTS 40
#define MAX_TEXT_LINES   400

/** One character. Coordinates are from the origin of its drawable. */
typedef struct {
    short x, base;              /* left edge and baseline */
    unsigned short w;
    unsigned char asc, desc;
    uint32_t cp;                /* Unicode code point */
    uint32_t hash;              /* of its pixels after it was drawn */
} Cell;

typedef struct TextDraw {
    XID id;
    Cell *cells;
    int n, cap;
    struct TextDraw *next;
} TextDraw;

/** Characters of one request, before the X server drew them. */
typedef struct Plan {
    XID drawable;
    int client;
    Cell *cells;
    int n;
    Bool image;                 /* ImageText: it also fills the background */
    CARD32 time;
    struct Plan *next;
} Plan;

/* Value of Cell.hash in a plan: a clip of the client cuts the character */
#define HASH_PARTIAL 1

static TextDraw *buckets[BUCKETS];
static Plan *sleeping;
static int (*savedProc[256]) (ClientPtr);
static Bool hooked;

/* ---- storage ---- */

/** Forget the windows and pixmaps that are not there now. */
static void
drawSweep(void)
{
    int i;

    for (i = 0; i < BUCKETS; i++) {
        TextDraw **pp = &buckets[i];

        while (*pp) {
            TextDraw *d = *pp;
            DrawablePtr pDraw;

            if (dixLookupDrawable(&pDraw, d->id, serverClient, M_ANY,
                                  DixGetAttrAccess) == Success) {
                pp = &d->next;
                continue;
            }
            *pp = d->next;
            free(d->cells);
            free(d);
        }
    }
}

static TextDraw *
drawFind(XID id, Bool create)
{
    static unsigned created;
    TextDraw **head = &buckets[id % BUCKETS], *d;

    for (d = *head; d; d = d->next)
        if (d->id == id)
            return d;
    if (!create)
        return NULL;
    /* a pixmap can go away with its client, with no request to see */
    if (++created % 256 == 0)
        drawSweep();
    head = &buckets[id % BUCKETS];
    d = calloc(1, sizeof(TextDraw));
    if (!d)
        return NULL;
    d->id = id;
    d->next = *head;
    *head = d;
    return d;
}

static void
drawDrop(XID id)
{
    TextDraw **pp;

    for (pp = &buckets[id % BUCKETS]; *pp; pp = &(*pp)->next) {
        if ((*pp)->id == id) {
            TextDraw *d = *pp;

            *pp = d->next;
            free(d->cells);
            free(d);
            return;
        }
    }
}

static Bool
cellOverlap(const Cell *a, const Cell *b)
{
    return a->x < b->x + b->w && b->x < a->x + a->w &&
        a->base - a->asc < b->base + b->desc &&
        b->base - b->asc < a->base + a->desc;
}

/** Remove the characters that touch an area. */
static void
drawClear(TextDraw *d, int x1, int y1, int x2, int y2)
{
    int i, n = 0;

    for (i = 0; i < d->n; i++) {
        const Cell *c = &d->cells[i];

        if (c->x < x2 && c->x + c->w > x1 && c->base - c->asc < y2 &&
            c->base + c->desc > y1)
            continue;
        d->cells[n++] = *c;
    }
    d->n = n;
}

static void
drawAdd(TextDraw *d, const Cell *cells, int count)
{
    int i, j, n;

    /* new text is over the old text at the same place */
    for (i = 0, n = 0; i < d->n; i++) {
        Bool covered = FALSE;

        for (j = 0; j < count && !covered; j++)
            covered = cellOverlap(&d->cells[i], &cells[j]);
        if (!covered)
            d->cells[n++] = d->cells[i];
    }
    d->n = n;

    if (d->n + count > MAX_CELLS) {
        /* too many: forget the oldest half */
        int drop = d->n / 2;

        memmove(d->cells, d->cells + drop,
                (size_t) (d->n - drop) * sizeof(Cell));
        d->n -= drop;
        if (d->n + count > MAX_CELLS)
            return;
    }
    if (d->n + count > d->cap) {
        int cap = max(d->cap * 2, d->n + count + 64);
        Cell *grown = realloc(d->cells, (size_t) cap * sizeof(Cell));

        if (!grown)
            return;
        d->cells = grown;
        d->cap = cap;
    }
    memcpy(d->cells + d->n, cells, (size_t) count * sizeof(Cell));
    d->n += count;
}

/* ---- pixels of a drawable ---- */

typedef struct {
    const uint8_t *base;
    int stride, bytesPP;
    int xoff, yoff;             /* drawable origin in the pixmap */
    int width, height;          /* of the pixmap */
} Pixels;

static Bool
drawablePixels(DrawablePtr pDraw, Pixels *px)
{
    PixmapPtr pix;

    if (pDraw->type == DRAWABLE_WINDOW) {
        pix = (*pDraw->pScreen->GetWindowPixmap) ((WindowPtr) pDraw);
        if (!pix)
            return FALSE;
        px->xoff = pDraw->x - pix->screen_x;
        px->yoff = pDraw->y - pix->screen_y;
    }
    else {
        pix = (PixmapPtr) pDraw;
        px->xoff = px->yoff = 0;
    }
    /* a hash of bytes does not work for pixels that share a byte */
    if (!pix->devPrivate.ptr || pix->drawable.bitsPerPixel < 8)
        return FALSE;
    px->base = pix->devPrivate.ptr;
    px->stride = pix->devKind;
    px->bytesPP = pix->drawable.bitsPerPixel >> 3;
    px->width = pix->drawable.width;
    px->height = pix->drawable.height;
    return TRUE;
}

/** Hash of the pixels of one character. FALSE if it is not fully in the
 *  pixmap. The hash does not depend on the position. */
static Bool
cellHash(const Pixels *px, const Cell *c, uint32_t *hash)
{
    int x = px->xoff + c->x, y = px->yoff + c->base - c->asc;
    int h = c->asc + c->desc, row, i;
    uint32_t v = 2166136261u;

    if (x < 0 || y < 0 || x + c->w > px->width || y + h > px->height ||
        h <= 0)
        return FALSE;
    for (row = 0; row < h; row++) {
        const uint8_t *p = px->base + (size_t) (y + row) * px->stride +
            (size_t) x * px->bytesPP;

        for (i = 0; i < c->w * px->bytesPP; i++)
            v = (v ^ p[i]) * 16777619u;
    }
    *hash = v;
    return TRUE;
}

/** TRUE if the character is in a part of the window that is shown. */
static Bool
cellShown(WindowPtr pWin, const Cell *c)
{
    BoxRec box;

    box.x1 = pWin->drawable.x + c->x;
    box.y1 = pWin->drawable.y + c->base - c->asc;
    box.x2 = box.x1 + c->w;
    box.y2 = box.y1 + c->asc + c->desc;
    return RegionContainsRect(&pWin->clipList, &box) == rgnIN;
}

/* ---- from requests to characters ---- */

static inline CARD32
rd32(ClientPtr client, CARD32 v)
{
    return client->swapped ? bswap_32(v) : v;
}

static inline int
rd16s(ClientPtr client, CARD16 v)
{
    return (INT16) (client->swapped ? bswap_16(v) : v);
}

static void
planFree(Plan *plan)
{
    if (plan) {
        free(plan->cells);
        free(plan);
    }
}

/** Add the characters of one string. `x` moves to the end of the string. */
static void
planRun(Plan *plan, GCPtr pGC, FontPtr font, const unsigned char *chars,
        int count, int itemSize, int *x, int y)
{
    FontEncoding encoding;
    int asc = max(0, min(FONTASCENT(font), 255));
    int desc = max(0, min(FONTDESCENT(font), 255));
    int i;

    if (itemSize == 1)
        encoding = FONTLASTROW(font) == 0 ? Linear8Bit : TwoD8Bit;
    else
        encoding = FONTLASTROW(font) == 0 ? Linear16Bit : TwoD16Bit;

    for (i = 0; i < count; i++) {
        const unsigned char *ch = chars + i * itemSize;
        unsigned long got = 0;
        CharInfoPtr info = NULL;
        Cell *c;
        int w;

        GetGlyphs(font, 1, (unsigned char *) (uintptr_t) ch, encoding, &got,
                  &info);
        w = (got && info) ? info->metrics.characterWidth : 0;
        if (w <= 0 || w > 512 || asc + desc == 0)
            continue;

        if (plan->n < MAX_PLAN_CELLS && *x > -32000 && *x < 32000 &&
            y > -32000 && y < 32000) {
            c = &plan->cells[plan->n];
            c->x = (short) *x;
            c->base = (short) y;
            c->w = (unsigned short) w;
            c->asc = (unsigned char) asc;
            c->desc = (unsigned char) desc;
            c->cp = itemSize == 1 ? ch[0] :
                ((uint32_t) ch[0] << 8) | ch[1];
            c->hash = 0;

            /* a clip of the client can hide the character */
            if (pGC->clientClip) {
                BoxRec box;
                int in;

                box.x1 = c->x - pGC->clipOrg.x;
                box.y1 = c->base - c->asc - pGC->clipOrg.y;
                box.x2 = box.x1 + c->w;
                box.y2 = box.y1 + c->asc + c->desc;
                in = RegionContainsRect(pGC->clientClip, &box);
                if (in == rgnPART)
                    c->hash = HASH_PARTIAL;
                if (in != rgnOUT)
                    plan->n++;
            }
            else {
                plan->n++;
            }
        }
        *x += w;
    }
}

/** Read a text request before the X server runs it. */
static Plan *
planText(ClientPtr client, Bool image, int itemSize)
{
    xPolyTextReq *req = (xPolyTextReq *) client->requestBuffer;
    const unsigned char *p, *end;
    DrawablePtr pDraw;
    GCPtr pGC;
    FontPtr font;
    XID did;
    Plan *plan;
    int x, y;

    /* also with no agent connected: an agent that comes later must be
       able to read the text that is on the screen then */
    if (client->req_len < bytes_to_int32(sizeof(xPolyTextReq)))
        return NULL;

    did = rd32(client, req->drawable);
    if (dixLookupDrawable(&pDraw, did, client, M_ANY, DixReadAccess) !=
        Success ||
        dixLookupGC(&pGC, rd32(client, req->gc), client, DixReadAccess) !=
        Success || !pGC->font)
        return NULL;
    font = pGC->font;
    x = rd16s(client, req->x);
    y = rd16s(client, req->y);
    p = (const unsigned char *) &req[1];
    end = (const unsigned char *) req + ((size_t) client->req_len << 2);

    plan = calloc(1, sizeof(Plan));
    if (!plan)
        return NULL;
    plan->cells = calloc(MAX_PLAN_CELLS, sizeof(Cell));
    if (!plan->cells) {
        free(plan);
        return NULL;
    }
    plan->drawable = did;
    plan->client = client->index;
    plan->image = image;
    plan->time = GetTimeInMillis();

    if (image) {
        int count = ((xImageTextReq *) req)->nChars;

        if (end - p >= (ptrdiff_t) count * itemSize)
            planRun(plan, pGC, font, p, count, itemSize, &x, y);
    }
    else {
        /* a list of strings; each one has a move before it, and a font
           can change between them */
        while (end - p >= 2) {
            int len = p[0];

            if (len == 255) {
                FontPtr other;
                XID fid;

                if (end - p < 5)
                    break;
                fid = ((XID) p[1] << 24) | ((XID) p[2] << 16) |
                    ((XID) p[3] << 8) | p[4];
                if (dixLookupResourceByType((void **) &other, fid,
                                            X11_RESTYPE_FONT, client,
                                            DixUseAccess) == Success)
                    font = other;
                p += 5;
            }
            else {
                x += (signed char) p[1];
                p += 2;
                if (end - p < (ptrdiff_t) len * itemSize)
                    break;
                planRun(plan, pGC, font, p, len, itemSize, &x, y);
                p += len * itemSize;
            }
        }
    }

    if (plan->n == 0) {
        planFree(plan);
        return NULL;
    }
    return plan;
}

/**
 * Find the same character 1 or 2 pixels to the side.
 * A program with no bold font makes bold text this way: it draws the text
 * two times. The second time is not new text.
 */
static const Cell *
findTwin(const TextDraw *d, const Cell *c)
{
    int i;

    for (i = d->n - 1; i >= 0; i--) {
        const Cell *o = &d->cells[i];

        if (o->cp == c->cp && o->base == c->base && o->w == c->w &&
            o->x != c->x && abs(o->x - c->x) <= 2)
            return o;
    }
    return NULL;
}

/** The X server drew the text: keep the characters and their pixels. */
static void
planCommit(Plan *plan)
{
    DrawablePtr pDraw;
    TextDraw *d, *old;
    Pixels px;
    int i, n = 0;

    if (dixLookupDrawable(&pDraw, plan->drawable, serverClient, M_ANY,
                          DixReadAccess) != Success ||
        !drawablePixels(pDraw, &px))
        goto out;
    if (pDraw->type == DRAWABLE_WINDOW && !((WindowPtr) pDraw)->viewable)
        goto out;

    old = drawFind(plan->drawable, FALSE);
    for (i = 0; i < plan->n; i++) {
        Cell *c = &plan->cells[i];
        Bool partial = c->hash == HASH_PARTIAL;
        const Cell *twin = (old && !plan->image) ? findTwin(old, c) : NULL;

        if (twin)
            c->x = twin->x;
        else if (partial)
            continue;
        if (pDraw->type == DRAWABLE_WINDOW &&
            !cellShown((WindowPtr) pDraw, c))
            continue;
        if (!cellHash(&px, c, &c->hash))
            continue;
        plan->cells[n++] = *c;
    }
    if (n > 0 && (d = drawFind(plan->drawable, TRUE)))
        drawAdd(d, plan->cells, n);

 out:
    planFree(plan);
}

static int
textProc(ClientPtr client, int opcode, Bool image, int itemSize)
{
    Plan *plan = planText(client, image, itemSize);
    int ret = (*savedProc[opcode]) (client);

    if (!plan)
        return ret;
    if (ret != Success) {
        planFree(plan);
    }
    else if (ClientIsAsleep(client)) {
        /* the X server waits for the font: it draws the text later */
        plan->next = sleeping;
        sleeping = plan;
    }
    else {
        planCommit(plan);
    }
    return ret;
}

static int
mcpProcPolyText8(ClientPtr client)
{
    return textProc(client, X_PolyText8, FALSE, 1);
}

static int
mcpProcPolyText16(ClientPtr client)
{
    return textProc(client, X_PolyText16, FALSE, 2);
}

static int
mcpProcImageText8(ClientPtr client)
{
    return textProc(client, X_ImageText8, TRUE, 1);
}

static int
mcpProcImageText16(ClientPtr client)
{
    return textProc(client, X_ImageText16, TRUE, 2);
}

/** CopyArea moves text: a terminal scrolls with it, and a program that
 *  draws into a pixmap first shows the pixmap with it. */
static int
mcpProcCopyArea(ClientPtr client)
{
    xCopyAreaReq *req = (xCopyAreaReq *) client->requestBuffer;
    XID srcId = 0, dstId = 0;
    int sx = 0, sy = 0, dx = 0, dy = 0, w = 0, h = 0, ret, i, n = 0;
    Bool track = client->req_len >= bytes_to_int32(sizeof(xCopyAreaReq));
    TextDraw *src, *dst;
    Cell *moved = NULL;

    if (track) {
        srcId = rd32(client, req->srcDrawable);
        dstId = rd32(client, req->dstDrawable);
        sx = rd16s(client, req->srcX);
        sy = rd16s(client, req->srcY);
        dx = rd16s(client, req->dstX);
        dy = rd16s(client, req->dstY);
        w = (CARD16) rd16s(client, req->width);
        h = (CARD16) rd16s(client, req->height);
    }

    ret = (*savedProc[X_CopyArea]) (client);
    if (!track || ret != Success)
        return ret;

    src = drawFind(srcId, FALSE);
    if (src && src->n > 0) {
        moved = calloc((size_t) src->n, sizeof(Cell));
        for (i = 0; moved && i < src->n; i++) {
            const Cell *c = &src->cells[i];

            if (c->x >= sx && c->x + c->w <= sx + w &&
                c->base - c->asc >= sy && c->base + c->desc <= sy + h) {
                moved[n] = *c;
                moved[n].x = (short) (c->x + dx - sx);
                moved[n].base = (short) (c->base + dy - sy);
                n++;
            }
        }
    }

    dst = drawFind(dstId, n > 0);
    if (dst) {
        /* what was in the target area is gone */
        drawClear(dst, dx, dy, dx + w, dy + h);
        if (n > 0)
            drawAdd(dst, moved, n);
    }
    free(moved);
    return ret;
}

static int
mcpProcFreePixmap(ClientPtr client)
{
    xResourceReq *req = (xResourceReq *) client->requestBuffer;

    if (client->req_len >= bytes_to_int32(sizeof(xResourceReq)))
        drawDrop(rd32(client, req->id));
    return (*savedProc[X_FreePixmap]) (client);
}

void
mcpTextWindowGone(WindowPtr pWin)
{
    drawDrop(pWin->drawable.id);
}

/** Texts that waited for a font. Returns ms to the next look, or -1. */
int
mcpTextTick(CARD32 now)
{
    Plan **pp = &sleeping;

    while (*pp) {
        Plan *plan = *pp;
        ClientPtr client = plan->client < currentMaxClients ?
            clients[plan->client] : NULL;

        if (!client || now - plan->time > PLAN_TIMEOUT_MS) {
            *pp = plan->next;
            planFree(plan);
        }
        else if (!ClientIsAsleep(client)) {
            *pp = plan->next;
            planCommit(plan);
        }
        else {
            pp = &plan->next;
        }
    }
    return sleeping ? 50 : -1;
}

static void
hook(int opcode, int (*proc) (ClientPtr))
{
    savedProc[opcode] = ProcVector[opcode];
    ProcVector[opcode] = proc;
}

void
mcpTextInit(void)
{
    if (hooked)
        return;
    hooked = TRUE;
    hook(X_PolyText8, mcpProcPolyText8);
    hook(X_PolyText16, mcpProcPolyText16);
    hook(X_ImageText8, mcpProcImageText8);
    hook(X_ImageText16, mcpProcImageText16);
    hook(X_CopyArea, mcpProcCopyArea);
    hook(X_FreePixmap, mcpProcFreePixmap);
}

void
mcpTextFini(void)
{
    int i;

    for (i = 0; i < BUCKETS; i++) {
        while (buckets[i])
            drawDrop(buckets[i]->id);
    }
    while (sleeping) {
        Plan *plan = sleeping;

        sleeping = plan->next;
        planFree(plan);
    }
    /* the hooks stay: the request table is used until the server stops */
}

/* ---- reading ---- */

/** A character that is on the screen now. Screen coordinates. */
typedef struct {
    int x, base, w, asc, desc;
    uint32_t cp;
    XID top;                    /* its top-level window */
} VCell;

static int
vcellCompare(const void *pa, const void *pb)
{
    const VCell *a = pa, *b = pb;

    if (a->top != b->top)
        return a->top < b->top ? -1 : 1;
    if (a->base != b->base)
        return a->base - b->base;
    return a->x - b->x;
}

/** All characters that are shown now, sorted into lines. */
static VCell *
collect(const BoxRec *region, int *count)
{
    VCell *list = NULL;
    int n = 0, cap = 0, b, i;

    for (b = 0; b < BUCKETS; b++) {
        TextDraw *d;

        for (d = buckets[b]; d; d = d->next) {
            WindowPtr pWin;
            Pixels px;
            XID top;

            if (d->n == 0 ||
                dixLookupWindow(&pWin, d->id, serverClient,
                                DixGetAttrAccess) != Success ||
                !pWin->viewable || !drawablePixels(&pWin->drawable, &px))
                continue;
            top = mcpTopLevel(pWin)->drawable.id;

            for (i = 0; i < d->n; i++) {
                const Cell *c = &d->cells[i];
                int sx = pWin->drawable.x + c->x;
                int sy = pWin->drawable.y + c->base;
                uint32_t hash;
                VCell *v;

                if (region && (sx + c->w / 2 < region->x1 ||
                               sx + c->w / 2 >= region->x2 ||
                               sy - c->asc / 2 < region->y1 ||
                               sy - c->asc / 2 >= region->y2))
                    continue;
                if (!cellShown(pWin, c) || !cellHash(&px, c, &hash) ||
                    hash != c->hash)
                    continue;

                if (n == cap) {
                    int grown = cap ? cap * 2 : 1024;
                    VCell *tmp = realloc(list, (size_t) grown * sizeof(VCell));

                    if (!tmp)
                        break;
                    list = tmp;
                    cap = grown;
                }
                v = &list[n++];
                v->x = sx;
                v->base = sy;
                v->w = c->w;
                v->asc = c->asc;
                v->desc = c->desc;
                v->cp = c->cp;
                v->top = top;
            }
        }
    }
    if (n > 1)
        qsort(list, (size_t) n, sizeof(VCell), vcellCompare);
    *count = n;
    return list;
}

/** One line of text: code points, and the character each one came from
 *  (-1 for a space that fills a gap). */
typedef struct {
    uint32_t *cps;
    int *cell;
    int n, cap;
} Line;

static void
linePush(Line *line, uint32_t cp, int cell)
{
    if (line->n == line->cap) {
        int cap = line->cap ? line->cap * 2 : 128;
        uint32_t *cps = realloc(line->cps, (size_t) cap * sizeof(uint32_t));
        int *cells;

        if (!cps)
            return;
        line->cps = cps;
        cells = realloc(line->cell, (size_t) cap * sizeof(int));
        if (!cells)
            return;
        line->cell = cells;
        line->cap = cap;
    }
    line->cps[line->n] = cp;
    line->cell[line->n] = cell;
    line->n++;
}

/**
 * Make the line that starts at list[from]. Returns the index after it.
 * A gap between two characters becomes spaces.
 */
static int
lineBuild(const VCell *list, int count, int from, Line *line)
{
    int i = from, prevEnd = 0;

    line->n = 0;
    for (; i < count; i++) {
        const VCell *v = &list[i];
        uint32_t cp = v->cp;

        if (v->top != list[from].top || v->base != list[from].base)
            break;
        if (i > from) {
            int gap = v->x - prevEnd;

            /* the same place again (bold text is drawn two times) */
            if (gap < -(v->w / 2))
                continue;
            if (gap >= (v->w + 1) / 2) {
                int spaces = min((gap + v->w / 2) / max(v->w, 1), 200);

                while (spaces-- > 0)
                    linePush(line, ' ', -1);
            }
        }
        /* codes below 32 are line drawing characters in X fonts */
        if (cp < 0x20 || cp == 0x7f)
            cp = ' ';
        linePush(line, cp, i);
        prevEnd = v->x + v->w;
    }
    /* no spaces at the end */
    while (line->n > 0 && line->cps[line->n - 1] == ' ')
        line->n--;
    return i;
}

static void
putUtf8(JBuf *out, uint32_t cp)
{
    char buf[4];
    int n = 0;

    if (cp < 0x80) {
        buf[n++] = (char) cp;
    }
    else if (cp < 0x800) {
        buf[n++] = (char) (0xc0 | (cp >> 6));
        buf[n++] = (char) (0x80 | (cp & 0x3f));
    }
    else {
        buf[n++] = (char) (0xe0 | (cp >> 12));
        buf[n++] = (char) (0x80 | ((cp >> 6) & 0x3f));
        buf[n++] = (char) (0x80 | (cp & 0x3f));
    }
    jbPut(out, buf, (size_t) n);
}

/** Decode UTF-8 text to code points. Returns the count. */
static int
decodeNeedle(const char *text, uint32_t *cps, int max)
{
    const unsigned char *s = (const unsigned char *) text;
    int n = 0;

    while (*s && n < max) {
        uint32_t cp;
        int len = 1, i;

        if (s[0] < 0x80) {
            cp = s[0];
        }
        else if ((s[0] & 0xe0) == 0xc0) {
            cp = s[0] & 0x1f;
            len = 2;
        }
        else if ((s[0] & 0xf0) == 0xe0) {
            cp = s[0] & 0x0f;
            len = 3;
        }
        else {
            cp = s[0] & 0x07;
            len = 4;
        }
        for (i = 1; i < len && s[i]; i++)
            cp = (cp << 6) | (s[i] & 0x3f);
        s += i;
        cps[n++] = cp;
    }
    return n;
}

/** Find the needle in a line, from `from`. Returns the index or -1. */
static int
lineFind(const Line *line, const uint32_t *needle, int nn, int from)
{
    int i, j;

    for (i = from; i + nn <= line->n; i++) {
        for (j = 0; j < nn && line->cps[i + j] == needle[j]; j++)
            ;
        if (j == nn)
            return i;
    }
    return -1;
}

/** The rectangle of a part of a line. */
static Bool
lineBox(const VCell *list, const Line *line, int from, int len, BoxRec *box)
{
    Bool any = FALSE;
    int i;

    for (i = from; i < from + len; i++) {
        const VCell *v;

        if (line->cell[i] < 0)
            continue;
        v = &list[line->cell[i]];
        if (!any) {
            box->x1 = v->x;
            box->y1 = v->base - v->asc;
            box->x2 = v->x + v->w;
            box->y2 = v->base + v->desc;
            any = TRUE;
        }
        else {
            box->x1 = min(box->x1, v->x);
            box->y1 = min(box->y1, v->base - v->asc);
            box->x2 = max(box->x2, v->x + v->w);
            box->y2 = max(box->y2, v->base + v->desc);
        }
    }
    return any;
}

Bool
mcpTextFind(const char *needle, const BoxRec *region, BoxRec *where)
{
    uint32_t cps[256];
    int nn = decodeNeedle(needle, cps, 256), count = 0, i = 0;
    VCell *list = collect(region, &count);
    Line line = { NULL, NULL, 0, 0 };
    Bool found = FALSE;

    while (nn > 0 && i < count && !found) {
        int at;

        i = lineBuild(list, count, i, &line);
        at = lineFind(&line, cps, nn, 0);
        if (at >= 0)
            found = lineBox(list, &line, at, nn, where);
    }
    free(line.cps);
    free(line.cell);
    free(list);
    return found;
}

void
mcpScreenTextTool(McpCall *call, const JVal *args)
{
    const char *find = jsonStr(args, "find", NULL);
    const JVal *r = jsonGet(args, "region");
    BoxRec region, *pRegion = NULL;
    uint32_t needle[256];
    int nn = 0, count = 0, i = 0, lines = 0, matches = 0;
    Line line = { NULL, NULL, 0, 0 };
    XID lastTop = 0;
    VCell *list;
    JBuf text;

    if (r) {
        if (!mcpParseRect(r, &region)) {
            mcpFail(call, "`region` must be [x, y, width, height].\n");
            return;
        }
        pRegion = &region;
    }
    if (find && *find)
        nn = decodeNeedle(find, needle, 256);

    list = collect(pRegion, &count);
    jbInit(&text);

    while (i < count) {
        int first_i = i, k;
        const VCell *first = &list[first_i];

        i = lineBuild(list, count, i, &line);
        if (line.n == 0)
            continue;

        if (nn > 0) {
            int at = 0;

            while ((at = lineFind(&line, needle, nn, at)) >= 0 &&
                   matches < MAX_FIND_RESULTS) {
                BoxRec box;

                if (lineBox(list, &line, at, nn, &box)) {
                    matches++;
                    mcpText(call, "Found at x=%d y=%d w=%d h=%d (centre "
                            "%d, %d) in the line: ", box.x1, box.y1,
                            box.x2 - box.x1, box.y2 - box.y1,
                            (box.x1 + box.x2) / 2, (box.y1 + box.y2) / 2);
                    jbReset(&text);
                    for (k = 0; k < line.n; k++)
                        putUtf8(&text, line.cps[k]);
                    mcpText(call, "%s\n", text.data ? text.data : "");
                }
                at++;
            }
            continue;
        }

        if (++lines > MAX_TEXT_LINES)
            break;
        if (first->top != lastTop) {
            WindowPtr pWin;
            char title[128] = "";

            lastTop = first->top;
            if (dixLookupWindow(&pWin, lastTop, serverClient,
                                DixGetAttrAccess) == Success)
                mcpWindowTitle(pWin, title, sizeof(title));
            mcpText(call, "Window 0x%lx%s%s%s:\n", (unsigned long) lastTop,
                    title[0] ? " \"" : "", title, title[0] ? "\"" : "");
        }
        jbReset(&text);
        for (k = 0; k < line.n; k++)
            putUtf8(&text, line.cps[k]);
        mcpText(call, "  x=%d y=%d h=%d: %s\n", first->x,
                first->base - first->asc, first->asc + first->desc,
                text.data ? text.data : "");
    }

    if (nn > 0 && matches == 0)
        mcpText(call, "The text was not found. Use screen-text with no "
                "`find` to see the text that the session can read. Text in "
                "images or drawn with client fonts cannot be read: use a "
                "screenshot.\n");
    else if (nn == 0 && lines == 0)
        mcpText(call, "No text that the session can read%s. Text in images "
                "or drawn with client fonts (GTK, Qt) cannot be read: use a "
                "screenshot.\n", pRegion ? " in this area" : "");
    else if (nn == 0)
        mcpText(call, "x and y are the top left corner of the first "
                "character of each line. Use `find` to get the position of "
                "a word.\n");
    if (lines > MAX_TEXT_LINES)
        mcpText(call, "More lines exist: give a `region`.\n");

    jbFree(&text);
    free(line.cps);
    free(line.cell);
    free(list);
}
