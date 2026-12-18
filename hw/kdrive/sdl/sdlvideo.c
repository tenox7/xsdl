/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl - the XVideo extension.
 *
 * A video program sends pictures in a YUV format, in the size of the
 * film. This computer changes the colours to RGB and gives the picture
 * the size of the window. That is less data on the network than a picture
 * in RGB in the size of the window.
 *
 * There is one adaptor with XvPutImage only. The picture goes into the
 * pixels of the window, as from a normal drawing request. The windows
 * must have TrueColor with a depth of 15, 16 or 24: on a screen with 256
 * colours those are the windows of the second layer (see sdl.c).
 */
#include <kdrive-config.h>

#include <X11/extensions/Xv.h>
#include <pixman.h>

#include "sdl.h"
#include "kxv.h"
#include "fourcc.h"
#include "gcstruct.h"
#include "servermd.h"

/* The largest picture that a program can send. */
#define VIDEO_MAX_WIDTH     4096
#define VIDEO_MAX_HEIGHT    4096
#define VIDEO_PORTS         16

static KdVideoEncodingRec videoEncodings[] = {
    {0, "XV_IMAGE", VIDEO_MAX_WIDTH, VIDEO_MAX_HEIGHT, {1, 1}},
};

static KdVideoFormatRec videoFormats[] = {
    {15, TrueColor}, {16, TrueColor}, {24, TrueColor},
};

static XvImageRec videoImages[] = {
    XVIMAGE_YV12, XVIMAGE_I420, XVIMAGE_YUY2, XVIMAGE_UYVY,
};

static DevUnion videoPorts[VIDEO_PORTS];
static KdVideoAdaptorRec videoAdaptor;

/* The picture of the program in RGB, in its own size: one buffer for
   all ports, the server does one request at a time. */
static uint32_t *rgb;
static size_t rgbSize;          /* in pixels */

#define ALIGN(v, a) (((v) + (a) - 1) & ~((a) - 1))

/**
 * The layout of a picture in the memory of the request. The X server
 * uses this to make sure that the request has all the bytes.
 * @return the number of bytes
 */
static int
videoQueryImageAttributes(KdScreenInfo *screen, int id, unsigned short *w,
                          unsigned short *h, int *pitches, int *offsets)
{
    int size, chroma;

    if (*w > VIDEO_MAX_WIDTH)
        *w = VIDEO_MAX_WIDTH;
    if (*h > VIDEO_MAX_HEIGHT)
        *h = VIDEO_MAX_HEIGHT;
    *w = ALIGN(*w, 2);
    if (offsets)
        offsets[0] = 0;

    switch (id) {
    case FOURCC_YV12:
    case FOURCC_I420:
        /* a plane of Y, then two planes with half the width and height */
        *h = ALIGN(*h, 2);
        size = ALIGN(*w, 4);
        if (pitches)
            pitches[0] = size;
        size *= *h;
        if (offsets)
            offsets[1] = size;
        chroma = ALIGN(*w >> 1, 4);
        if (pitches)
            pitches[1] = pitches[2] = chroma;
        chroma *= *h >> 1;
        size += chroma;
        if (offsets)
            offsets[2] = size;
        size += chroma;
        return size;
    default:                   /* YUY2, UYVY: 2 bytes for each pixel */
        size = *w * 2;
        if (pitches)
            pitches[0] = size;
        return size * *h;
    }
}

static inline uint32_t
clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (uint32_t) v;
}

/* Two pixels that are side by side have the same U and V. */
static inline void
yuvPair(uint32_t *out, int count, int y0, int y1, int u, int v)
{
    int d = u - 128, e = v - 128;
    int r = 409 * e + 128, g = -100 * d - 208 * e + 128, b = 516 * d + 128;
    int c = 298 * (y0 - 16);

    out[0] = (clamp8((c + r) >> 8) << 16) | (clamp8((c + g) >> 8) << 8) |
        clamp8((c + b) >> 8);
    if (count > 1) {
        c = 298 * (y1 - 16);
        out[1] = (clamp8((c + r) >> 8) << 16) | (clamp8((c + g) >> 8) << 8) |
            clamp8((c + b) >> 8);
    }
}

/**
 * Change a picture to RGB (ITU-R BT.601, the range of video). All reads
 * are in the layout of videoQueryImageAttributes() for this width and
 * height: the X server made sure that the request has those bytes.
 */
