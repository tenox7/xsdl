/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - the hub: "Xsdl -mcp".
 *
 * The hub is the MCP server that an agent starts. It talks JSON-RPC, one
 * message on each line, on stdin and stdout. It does not start an X server
 * in this process. It finds the sessions (Xsdl servers that have an agent
 * socket), opens new ones, and passes each tool call to its session.
 *
 * No X server headers here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp.h"
#include "sdlhost.h"

#ifdef _WIN32

int
mcpHubMain(int argc, char **argv)
{
    /* TODO(win32): stdin is not a socket, and sessions need CreateProcess */
    fprintf(stderr, "Xsdl: -mcp is not available on Windows yet\n");
    return 1;
}

#else /* !_WIN32 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#endif

#define RESULT_PREFIX "{\"jsonrpc\":\"2.0\",\"id\":"
#define CONTENT_MARK  ",\"result\":{\"content\":["

#define OPEN_TIMEOUT_MS  30000
#define CLOSE_TIMEOUT_MS 10000
#define HELLO_TIMEOUT_MS 3000
#define MAX_SESSIONS     32
#define MAX_REQUEST      (4 * 1024 * 1024)

typedef struct Session {
    char name[40];
    int fd;
    pid_t child;                /* > 0: this hub started the session */
    bool bye, byeRestart;       /* the session said why it goes away */
    JBuf in;                    /* from the session, no full line yet */
    JBuf out;                   /* for the session, not written yet */
    size_t outPos;
    char *info;                 /* one line about the session */
    struct Session *next;
} Session;

enum { P_FORWARD, P_WAIT, P_OPEN, P_CLOSE };

typedef struct Pending {
    char *id;                   /* JSON text of the request id */
    int kind;
    Session *session;           /* P_FORWARD */
    char name[40];              /* P_WAIT (can be empty), P_OPEN, P_CLOSE */
    bool wantUp;                /* P_WAIT */
    pid_t child;                /* P_OPEN, P_CLOSE */
    bool childExited;
    int64_t deadline;
    struct Pending *next;
} Pending;

static Session *sessions;
static Pending *pendings;
static JBuf hubEvents;          /* lines for the next result */
static const char *exePath;
static bool firstScanDone;

/**
 * The X servers that this hub started.
 * A server that starts again after an XDMCP session keeps its process id,
 * so the entry stays when its session socket closes.
 */
typedef struct {
    pid_t pid;
    char name[40];
    bool wasUp;
} Kid;

static Kid kids[MAX_SESSIONS * 2];

static void
kidAdd(pid_t pid, const char *name)
{
    size_t i;

    for (i = 0; i < sizeof(kids) / sizeof(kids[0]); i++) {
        if (kids[i].pid <= 0) {
            kids[i].pid = pid;
            kids[i].wasUp = false;
            snprintf(kids[i].name, sizeof(kids[i].name), "%s", name);
            return;
        }
    }
}

static Kid *
kidByName(const char *name)
{
    size_t i;

    for (i = 0; i < sizeof(kids) / sizeof(kids[0]); i++)
        if (kids[i].pid > 0 && !strcmp(kids[i].name, name))
            return &kids[i];
    return NULL;
}

static Kid *
kidByPid(pid_t pid)
{
    size_t i;

    for (i = 0; i < sizeof(kids) / sizeof(kids[0]); i++)
        if (kids[i].pid == pid)
            return &kids[i];
    return NULL;
}

static int64_t
nowMs(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- output to the client ---- */

static void
writeAll(int fd, const char *data, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, data, n);

        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                struct pollfd p = { fd, POLLOUT, 0 };

                poll(&p, 1, 1000);
                continue;
            }
            exit(0);            /* the client is gone */
        }
        data += w;
        n -= (size_t) w;
    }
}

static void
sendLine(const char *data, size_t n)
{
    writeAll(STDOUT_FILENO, data, n);
    writeAll(STDOUT_FILENO, "\n", 1);
}

#if defined(__GNUC__)
#define HUB_PRINTF(fmtArg, firstArg) \
    __attribute__((format(printf, fmtArg, firstArg)))
#else
#define HUB_PRINTF(fmtArg, firstArg)
#endif

static void hubEvent(const char *fmt, ...) HUB_PRINTF(1, 2);

static void
hubEvent(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    jbVPrintf(&hubEvents, fmt, args);
    va_end(args);
    jbPutc(&hubEvents, '\n');
}

static void
replyResult(const char *id, const char *result)
{
    JBuf b;

    if (!id)
        return;
    jbInit(&b);
    jbPrintf(&b, RESULT_PREFIX "%s,\"result\":%s}", id, result);
    sendLine(b.data, b.len);
    jbFree(&b);
}

