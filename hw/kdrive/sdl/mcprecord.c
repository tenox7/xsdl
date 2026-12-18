/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - record a video of the screen.
 *
 * The recorder writes one PNG file for each frame that is different, and a
 * list of the frames with the time that each one stays on the screen. Time
 * with no change is cut when it is longer than a limit. ffmpeg makes the
 * video from the list; Xsdl gives the command, it does not run it.
 *
 * Chapters, captions and the log use the time of the video, not the time
 * of the clock, so they stay correct after the cut.
 */
#include "mcpint.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "inputstr.h"
#include "mipointer.h"

#define DEFAULT_FPS      15
#define DEFAULT_IDLE_MS  1500
#define MAX_FRAMES       36000
#define ZOOM_MS          500
#define MIN_ZOOM_SIZE    32
#define MAX_MARKS        1000
#define MAX_TEXT         2000

typedef struct {
    CARD32 start, end;          /* ms in the video */
    char *text;
} Mark;

static struct {
    Bool active;
    Bool full;
    char dir[900];
    int fps, idleMax;
    int width, height;          /* of the frames */
    CARD32 startReal;           /* clock time of the start */
    CARD32 lastReal;            /* clock time of the last frame */
    CARD32 videoMs;             /* video time of the last frame */
    int frames;
    Bool dirty;
    int pointerX, pointerY;

    /* the part of the screen that fills the frame */
    BoxRec view, viewFrom, viewTo;
    CARD32 viewStart;
    Bool viewMoving;

    FILE *list;                 /* frames.txt */
    JBuf log;
    int logCount;
    Mark *captions, *chapters;
    int nCaptions, nChapters;
} rec;

Bool
mcpRecording(void)
{
    return rec.active;
}

void
mcpRecordScreenChanged(CARD32 now)
{
    rec.dirty = TRUE;
}

/** The time in the video for a time of the clock. */
static CARD32
videoTime(CARD32 now)
{
    if (rec.frames == 0)
        return 0;
    return rec.videoMs + min(now - rec.lastReal, (CARD32) rec.idleMax);
}

/* ---- the view (zoom) ---- */

/** Make the area as wide as the frame is, so the picture has no stretch. */
static void
fitView(BoxRec *box)
{
    int sw = mcpScreenWidth(), sh = mcpScreenHeight();
    int w = box->x2 - box->x1, h = box->y2 - box->y1;
    int cx = (box->x1 + box->x2) / 2, cy = (box->y1 + box->y2) / 2;

    w = max(w, MIN_ZOOM_SIZE);
    h = max(h, MIN_ZOOM_SIZE);
    if ((long) w * rec.height < (long) h * rec.width)
        w = (int) (((long) h * rec.width + rec.height / 2) / rec.height);
    else
        h = (int) (((long) w * rec.height + rec.width / 2) / rec.width);
    if (w > sw || h > sh) {
        w = sw;
        h = sh;
    }
    box->x1 = max(0, min(cx - w / 2, sw - w));
    box->y1 = max(0, min(cy - h / 2, sh - h));
    box->x2 = box->x1 + w;
    box->y2 = box->y1 + h;
}

static void
currentView(CARD32 now, BoxRec *view)
{
    double t, e;

    if (!rec.viewMoving) {
        *view = rec.view;
        return;
    }
    t = (double) (now - rec.viewStart) / ZOOM_MS;
    if (t >= 1.0) {
        rec.viewMoving = FALSE;
        rec.view = rec.viewTo;
        *view = rec.view;
        return;
    }
    /* slow at the two ends */
    e = t * t * (3.0 - 2.0 * t);
    view->x1 = (short) (rec.viewFrom.x1 + (rec.viewTo.x1 - rec.viewFrom.x1) * e);
    view->y1 = (short) (rec.viewFrom.y1 + (rec.viewTo.y1 - rec.viewFrom.y1) * e);
    view->x2 = (short) (rec.viewFrom.x2 + (rec.viewTo.x2 - rec.viewFrom.x2) * e);
    view->y2 = (short) (rec.viewFrom.y2 + (rec.viewTo.y2 - rec.viewFrom.y2) * e);
    if (!mcpScreenClip(view) || view->x2 - view->x1 < 2 ||
        view->y2 - view->y1 < 2)
        *view = rec.viewTo;
    rec.view = *view;
}

