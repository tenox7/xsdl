/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - keyboard and mouse for the agent.
 *
 * The X server owns the keyboard map, so the agent does not guess it: each
 * character is looked up in the map that the X clients use. A character
 * that is not in the map is refused before the first key goes down.
 */
#include "mcpint.h"

#include <limits.h>
#include <math.h>

#include "inputstr.h"
#include "mipointer.h"
#include "xkbsrv.h"

/* keysyms (X11/keysymdef.h) */
#define KS_BackSpace        0xff08
#define KS_Tab              0xff09
#define KS_Return           0xff0d
#define KS_Escape           0xff1b
#define KS_Delete           0xffff
#define KS_Shift_L          0xffe1
#define KS_Control_L        0xffe3
#define KS_Caps_Lock        0xffe5
#define KS_Alt_L            0xffe9
#define KS_Super_L          0xffeb
#define KS_ISO_Level3_Shift 0xfe03

#define MAX_TEXT_CHARS 10000
#define MAX_COMBOS     50
#define MAX_COMBO_KEYS 6
#define MAX_PLAN_MODS  8

typedef struct {
    const char *name;
    KeySym sym;
} KeyName;

static const KeyName keyNames[] = {
    { "return", KS_Return }, { "enter", KS_Return },
    { "escape", KS_Escape }, { "esc", KS_Escape },
    { "tab", KS_Tab }, { "space", 0x20 },
    { "backspace", KS_BackSpace },
    { "delete", KS_Delete }, { "del", KS_Delete },
    { "insert", 0xff63 }, { "ins", 0xff63 },
    { "home", 0xff50 }, { "end", 0xff57 },
    { "pageup", 0xff55 }, { "pgup", 0xff55 }, { "prior", 0xff55 },
    { "page_up", 0xff55 },
    { "pagedown", 0xff56 }, { "pgdn", 0xff56 }, { "next", 0xff56 },
    { "page_down", 0xff56 },
    { "left", 0xff51 }, { "up", 0xff52 }, { "right", 0xff53 },
    { "down", 0xff54 },
    { "shift", KS_Shift_L }, { "shift_l", KS_Shift_L },
    { "shift_r", 0xffe2 },
    { "ctrl", KS_Control_L }, { "control", KS_Control_L },
    { "control_l", KS_Control_L }, { "ctrl_l", KS_Control_L },
    { "control_r", 0xffe4 }, { "ctrl_r", 0xffe4 },
    { "alt", KS_Alt_L }, { "alt_l", KS_Alt_L }, { "alt_r", 0xffea },
    { "option", KS_Alt_L },
    { "meta", 0xffe7 }, { "meta_l", 0xffe7 }, { "meta_r", 0xffe8 },
    { "super", KS_Super_L }, { "super_l", KS_Super_L },
    { "super_r", 0xffec }, { "win", KS_Super_L }, { "windows", KS_Super_L },
    { "cmd", KS_Super_L }, { "command", KS_Super_L },
    { "altgr", KS_ISO_Level3_Shift },
    { "iso_level3_shift", KS_ISO_Level3_Shift },
    { "capslock", KS_Caps_Lock }, { "caps_lock", KS_Caps_Lock },
    { "numlock", 0xff7f }, { "num_lock", 0xff7f },
    { "scrolllock", 0xff14 }, { "scroll_lock", 0xff14 },
    { "printscreen", 0xff61 }, { "print", 0xff61 }, { "prtsc", 0xff61 },
    { "sysrq", 0xff15 }, { "pause", 0xff13 }, { "break", 0xff6b },
    { "menu", 0xff67 },
    { "kp_0", 0xffb0 }, { "kp_1", 0xffb1 }, { "kp_2", 0xffb2 },
    { "kp_3", 0xffb3 }, { "kp_4", 0xffb4 }, { "kp_5", 0xffb5 },
    { "kp_6", 0xffb6 }, { "kp_7", 0xffb7 }, { "kp_8", 0xffb8 },
    { "kp_9", 0xffb9 }, { "kp_enter", 0xff8d }, { "kp_add", 0xffab },
    { "kp_subtract", 0xffad }, { "kp_multiply", 0xffaa },
    { "kp_divide", 0xffaf }, { "kp_decimal", 0xffae },
    { "plus", '+' }, { "minus", '-' }, { "comma", ',' }, { "period", '.' },
    { "slash", '/' }, { "backslash", '\\' }, { "semicolon", ';' },
    { "equal", '=' }, { "grave", '`' }, { "apostrophe", '\'' },
    { "bracketleft", '[' }, { "bracketright", ']' },
    { NULL, 0 }
};

/* hw/xquartz/keysym2ucs.c: the table of Markus Kuhn, public domain.
   Returns the Unicode code point of a keysym, or -1. */
extern long keysym2ucs(int keysym);