static void
replyError(const char *id, int code, const char *message)
{
    JBuf b;

    jbInit(&b);
    jbPrintf(&b, RESULT_PREFIX "%s,\"error\":{\"code\":%d,\"message\":",
             id ? id : "null", code);
    jbString(&b, message);
    jbPuts(&b, "}}");
    sendLine(b.data, b.len);
    jbFree(&b);
}

/** Answer a tool call with text. The waiting hub events go first. */
static void replyText(const char *id, bool isError, const char *fmt, ...) HUB_PRINTF(3, 4);

static void
replyText(const char *id, bool isError, const char *fmt, ...)
{
    JBuf text, b;
    va_list args;

    if (!id)
        return;
    jbInit(&text);
    jbInit(&b);
    if (hubEvents.len) {
        jbPuts(&text, "Since your last call:\n");
        jbPut(&text, hubEvents.data, hubEvents.len);
        jbPutc(&text, '\n');
        jbReset(&hubEvents);
    }
    va_start(args, fmt);
    jbVPrintf(&text, fmt, args);
    va_end(args);

    jbPrintf(&b, RESULT_PREFIX "%s" CONTENT_MARK "{\"type\":\"text\","
             "\"text\":", id);
    jbStringN(&b, text.data ? text.data : "", text.len);
    jbPrintf(&b, "}],\"isError\":%s}}", isError ? "true" : "false");
    sendLine(b.data, b.len);
    jbFree(&b);
    jbFree(&text);
}

/* ---- pending calls ---- */

static Pending *
pendingAdd(const char *id, int kind)
{
    Pending *p = calloc(1, sizeof(Pending));

    if (!p)
        return NULL;
    p->id = strdup(id);
    p->kind = kind;
    p->next = pendings;
    pendings = p;
    return p;
}

static void
pendingRemove(Pending *p)
{
    Pending **pp;

    for (pp = &pendings; *pp; pp = &(*pp)->next) {
        if (*pp == p) {
            *pp = p->next;
            free(p->id);
            free(p);
            return;
        }
    }
}

static Pending *
pendingFind(const char *id, size_t len)
{
    Pending *p;

    for (p = pendings; p; p = p->next)
        if (strlen(p->id) == len && memcmp(p->id, id, len) == 0)
            return p;
    return NULL;
}

/* ---- sessions ---- */

static Session *
sessionFind(const char *name)
{
    Session *s;

    for (s = sessions; s; s = s->next)
        if (strcmp(s->name, name) == 0)
            return s;
    return NULL;
}

static int
sessionCount(void)
{
    Session *s;
    int n = 0;

    for (s = sessions; s; s = s->next)
        n++;
    return n;
}

static void
sessionNames(JBuf *b)
{
    Session *s;

    for (s = sessions; s; s = s->next) {
        if (s != sessions)
            jbPuts(b, ", ");
        jbPuts(b, s->name);
    }
}

/** Last lines of the log of a session that this hub started. */
static void
logTail(const char *name, JBuf *b)
{
    char path[256], buf[1200];
    const char *dir = mcpRuntimeDir();
    FILE *f;
    long size;
    size_t n;

    if (!dir)
        return;
    snprintf(path, sizeof(path), "%s/%s.log", dir, name);
    f = fopen(path, "rb");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, size > (long) sizeof(buf) ? size - (long) sizeof(buf) : 0,
          SEEK_SET);
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n) {
        jbPuts(b, "\nLast lines of its log:\n");
        jbPut(b, buf, n);
    }
}

/** The session is gone: close it and fail the calls that wait for it. */
static void
sessionDrop(Session *s, const char *why)
{
    Session **sp;
    Pending *p, *next;

    for (p = pendings; p; p = next) {
        next = p->next;
        if (p->kind == P_FORWARD && p->session == s) {
            replyText(p->id, true, "Session '%s' ended before the call was "
                      "complete (%s).", s->name, why);
            pendingRemove(p);
        }
    }
    hubEvent("session '%s' is gone (%s)", s->name, why);

    for (sp = &sessions; *sp; sp = &(*sp)->next) {
        if (*sp == s) {
            *sp = s->next;
            break;
        }
    }
    close(s->fd);
    jbFree(&s->in);
    jbFree(&s->out);
    free(s->info);
    free(s);
}

