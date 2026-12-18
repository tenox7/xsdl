/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - the tool list, the usage rules and the socket directory.
 * The hub and the session share this file. It has no X server headers.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "mcp.h"

#define RECT_ITEMS \
    "\"type\":\"array\",\"items\":{\"type\":\"integer\"}," \
    "\"minItems\":4,\"maxItems\":4"
#define POINT_ITEMS \
    "\"type\":\"array\",\"items\":{\"type\":\"integer\"}," \
    "\"minItems\":2,\"maxItems\":2"

#define P_SESSION \
    "\"session\":{\"type\":\"string\",\"description\":" \
    "\"Session name. Optional if only one session is open.\"}"

/* arguments of wait-screen; `then` takes the same */
#define P_WAIT \
    "\"until\":{\"type\":\"string\",\"enum\":[\"change\",\"stable\"," \
    "\"change-then-stable\",\"color\",\"text\"],\"description\":" \
    "\"change: the screen changes. stable: no change for stable_ms. " \
    "change-then-stable: a change, then stable (for long jobs). " \
    "color: a colour is shown. text: a text is shown. " \
    "Default: change-then-stable.\"}," \
    "\"timeout_s\":{\"type\":\"number\",\"description\":" \
    "\"Longest wait in seconds. Default 30, maximum 1500.\"}," \
    "\"stable_ms\":{\"type\":\"integer\",\"description\":" \
    "\"Stable means no change for this time. Default 800.\"}," \
    "\"region\":{" RECT_ITEMS ",\"description\":" \
    "\"[x, y, width, height]: look only at this area.\"}," \
    "\"ignore\":{\"type\":\"array\",\"items\":{" RECT_ITEMS "}," \
    "\"description\":\"Areas that do not count, such as a clock.\"}," \
    "\"ignore_animation\":{\"type\":\"boolean\",\"description\":" \
    "\"Areas that change again and again do not count.\"}," \
    "\"color\":{\"type\":\"string\",\"description\":" \
    "\"#rrggbb, for until=color.\"}," \
    "\"at\":{" POINT_ITEMS ",\"description\":" \
    "\"[x, y] of the pixel for until=color. " \
    "Without it: one pixel or more in `region`.\"}," \
    "\"tolerance\":{\"type\":\"integer\",\"description\":" \
    "\"Permitted difference of each colour channel. Default 8.\"}," \
    "\"text\":{\"type\":\"string\",\"description\":" \
    "\"Text to find, for until=text. Only text drawn with X core fonts.\"}," \
    "\"gone\":{\"type\":\"boolean\",\"description\":" \
    "\"For color and text: wait until it is not shown.\"}"

#define P_SHOT \
    "\"region\":{" RECT_ITEMS ",\"description\":" \
    "\"[x, y, width, height]: return only this area.\"}," \
    "\"scale\":{\"type\":\"number\",\"description\":" \
    "\"Zoom. 2 = each pixel twice as large (to read small text). " \
    "0.5 = half size. Default 1.\"}," \
    "\"pointer\":{\"type\":\"boolean\",\"description\":" \
    "\"Draw the pointer and a mark around it.\"}"

/* added to each keyboard and mouse tool */
#define P_INPUT \
    "\"then\":{\"type\":[\"boolean\",\"string\",\"object\"]," \
    "\"description\":\"After the input: wait, then return a screenshot, " \
    "in the same call. true: wait until the screen is stable. " \
    "A string: an `until` value of wait-screen. An object: the arguments " \
    "of wait-screen, plus region_shot, scale and pointer for the " \
    "screenshot, or screenshot:false for no image.\"}," \
    "\"human\":{\"type\":\"boolean\",\"description\":" \
    "\"Move and type at the speed of a person. Always on during a " \
    "recording.\"}"

#define P_BUTTON \
    "\"button\":{\"type\":\"string\",\"enum\":[\"left\",\"middle\"," \
    "\"right\"],\"description\":\"Default left.\"}"
