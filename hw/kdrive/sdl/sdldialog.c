/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl - the connection dialog.
 *
 * Xsdl shows this window when it starts with no arguments (a double click
 * on the program), or with -dialog. The user gives the computer to connect
 * to and the properties of the screen. The dialog makes the same arguments
 * that the user can type on a command line.
 *
 * SDL has no widgets, so the few that the dialog needs are here: text
 * field, choice, check box and button. The text is in a font of this
 * computer (sdltext.c), or in the 8x8 font of SDL if there is none. The
 * places of the widgets come from the widths of the texts, so the dialog
 * fits each font.
 * This file uses no X server headers.
 */
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdlhost.h"
#include "sdltext.h"

/* the dialog is drawn on a canvas of this height; SDL makes it larger.
   The width comes from the texts: see buildWidgets() */
#define CANVAS_H   336
#define WINDOW_SCALE 2
#define ROW_H      20
#define LABEL_X    12
#define MAX_WIDGETS 48
#define MAX_ARGS   24

enum { MODE_QUERY, MODE_INDIRECT, MODE_BROADCAST, MODE_LISTEN, MODE_COUNT };

typedef struct {
    int mode;
    char host[128];
    char port[8];
    char display[8];
    char width[8], height[8];
    int depth;
    bool fullscreen;
    bool resizeable;            /* -resizeable */
    bool anyClient;
    bool loginAgain;            /* false: -once */
    char layout[32];
} Settings;

typedef enum { W_TEXT, W_CHOICE, W_CHECK, W_BUTTON } WidgetType;

typedef struct {
    WidgetType type;
    SDL_FRect rect;
    const char *label;
    char *text;                 /* W_TEXT */
    size_t textSize;
    bool digits;                /* W_TEXT: only 0-9 */
    int *choice;                /* W_CHOICE: the variable */
    int value;                  /* W_CHOICE: the value of this one */
    bool *check;                /* W_CHECK */
    int action;                 /* W_BUTTON */
    bool disabled;
} Widget;

enum { ACT_NONE, ACT_CONNECT, ACT_QUIT, ACT_SIZE };

static const struct {
    const char *label;
    const char *w, *h;
} sizes[] = {
    { "640x480", "640", "480" },     { "800x600", "800", "600" },
    { "1024x768", "1024", "768" },   { "1152x900", "1152", "900" },
    { "1280x1024", "1280", "1024" }, { "1600x1200", "1600", "1200" },
    { "1920x1080", "1920", "1080" },
};

static const int depths[] = { 1, 8, 16, 24 };

static const char *const depthNames[] = {
    "black and white", "256 colours", "65536 colours", "true colour"
};

static struct {
    SDL_Window *window;
    SDL_Renderer *renderer;
    Settings s;
    Widget widgets[MAX_WIDGETS];
    int nWidgets;
    int focus;
    char error[96];
    /* the layout: from buildWidgets() */
    int canvasW;
    float fieldX;               /* the fields start here */
    float displayLabelX, autoX; /* texts in the row of the port */
    float timesX, pixelsX;      /* texts in the row of the screen size */
    float depthTextX, layoutHintX;
    char *argStore[MAX_ARGS];
    int nArgs;
} dlg;

/* ---- settings ---- */

static void
settingsDefault(Settings *s)
{
    memset(s, 0, sizeof(*s));
    s->mode = MODE_QUERY;
    SDL_strlcpy(s->port, "177", sizeof(s->port));
    SDL_strlcpy(s->width, "1280", sizeof(s->width));
    SDL_strlcpy(s->height, "1024", sizeof(s->height));
    s->depth = 8;
    s->anyClient = true;
    s->loginAgain = true;
}

static char *
settingsPath(void)
{
    char *dir = SDL_GetPrefPath("xsdl", "Xsdl");
    char *path = NULL;

    if (dir) {
        SDL_asprintf(&path, "%sdialog.conf", dir);
        SDL_free(dir);
    }
    return path;
}

/** Keep only characters that are safe in an argument and in the file. */
static void
copyClean(char *dst, size_t size, const char *src, bool digits)
{
    size_t n = 0;

    for (; *src && n + 1 < size; src++) {
        unsigned char c = (unsigned char) *src;

        if (digits ? (c >= '0' && c <= '9') : (c > 0x20 && c < 0x7f))
            dst[n++] = (char) c;
    }
    dst[n] = 0;
}