static Bool heldKey[256];
static Bool heldButton[KD_MAX_BUTTON + 1];
static uint32_t rngState;

/* ---- doing the input ---- */

void
mcpInputKey(int keycode, Bool down)
{
    if (keycode < 8 || keycode > 255)
        return;
    heldKey[keycode] = down;
    sdlInjectKey(keycode, down);
    mcpSrvInputPosted();
}

void
mcpInputMotion(int x, int y)
{
    sdlInjectMotion(x, y);
    mcpSrvInputPosted();
}

void
mcpInputButton(int button, Bool down)
{
    if (button < 1 || button > KD_MAX_BUTTON)
        return;
    heldButton[button] = down;
    sdlInjectButton(button, down);
    mcpSrvInputPosted();
}

void
mcpInputReleaseAll(void)
{
    int i;

    for (i = 1; i <= KD_MAX_BUTTON; i++)
        if (heldButton[i])
            mcpInputButton(i, FALSE);
    for (i = 8; i < 256; i++)
        if (heldKey[i])
            mcpInputKey(i, FALSE);
}

static uint32_t
rnd(void)
{
    if (!rngState)
        rngState = GetTimeInMillis() | 1;
    rngState ^= rngState << 13;
    rngState ^= rngState >> 17;
    rngState ^= rngState << 5;
    return rngState;
}

/** A number from lo to hi. */
static int
rndRange(int lo, int hi)
{
    return lo + (int) (rnd() % (uint32_t) (hi - lo + 1));
}

/* ---- keyboard map ---- */

static XkbSrvInfoPtr
keyboardInfo(void)
{
    DeviceIntPtr dev = sdlKeyboardDevice();

    if (!dev || !dev->key || !dev->key->xkbInfo || !dev->key->xkbInfo->desc)
        return NULL;
    return dev->key->xkbInfo;
}

const char *
mcpInputLayout(void)
{
    static char layout[64];
    XkbRMLVOSet set;

    memset(&set, 0, sizeof(set));
    XkbGetRulesDflts(&set);
    snprintf(layout, sizeof(layout), "%s%s%s",
             set.layout ? set.layout : "us",
             set.variant && *set.variant ? "/" : "",
             set.variant ? set.variant : "");
    XkbFreeRMLVOSet(&set, FALSE);
    return layout;
}

static int
bitCount(unsigned v)
{
    int n = 0;

    for (; v; v >>= 1)
        n += v & 1;
    return n;
}

/** The modifiers that select a level of a key. FALSE if there are none. */
static Bool
modsForLevel(XkbKeyTypePtr type, int level, unsigned *mods)
{
    int i, best = -1;

    if (level == 0) {
        *mods = 0;
        return TRUE;
    }
    for (i = 0; i < type->map_count; i++) {
        const XkbKTMapEntryRec *e = &type->map[i];

        if (!e->active || e->level != level || (e->mods.mask & LockMask))
            continue;
        if (best < 0 || bitCount(e->mods.mask) < bitCount((unsigned) best))
            best = e->mods.mask;
    }
    if (best <= 0)
        return FALSE;
    *mods = (unsigned) best;
    return TRUE;
}

/**
 * Find the key and the modifiers that make a keysym.
 * @param cp if not 0: also accept a keysym that is this character. Many
 *           characters have an old keysym with a different number, for
 *           example Greek and Cyrillic letters.
 */
static Bool
findKeysym(XkbSrvInfoPtr xkbi, KeySym sym, unsigned cp, Bool plainOnly,
           int *keycode, unsigned *mods)
{
    XkbDescPtr xkb = xkbi->desc;
    int group = xkbi->state.group;
    int kc, best = INT_MAX;

    for (kc = xkb->min_key_code; kc <= xkb->max_key_code; kc++) {
        int ngroups = XkbKeyNumGroups(xkb, kc);
        int g, width, level;
        XkbKeyTypePtr type;

        if (ngroups == 0)
            continue;
        g = group < ngroups ? group : 0;
        width = XkbKeyGroupWidth(xkb, kc, g);
        type = XkbKeyKeyType(xkb, kc, g);

        for (level = 0; level < width; level++) {
            unsigned m;
            int score;

            KeySym have = XkbKeySymEntry(xkb, kc, level, g);

            if (have != sym &&
                (cp < 0x100 || have < 0x100 || have >= 0xfd00 ||
                 keysym2ucs((int) have) != (long) cp))
                continue;
            if (!modsForLevel(type, level, &m))
                continue;
            if (plainOnly && m)
                continue;
            /* a small number of modifiers is better; NumLock is the last
               choice, because it stays on */
            score = bitCount(m) * 8 + ((m & Mod2Mask) ? 1000 : 0);
            if (score < best) {
                best = score;
                *keycode = kc;
                *mods = m;
            }
        }
    }
    return best != INT_MAX;
}

