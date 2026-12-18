/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - small JSON reader and writer, base64.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcpjson.h"

/* ---- buffer ---- */

void
jbInit(JBuf *b)
{
    memset(b, 0, sizeof(*b));
}

void
jbFree(JBuf *b)
{
    free(b->data);
    memset(b, 0, sizeof(*b));
}

void
jbReset(JBuf *b)
{
    b->len = 0;
    b->failed = false;
}

bool
jbReserve(JBuf *b, size_t extra)
{
    size_t need = b->len + extra + 1;
    size_t cap;
    char *data;

    if (b->failed)
        return false;
    if (need <= b->cap)
        return true;

    cap = b->cap ? b->cap : 256;
    while (cap < need)
        cap *= 2;
    data = realloc(b->data, cap);
    if (!data) {
        b->failed = true;
        return false;
    }
    b->data = data;
    b->cap = cap;
    return true;
}

void
jbPut(JBuf *b, const void *data, size_t n)
{
    if (n == 0 || !jbReserve(b, n))
        return;
    memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = 0;
}

void
jbPutc(JBuf *b, char c)
{
    jbPut(b, &c, 1);
}

void
jbPuts(JBuf *b, const char *s)
{
    jbPut(b, s, strlen(s));
}

void
jbVPrintf(JBuf *b, const char *fmt, va_list args)
{
    va_list copy;
    int n;

    va_copy(copy, args);
    n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0 || !jbReserve(b, (size_t) n))
        return;
    vsnprintf(b->data + b->len, (size_t) n + 1, fmt, args);
    b->len += (size_t) n;
}

void
jbPrintf(JBuf *b, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    jbVPrintf(b, fmt, args);
    va_end(args);
}

/** Length of the valid UTF-8 sequence at `s`, or 0. */
static int
utf8Len(const unsigned char *s, size_t n)
{
    int len, i;

    if (s[0] < 0x80)
        return 1;
    if (s[0] >= 0xc2 && s[0] <= 0xdf)
        len = 2;
    else if (s[0] >= 0xe0 && s[0] <= 0xef)
        len = 3;
    else if (s[0] >= 0xf0 && s[0] <= 0xf4)
        len = 4;
    else
        return 0;
    if ((size_t) len > n)
        return 0;
    for (i = 1; i < len; i++)
        if ((s[i] & 0xc0) != 0x80)
            return 0;
    return len;
}

void
jbEscape(JBuf *b, const char *str, size_t n)
{
    const unsigned char *s = (const unsigned char *) str;
    size_t i = 0;

    while (i < n) {
        unsigned char c = s[i];

        if (c == '"' || c == '\\') {
            jbPutc(b, '\\');
            jbPutc(b, (char) c);
            i++;
        }
        else if (c == '\n') {
            jbPuts(b, "\\n");
            i++;
        }
        else if (c == '\t') {
            jbPuts(b, "\\t");
            i++;
        }
        else if (c == '\r') {
            jbPuts(b, "\\r");
            i++;
        }
        else if (c < 0x20 || c == 0x7f) {
            jbPrintf(b, "\\u%04x", c);
            i++;
        }
        else {
            int len = utf8Len(s + i, n - i);

            if (len == 0) {
                jbPuts(b, "\xef\xbf\xbd");      /* U+FFFD */
                i++;
            }
            else {
                jbPut(b, s + i, (size_t) len);
                i += (size_t) len;
            }
        }
    }
}

void
jbStringN(JBuf *b, const char *s, size_t n)
{
    jbPutc(b, '"');
    jbEscape(b, s, n);
    jbPutc(b, '"');
}

void
jbString(JBuf *b, const char *s)
{
    jbStringN(b, s ? s : "", s ? strlen(s) : 0);
}

void
jbBase64(JBuf *b, const void *data, size_t n)
{
    static const char tab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const unsigned char *s = data;
    char *out;
    size_t i;

    if (!jbReserve(b, (n + 2) / 3 * 4))
        return;
    out = b->data + b->len;
    for (i = 0; i + 2 < n; i += 3) {
        *out++ = tab[s[i] >> 2];
        *out++ = tab[((s[i] & 3) << 4) | (s[i + 1] >> 4)];
        *out++ = tab[((s[i + 1] & 15) << 2) | (s[i + 2] >> 6)];
        *out++ = tab[s[i + 2] & 63];
    }
    if (i + 1 == n) {
        *out++ = tab[s[i] >> 2];
        *out++ = tab[(s[i] & 3) << 4];
        *out++ = '=';
        *out++ = '=';
    }
    else if (i + 2 == n) {
        *out++ = tab[s[i] >> 2];
        *out++ = tab[((s[i] & 3) << 4) | (s[i + 1] >> 4)];
        *out++ = tab[(s[i + 1] & 15) << 2];
        *out++ = '=';
    }
    b->len = (size_t) (out - b->data);
    b->data[b->len] = 0;
}

/* ---- parser ---- */

typedef struct {
    const char *p;
    const char *end;
    int depth;
} JParser;

