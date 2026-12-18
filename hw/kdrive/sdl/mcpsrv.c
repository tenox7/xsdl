/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - the session side: the agent socket of an X server, and the
 * tool calls that run in it.
 *
 * The X server has one thread and must not stop for an agent. Thus each
 * tool call becomes a list of small actions (key down, pointer move, delay,
 * wait, screenshot). The block handler runs the actions that are due and
 * tells the server when to wake up for the next one.
 */
#include "mcpint.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "dix/dix_priv.h"
#include "os/auth.h"

#include "inputstr.h"
#include "mipointer.h"
#include "opaque.h"

#define RESULT_PREFIX "{\"jsonrpc\":\"2.0\",\"id\":"
#define MAX_EVENTS    64
#define PROGRESS_MS   5000
#define MAX_ACTIONS   400000
#define MAX_STEPS     100
#define MAX_LINE      (4 * 1024 * 1024)
#define MAX_CONNS     16
#define MAX_CALLS     64      /* at the same time, for one connection */
#define INPUT_QUEUE_MS 10

typedef enum {
    A_KEY, A_MOTION, A_BUTTON, A_DELAY, A_TEXT, A_STEP, A_WAIT_BEGIN,
    A_WAIT, A_FN
} ActType;

typedef struct {
    ActType type;
    int a, b;
    McpWait *wait;              /* A_WAIT owns it, A_WAIT_BEGIN borrows it */
    McpFn fn;
    const JVal *args;
    char *text;                 /* A_TEXT, A_STEP */
    Bool shot;                  /* A_WAIT: screenshot at the end */
} Action;

typedef struct McpConn McpConn;

struct McpCall {
    McpConn *conn;
    char *id;                   /* JSON text of the request id */
    char *progressToken;        /* JSON text, or NULL */
    char *line;                 /* the request; `msg` points into it */
    JVal *msg;
    Action *acts;
    int nActs, capActs, cur;
    Bool noMemory;
    Bool delaying;
    CARD32 wakeAt;
    CARD32 lastProgress;
    McpWait *activeWait;
    JBuf content, text;
    int nItems;
    Bool isError;
    int planX, planY;
    int step, nSteps;
    /* calls that use the keyboard or the mouse run one after the other,
       in the sequence of their arrival. If a client sends two of them at
       the same time, the keys of one must not go between the keys of the
       other. */
    unsigned long seq;
    Bool hasInput, inputTurn;
    McpCall *next;
};

struct McpConn {
    int fd;
    Bool dead;
    JBuf in, out;
    size_t outPos;
    unsigned long lastEvent;
    McpCall *calls;
    McpConn *next;
};

typedef struct {
    unsigned long seq;
    CARD32 time;
    char text[240];
} Event;

McpSessionOptions mcpSessionOptions;

static int listenFd = -1;
static char socketPath[128];
static McpConn *conns;
static Event events[MAX_EVENTS];
static unsigned long eventSeq;
static unsigned long callSeq;
static Bool inputPosted;

/* ---- events ---- */

void
mcpEvent(const char *fmt, ...)
{
    Event *e, *last;
    char text[240];
    va_list args;

    if (!mcpSessionOptions.name)
        return;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);

    /* the same thing again and again (a bell): say it one time */
    if (eventSeq > 0) {
        last = &events[(eventSeq - 1) % MAX_EVENTS];
        if (strcmp(last->text, text) == 0 &&
            GetTimeInMillis() - last->time < 2000)
            return;
    }
    e = &events[eventSeq % MAX_EVENTS];
    e->seq = ++eventSeq;
    e->time = GetTimeInMillis();
    snprintf(e->text, sizeof(e->text), "%s", text);
}

static void
eventsSince(McpConn *conn, JBuf *out)
{
    CARD32 now = GetTimeInMillis();
    unsigned long seq = conn->lastEvent;

    if (eventSeq > seq + MAX_EVENTS)
        seq = eventSeq - MAX_EVENTS;
    if (seq < eventSeq)
        jbPuts(out, "Since your last call:\n");
    for (; seq < eventSeq; seq++) {
        const Event *e = &events[seq % MAX_EVENTS];

        jbPrintf(out, "- %.1f s ago: %s\n", (now - e->time) / 1000.0, e->text);
    }
    conn->lastEvent = eventSeq;
}