/** Find a key that sets one modifier bit. */
static int
modifierKey(XkbSrvInfoPtr xkbi, int bit)
{
    static const KeySym prefer[8] = {
        KS_Shift_L, KS_Caps_Lock, KS_Control_L, KS_Alt_L, 0, 0, KS_Super_L,
        KS_ISO_Level3_Shift
    };
    XkbDescPtr xkb = xkbi->desc;
    int kc, any = 0;

    for (kc = xkb->min_key_code; kc <= xkb->max_key_code; kc++) {
        if (!(xkb->map->modmap[kc] & (1 << bit)))
            continue;
        if (!any)
            any = kc;
        if (XkbKeyNumGroups(xkb, kc) > 0 &&
            XkbKeySymEntry(xkb, kc, 0, 0) == prefer[bit])
            return kc;
    }
    return any;
}

typedef struct {
    int keycode;
    int modKeys[MAX_PLAN_MODS];
    int nMods;
} KeyPlan;

static Bool
planKeysym(XkbSrvInfoPtr xkbi, KeySym sym, unsigned cp, Bool plainOnly,
           KeyPlan *plan)
{
    unsigned mods = 0;
    int bit;

    plan->nMods = 0;
    if (!findKeysym(xkbi, sym, cp, plainOnly, &plan->keycode, &mods))
        return FALSE;
    for (bit = 0; bit < 8; bit++) {
        int kc;

        if (!(mods & (1u << bit)))
            continue;
        kc = modifierKey(xkbi, bit);
        if (!kc)
            return FALSE;
        plan->modKeys[plan->nMods++] = kc;
    }
    return TRUE;
}

static KeySym
ucsToKeysym(unsigned cp)
{
    if (cp == '\n' || cp == '\r')
        return KS_Return;
    if (cp == '\t')
        return KS_Tab;
    if (cp == 8)
        return KS_BackSpace;
    if (cp == 27)
        return KS_Escape;
    if (cp == 127)
        return KS_Delete;
    if ((cp >= 0x20 && cp <= 0x7e) || (cp >= 0xa0 && cp <= 0xff))
        return cp;
    if (cp < 0x20)
        return 0;
    return 0x01000000 | cp;
}

/** Plan one character. */
static Bool
planChar(XkbSrvInfoPtr xkbi, unsigned cp, KeyPlan *plan)
{
    KeySym sym = ucsToKeysym(cp);

    return sym && planKeysym(xkbi, sym, cp, FALSE, plan);
}

/** Decode one UTF-8 character. Returns its length, 0 at a bad byte. */
static int
utf8Decode(const unsigned char *s, size_t n, unsigned *cp)
{
    int len, i;

    if (s[0] < 0x80) {
        *cp = s[0];
        return 1;
    }
    if ((s[0] & 0xe0) == 0xc0) {
        len = 2;
        *cp = s[0] & 0x1f;
    }
    else if ((s[0] & 0xf0) == 0xe0) {
        len = 3;
        *cp = s[0] & 0x0f;
    }
    else if ((s[0] & 0xf8) == 0xf0) {
        len = 4;
        *cp = s[0] & 0x07;
    }
    else {
        return 0;
    }
    if ((size_t) len > n)
        return 0;
    for (i = 1; i < len; i++) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
        *cp = (*cp << 6) | (s[i] & 0x3f);
    }
    return len;
}

/** Name of a key or one character to a keysym. 0 if not known.
 *  `cp` gets the character, or 0 for a name. */
static KeySym
nameToKeysym(const char *name, size_t len, unsigned *cp)
{
    const KeyName *k;
    char lower[32];
    size_t i;

    *cp = 0;
    if (len == 0)
        return 0;
    /* one character */
    if (utf8Decode((const unsigned char *) name, len, cp) == (int) len)
        return ucsToKeysym(*cp);
    *cp = 0;

    if (len >= sizeof(lower))
        return 0;
    for (i = 0; i < len; i++)
        lower[i] = (char) ((name[i] >= 'A' && name[i] <= 'Z') ?
                           name[i] + 32 : name[i]);
    lower[len] = 0;

    for (k = keyNames; k->name; k++)
        if (strcmp(k->name, lower) == 0)
            return k->sym;
    /* F1 to F35 */
    if (lower[0] == 'f' && len >= 2 && len <= 3) {
        int n = atoi(lower + 1);

        if (n >= 1 && n <= 35 && lower[1] >= '1' && lower[1] <= '9')
            return 0xffbe + (KeySym) (n - 1);
    }
    return 0;
}

/* ---- the key tool ---- */

typedef struct {
    KeyPlan keys[MAX_COMBO_KEYS];
    int nKeys;
} Combo;

