/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - windows: the layout of the screen, the pointer, session
 * information, and events when a window opens or closes.
 *
 * The X server has the window tree, so the rectangles are exact.
 */
#include "mcpint.h"

#include <X11/Xatom.h>

#include "dix/dix_priv.h"
#include "os/auth.h"

#include "inputstr.h"
#include "mipointer.h"
#include "propertyst.h"
#include "scrnintstr.h"
#include "windowstr.h"

#define MAX_LAYOUT_LINES 300
#define MAX_FREE_AREAS   6
#define MIN_FREE_SIZE    48

static ScreenPtr layoutScreen;
static RealizeWindowProcPtr savedRealizeWindow;
static UnrealizeWindowProcPtr savedUnrealizeWindow;

/* ---- window properties ---- */

static PropertyPtr
findProperty(WindowPtr pWin, Atom name)
{
    PropertyPtr prop;

    if (name == None)
        return NULL;
    for (prop = wUserProps(pWin); prop; prop = prop->next)
        if (prop->propertyName == name)
            return prop;
    return NULL;
}

/** Copy a text property. Bytes that are not printable become '?'. */
static Bool
textProperty(WindowPtr pWin, Atom name, int skipStrings, char *buf,
             size_t size)
{
    PropertyPtr prop = findProperty(pWin, name);
    const char *data;
    size_t len, i, n = 0;

    if (!prop || prop->format != 8 || !prop->data || prop->size == 0)
        return FALSE;
    data = prop->data;
    len = prop->size;

    /* WM_CLASS is two strings: the instance name and the class name */
    while (skipStrings-- > 0) {
        const char *nul = memchr(data, 0, len);

        if (!nul)
            return FALSE;
        len -= (size_t) (nul + 1 - data);
        data = nul + 1;
    }
    for (i = 0; i < len && data[i] && n + 1 < size; i++) {
        unsigned char c = (unsigned char) data[i];

        buf[n++] = (c < 0x20 || c == 0x7f) ? '?' : (char) c;
    }
    buf[n] = 0;
    return n > 0;
}

/** Find the window with the title: `pWin`, or a window inside it (a window
 *  manager puts the window of the program inside a frame window). */
static WindowPtr
findNamedWindow(WindowPtr pWin, int depth)
{
    static Atom netWmName;
    WindowPtr child, found;

    if (!netWmName)
        netWmName = MakeAtom("_NET_WM_NAME", 12, FALSE);

    if (findProperty(pWin, XA_WM_NAME) || findProperty(pWin, netWmName) ||
        findProperty(pWin, XA_WM_CLASS))
        return pWin;
    if (depth <= 0)
        return NULL;
    for (child = pWin->firstChild; child; child = child->nextSib) {
        found = findNamedWindow(child, depth - 1);
        if (found)
            return found;
    }
    return NULL;
}

Bool
mcpWindowTitle(WindowPtr pWin, char *buf, size_t size)
{
    WindowPtr named = findNamedWindow(pWin, 3);
    Atom netWmName = MakeAtom("_NET_WM_NAME", 12, FALSE);

    buf[0] = 0;
    if (!named)
        return FALSE;
    return textProperty(named, netWmName, 0, buf, size) ||
        textProperty(named, XA_WM_NAME, 0, buf, size);
}

WindowPtr
mcpTopLevel(WindowPtr pWin)
{
    while (pWin && pWin->parent && pWin->parent->parent)
        pWin = pWin->parent;
    return pWin;
}

/** The rectangle of a window with its border, on the screen. */
static void
frameBox(WindowPtr pWin, BoxRec *box)
{
    int bw = wBorderWidth(pWin);

    box->x1 = pWin->drawable.x - bw;
    box->y1 = pWin->drawable.y - bw;
    box->x2 = pWin->drawable.x + pWin->drawable.width + bw;
    box->y2 = pWin->drawable.y + pWin->drawable.height + bw;
}

static long
regionArea(RegionPtr region)
{
    BoxPtr box = RegionRects(region);
    int n = RegionNumRects(region);
    long area = 0;

    while (n--) {
        area += (long) (box->x2 - box->x1) * (box->y2 - box->y1);
        box++;
    }
    return area;
}

/* ---- screen-layout ---- */

