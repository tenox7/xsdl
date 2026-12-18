/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl - text for the connection dialog.
 */
#ifndef XSDL_SDLTEXT_H
#define XSDL_SDLTEXT_H

#include <SDL3/SDL.h>

/** The height of a capital letter, in units of the renderer. */
#define SDL_TEXT_CAP_HEIGHT 7

/** Look for a font of this computer. Without one, the text functions use
 *  the 8x8 font of SDL. */
void sdlTextOpen(void);
void sdlTextClose(void);

/** @return the width of the first `len` characters, in units */
float sdlTextWidth(const char *text, size_t len);

/**
 * Tell the size of the picture in units (the logical size of the renderer).
 * Call this before the text of each frame: the screen can have more pixels
 * for each unit than before (the window is on a different monitor).
 */
void sdlTextPrepare(SDL_Renderer *renderer, int unitsW, int unitsH);

/** Draw text with the draw colour of the renderer. y is the top of the
 *  capital letters. */
void sdlTextDraw(SDL_Renderer *renderer, float x, float y, const char *text);

#endif /* XSDL_SDLTEXT_H */
