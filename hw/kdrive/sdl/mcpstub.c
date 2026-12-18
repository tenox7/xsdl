/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - empty functions for a build with no MCP server.
 */
#include <kdrive-config.h>

#include "sdl.h"
#include "mcp.h"

McpSessionOptions mcpSessionOptions;

void
mcpEvent(const char *fmt, ...)
{
}

Bool
sdlMcpInit(ScreenPtr pScreen)
{
    return TRUE;
}

void
sdlMcpBlockHandler(void *timeout)
{
}

void
sdlMcpCloseScreen(void)
{
}

void
sdlMcpScreenResized(void)
{
}

void
sdlMcpScreenChanged(RegionPtr region)
{
}

void
sdlMcpFini(void)
{
}