static void
settingsLoad(Settings *s)
{
    char *path = settingsPath();
    char line[256];
    FILE *f;

    if (!path)
        return;
    f = fopen(path, "r");
    SDL_free(path);
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        char *val;

        if (!eq)
            continue;
        *eq = 0;
        val = eq + 1;
        val[strcspn(val, "\r\n")] = 0;
        if (!strcmp(line, "mode"))
            s->mode = SDL_clamp(atoi(val), 0, MODE_COUNT - 1);
        else if (!strcmp(line, "host"))
            copyClean(s->host, sizeof(s->host), val, false);
        else if (!strcmp(line, "port"))
            copyClean(s->port, sizeof(s->port), val, true);
        else if (!strcmp(line, "display"))
            copyClean(s->display, sizeof(s->display), val, true);
        else if (!strcmp(line, "width"))
            copyClean(s->width, sizeof(s->width), val, true);
        else if (!strcmp(line, "height"))
            copyClean(s->height, sizeof(s->height), val, true);
        else if (!strcmp(line, "depth"))
            s->depth = atoi(val);
        else if (!strcmp(line, "fullscreen"))
            s->fullscreen = atoi(val) != 0;
        else if (!strcmp(line, "resizeable"))
            s->resizeable = atoi(val) != 0;
        else if (!strcmp(line, "any_client"))
            s->anyClient = atoi(val) != 0;
        else if (!strcmp(line, "login_again"))
            s->loginAgain = atoi(val) != 0;
        else if (!strcmp(line, "layout"))
            copyClean(s->layout, sizeof(s->layout), val, false);
    }
    fclose(f);
    if (s->depth != 1 && s->depth != 8 && s->depth != 16 && s->depth != 24)
        s->depth = 8;
}

static void
settingsSave(const Settings *s)
{
    char *path = settingsPath();
    FILE *f;

    if (!path)
        return;
    f = fopen(path, "w");
    SDL_free(path);
    if (!f)
        return;
    fprintf(f, "mode=%d\nhost=%s\nport=%s\ndisplay=%s\nwidth=%s\nheight=%s\n"
            "depth=%d\nfullscreen=%d\nany_client=%d\nlogin_again=%d\n"
            "layout=%s\nresizeable=%d\n",
            s->mode, s->host, s->port, s->display, s->width, s->height,
            s->depth, s->fullscreen, s->anyClient, s->loginAgain, s->layout,
            s->resizeable);
    fclose(f);
}

/* ---- widgets ---- */

static Widget *
addWidget(WidgetType type, float x, float y, float w, float h,
          const char *label)
{
    Widget *wd;

    if (dlg.nWidgets >= MAX_WIDGETS)
        return &dlg.widgets[MAX_WIDGETS - 1];
    wd = &dlg.widgets[dlg.nWidgets++];
    memset(wd, 0, sizeof(*wd));
    wd->type = type;
    wd->rect.x = x;
    wd->rect.y = y;
    wd->rect.w = w;
    wd->rect.h = h;
    wd->label = label;
    return wd;
}

static float
textW(const char *text)
{
    return sdlTextWidth(text, strlen(text));
}

/** @return the x of the right edge. The field has space for `chars` digits */
static float
addText(float x, float y, int chars, char *text, size_t size, bool digits)
{
    float w = (float) chars * textW("0") + 8;
    Widget *wd = addWidget(W_TEXT, x, y, w, 14, NULL);

    wd->text = text;
    wd->textSize = size;
    wd->digits = digits;
    return x + w;
}

/** @return the x for the next choice */
static float
addChoice(float x, float y, const char *label, int *var, int value)
{
    float w = textW(label) + 22;
    Widget *wd = addWidget(W_CHOICE, x, y, w, 14, label);

    wd->choice = var;
    wd->value = value;
    return x + w + 6;
}

/** @return the x of the right edge */
static float
addCheck(float x, float y, const char *label, bool *var)
{
    float w = textW(label) + 22;
    Widget *wd = addWidget(W_CHECK, x, y, w, 14, label);

    wd->check = var;
    return x + w;
}