#define P_XY \
    "\"x\":{\"type\":\"integer\",\"description\":" \
    "\"Screen pixel from the left edge.\"}," \
    "\"y\":{\"type\":\"integer\",\"description\":" \
    "\"Screen pixel from the top edge.\"}"
#define P_MODIFIERS \
    "\"modifiers\":{\"type\":\"string\",\"description\":" \
    "\"Keys to hold during the action, such as shift or ctrl+shift.\"}"

const McpToolDef mcpTools[] = {
    { "sessions", MCP_TOOL_HUB,
      "List the open sessions (remote screens).",
      "", "" },

    { "session-wait", MCP_TOOL_HUB,
      "Wait until a session is up or gone.",
      "\"state\":{\"type\":\"string\",\"enum\":[\"up\",\"gone\"],"
      "\"description\":\"Default up.\"},"
      "\"timeout_s\":{\"type\":\"number\",\"description\":"
      "\"Longest wait in seconds. Default 60, maximum 1500.\"}",
      "" },

    { "session-open", MCP_TOOL_HUB,
      "Open a session: start an X display and, with `host`, ask that host "
      "for a login screen (XDMCP). Without `host` the display is empty and "
      "waits for X clients.",
      "\"name\":{\"type\":\"string\",\"description\":"
      "\"Name for the new session: letters, digits, - and _.\"},"
      "\"host\":{\"type\":\"string\",\"description\":"
      "\"Host name or IP address of the remote computer.\"},"
      "\"mode\":{\"type\":\"string\",\"enum\":[\"query\",\"indirect\","
      "\"broadcast\",\"listen\"],\"description\":"
      "\"XDMCP mode. Default: query with a host, listen without.\"},"
      "\"port\":{\"type\":\"integer\",\"description\":"
      "\"XDMCP UDP port of the host. Default 177.\"},"
      "\"width\":{\"type\":\"integer\",\"description\":\"Default 1024.\"},"
      "\"height\":{\"type\":\"integer\",\"description\":\"Default 768.\"},"
      "\"depth\":{\"type\":\"integer\",\"enum\":[1,8,16,24],"
      "\"description\":\"Colour depth. Default 24. "
      "8 = 256 colours with a palette, for old systems.\"},"
      "\"layout\":{\"type\":\"string\",\"description\":"
      "\"Keyboard layout (XKB name, such as us, de, fr). Default us.\"},"
      "\"headless\":{\"type\":\"boolean\",\"description\":"
      "\"true: no window (default). false: show the screen in a window.\"},"
      "\"opengl\":{\"type\":\"boolean\",\"description\":"
      "\"true: OpenGL programs (GLX, indirect rendering) work also when "
      "headless is true. Default false. Depth 24 or 8.\"},"
      "\"allow_any_client\":{\"type\":\"boolean\",\"description\":"
      "\"Let each X client connect without a key (-ac). "
      "Default: true in listen mode, false with a host.\"}",
      "" },

    { "session-close", MCP_TOOL_HUB,
      "Close a session: stop its X display. All programs on it lose their "
      "display. Only when the user asks for it.",
      "", "" },

    { "session-info", 0,
      "Give the screen size, colour depth, mouse type, keyboard layout and "
      "pointer position of a session.",
      "", "" },

    { "screenshot", 0,
      "Return the screen as a PNG image. `region` crops, `scale` zooms, "
      "`pointer` marks the pointer.",
      P_SHOT ","
      "\"frame\":{\"type\":\"integer\",\"description\":"
      "\"Return an earlier screen: an id from `frames`.\"}",
      "" },

    { "frames", 0,
      "List the recent screens that the session kept, to find one that "
      "went by too fast. Get one with screenshot and `frame`.",
      "", "" },

    { "wait-screen", 0,
      "Wait for the screen. Use this and not a sleep. A blinking text "
      "cursor is not a change. On a timeout the result tells what kept "
      "changing.",
      P_WAIT ","
      "\"screenshot\":{\"type\":\"boolean\",\"description\":"
      "\"Return a screenshot at the end. Default false.\"},"
      "\"scale\":{\"type\":\"number\",\"description\":"
      "\"Zoom of that screenshot.\"}",
      "" },

    { "screen-text", 0,
      "Read the text on the screen as text, with the position of each line. "
      "Only text that programs draw with X core fonts (xterm, Motif, CDE, "
      "twm). `find` returns where a text is, to click on it.",
      "\"region\":{" RECT_ITEMS ",\"description\":"
      "\"[x, y, width, height]: read only this area.\"},"
      "\"find\":{\"type\":\"string\",\"description\":"
      "\"Return only the places where this text is.\"}",
      "" },

    { "screen-layout", 0,
      "List the windows with their exact rectangles, titles and stacking "
      "order, and the free areas of the screen around them.",
      "\"window\":{\"type\":\"string\",\"description\":"
      "\"Window id (0x...): list the windows inside this window.\"},"
      "\"depth\":{\"type\":\"integer\",\"description\":"
      "\"How many levels of windows inside windows to list. Default 1.\"}",
      "" },

    { "key", MCP_TOOL_INPUT,
      "Press keys and combinations. Examples: Return, Escape, F5, ctrl+c, "
      "ctrl+alt+Delete, shift+Tab. Give more than one, with spaces "
      "between them, to press them one after the other.",
      "\"keys\":{\"type\":\"string\",\"description\":"
      "\"Key or combination, or a list with spaces between them.\"},"
      "\"action\":{\"type\":\"string\",\"enum\":[\"press\",\"down\","
      "\"up\"],\"description\":\"press = down and up (default). "
      "down and up are for a key that must stay held.\"},"
      "\"repeat\":{\"type\":\"integer\",\"description\":"
      "\"How many times. Default 1.\"}",
      "\"keys\"" },

    { "type-text", MCP_TOOL_INPUT,
      "Type text. A new line presses Return. If one character is not on "
      "the keyboard layout of the session, nothing is typed and the result "
      "names the character.",
      "\"text\":{\"type\":\"string\"},"
      "\"layout\":{\"type\":\"string\",\"description\":"
      "\"The keyboard layout that you expect. If the session has a "
      "different one, nothing is typed.\"},"
      "\"delay_ms\":{\"type\":\"integer\",\"description\":"
      "\"Time between two characters. Default 8.\"}",
      "\"text\"" },

    { "mouse-move", MCP_TOOL_INPUT,
      "Move the pointer.",
      P_XY, "\"x\",\"y\"" },

    { "mouse-click", MCP_TOOL_INPUT,
      "Click. With x and y, the pointer moves there first. count 2 is a "
      "double-click.",
      P_XY "," P_BUTTON ","
      "\"count\":{\"type\":\"integer\",\"description\":"
      "\"1 = click (default), 2 = double-click, 3 = triple-click.\"},"
      P_MODIFIERS,
      "" },

    { "mouse-drag", MCP_TOOL_INPUT,
      "Press the button at `from`, move to `to`, release.",
      "\"from\":{" POINT_ITEMS ",\"description\":\"[x, y]\"},"
      "\"to\":{" POINT_ITEMS ",\"description\":\"[x, y]\"},"
      P_BUTTON "," P_MODIFIERS ","
      "\"duration_ms\":{\"type\":\"integer\",\"description\":"
      "\"Time for the move. Default 300.\"}",
      "\"from\",\"to\"" },

    { "mouse-button", MCP_TOOL_INPUT,
      "Press or release a button and keep that state. For menus that are "
      "open only while the button is held: down, mouse-move, up.",
      "\"action\":{\"type\":\"string\",\"enum\":[\"down\",\"up\"]},"
      P_BUTTON "," P_XY,
      "\"action\"" },

    { "mouse-wheel", MCP_TOOL_INPUT,
      "Turn the wheel. dy > 0 scrolls down, dy < 0 scrolls up. "
      "dx > 0 scrolls right.",
      P_XY ","
      "\"dy\":{\"type\":\"integer\",\"description\":\"Wheel steps.\"},"
      "\"dx\":{\"type\":\"integer\",\"description\":\"Wheel steps.\"}",
      "" },

    { "pointer-locate", 0,
      "Tell where the pointer really is, which window is below it and "
      "which buttons and modifier keys are down.",
      "", "" },

    { "steps", 0,
      "Run a list of tool calls in one call, in sequence. All steps are "
      "checked before the first one runs. It stops at the first wait that "
      "is not met.",
      "\"steps\":{\"type\":\"array\",\"items\":{\"type\":\"object\","
      "\"properties\":{\"tool\":{\"type\":\"string\"},"
      "\"args\":{\"type\":\"object\"}},\"required\":[\"tool\"]},"
      "\"description\":\"Each step: a tool name and its arguments.\"}",
      "\"steps\"" },

    { "record", 0,
      "Record a video of the screen. start, then do the work, then stop. "
      "During a recording the mouse moves along a curve and typing has the "
      "speed of a person. Time without a screen change is cut. stop writes "
      "the frames, a captions file and a JSON log, and gives the ffmpeg "
      "command that makes the video. The log has each tool call, but not "
      "the text of type-text (it can be a password).",
      "\"action\":{\"type\":\"string\",\"enum\":[\"start\",\"stop\","
      "\"chapter\",\"caption\",\"zoom\",\"status\"]},"
      "\"dir\":{\"type\":\"string\",\"description\":"
      "\"start: full path of a new or empty directory for the output. "
      "Default: a new directory in the temporary directory.\"},"
      "\"text\":{\"type\":\"string\",\"description\":"
      "\"chapter: the title. caption: the text (empty removes it).\"},"
      "\"region\":{" RECT_ITEMS ",\"description\":"
      "\"zoom: [x, y, width, height] to fill the video. "
      "Without it: back to the full screen.\"},"
      "\"fps\":{\"type\":\"integer\",\"description\":"
      "\"start: most frames each second. Default 15.\"},"
      "\"idle_max_ms\":{\"type\":\"integer\",\"description\":"
      "\"start: longest time without a change that stays in the video. "
      "Default 1500.\"}",
      "\"action\"" },

    { NULL, 0, NULL, NULL, NULL }
};