static void
videoToRgb(int id, const unsigned char *buf, int width, int height,
           uint32_t *out)
{
    unsigned short w = width, h = height;
    int pitches[3], offsets[3];
    int x, y;

    videoQueryImageAttributes(NULL, id, &w, &h, pitches, offsets);

    for (y = 0; y < height; y++) {
        uint32_t *row = out + (size_t) y * width;

        if (id == FOURCC_YV12 || id == FOURCC_I420) {
            /* YV12 has V before U, I420 has U before V */
            const unsigned char *py = buf + (size_t) y * pitches[0];
            const unsigned char *p1 = buf + offsets[1] +
                (size_t) (y >> 1) * pitches[1];
            const unsigned char *p2 = buf + offsets[2] +
                (size_t) (y >> 1) * pitches[2];
            const unsigned char *pu = id == FOURCC_YV12 ? p2 : p1;
            const unsigned char *pv = id == FOURCC_YV12 ? p1 : p2;

            for (x = 0; x < width; x += 2)
                yuvPair(row + x, width - x, py[x], py[x + 1], pu[x >> 1],
                        pv[x >> 1]);
        }
        else {
            const unsigned char *p = buf + (size_t) y * pitches[0];

            for (x = 0; x < width; x += 2, p += 4) {
                if (id == FOURCC_YUY2)
                    yuvPair(row + x, width - x, p[0], p[2], p[1], p[3]);
                else            /* UYVY */
                    yuvPair(row + x, width - x, p[1], p[3], p[0], p[2]);
            }
        }
    }
}

/**
 * XvPutImage: show a part of a picture in a rectangle of a window.
 * drw_x and drw_y are screen coordinates, clipBoxes too.
 */
static int
videoPutImage(KdScreenInfo *screen, DrawablePtr pDraw, short src_x,
              short src_y, short drw_x, short drw_y, short src_w,
              short src_h, short drw_w, short drw_h, int id,
              unsigned char *buf, short width, short height, Bool sync,
              RegionPtr clipBoxes, void *data)
{
    ScreenPtr pScreen = pDraw->pScreen;
    pixman_format_code_t format;
    pixman_image_t *src, *dst;
    pixman_transform_t transform;
    RegionPtr clip;
    BoxRec box;
    GCPtr gc;
    uint32_t *bits;
    int w, h, stride;

    if (width <= 0 || height <= 0 || src_w <= 0 || src_h <= 0 ||
        drw_w <= 0 || drw_h <= 0)
        return Success;
    if (width > VIDEO_MAX_WIDTH || height > VIDEO_MAX_HEIGHT)
        return BadValue;

    switch (pDraw->depth) {
    case 24:
        format = PIXMAN_x8r8g8b8;
        break;
    case 16:
        format = PIXMAN_r5g6b5;
        break;
    case 15:
        format = PIXMAN_x1r5g5b5;
        break;
    default:
        return BadMatch;
    }
    if (pDraw->bitsPerPixel != (int) PIXMAN_FORMAT_BPP(format))
        return BadMatch;

    /* the part of the rectangle that shows */
    box = *RegionExtents(clipBoxes);
    if (box.x1 < drw_x)
        box.x1 = drw_x;
    if (box.y1 < drw_y)
        box.y1 = drw_y;
    if (box.x2 > drw_x + drw_w)
        box.x2 = drw_x + drw_w;
    if (box.y2 > drw_y + drw_h)
        box.y2 = drw_y + drw_h;
    w = box.x2 - box.x1;
    h = box.y2 - box.y1;
    if (w <= 0 || h <= 0)
        return Success;

    if ((size_t) width * height > rgbSize) {
        uint32_t *mem = realloc(rgb, (size_t) width * height *
                                sizeof(uint32_t));

        if (!mem)
            return BadAlloc;
        rgb = mem;
        rgbSize = (size_t) width * height;
    }
    videoToRgb(id, buf, width, height, rgb);

    /* pixman gives the picture the new size, in the pixel format of the
       window. Each line has a multiple of 4 bytes, as PutImage wants. */
    stride = PixmapBytePad(w, pDraw->depth);
    bits = calloc(h, stride);
    if (!bits)
        return BadAlloc;
    src = pixman_image_create_bits(PIXMAN_x8r8g8b8, width, height, rgb,
                                   width * 4);
    dst = pixman_image_create_bits(format, w, h, bits, stride);
    if (!src || !dst) {
        if (src)
            pixman_image_unref(src);
        if (dst)
            pixman_image_unref(dst);
        free(bits);
        return BadAlloc;
    }
    /* from a pixel of the rectangle to a pixel of the picture. A place
       outside the picture gets the colour of the nearest edge. */
    pixman_transform_init_scale(&transform,
                                pixman_double_to_fixed((double) src_w / drw_w),
                                pixman_double_to_fixed((double) src_h / drw_h));
    pixman_transform_translate(&transform, NULL, pixman_int_to_fixed(src_x),
                               pixman_int_to_fixed(src_y));
    pixman_image_set_transform(src, &transform);
    pixman_image_set_filter(src, PIXMAN_FILTER_BILINEAR, NULL, 0);
    pixman_image_set_repeat(src, PIXMAN_REPEAT_PAD);
    pixman_image_composite32(PIXMAN_OP_SRC, src, NULL, dst,
                             box.x1 - drw_x, box.y1 - drw_y, 0, 0, 0, 0,
                             w, h);
    pixman_image_unref(src);
    pixman_image_unref(dst);

    /* draw as a program does: the damage record, the layers and the
       redirection of windows then work */
    gc = GetScratchGC(pDraw->depth, pScreen);
    clip = gc ? RegionCreate(NULL, 0) : NULL;
    if (!gc || !clip || !RegionCopy(clip, clipBoxes)) {
        if (clip)
            RegionDestroy(clip);
        if (gc)
            FreeScratchGC(gc);
        free(bits);
        return BadAlloc;
    }
    /* the clip of a graphics context starts at the corner of the window */
    RegionTranslate(clip, -pDraw->x, -pDraw->y);
    (*gc->funcs->ChangeClip) (gc, CT_REGION, clip, 0);
    ValidateGC(pDraw, gc);
    (*gc->ops->PutImage) (pDraw, gc, pDraw->depth, box.x1 - pDraw->x,
                          box.y1 - pDraw->y, w, h, 0, ZPixmap,
                          (char *) bits);
    FreeScratchGC(gc);
    free(bits);
    return Success;
}