#define BUTTON_PAD 12

/** @return the x for the next button */
static float
addButton(float x, float y, const char *label, int action, int value)
{
    float w = textW(label) + BUTTON_PAD;
    Widget *wd = addWidget(W_BUTTON, x, y, w, 16, label);

    wd->action = action;
    wd->value = value;
    return x + w + 4;
}

static const char *const modeLabels[MODE_COUNT] = {
    "Query", "Indirect", "Broadcast", "Listen"
};

static const char *const modeHelp[MODE_COUNT] = {
    "Ask one computer for its login screen (XDMCP query).",
    "Ask one computer for a list of computers (chooser).",
    "Ask all computers on the network; the first answer wins.",
    "No login screen. Programs use DISPLAY=<this pc>:N.",
};

static const char titleText[] = "Xsdl - connect to a computer";
static const char keysText[] = "Tab: next  Enter: connect";
static const char displayLabel[] = "Display number:";
static const char layoutHint[] = "layout: us, de, fr ...";

/* the labels in front of the fields, from the top */
static const char *const rowLabels[] = {
    "Connection:", "Computer:", "XDMCP port:", "Screen size:",
    "Colour depth:", "Keyboard:"
};

enum {
    ERR_NO_HOST, ERR_HOST_DASH, ERR_HOST_CHAR, ERR_PORT, ERR_SIZE,
    ERR_DISPLAY, ERR_LAYOUT
};

static const char *const errorTexts[] = {
    "Give the name or the address of the computer.",
    "The computer name cannot start with -.",
    "The computer name has a character that is not permitted.",
    "The XDMCP port must be 1 to 65535 (usually 177).",
    "The size must be 320x200 to 8192x8192.",
    "The display number must be 0 to 999.",
    "The keyboard layout is a name such as us, de or fr.",
};

/**
 * Put the widgets in their places. The x values come from the widths of
 * the texts, so they are correct for each font. The dialog is as wide as
 * its widest row.
 */