/* ---- files ---- */

static Bool
writeFile(const char *name, const void *data, size_t len)
{
    char path[1024];
    FILE *f;
    Bool ok;

    snprintf(path, sizeof(path), "%s/%s", rec.dir, name);
    f = fopen(path, "wb");
    if (!f)
        return FALSE;
    ok = len == 0 || fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0)
        ok = FALSE;
    return ok;
}

/** Write one frame. FALSE if the disk does not take it. */
static Bool
writeFrame(CARD32 now)
{
    char name[32];
    BoxRec view;
    JBuf png;
    Bool ok;

    currentView(now, &view);
    jbInit(&png);
    if (!mcpScreenEncode(&png, &view, rec.width, rec.height,
                         MCP_POINTER_PLAIN) || png.failed) {
        jbFree(&png);
        return FALSE;
    }
    snprintf(name, sizeof(name), "frame-%06d.png", rec.frames + 1);
    ok = writeFile(name, png.data, png.len);
    jbFree(&png);
    if (!ok)
        return FALSE;

    if (rec.frames > 0) {
        CARD32 shown = min(now - rec.lastReal, (CARD32) rec.idleMax);

        fprintf(rec.list, "duration %u.%03u\n", (unsigned) (shown / 1000),
                (unsigned) (shown % 1000));
        rec.videoMs += shown;
    }
    fprintf(rec.list, "file '%s'\n", name);
    rec.frames++;
    rec.lastReal = now;
    rec.dirty = FALSE;
    return TRUE;
}

int
mcpRecordTick(CARD32 now)
{
    int interval, x = 0, y = 0;

    if (!rec.active || rec.full)
        return -1;

    /* the pointer is not in the screen memory: look where it is */
    if (inputInfo.pointer) {
        miPointerGetPosition(inputInfo.pointer, &x, &y);
        if (x != rec.pointerX || y != rec.pointerY) {
            rec.pointerX = x;
            rec.pointerY = y;
            rec.dirty = TRUE;
        }
    }
    if (rec.viewMoving)
        rec.dirty = TRUE;
    if (!rec.dirty)
        return -1;

    interval = 1000 / rec.fps;
    if (rec.frames > 0 && now - rec.lastReal < (CARD32) interval)
        return interval - (int) (now - rec.lastReal);

    if (rec.frames >= MAX_FRAMES || !writeFrame(now)) {
        rec.full = TRUE;
        mcpEvent("the recording stopped to take frames (%s): use record "
                 "stop", rec.frames >= MAX_FRAMES ? "it is full" :
                 "a file could not be written");
        return -1;
    }
    return rec.viewMoving ? interval : -1;
}

/* ---- the log ---- */

static int
utf8Count(const char *s, size_t len)
{
    int n = 0;
    size_t i;

    for (i = 0; i < len; i++)
        if (((unsigned char) s[i] & 0xc0) != 0x80)
            n++;
    return n;
}

/**
 * Write a JSON value to the log.
 * The text of type-text is not written: it can be a password, and a
 * password must not go into a file.
 */
static void
logValue(JBuf *out, const JVal *v, Bool typed)
{
    const JVal *c;

    if (v->type == J_OBJ) {
        const char *tool = jsonStr(v, "tool", NULL);
        Bool typing = tool && !strcmp(tool, "type-text");

        jbPutc(out, '{');
        for (c = v->child; c; c = c->next) {
            if (c != v->child)
                jbPutc(out, ',');
            jbString(out, c->key ? c->key : "");
            jbPutc(out, ':');
            if (typed && c->key && !strcmp(c->key, "text") &&
                c->type == J_STR)
                jbPrintf(out, "\"(%d characters: typed text is not put "
                         "in the log)\"", utf8Count(c->str, c->len));
            else
                /* only the `text` of type-text itself: not the text that
                   a `then` waits for */
                logValue(out, c, typing && c->key && !strcmp(c->key, "args"));
        }
        jbPutc(out, '}');
    }
    else if (v->type == J_ARR) {
        jbPutc(out, '[');
        for (c = v->child; c; c = c->next) {
            if (c != v->child)
                jbPutc(out, ',');
            logValue(out, c, FALSE);
        }
        jbPutc(out, ']');
    }
    else {
        jbPut(out, v->raw, v->rawLen);
    }
}