#define JSON_MAX_DEPTH 64

static JVal *parseValue(JParser *ps);

static void
skipSpace(JParser *ps)
{
    while (ps->p < ps->end &&
           (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' ||
            *ps->p == '\r'))
        ps->p++;
}

static int
hexDigit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool
parseHex4(JParser *ps, unsigned *out)
{
    unsigned v = 0;
    int i;

    if (ps->end - ps->p < 4)
        return false;
    for (i = 0; i < 4; i++) {
        int d = hexDigit(ps->p[i]);

        if (d < 0)
            return false;
        v = (v << 4) | (unsigned) d;
    }
    ps->p += 4;
    *out = v;
    return true;
}

static char *
putUtf8(char *out, unsigned cp)
{
    if (cp < 0x80) {
        *out++ = (char) cp;
    }
    else if (cp < 0x800) {
        *out++ = (char) (0xc0 | (cp >> 6));
        *out++ = (char) (0x80 | (cp & 0x3f));
    }
    else if (cp < 0x10000) {
        *out++ = (char) (0xe0 | (cp >> 12));
        *out++ = (char) (0x80 | ((cp >> 6) & 0x3f));
        *out++ = (char) (0x80 | (cp & 0x3f));
    }
    else {
        *out++ = (char) (0xf0 | (cp >> 18));
        *out++ = (char) (0x80 | ((cp >> 12) & 0x3f));
        *out++ = (char) (0x80 | ((cp >> 6) & 0x3f));
        *out++ = (char) (0x80 | (cp & 0x3f));
    }
    return out;
}

/** Parse a string. ps->p is at the opening quote. Returns a new C string. */
static char *
parseString(JParser *ps, size_t *lenOut)
{
    const char *start = ++ps->p;
    const char *q = start;
    char *buf, *out;

    /* the unescaped text is never longer than the escaped text */
    while (q < ps->end && *q != '"') {
        if (*q == '\\')
            q++;
        q++;
    }
    if (q >= ps->end)
        return NULL;

    buf = malloc((size_t) (q - start) + 1);
    if (!buf)
        return NULL;
    out = buf;

    while (ps->p < ps->end && *ps->p != '"') {
        char c = *ps->p++;

        if (c != '\\') {
            *out++ = c;
            continue;
        }
        if (ps->p >= ps->end)
            goto fail;
        c = *ps->p++;
        switch (c) {
        case 'n': *out++ = '\n'; break;
        case 't': *out++ = '\t'; break;
        case 'r': *out++ = '\r'; break;
        case 'b': *out++ = '\b'; break;
        case 'f': *out++ = '\f'; break;
        case 'u': {
            unsigned cp, lo;

            if (!parseHex4(ps, &cp))
                goto fail;
            if (cp >= 0xd800 && cp <= 0xdbff && ps->end - ps->p >= 6 &&
                ps->p[0] == '\\' && ps->p[1] == 'u') {
                ps->p += 2;
                if (!parseHex4(ps, &lo))
                    goto fail;
                if (lo >= 0xdc00 && lo <= 0xdfff)
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                else
                    cp = 0xfffd;
            }
            else if (cp >= 0xd800 && cp <= 0xdfff) {
                cp = 0xfffd;
            }
            out = putUtf8(out, cp);
            break;
        }
        default:
            *out++ = c;         /* \" \\ \/ */
            break;
        }
    }
    if (ps->p >= ps->end)
        goto fail;
    ps->p++;                    /* closing quote */
    *out = 0;
    *lenOut = (size_t) (out - buf);
    return buf;

 fail:
    free(buf);
    return NULL;
}

static JVal *
newVal(JType type)
{
    JVal *v = calloc(1, sizeof(JVal));

    if (v)
        v->type = type;
    return v;
}

static bool
matchWord(JParser *ps, const char *word)
{
    size_t n = strlen(word);

    if ((size_t) (ps->end - ps->p) < n || memcmp(ps->p, word, n) != 0)
        return false;
    ps->p += n;
    return true;
}

static JVal *
parseContainer(JParser *ps, bool isObject)
{
    JVal *v = newVal(isObject ? J_OBJ : J_ARR);
    JVal **tail;
    char close = isObject ? '}' : ']';

    if (!v)
        return NULL;
    tail = &v->child;
    ps->p++;                    /* [ or { */
    skipSpace(ps);
    if (ps->p < ps->end && *ps->p == close) {
        ps->p++;
        return v;
    }

    for (;;) {
        JVal *item;
        char *key = NULL;

        skipSpace(ps);
        if (isObject) {
            size_t keyLen;

            if (ps->p >= ps->end || *ps->p != '"')
                goto fail;
            key = parseString(ps, &keyLen);
            if (!key)
                goto fail;
            skipSpace(ps);
            if (ps->p >= ps->end || *ps->p != ':') {
                free(key);
                goto fail;
            }
            ps->p++;
        }
        item = parseValue(ps);
        if (!item) {
            free(key);
            goto fail;
        }
        item->key = key;
        *tail = item;
        tail = &item->next;

        skipSpace(ps);
        if (ps->p >= ps->end)
            goto fail;
        if (*ps->p == ',') {
            ps->p++;
            continue;
        }
        if (*ps->p == close) {
            ps->p++;
            return v;
        }
        goto fail;
    }

 fail:
    jsonFree(v);
    return NULL;
}