static void
buildWidgets(void)
{
    static char depthLabels[4][8];
    float x, y = 30, right = 0, connectW, quitW;
    Widget *host;
    size_t i;

    dlg.nWidgets = 0;

    /* the fields start after the longest label */
    x = 0;
    for (i = 0; i < SDL_arraysize(rowLabels); i++)
        x = SDL_max(x, textW(rowLabels[i]));
    dlg.fieldX = LABEL_X + SDL_ceilf(x) + 16;

    x = dlg.fieldX;
    for (i = 0; i < MODE_COUNT; i++) {
        x = addChoice(x, y, modeLabels[i], &dlg.s.mode, (int) i);
        right = SDL_max(right, LABEL_X + textW(modeHelp[i]));
    }
    right = SDL_max(right, x - 6);
    y += ROW_H + 14;

    /* the width comes at the end: this field goes to the right margin */
    host = &dlg.widgets[dlg.nWidgets];
    addText(dlg.fieldX, y, 1, dlg.s.host, sizeof(dlg.s.host), false);
    y += ROW_H;
    x = addText(dlg.fieldX, y, 5, dlg.s.port, sizeof(dlg.s.port), true);
    dlg.displayLabelX = x + 20;
    x = addText(dlg.displayLabelX + textW(displayLabel) + 8, y, 3,
                dlg.s.display, sizeof(dlg.s.display), true);
    dlg.autoX = x + 8;
    right = SDL_max(right, dlg.autoX + textW("(auto)"));
    y += ROW_H + 6;

    x = addText(dlg.fieldX, y, 5, dlg.s.width, sizeof(dlg.s.width), true);
    dlg.timesX = x + 6;
    x = addText(dlg.timesX + textW("x") + 6, y, 5, dlg.s.height,
                sizeof(dlg.s.height), true);
    dlg.pixelsX = x + 10;
    right = SDL_max(right, dlg.pixelsX + textW("pixels"));
    y += ROW_H;
    x = LABEL_X;
    for (i = 0; i < SDL_arraysize(sizes); i++) {
        /* two rows of buttons */
        if (i == 4) {
            x = LABEL_X;
            y += ROW_H;
        }
        x = addButton(x, y, sizes[i].label, ACT_SIZE, (int) i);
        right = SDL_max(right, x - 4);
    }
    y += ROW_H + 6;

    x = dlg.fieldX;
    for (i = 0; i < SDL_arraysize(depths); i++) {
        SDL_snprintf(depthLabels[i], sizeof(depthLabels[i]), "%d", depths[i]);
        x = addChoice(x, y, depthLabels[i], &dlg.s.depth, depths[i]);
    }
    dlg.depthTextX = x + 36;
    for (i = 0; i < SDL_arraysize(depthNames); i++)
        right = SDL_max(right, dlg.depthTextX + textW(depthNames[i]));
    y += ROW_H + 6;

    x = addText(dlg.fieldX, y, 12, dlg.s.layout, sizeof(dlg.s.layout), false);
    dlg.layoutHintX = x + 8;
    right = SDL_max(right, dlg.layoutHintX + textW(layoutHint));
    y += ROW_H + 2;
    x = addCheck(LABEL_X, y, "Full screen", &dlg.s.fullscreen);
    x = addCheck(x + 20, y, "Login again after logout", &dlg.s.loginAgain);
    right = SDL_max(right, x);
    y += ROW_H;
    x = addCheck(LABEL_X, y, "Let all computers connect (no access control)",
                 &dlg.s.anyClient);
    right = SDL_max(right, x);
    y += ROW_H;
    x = addCheck(LABEL_X, y, "The screen gets the size of the window (resize)",
                 &dlg.s.resizeable);
    right = SDL_max(right, x);

    /* the lines of text that are not in a row of widgets */
    right = SDL_max(right, LABEL_X + textW(titleText));
    for (i = 0; i < SDL_arraysize(errorTexts); i++)
        right = SDL_max(right, LABEL_X + textW(errorTexts[i]));
    /* the last line: the keys on the left, the two buttons on the right */
    connectW = textW("Connect") + BUTTON_PAD;
    quitW = textW("Quit") + BUTTON_PAD;
    right = SDL_max(right, LABEL_X + textW(keysText) + 16 + connectW + 22 +
                    quitW + 26);

    right = SDL_ceilf(right);
    dlg.canvasW = (int) right + 10;
    host->rect.w = (float) dlg.canvasW - LABEL_X - dlg.fieldX;

    x = (float) dlg.canvasW - 36 - quitW;
    addButton(x - 22 - connectW, CANVAS_H - 26, "Connect", ACT_CONNECT, 0);
    addButton(x, CANVAS_H - 26, "Quit", ACT_QUIT, 0);
}

/** Set which widgets the user can use in the mode that is selected. */
static void
updateEnabled(void)
{
    int i;

    for (i = 0; i < dlg.nWidgets; i++) {
        Widget *wd = &dlg.widgets[i];

        wd->disabled = false;
        if (wd->text == dlg.s.host)
            wd->disabled = dlg.s.mode != MODE_QUERY &&
                dlg.s.mode != MODE_INDIRECT;
        if (wd->text == dlg.s.port || wd->check == &dlg.s.loginAgain)
            wd->disabled = dlg.s.mode == MODE_LISTEN;
    }
}

static void
focusMove(int step)
{
    int i, f = dlg.focus;

    for (i = 0; i < dlg.nWidgets; i++) {
        f = (f + step + dlg.nWidgets) % dlg.nWidgets;
        if (!dlg.widgets[f].disabled) {
            dlg.focus = f;
            return;
        }
    }
}

/* ---- from the settings to arguments ---- */

static void argAdd(SDL_PRINTF_FORMAT_STRING const char *fmt, ...)
    SDL_PRINTF_VARARG_FUNC(1);

static void
argAdd(const char *fmt, ...)
{
    va_list ap;
    char *text = NULL;

    va_start(ap, fmt);
    SDL_vasprintf(&text, fmt, ap);
    va_end(ap);
    if (text && dlg.nArgs < MAX_ARGS)
        dlg.argStore[dlg.nArgs++] = text;
    else
        SDL_free(text);
}

/** Put the text of an error in dlg.error. */
static bool
fail(int error)
{
    SDL_strlcpy(dlg.error, errorTexts[error], sizeof(dlg.error));
    return false;
}