/* ---- results ---- */

static void
flushText(McpCall *call)
{
    if (call->text.len == 0)
        return;
    if (call->nItems++)
        jbPutc(&call->content, ',');
    jbPuts(&call->content, "{\"type\":\"text\",\"text\":");
    jbStringN(&call->content, call->text.data, call->text.len);
    jbPutc(&call->content, '}');
    jbReset(&call->text);
}

void
mcpText(McpCall *call, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    jbVPrintf(&call->text, fmt, args);
    va_end(args);
}

void
mcpFail(McpCall *call, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    jbVPrintf(&call->text, fmt, args);
    va_end(args);
    call->isError = TRUE;
}

void
mcpImage(McpCall *call, const uint8_t *png, size_t len)
{
    flushText(call);
    if (call->nItems++)
        jbPutc(&call->content, ',');
    jbPuts(&call->content, "{\"type\":\"image\",\"data\":\"");
    jbBase64(&call->content, png, len);
    jbPuts(&call->content, "\",\"mimeType\":\"image/png\"}");
}

/* ---- connection output ---- */

static void connNotify(int fd, int ready, void *data);

static void
connFlush(McpConn *conn)
{
    if (conn->dead)
        return;
    while (conn->outPos < conn->out.len) {
        ssize_t w = write(conn->fd, conn->out.data + conn->outPos,
                          conn->out.len - conn->outPos);

        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* the agent reads slowly: go on when there is room */
                SetNotifyFd(conn->fd, connNotify,
                            X_NOTIFY_READ | X_NOTIFY_WRITE, conn);
                return;
            }
            return;             /* the read side will see the error */
        }
        conn->outPos += (size_t) w;
    }
    jbReset(&conn->out);
    conn->outPos = 0;
    SetNotifyFd(conn->fd, connNotify, X_NOTIFY_READ, conn);
}

static void
connSend(McpConn *conn, const char *data, size_t len)
{
    if (conn->dead)
        return;
    jbPut(&conn->out, data, len);
    jbPutc(&conn->out, '\n');
    connFlush(conn);
}

/* ---- calls ---- */

static Action *
addAct(McpCall *call, ActType type)
{
    Action *a;

    if (call->nActs >= MAX_ACTIONS) {
        call->noMemory = TRUE;
        return NULL;
    }
    if (call->nActs == call->capActs) {
        int cap = call->capActs ? call->capActs * 2 : 32;
        Action *acts = realloc(call->acts, (size_t) cap * sizeof(Action));

        if (!acts) {
            call->noMemory = TRUE;
            return NULL;
        }
        call->acts = acts;
        call->capActs = cap;
    }
    a = &call->acts[call->nActs++];
    memset(a, 0, sizeof(*a));
    a->type = type;
    return a;
}

void
mcpActKey(McpCall *call, int keycode, Bool down)
{
    Action *a = addAct(call, A_KEY);

    call->hasInput = TRUE;
    if (a) {
        a->a = keycode;
        a->b = down;
    }
}

void
mcpActMotion(McpCall *call, int x, int y)
{
    Action *a = addAct(call, A_MOTION);

    call->hasInput = TRUE;
    if (a) {
        a->a = x;
        a->b = y;
    }
    call->planX = x;
    call->planY = y;
}

void
mcpActButton(McpCall *call, int button, Bool down)
{
    Action *a = addAct(call, A_BUTTON);

    call->hasInput = TRUE;
    if (a) {
        a->a = button;
        a->b = down;
    }
}

void
mcpActDelay(McpCall *call, int ms)
{
    Action *a;

    if (ms <= 0)
        return;
    a = addAct(call, A_DELAY);
    if (a)
        a->a = ms;
}

void
mcpActText(McpCall *call, const char *fmt, ...)
{
    Action *a = addAct(call, A_TEXT);
    va_list args;
    JBuf b;

    if (!a)
        return;
    jbInit(&b);
    va_start(args, fmt);
    jbVPrintf(&b, fmt, args);
    va_end(args);
    a->text = b.data;           /* the action owns the buffer now */
}

void
mcpPlanPointer(McpCall *call, int *x, int *y)
{
    *x = call->planX;
    *y = call->planY;
}