/** Read one line from a blocking socket, with a time limit. */
static bool
readLineTimeout(int fd, JBuf *line, int timeoutMs)
{
    int64_t deadline = nowMs() + timeoutMs;

    for (;;) {
        struct pollfd p = { fd, POLLIN, 0 };
        int64_t left = deadline - nowMs();
        char c;
        ssize_t r;

        if (left <= 0 || poll(&p, 1, (int) left) <= 0)
            return false;
        r = read(fd, &c, 1);
        if (r == 0)
            return false;
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return false;
        }
        if (c == '\n')
            return true;
        jbPutc(line, c);
        if (line->len > 65536)
            return false;
    }
}

/**
 * Connect to the socket of a session and ask who it is.
 * Returns NULL if no session answers there.
 */
static Session *
sessionConnect(const char *name)
{
    static const char hello[] =
        "{\"jsonrpc\":\"2.0\",\"id\":\"hello\",\"method\":\"xsdl/hello\"}\n";
    struct sockaddr_un addr;
    Session *s;
    JBuf line;
    JVal *msg;
    int fd, flags;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!mcpSocketPath(name, addr.sun_path, sizeof(addr.sun_path)))
        return NULL;

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return NULL;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
        /* a socket file that nothing listens on: its server is dead */
        if (errno == ECONNREFUSED)
            unlink(addr.sun_path);
        close(fd);
        return NULL;
    }

    jbInit(&line);
    writeAll(fd, hello, sizeof(hello) - 1);
    if (!readLineTimeout(fd, &line, HELLO_TIMEOUT_MS) ||
        !(msg = jsonParse(line.data, line.len))) {
        jbFree(&line);
        close(fd);
        return NULL;
    }

    s = calloc(1, sizeof(Session));
    if (!s) {
        jsonFree(msg);
        jbFree(&line);
        close(fd);
        return NULL;
    }
    snprintf(s->name, sizeof(s->name), "%.*s", (int) sizeof(s->name) - 1,
             name);
    s->fd = fd;
    /* this agent started it, so this agent stops it at the end */
    {
        Kid *kid = kidByName(name);

        if (kid) {
            kid->wasUp = true;
            s->child = kid->pid;
        }
    }
    s->info = strdup(jsonStr(jsonGet(msg, "result"), "info", ""));
    jbInit(&s->in);
    jbInit(&s->out);
    jsonFree(msg);
    jbFree(&line);

    flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    s->next = sessions;
    sessions = s;
    return s;
}

/** Look for sessions that this hub does not know yet. */
static void
hubScan(void)
{
    const char *dir = mcpRuntimeDir();
    struct dirent *e;
    Session *s;
    DIR *d;

    if (!dir || !(d = opendir(dir)))
        return;
    while ((e = readdir(d))) {
        char name[64];
        size_t n = strlen(e->d_name);

        if (n < 6 || n - 5 >= sizeof(name) ||
            strcmp(e->d_name + n - 5, ".sock") != 0)
            continue;
        memcpy(name, e->d_name, n - 5);
        name[n - 5] = 0;
        if (!mcpValidSessionName(name) || sessionFind(name))
            continue;
        if (sessionCount() >= MAX_SESSIONS)
            break;
        s = sessionConnect(name);
        if (!s)
            continue;
        if (firstScanDone)
            hubEvent("session '%s' is up", name);
    }
    closedir(d);
    firstScanDone = true;
}

/**
 * Find the session that a tool call is for.
 * On failure, answer the call and return NULL.
 */
static Session *
resolveSession(const char *id, const JVal *args)
{
    const char *name = jsonStr(args, "session", NULL);
    Session *s;
    JBuf names;

    hubScan();

    if (name && *name) {
        s = sessionFind(name);
        if (s)
            return s;
        jbInit(&names);
        sessionNames(&names);
        replyText(id, true, "No session with the name '%s'. Open sessions: "
                  "%s.", name, names.len ? names.data : "none");
        jbFree(&names);
        return NULL;
    }

    if (!sessions) {
        replyText(id, true, "No session is open. Open one with session-open, "
                  "or ask the user to start Xsdl with -mcp-session NAME.");
        return NULL;
    }
    if (sessions->next) {
        jbInit(&names);
        sessionNames(&names);
        replyText(id, true, "More than one session is open: %s. "
                  "Give `session`.", names.data);
        jbFree(&names);
        return NULL;
    }
    return sessions;
}

static void
sessionSend(Session *s, const char *data, size_t n)
{
    jbPut(&s->out, data, n);
    jbPutc(&s->out, '\n');
}

static void
sessionFlush(Session *s)
{
    while (s->outPos < s->out.len) {
        ssize_t w = write(s->fd, s->out.data + s->outPos,
                          s->out.len - s->outPos);

        if (w < 0) {
            if (errno == EINTR)
                continue;
            return;             /* EAGAIN: later. Other errors: the read
                                   side sees them. */
        }
        s->outPos += (size_t) w;
    }
    jbReset(&s->out);
    s->outPos = 0;
}