/** Check the settings. On an error, put the text in dlg.error. */
static bool
validate(void)
{
    const Settings *s = &dlg.s;
    int w = atoi(s->width), h = atoi(s->height), port = atoi(s->port);
    const char *p;

    dlg.error[0] = 0;
    if (s->mode == MODE_QUERY || s->mode == MODE_INDIRECT) {
        if (!s->host[0])
            return fail(ERR_NO_HOST);
        /* the host becomes an argument: it must not look like an option */
        if (s->host[0] == '-')
            return fail(ERR_HOST_DASH);
        for (p = s->host; *p; p++)
            if (!SDL_isalnum((unsigned char) *p) && !strchr(".-_:[]%", *p))
                return fail(ERR_HOST_CHAR);
    }
    if (s->mode != MODE_LISTEN && (port < 1 || port > 65535))
        return fail(ERR_PORT);
    if (w < 320 || w > 8192 || h < 200 || h > 8192)
        return fail(ERR_SIZE);
    if (s->display[0] && atoi(s->display) > 999)
        return fail(ERR_DISPLAY);
    for (p = s->layout; *p; p++)
        if (!SDL_isalnum((unsigned char) *p) && !strchr("_-(),", *p))
            return fail(ERR_LAYOUT);
    return true;
}

static void
makeArgs(void)
{
    const Settings *s = &dlg.s;

    dlg.nArgs = 0;
    if (s->display[0])
        argAdd(":%d", atoi(s->display));
    argAdd("-geometry");
    argAdd("%dx%dx%d", atoi(s->width), atoi(s->height), s->depth);
    if (s->fullscreen)
        argAdd("-fullscreen");
    if (s->resizeable)
        argAdd("-resizeable");
    if (s->anyClient)
        argAdd("-ac");
    if (s->layout[0]) {
        argAdd("-xkb-layout");
        argAdd("%s", s->layout);
    }
    if (s->mode == MODE_LISTEN)
        return;
    if (!s->loginAgain)
        argAdd("-once");
    /* the X server reads the port when it reads the host: port first */
    if (atoi(s->port) != 177) {
        argAdd("-port");
        argAdd("%d", atoi(s->port));
    }
    if (s->mode == MODE_BROADCAST) {
        argAdd("-broadcast");
    }
    else {
        argAdd(s->mode == MODE_QUERY ? "-query" : "-indirect");
        argAdd("%s", s->host);
    }
}

/* ---- drawing ---- */

static void
setColor(Uint8 r, Uint8 g, Uint8 b)
{
    SDL_SetRenderDrawColor(dlg.renderer, r, g, b, 255);
}

/** y is the top of the capital letters. */
static void
drawText(float x, float y, const char *text)
{
    sdlTextDraw(dlg.renderer, x, y, text);
}