static void
callFree(McpCall *call)
{
    int i;

    for (i = 0; i < call->nActs; i++) {
        if (call->acts[i].type == A_WAIT)
            mcpWaitFree(call->acts[i].wait);
        free(call->acts[i].text);
    }
    free(call->acts);
    jbFree(&call->content);
    jbFree(&call->text);
    jsonFree(call->msg);
    free(call->line);
    free(call->id);
    free(call->progressToken);
    free(call);
}

static void
callUnlink(McpCall *call)
{
    McpCall **pp;

    for (pp = &call->conn->calls; *pp; pp = &(*pp)->next) {
        if (*pp == call) {
            *pp = call->next;
            return;
        }
    }
}

/** Send the result and remove the call. */
static void
callFinish(McpCall *call)
{
    McpConn *conn = call->conn;
    JBuf b, ev;

    jbInit(&b);
    jbInit(&ev);
    eventsSince(conn, &ev);
    flushText(call);

    jbPrintf(&b, RESULT_PREFIX "%s,\"result\":{\"content\":[", call->id);
    if (ev.len) {
        jbPuts(&b, "{\"type\":\"text\",\"text\":");
        jbStringN(&b, ev.data, ev.len);
        jbPutc(&b, '}');
        if (call->nItems)
            jbPutc(&b, ',');
    }
    if (call->nItems)
        jbPut(&b, call->content.data, call->content.len);
    else if (!ev.len)
        jbPuts(&b, "{\"type\":\"text\",\"text\":\"ok\"}");
    jbPrintf(&b, "],\"isError\":%s}}", call->isError ? "true" : "false");

    if (b.failed || call->content.failed) {
        jbReset(&b);
        jbPrintf(&b, RESULT_PREFIX "%s,\"result\":{\"content\":[{\"type\":"
                 "\"text\",\"text\":\"Out of memory for the result.\"}],"
                 "\"isError\":true}}", call->id);
    }
    connSend(conn, b.data, b.len);
    jbFree(&b);
    jbFree(&ev);

    callUnlink(call);
    callFree(call);
}

/** Stop a call with no answer (the agent cancelled it, or went away). */
static void
callAbort(McpCall *call)
{
    callUnlink(call);
    callFree(call);
    /* do not leave a key or a button down for ever */
    mcpInputReleaseAll();
}

static void
sendProgress(McpCall *call, McpWait *wait, CARD32 now)
{
    JBuf b, msg;

    if (!call->progressToken || now - call->lastProgress < PROGRESS_MS)
        return;
    call->lastProgress = now;

    jbInit(&b);
    jbInit(&msg);
    mcpWaitProgress(wait, now, &msg);
    jbPrintf(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\","
             "\"params\":{\"progressToken\":%s,\"progress\":%lu,"
             "\"message\":", call->progressToken,
             (unsigned long) (now / 1000));
    jbStringN(&b, msg.data ? msg.data : "", msg.len);
    jbPuts(&b, "}}");
    connSend(call->conn, b.data, b.len);
    jbFree(&b);
    jbFree(&msg);
}

/**
 * Run the actions that are due.
 * Returns the time in ms to the next action, or -1 if the call is done
 * (the call is freed then).
 */
/** TRUE if a call that came first still uses the keyboard or the mouse. */
static Bool
inputBusy(const McpCall *call)
{
    const McpConn *conn;
    const McpCall *c;

    for (conn = conns; conn; conn = conn->next)
        for (c = conn->calls; c; c = c->next)
            if (c != call && c->hasInput && c->seq < call->seq)
                return TRUE;
    return FALSE;
}