void
mcpRecordLog(const char *tool, const JVal *args)
{
    CARD32 now;

    if (!rec.active || rec.log.len > 16 * 1024 * 1024)
        return;
    now = GetTimeInMillis();
    jbPrintf(&rec.log, "%s\n  {\"video_ms\":%u,\"clock_ms\":%u,\"tool\":",
             rec.logCount++ ? "," : "", (unsigned) videoTime(now),
             (unsigned) (now - rec.startReal));
    jbString(&rec.log, tool);
    jbPuts(&rec.log, ",\"args\":");
    if (args)
        logValue(&rec.log, args, !strcmp(tool, "type-text"));
    else
        jbPuts(&rec.log, "{}");
    jbPutc(&rec.log, '}');
}

/* ---- chapters and captions ---- */

static Bool
markAdd(Mark **list, int *n, CARD32 when, const char *text)
{
    Mark *grown;

    if (*n >= MAX_MARKS)
        return FALSE;
    grown = realloc(*list, (size_t) (*n + 1) * sizeof(Mark));
    if (!grown)
        return FALSE;
    *list = grown;
    grown[*n].start = when;
    grown[*n].end = 0;
    grown[*n].text = strdup(text);
    if (!grown[*n].text)
        return FALSE;
    (*n)++;
    return TRUE;
}

static void
marksFree(Mark **list, int *n)
{
    int i;

    for (i = 0; i < *n; i++)
        free((*list)[i].text);
    free(*list);
    *list = NULL;
    *n = 0;
}

/** End the caption that is shown now. */
static void
captionClose(CARD32 at)
{
    Mark *last = rec.nCaptions ? &rec.captions[rec.nCaptions - 1] : NULL;

    if (last && last->end == 0)
        last->end = max(at, last->start + 1);
}

static void
srtTime(JBuf *out, CARD32 ms)
{
    jbPrintf(out, "%02u:%02u:%02u,%03u", (unsigned) (ms / 3600000),
             (unsigned) (ms / 60000 % 60), (unsigned) (ms / 1000 % 60),
             (unsigned) (ms % 1000));
}

/** Add a path to a shell command, in quotes. */
static void
shellQuote(JBuf *out, const char *s)
{
    jbPutc(out, '\'');
    for (; *s; s++) {
        if (*s == '\'')
            jbPuts(out, "'\\''");
        else
            jbPutc(out, *s);
    }
    jbPutc(out, '\'');
}

/**
 * End the recording and write the files.
 * @param call the call to answer, or NULL when the session stops
 */