static void
drawWidget(const Widget *wd, bool focus)
{
    SDL_FRect r = wd->rect, box;
    bool on;

    switch (wd->type) {
    case W_TEXT:
        setColor(wd->disabled ? 200 : 255, wd->disabled ? 200 : 255,
                 wd->disabled ? 200 : 255);
        SDL_RenderFillRect(dlg.renderer, &r);
        setColor(focus ? 0 : 110, focus ? 90 : 110, focus ? 200 : 110);
        SDL_RenderRect(dlg.renderer, &r);
        if (focus) {
            SDL_FRect in = { r.x + 1, r.y + 1, r.w - 2, r.h - 2 };

            SDL_RenderRect(dlg.renderer, &in);
        }
        setColor(wd->disabled ? 130 : 0, wd->disabled ? 130 : 0,
                 wd->disabled ? 130 : 0);
        {
            /* show the end of a text that is too long for the field;
               the caret needs space too */
            const char *shown = wd->text;

            while (*shown && textW(shown) > r.w - 10)
                shown++;
            drawText(r.x + 4, r.y + 3, shown);
            if (focus && (SDL_GetTicks() / 500) % 2 == 0) {
                SDL_FRect caret = { r.x + 4 + textW(shown), r.y + 2, 1, 10 };

                SDL_RenderFillRect(dlg.renderer, &caret);
            }
        }
        break;

    case W_CHOICE:
    case W_CHECK:
        on = wd->type == W_CHOICE ? *wd->choice == wd->value : *wd->check;
        box.x = r.x + 2;
        box.y = r.y + 2;
        box.w = box.h = 10;
        setColor(wd->disabled ? 200 : 255, wd->disabled ? 200 : 255,
                 wd->disabled ? 200 : 255);
        SDL_RenderFillRect(dlg.renderer, &box);
        setColor(90, 90, 90);
        SDL_RenderRect(dlg.renderer, &box);
        if (on) {
            SDL_FRect dot = { box.x + 3, box.y + 3, 4, 4 };

            setColor(0, 90, 200);
            SDL_RenderFillRect(dlg.renderer, &dot);
        }
        setColor(wd->disabled ? 130 : 0, wd->disabled ? 130 : 0,
                 wd->disabled ? 130 : 0);
        drawText(r.x + 17, r.y + 3, wd->label);
        if (focus) {
            setColor(0, 90, 200);
            SDL_RenderRect(dlg.renderer, &r);
        }
        break;

    case W_BUTTON:
        setColor(wd->action == ACT_CONNECT ? 0 : 225,
                 wd->action == ACT_CONNECT ? 90 : 225,
                 wd->action == ACT_CONNECT ? 200 : 225);
        SDL_RenderFillRect(dlg.renderer, &r);
        setColor(focus ? 0 : 110, focus ? 0 : 110, focus ? 0 : 110);
        SDL_RenderRect(dlg.renderer, &r);
        if (focus) {
            SDL_FRect in = { r.x + 1, r.y + 1, r.w - 2, r.h - 2 };

            SDL_RenderRect(dlg.renderer, &in);
        }
        setColor(wd->action == ACT_CONNECT ? 255 : 0,
                 wd->action == ACT_CONNECT ? 255 : 0,
                 wd->action == ACT_CONNECT ? 255 : 0);
        drawText(r.x + 6, r.y + 4, wd->label);
        break;
    }
}

static void
drawFrame(void)
{
    float y = 30;
    size_t d;
    int i;

    sdlTextPrepare(dlg.renderer, dlg.canvasW, CANVAS_H);

    setColor(236, 236, 232);
    SDL_RenderClear(dlg.renderer);

    setColor(0, 0, 0);
    drawText(LABEL_X, 10, titleText);
    setColor(150, 150, 150);
    SDL_RenderLine(dlg.renderer, LABEL_X, 22,
                   (float) dlg.canvasW - LABEL_X, 22);

    setColor(0, 0, 0);
    drawText(LABEL_X, y + 3, rowLabels[0]);
    setColor(90, 90, 90);
    drawText(LABEL_X, y + ROW_H, modeHelp[dlg.s.mode]);
    y += ROW_H + 14;
    setColor(0, 0, 0);
    drawText(LABEL_X, y + 3, rowLabels[1]);
    y += ROW_H;
    drawText(LABEL_X, y + 3, rowLabels[2]);
    drawText(dlg.displayLabelX, y + 3, displayLabel);
    setColor(90, 90, 90);
    drawText(dlg.autoX, y + 3, "(auto)");
    y += ROW_H + 6;
    setColor(0, 0, 0);
    drawText(LABEL_X, y + 3, rowLabels[3]);
    drawText(dlg.timesX, y + 3, "x");
    drawText(dlg.pixelsX, y + 3, "pixels");
    y += ROW_H * 3 + 6;
    drawText(LABEL_X, y + 3, rowLabels[4]);
    for (d = 0; d < SDL_arraysize(depths); d++)
        if (depths[d] == dlg.s.depth)
            drawText(dlg.depthTextX, y + 3, depthNames[d]);
    y += ROW_H + 6;
    drawText(LABEL_X, y + 3, rowLabels[5]);
    setColor(90, 90, 90);
    drawText(dlg.layoutHintX, y + 3, layoutHint);

    for (i = 0; i < dlg.nWidgets; i++)
        drawWidget(&dlg.widgets[i], i == dlg.focus);

    if (dlg.error[0]) {
        setColor(190, 0, 0);
        drawText(LABEL_X, CANVAS_H - 40, dlg.error);
    }
    setColor(90, 90, 90);
    drawText(LABEL_X, CANVAS_H - 22, keysText);

}

static void
draw(void)
{
    drawFrame();
    SDL_RenderPresent(dlg.renderer);
}

/* ---- events ---- */