static int
callRun(McpCall *call, CARD32 now)
{
    if (call->hasInput && !call->inputTurn) {
        if (inputBusy(call))
            return INPUT_QUEUE_MS;
        call->inputTurn = TRUE;
        /* the wait of `then` and the progress time start now */
        call->lastProgress = now;
    }

    while (call->cur < call->nActs) {
        Action *a = &call->acts[call->cur];

        switch (a->type) {
        case A_KEY:
            mcpInputKey(a->a, a->b);
            break;
        case A_MOTION:
            mcpInputMotion(a->a, a->b);
            break;
        case A_BUTTON:
            mcpInputButton(a->a, a->b);
            break;
        case A_DELAY:
            if (!call->delaying) {
                call->delaying = TRUE;
                call->wakeAt = now + (CARD32) a->a;
            }
            if ((int) (call->wakeAt - now) > 0)
                return (int) (call->wakeAt - now);
            call->delaying = FALSE;
            break;
        case A_TEXT:
            mcpText(call, "%s", a->text);
            break;
        case A_STEP:
            call->step = a->a;
            mcpText(call, "[step %d: %s]\n", a->a, a->text);
            break;
        case A_WAIT_BEGIN:
            mcpWaitBegin(a->wait, now);
            call->activeWait = a->wait;
            break;
        case A_WAIT: {
            int left = 1;
            int r = mcpWaitCheck(a->wait, now, &left);
            JBuf b;

            call->activeWait = a->wait;
            if (r == MCP_WAIT_PENDING) {
                sendProgress(call, a->wait, now);
                /* wake up for the next progress message, too */
                if (call->progressToken) {
                    int next = (int) (call->lastProgress + PROGRESS_MS - now);

                    left = min(left, max(next, 1));
                }
                return left;
            }
            call->activeWait = NULL;
            jbInit(&b);
            mcpWaitDescribe(a->wait, r, now, &b);
            mcpText(call, "%s\n", b.data ? b.data : "");
            jbFree(&b);
            if (a->shot)
                mcpScreenshotAfterWait(call, a->args);
            if (r == MCP_WAIT_TIMEOUT) {
                call->isError = TRUE;
                goto stop;
            }
            break;
        }
        case A_FN:
            a->fn(call, a->args);
            if (call->isError)
                goto stop;
            break;
        }
        call->cur++;
    }
    callFinish(call);
    return -1;

 stop:
    if (call->nSteps > 0 && call->step < call->nSteps)
        mcpText(call, "Stopped at step %d of %d. The steps after it did "
                "not run.\n", call->step, call->nSteps);
    callFinish(call);
    return -1;
}

void
mcpSrvScreenChanged(const BoxRec *rects, int n, CARD32 now)
{
    McpConn *conn;
    McpCall *call;

    for (conn = conns; conn; conn = conn->next)
        for (call = conn->calls; call; call = call->next)
            if (call->activeWait)
                mcpWaitNote(call->activeWait, rects, n, now);
}

void
mcpActFn(McpCall *call, McpFn fn, const JVal *args)
{
    Action *a = addAct(call, A_FN);

    if (a) {
        a->fn = fn;
        a->args = args;
    }
}

/* ---- from a tool call to actions ---- */

static void
addFn(McpCall *call, McpFn fn, const JVal *args)
{
    Action *a = addAct(call, A_FN);

    if (a) {
        a->fn = fn;
        a->args = args;
    }
}

static Bool
addWait(McpCall *call, McpWait *wait, Bool shot, const JVal *shotArgs)
{
    Action *a = addAct(call, A_WAIT);

    if (!a) {
        mcpWaitFree(wait);
        return FALSE;
    }
    a->wait = wait;
    a->shot = shot;
    a->args = shotArgs;
    return TRUE;
}

/** Read the `then` argument of an input tool. */
static Bool
parseThen(const JVal *then, McpWait **wait, Bool *shot, const JVal **shotArgs,
          char *err, size_t errSize)
{
    *wait = NULL;
    *shot = TRUE;
    *shotArgs = NULL;

    if (!then || then->type == J_NULL ||
        (then->type == J_BOOL && then->num == 0))
        return TRUE;

    if (then->type == J_BOOL) {
        *wait = mcpWaitParse(NULL, "stable", 10, 500, err, errSize);
    }
    else if (then->type == J_STR) {
        *wait = mcpWaitParse(NULL, then->str, 10, 500, err, errSize);
    }
    else if (then->type == J_OBJ) {
        *wait = mcpWaitParse(then, "stable", 10, 500, err, errSize);
        *shot = jsonBool(then, "screenshot", true);
        *shotArgs = then;
        if (*wait && *shot &&
            !mcpScreenshotCheck(then, TRUE, err, errSize)) {
            mcpWaitFree(*wait);
            *wait = NULL;
        }
    }
    else {
        snprintf(err, errSize, "`then` must be true, an `until` value or "
                 "an object.");
    }
    return *wait != NULL;
}