static void
describeWindow(McpCall *call, WindowPtr pWin, int number)
{
    WindowPtr named = findNamedWindow(pWin, 3);
    char title[128] = "", class[64] = "";
    BoxRec frame;
    long area, visible;

    frameBox(pWin, &frame);
    mcpWindowTitle(pWin, title, sizeof(title));
    if (named)
        textProperty(named, XA_WM_CLASS, 1, class, sizeof(class));

    mcpText(call, "%d. id 0x%lx", number, (unsigned long) pWin->drawable.id);
    if (title[0])
        mcpText(call, " \"%s\"", title);
    if (class[0])
        mcpText(call, " class %s", class);
    if (pWin->overrideRedirect)
        mcpText(call, " (popup: a menu or a tooltip)");
    mcpText(call, ": x=%d y=%d w=%d h=%d", frame.x1, frame.y1,
            frame.x2 - frame.x1, frame.y2 - frame.y1);

    /* the program draws in the inner window; the frame around it is the
       title bar and the border of the window manager */
    if (named && named != pWin)
        mcpText(call, "; content x=%d y=%d w=%d h=%d", named->drawable.x,
                named->drawable.y, named->drawable.width,
                named->drawable.height);

    area = (long) (frame.x2 - frame.x1) * (frame.y2 - frame.y1);
    visible = regionArea(&pWin->borderClip);
    if (visible >= area)
        mcpText(call, "; fully visible\n");
    else if (visible == 0)
        mcpText(call, "; hidden (off the screen or below other windows)\n");
    else
        mcpText(call, "; %ld%% visible\n", visible * 100 / max(area, 1));
}

static void
listChildren(McpCall *call, WindowPtr parent, int depth, int indent,
             int *lines)
{
    WindowPtr child;

    for (child = parent->firstChild; child; child = child->nextSib) {
        if (*lines >= MAX_LAYOUT_LINES)
            return;
        if (!child->mapped)
            continue;
        (*lines)++;
        mcpText(call, "%*sid 0x%lx: x=%d y=%d w=%d h=%d%s\n", indent, "",
                (unsigned long) child->drawable.id, child->drawable.x,
                child->drawable.y, child->drawable.width,
                child->drawable.height,
                child->drawable.class == InputOnly ? " (input only)" : "");
        if (depth > 1)
            listChildren(call, child, depth - 1, indent + 2, lines);
    }
}

/**
 * List the largest rectangles of a region.
 * Each box of the region is made taller as long as its full width stays
 * inside the region.
 */
static void
freeAreas(McpCall *call, RegionPtr region)
{
    BoxPtr boxes = RegionRects(region);
    int n = RegionNumRects(region), i, j, count = 0;
    BoxRec best[MAX_FREE_AREAS];

    for (i = 0; i < n; i++) {
        BoxRec r = boxes[i];
        Bool grown;
        long area;

        do {
            grown = FALSE;
            for (j = 0; j < n; j++) {
                BoxRec t = r;

                /* a box that touches above or below */
                if (boxes[j].y2 == r.y1)
                    t.y1 = boxes[j].y1;
                else if (boxes[j].y1 == r.y2)
                    t.y2 = boxes[j].y2;
                else
                    continue;
                if (RegionContainsRect(region, &t) == rgnIN) {
                    r = t;
                    grown = TRUE;
                }
            }
        } while (grown);

        if (r.x2 - r.x1 < MIN_FREE_SIZE || r.y2 - r.y1 < MIN_FREE_SIZE)
            continue;
        area = (long) (r.x2 - r.x1) * (r.y2 - r.y1);

        /* keep the largest ones, each one time */
        for (j = 0; j < count; j++)
            if (best[j].x1 == r.x1 && best[j].y1 == r.y1 &&
                best[j].x2 == r.x2 && best[j].y2 == r.y2)
                break;
        if (j < count)
            continue;
        for (j = count; j > 0; j--) {
            long other = (long) (best[j - 1].x2 - best[j - 1].x1) *
                (best[j - 1].y2 - best[j - 1].y1);

            if (other >= area)
                break;
            if (j < MAX_FREE_AREAS)
                best[j] = best[j - 1];
        }
        if (j < MAX_FREE_AREAS) {
            best[j] = r;
            if (count < MAX_FREE_AREAS)
                count++;
        }
    }

    if (count == 0) {
        mcpText(call, "Free areas (no window): none of %dx%d or larger.\n",
                MIN_FREE_SIZE, MIN_FREE_SIZE);
        return;
    }
    mcpText(call, "Free areas (no window), largest first, as "
            "[x, y, width, height]:");
    for (i = 0; i < count; i++)
        mcpText(call, " [%d, %d, %d, %d]", best[i].x1, best[i].y1,
                best[i].x2 - best[i].x1, best[i].y2 - best[i].y1);
    mcpText(call, "\n");
}

