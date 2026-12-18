/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - declarations shared by the session side files (the files that
 * run in the X server).
 */
#ifndef XSDL_MCPINT_H
#define XSDL_MCPINT_H

#include <kdrive-config.h>

#include "sdl.h"
#include "mcp.h"

/** One tool call from an agent, with its list of actions. */
typedef struct McpCall McpCall;
/** One wait on the screen. */
typedef struct McpWait McpWait;

/** A tool that runs in one step (no keyboard, no mouse, no wait). */
typedef void (*McpFn)(McpCall *call, const JVal *args);

/* ---- mcpsrv.c: results and actions of a call ---- */

/** Add text to the result. */
void mcpText(McpCall *call, const char *fmt, ...) _X_ATTRIBUTE_PRINTF(2, 3);
/** Add text to the result and mark the result as an error. */
void mcpFail(McpCall *call, const char *fmt, ...) _X_ATTRIBUTE_PRINTF(2, 3);
/** Add a PNG image to the result. */
void mcpImage(McpCall *call, const uint8_t *png, size_t len);

void mcpActKey(McpCall *call, int keycode, Bool down);
void mcpActMotion(McpCall *call, int x, int y);
void mcpActButton(McpCall *call, int button, Bool down);
void mcpActDelay(McpCall *call, int ms);
/** Run a function when the call gets to this point. */
void mcpActFn(McpCall *call, McpFn fn, const JVal *args);
/** Add text to the result when the actions before it are done. */
void mcpActText(McpCall *call, const char *fmt, ...) _X_ATTRIBUTE_PRINTF(2, 3);
/** Where the pointer is after the actions that the call has so far. */
void mcpPlanPointer(McpCall *call, int *x, int *y);

/** The screen changed in these areas (called by mcpscreen.c). */
void mcpSrvScreenChanged(const BoxRec *rects, int n, CARD32 now);
/** Number of agents connected at this time. */
int mcpSrvConnections(void);
/** Input events are in the queue: the X server must not sleep now. */
void mcpSrvInputPosted(void);

Bool mcpSrvInit(ScreenPtr pScreen);
void mcpSrvFini(void);
void mcpSrvBlockHandler(void *timeout);

/* ---- mcpscreen.c: screen changes, screenshots, waits ---- */

Bool mcpScreenInit(ScreenPtr pScreen);
void mcpScreenFini(void);
void mcpScreenResized(void);
void mcpScreenChanged(RegionPtr region);
/** Start (or stop) to watch the screen for changes. */
void mcpScreenArm(Bool on);
/** Look at the changes. Returns the time in ms until the next call is
 *  necessary, or -1. */
int mcpScreenTick(CARD32 now);
int mcpScreenWidth(void);
int mcpScreenHeight(void);
int mcpScreenDepth(void);
/** Colour of one pixel as 0xRRGGBB. */
uint32_t mcpScreenPixel(int x, int y);
/** Hash of the pixels of an area that is fully on the screen. */
uint32_t mcpScreenHash(const BoxRec *box);
/** Clip a box to the screen. Returns FALSE if nothing is left. */
Bool mcpScreenClip(BoxRec *box);

/** Read "[x, y, width, height]". */
Bool mcpParseRect(const JVal *v, BoxRec *box);

/** The screenshot tool. `args` can be NULL. */
void mcpScreenshotTool(McpCall *call, const JVal *args);
/** The screenshot at the end of a wait: its area is `region_shot`. */
void mcpScreenshotAfterWait(McpCall *call, const JVal *args);
/** Check the arguments of a screenshot before the call runs. */
Bool mcpScreenshotCheck(const JVal *args, Bool afterWait, char *err,
                        size_t errSize);
void mcpFramesTool(McpCall *call, const JVal *args);
/** Encode an area as PNG (for the recorder). Out size is in outW, outH. */
Bool mcpScreenEncode(JBuf *png, const BoxRec *region, int outW, int outH,
                     int pointer);
/* values of `pointer`: no pointer; the cursor with a ring around it, so an
   agent finds it; the cursor only, as a person sees it */