static Bool
compileTool(McpCall *call, const char *name, const JVal *args, Bool inSteps,
            char *err, size_t errSize)
{
    const McpToolDef *tool = mcpFindTool(name);

    if (!tool) {
        snprintf(err, errSize, "Unknown tool: %s.", name ? name : "(none)");
        return FALSE;
    }
    if (tool->flags & MCP_TOOL_HUB) {
        snprintf(err, errSize, "%s cannot run %s.", name,
                 inSteps ? "in `steps`" : "in a session");
        return FALSE;
    }
    if (args && args->type == J_NULL)
        args = NULL;
    if (args && args->type != J_OBJ) {
        snprintf(err, errSize, "The arguments of %s must be an object.",
                 name);
        return FALSE;
    }

    if (tool->flags & MCP_TOOL_INPUT) {
        Bool human = jsonBool(args, "human", false) || mcpRecording();
        const JVal *shotArgs;
        McpWait *wait;
        Action *begin = NULL;
        Bool shot, ok;

        if (!parseThen(jsonGet(args, "then"), &wait, &shot, &shotArgs, err,
                       errSize) && err[0])
            return FALSE;
        if (wait) {
            /* the wait must see the changes that the input makes */
            begin = addAct(call, A_WAIT_BEGIN);
            if (begin)
                begin->wait = wait;
        }

        if (!strcmp(name, "key"))
            ok = mcpCompileKey(call, args, human, err, errSize);
        else if (!strcmp(name, "type-text"))
            ok = mcpCompileTypeText(call, args, human, err, errSize);
        else
            ok = mcpCompileMouse(call, name, args, human, err, errSize);

        if (!ok) {
            if (begin)
                begin->wait = NULL;
            mcpWaitFree(wait);
            return FALSE;
        }
        if (wait && !addWait(call, wait, shot, shotArgs))
            return TRUE;        /* noMemory is set */
        return TRUE;
    }

    if (!strcmp(name, "wait-screen")) {
        McpWait *wait = mcpWaitParse(args, "change-then-stable", 30, 800,
                                     err, errSize);
        Bool shot = jsonBool(args, "screenshot", false);
        Action *begin;

        if (!wait)
            return FALSE;
        if (shot && !mcpScreenshotCheck(args, TRUE, err, errSize)) {
            mcpWaitFree(wait);
            return FALSE;
        }
        begin = addAct(call, A_WAIT_BEGIN);
        if (begin)
            begin->wait = wait;
        addWait(call, wait, shot, args);
        return TRUE;
    }

    if (!strcmp(name, "screenshot")) {
        if (!mcpScreenshotCheck(args, FALSE, err, errSize))
            return FALSE;
        addFn(call, mcpScreenshotTool, args);
    }
    else if (!strcmp(name, "frames")) {
        addFn(call, mcpFramesTool, args);
    }
    else if (!strcmp(name, "screen-text")) {
        const JVal *r = jsonGet(args, "region");
        BoxRec box;

        if (r && !mcpParseRect(r, &box)) {
            snprintf(err, errSize, "`region` must be [x, y, width, height].");
            return FALSE;
        }
        addFn(call, mcpScreenTextTool, args);
    }
    else if (!strcmp(name, "screen-layout")) {
        addFn(call, mcpLayoutTool, args);
    }
    else if (!strcmp(name, "pointer-locate")) {
        addFn(call, mcpPointerLocateTool, args);
    }
    else if (!strcmp(name, "session-info")) {
        addFn(call, mcpSessionInfoTool, args);
    }
    else if (!strcmp(name, "record")) {
        if (!mcpRecordCheck(args, err, errSize))
            return FALSE;
        addFn(call, mcpRecordTool, args);
    }
    else if (!strcmp(name, "steps")) {
        const JVal *steps = jsonGet(args, "steps");
        const JVal *step;
        int n = jsonCount(steps), i = 0;

        if (inSteps) {
            snprintf(err, errSize, "`steps` cannot be inside `steps`.");
            return FALSE;
        }
        if (!steps || steps->type != J_ARR || n < 1 || n > MAX_STEPS) {
            snprintf(err, errSize, "`steps` must be a list of 1 to %d "
                     "steps.", MAX_STEPS);
            return FALSE;
        }
        call->nSteps = n;
        for (step = steps->child; step; step = step->next) {
            const char *stepTool = jsonStr(step, "tool", NULL);
            const JVal *stepArgs = jsonGet(step, "args");
            char stepErr[300] = "";
            Action *a;

            i++;
            if (!stepArgs)
                stepArgs = jsonGet(step, "arguments");
            if (step->type != J_OBJ || !stepTool) {
                snprintf(err, errSize, "Step %d must be an object with "
                         "`tool` and `args`. No step ran.", i);
                return FALSE;
            }
            a = addAct(call, A_STEP);
            if (a) {
                a->a = i;
                a->text = strdup(stepTool);
            }
            if (!compileTool(call, stepTool, stepArgs, TRUE, stepErr,
                             sizeof(stepErr))) {
                snprintf(err, errSize, "Step %d (%s): %s No step ran.", i,
                         stepTool, stepErr);
                return FALSE;
            }
        }
    }
    else {
        snprintf(err, errSize, "Tool %s is not available.", name);
        return FALSE;
    }
    return TRUE;
}