static void
finish(McpCall *call)
{
    CARD32 now = GetTimeInMillis(), total, shown;
    Bool ok = TRUE;
    JBuf out;
    int i;

    if (!rec.active)
        return;

    /* the last picture of the screen, and the time that it stays */
    if (rec.dirty && !rec.full && rec.frames < MAX_FRAMES)
        writeFrame(now);
    shown = max(min(now - rec.lastReal, (CARD32) rec.idleMax),
                (CARD32) (1000 / rec.fps));
    total = rec.videoMs + shown;
    if (rec.list) {
        if (rec.frames > 0) {
            /* ffmpeg uses the last time only if the file is there again */
            fprintf(rec.list, "duration %u.%03u\nfile 'frame-%06d.png'\n",
                    (unsigned) (shown / 1000), (unsigned) (shown % 1000),
                    rec.frames);
        }
        if (fclose(rec.list) != 0)
            ok = FALSE;
        rec.list = NULL;
    }
    captionClose(total);

    jbInit(&out);
    for (i = 0; i < rec.nCaptions; i++) {
        jbPrintf(&out, "%d\n", i + 1);
        srtTime(&out, rec.captions[i].start);
        jbPuts(&out, " --> ");
        srtTime(&out, min(rec.captions[i].end, total));
        jbPrintf(&out, "\n%s\n\n", rec.captions[i].text);
    }
    if (rec.nCaptions && !writeFile("captions.srt", out.data, out.len))
        ok = FALSE;

    jbReset(&out);
    jbPuts(&out, ";FFMETADATA1\n");
    for (i = 0; i < rec.nChapters; i++) {
        const char *p;
        CARD32 end = i + 1 < rec.nChapters ? rec.chapters[i + 1].start :
            total;

        jbPrintf(&out, "[CHAPTER]\nTIMEBASE=1/1000\nSTART=%u\nEND=%u\ntitle=",
                 (unsigned) rec.chapters[i].start,
                 (unsigned) max(end, rec.chapters[i].start + 1));
        for (p = rec.chapters[i].text; *p; p++) {
            if (*p == '\n' || *p == '\r') {
                jbPutc(&out, ' ');
                continue;
            }
            if (strchr("=;#\\", *p))
                jbPutc(&out, '\\');
            jbPutc(&out, *p);
        }
        jbPutc(&out, '\n');
    }
    if (rec.nChapters && !writeFile("chapters.txt", out.data, out.len))
        ok = FALSE;

    jbReset(&out);
    jbPuts(&out, "{\"session\":");
    jbString(&out, mcpSessionOptions.name ? mcpSessionOptions.name : "");
    jbPrintf(&out, ",\"frame_size\":[%d,%d],\"frames\":%d,\"video_ms\":%u,"
             "\"clock_ms\":%u,\"fps\":%d,\"idle_max_ms\":%d,\n \"chapters\":[",
             rec.width, rec.height, rec.frames, (unsigned) total,
             (unsigned) (now - rec.startReal), rec.fps, rec.idleMax);
    for (i = 0; i < rec.nChapters; i++) {
        jbPrintf(&out, "%s{\"video_ms\":%u,\"title\":", i ? "," : "",
                 (unsigned) rec.chapters[i].start);
        jbString(&out, rec.chapters[i].text);
        jbPutc(&out, '}');
    }
    jbPuts(&out, "],\n \"captions\":[");
    for (i = 0; i < rec.nCaptions; i++) {
        jbPrintf(&out, "%s{\"video_ms\":%u,\"end_ms\":%u,\"text\":",
                 i ? "," : "", (unsigned) rec.captions[i].start,
                 (unsigned) min(rec.captions[i].end, total));
        jbString(&out, rec.captions[i].text);
        jbPutc(&out, '}');
    }
    jbPuts(&out, "],\n \"calls\":[");
    if (rec.log.len)
        jbPut(&out, rec.log.data, rec.log.len);
    jbPuts(&out, "\n ]}\n");
    if (out.failed || !writeFile("log.json", out.data, out.len))
        ok = FALSE;

    if (call) {
        if (!ok)
            mcpText(call, "WARNING: a file could not be written. The "
                    "recording is not complete.\n");
        mcpText(call, "Recording stopped: %d frames, %u.%u s of video from "
                "%u.%u s of work (time with no change was cut).\n",
                rec.frames, (unsigned) (total / 1000),
                (unsigned) (total % 1000 / 100),
                (unsigned) ((now - rec.startReal) / 1000),
                (unsigned) ((now - rec.startReal) % 1000 / 100));
        mcpText(call, "Directory: %s\nFiles: frame-NNNNNN.png, frames.txt "
                "(frame list for ffmpeg)%s%s, log.json (the tool calls, "
                "with video times).\n", rec.dir,
                rec.nCaptions ? ", captions.srt" : "",
                rec.nChapters ? ", chapters.txt" : "");

        jbReset(&out);
        jbPuts(&out, "cd ");
        shellQuote(&out, rec.dir);
        jbPuts(&out, " && ffmpeg -f concat -safe 0 -i frames.txt");
        if (rec.nCaptions)
            jbPuts(&out, " -i captions.srt");
        if (rec.nChapters)
            jbPuts(&out, " -i chapters.txt");
        jbPuts(&out, " -map 0:v");
        if (rec.nCaptions)
            jbPuts(&out, " -map 1:s -c:s mov_text");
        if (rec.nChapters)
            jbPrintf(&out, " -map_metadata %d", rec.nCaptions ? 2 : 1);
        jbPuts(&out, " -vf \"pad=ceil(iw/2)*2:ceil(ih/2)*2,format=yuv420p\""
               " -fps_mode vfr -c:v libx264 -crf 18 video.mp4");
        mcpText(call, "This command makes the video (it is not run for "
                "you):\n%s\n", out.data ? out.data : "");
        if (rec.nCaptions)
            mcpText(call, "The captions are a subtitle track. To draw them "
                    "into the picture, put subtitles=captions.srt, before "
                    "pad= and remove -i captions.srt -map 1:s -c:s "
                    "mov_text%s.\n", rec.nChapters ?
                    " and use -map_metadata 1" : "");
    }

    jbFree(&out);
    jbFree(&rec.log);
    marksFree(&rec.captions, &rec.nCaptions);
    marksFree(&rec.chapters, &rec.nChapters);
    memset(&rec, 0, sizeof(rec));
}