/** One complete line from a session: pass it to the client. */
/** Look for a text in a line that has no NUL at its end. */
static bool
lineHas(const char *line, size_t len, const char *needle)
{
    size_t n = strlen(needle), i;

    for (i = 0; i + n <= len; i++)
        if (line[i] == needle[0] && memcmp(line + i, needle, n) == 0)
            return true;
    return false;
}

static void
sessionLine(Session *s, char *line, size_t len)
{
    const size_t plen = sizeof(RESULT_PREFIX) - 1;
    const size_t mlen = sizeof(CONTENT_MARK) - 1;
    size_t idEnd;
    Pending *p;

    /* a notification (progress): no id */
    if (len < plen || memcmp(line, RESULT_PREFIX, plen) != 0) {
        /* the session goes away and tells why: for the hub only */
        if (lineHas(line, len, "\"method\":\"xsdl/bye\"")) {
            s->bye = true;
            s->byeRestart = lineHas(line, len, "\"restart\":true");
            return;
        }
        sendLine(line, len);
        return;
    }

    /* the id is a number or a string */
    idEnd = plen;
    if (line[idEnd] == '"') {
        idEnd++;
        while (idEnd < len && line[idEnd] != '"') {
            if (line[idEnd] == '\\')
                idEnd++;
            idEnd++;
        }
        idEnd++;
    }
    else {
        while (idEnd < len && line[idEnd] != ',')
            idEnd++;
    }
    if (idEnd > len)
        return;

    p = pendingFind(line + plen, idEnd - plen);
    if (!p || p->kind != P_FORWARD || p->session != s)
        return;                 /* cancelled, or not ours */
    pendingRemove(p);

    /* put the hub events in front of the content of the session */
    if (hubEvents.len && len - idEnd >= mlen &&
        memcmp(line + idEnd, CONTENT_MARK, mlen) == 0) {
        JBuf b;

        jbInit(&b);
        jbPut(&b, line, idEnd + mlen);
        jbPuts(&b, "{\"type\":\"text\",\"text\":");
        jbStringN(&b, hubEvents.data, hubEvents.len);
        jbPuts(&b, "},");
        jbPut(&b, line + idEnd + mlen, len - idEnd - mlen);
        jbReset(&hubEvents);
        sendLine(b.data, b.len);
        jbFree(&b);
        return;
    }
    sendLine(line, len);
}

/** Data from a session. Returns false if the session is gone. */
static bool
sessionRead(Session *s)
{
    char buf[65536];
    size_t start = 0, i;
    bool open = true;

    for (;;) {
        ssize_t r = read(s->fd, buf, sizeof(buf));

        if (r > 0) {
            jbPut(&s->in, buf, (size_t) r);
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno == EAGAIN)
            break;
        /* end of file, or an error. The last lines can be answers, and
           the reason why the session goes away: read them first */
        open = false;
        break;
    }

    for (i = 0; i < s->in.len; i++) {
        if (s->in.data[i] == '\n') {
            sessionLine(s, s->in.data + start, i - start);
            start = i + 1;
        }
    }
    if (start > 0) {
        memmove(s->in.data, s->in.data + start, s->in.len - start);
        s->in.len -= start;
    }
    return open;
}

/* ---- starting a session ---- */

/**
 * Start an Xsdl server as a session.
 * `args` are the X server arguments; the hub adds the agent socket name,
 * the log and the display number selection.
 */
static pid_t
spawnSession(const char *name, char **args, int nargs, bool pickDisplay)
{
    const char *dir = mcpRuntimeDir();
    char logPath[256], fdText[16];
    char **argv;
    pid_t pid;
    int n = 0, i;

    if (!dir)
        return -1;
    snprintf(logPath, sizeof(logPath), "%s/%s.log", dir, name);

    argv = calloc((size_t) nargs + 8, sizeof(char *));
    if (!argv)
        return -1;

    pid = fork();
    if (pid != 0) {
        free(argv);
        if (pid > 0)
            kidAdd(pid, name);
        return pid;
    }

    /* child */
    {
        int logFd = open(logPath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int nullFd = open("/dev/null", O_RDONLY);
        int displayFd;

        if (logFd < 0 || nullFd < 0)
            _exit(127);
        /* stdout of the hub is the MCP channel: the session must not
           write to it */
        dup2(nullFd, STDIN_FILENO);
        dup2(logFd, STDOUT_FILENO);
        dup2(logFd, STDERR_FILENO);
        for (i = 3; i < 256; i++)
            if (i != logFd)
                close(i);

        argv[n++] = (char *) exePath;
        if (pickDisplay) {
            /* the server writes the display number that it found there */
            displayFd = dup(logFd);
            snprintf(fdText, sizeof(fdText), "%d", displayFd);
            argv[n++] = (char *) "-displayfd";
            argv[n++] = fdText;
        }
        argv[n++] = (char *) "-mcp-session";
        argv[n++] = (char *) name;
        for (i = 0; i < nargs; i++)
            argv[n++] = args[i];
        argv[n] = NULL;
        close(logFd);
        execv(exePath, argv);
        _exit(127);
    }
    return -1;                  /* not reached */
}

/** A host name or an IP address, and nothing that looks like an option. */
static bool
validHost(const char *host)
{
    size_t i, n = strlen(host);

    if (n < 1 || n > 253 || host[0] == '-')
        return false;
    for (i = 0; i < n; i++) {
        char c = host[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':' ||
              c == '_' || c == '%'))
            return false;
    }
    return true;
}

