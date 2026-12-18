/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - an MCP (Model Context Protocol) server, so that an AI agent
 * can use the X screen like a person at the keyboard and mouse.
 *
 * There are two parts:
 *
 *  - The hub: "Xsdl -mcp". It talks MCP on stdin and stdout. It does not
 *    start an X server. It finds the sessions, opens new ones and passes
 *    each tool call to the session that the call names.
 *
 *  - The session: an Xsdl X server started with "-mcp-session NAME". It
 *    listens on a local socket and runs the tools, because only the X
 *    server knows the screen, the windows, the pointer and the text.
 *
 * This header has no X server types, so the hub can include it.
 */
#ifndef XSDL_MCP_H
#define XSDL_MCP_H

#include "mcpjson.h"

#define MCP_SERVER_NAME    "xsdl"
#define MCP_SERVER_VERSION XSDL_VERSION

/** One wait can be this long (25 minutes). */
#define MCP_MAX_WAIT_S 1500

/* tool flags */
#define MCP_TOOL_HUB     (1 << 0)       /* the hub runs it */
#define MCP_TOOL_INPUT   (1 << 1)       /* keyboard or mouse: has `then` */

typedef struct {
    const char *name;
    int flags;
    const char *description;
    const char *properties;     /* inside of the JSON "properties" object */
    const char *required;       /* inside of the JSON "required" array */
} McpToolDef;

extern const McpToolDef mcpTools[];
const McpToolDef *mcpFindTool(const char *name);

/** Add the result of "tools/list" to `out`. */
void mcpToolsListJson(JBuf *out);
/** Usage rules for the agent. Less than 4096 bytes. */
const char *mcpInstructions(void);

/** Directory with the session sockets. NULL if it is not safe to use. */
const char *mcpRuntimeDir(void);
/** True if `name` is a permitted session name. */
bool mcpValidSessionName(const char *name);
/** Path of the socket of a session. */
bool mcpSocketPath(const char *name, char *path, size_t size);

/** The hub: runs until stdin closes. Returns the exit code. */
int mcpHubMain(int argc, char **argv);

/* ---- session side: called from the X server parts of Xsdl ---- */

typedef struct {
    const char *name;           /* NULL: this server has no agent socket */
    const char *mode;           /* "listen", "query", "broadcast", ... */
    const char *host;           /* XDMCP host, or NULL */
    bool headless;
} McpSessionOptions;

extern McpSessionOptions mcpSessionOptions;

/** Record something that the agent must know about (shown in the next
 *  tool result). Safe to call when MCP is off. */
void mcpEvent(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

#endif /* XSDL_MCP_H */