/** Do what a widget does. Returns the action of a button. */
static int
activate(Widget *wd)
{
    if (wd->disabled)
        return ACT_NONE;
    switch (wd->type) {
    case W_CHOICE:
        *wd->choice = wd->value;
        break;
    case W_CHECK:
        *wd->check = !*wd->check;
        break;
    case W_BUTTON:
        if (wd->action == ACT_SIZE) {
            SDL_strlcpy(dlg.s.width, sizes[wd->value].w, sizeof(dlg.s.width));
            SDL_strlcpy(dlg.s.height, sizes[wd->value].h,
                        sizeof(dlg.s.height));
            return ACT_NONE;
        }
        return wd->action;
    case W_TEXT:
        break;
    }
    return ACT_NONE;
}

static void
textAppend(Widget *wd, const char *text)
{
    size_t len = strlen(wd->text);

    if (wd->type != W_TEXT || wd->disabled)
        return;
    copyClean(wd->text + len, wd->textSize - len, text, wd->digits);
}

/** Handle one event. Returns the action of a button, if one was used. */
static int
handleEvent(SDL_Event *ev)
{
    Widget *focus = &dlg.widgets[dlg.focus];
    int i;

    SDL_ConvertEventToRenderCoordinates(dlg.renderer, ev);

    switch (ev->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        return ACT_QUIT;

    case SDL_EVENT_TEXT_INPUT:
        textAppend(focus, ev->text.text);
        dlg.error[0] = 0;
        break;

    case SDL_EVENT_KEY_DOWN:
        switch (ev->key.key) {
        case SDLK_ESCAPE:
            return ACT_QUIT;
        case SDLK_TAB:
            focusMove((ev->key.mod & SDL_KMOD_SHIFT) ? -1 : 1);
            break;
        case SDLK_DOWN:
            focusMove(1);
            break;
        case SDLK_UP:
            focusMove(-1);
            break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            /* Enter on Quit is Quit; in all other places it is Connect */
            if (focus->type == W_BUTTON && focus->action != ACT_SIZE)
                return focus->action;
            if (focus->type == W_BUTTON)
                return activate(focus);
            return ACT_CONNECT;
        case SDLK_SPACE:
            if (focus->type != W_TEXT)
                return activate(focus);
            break;
        case SDLK_BACKSPACE:
            if (focus->type == W_TEXT && !focus->disabled) {
                size_t len = strlen(focus->text);

                if (len > 0)
                    focus->text[len - 1] = 0;
            }
            break;
        case SDLK_V:
            if ((ev->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) &&
                focus->type == W_TEXT && SDL_HasClipboardText()) {
                char *clip = SDL_GetClipboardText();

                if (clip) {
                    textAppend(focus, clip);
                    SDL_free(clip);
                }
            }
            break;
        case SDLK_U:
            /* Ctrl+U: empty the field */
            if ((ev->key.mod & SDL_KMOD_CTRL) && focus->type == W_TEXT &&
                !focus->disabled)
                focus->text[0] = 0;
            break;
        default:
            break;
        }
        break;

    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (ev->button.button != SDL_BUTTON_LEFT)
            break;
        for (i = 0; i < dlg.nWidgets; i++) {
            const SDL_FRect *r = &dlg.widgets[i].rect;

            if (ev->button.x >= r->x && ev->button.x < r->x + r->w &&
                ev->button.y >= r->y && ev->button.y < r->y + r->h &&
                !dlg.widgets[i].disabled) {
                dlg.focus = i;
                return activate(&dlg.widgets[i]);
            }
        }
        break;

    default:
        break;
    }
    return ACT_NONE;
}

/**
 * For tests: do the keys of XSDL_DIALOG_TEST, then write the picture.
 * The value is a list with ';' between the items: text to type, or one of
 * <tab> <space> <enter> <esc> <bs> <shot=FILE.bmp>.
 */