static void
toolSessionOpen(const char *id, const JVal *args)
{
    const char *name = jsonStr(args, "name", NULL);
    const char *host = jsonStr(args, "host", NULL);
    const char *mode = jsonStr(args, "mode", NULL);
    const char *layout = jsonStr(args, "layout", NULL);
    int width = jsonInt(args, "width", 1024);
    int height = jsonInt(args, "height", 768);
    int depth = jsonInt(args, "depth", 24);
    int port = jsonInt(args, "port", 0);
    bool headless = jsonBool(args, "headless", true);
    bool opengl = jsonBool(args, "opengl", false);
    char autoName[16], geometry[48], portText[16];
    char *xargs[24];
    int n = 0, i;
    bool anyClient;
    Pending *p;
    pid_t pid;

    hubScan();

    /* a value of the wrong type is an error of the agent: do not start a
       session that it did not ask for */
    {
        static const char *const strings[] = { "name", "host", "mode",
                                                "layout", NULL };
        int k;

        for (k = 0; strings[k]; k++) {
            const JVal *v = jsonGet(args, strings[k]);

            if (v && v->type != J_STR) {
                replyText(id, true, "`%s` must be a string.", strings[k]);
                return;
            }
        }
    }

    if (host && !*host)
        host = NULL;
    if (!mode)
        mode = host ? "query" : "listen";
    if (strcmp(mode, "query") != 0 && strcmp(mode, "indirect") != 0 &&
        strcmp(mode, "broadcast") != 0 && strcmp(mode, "listen") != 0) {
        replyText(id, true, "mode must be query, indirect, broadcast or "
                  "listen.");
        return;
    }
    if ((!strcmp(mode, "query") || !strcmp(mode, "indirect")) && !host) {
        replyText(id, true, "mode %s needs `host`.", mode);
        return;
    }
    if (host && !validHost(host)) {
        replyText(id, true, "`host` must be a host name or an IP address.");
        return;
    }
    if (width < 320 || width > 8192 || height < 200 || height > 8192) {
        replyText(id, true, "width must be 320 to 8192 and height 200 to "
                  "8192.");
        return;
    }
    if (depth != 1 && depth != 8 && depth != 16 && depth != 24) {
        replyText(id, true, "depth must be 1, 8, 16 or 24.");
        return;
    }
    if (layout && !mcpValidSessionName(layout)) {
        replyText(id, true, "`layout` must be an XKB layout name, such as "
                  "us or de.");
        return;
    }
    if (port < 0 || port > 65535) {
        replyText(id, true, "`port` must be 1 to 65535.");
        return;
    }

    if (name && *name) {
        if (!mcpValidSessionName(name)) {
            replyText(id, true, "`name` must be 1 to 32 letters, digits, "
                      "- or _.");
            return;
        }
        if (sessionFind(name)) {
            replyText(id, true, "A session with the name '%s' is open "
                      "already.", name);
            return;
        }
    }
    else {
        for (i = 1; i <= MAX_SESSIONS; i++) {
            snprintf(autoName, sizeof(autoName), "s%d", i);
            if (!sessionFind(autoName))
                break;
        }
        name = autoName;
    }
    if (sessionCount() >= MAX_SESSIONS) {
        replyText(id, true, "Too many sessions are open.");
        return;
    }

    anyClient = jsonBool(args, "allow_any_client", !strcmp(mode, "listen"));

    snprintf(geometry, sizeof(geometry), "%dx%dx%d", width, height, depth);
    xargs[n++] = (char *) "-geometry";
    xargs[n++] = geometry;
    if (headless)
        xargs[n++] = (char *) "-headless";
    /* a headless session has OpenGL only when the agent asks */
    if (opengl)
        xargs[n++] = (char *) "+iglx";
    if (anyClient)
        xargs[n++] = (char *) "-ac";
    if (layout) {
        xargs[n++] = (char *) "-xkb-layout";
        xargs[n++] = (char *) layout;
    }
    if (port > 0) {
        /* the X server reads -port before -query */
        snprintf(portText, sizeof(portText), "%d", port);
        xargs[n++] = (char *) "-port";
        xargs[n++] = portText;
    }
    if (!strcmp(mode, "query") || !strcmp(mode, "indirect")) {
        xargs[n++] = (char *) (!strcmp(mode, "query") ? "-query" :
                               "-indirect");
        xargs[n++] = (char *) host;
    }
    else if (!strcmp(mode, "broadcast")) {
        xargs[n++] = (char *) "-broadcast";
    }

    pid = spawnSession(name, xargs, n, true);
    if (pid <= 0) {
        replyText(id, true, "Cannot start the session: %s.",
                  strerror(errno));
        return;
    }

    p = pendingAdd(id, P_OPEN);
    if (!p)
        return;
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->child = pid;
    p->deadline = nowMs() + OPEN_TIMEOUT_MS;
}