static char *
rawCopy(const JVal *v)
{
    char *s;

    if (!v || v->type == J_NULL)
        return NULL;
    s = malloc(v->rawLen + 1);
    if (s) {
        memcpy(s, v->raw, v->rawLen);
        s[v->rawLen] = 0;
    }
    return s;
}

/** A "tools/call" request. Takes `line` and `msg`. */
static void
callCreate(McpConn *conn, char *line, JVal *msg)
{
    const JVal *params = jsonGet(msg, "params");
    const char *name = jsonStr(params, "name", NULL);
    const JVal *args = jsonGet(params, "arguments");
    McpCall *call = calloc(1, sizeof(McpCall));
    char err[400] = "";

    if (!call) {
        jsonFree(msg);
        free(line);
        return;
    }
    call->conn = conn;
    call->line = line;
    call->msg = msg;
    call->id = rawCopy(jsonGet(msg, "id"));
    call->progressToken = rawCopy(jsonGet(jsonGet(params, "_meta"),
                                          "progressToken"));
    call->lastProgress = GetTimeInMillis();
    call->seq = ++callSeq;
    jbInit(&call->content);
    jbInit(&call->text);
    if (inputInfo.pointer)
        miPointerGetPosition(inputInfo.pointer, &call->planX, &call->planY);
    call->next = conn->calls;
    conn->calls = call;

    if (!call->id) {
        /* a notification has no answer: nothing to run */
        callUnlink(call);
        callFree(call);
        return;
    }

    {
        const McpCall *c;
        int live = 0;

        for (c = conn->calls; c; c = c->next)
            live++;
        if (live > MAX_CALLS) {
            mcpFail(call, "Too many calls run at the same time (%d). Wait "
                    "for the results, or cancel calls.\n", MAX_CALLS);
            callFinish(call);
            return;
        }
    }

    mcpScreenArm(TRUE);

    if (!compileTool(call, name, args, FALSE, err, sizeof(err))) {
        /* nothing ran: drop what was planned */
        call->cur = call->nActs;
        mcpFail(call, "%s\n", err);
        callFinish(call);
        return;
    }
    if (call->noMemory) {
        call->cur = call->nActs;
        mcpFail(call, "The call is too large.\n");
        callFinish(call);
        return;
    }

    mcpRecordLog(name, args);
    callRun(call, GetTimeInMillis());
}

/* ---- connections ---- */

static void
connClose(McpConn *conn)
{
    if (conn->dead)
        return;
    RemoveNotifyFd(conn->fd);
    close(conn->fd);
    conn->fd = -1;
    conn->dead = TRUE;
    while (conn->calls)
        callAbort(conn->calls);
}

static void
replyHello(McpConn *conn, const JVal *msg)
{
    char *id = rawCopy(jsonGet(msg, "id"));
    JBuf b, info;

    jbInit(&b);
    jbInit(&info);
    jbPrintf(&info, "display :%s, %dx%d, depth %d, %s, ", display,
             mcpScreenWidth(), mcpScreenHeight(), mcpScreenDepth(),
             mcpSessionOptions.headless ? "headless" : "in a window");
    if (mcpSessionOptions.host)
        jbPrintf(&info, "XDMCP %s to %s", mcpSessionOptions.mode,
                 mcpSessionOptions.host);
    else if (mcpSessionOptions.mode)
        jbPrintf(&info, "XDMCP %s", mcpSessionOptions.mode);
    else
        jbPuts(&info, "no remote computer (it waits for X clients)");
    /* the agent must know this before it types a password */
    if (defeatAccessControl)
        jbPuts(&info, ", access control is off (-ac: each computer that can "
               "reach this display can read the screen and the keys)");
    jbPrintf(&info, ", pid %ld", (long) getpid());

    jbPrintf(&b, RESULT_PREFIX "%s,\"result\":{\"info\":",
             id ? id : "null");
    jbStringN(&b, info.data, info.len);
    jbPuts(&b, "}}");
    connSend(conn, b.data, b.len);
    jbFree(&b);
    jbFree(&info);
    free(id);
}