/** Parse "ctrl+alt+Delete". */
static Bool
parseCombo(XkbSrvInfoPtr xkbi, const char *text, size_t len, Combo *combo,
           char *err, size_t errSize)
{
    size_t from = 0, i;
    int nTokens = 1;

    for (i = 1; i + 1 < len; i++)
        if (text[i] == '+')
            nTokens++;

    combo->nKeys = 0;
    for (i = 0; i <= len; i++) {
        size_t tlen;
        KeySym sym;
        unsigned cp;
        Bool last;

        /* a + at the start or after a + is the plus key itself */
        if (i < len && (text[i] != '+' || i == from))
            continue;
        tlen = i - from;
        last = i == len;
        if (combo->nKeys >= MAX_COMBO_KEYS) {
            snprintf(err, errSize, "Too many keys in '%.*s'.", (int) len,
                     text);
            return FALSE;
        }

        sym = nameToKeysym(text + from, tlen, &cp);
        /* ctrl+C means the C key with ctrl, not ctrl+shift+c */
        if (last && nTokens > 1 && sym >= 'A' && sym <= 'Z') {
            sym += 32;
            cp = (unsigned) sym;
        }
        if (!sym) {
            snprintf(err, errSize, "'%.*s' is not a key name. Use names "
                     "such as Return, Escape, Tab, BackSpace, Delete, Home, "
                     "End, PageUp, PageDown, Left, Right, Up, Down, F1, "
                     "space, shift, ctrl, alt, super, or one character. "
                     "To type text, use type-text.", (int) tlen,
                     text + from);
            return FALSE;
        }
        if (!planKeysym(xkbi, sym, cp, !last, &combo->keys[combo->nKeys])) {
            if (!last && planKeysym(xkbi, sym, cp, FALSE,
                                    &combo->keys[combo->nKeys]))
                snprintf(err, errSize, "In '%.*s', the key '%.*s' needs "
                         "Shift or AltGr on the layout '%s': it can only "
                         "be the last key of a combination.", (int) len,
                         text, (int) tlen, text + from, mcpInputLayout());
            else
                snprintf(err, errSize, "The key '%.*s' is not on the "
                         "keyboard layout '%s' of this session.", (int) tlen,
                         text + from, mcpInputLayout());
            return FALSE;
        }
        combo->nKeys++;
        from = i + 1;
    }
    return combo->nKeys > 0;
}

static void
comboDown(McpCall *call, const Combo *c)
{
    int i, j;

    for (i = 0; i < c->nKeys; i++) {
        for (j = 0; j < c->keys[i].nMods; j++)
            mcpActKey(call, c->keys[i].modKeys[j], TRUE);
        mcpActKey(call, c->keys[i].keycode, TRUE);
    }
}

static void
comboUp(McpCall *call, const Combo *c)
{
    int i, j;

    for (i = c->nKeys - 1; i >= 0; i--) {
        mcpActKey(call, c->keys[i].keycode, FALSE);
        for (j = c->keys[i].nMods - 1; j >= 0; j--)
            mcpActKey(call, c->keys[i].modKeys[j], FALSE);
    }
}

Bool
mcpCompileKey(McpCall *call, const JVal *args, Bool human, char *err,
              size_t errSize)
{
    XkbSrvInfoPtr xkbi = keyboardInfo();
    const char *keys = jsonStr(args, "keys", NULL);
    const char *action = jsonStr(args, "action", "press");
    int repeat = jsonInt(args, "repeat", 1);
    Combo *combos;
    int n = 0, r, i;
    const char *p;
    Bool ok = FALSE;

    if (!xkbi) {
        snprintf(err, errSize, "The keyboard of the session is not ready.");
        return FALSE;
    }
    if (!keys || !*keys) {
        snprintf(err, errSize, "`keys` is necessary, for example "
                 "\"ctrl+c\" or \"Return\".");
        return FALSE;
    }
    if (strcmp(action, "press") && strcmp(action, "down") &&
        strcmp(action, "up")) {
        snprintf(err, errSize, "`action` must be press, down or up.");
        return FALSE;
    }
    if (repeat < 1 || repeat > 100) {
        snprintf(err, errSize, "`repeat` must be 1 to 100.");
        return FALSE;
    }

    combos = calloc(MAX_COMBOS, sizeof(Combo));
    if (!combos)
        return FALSE;
    for (p = keys; *p;) {
        const char *end;

        while (*p == ' ' || *p == ',')
            p++;
        if (!*p)
            break;
        for (end = p; *end && *end != ' ' && *end != ','; end++)
            ;
        if (n >= MAX_COMBOS) {
            snprintf(err, errSize, "`keys` can have %d keys.", MAX_COMBOS);
            goto out;
        }
        if (!parseCombo(xkbi, p, (size_t) (end - p), &combos[n++], err,
                        errSize))
            goto out;
        p = end;
    }
    if (n == 0) {
        snprintf(err, errSize, "`keys` is empty.");
        goto out;
    }

    mcpActFn(call, mcpFocusNote, NULL);
    if (!strcmp(action, "down")) {
        for (i = 0; i < n; i++)
            comboDown(call, &combos[i]);
        mcpActText(call, "Keys are down and stay down: %s. Release them "
                   "with action up.\n", keys);
    }
    else if (!strcmp(action, "up")) {
        for (i = n - 1; i >= 0; i--)
            comboUp(call, &combos[i]);
        mcpActText(call, "Keys are up: %s.\n", keys);
    }
    else {
        for (r = 0; r < repeat; r++) {
            for (i = 0; i < n; i++) {
                comboDown(call, &combos[i]);
                mcpActDelay(call, human ? rndRange(50, 110) : 25);
                comboUp(call, &combos[i]);
                mcpActDelay(call, human ? rndRange(70, 180) : 25);
            }
        }
        if (repeat > 1)
            mcpActText(call, "Pressed %s, %d times.\n", keys, repeat);
        else
            mcpActText(call, "Pressed %s.\n", keys);
    }
    ok = TRUE;

 out:
    free(combos);
    return ok;
}