enum { MCP_POINTER_NONE, MCP_POINTER_MARK, MCP_POINTER_PLAIN };

enum { MCP_WAIT_PENDING, MCP_WAIT_MET, MCP_WAIT_TIMEOUT };

/** Make a wait from tool arguments. `args` can be NULL (all defaults).
 *  Returns NULL and fills `err` if an argument is wrong. */
McpWait *mcpWaitParse(const JVal *args, const char *defUntil,
                      double defTimeout, int defStableMs,
                      char *err, size_t errSize);
void mcpWaitFree(McpWait *wait);
/** The wait looks at changes from this moment. */
void mcpWaitBegin(McpWait *wait, CARD32 now);
void mcpWaitNote(McpWait *wait, const BoxRec *rects, int n, CARD32 now);
/** Returns MCP_WAIT_*. If pending, msLeft is the time to the next check. */
int mcpWaitCheck(McpWait *wait, CARD32 now, int *msLeft);
/** Add a sentence about the result of the wait. */
void mcpWaitDescribe(McpWait *wait, int result, CARD32 now, JBuf *out);
/** Short text for a progress message. */
void mcpWaitProgress(McpWait *wait, CARD32 now, JBuf *out);

/* ---- mcpinput.c: keyboard and mouse ---- */

Bool mcpCompileKey(McpCall *call, const JVal *args, Bool human,
                   char *err, size_t errSize);
Bool mcpCompileTypeText(McpCall *call, const JVal *args, Bool human,
                        char *err, size_t errSize);
Bool mcpCompileMouse(McpCall *call, const char *tool, const JVal *args,
                     Bool human, char *err, size_t errSize);
/** Do one action now. */
void mcpInputKey(int keycode, Bool down);
void mcpInputMotion(int x, int y);
void mcpInputButton(int button, Bool down);
/** Release each key and button that an agent holds. */
void mcpInputReleaseAll(void);
/** Add "buttons down: ..., keys held: ..." to `out`. */
void mcpInputDescribe(JBuf *out);
const char *mcpInputLayout(void);

/* ---- mcplayout.c: windows ---- */

void mcpLayoutInit(ScreenPtr pScreen);
void mcpLayoutTool(McpCall *call, const JVal *args);
/** Say which window gets the keys. */
void mcpFocusDescribe(JBuf *out);
/** For `key`: add a note if no window gets the keys. */
void mcpFocusNote(McpCall *call, const JVal *args);
/** For type-text: fail if no window gets the keys. */
void mcpFocusRequire(McpCall *call, const JVal *args);
void mcpPointerLocateTool(McpCall *call, const JVal *args);
void mcpSessionInfoTool(McpCall *call, const JVal *args);
/** Title of a window (from the window or a window inside it). */
Bool mcpWindowTitle(WindowPtr pWin, char *buf, size_t size);
/** The top-level window that contains `pWin`. */
WindowPtr mcpTopLevel(WindowPtr pWin);

/* ---- mcptext.c: text that X clients draw ---- */

void mcpTextInit(void);
void mcpTextFini(void);
/** Texts that wait for a font. Returns ms to the next look, or -1. */
int mcpTextTick(CARD32 now);
void mcpScreenTextTool(McpCall *call, const JVal *args);
/** TRUE if the text is on the screen at this time (inside `region`, if
 *  given). `where` gets its position. */
Bool mcpTextFind(const char *needle, const BoxRec *region, BoxRec *where);
void mcpTextWindowGone(WindowPtr pWin);

/* ---- mcprecord.c: video ---- */

void mcpRecordTool(McpCall *call, const JVal *args);
Bool mcpRecordCheck(const JVal *args, char *err, size_t errSize);
Bool mcpRecording(void);
/** Returns the time in ms until the next call is necessary, or -1. */
int mcpRecordTick(CARD32 now);
void mcpRecordScreenChanged(CARD32 now);
/** Put one tool call in the JSON log of the recording. */
void mcpRecordLog(const char *tool, const JVal *args);
void mcpRecordFini(void);

#endif /* XSDL_MCPINT_H */