void
mcpLayoutTool(McpCall *call, const JVal *args)
{
    const char *idText = jsonStr(args, "window", NULL);
    int depth = max(1, min(jsonInt(args, "depth", 1), 8));
    WindowPtr root = layoutScreen ? layoutScreen->root : NULL;
    WindowPtr pWin;
    int number = 0, lines = 0;

    if (!root) {
        mcpFail(call, "The screen is not ready.\n");
        return;
    }

    if (idText) {
        unsigned long id = strtoul(idText, NULL, 0);
        BoxRec frame;

        if (dixLookupWindow(&pWin, (XID) id, serverClient,
                            DixGetAttrAccess) != Success) {
            mcpFail(call, "There is no window with the id %s. Use "
                    "screen-layout with no `window` for the list.\n", idText);
            return;
        }
        frameBox(pWin, &frame);
        mcpText(call, "Window 0x%lx: x=%d y=%d w=%d h=%d, %s. Windows "
                "inside it, top first (screen coordinates):\n", id, frame.x1,
                frame.y1, frame.x2 - frame.x1, frame.y2 - frame.y1,
                pWin->viewable ? "shown" : "not shown");
        listChildren(call, pWin, depth, 2, &lines);
        if (lines == 0)
            mcpText(call, "  none\n");
        return;
    }

    mcpText(call, "Screen %dx%d. Windows, top first. x, y, w, h include the "
            "frame of the window manager.\n", mcpScreenWidth(),
            mcpScreenHeight());
    for (pWin = root->firstChild; pWin; pWin = pWin->nextSib) {
        if (!pWin->mapped || pWin->drawable.class == InputOnly)
            continue;
        if (++lines > MAX_LAYOUT_LINES)
            break;
        describeWindow(call, pWin, ++number);
        if (depth > 1)
            listChildren(call, pWin, depth - 1, 4, &lines);
    }
    if (number == 0)
        mcpText(call, "No windows: the screen shows only the background.\n");

    /* the part of the root window that no window covers */
    freeAreas(call, &root->clipList);
}

/* ---- pointer-locate ---- */

/** The deepest shown window at a point. */
static WindowPtr
windowAt(WindowPtr parent, int x, int y)
{
    WindowPtr child;

    for (child = parent->firstChild; child; child = child->nextSib) {
        BoxRec box;

        if (!child->mapped)
            continue;
        frameBox(child, &box);
        if (x >= box.x1 && x < box.x2 && y >= box.y1 && y < box.y2)
            return windowAt(child, x, y);
    }
    return parent;
}

/**
 * Find the window that gets the keys.
 * Returns the top-level window, or NULL if no program gets them.
 */
static WindowPtr
focusWindow(Bool *underPointer)
{
    WindowPtr root = layoutScreen ? layoutScreen->root : NULL;
    DeviceIntPtr kbd = inputInfo.keyboard;
    WindowPtr win = (kbd && kbd->focus) ? kbd->focus->win : NoneWin;
    int x = 0, y = 0;

    *underPointer = FALSE;
    if (!root)
        return NULL;
    /* a program holds the keyboard (a login box does this): it gets all
       the keys, wherever the pointer is */
    if (kbd && kbd->deviceGrab.grab && kbd->deviceGrab.grab->window)
        return mcpTopLevel(kbd->deviceGrab.grab->window);
    if (win == NoneWin)
        return NULL;
    /* the usual mode with no window manager, and with twm: the keys go to
       the window that the pointer is in */
    if (win == PointerRootWin || win == FollowKeyboardWin || win == root) {
        *underPointer = TRUE;
        if (inputInfo.pointer)
            miPointerGetPosition(inputInfo.pointer, &x, &y);
        win = windowAt(root, x, y);
    }
    if (win == root)
        return NULL;
    return mcpTopLevel(win);
}