/* ---- the type-text tool ---- */

Bool
mcpCompileTypeText(McpCall *call, const JVal *args, Bool human, char *err,
                   size_t errSize)
{
    XkbSrvInfoPtr xkbi = keyboardInfo();
    const JVal *textVal = jsonGet(args, "text");
    const char *layout = jsonStr(args, "layout", NULL);
    int delay = jsonInt(args, "delay_ms", 8);
    const unsigned char *s;
    size_t len, pos;
    KeyPlan *plans;
    unsigned *cps;
    int n = 0, i, j, bad = 0;
    int heldMods[MAX_PLAN_MODS], nHeld = 0;
    JBuf badList;
    Bool capsOn;

    if (!xkbi) {
        snprintf(err, errSize, "The keyboard of the session is not ready.");
        return FALSE;
    }
    if (!textVal || textVal->type != J_STR) {
        snprintf(err, errSize, "`text` is necessary.");
        return FALSE;
    }
    if (layout && strcmp(layout, mcpInputLayout()) != 0) {
        snprintf(err, errSize, "Nothing was typed. The keyboard layout of "
                 "this session is '%s', not '%s'. Leave out `layout`, or "
                 "open a session with that layout.", mcpInputLayout(),
                 layout);
        return FALSE;
    }
    delay = max(0, min(delay, 2000));
    s = (const unsigned char *) textVal->str;
    len = textVal->len;
    if (len == 0) {
        mcpActText(call, "Typed nothing: `text` is empty.\n");
        return TRUE;
    }

    plans = calloc(len, sizeof(KeyPlan));
    cps = calloc(len, sizeof(unsigned));
    if (!plans || !cps) {
        free(plans);
        free(cps);
        snprintf(err, errSize, "Out of memory.");
        return FALSE;
    }

    /* first, find a key for each character. Type nothing if one is
       missing: half a command is more dangerous than no command */
    jbInit(&badList);
    for (pos = 0; pos < len;) {
        unsigned cp = 0xfffd;
        int clen = utf8Decode(s + pos, len - pos, &cp);

        if (clen == 0) {
            clen = 1;
            cp = 0xfffd;
        }
        /* CR LF is one Return */
        if (cp == '\r' && pos + 1 < len && s[pos + 1] == '\n') {
            pos += 1;
            continue;
        }
        if (n >= MAX_TEXT_CHARS) {
            free(plans);
            free(cps);
            jbFree(&badList);
            snprintf(err, errSize, "Nothing was typed. `text` can have %d "
                     "characters.", MAX_TEXT_CHARS);
            return FALSE;
        }
        if (!planChar(xkbi, cp, &plans[n])) {
            if (bad++ < 8) {
                if (cp >= 0x20 && cp != 0xfffd)
                    jbPrintf(&badList, "%s'%.*s' (U+%04X, character %d)",
                             bad > 1 ? ", " : "", clen, s + pos, cp, n + 1);
                else
                    jbPrintf(&badList, "%sU+%04X (character %d)",
                             bad > 1 ? ", " : "", cp, n + 1);
            }
        }
        cps[n++] = cp;
        pos += (size_t) clen;
    }
    if (bad) {
        snprintf(err, errSize, "Nothing was typed. %d character%s not on "
                 "the keyboard layout '%s' of this session: %s%s.", bad,
                 bad > 1 ? "s are" : " is", mcpInputLayout(),
                 badList.data ? badList.data : "", bad > 8 ? ", ..." : "");
        free(plans);
        free(cps);
        jbFree(&badList);
        return FALSE;
    }
    jbFree(&badList);

    /* text for no window is lost: stop before the first key */
    mcpActFn(call, mcpFocusRequire, NULL);

    /* Caps Lock turns the letters around: switch it off first */
    capsOn = (xkbi->state.locked_mods & LockMask) != 0;
    if (capsOn) {
        KeyPlan caps;

        if (planKeysym(xkbi, KS_Caps_Lock, 0, TRUE, &caps)) {
            mcpActKey(call, caps.keycode, TRUE);
            mcpActDelay(call, 20);
            mcpActKey(call, caps.keycode, FALSE);
            mcpActDelay(call, 40);
        }
    }

    for (i = 0; i < n; i++) {
        const KeyPlan *p = &plans[i];
        int hold, gap;

        /* release the modifiers that this character does not use */
        for (j = nHeld - 1; j >= 0; j--) {
            int k;
            Bool need = FALSE;

            for (k = 0; k < p->nMods; k++)
                if (p->modKeys[k] == heldMods[j])
                    need = TRUE;
            if (!need) {
                mcpActKey(call, heldMods[j], FALSE);
                heldMods[j] = heldMods[--nHeld];
            }
        }
        for (j = 0; j < p->nMods; j++) {
            int k;
            Bool have = FALSE;

            for (k = 0; k < nHeld; k++)
                if (heldMods[k] == p->modKeys[j])
                    have = TRUE;
            if (!have) {
                mcpActKey(call, p->modKeys[j], TRUE);
                heldMods[nHeld++] = p->modKeys[j];
            }
        }

        if (human) {
            hold = rndRange(30, 80);
            gap = rndRange(40, 160);
            /* a person stops for a moment between words */
            if ((cps[i] == ' ' || cps[i] == '\n') && rnd() % 4 == 0)
                gap += rndRange(120, 380);
        }
        else {
            /* never 0: the X server must read its event queue between
               the keys, or the queue gets full */
            hold = max(1, delay / 2);
            gap = max(1, delay - hold);
        }
        mcpActKey(call, p->keycode, TRUE);
        mcpActDelay(call, hold);
        mcpActKey(call, p->keycode, FALSE);
        mcpActDelay(call, gap);
    }
    for (j = nHeld - 1; j >= 0; j--)
        mcpActKey(call, heldMods[j], FALSE);

    mcpActText(call, "Typed %d character%s.%s\n", n, n == 1 ? "" : "s",
               capsOn ? " Caps Lock was on: it is off now." : "");
    free(plans);
    free(cps);
    return TRUE;
}