static void
toolSessions(const char *id)
{
    Session *s;
    JBuf b;

    hubScan();
    if (!sessions) {
        replyText(id, false, "No session is open. Open one with "
                  "session-open.");
        return;
    }
    jbInit(&b);
    for (s = sessions; s; s = s->next)
        jbPrintf(&b, "%s: %s%s\n", s->name, s->info,
                 s->child > 0 ? "" : ", not started by this agent");
    replyText(id, false, "%s", b.data);
    jbFree(&b);
}

static bool
waitIsMet(const Pending *p)
{
    if (p->name[0])
        return (sessionFind(p->name) != NULL) == p->wantUp;
    return (sessions != NULL) == p->wantUp;
}

static void
toolSessionWait(const char *id, const JVal *args)
{
    const char *name = jsonStr(args, "session", "");
    const char *state = jsonStr(args, "state", "up");
    double timeout = jsonNum(args, "timeout_s", 60);
    Pending *p;

    if (strcmp(state, "up") != 0 && strcmp(state, "gone") != 0) {
        replyText(id, true, "state must be up or gone.");
        return;
    }
    if (*name && !mcpValidSessionName(name)) {
        replyText(id, true, "`session` is not a valid session name.");
        return;
    }
    if (timeout < 0)
        timeout = 0;
    if (timeout > MCP_MAX_WAIT_S)
        timeout = MCP_MAX_WAIT_S;

    hubScan();
    p = pendingAdd(id, P_WAIT);
    if (!p)
        return;
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->wantUp = strcmp(state, "up") == 0;
    p->deadline = nowMs() + (int64_t) (timeout * 1000);
}

static void
toolSessionClose(const char *id, const JVal *args)
{
    static const char quit[] = "{\"jsonrpc\":\"2.0\",\"method\":\"xsdl/quit\"}";
    Session *s = resolveSession(id, args);
    Pending *p;

    if (!s)
        return;
    sessionSend(s, quit, sizeof(quit) - 1);
    sessionFlush(s);

    p = pendingAdd(id, P_CLOSE);
    if (!p)
        return;
    snprintf(p->name, sizeof(p->name), "%s", s->name);
    p->child = s->child;
    p->deadline = nowMs() + CLOSE_TIMEOUT_MS;
}

/** Look at the calls that the hub itself waits on. */
static void
pendingTick(void)
{
    int64_t now = nowMs();
    Pending *p, *next;
    bool scanned = false;

    for (p = pendings; p; p = next) {
        next = p->next;

        if (p->kind == P_FORWARD)
            continue;
        if (!scanned) {
            hubScan();
            scanned = true;
        }

        if (p->kind == P_WAIT) {
            if (waitIsMet(p)) {
                JBuf names;

                jbInit(&names);
                sessionNames(&names);
                replyText(p->id, false, "Met. Open sessions: %s.",
                          names.len ? names.data : "none");
                jbFree(&names);
                pendingRemove(p);
            }
            else if (now >= p->deadline) {
                replyText(p->id, true, "Timeout: session %s%s%s is %s.",
                          p->name[0] ? "'" : "", p->name,
                          p->name[0] ? "'" : "",
                          p->wantUp ? "not up" : "still open");
                pendingRemove(p);
            }
        }
        else if (p->kind == P_OPEN) {
            Session *s = sessionFind(p->name);

            if (s) {
                replyText(p->id, false, "Session '%s' is open: %s", s->name,
                          s->info);
                pendingRemove(p);
            }
            else if (p->childExited || now >= p->deadline) {
                JBuf tail;

                jbInit(&tail);
                logTail(p->name, &tail);
                if (!p->childExited)
                    kill(p->child, SIGTERM);
                replyText(p->id, true, "Session '%s' did not start%s.%s",
                          p->name, p->childExited ? ": the X server stopped" :
                          " in time", tail.len ? tail.data : "");
                jbFree(&tail);
                pendingRemove(p);
            }
        }
        else if (p->kind == P_CLOSE) {
            if (!sessionFind(p->name)) {
                replyText(p->id, false, "Session '%s' is closed.", p->name);
                pendingRemove(p);
            }
            else if (now >= p->deadline) {
                if (p->child > 0)
                    kill(p->child, SIGTERM);
                replyText(p->id, true, "Session '%s' did not close in time.",
                          p->name);
                pendingRemove(p);
            }
        }
    }
}