void
mcpFocusDescribe(JBuf *out)
{
    Bool underPointer;
    WindowPtr win = focusWindow(&underPointer);
    char title[128];

    if (win && win == layoutScreen->root) {
        jbPuts(out, "Keyboard focus: a program holds the keyboard (a login "
               "box or a menu does this). It gets all the keys.\n");
        return;
    }
    if (!win) {
        jbPrintf(out, "Keyboard focus: no window. %s\n", underPointer ?
                 "The keys go to the window that the pointer is in, and the "
                 "pointer is on the background: move the pointer into a "
                 "window, or click the window." :
                 "Click a window to give it the focus.");
        return;
    }
    mcpWindowTitle(win, title, sizeof(title));
    jbPrintf(out, "Keyboard focus: window id 0x%lx%s%s%s%s.\n",
             (unsigned long) win->drawable.id, title[0] ? " \"" : "", title,
             title[0] ? "\"" : "", underPointer ?
             " (the keys go to the window that the pointer is in)" : "");
}

void
mcpFocusNote(McpCall *call, const JVal *args)
{
    Bool underPointer;

    if (!focusWindow(&underPointer))
        mcpText(call, "NOTE: no window has the keyboard focus%s. Only the "
                "window manager can get these keys.\n", underPointer ?
                " (the pointer is on the background)" : "");
}

void
mcpFocusRequire(McpCall *call, const JVal *args)
{
    Bool underPointer;

    if (focusWindow(&underPointer))
        return;
    mcpFail(call, "Nothing was typed: no window has the keyboard focus, so "
            "the text goes nowhere. %s\n", underPointer ?
            "In this session the keys go to the window that the pointer is "
            "in, and the pointer is on the background. Move the pointer "
            "into the window (mouse-move or mouse-click), then type again." :
            "Click the window first, then type again.");
}

void
mcpPointerLocateTool(McpCall *call, const JVal *args)
{
    WindowPtr root = layoutScreen ? layoutScreen->root : NULL;
    int x = 0, y = 0;
    JBuf state;

    if (!root || !inputInfo.pointer) {
        mcpFail(call, "The pointer is not ready.\n");
        return;
    }
    miPointerGetPosition(inputInfo.pointer, &x, &y);
    mcpText(call, "The pointer is at x=%d y=%d.\n", x, y);

    {
        WindowPtr pWin = windowAt(root, x, y);
        WindowPtr top = mcpTopLevel(pWin);
        char title[128];

        if (pWin == root) {
            mcpText(call, "It is on the background (no window).\n");
        }
        else {
            BoxRec frame;

            frameBox(top, &frame);
            mcpWindowTitle(top, title, sizeof(title));
            mcpText(call, "It is in the window id 0x%lx%s%s%s at x=%d y=%d "
                    "w=%d h=%d", (unsigned long) top->drawable.id,
                    title[0] ? " \"" : "", title, title[0] ? "\"" : "",
                    frame.x1, frame.y1, frame.x2 - frame.x1,
                    frame.y2 - frame.y1);
            if (pWin != top)
                mcpText(call, ", in its inner window id 0x%lx at x=%d y=%d "
                        "w=%d h=%d", (unsigned long) pWin->drawable.id,
                        pWin->drawable.x, pWin->drawable.y,
                        pWin->drawable.width, pWin->drawable.height);
            mcpText(call, ".\n");
        }
    }

    jbInit(&state);
    mcpFocusDescribe(&state);
    mcpInputDescribe(&state);
    if (state.data)
        mcpText(call, "%s", state.data);
    jbFree(&state);
}

/* ---- session-info ---- */