/* ---- the mouse tools ---- */

static Bool
parseButton(const JVal *args, int *button, char *err, size_t errSize)
{
    const JVal *v = jsonGet(args, "button");

    *button = 1;
    if (!v)
        return TRUE;
    if (v->type == J_STR) {
        if (!strcmp(v->str, "left"))
            *button = 1;
        else if (!strcmp(v->str, "middle"))
            *button = 2;
        else if (!strcmp(v->str, "right"))
            *button = 3;
        else
            goto bad;
        return TRUE;
    }
    if (v->type == J_NUM && v->num >= 1 && v->num <= 3) {
        *button = (int) v->num;
        return TRUE;
    }
 bad:
    snprintf(err, errSize, "`button` must be left, middle or right.");
    return FALSE;
}

static const char *
buttonName(int button)
{
    return button == 1 ? "left" : button == 2 ? "middle" : "right";
}

static Bool
checkPoint(int x, int y, const char *what, char *err, size_t errSize)
{
    if (x < 0 || y < 0 || x >= mcpScreenWidth() || y >= mcpScreenHeight()) {
        snprintf(err, errSize, "%s (%d, %d) is outside the screen. The "
                 "screen is %dx%d: x is 0 to %d, y is 0 to %d.", what, x, y,
                 mcpScreenWidth(), mcpScreenHeight(), mcpScreenWidth() - 1,
                 mcpScreenHeight() - 1);
        return FALSE;
    }
    return TRUE;
}

/** Read x and y. Both or none. */
static Bool
parseXY(const JVal *args, Bool required, Bool *has, int *x, int *y,
        char *err, size_t errSize)
{
    const JVal *vx = jsonGet(args, "x"), *vy = jsonGet(args, "y");

    *has = FALSE;
    if (!vx && !vy) {
        if (required) {
            snprintf(err, errSize, "`x` and `y` are necessary.");
            return FALSE;
        }
        return TRUE;
    }
    if (!vx || !vy || vx->type != J_NUM || vy->type != J_NUM) {
        snprintf(err, errSize, "Give `x` and `y` together, as numbers.");
        return FALSE;
    }
    *x = jsonInt(args, "x", 0);
    *y = jsonInt(args, "y", 0);
    *has = TRUE;
    return checkPoint(*x, *y, "The point", err, errSize);
}

/** Read "shift+ctrl" into key codes. */
static Bool
parseModifiers(const JVal *args, int *keys, int *n, char *err,
               size_t errSize)
{
    XkbSrvInfoPtr xkbi = keyboardInfo();
    const char *mods = jsonStr(args, "modifiers", NULL);
    Combo combo;
    int i;

    *n = 0;
    if (!mods || !*mods)
        return TRUE;
    if (!xkbi) {
        snprintf(err, errSize, "The keyboard of the session is not ready.");
        return FALSE;
    }
    if (!parseCombo(xkbi, mods, strlen(mods), &combo, err, errSize))
        return FALSE;
    for (i = 0; i < combo.nKeys; i++)
        keys[(*n)++] = combo.keys[i].keycode;
    return TRUE;
}