static void
reapChildren(void)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        Pending *p;

        Kid *kid = kidByPid(pid);

        for (p = pendings; p; p = p->next)
            if (p->kind == P_OPEN && p->child == pid)
                p->childExited = true;
        if (kid) {
            /* session-open tells this itself; the command line cannot */
            if (!kid->wasUp && !strcmp(kid->name, "main"))
                hubEvent("the session '%s' did not start: see %s.log in %s",
                         kid->name, kid->name, mcpRuntimeDir());
            kid->pid = 0;
        }
    }
}

/* ---- requests from the client ---- */

static void
handleInitialize(const char *id, const JVal *params)
{
    static const char *const known[] = {
        "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"
    };
    const char *want = jsonStr(params, "protocolVersion", "");
    const char *version = "2025-06-18";
    size_t i;
    JBuf b;

    for (i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (strcmp(want, known[i]) == 0)
            version = known[i];

    jbInit(&b);
    jbPrintf(&b, "{\"protocolVersion\":\"%s\",\"capabilities\":{\"tools\":"
             "{\"listChanged\":false}},\"serverInfo\":{\"name\":\"%s\","
             "\"version\":\"%s\"},\"instructions\":",
             version, MCP_SERVER_NAME, MCP_SERVER_VERSION);
    jbString(&b, mcpInstructions());
    jbPutc(&b, '}');
    replyResult(id, b.data);
    jbFree(&b);
}

static void
handleToolCall(const char *id, const JVal *params, const char *line,
               size_t len)
{
    const char *name = jsonStr(params, "name", NULL);
    const JVal *args = jsonGet(params, "arguments");
    const McpToolDef *tool = mcpFindTool(name);
    Session *s;
    Pending *p;

    if (!tool) {
        JBuf b;

        jbInit(&b);
        jbPrintf(&b, "Unknown tool: %s", name ? name : "(no name)");
        replyError(id, -32602, b.data);
        jbFree(&b);
        return;
    }

    if (tool->flags & MCP_TOOL_HUB) {
        if (!strcmp(name, "sessions"))
            toolSessions(id);
        else if (!strcmp(name, "session-wait"))
            toolSessionWait(id, args);
        else if (!strcmp(name, "session-open"))
            toolSessionOpen(id, args);
        else if (!strcmp(name, "session-close"))
            toolSessionClose(id, args);
        return;
    }

    s = resolveSession(id, args);
    if (!s)
        return;
    p = pendingAdd(id, P_FORWARD);
    if (!p)
        return;
    p->session = s;
    sessionSend(s, line, len);
    sessionFlush(s);
}

static void
handleLine(const char *line, size_t len)
{
    JVal *msg = jsonParse(line, len);
    const JVal *idVal, *params;
    const char *method;
    char *id = NULL;

    if (!msg) {
        replyError(NULL, -32700, "Parse error");
        return;
    }
    method = jsonStr(msg, "method", NULL);
    idVal = jsonGet(msg, "id");
    params = jsonGet(msg, "params");
    if (idVal && idVal->type != J_NULL) {
        id = malloc(idVal->rawLen + 1);
        if (id) {
            memcpy(id, idVal->raw, idVal->rawLen);
            id[idVal->rawLen] = 0;
        }
    }

    if (!method) {
        /* an answer to a request: the hub sends none */
    }
    else if (!strcmp(method, "notifications/cancelled")) {
        const JVal *req = jsonGet(params, "requestId");
        Pending *p = req ? pendingFind(req->raw, req->rawLen) : NULL;

        if (p) {
            if (p->kind == P_FORWARD) {
                /* the session stops the wait and sends no answer */
                sessionSend(p->session, line, len);
                sessionFlush(p->session);
            }
            pendingRemove(p);
        }
    }
    else if (!id) {
        /* some other notification */
    }
    else if (!strcmp(method, "initialize")) {
        handleInitialize(id, params);
    }
    else if (!strcmp(method, "ping")) {
        replyResult(id, "{}");
    }
    else if (!strcmp(method, "tools/list")) {
        JBuf b;

        jbInit(&b);
        mcpToolsListJson(&b);
        replyResult(id, b.data);
        jbFree(&b);
    }
    else if (!strcmp(method, "tools/call")) {
        handleToolCall(id, params, line, len);
    }
    else if (!strcmp(method, "resources/list")) {
        replyResult(id, "{\"resources\":[]}");
    }
    else if (!strcmp(method, "resources/templates/list")) {
        replyResult(id, "{\"resourceTemplates\":[]}");
    }
    else if (!strcmp(method, "prompts/list")) {
        replyResult(id, "{\"prompts\":[]}");
    }
    else {
        replyError(id, -32601, "Method not found");
    }

    free(id);
    jsonFree(msg);
}

static void
killChildren(void)
{
    size_t i;

    for (i = 0; i < sizeof(kids) / sizeof(kids[0]); i++)
        if (kids[i].pid > 0)
            kill(kids[i].pid, SIGTERM);
}

int
mcpHubMain(int argc, char **argv)
{
    JBuf in;
    bool show = false, hasDisplay = false;
    char **xargs;
    int nx = 0, i;

    signal(SIGPIPE, SIG_IGN);
    exePath = sdlExePath(argv[0]);
    jbInit(&in);
    jbInit(&hubEvents);

    if (!mcpRuntimeDir()) {
        fprintf(stderr, "Xsdl: cannot use the directory for the session "
                "sockets (set XSDL_RUNTIME_DIR)\n");
        return 1;
    }

    /* X server arguments after -mcp: start that session now */
    xargs = calloc((size_t) argc + 2, sizeof(char *));
    if (!xargs)
        return 1;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-mcp"))
            continue;
        if (!strcmp(argv[i], "-show")) {
            show = true;
            continue;
        }
        if (argv[i][0] == ':')
            hasDisplay = true;
        xargs[nx++] = argv[i];
    }
    if (nx > 0) {
        if (!show)
            xargs[nx++] = (char *) "-headless";
        if (spawnSession("main", xargs, nx, !hasDisplay) <= 0)
            fprintf(stderr, "Xsdl: cannot start the session\n");
    }
    free(xargs);

    for (;;) {
        struct pollfd fds[MAX_SESSIONS + 1];
        Session *list[MAX_SESSIONS + 1];
        Session *s;
        char buf[65536];
        int n = 0, timeout = -1;
        Pending *p;

        fds[n].fd = STDIN_FILENO;
        fds[n].events = POLLIN;
        fds[n].revents = 0;
        list[n++] = NULL;
        for (s = sessions; s && n <= MAX_SESSIONS; s = s->next) {
            fds[n].fd = s->fd;
            fds[n].events = POLLIN | (s->outPos < s->out.len ? POLLOUT : 0);
            fds[n].revents = 0;
            list[n++] = s;
        }
        for (p = pendings; p; p = p->next)
            if (p->kind != P_FORWARD)
                timeout = 100;

        if (poll(fds, (nfds_t) n, timeout) < 0 && errno != EINTR)
            break;

        for (i = 1; i < n; i++) {
            s = list[i];
            if (fds[i].revents & POLLOUT)
                sessionFlush(s);
            if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (!sessionRead(s)) {
                    list[i] = NULL;
                    sessionDrop(s, s->byeRestart ?
                                "the remote session ended: logout, or the "
                                "remote computer closed it. The display "
                                "starts again and shows the login again; "
                                "use session-wait with state up before the "
                                "next call" : "its X server stopped");
                }
            }
        }

        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t r = read(STDIN_FILENO, buf, sizeof(buf));
            size_t start = 0, k;

            if (r == 0 || (r < 0 && errno != EINTR && errno != EAGAIN))
                break;          /* the client is gone */
            if (r > 0)
                jbPut(&in, buf, (size_t) r);
            /* no request is this long: the client is broken */
            if (in.len > MAX_REQUEST || in.failed) {
                fprintf(stderr, "Xsdl: a request is too long\n");
                break;
            }
            for (k = 0; k < in.len; k++) {
                if (in.data[k] == '\n') {
                    if (k > start)
                        handleLine(in.data + start, k - start);
                    start = k + 1;
                }
            }
            if (start > 0) {
                memmove(in.data, in.data + start, in.len - start);
                in.len -= start;
            }
        }

        reapChildren();
        pendingTick();
    }

    killChildren();
    return 0;
}

#endif /* !_WIN32 */