static void
connLine(McpConn *conn, const char *text, size_t len)
{
    char *line = malloc(len + 1);
    const char *method;
    JVal *msg;

    if (!line)
        return;
    memcpy(line, text, len);
    line[len] = 0;
    msg = jsonParse(line, len);
    if (!msg) {
        free(line);
        return;
    }
    method = jsonStr(msg, "method", "");

    if (!strcmp(method, "tools/call")) {
        callCreate(conn, line, msg);    /* takes line and msg */
        return;
    }
    if (!strcmp(method, "xsdl/hello")) {
        replyHello(conn, msg);
    }
    else if (!strcmp(method, "xsdl/quit")) {
        sdlRequestQuit();
    }
    else if (!strcmp(method, "notifications/cancelled")) {
        const JVal *req = jsonGet(jsonGet(msg, "params"), "requestId");
        McpCall *call;

        for (call = conn->calls; req && call; call = call->next) {
            if (call->id && strlen(call->id) == req->rawLen &&
                memcmp(call->id, req->raw, req->rawLen) == 0) {
                callAbort(call);
                break;
            }
        }
    }
    jsonFree(msg);
    free(line);
}

static void
connNotify(int fd, int ready, void *data)
{
    McpConn *conn = data;
    char buf[16384];
    size_t from = 0, i;
    Bool eof = FALSE;

    if (conn->dead)
        return;
    if (ready & X_NOTIFY_WRITE)
        connFlush(conn);
    if (!(ready & X_NOTIFY_READ))
        return;

    for (;;) {
        ssize_t r = read(conn->fd, buf, sizeof(buf));

        if (r > 0) {
            jbPut(&conn->in, buf, (size_t) r);
            if (conn->in.len > MAX_LINE || conn->in.failed) {
                eof = TRUE;
                break;
            }
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        eof = TRUE;
        break;
    }

    for (i = 0; i < conn->in.len && !conn->dead; i++) {
        if (conn->in.data[i] == '\n') {
            if (i > from)
                connLine(conn, conn->in.data + from, i - from);
            from = i + 1;
        }
    }
    if (from > 0 && !conn->dead) {
        memmove(conn->in.data, conn->in.data + from, conn->in.len - from);
        conn->in.len -= from;
    }
    if (eof)
        connClose(conn);
}

static void
listenNotify(int fd, int ready, void *data)
{
    McpConn *conn;
    int cfd = accept(listenFd, NULL, NULL);

    if (cfd < 0)
        return;
    if (mcpSrvConnections() >= MAX_CONNS) {
        close(cfd);
        return;
    }
    conn = calloc(1, sizeof(McpConn));
    if (!conn) {
        close(cfd);
        return;
    }
    fcntl(cfd, F_SETFL, fcntl(cfd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(cfd, F_SETFD, FD_CLOEXEC);
    conn->fd = cfd;
    conn->lastEvent = eventSeq;
    jbInit(&conn->in);
    jbInit(&conn->out);
    conn->next = conns;
    conns = conn;
    SetNotifyFd(cfd, connNotify, X_NOTIFY_READ, conn);
}

int
mcpSrvConnections(void)
{
    McpConn *conn;
    int n = 0;

    for (conn = conns; conn; conn = conn->next)
        if (!conn->dead)
            n++;
    return n;
}

void
mcpSrvBlockHandler(void *timeout)
{
    CARD32 now;
    McpConn *conn, **pp;
    int next, r;

    if (listenFd < 0)
        return;

    now = GetTimeInMillis();
    next = mcpScreenTick(now);
    r = mcpRecordTick(now);
    if (r >= 0 && (next < 0 || r < next))
        next = r;
    r = mcpTextTick(now);
    if (r >= 0 && (next < 0 || r < next))
        next = r;

    for (conn = conns; conn; conn = conn->next) {
        McpCall *call = conn->calls, *nextCall;

        for (; call; call = nextCall) {
            nextCall = call->next;
            r = callRun(call, now);
            if (r >= 0 && (next < 0 || r < next))
                next = r;
        }
    }

    for (pp = &conns; *pp;) {
        conn = *pp;
        if (conn->dead) {
            *pp = conn->next;
            jbFree(&conn->in);
            jbFree(&conn->out);
            free(conn);
        }
        else {
            pp = &conn->next;
        }
    }
    /* no agent: do not copy and compare the screen */
    if (!conns && !mcpRecording())
        mcpScreenArm(FALSE);

    /* the X server must read the new input events before it sleeps */
    if (inputPosted) {
        inputPosted = FALSE;
        next = 0;
    }
    if (next >= 0)
        AdjustWaitForDelay(timeout, next);
}

void
mcpSrvInputPosted(void)
{
    inputPosted = TRUE;
}

Bool
mcpSrvInit(ScreenPtr pScreen)
{
    struct sockaddr_un addr;
    int fd, probe;

    if (!mcpSessionOptions.name || listenFd >= 0)
        return TRUE;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!mcpSocketPath(mcpSessionOptions.name, addr.sun_path,
                       sizeof(addr.sun_path))) {
        ErrorF("Xsdl: -mcp-session: bad name, or no safe socket directory\n");
        return FALSE;
    }

    /* is there a server with this name already? */
    probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe >= 0) {
        if (connect(probe, (struct sockaddr *) &addr, sizeof(addr)) == 0) {
            close(probe);
            ErrorF("Xsdl: a session with the name '%s' runs already\n",
                   mcpSessionOptions.name);
            return FALSE;
        }
        close(probe);
    }
    unlink(addr.sun_path);

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return FALSE;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
        chmod(addr.sun_path, 0600) != 0 || listen(fd, 8) != 0) {
        ErrorF("Xsdl: cannot listen on %s: %s\n", addr.sun_path,
               strerror(errno));
        close(fd);
        return FALSE;
    }

    listenFd = fd;
    snprintf(socketPath, sizeof(socketPath), "%s", addr.sun_path);
    SetNotifyFd(fd, listenNotify, X_NOTIFY_READ, NULL);
    LogMessageVerb(X_INFO, 1, "Xsdl: agent socket %s\n", socketPath);
    return TRUE;
}