static int
runTestScript(const char *script)
{
    char *copy = SDL_strdup(script), *item, *save = NULL;
    int action = ACT_NONE;

    for (item = SDL_strtok_r(copy, ";", &save); item && action == ACT_NONE;
         item = SDL_strtok_r(NULL, ";", &save)) {
        SDL_Event ev;

        SDL_zero(ev);
        updateEnabled();
        if (!strncmp(item, "<shot=", 6)) {
            SDL_Surface *shot;

            item[strlen(item) - 1] = 0;
            /* read before the present: after it the picture can be gone */
            drawFrame();
            shot = SDL_RenderReadPixels(dlg.renderer, NULL);
            if (shot) {
                SDL_SaveBMP(shot, item + 6);
                SDL_DestroySurface(shot);
            }
            continue;
        }
        if (item[0] == '<') {
            ev.type = SDL_EVENT_KEY_DOWN;
            ev.key.key = !strcmp(item, "<tab>") ? SDLK_TAB :
                !strcmp(item, "<space>") ? SDLK_SPACE :
                !strcmp(item, "<enter>") ? SDLK_RETURN :
                !strcmp(item, "<bs>") ? SDLK_BACKSPACE :
                !strcmp(item, "<clear>") ? SDLK_U : SDLK_ESCAPE;
            if (ev.key.key == SDLK_U)
                ev.key.mod = SDL_KMOD_CTRL;
        }
        else {
            ev.type = SDL_EVENT_TEXT_INPUT;
            ev.text.text = item;
        }
        action = handleEvent(&ev);
        if (action == ACT_CONNECT && !validate()) {
            sdlHostLog("Xsdl: dialog: %s\n", dlg.error);
            action = ACT_NONE;
        }
    }
    SDL_free(copy);
    return action == ACT_NONE ? ACT_QUIT : action;
}

bool
sdlDialogRun(char ***args, int *nargs)
{
    const char *test = SDL_getenv("XSDL_DIALOG_TEST");
    int action = ACT_NONE;

    *args = NULL;
    *nargs = 0;

    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        sdlHostLog("Xsdl: SDL_Init: %s\n", SDL_GetError());
        return false;
    }
    /* the font gives the widths of the texts, they give the layout, and
       the layout gives the size of the window */
    sdlTextOpen();
    settingsDefault(&dlg.s);
    if (!test)
        settingsLoad(&dlg.s);
    buildWidgets();
    updateEnabled();

    /* all pixels of a screen with a high density: the text is sharp */
    if (!SDL_CreateWindowAndRenderer("Xsdl", dlg.canvasW * WINDOW_SCALE,
                                     CANVAS_H * WINDOW_SCALE,
                                     SDL_WINDOW_HIGH_PIXEL_DENSITY,
                                     &dlg.window, &dlg.renderer)) {
        sdlHostLog("Xsdl: cannot open the dialog: %s\n", SDL_GetError());
        sdlTextClose();
        SDL_Quit();
        return false;
    }
    SDL_SetRenderLogicalPresentation(dlg.renderer, dlg.canvasW, CANVAS_H,
                                     SDL_LOGICAL_PRESENTATION_LETTERBOX);
    SDL_SetRenderVSync(dlg.renderer, 1);
    SDL_StartTextInput(dlg.window);
    /* start in the field that the user fills in first */
    dlg.focus = MODE_COUNT;
    if (dlg.widgets[dlg.focus].disabled)
        dlg.focus = 0;

    if (test)
        action = runTestScript(test);

    while (action == ACT_NONE) {
        SDL_Event ev;

        /* the caret blinks: do not wait longer than that */
        if (SDL_WaitEventTimeout(&ev, 250)) {
            do {
                int a = handleEvent(&ev);

                if (a != ACT_NONE)
                    action = a;
            } while (SDL_PollEvent(&ev));
        }
        updateEnabled();
        if (dlg.widgets[dlg.focus].disabled)
            focusMove(1);
        if (action == ACT_CONNECT && !validate())
            action = ACT_NONE;
        draw();
    }

    if (action == ACT_CONNECT) {
        makeArgs();
        if (!test)
            settingsSave(&dlg.s);
        *args = dlg.argStore;
        *nargs = dlg.nArgs;
    }

    SDL_StopTextInput(dlg.window);
    sdlTextClose();
    SDL_DestroyRenderer(dlg.renderer);
    SDL_DestroyWindow(dlg.window);
    dlg.renderer = NULL;
    dlg.window = NULL;
    /* the X server starts SDL again with its own options */
    SDL_Quit();
    return action == ACT_CONNECT;
}