void
mcpRecordFini(void)
{
    finish(NULL);
}

/* ---- the tool ---- */

Bool
mcpRecordCheck(const JVal *args, char *err, size_t errSize)
{
    const char *action = jsonStr(args, "action", "");
    const char *text = jsonStr(args, "text", NULL);
    const char *dir = jsonStr(args, "dir", NULL);
    const JVal *region = jsonGet(args, "region");
    BoxRec box;

    if (strcmp(action, "start") && strcmp(action, "stop") &&
        strcmp(action, "chapter") && strcmp(action, "caption") &&
        strcmp(action, "zoom") && strcmp(action, "status")) {
        snprintf(err, errSize, "`action` must be start, stop, chapter, "
                 "caption, zoom or status.");
        return FALSE;
    }
    if (!strcmp(action, "start")) {
        int fps = jsonInt(args, "fps", DEFAULT_FPS);
        int idle = jsonInt(args, "idle_max_ms", DEFAULT_IDLE_MS);
        const char *p;

        if (fps < 1 || fps > 30) {
            snprintf(err, errSize, "`fps` must be 1 to 30.");
            return FALSE;
        }
        if (idle < 100 || idle > 600000) {
            snprintf(err, errSize, "`idle_max_ms` must be 100 to 600000.");
            return FALSE;
        }
        if (dir) {
            if (dir[0] != '/' || strlen(dir) >= sizeof(rec.dir) - 40) {
                snprintf(err, errSize, "`dir` must be a full path that "
                         "starts with /.");
                return FALSE;
            }
            for (p = dir; *p; p++) {
                if ((unsigned char) *p < 0x20 || *p == 0x7f) {
                    snprintf(err, errSize, "`dir` has a control character.");
                    return FALSE;
                }
            }
        }
    }
    if (!strcmp(action, "chapter") && (!text || !*text)) {
        snprintf(err, errSize, "chapter: `text` is necessary (the title).");
        return FALSE;
    }
    if (text && strlen(text) > MAX_TEXT) {
        snprintf(err, errSize, "`text` can have %d bytes.", MAX_TEXT);
        return FALSE;
    }
    if (!strcmp(action, "zoom") && region) {
        if (!mcpParseRect(region, &box) || !mcpScreenClip(&box) ||
            box.x2 - box.x1 < MIN_ZOOM_SIZE ||
            box.y2 - box.y1 < MIN_ZOOM_SIZE) {
            snprintf(err, errSize, "zoom: `region` must be [x, y, width, "
                     "height] on the screen, %d pixels or more each way.",
                     MIN_ZOOM_SIZE);
            return FALSE;
        }
    }
    return TRUE;
}