void
mcpSrvFini(void)
{
    McpConn *conn;

    if (listenFd < 0)
        return;
    /* tell the agents why the session goes away */
    for (conn = conns; conn; conn = conn->next) {
        char bye[160];
        int len = snprintf(bye, sizeof(bye), "{\"jsonrpc\":\"2.0\","
                           "\"method\":\"xsdl/bye\",\"params\":"
                           "{\"restart\":%s}}\n",
                           sdlWillRestart() ? "true" : "false");

        if (!conn->dead && len > 0) {
            ssize_t r = write(conn->fd, bye, (size_t) len);

            (void) r;
        }
        connClose(conn);
    }
    RemoveNotifyFd(listenFd);
    close(listenFd);
    listenFd = -1;
    unlink(socketPath);
    mcpRecordFini();
}

/* ---- entry points for the rest of Xsdl ---- */

Bool
sdlMcpInit(ScreenPtr pScreen)
{
    if (!mcpSessionOptions.name)
        return TRUE;
    if (!mcpScreenInit(pScreen) || !mcpSrvInit(pScreen))
        return FALSE;
    mcpLayoutInit(pScreen);
    mcpTextInit();
    return TRUE;
}

void
sdlMcpBlockHandler(void *timeout)
{
    mcpSrvBlockHandler(timeout);
}

void
sdlMcpCloseScreen(void)
{
    mcpTextFini();
    mcpScreenFini();
}

/** The framebuffer has a new size and a new address. */
void
sdlMcpScreenResized(void)
{
    mcpScreenResized();
}

void
sdlMcpScreenChanged(RegionPtr region)
{
    mcpScreenChanged(region);
}

void
sdlMcpFini(void)
{
    mcpSrvFini();
}