static JVal *
parseValue(JParser *ps)
{
    JVal *v = NULL;
    const char *start;

    skipSpace(ps);
    if (ps->p >= ps->end)
        return NULL;
    start = ps->p;

    if (*ps->p == '{' || *ps->p == '[') {
        if (++ps->depth > JSON_MAX_DEPTH)
            return NULL;
        v = parseContainer(ps, *ps->p == '{');
        ps->depth--;
    }
    else if (*ps->p == '"') {
        size_t len = 0;
        char *s = parseString(ps, &len);

        if (!s)
            return NULL;
        v = newVal(J_STR);
        if (!v) {
            free(s);
            return NULL;
        }
        v->str = s;
        v->len = len;
    }
    else if (matchWord(ps, "true")) {
        v = newVal(J_BOOL);
        if (v)
            v->num = 1;
    }
    else if (matchWord(ps, "false")) {
        v = newVal(J_BOOL);
    }
    else if (matchWord(ps, "null")) {
        v = newVal(J_NULL);
    }
    else if (*ps->p == '-' || (*ps->p >= '0' && *ps->p <= '9')) {
        char tmp[64];
        size_t n = 0;

        while (ps->p < ps->end && n < sizeof(tmp) - 1 &&
               (*ps->p == '-' || *ps->p == '+' || *ps->p == '.' ||
                *ps->p == 'e' || *ps->p == 'E' ||
                (*ps->p >= '0' && *ps->p <= '9')))
            tmp[n++] = *ps->p++;
        tmp[n] = 0;
        v = newVal(J_NUM);
        if (v)
            v->num = strtod(tmp, NULL);
    }

    if (v) {
        v->raw = start;
        v->rawLen = (size_t) (ps->p - start);
    }
    return v;
}

JVal *
jsonParse(const char *text, size_t len)
{
    JParser ps = { text, text + len, 0 };
    JVal *v = parseValue(&ps);

    if (!v)
        return NULL;
    skipSpace(&ps);
    if (ps.p != ps.end) {
        jsonFree(v);
        return NULL;
    }
    return v;
}

void
jsonFree(JVal *v)
{
    while (v) {
        JVal *next = v->next;

        jsonFree(v->child);
        free(v->str);
        free(v->key);
        free(v);
        v = next;
    }
}

JVal *
jsonGet(const JVal *obj, const char *key)
{
    JVal *v;

    if (!obj || obj->type != J_OBJ)
        return NULL;
    for (v = obj->child; v; v = v->next)
        if (v->key && strcmp(v->key, key) == 0)
            return v;
    return NULL;
}

const char *
jsonStr(const JVal *obj, const char *key, const char *def)
{
    JVal *v = jsonGet(obj, key);

    return (v && v->type == J_STR) ? v->str : def;
}

double
jsonNum(const JVal *obj, const char *key, double def)
{
    JVal *v = jsonGet(obj, key);

    if (v && v->type == J_NUM)
        return v->num;
    /* some clients send numbers as strings */
    if (v && v->type == J_STR && v->len > 0) {
        char *end;
        double d = strtod(v->str, &end);

        if (*end == 0)
            return d;
    }
    return def;
}

int
jsonInt(const JVal *obj, const char *key, int def)
{
    double d = jsonNum(obj, key, (double) def);

    if (d != d || d > 2147483647.0 || d < -2147483648.0)
        return def;
    d = floor(d + 0.5);
    return (int) d;
}

bool
jsonBool(const JVal *obj, const char *key, bool def)
{
    JVal *v = jsonGet(obj, key);

    if (v && v->type == J_BOOL)
        return v->num != 0;
    if (v && v->type == J_STR) {
        if (strcmp(v->str, "true") == 0)
            return true;
        if (strcmp(v->str, "false") == 0)
            return false;
    }
    return def;
}

int
jsonCount(const JVal *arr)
{
    const JVal *v;
    int n = 0;

    if (!arr || (arr->type != J_ARR && arr->type != J_OBJ))
        return 0;
    for (v = arr->child; v; v = v->next)
        n++;
    return n;
}

JVal *
jsonAt(const JVal *arr, int index)
{
    JVal *v;

    if (!arr || arr->type != J_ARR || index < 0)
        return NULL;
    for (v = arr->child; v && index > 0; v = v->next)
        index--;
    return v;
}

bool
jsonInts(const JVal *arr, int *out, int n)
{
    const JVal *v;
    int i = 0;

    if (!arr || arr->type != J_ARR)
        return false;
    for (v = arr->child; v; v = v->next) {
        if (v->type != J_NUM || i >= n)
            return false;
        double d = floor(v->num + 0.5);

        out[i++] = (int) d;
    }
    return i == n;
}