static const char instructions[] =
    "Xsdl gives you a remote X11 screen. Use it like a person at the "
    "keyboard and mouse.\n"
    "\n"
    "Rules:\n"
    "1. Look before you act. Take a screenshot (or screen-layout, "
    "screen-text) before the first input and after each step that changes "
    "the screen. Click only on things that you saw in a current "
    "screenshot.\n"
    "2. Do not sleep. Use wait-screen, or the `then` argument of the input "
    "tools. They return when the screen is ready.\n"
    "3. Do not write scripts or shell loops to drive the screen. Use "
    "`steps` to run several tool calls in one call.\n"
    "4. Do not log out of, shut down or restart the remote computer, and "
    "do not close a session, unless the user asks for it.\n"
    "5. Read the first lines of each result. They tell what happened in "
    "the session since your last call: new windows, closed windows, a "
    "bell, the end of the session.\n"
    "\n"
    "Facts:\n"
    "- All coordinates are screen pixels from the top left corner (0,0). "
    "A screenshot made with `scale` or `region` has other pixels: the "
    "result text tells how to convert.\n"
    "- `sessions` lists the open sessions. `session-open` starts one. If "
    "only one session is open, leave out `session`.\n"
    "- `key` presses named keys and combinations (Return, Escape, ctrl+c, "
    "alt+F4). `type-text` types characters. If one character is not on "
    "the keyboard layout, nothing is typed.\n"
    "- `screen-text` reads text drawn with X core fonts (xterm, Motif, "
    "CDE, twm). It does not see text in images or text drawn with "
    "client fonts (GTK, Qt): read the screenshot for those.\n"
    "- `screen-layout` gives exact window rectangles and free areas.\n"
    "- `wait-screen` until: change, stable, change-then-stable (long "
    "jobs), color, text. On a timeout it tells what kept changing: put "
    "that area in `ignore` (a clock) or set ignore_animation.\n"
    "- A menu that is open only while the button is held: mouse-button "
    "down, mouse-move, mouse-button up.\n"
    "- If a screen went by too fast: `frames`, then screenshot with "
    "`frame`.\n"
    "- If the pointer is not where you expect: `pointer-locate`.\n"
    "- Keys go to the window that has the keyboard focus. Often that is "
    "the window that the pointer is in: click a window before you type "
    "into it.\n"
    "- A password field shows no characters: do not wait for a change "
    "after you type into it.\n";

