/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - small JSON reader and writer, base64, PNG encoder.
 * Plain C with no X server and no SDL headers.
 */
#ifndef XSDL_MCPJSON_H
#define XSDL_MCPJSON_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct JVal JVal;
struct JVal {
    JType type;
    double num;                 /* J_NUM; J_BOOL: 0 or 1 */
    char *str;                  /* J_STR: text, UTF-8, ends with NUL */
    size_t len;                 /* J_STR: length of str */
    char *key;                  /* name, if this is a member of an object */
    JVal *child;                /* J_ARR, J_OBJ: first element */
    JVal *next;                 /* next element of the parent */
    const char *raw;            /* the JSON text of this value */
    size_t rawLen;
};

/** Parse one JSON text. The result points into `text` (raw), so keep `text`
 *  until jsonFree(). Returns NULL on a syntax error. */
JVal *jsonParse(const char *text, size_t len);
void jsonFree(JVal *v);

/** Member of an object, or NULL. NULL also if `obj` is not an object. */
JVal *jsonGet(const JVal *obj, const char *key);
const char *jsonStr(const JVal *obj, const char *key, const char *def);
double jsonNum(const JVal *obj, const char *key, double def);
int jsonInt(const JVal *obj, const char *key, int def);
bool jsonBool(const JVal *obj, const char *key, bool def);
int jsonCount(const JVal *arr);
JVal *jsonAt(const JVal *arr, int index);
/** Read an array of `n` integers. Returns false if the shape is wrong. */
bool jsonInts(const JVal *arr, int *out, int n);

/** Growable byte buffer. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool failed;                /* out of memory: the content is not valid */
} JBuf;

void jbInit(JBuf *b);
void jbFree(JBuf *b);
void jbReset(JBuf *b);
bool jbReserve(JBuf *b, size_t extra);
void jbPut(JBuf *b, const void *data, size_t n);
void jbPutc(JBuf *b, char c);
void jbPuts(JBuf *b, const char *s);
void jbPrintf(JBuf *b, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
void jbVPrintf(JBuf *b, const char *fmt, va_list args)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 0)))
#endif
    ;
/** Add a JSON string with quotes. Bytes that are not valid UTF-8 become
 *  U+FFFD, so the output is always valid JSON. */
void jbString(JBuf *b, const char *s);
void jbStringN(JBuf *b, const char *s, size_t n);
/** Add the content of a JSON string without the quotes. */
void jbEscape(JBuf *b, const char *s, size_t n);
void jbBase64(JBuf *b, const void *data, size_t n);

/**
 * Encode a PNG image and add it to `out`.
 *
 * @param channels 1 = one palette index for each pixel (palette is needed),
 *                 3 = R, G, B bytes for each pixel
 * @param palette  256 entries of R, G, B bytes; only for channels == 1
 */
bool mcpPngEncode(JBuf *out, const uint8_t *pixels, int width, int height,
                  int stride, int channels, const uint8_t *palette);

#endif /* XSDL_MCPJSON_H */