static void
modsDown(McpCall *call, const int *keys, int n)
{
    int i;

    for (i = 0; i < n; i++)
        mcpActKey(call, keys[i], TRUE);
    if (n)
        mcpActDelay(call, 20);
}

static void
modsUp(McpCall *call, const int *keys, int n)
{
    int i;

    if (n)
        mcpActDelay(call, 20);
    for (i = n - 1; i >= 0; i--)
        mcpActKey(call, keys[i], FALSE);
}

/**
 * Move the pointer to a point.
 * Not human and no duration: one jump. Else a path with small steps; a
 * person moves the mouse along a curve, fast in the middle.
 */
static void
emitMove(McpCall *call, int x, int y, Bool human, int durationMs)
{
    int cx, cy, steps, total, i;
    double dist, bend, mx, my;

    mcpPlanPointer(call, &cx, &cy);
    dist = hypot((double) (x - cx), (double) (y - cy));
    if ((!human && durationMs <= 0) || dist < 2.0) {
        mcpActMotion(call, x, y);
        return;
    }

    if (human) {
        steps = max(6, min((int) (dist / 10.0), 80));
        total = durationMs > 0 ? durationMs :
            max(150, min((int) (150 + dist * 0.8), 900));
        bend = dist * (rndRange(-100, 100) / 100.0) * 0.15;
    }
    else {
        steps = max(4, min((int) (dist / 16.0), 40));
        total = durationMs;
        bend = 0;
    }
    /* control point of the curve: the middle, moved to one side */
    mx = (cx + x) / 2.0 - (y - cy) / dist * bend;
    my = (cy + y) / 2.0 + (x - cx) / dist * bend;

    for (i = 1; i <= steps; i++) {
        double t = (double) i / steps;
        double e = human ? t * t * (3.0 - 2.0 * t) : t;
        double px = (1 - e) * (1 - e) * cx + 2 * (1 - e) * e * mx + e * e * x;
        double py = (1 - e) * (1 - e) * cy + 2 * (1 - e) * e * my + e * e * y;
        double rx = floor(px + 0.5), ry = floor(py + 0.5);
        int ix = max(0, min((int) rx, mcpScreenWidth() - 1));
        int iy = max(0, min((int) ry, mcpScreenHeight() - 1));

        if (i == steps) {
            ix = x;
            iy = y;
        }
        mcpActDelay(call, max(1, total / steps));
        mcpActMotion(call, ix, iy);
    }
}