/* an MCP client can cut longer rules */
typedef char instructionsFit[sizeof(instructions) < 4096 ? 1 : -1];

const char *
mcpInstructions(void)
{
    return instructions;
}

const McpToolDef *
mcpFindTool(const char *name)
{
    const McpToolDef *t;

    if (!name)
        return NULL;
    for (t = mcpTools; t->name; t++)
        if (strcmp(t->name, name) == 0)
            return t;
    return NULL;
}

void
mcpToolsListJson(JBuf *out)
{
    const McpToolDef *t;

    jbPuts(out, "{\"tools\":[");
    for (t = mcpTools; t->name; t++) {
        bool first = true;

        if (t != mcpTools)
            jbPutc(out, ',');
        jbPuts(out, "{\"name\":");
        jbString(out, t->name);
        jbPuts(out, ",\"description\":");
        jbString(out, t->description);
        jbPuts(out, ",\"inputSchema\":{\"type\":\"object\",\"properties\":{");
        if (t->properties[0]) {
            jbPuts(out, t->properties);
            first = false;
        }
        if (t->flags & MCP_TOOL_INPUT) {
            if (!first)
                jbPutc(out, ',');
            jbPuts(out, P_INPUT);
            first = false;
        }
        /* the two tools that make or list sessions do not select one */
        if (strcmp(t->name, "sessions") != 0 &&
            strcmp(t->name, "session-open") != 0) {
            if (!first)
                jbPutc(out, ',');
            jbPuts(out, P_SESSION);
        }
        jbPuts(out, "}");
        if (t->required[0]) {
            jbPuts(out, ",\"required\":[");
            jbPuts(out, t->required);
            jbPutc(out, ']');
        }
        jbPuts(out, "}}");
    }
    jbPuts(out, "]}");
}