void
mcpSessionInfoTool(McpCall *call, const JVal *args)
{
    int x = 0, y = 0, depth = mcpScreenDepth();

    if (inputInfo.pointer)
        miPointerGetPosition(inputInfo.pointer, &x, &y);

    mcpText(call, "Session: %s\n", mcpSessionOptions.name);
    mcpText(call, "X display: :%s\n", display);
    mcpText(call, "Screen: %dx%d pixels. x is 0 to %d, y is 0 to %d.\n",
            mcpScreenWidth(), mcpScreenHeight(), mcpScreenWidth() - 1,
            mcpScreenHeight() - 1);
    mcpText(call, "Colour depth: %d bits%s\n", depth,
            depth == 8 ? " (256 colours with a palette: colours can change "
            "when a program installs its palette)" :
            depth == 1 ? " (black and white)" : "");
    mcpText(call, "Mouse: absolute pointer (it goes exactly to the x and y "
            "that you give), 3 buttons and a wheel.\n");
    mcpText(call, "Pointer: x=%d y=%d\n", x, y);
    mcpText(call, "Keyboard layout: %s\n", mcpInputLayout());
    if (mcpSessionOptions.host)
        mcpText(call, "Remote computer: %s (XDMCP %s)\n",
                mcpSessionOptions.host, mcpSessionOptions.mode);
    else if (mcpSessionOptions.mode)
        mcpText(call, "Remote computer: found with XDMCP %s\n",
                mcpSessionOptions.mode);
    else
        mcpText(call, "Remote computer: none. The session waits for X "
                "clients: programs started with DISPLAY=<this computer>:%s "
                "show here.\n", display);
    mcpText(call, "Shown: %s\n", mcpSessionOptions.headless ?
            "no window (headless)" : "in a window on the computer that runs "
            "Xsdl; a person can use it at the same time");
    mcpText(call, "Access control: %s\n", defeatAccessControl ?
            "off (-ac). Each computer that can reach this display can show "
            "programs on it, and can read the screen and the keys" :
            "on. Only the remote computer of the session and programs with "
            "the key can connect");
    mcpText(call, "Recording: %s\n", mcpRecording() ? "on" : "off");
}

/* ---- events: a window opens or closes ---- */

static void
windowEvent(WindowPtr pWin, const char *what)
{
    char title[128];
    BoxRec frame;

    if (!mcpSessionOptions.name || !pWin->parent || pWin->parent->parent ||
        pWin->drawable.class == InputOnly || mcpSrvConnections() == 0)
        return;
    frameBox(pWin, &frame);
    /* a window of 1x1 or so is a helper window, not something to see */
    if (frame.x2 - frame.x1 < 8 || frame.y2 - frame.y1 < 8)
        return;
    mcpWindowTitle(pWin, title, sizeof(title));
    mcpEvent("%s %s: %s%s%sx=%d y=%d w=%d h=%d",
             pWin->overrideRedirect ? "popup" : "window", what,
             title[0] ? "\"" : "", title, title[0] ? "\" " : "",
             frame.x1, frame.y1, frame.x2 - frame.x1, frame.y2 - frame.y1);
}

static Bool
mcpRealizeWindow(WindowPtr pWin)
{
    ScreenPtr pScreen = pWin->drawable.pScreen;
    Bool ret;

    pScreen->RealizeWindow = savedRealizeWindow;
    ret = (*pScreen->RealizeWindow) (pWin);
    savedRealizeWindow = pScreen->RealizeWindow;
    pScreen->RealizeWindow = mcpRealizeWindow;

    windowEvent(pWin, "opened");
    return ret;
}

static Bool
mcpUnrealizeWindow(WindowPtr pWin)
{
    ScreenPtr pScreen = pWin->drawable.pScreen;
    Bool ret;

    windowEvent(pWin, "closed");
    mcpTextWindowGone(pWin);

    pScreen->UnrealizeWindow = savedUnrealizeWindow;
    ret = (*pScreen->UnrealizeWindow) (pWin);
    savedUnrealizeWindow = pScreen->UnrealizeWindow;
    pScreen->UnrealizeWindow = mcpUnrealizeWindow;
    return ret;
}

void
mcpLayoutInit(ScreenPtr pScreen)
{
    layoutScreen = pScreen;
    savedRealizeWindow = pScreen->RealizeWindow;
    pScreen->RealizeWindow = mcpRealizeWindow;
    savedUnrealizeWindow = pScreen->UnrealizeWindow;
    pScreen->UnrealizeWindow = mcpUnrealizeWindow;
}