static Bool
dirIsEmpty(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    Bool empty = TRUE;

    if (!d)
        return FALSE;
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            empty = FALSE;
    closedir(d);
    return empty;
}

static void
recordStart(McpCall *call, const JVal *args)
{
    const char *dir = jsonStr(args, "dir", NULL);
    CARD32 now = GetTimeInMillis();
    char path[1024];
    struct stat st;

    if (rec.active) {
        mcpFail(call, "A recording is on already, in %s. Stop it first with "
                "record stop.\n", rec.dir);
        return;
    }
    memset(&rec, 0, sizeof(rec));

    if (dir) {
        snprintf(rec.dir, sizeof(rec.dir), "%s", dir);
        /* no / at the end */
        while (strlen(rec.dir) > 1 && rec.dir[strlen(rec.dir) - 1] == '/')
            rec.dir[strlen(rec.dir) - 1] = 0;
    }
    else {
        const char *tmp = getenv("TMPDIR");
        time_t t = time(NULL);
        struct tm tm;
        char stamp[32];

        if (!tmp || tmp[0] != '/')
            tmp = "/tmp";
        localtime_r(&t, &tm);
        strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
        snprintf(rec.dir, sizeof(rec.dir), "%s%sxsdl-rec-%s-%s", tmp,
                 tmp[strlen(tmp) - 1] == '/' ? "" : "/",
                 mcpSessionOptions.name ? mcpSessionOptions.name : "x",
                 stamp);
    }

    if (mkdir(rec.dir, 0700) != 0 && errno != EEXIST) {
        mcpFail(call, "Cannot make the directory %s: %s. The directory "
                "above it must exist.\n", rec.dir, strerror(errno));
        return;
    }
    if (stat(rec.dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        mcpFail(call, "%s is not a directory.\n", rec.dir);
        return;
    }
    /* the recorder writes files with fixed names: do not put them on top
       of the files of the user, or of an old recording */
    if (!dirIsEmpty(rec.dir)) {
        mcpFail(call, "The directory %s is not empty. Give a new or an "
                "empty directory as `dir`.\n", rec.dir);
        return;
    }
    snprintf(path, sizeof(path), "%s/frames.txt", rec.dir);
    rec.list = fopen(path, "w");
    if (!rec.list) {
        mcpFail(call, "Cannot write into %s: %s.\n", rec.dir,
                strerror(errno));
        return;
    }
    fputs("ffconcat version 1.0\n", rec.list);

    rec.fps = jsonInt(args, "fps", DEFAULT_FPS);
    rec.idleMax = jsonInt(args, "idle_max_ms", DEFAULT_IDLE_MS);
    rec.width = mcpScreenWidth();
    rec.height = mcpScreenHeight();
    rec.view.x1 = rec.view.y1 = 0;
    rec.view.x2 = (short) rec.width;
    rec.view.y2 = (short) rec.height;
    rec.startReal = now;
    rec.active = TRUE;
    jbInit(&rec.log);
    if (inputInfo.pointer)
        miPointerGetPosition(inputInfo.pointer, &rec.pointerX,
                             &rec.pointerY);

    /* look at the screen from now on, also with no agent connected */
    mcpScreenArm(TRUE);
    if (!writeFrame(now)) {
        fclose(rec.list);
        memset(&rec, 0, sizeof(rec));
        mcpFail(call, "Cannot write the first frame into the directory.\n");
        return;
    }
    mcpRecordLog("record", args);

    mcpText(call, "Recording started: %dx%d, at most %d frames each second, "
            "into %s\n", rec.width, rec.height, rec.fps, rec.dir);
    mcpText(call, "From now on the pointer moves along a curve and "
            "type-text types at the speed of a person. Time with no change "
            "on the screen, longer than %d ms, is cut from the video. Use "
            "record with chapter, caption and zoom to add to the video, and "
            "record stop to end it.\n", rec.idleMax);
}

void
mcpRecordTool(McpCall *call, const JVal *args)
{
    const char *action = jsonStr(args, "action", "");
    const char *text = jsonStr(args, "text", "");
    CARD32 now = GetTimeInMillis(), at;

    if (!strcmp(action, "start")) {
        recordStart(call, args);
        return;
    }
    if (!strcmp(action, "status")) {
        if (!rec.active) {
            mcpText(call, "No recording is on.\n");
            return;
        }
        BoxRec v = rec.viewMoving ? rec.viewTo : rec.view;

        at = videoTime(now);
        mcpText(call, "Recording is on: %d frames, %u.%u s of video from "
                "%u.%u s of work, into %s\n", rec.frames,
                (unsigned) (at / 1000), (unsigned) (at % 1000 / 100),
                (unsigned) ((now - rec.startReal) / 1000),
                (unsigned) ((now - rec.startReal) % 1000 / 100), rec.dir);
        mcpText(call, "View: x=%d y=%d w=%d h=%d%s. Chapters: %d. Captions: "
                "%d%s.\n", v.x1, v.y1, v.x2 - v.x1, v.y2 - v.y1,
                v.x2 - v.x1 == mcpScreenWidth() &&
                v.y2 - v.y1 == mcpScreenHeight() ? " (the full screen)" :
                " (zoom)", rec.nChapters, rec.nCaptions,
                rec.nCaptions && rec.captions[rec.nCaptions - 1].end == 0 ?
                " (one is shown now)" : "");
        if (rec.full)
            mcpText(call, "The recording takes no more frames. Stop it.\n");
        return;
    }

    if (!rec.active) {
        mcpFail(call, "No recording is on. Start one with record start.\n");
        return;
    }
    at = videoTime(now);

    if (!strcmp(action, "stop")) {
        finish(call);
    }
    else if (!strcmp(action, "chapter")) {
        if (!markAdd(&rec.chapters, &rec.nChapters, at, text)) {
            mcpFail(call, "Too many chapters.\n");
            return;
        }
        mcpText(call, "Chapter %d \"%s\" starts at %u.%u s of the video.\n",
                rec.nChapters, text, (unsigned) (at / 1000),
                (unsigned) (at % 1000 / 100));
    }
    else if (!strcmp(action, "caption")) {
        captionClose(at);
        if (!*text) {
            mcpText(call, "The caption is removed at %u.%u s of the "
                    "video.\n", (unsigned) (at / 1000),
                    (unsigned) (at % 1000 / 100));
            return;
        }
        if (!markAdd(&rec.captions, &rec.nCaptions, at, text)) {
            mcpFail(call, "Too many captions.\n");
            return;
        }
        mcpText(call, "The caption shows from %u.%u s of the video until "
                "the next caption, or until a caption with empty text.\n",
                (unsigned) (at / 1000), (unsigned) (at % 1000 / 100));
    }
    else if (!strcmp(action, "zoom")) {
        const JVal *region = jsonGet(args, "region");
        BoxRec to;

        if (region) {
            if (!mcpParseRect(region, &to) || !mcpScreenClip(&to)) {
                mcpFail(call, "zoom: `region` is not on the screen.\n");
                return;
            }
            fitView(&to);
        }
        else {
            to.x1 = to.y1 = 0;
            to.x2 = (short) mcpScreenWidth();
            to.y2 = (short) mcpScreenHeight();
        }
        currentView(now, &rec.viewFrom);
        rec.viewTo = to;
        rec.viewStart = now;
        rec.viewMoving = TRUE;
        rec.dirty = TRUE;
        if (region)
            mcpText(call, "The video goes to the area x=%d y=%d w=%d h=%d "
                    "(made larger to the shape of the frame) in %d ms. "
                    "Tool coordinates do not change: they are screen "
                    "pixels. record zoom with no region goes back.\n",
                    to.x1, to.y1, to.x2 - to.x1, to.y2 - to.y1, ZOOM_MS);
        else
            mcpText(call, "The video goes back to the full screen in %d "
                    "ms.\n", ZOOM_MS);
    }
}