bool
mcpValidSessionName(const char *name)
{
    size_t i, n;

    if (!name)
        return false;
    n = strlen(name);
    if (n < 1 || n > 32)
        return false;
    for (i = 0; i < n; i++) {
        char c = name[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}

#ifndef _WIN32

const char *
mcpRuntimeDir(void)
{
    static char dir[200];
    static bool ready;
    const char *env = getenv("XSDL_RUNTIME_DIR");
    struct stat st;

    if (ready)
        return dir;

    if (env && *env)
        snprintf(dir, sizeof(dir), "%s", env);
    else
        snprintf(dir, sizeof(dir), "/tmp/xsdl-%lu", (unsigned long) getuid());

    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
        return NULL;
    /* /tmp is open to all users: use the directory only if it is ours and
       no other user can go into it */
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != getuid() || (st.st_mode & 077) != 0)
        return NULL;

    ready = true;
    return dir;
}

#else /* _WIN32 */

const char *
mcpRuntimeDir(void)
{
    /* TODO(win32): per-user directory under %LOCALAPPDATA% */
    return NULL;
}

#endif

bool
mcpSocketPath(const char *name, char *path, size_t size)
{
    const char *dir = mcpRuntimeDir();
    int n;

    if (!dir || !mcpValidSessionName(name))
        return false;
    n = snprintf(path, size, "%s/%s.sock", dir, name);
    return n > 0 && (size_t) n < size;
}