Bool
mcpCompileMouse(McpCall *call, const char *tool, const JVal *args,
                Bool human, char *err, size_t errSize)
{
    int x = 0, y = 0, button = 1, modKeys[MAX_COMBO_KEYS], nMods = 0;
    Bool has = FALSE;

    if (!strcmp(tool, "mouse-move")) {
        if (!parseXY(args, TRUE, &has, &x, &y, err, errSize))
            return FALSE;
        emitMove(call, x, y, human, 0);
        mcpActText(call, "The pointer is at (%d, %d).\n", x, y);
        return TRUE;
    }

    if (!strcmp(tool, "mouse-click")) {
        int count = jsonInt(args, "count", 1), i;

        if (!parseXY(args, FALSE, &has, &x, &y, err, errSize) ||
            !parseButton(args, &button, err, errSize) ||
            !parseModifiers(args, modKeys, &nMods, err, errSize))
            return FALSE;
        if (count < 1 || count > 3) {
            snprintf(err, errSize, "`count` must be 1, 2 or 3.");
            return FALSE;
        }
        if (has)
            emitMove(call, x, y, human, 0);
        else
            mcpPlanPointer(call, &x, &y);
        mcpActDelay(call, human ? rndRange(80, 160) : 20);
        modsDown(call, modKeys, nMods);
        for (i = 0; i < count; i++) {
            if (i > 0)
                mcpActDelay(call, human ? rndRange(70, 110) : 60);
            mcpActButton(call, button, TRUE);
            mcpActDelay(call, human ? rndRange(50, 100) : 35);
            mcpActButton(call, button, FALSE);
        }
        modsUp(call, modKeys, nMods);
        mcpActText(call, "%s with the %s button at (%d, %d).\n",
                   count == 1 ? "Clicked" : count == 2 ? "Double-clicked" :
                   "Triple-clicked", buttonName(button), x, y);
        return TRUE;
    }

    if (!strcmp(tool, "mouse-drag")) {
        int from[2], to[2];
        int duration = jsonInt(args, "duration_ms", 300);

        if (!jsonInts(jsonGet(args, "from"), from, 2) ||
            !jsonInts(jsonGet(args, "to"), to, 2)) {
            snprintf(err, errSize, "`from` and `to` must be [x, y].");
            return FALSE;
        }
        if (!checkPoint(from[0], from[1], "`from`", err, errSize) ||
            !checkPoint(to[0], to[1], "`to`", err, errSize) ||
            !parseButton(args, &button, err, errSize) ||
            !parseModifiers(args, modKeys, &nMods, err, errSize))
            return FALSE;
        duration = max(50, min(duration, 10000));

        emitMove(call, from[0], from[1], human, 0);
        mcpActDelay(call, human ? rndRange(80, 160) : 40);
        modsDown(call, modKeys, nMods);
        mcpActButton(call, button, TRUE);
        mcpActDelay(call, human ? rndRange(90, 160) : 80);
        emitMove(call, to[0], to[1], human, duration);
        mcpActDelay(call, human ? rndRange(90, 160) : 80);
        mcpActButton(call, button, FALSE);
        modsUp(call, modKeys, nMods);
        mcpActText(call, "Dragged with the %s button from (%d, %d) to "
                   "(%d, %d).\n", buttonName(button), from[0], from[1],
                   to[0], to[1]);
        return TRUE;
    }

    if (!strcmp(tool, "mouse-button")) {
        const char *action = jsonStr(args, "action", "");
        Bool down = !strcmp(action, "down");

        if (!down && strcmp(action, "up") != 0) {
            snprintf(err, errSize, "`action` must be down or up.");
            return FALSE;
        }
        if (!parseXY(args, FALSE, &has, &x, &y, err, errSize) ||
            !parseButton(args, &button, err, errSize))
            return FALSE;
        if (has) {
            emitMove(call, x, y, human, 0);
            mcpActDelay(call, human ? rndRange(80, 160) : 30);
        }
        else {
            mcpPlanPointer(call, &x, &y);
        }
        mcpActButton(call, button, down);
        mcpActText(call, "The %s button is %s at (%d, %d).%s\n",
                   buttonName(button), down ? "down" : "up", x, y,
                   down ? " It stays down until mouse-button up." : "");
        return TRUE;
    }

    if (!strcmp(tool, "mouse-wheel")) {
        int dy = jsonInt(args, "dy", 0), dx = jsonInt(args, "dx", 0), i;

        if (!parseXY(args, FALSE, &has, &x, &y, err, errSize))
            return FALSE;
        if ((dx == 0 && dy == 0) || abs(dx) > 100 || abs(dy) > 100) {
            snprintf(err, errSize, "Give `dy` or `dx`: wheel steps from "
                     "-100 to 100, not 0.");
            return FALSE;
        }
        if (has) {
            emitMove(call, x, y, human, 0);
            mcpActDelay(call, human ? rndRange(80, 160) : 30);
        }
        else {
            mcpPlanPointer(call, &x, &y);
        }
        /* X has no wheel: the wheel is the buttons 4 to 7 */
        for (i = 0; i < abs(dy); i++) {
            mcpActButton(call, dy > 0 ? 5 : 4, TRUE);
            mcpActButton(call, dy > 0 ? 5 : 4, FALSE);
            mcpActDelay(call, human ? rndRange(40, 90) : 12);
        }
        for (i = 0; i < abs(dx); i++) {
            mcpActButton(call, dx > 0 ? 7 : 6, TRUE);
            mcpActButton(call, dx > 0 ? 7 : 6, FALSE);
            mcpActDelay(call, human ? rndRange(40, 90) : 12);
        }
        mcpActText(call, "Turned the wheel at (%d, %d): dy=%d dx=%d.\n",
                   x, y, dy, dx);
        return TRUE;
    }

    snprintf(err, errSize, "Unknown tool: %s.", tool);
    return FALSE;
}

void
mcpInputDescribe(JBuf *out)
{
    static const char *const modNames[8] = {
        "Shift", "CapsLock", "Control", "Alt", "NumLock", "Mod3", "Super",
        "AltGr"
    };
    XkbSrvInfoPtr xkbi = keyboardInfo();
    Bool any = FALSE;
    int i;

    jbPuts(out, "Buttons down:");
    for (i = 1; i <= 3; i++) {
        if (sdlInputButtons() & (1UL << (i - 1))) {
            jbPrintf(out, " %s", buttonName(i));
            any = TRUE;
        }
    }
    jbPuts(out, any ? ".\n" : " none.\n");

    if (xkbi) {
        unsigned mods = xkbi->state.mods;

        any = FALSE;
        jbPuts(out, "Modifier keys active:");
        for (i = 0; i < 8; i++) {
            if (mods & (1u << i)) {
                jbPrintf(out, " %s", modNames[i]);
                any = TRUE;
            }
        }
        jbPuts(out, any ? ".\n" : " none.\n");
    }
}