static void
videoStop(KdScreenInfo *screen, void *data, Bool exit)
{
    /* the picture is in the window: there is nothing to stop */
}

/* There are no attributes (brightness and so on). */
static int
videoSetPortAttribute(KdScreenInfo *screen, Atom attribute, int value,
                      void *data)
{
    return BadMatch;
}

static int
videoGetPortAttribute(KdScreenInfo *screen, Atom attribute, int *value,
                      void *data)
{
    return BadMatch;
}

/* Each size is possible. */
static void
videoQueryBestSize(KdScreenInfo *screen, Bool motion, short vid_w,
                   short vid_h, short drw_w, short drw_h, unsigned int *p_w,
                   unsigned int *p_h, void *data)
{
    *p_w = drw_w;
    *p_h = drw_h;
}

Bool
sdlVideoInit(ScreenPtr pScreen)
{
    Bool found = FALSE;
    int i;

    /* no window of this screen can have a picture: no adaptor */
    for (i = 0; i < pScreen->numVisuals; i++) {
        VisualPtr v = &pScreen->visuals[i];

        if (v->class == TrueColor && v->nplanes >= 15)
            found = TRUE;
    }
    if (!found)
        return TRUE;

    memset(&videoAdaptor, 0, sizeof(videoAdaptor));
    videoAdaptor.type = XvWindowMask | XvInputMask | XvImageMask;
    videoAdaptor.name = "Xsdl video";
    videoAdaptor.nEncodings = 1;
    videoAdaptor.pEncodings = videoEncodings;
    videoAdaptor.nFormats = sizeof(videoFormats) / sizeof(videoFormats[0]);
    videoAdaptor.pFormats = videoFormats;
    videoAdaptor.nPorts = VIDEO_PORTS;
    videoAdaptor.pPortPrivates = videoPorts;
    videoAdaptor.nImages = sizeof(videoImages) / sizeof(videoImages[0]);
    videoAdaptor.pImages = videoImages;
    videoAdaptor.StopVideo = videoStop;
    videoAdaptor.SetPortAttribute = videoSetPortAttribute;
    videoAdaptor.GetPortAttribute = videoGetPortAttribute;
    videoAdaptor.QueryBestSize = videoQueryBestSize;
    videoAdaptor.PutImage = videoPutImage;
    videoAdaptor.QueryImageAttributes = videoQueryImageAttributes;

    return KdXVScreenInit(pScreen, &videoAdaptor, 1);
}
