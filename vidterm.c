/*
 * vidterm.c - VidTerm, a true-colour storyboard editor for
 * Vidterminal built on the single-header ncursespp.h library.
 *
 * It brings the workflow of the browser editor (Vidterminal-WASM/tui/editor.c)
 * to the desktop terminal and drives the real vidterminal.py in the background:
 *
 *   Editing       UTF-8 buffer, grouped undo/redo, mouse selection (click, drag,
 *                 double/triple click, gutter), keyboard mark (Ctrl+Space), soft
 *                 wrap, smart Home, auto-indent (scene commands indent), smart
 *                 backspace, duplicate/cut/move lines, comment toggle, insert and
 *                 overwrite modes, bracket matching, an incremental find bar with
 *                 match counts, replace, go to line and a command palette.
 *   Vidterminal   live validation while you type (vidterminal inspect) with the
 *                 failing line marked, a scenes outline + media panel, a colour
 *                 timeline of the scenes, the effects/transitions catalogue, a
 *                 media picker with WAV preview, templates, guided tutorials, a
 *                 new-storyboard wizard, background renders with a progress bar
 *                 and live log, quick one-scene videos, the .film guide, doctor.
 *   AI agent      F11 slides in a chat panel. It streams from any OpenAI-
 *                 compatible endpoint (every provider/model in OpenCode's
 *                 opencode.json, V1 "provider" or V2 "providers", with {env:}/
 *                 {file:} keys, plus multiple custom providers) through curl,
 *                 and drives the editor with tool calls: read/edit lines, find
 *                 & replace, check and fix the storyboard, list effects/media,
 *                 read the guide, render (waiting for the result), save/open,
 *                 views. Models can be detected from each provider's /models
 *                 endpoint and are remembered in ai.conf. Keys stay out of
 *                 argv; overrides live in ai.conf (mode 600).
 *   ncursespp     panels, the menu and form libraries, soft labels, pads, scroll
 *                 regions, wide-character cells, colour pairs resolved to 24-bit
 *                 RGB, markup strings, gradients, transparent overlays, tweens,
 *                 easings, keyframes, animators, fade/glow/typewriter/marquee
 *                 effects, terminal profiling, OSC title/clipboard/hyperlinks,
 *                 focus reports, terminfo emulation and the ALSA tone/WAV/song
 *                 mixer.
 *
 * Build:  make                 (gcc or tcc, -std=gnu11 -O2 -Wall -Wextra, -lm)
 * Run:    ./vidterm [storyboard.film]
 */
#define _GNU_SOURCE
#define NCURSESPP_IMPLEMENTATION
#include "dependencies/ncursespp/ncursespp.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#define APP_NAME    "VidTerm"
#define APP_VERSION "2.0"

/* ncursespp reports the wheel and drag motion with its own bstate bits. */
#define MEV_WHEEL_UP   0x00000200L
#define MEV_WHEEL_DOWN 0x00000400L
#define MEV_MOTION     0x00001000L

#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

static int g_agent_w, g_agent_busy;   /* width reserved by the AI agent panel; the agent is working */
#define CTL(c) ((c) & 0x1f)

/* ================================================================== */
/* Small helpers                                                       */
/* ================================================================== */
static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int iclamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Bounded string copy (truncates silently, always terminates). */
static void scopy(char *dst, size_t n, const char *src) {
    if (!n) return;
    size_t l = strlen(src);
    if (l >= n) {
        l = n - 1;
        while (l && ((unsigned char)src[l] & 0xC0) == 0x80) l--;   /* keep UTF-8 whole */
    }
    memcpy(dst, src, l);
    dst[l] = 0;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Display width of a code point, matching how ncursespp lays out cells
 * (it gives every non-wide character one column). */
static int cp_width(wint_t cp) {
    if (cp >= 0x1100 && cp <= 0x115F) return 2;
    if (cp == 0x2329 || cp == 0x232A) return 2;
    if (cp >= 0x2E80 && cp <= 0xA4CF) return 2;
    if (cp >= 0xAC00 && cp <= 0xD7A3) return 2;
    if (cp >= 0xF900 && cp <= 0xFAFF) return 2;
    if (cp >= 0xFE10 && cp <= 0xFE19) return 2;
    if (cp >= 0xFE30 && cp <= 0xFE6F) return 2;
    if (cp >= 0xFF00 && cp <= 0xFF60) return 2;
    if (cp >= 0xFFE0 && cp <= 0xFFE6) return 2;
    if (cp >= 0x1F300 && cp <= 0x1F64F) return 2;
    if (cp >= 0x1F680 && cp <= 0x1F6FF) return 2;
    if (cp >= 0x1F900 && cp <= 0x1F9FF) return 2;
    if (cp >= 0x20000 && cp <= 0x3FFFD) return 2;
    return 1;
}

static size_t utf8_encode(wint_t cp, char out[4]) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Decode one code point from s[0..n); invalid input yields U+FFFD, 1 byte. */
static wint_t utf8_decode(const unsigned char *s, size_t n, size_t *adv) {
    unsigned b = s[0];
    int need;
    wint_t cp;
    *adv = 1;
    if (b < 0x80) return b;
    if ((b & 0xE0) == 0xC0) { need = 1; cp = b & 0x1F; }
    else if ((b & 0xF0) == 0xE0) { need = 2; cp = b & 0x0F; }
    else if ((b & 0xF8) == 0xF0) { need = 3; cp = b & 0x07; }
    else return 0xFFFD;
    if (n < (size_t)need + 1) return 0xFFFD;
    for (int i = 1; i <= need; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    *adv = (size_t)need + 1;
    return cp;
}

static int utf8_cols(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    size_t n = strlen(s);
    int w = 0;
    while (*p) {
        size_t adv;
        wint_t cp = utf8_decode(p, n - (size_t)(p - (const unsigned char *)s), &adv);
        w += cp_width(cp);
        p += adv;
    }
    return w;
}

/* Copy s into out, cutting it to `cols` display columns with an ellipsis. */
static void utf8_fit(char *out, size_t outsz, const char *s, int cols) {
    if (outsz == 0) return;
    out[0] = 0;
    if (cols <= 0) return;
    if (utf8_cols(s) <= cols) { scopy(out, outsz, s); return; }
    const unsigned char *p = (const unsigned char *)s;
    size_t n = strlen(s), o = 0;
    int w = 0;
    while (*p) {
        size_t adv;
        wint_t cp = utf8_decode(p, n - (size_t)(p - (const unsigned char *)s), &adv);
        int cw = cp_width(cp);
        if (w + cw > cols - 1 || o + adv + 4 >= outsz) break;
        memcpy(out + o, p, adv);
        o += adv;
        w += cw;
        p += adv;
    }
    memcpy(out + o, "\xE2\x80\xA6", 3);   /* … */
    out[o + 3] = 0;
}

/* ASCII case-insensitive substring search (UTF-8 bytes compare exactly). */
static int str_icontains(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (const char *h = hay; *h; h++)
        if (strncasecmp(h, needle, nl) == 0) return 1;
    return 0;
}

/* Every space-separated term of `query` occurs in `a` or `b`. */
static int match_terms(const char *query, const char *a, const char *b) {
    char term[128];
    const char *q = query;
    while (*q) {
        while (*q == ' ') q++;
        if (!*q) break;
        size_t n = 0;
        while (q[n] && q[n] != ' ' && n < sizeof term - 1) { term[n] = q[n]; n++; }
        term[n] = 0;
        q += n;
        while (*q && *q != ' ') q++;
        if (!str_icontains(a, term) && !(b && str_icontains(b, term))) return 0;
    }
    return 1;
}

/* Relevance of a filter match: label hits beat description hits, and a
 * term that starts a word in the label scores highest. */
static int match_score(const char *query, const char *label) {
    char term[128];
    int score = 0;
    const char *q = query;
    while (*q) {
        while (*q == ' ') q++;
        if (!*q) break;
        size_t n = 0;
        while (q[n] && q[n] != ' ' && n < sizeof term - 1) { term[n] = q[n]; n++; }
        term[n] = 0;
        q += n;
        while (*q && *q != ' ') q++;
        for (const char *h = label; *h; h++) {
            if (strncasecmp(h, term, n)) continue;
            score += (h == label || !isalnum((unsigned char)h[-1])) ? 3 : 2;
            break;
        }
    }
    return score;
}

static void sanitize_label(char *s) {
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == 0x7F) *s = ' ';
}

/* ---- paths ---------------------------------------------------------- */
static int file_exists(const char *p) {
    struct stat st;
    return p && *p && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int dir_exists(const char *p) {
    struct stat st;
    return p && *p && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char *path_base(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* VidTerm edits storyboards: only .film files are welcome. */
static int is_film_path(const char *p) {
    const char *base = path_base(p);
    const char *ext = strrchr(base, '.');
    return ext && !strcasecmp(ext, ".film");
}

static void path_dir(const char *p, char *out, size_t n) {
    const char *s = strrchr(p, '/');
    if (!s) { snprintf(out, n, "."); return; }
    if (s == p) { snprintf(out, n, "/"); return; }
    snprintf(out, n, "%.*s", (int)(s - p), p);
}

static void path_join(char *out, size_t n, const char *dir, const char *name) {
    if (!dir || !*dir || name[0] == '/') scopy(out, n, name);
    else if (dir[strlen(dir) - 1] == '/') snprintf(out, n, "%s%s", dir, name);
    else snprintf(out, n, "%s/%s", dir, name);
}

/* Absolute, lexically normalised path (the file need not exist). */
static void path_abs(const char *p, char *out, size_t n) {
    char tmp[PATH_MAX * 2], cwd[PATH_MAX];
    if (p[0] == '~' && (p[1] == '/' || !p[1]) && getenv("HOME"))
        snprintf(tmp, sizeof tmp, "%s%s", getenv("HOME"), p + 1);
    else if (p[0] == '/')
        scopy(tmp, sizeof tmp, p);
    else
        snprintf(tmp, sizeof tmp, "%s/%s", getcwd(cwd, sizeof cwd) ? cwd : ".", p);
    /* collapse "." and ".." segments */
    char *seg[256];
    int ns = 0;
    char *save = NULL;
    for (char *t = strtok_r(tmp, "/", &save); t && ns < 256; t = strtok_r(NULL, "/", &save)) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) { if (ns) ns--; continue; }
        seg[ns++] = t;
    }
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < ns && o + 2 < n; i++) {
        int w = snprintf(out + o, n - o, "/%s", seg[i]);
        if (w < 0) break;
        o += (size_t)w;
        if (o >= n) { o = n - 1; break; }
    }
    if (!ns) snprintf(out, n, "/");
}

/* `abs` relative to directory `base` when it lives inside it. */
static void path_rel(const char *base, const char *abs, char *out, size_t n) {
    size_t bl = strlen(base);
    if (bl && !strncmp(abs, base, bl) && abs[bl] == '/') scopy(out, n, abs + bl + 1);
    else scopy(out, n, abs);
}

static void mkdirs(const char *path) {
    char tmp[PATH_MAX];
    scopy(tmp, sizeof tmp, path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    char *data = malloc(cap + 1);
    for (;;) {
        if (n == cap) { cap *= 2; data = realloc(data, cap + 1); }
        size_t got = fread(data + n, 1, cap - n, f);
        if (!got) break;
        n += got;
    }
    fclose(f);
    data[n] = 0;
    if (len) *len = n;
    return data;
}

/* ================================================================== */
/* Text buffer: lines of code points                                   */
/* ================================================================== */
typedef struct { wint_t *chars; int len, cap; } Line;
typedef struct { Line *lines; int count, cap; } Buffer;

static void line_reserve(Line *l, int need) {
    if (need <= l->cap) return;
    int cap = l->cap ? l->cap : 16;
    while (cap < need) cap *= 2;
    l->chars = realloc(l->chars, sizeof(wint_t) * (size_t)cap);
    l->cap = cap;
}

static void line_free(Line *l) { free(l->chars); l->chars = NULL; l->len = l->cap = 0; }

static void line_copy(Line *dst, const Line *src) {
    dst->len = dst->cap = src->len;
    dst->chars = src->len ? malloc(sizeof(wint_t) * (size_t)src->len) : NULL;
    if (src->len) memcpy(dst->chars, src->chars, sizeof(wint_t) * (size_t)src->len);
}

static void line_insert_n(Line *l, int at, const wint_t *s, int n) {
    if (n <= 0) return;
    at = iclamp(at, 0, l->len);
    line_reserve(l, l->len + n);
    memmove(l->chars + at + n, l->chars + at, sizeof(wint_t) * (size_t)(l->len - at));
    memcpy(l->chars + at, s, sizeof(wint_t) * (size_t)n);
    l->len += n;
}

static void line_delete_n(Line *l, int at, int n) {
    if (at < 0 || at >= l->len || n <= 0) return;
    if (at + n > l->len) n = l->len - at;
    memmove(l->chars + at, l->chars + at + n, sizeof(wint_t) * (size_t)(l->len - at - n));
    l->len -= n;
}

static void buf_init(Buffer *b) { memset(b, 0, sizeof *b); }

static void buf_reserve(Buffer *b, int need) {
    if (need <= b->cap) return;
    int cap = b->cap ? b->cap : 64;
    while (cap < need) cap *= 2;
    b->lines = realloc(b->lines, sizeof(Line) * (size_t)cap);
    b->cap = cap;
}

static void buf_free(Buffer *b) {
    for (int i = 0; i < b->count; i++) line_free(&b->lines[i]);
    free(b->lines);
    buf_init(b);
}

static void buf_copy(Buffer *dst, const Buffer *src) {
    buf_init(dst);
    buf_reserve(dst, src->count ? src->count : 1);
    dst->count = src->count;
    for (int i = 0; i < src->count; i++) line_copy(&dst->lines[i], &src->lines[i]);
}

static void buf_insert_lines(Buffer *b, int at, int n) {
    buf_reserve(b, b->count + n);
    memmove(b->lines + at + n, b->lines + at, sizeof(Line) * (size_t)(b->count - at));
    memset(b->lines + at, 0, sizeof(Line) * (size_t)n);
    b->count += n;
}

static void buf_remove_lines(Buffer *b, int at, int n) {
    for (int i = at; i < at + n; i++) line_free(&b->lines[i]);
    memmove(b->lines + at, b->lines + at + n, sizeof(Line) * (size_t)(b->count - at - n));
    b->count -= n;
}

static void buf_reset(Buffer *b) {
    buf_free(b);
    buf_insert_lines(b, 0, 1);
}

/* Insert text (may contain '\n') at the row/col pointed to and leave them after it. */
static void buf_insert_text(Buffer *b, int *row, int *col, const wint_t *s, int n) {
    Line *l = &b->lines[*row];
    int c = iclamp(*col, 0, l->len);
    int tail_n = l->len - c;
    wint_t *tail = NULL;
    if (tail_n > 0) {
        tail = malloc(sizeof(wint_t) * (size_t)tail_n);
        memcpy(tail, l->chars + c, sizeof(wint_t) * (size_t)tail_n);
    }
    l->len = c;
    int r = *row, i = 0;
    while (i < n) {
        int j = i;
        while (j < n && s[j] != '\n') j++;
        line_insert_n(&b->lines[r], b->lines[r].len, s + i, j - i);
        if (j < n) { buf_insert_lines(b, r + 1, 1); r++; }
        i = j + 1;
    }
    int end = b->lines[r].len;
    if (tail_n > 0) line_insert_n(&b->lines[r], end, tail, tail_n);
    free(tail);
    *row = r;
    *col = end;
}

static void buf_delete_range(Buffer *b, int sr, int sc, int er, int ec) {
    if (sr == er) { line_delete_n(&b->lines[sr], sc, ec - sc); return; }
    Line *first = &b->lines[sr], *last = &b->lines[er];
    first->len = sc;
    line_insert_n(first, sc, last->chars + ec, last->len - ec);
    buf_remove_lines(b, sr + 1, er - sr);
}

static wint_t *buf_range_text(const Buffer *b, int sr, int sc, int er, int ec, int *n) {
    int total = 0;
    for (int r = sr; r <= er; r++) {
        int a = r == sr ? sc : 0, z = r == er ? ec : b->lines[r].len;
        total += z - a + (r < er);
    }
    wint_t *out = malloc(sizeof(wint_t) * (size_t)(total + 1));
    int o = 0;
    for (int r = sr; r <= er; r++) {
        int a = r == sr ? sc : 0, z = r == er ? ec : b->lines[r].len;
        if (z > a) memcpy(out + o, b->lines[r].chars + a, sizeof(wint_t) * (size_t)(z - a));
        o += z - a;
        if (r < er) out[o++] = '\n';
    }
    out[o] = 0;
    *n = o;
    return out;
}

static char *wtext_to_utf8(const wint_t *s, int n) {
    char *out = malloc((size_t)n * 4 + 1);
    size_t o = 0;
    for (int i = 0; i < n; i++) o += utf8_encode(s[i], out + o);
    out[o] = 0;
    return out;
}

static wint_t *utf8_to_wtext(const char *s, int *n) {
    size_t len = strlen(s), i = 0;
    wint_t *out = malloc(sizeof(wint_t) * (len + 1));
    int o = 0;
    while (i < len) {
        size_t adv;
        wint_t cp = utf8_decode((const unsigned char *)s + i, len - i, &adv);
        if (cp != '\r') out[o++] = cp;
        i += adv;
    }
    out[o] = 0;
    *n = o;
    return out;
}

static char *buf_to_utf8(const Buffer *b, int crlf, size_t *outlen) {
    size_t size = 1;
    for (int i = 0; i < b->count; i++) size += (size_t)b->lines[i].len * 4 + 2;
    char *out = malloc(size), *w = out;
    for (int i = 0; i < b->count; i++) {
        for (int j = 0; j < b->lines[i].len; j++) w += utf8_encode(b->lines[i].chars[j], w);
        if (i < b->count - 1) {
            if (crlf) *w++ = '\r';
            *w++ = '\n';
        }
    }
    *w = 0;
    if (outlen) *outlen = (size_t)(w - out);
    return out;
}

static void buf_from_utf8(Buffer *b, const char *data, size_t len, int *crlf) {
    buf_reset(b);
    if (crlf) *crlf = 0;
    size_t i = 0;
    if (len >= 3 && !memcmp(data, "\xEF\xBB\xBF", 3)) i = 3;   /* BOM */
    int row = 0;
    while (i < len) {
        size_t adv;
        wint_t cp = utf8_decode((const unsigned char *)data + i, len - i, &adv);
        if (cp == '\r') {
            if (crlf && i + 1 < len && data[i + 1] == '\n') *crlf = 1;
        } else if (cp == '\n') {
            buf_insert_lines(b, ++row, 1);
        } else {
            Line *l = &b->lines[row];
            line_reserve(l, l->len + 1);
            l->chars[l->len++] = cp;
        }
        i += adv;
    }
}

/* ================================================================== */
/* Languages and syntax highlighting                                   */
/* ================================================================== */
enum { LANG_TEXT, LANG_FILM, LANG_JSON, LANG_PY, LANG_MD, LANG_SH };

enum {
    SY_PLAIN, SY_COMMENT, SY_STRING, SY_SCENE, SY_PROJECT, SY_COMMAND, SY_KEY,
    SY_NUMBER, SY_COLOR, SY_PUNCT, SY_KEYWORD, SY_TYPE, SY_CONST, SY_BAD,
    SY_HEADING, SY_COUNT
};

static const char *lang_name(int lang) {
    static const char *names[] = { "text", "film", "json", "python", "markdown", "shell" };
    return names[lang];
}

static int lang_for_path(const char *p) {
    const char *ext = strrchr(path_base(p), '.');
    if (!*p) return LANG_FILM;                 /* new buffers are storyboards */
    if (!ext) return LANG_TEXT;
    if (!strcasecmp(ext, ".film")) return LANG_FILM;
    if (!strcasecmp(ext, ".json")) return LANG_JSON;
    if (!strcasecmp(ext, ".py")) return LANG_PY;
    if (!strcasecmp(ext, ".md") || !strcasecmp(ext, ".markdown")) return LANG_MD;
    if (!strcasecmp(ext, ".sh") || !strcasecmp(ext, ".bash")) return LANG_SH;
    return LANG_TEXT;
}

/* .film commands (docs/DSL.md). Project settings come before the first scene. */
static const char *FILM_PROJECT[] = {
    "canvas", "fps", "export", "lang", "font", "music", "music-fx", "captions", "subtitle", NULL
};
static const char *FILM_SCENE[] = {
    "duration", "bg", "gradient", "image", "video", "text", "overlay", "overlay-video",
    "overlay-fx", "sound", "sound-fx", "caption", "chapter", "say", "effect", "voice-fx",
    "transition", NULL
};

static int wmatch(const wint_t *w, int n, const char *s) {
    for (int i = 0; i < n; i++)
        if (!s[i] || w[i] != (wint_t)(unsigned char)s[i]) return 0;
    return s[n] == 0;
}

static int word_in(const wint_t *w, int n, const char **list) {
    for (int i = 0; list[i]; i++)
        if (wmatch(w, n, list[i])) return 1;
    return 0;
}

static int is_wordc(wint_t c) { return c == '_' || (c < 128 && isalnum((int)c)) || c > 127; }
static int is_digitc(wint_t c) { return c >= '0' && c <= '9'; }

/* Parse "#rgb" / "#rrggbb" at s[i]; returns its length or 0. */
static int hex_color_at(const wint_t *s, int i, int len, uint32_t *out) {
    if (i >= len || s[i] != '#') return 0;
    int n = 0;
    while (i + 1 + n < len && n < 7 && s[i + 1 + n] < 128 && isxdigit((int)s[i + 1 + n])) n++;
    if (n != 3 && n != 6) return 0;
    if (i + 1 + n < len && is_wordc(s[i + 1 + n])) return 0;
    unsigned v = 0;
    for (int k = 0; k < n; k++) {
        int c = (int)s[i + 1 + k];
        v = v * 16 + (unsigned)(isdigit(c) ? c - '0' : (tolower(c) - 'a' + 10));
    }
    if (n == 3)
        v = ((v >> 8 & 0xF) * 0x11) << 16 | ((v >> 4 & 0xF) * 0x11) << 8 | (v & 0xF) * 0x11;
    if (out) *out = v;
    return n + 1;
}

static void hl_film(const wint_t *s, int len, unsigned char *st) {
    int i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) st[i++] = SY_PLAIN;
    if (i < len && s[i] == '#') { while (i < len) st[i++] = SY_COMMENT; return; }
    int start = i;
    while (i < len && s[i] != ' ' && s[i] != '\t') i++;
    int n = i - start, kind = SY_BAD;
    if (n == 5 && wmatch(s + start, 5, "scene")) kind = SY_SCENE;
    else if (word_in(s + start, n, FILM_PROJECT)) kind = SY_PROJECT;
    else if (word_in(s + start, n, FILM_SCENE)) kind = SY_COMMAND;
    for (int j = start; j < i; j++) st[j] = (unsigned char)kind;
    while (i < len) {
        wint_t c = s[i];
        if (c == '"') {
            int j = i++;
            while (i < len && s[i] != '"') { if (s[i] == '\\' && i + 1 < len) i++; i++; }
            if (i < len) i++;
            for (; j < i; j++) st[j] = SY_STRING;
            continue;
        }
        if (c == ' ' || c == '\t') { st[i++] = SY_PLAIN; continue; }
        int j = i;
        while (j < len && s[j] != ' ' && s[j] != '\t' && s[j] != '"') j++;
        int eq = -1;
        for (int k = i; k < j; k++) if (s[k] == '=') { eq = k; break; }
        int v = eq >= 0 ? eq + 1 : i;
        wint_t f = v < j ? s[v] : 0;
        int color = f == '#' && hex_color_at(s, v, len, NULL);
        int literal = is_digitc(f) || f == '.' || (f == '-' && v + 1 < j && is_digitc(s[v + 1]));
        int cnst = (j - v == 4 && wmatch(s + v, 4, "true")) || (j - v == 5 && wmatch(s + v, 5, "false")) ||
                   (j - v == 4 && wmatch(s + v, 4, "auto")) || (j - v == 4 && wmatch(s + v, 4, "none"));
        for (int k = i; k < j; k++) {
            int sy = SY_PLAIN;
            if (eq >= 0 && k < eq) sy = SY_KEY;
            else if (k == eq) sy = SY_PUNCT;
            else if (color) sy = SY_COLOR;
            else if (literal) sy = SY_NUMBER;
            else if (cnst) sy = SY_CONST;
            st[k] = (unsigned char)sy;
        }
        i = j;
    }
}

static int kw_in(const wint_t *w, int n, const char *const *list) {
    for (int i = 0; list[i]; i++)
        if (wmatch(w, n, list[i])) return 1;
    return 0;
}

/* Generic highlighter for JSON, Python, shell and Markdown. */
static void hl_generic(const wint_t *s, int len, unsigned char *st, int lang) {
    static const char *const PY_KW[] = {
        "def", "return", "if", "elif", "else", "for", "while", "import", "from", "as", "class",
        "try", "except", "finally", "with", "lambda", "pass", "break", "continue", "yield",
        "global", "nonlocal", "in", "not", "and", "or", "is", "async", "await", "del", "raise",
        "assert", NULL
    };
    static const char *const PY_CONST[] = { "None", "True", "False", "self", NULL };
    static const char *const SH_KW[] = {
        "if", "then", "else", "elif", "fi", "for", "do", "done", "while", "case", "esac",
        "in", "function", "return", "export", "local", "echo", "set", NULL
    };
    memset(st, SY_PLAIN, (size_t)len);
    if (lang == LANG_MD) {
        int i = 0;
        while (i < len && s[i] == ' ') i++;
        if (i < len && s[i] == '#') { memset(st, SY_HEADING, (size_t)len); return; }
        if (i < len && (s[i] == '-' || s[i] == '*' || s[i] == '>') ) st[i] = SY_PUNCT;
        int code = 0;
        for (int k = 0; k < len; k++) {
            if (s[k] == '`') { code = !code; st[k] = SY_STRING; continue; }
            if (code) st[k] = SY_STRING;
            else if (s[k] == '|') st[k] = SY_PUNCT;
        }
        return;
    }
    int i = 0;
    while (i < len) {
        wint_t c = s[i];
        if ((lang == LANG_PY || lang == LANG_SH) && c == '#') {
            while (i < len) st[i++] = SY_COMMENT;
            break;
        }
        if (c == '"' || c == '\'' || (c == '`' && lang == LANG_SH)) {
            int j = i++;
            while (i < len && s[i] != c) { if (s[i] == '\\' && i + 1 < len) i++; i++; }
            if (i < len) i++;
            int key = 0;
            if (lang == LANG_JSON) {
                int k = i;
                while (k < len && (s[k] == ' ' || s[k] == '\t')) k++;
                key = k < len && s[k] == ':';
            }
            for (; j < i; j++) st[j] = key ? SY_KEY : SY_STRING;
            continue;
        }
        if (is_digitc(c) || (c == '-' && i + 1 < len && is_digitc(s[i + 1]) && (i == 0 || !is_wordc(s[i - 1])))) {
            if (i > 0 && is_wordc(s[i - 1])) { i++; continue; }
            int j = i + 1;
            while (j < len && (is_digitc(s[j]) || s[j] == '.' || s[j] == '_' || s[j] == 'e' || s[j] == 'E' ||
                               (s[j] < 128 && isxdigit((int)s[j]) && i + 1 < len && s[i + 1] == 'x') || s[j] == 'x'))
                j++;
            for (; i < j; i++) st[i] = SY_NUMBER;
            continue;
        }
        if (is_wordc(c)) {
            int j = i;
            while (j < len && is_wordc(s[j])) j++;
            int n = j - i, sy = SY_PLAIN;
            if (lang == LANG_PY) {
                if (kw_in(s + i, n, PY_KW)) sy = SY_KEYWORD;
                else if (kw_in(s + i, n, PY_CONST)) sy = SY_CONST;
                else if (c >= 'A' && c <= 'Z') sy = SY_TYPE;
                else if (j < len && s[j] == '(') sy = SY_COMMAND;
            } else if (lang == LANG_SH) {
                if (kw_in(s + i, n, SH_KW)) sy = SY_KEYWORD;
            } else if (lang == LANG_JSON) {
                if (wmatch(s + i, n, "true") || wmatch(s + i, n, "false") || wmatch(s + i, n, "null")) sy = SY_CONST;
            }
            for (; i < j; i++) st[i] = (unsigned char)sy;
            continue;
        }
        if (c == '$' && lang == LANG_SH) {
            int j = i + 1;
            while (j < len && (is_wordc(s[j]) || s[j] == '{' || s[j] == '}')) j++;
            for (; i < j; i++) st[i] = SY_TYPE;
            continue;
        }
        if (c < 128 && strchr("{}[]()<>=:,;.!?+-*/%&|^~@", (int)c)) st[i] = SY_PUNCT;
        i++;
    }
}

static void highlight_line(const Line *l, unsigned char *st, int lang) {
    if (lang == LANG_FILM) {
        memset(st, SY_PLAIN, (size_t)l->len);
        hl_film(l->chars, l->len, st);
    } else if (lang == LANG_TEXT) {
        memset(st, SY_PLAIN, (size_t)l->len);
    } else {
        hl_generic(l->chars, l->len, st, lang);
    }
}

/* Leading-whitespace length of a line. */
static int line_indent(const Line *l) {
    int i = 0;
    while (i < l->len && (l->chars[i] == ' ' || l->chars[i] == '\t')) i++;
    return i;
}

/* Is line l a "scene" header (first word is scene)? */
static int line_is_scene(const Line *l) {
    int i = line_indent(l);
    return l->len - i >= 5 && wmatch(l->chars + i, 5, "scene") &&
           (l->len - i == 5 || l->chars[i + 5] == ' ' || l->chars[i + 5] == '\t');
}

/* First word of a line as ASCII (for context-aware inserts). */
static void line_first_word(const Line *l, char *out, size_t n) {
    int i = line_indent(l);
    size_t o = 0;
    while (i < l->len && l->chars[i] != ' ' && l->chars[i] != '\t' && o + 1 < n) {
        out[o++] = l->chars[i] < 128 ? (char)l->chars[i] : '?';
        i++;
    }
    out[o] = 0;
}

/* ================================================================== */
/* Themes                                                              */
/* ================================================================== */
typedef struct {
    const char *name;
    uint32_t bg, panel, panel2, border, text, muted, dim, accent, accent2;
    uint32_t green, yellow, red, orange, curline, sel, gutter, match, errline, shadow, sidebar;
    uint32_t sy[SY_COUNT];
} Theme;

#define RGB(r, g, b) ((uint32_t)(((r) << 16) | ((g) << 8) | (b)))

static const Theme THEMES[] = {
    { "Midnight",
      RGB(17, 20, 27), RGB(27, 32, 44), RGB(38, 45, 62), RGB(52, 61, 82), RGB(226, 232, 240),
      RGB(124, 136, 160), RGB(80, 90, 112), RGB(96, 180, 255), RGB(167, 139, 250),
      RGB(110, 231, 160), RGB(242, 190, 90), RGB(255, 122, 137), RGB(255, 169, 110),
      RGB(25, 30, 41), RGB(50, 74, 126), RGB(70, 80, 102), RGB(92, 76, 30), RGB(70, 26, 36),
      RGB(8, 10, 14), RGB(21, 25, 34),
      { RGB(226, 232, 240), RGB(118, 133, 162), RGB(242, 190, 90), RGB(255, 169, 110),
        RGB(167, 139, 250), RGB(96, 180, 255), RGB(110, 231, 190), RGB(199, 146, 234),
        RGB(226, 232, 240), RGB(146, 158, 182), RGB(96, 180, 255), RGB(110, 231, 190),
        RGB(255, 169, 110), RGB(255, 122, 137), RGB(96, 180, 255) } },
    { "Daylight",
      RGB(250, 250, 252), RGB(236, 239, 244), RGB(222, 227, 236), RGB(200, 206, 218), RGB(36, 41, 51),
      RGB(100, 110, 130), RGB(160, 168, 182), RGB(9, 105, 218), RGB(130, 80, 223),
      RGB(26, 127, 55), RGB(154, 103, 0), RGB(207, 34, 46), RGB(188, 76, 0),
      RGB(240, 243, 249), RGB(191, 213, 247), RGB(160, 168, 182), RGB(255, 230, 150), RGB(255, 220, 224),
      RGB(196, 200, 210), RGB(244, 246, 250),
      { RGB(36, 41, 51), RGB(110, 119, 129), RGB(10, 48, 105), RGB(207, 34, 46),
        RGB(130, 80, 223), RGB(5, 80, 174), RGB(17, 99, 41), RGB(149, 56, 0),
        RGB(36, 41, 51), RGB(87, 96, 106), RGB(207, 34, 46), RGB(130, 80, 223),
        RGB(5, 80, 174), RGB(207, 34, 46), RGB(5, 80, 174) } },
    { "Nebula",
      RGB(40, 42, 54), RGB(33, 34, 44), RGB(54, 57, 74), RGB(68, 71, 90), RGB(248, 248, 242),
      RGB(150, 160, 196), RGB(98, 114, 164), RGB(189, 147, 249), RGB(255, 121, 198),
      RGB(80, 250, 123), RGB(241, 250, 140), RGB(255, 85, 85), RGB(255, 184, 108),
      RGB(48, 50, 66), RGB(70, 74, 100), RGB(98, 114, 164), RGB(96, 86, 40), RGB(84, 32, 44),
      RGB(20, 21, 28), RGB(33, 34, 44),
      { RGB(248, 248, 242), RGB(98, 114, 164), RGB(241, 250, 140), RGB(255, 121, 198),
        RGB(189, 147, 249), RGB(139, 233, 253), RGB(80, 250, 123), RGB(189, 147, 249),
        RGB(248, 248, 242), RGB(191, 191, 191), RGB(255, 121, 198), RGB(139, 233, 253),
        RGB(189, 147, 249), RGB(255, 85, 85), RGB(189, 147, 249) } },
    { "Ember",
      RGB(24, 20, 18), RGB(34, 28, 25), RGB(48, 40, 35), RGB(70, 58, 50), RGB(236, 226, 214),
      RGB(165, 146, 130), RGB(108, 94, 84), RGB(255, 158, 80), RGB(236, 98, 95),
      RGB(152, 200, 120), RGB(238, 196, 110), RGB(240, 96, 96), RGB(255, 158, 80),
      RGB(32, 27, 24), RGB(86, 60, 40), RGB(108, 94, 84), RGB(92, 70, 30), RGB(74, 30, 26),
      RGB(10, 8, 7), RGB(29, 24, 22),
      { RGB(236, 226, 214), RGB(128, 112, 98), RGB(238, 196, 110), RGB(255, 158, 80),
        RGB(236, 98, 95), RGB(130, 190, 220), RGB(152, 200, 120), RGB(214, 150, 220),
        RGB(236, 226, 214), RGB(170, 150, 130), RGB(236, 98, 95), RGB(130, 190, 220),
        RGB(214, 150, 220), RGB(240, 96, 96), RGB(255, 158, 80) } },
};
#define NTHEMES ARRAY_LEN(THEMES)
static const Theme *T = &THEMES[0];
static const char *THEME_NAMES[] = { "Midnight", "Daylight", "Nebula", "Ember", NULL };

/* Readable text colour on top of background c. */
static uint32_t contrast_on(uint32_t c) {
    uint8_t r, g, b;
    rgb_split(c, &r, &g, &b);
    return (r * 299 + g * 587 + b * 114) / 1000 > 140 ? rgb(16, 18, 24) : rgb(245, 247, 250);
}

/* ---- colour pairs ---------------------------------------------------
 * The menu and form libraries style text with COLOR_PAIR attributes. Each
 * semantic role gets a pair whose colours are palette slots: the slot is the
 * nearest xterm-256 entry (so pair mode still looks right on 256-colour
 * terminals) and init_color() records the exact theme RGB in it.
 * truecolorize() then resolves every pair cell back to 24-bit colour through
 * pair_content() + color_content(). */
enum {
    PR_MENU, PR_MENU_SEL, PR_MENU_GREY, PR_MENU_MATCH, PR_FIELD, PR_FIELD_FOCUS, PR_FIELD_BAD, PR_COUNT
};
static short PAIR[PR_COUNT];
static uint32_t pal_rgb[256];
static unsigned char pal_used[256];
static int g_rgb = 1;   /* truecolor terminal */

static uint32_t xterm_rgb(int idx) {
    static const uint32_t base[16] = {
        0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xc0c0c0,
        0x808080, 0xff0000, 0x00ff00, 0xffff00, 0x0000ff, 0xff00ff, 0x00ffff, 0xffffff };
    if (idx < 16) return base[idx];
    if (idx >= 232) { int v = 8 + (idx - 232) * 10; return rgb((uint8_t)v, (uint8_t)v, (uint8_t)v); }
    idx -= 16;
    int r = idx / 36, g = (idx / 6) % 6, b = idx % 6;
    return rgb((uint8_t)(r ? 55 + r * 40 : 0), (uint8_t)(g ? 55 + g * 40 : 0), (uint8_t)(b ? 55 + b * 40 : 0));
}

static short pal_slot(uint32_t c) {
    uint8_t r, g, b;
    rgb_split(c, &r, &g, &b);
    int best = 16;
    long bestd = LONG_MAX;
    for (int i = 16; i < 256; i++) {
        if (pal_used[i]) {
            if (pal_rgb[i] == c) return (short)i;
            continue;
        }
        uint8_t xr, xg, xb;
        rgb_split(xterm_rgb(i), &xr, &xg, &xb);
        long d = (long)(xr - r) * (xr - r) + (long)(xg - g) * (xg - g) + (long)(xb - b) * (xb - b);
        if (d < bestd) { bestd = d; best = i; }
    }
    pal_used[best] = 1;
    pal_rgb[best] = c;
    init_color((short)best, r, g, b);
    return (short)best;
}

static uint32_t slot_rgb(short slot) {
    short r, g, b;
    if (color_content(slot, &r, &g, &b) != OK) return xterm_rgb(slot);
    return rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

static void theme_pairs(void) {
    reset_color_pairs();
    memset(pal_used, 0, sizeof pal_used);
    const uint32_t roles[PR_COUNT][2] = {
        [PR_MENU] = { T->text, T->panel },
        [PR_MENU_SEL] = { contrast_on(T->accent), T->accent },
        [PR_MENU_GREY] = { T->dim, T->panel },
        [PR_MENU_MATCH] = { T->yellow, T->accent },
        [PR_FIELD] = { T->text, T->bg },
        [PR_FIELD_FOCUS] = { T->text, T->curline },
        [PR_FIELD_BAD] = { T->text, T->errline },
    };
    for (int i = 0; i < PR_COUNT; i++) {
        int pr = alloc_pair(pal_slot(roles[i][0]), pal_slot(roles[i][1]));
        PAIR[i] = (short)(pr > 0 ? pr : 0);
    }
}

/* Repaint pair-coloured cells of a window in exact 24-bit theme colours. */
static void truecolorize(WINDOW *w) {
    if (!g_rgb || !w) return;
    int h, wd, oy, ox;
    getmaxyx(w, h, wd);
    getyx(w, oy, ox);
    attr_t oa;
    short op;
    wattr_get(w, &oa, &op, NULL);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < wd; x++) {
            cchar_t cc;
            wchar_t wch[CCHARW_MAX];
            attr_t a;
            short pair, f = 0, b = 0;
            if (mvwin_wch(w, y, x, &cc) != OK) continue;
            getcchar(&cc, wch, &a, &pair, NULL);
            if (pair <= 0 || (unsigned)wch[0] > 0x10FFFF) continue;
            pair_content(pair, &f, &b);
            wchar_t one[2] = { wch[0], 0 };
            setcchar(&cc, one, a, 0, NULL);
            wattrset(w, A_NORMAL);
            wset_rgb(w, slot_rgb(f), slot_rgb(b));
            mvwadd_wch(w, y, x, &cc);
            if (cp_width((wint_t)wch[0]) == 2) x++;
        }
    }
    wattr_set(w, oa, op, NULL);
    wmove(w, oy, ox);
}

/* ================================================================== */
/* Settings, config, recent files                                      */
/* ================================================================== */
typedef struct {
    int theme, tabw, spaces, wrap, line_numbers, syntax, whitespace, side_panel, timeline;
    int status_bar, sounds, animations, autosave_blur, visual_bell, live_check;
    char vt_path[PATH_MAX];
    int motion;
} Settings;

/* Animation feel: which easing curve drives each kind of movement. */
typedef struct { const char *name; tui_ease_fn drop, unroll, rise, toast; } Motion;
static const Motion MOTIONS[] = {
    { "springy", tui_ease_back_out, tui_ease_cubic_out, tui_ease_quad_out, tui_ease_smoothstep },
    { "smooth", tui_ease_cubic_inout, tui_ease_quart_out, tui_ease_quint_out, tui_ease_sine_inout },
    { "snappy", tui_ease_expo_out, tui_ease_expo_inout, tui_ease_quart_inout, tui_ease_quint_inout },
    { "bouncy", tui_ease_bounce_out, tui_ease_bounce_inout, tui_ease_back_inout, tui_ease_bounce_in },
    { "elastic", tui_ease_elastic_out, tui_ease_elastic_inout, tui_ease_elastic_in, tui_ease_back_in },
    { "gentle", tui_ease_sine_out, tui_ease_sine_in, tui_ease_circ_out, tui_ease_circ_inout },
    { "eager", tui_ease_quad_inout, tui_ease_circ_in, tui_ease_cubic_in, tui_ease_quart_in },
    { "steady", tui_ease_linear, tui_ease_quad_in, tui_ease_quint_in, tui_ease_expo_in },
};
static const char *MOTION_NAMES[] = { "springy", "smooth", "snappy", "bouncy", "elastic", "gentle", "eager", "steady", NULL };
#define MOTION (&MOTIONS[S.motion])

static Settings S = { 0, 2, 1, 0, 1, 1, 0, 1, 1, 1, 0, 1, 0, 1, 1, "", 0 };

static void config_dir(char *out, size_t n) {
    const char *x = getenv("XDG_CONFIG_HOME");
    if (x && *x) snprintf(out, n, "%s/vidterm", x);
    else snprintf(out, n, "%s/.config/vidterm", getenv("HOME") ? getenv("HOME") : ".");
}

static struct { const char *key; int *val; } CONFIG_INTS[] = {
    { "theme", &S.theme }, { "tab_width", &S.tabw }, { "insert_spaces", &S.spaces },
    { "word_wrap", &S.wrap }, { "line_numbers", &S.line_numbers }, { "syntax", &S.syntax },
    { "whitespace", &S.whitespace }, { "side_panel", &S.side_panel }, { "timeline", &S.timeline },
    { "status_bar", &S.status_bar }, { "sounds", &S.sounds }, { "animations", &S.animations },
    { "autosave_on_blur", &S.autosave_blur }, { "visual_bell", &S.visual_bell },
    { "live_check", &S.live_check }, { "motion", &S.motion },
};

static void config_load(void) {
    char dir[PATH_MAX], path[PATH_MAX + 16];
    config_dir(dir, sizeof dir);
    snprintf(path, sizeof path, "%s/config", dir);
    char *data = read_file(path, NULL);
    if (!data) return;
    char *save = NULL;
    for (char *ln = strtok_r(data, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(ln, '=');
        if (!eq || ln[0] == '#') continue;
        *eq = 0;
        for (int i = 0; i < ARRAY_LEN(CONFIG_INTS); i++)
            if (!strcmp(ln, CONFIG_INTS[i].key)) *CONFIG_INTS[i].val = atoi(eq + 1);
        if (!strcmp(ln, "vidterminal")) scopy(S.vt_path, sizeof S.vt_path, eq + 1);
    }
    free(data);
    S.theme = iclamp(S.theme, 0, NTHEMES - 1);
    S.tabw = iclamp(S.tabw, 1, 8);
    S.motion = iclamp(S.motion, 0, ARRAY_LEN(MOTIONS) - 1);
}

static void config_save(void) {
    char dir[PATH_MAX], path[PATH_MAX + 16];
    config_dir(dir, sizeof dir);
    mkdirs(dir);
    snprintf(path, sizeof path, "%s/config", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# %s settings\n", APP_NAME);
    for (int i = 0; i < ARRAY_LEN(CONFIG_INTS); i++)
        fprintf(f, "%s=%d\n", CONFIG_INTS[i].key, *CONFIG_INTS[i].val);
    fprintf(f, "vidterminal=%s\n", S.vt_path);
    fclose(f);
}

#define MAX_RECENT 16
typedef struct { char path[PATH_MAX]; int row, col; } Recent;
static Recent RECENT[MAX_RECENT];
static int NRECENT;

static void recent_load(void) {
    char dir[PATH_MAX], path[PATH_MAX + 16];
    config_dir(dir, sizeof dir);
    snprintf(path, sizeof path, "%s/recent", dir);
    char *data = read_file(path, NULL);
    NRECENT = 0;
    if (!data) return;
    char *save = NULL;
    for (char *ln = strtok_r(data, "\n", &save); ln && NRECENT < MAX_RECENT; ln = strtok_r(NULL, "\n", &save)) {
        char *t1 = strchr(ln, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) continue;
        Recent *r = &RECENT[NRECENT++];
        r->row = atoi(ln);
        r->col = atoi(t1 + 1);
        scopy(r->path, sizeof r->path, t2 + 1);
    }
    free(data);
}

static void recent_save(void) {
    char dir[PATH_MAX], path[PATH_MAX + 16];
    config_dir(dir, sizeof dir);
    mkdirs(dir);
    snprintf(path, sizeof path, "%s/recent", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < NRECENT; i++) fprintf(f, "%d\t%d\t%s\n", RECENT[i].row, RECENT[i].col, RECENT[i].path);
    fclose(f);
}

static void recent_touch(const char *path, int row, int col) {
    if (!path || !*path) return;
    int at = -1;
    for (int i = 0; i < NRECENT; i++) if (!strcmp(RECENT[i].path, path)) { at = i; break; }
    Recent r;
    scopy(r.path, sizeof r.path, path);
    r.row = row;
    r.col = col;
    if (at < 0) at = NRECENT < MAX_RECENT ? NRECENT++ : MAX_RECENT - 1;
    memmove(&RECENT[1], &RECENT[0], sizeof(Recent) * (size_t)at);
    RECENT[0] = r;
    recent_save();
}

/* ================================================================== */
/* Document state                                                      */
/* ================================================================== */
typedef struct {
    Buffer buf;
    char path[PATH_MAX];   /* absolute, "" for an untitled buffer */
    int crlf;
    long version, saved_version, gen;
    int row, col;          /* caret */
    int want_x;            /* display column kept by vertical moves (-1 = none) */
    int top, left;         /* first visible view line, horizontal scroll */
    int sel, srow, scol;   /* selection anchor */
    int mark;              /* keyboard selection mode (Ctrl+Space) */
    int overwrite;
    int lang;
    time_t mtime;
} Doc;

static Doc D;
static long vcounter;

static int doc_dirty(void) { return D.version != D.saved_version; }

static void doc_dir(char *out, size_t n) {
    if (D.path[0]) path_dir(D.path, out, n);
    else if (!getcwd(out, n)) snprintf(out, n, ".");
}

static const char *doc_title(void) { return D.path[0] ? path_base(D.path) : "untitled.film"; }

/* ---- undo / redo: whole-buffer snapshots grouped by edit kind -------- */
enum { HK_TYPE = 1, HK_DELETE, HK_NEWLINE, HK_BULK };
typedef struct { Buffer b; int row, col; long version; int kind; size_t cells; } Hist;
#define UNDO_MAX 300
#define UNDO_BUDGET ((size_t)24 << 20)   /* code points kept per stack (~96 MB) */
static Hist *UNDO, *REDO;
static int undo_n, undo_cap, redo_n, redo_cap;
static double last_edit_t;
static int undo_break = 1;

static void hist_drop_oldest(Hist *st, int *n) {
    buf_free(&st[0].b);
    memmove(st, st + 1, sizeof(Hist) * (size_t)(*n - 1));
    (*n)--;
}

static void hist_push(Hist **st, int *n, int *cap, int kind) {
    size_t cells = (size_t)D.buf.count;
    for (int i = 0; i < D.buf.count; i++) cells += (size_t)D.buf.lines[i].len;
    /* whole-buffer snapshots: bound both the count and the memory they use */
    size_t total = cells;
    for (int i = 0; i < *n; i++) total += (*st)[i].cells;
    while (*n > 0 && (*n >= UNDO_MAX || total > UNDO_BUDGET)) {
        total -= (*st)[0].cells;
        hist_drop_oldest(*st, n);
    }
    if (*n >= *cap) {
        *cap = *cap ? *cap * 2 : 32;
        *st = realloc(*st, sizeof(Hist) * (size_t)*cap);
    }
    Hist *h = &(*st)[(*n)++];
    buf_copy(&h->b, &D.buf);
    h->row = D.row;
    h->col = D.col;
    h->version = D.version;
    h->kind = kind;
    h->cells = cells;
}

static void hist_clear(Hist *st, int *n) {
    while (*n) buf_free(&st[--(*n)].b);
}

static void doc_changed(void);   /* defined with the UI: schedules checks, redraws */

/* Call before every modification of D.buf. */
static void edit_begin(int kind) {
    double t = now_ms();
    int coalesce = !undo_break && undo_n > 0 && kind != HK_BULK && UNDO[undo_n - 1].kind == kind &&
                   t - last_edit_t < 1000;
    if (!coalesce) hist_push(&UNDO, &undo_n, &undo_cap, kind);
    hist_clear(REDO, &redo_n);
    last_edit_t = t;
    undo_break = 0;
}

/* Call after every modification. */
static void edit_end(void) {
    D.version = ++vcounter;
    D.gen++;
    D.want_x = -1;
    doc_changed();
}

static void doc_clamp(void) {
    D.row = iclamp(D.row, 0, D.buf.count - 1);
    D.col = iclamp(D.col, 0, D.buf.lines[D.row].len);
    if (D.sel) {
        D.srow = iclamp(D.srow, 0, D.buf.count - 1);
        D.scol = iclamp(D.scol, 0, D.buf.lines[D.srow].len);
    }
}

static int hist_restore(Hist **from, int *nfrom, Hist **to, int *nto, int *tocap) {
    if (!*nfrom) return 0;
    hist_push(to, nto, tocap, HK_BULK);
    Hist h = (*from)[--(*nfrom)];
    buf_free(&D.buf);
    D.buf = h.b;
    D.row = h.row;
    D.col = h.col;
    D.version = h.version;
    D.gen++;
    D.sel = D.mark = 0;
    D.want_x = -1;
    doc_clamp();
    undo_break = 1;
    doc_changed();
    return 1;
}

static int doc_undo(void) { return hist_restore(&UNDO, &undo_n, &REDO, &redo_n, &redo_cap); }
static int doc_redo(void) { return hist_restore(&REDO, &redo_n, &UNDO, &undo_n, &undo_cap); }

/* ---- selection -------------------------------------------------------- */
static void sel_bounds(int *sr, int *sc, int *er, int *ec) {
    if (D.srow < D.row || (D.srow == D.row && D.scol <= D.col)) {
        *sr = D.srow; *sc = D.scol; *er = D.row; *ec = D.col;
    } else {
        *sr = D.row; *sc = D.col; *er = D.srow; *ec = D.scol;
    }
}

static int sel_active(void) { return D.sel && (D.srow != D.row || D.scol != D.col); }

static int sel_contains(int row, int col) {
    if (!sel_active()) return 0;
    int sr, sc, er, ec;
    sel_bounds(&sr, &sc, &er, &ec);
    if (row < sr || row > er) return 0;
    if (row == sr && col < sc) return 0;
    if (row == er && col >= ec) return 0;
    return 1;
}

static void sel_start(void) {
    if (!D.sel) { D.sel = 1; D.srow = D.row; D.scol = D.col; }
}

static void sel_clear(void) { D.sel = 0; D.mark = 0; }

static void sel_set(int sr, int sc, int er, int ec) {
    D.sel = 1;
    D.srow = sr; D.scol = sc;
    D.row = er; D.col = ec;
    D.want_x = -1;
}

/* ---- display columns (tabs expand to the next stop) ------------------ */
static int adv_w(wint_t cp, int x) { return cp == '\t' ? S.tabw - x % S.tabw : cp_width(cp); }

static int line_x(const Line *l, int col) {
    int x = 0;
    for (int i = 0; i < col && i < l->len; i++) x += adv_w(l->chars[i], x);
    return x;
}

/* Column whose cell covers display column x (len when past the end). */
static int line_col_at(const Line *l, int x) {
    int cx = 0;
    for (int i = 0; i < l->len; i++) {
        int w = adv_w(l->chars[i], cx);
        if (x < cx + (w + 1) / 2) return i;
        if (x < cx + w) return i + 1;
        cx += w;
    }
    return l->len;
}

/* ---- view lines: one per buffer line, or several with soft wrap ------ */
typedef struct { int row, c0, c1; } VLine;
static VLine *VL;
static int VLn, VLcap, *VLfirst, VLfirst_cap;
static long VLgen = -1;
static int VLwidth = -1, VLwrap = -1, VLtab = -1;

static void vl_push(int row, int c0, int c1) {
    if (VLn >= VLcap) { VLcap = VLcap ? VLcap * 2 : 256; VL = realloc(VL, sizeof(VLine) * (size_t)VLcap); }
    VL[VLn].row = row; VL[VLn].c0 = c0; VL[VLn].c1 = c1;
    VLn++;
}

static void vl_build(int width) {
    if (width < 4) width = 4;
    if (VLgen == D.gen && VLwidth == width && VLwrap == S.wrap && VLtab == S.tabw) return;
    VLgen = D.gen; VLwidth = width; VLwrap = S.wrap; VLtab = S.tabw;
    VLn = 0;
    if (VLfirst_cap < D.buf.count + 1) {
        VLfirst_cap = D.buf.count + 64;
        VLfirst = realloc(VLfirst, sizeof(int) * (size_t)VLfirst_cap);
    }
    for (int r = 0; r < D.buf.count; r++) {
        const Line *l = &D.buf.lines[r];
        VLfirst[r] = VLn;
        if (!S.wrap || l->len == 0) { vl_push(r, 0, l->len); continue; }
        int c0 = 0, x = 0, base = 0, last_space = -1;
        for (int c = 0; c < l->len; c++) {
            int w = adv_w(l->chars[c], x);
            if (x - base + w > width && c > c0) {
                int brk = (last_space >= c0 && last_space + 1 < c) ? last_space + 1 : c;
                vl_push(r, c0, brk);
                c0 = brk;
                base = line_x(l, c0);
                last_space = -1;
                x = base;
                c = c0 - 1;      /* re-measure from the break */
                continue;
            }
            if (l->chars[c] == ' ') last_space = c;
            x += w;
        }
        vl_push(r, c0, l->len);
    }
    VLfirst[D.buf.count] = VLn;
}

/* View line holding (row, col). */
static int vl_of(int row, int col) {
    int a = VLfirst[row], b = VLfirst[row + 1] - 1;
    for (int v = a; v < b; v++)
        if (col < VL[v].c1) return v;
    return b;
}

/* Display x of col relative to the start of its view line. */
static int vl_relx(int v, int col) {
    const Line *l = &D.buf.lines[VL[v].row];
    return line_x(l, col) - line_x(l, VL[v].c0);
}

/* Column on view line v nearest to relative display x. */
static int vl_col_at(int v, int relx) {
    const Line *l = &D.buf.lines[VL[v].row];
    int base = line_x(l, VL[v].c0);
    int c = line_col_at(l, base + relx);
    int last = VL[v].c1;
    if (v + 1 < VLn && VL[v + 1].row == VL[v].row && c >= last) c = last - 1 < VL[v].c0 ? VL[v].c0 : last - 1;
    return iclamp(c, VL[v].c0, last);
}

/* ================================================================== */
/* Editing operations                                                  */
/* ================================================================== */
static wint_t *CLIP;
static int CLIPn;

static void delete_selection_raw(void) {
    int sr, sc, er, ec;
    sel_bounds(&sr, &sc, &er, &ec);
    buf_delete_range(&D.buf, sr, sc, er, ec);
    D.row = sr;
    D.col = sc;
    sel_clear();
}

static void doc_insert(const wint_t *s, int n, int kind) {
    if (sel_active()) { edit_begin(HK_BULK); delete_selection_raw(); }
    else edit_begin(kind);
    sel_clear();
    if (D.overwrite && n == 1 && s[0] != '\n' && D.col < D.buf.lines[D.row].len)
        line_delete_n(&D.buf.lines[D.row], D.col, 1);
    buf_insert_text(&D.buf, &D.row, &D.col, s, n);
    edit_end();
}

static void doc_delete_selection(void) {
    if (!sel_active()) return;
    edit_begin(HK_BULK);
    delete_selection_raw();
    edit_end();
}

static void doc_backspace(void) {
    if (sel_active()) { doc_delete_selection(); return; }
    sel_clear();
    Line *l = &D.buf.lines[D.row];
    if (D.col > 0) {
        edit_begin(HK_DELETE);
        int n = 1;
        if (S.spaces && line_indent(l) >= D.col && l->chars[D.col - 1] == ' ') {
            /* smart backspace: inside indentation, remove back to the previous stop */
            int x = line_x(l, D.col);
            n = (x - 1) % S.tabw + 1;
            while (n > 1 && (D.col - n < 0 || l->chars[D.col - n] != ' ')) n--;
        }
        line_delete_n(l, D.col - n, n);
        D.col -= n;
        edit_end();
    } else if (D.row > 0) {
        edit_begin(HK_BULK);
        int at = D.buf.lines[D.row - 1].len;
        buf_delete_range(&D.buf, D.row - 1, at, D.row, 0);
        D.row--;
        D.col = at;
        edit_end();
    }
}

static void doc_delete(void) {
    if (sel_active()) { doc_delete_selection(); return; }
    sel_clear();
    Line *l = &D.buf.lines[D.row];
    if (D.col < l->len) {
        edit_begin(HK_DELETE);
        line_delete_n(l, D.col, 1);
        edit_end();
    } else if (D.row + 1 < D.buf.count) {
        edit_begin(HK_BULK);
        buf_delete_range(&D.buf, D.row, D.col, D.row + 1, 0);
        edit_end();
    }
}

static void doc_newline(int smart) {
    if (sel_active()) { edit_begin(HK_BULK); delete_selection_raw(); }
    else edit_begin(HK_NEWLINE);
    sel_clear();
    const Line *l = &D.buf.lines[D.row];
    wint_t ins[64];
    int n = 0;
    ins[n++] = '\n';
    if (smart) {
        int ind = imin(line_indent(l), D.col);
        for (int i = 0; i < ind && n < 48; i++) ins[n++] = l->chars[i];
        /* commands after a scene header are indented into the scene */
        if (D.lang == LANG_FILM && line_is_scene(l) && D.col == l->len)
            for (int i = 0; i < S.tabw && n < 60; i++) ins[n++] = ' ';
    }
    buf_insert_text(&D.buf, &D.row, &D.col, ins, n);
    edit_end();
}

/* Rows covered by the selection, or the caret row. */
static void sel_rows(int *r0, int *r1) {
    if (sel_active()) {
        int sr, sc, er, ec;
        sel_bounds(&sr, &sc, &er, &ec);
        *r0 = sr;
        *r1 = (ec == 0 && er > sr) ? er - 1 : er;
    } else {
        *r0 = *r1 = D.row;
    }
}

static void doc_indent(int dir) {
    int r0, r1;
    sel_rows(&r0, &r1);
    int multi = sel_active() && (r1 > r0 || dir < 0);
    if (dir > 0 && !multi && !sel_active()) {
        wint_t sp[9];
        int n;
        if (S.spaces) {
            n = S.tabw - line_x(&D.buf.lines[D.row], D.col) % S.tabw;
            for (int i = 0; i < n; i++) sp[i] = ' ';
        } else {
            sp[0] = '\t';
            n = 1;
        }
        doc_insert(sp, n, HK_TYPE);
        return;
    }
    edit_begin(HK_BULK);
    for (int r = r0; r <= r1; r++) {
        Line *l = &D.buf.lines[r];
        if (dir > 0) {
            if (!l->len) continue;
            wint_t sp[8];
            int n = S.spaces ? S.tabw : 1;
            for (int i = 0; i < n; i++) sp[i] = S.spaces ? ' ' : '\t';
            line_insert_n(l, 0, sp, n);
            if (D.sel && D.srow == r && D.scol > 0) D.scol += n;
            if (D.row == r && D.col > 0) D.col += n;
        } else {
            int n = 0;
            if (l->len && l->chars[0] == '\t') n = 1;
            else while (n < S.tabw && n < l->len && l->chars[n] == ' ') n++;
            line_delete_n(l, 0, n);
            if (D.sel && D.srow == r) D.scol = imax(0, D.scol - n);
            if (D.row == r) D.col = imax(0, D.col - n);
        }
    }
    edit_end();
}

static const char *comment_prefix(void) {
    switch (D.lang) {
    case LANG_JSON: return NULL;
    case LANG_MD: return NULL;
    default: return "#";
    }
}

static void doc_toggle_comment(void) {
    const char *pre = comment_prefix();
    if (!pre) return;
    int r0, r1;
    sel_rows(&r0, &r1);
    int all = 1, minind = INT_MAX;
    for (int r = r0; r <= r1; r++) {
        const Line *l = &D.buf.lines[r];
        int i = line_indent(l);
        if (i == l->len) continue;
        minind = imin(minind, i);
        if (l->chars[i] != '#') all = 0;
    }
    if (minind == INT_MAX) return;
    edit_begin(HK_BULK);
    for (int r = r0; r <= r1; r++) {
        Line *l = &D.buf.lines[r];
        int i = line_indent(l);
        if (i == l->len) continue;
        int delta;
        if (all) {
            int n = 1 + (i + 1 < l->len && l->chars[i + 1] == ' ');
            line_delete_n(l, i, n);
            delta = -n;
        } else {
            static const wint_t hs[2] = { '#', ' ' };
            line_insert_n(l, minind, hs, 2);
            delta = 2;
            i = minind;
        }
        if (D.row == r && D.col > i) D.col = imax(i, D.col + delta);
        if (D.sel && D.srow == r && D.scol > i) D.scol = imax(i, D.scol + delta);
    }
    doc_clamp();
    edit_end();
}

static void doc_duplicate(void) {
    if (sel_active()) {
        int sr, sc, er, ec, n;
        sel_bounds(&sr, &sc, &er, &ec);
        wint_t *w = buf_range_text(&D.buf, sr, sc, er, ec, &n);
        edit_begin(HK_BULK);
        int r = er, c = ec;
        buf_insert_text(&D.buf, &r, &c, w, n);
        sel_set(er, ec, r, c);
        free(w);
        edit_end();
        return;
    }
    edit_begin(HK_BULK);
    buf_insert_lines(&D.buf, D.row + 1, 1);
    line_copy(&D.buf.lines[D.row + 1], &D.buf.lines[D.row]);
    D.row++;
    edit_end();
}

static void doc_move_lines(int dir) {
    int r0, r1;
    sel_rows(&r0, &r1);
    if ((dir < 0 && r0 == 0) || (dir > 0 && r1 >= D.buf.count - 1)) return;
    edit_begin(HK_BULK);
    if (dir < 0) {
        Line moved = D.buf.lines[r0 - 1];
        memmove(&D.buf.lines[r0 - 1], &D.buf.lines[r0], sizeof(Line) * (size_t)(r1 - r0 + 1));
        D.buf.lines[r1] = moved;
    } else {
        Line moved = D.buf.lines[r1 + 1];
        memmove(&D.buf.lines[r0 + 1], &D.buf.lines[r0], sizeof(Line) * (size_t)(r1 - r0 + 1));
        D.buf.lines[r0] = moved;
    }
    D.row += dir;
    if (D.sel) D.srow += dir;
    edit_end();
}

/* Replace the whole document text (templates, wizard); undoable. */
static void doc_set_text(const char *utf8) {
    edit_begin(HK_BULK);
    buf_from_utf8(&D.buf, utf8, strlen(utf8), NULL);
    D.row = D.col = D.top = D.left = 0;
    sel_clear();
    undo_break = 1;
    edit_end();
}

/* ---- words & brackets ------------------------------------------------ */
static void word_bounds(int row, int col, int *a, int *b) {
    const Line *l = &D.buf.lines[row];
    int s = iclamp(col, 0, l->len), e = s;
    if (s < l->len && is_wordc(l->chars[s])) {
        while (s > 0 && is_wordc(l->chars[s - 1])) s--;
        while (e < l->len && is_wordc(l->chars[e])) e++;
    } else if (s > 0 && is_wordc(l->chars[s - 1])) {
        e = s;
        while (s > 0 && is_wordc(l->chars[s - 1])) s--;
    } else if (s < l->len) {
        e = s + 1;
    }
    *a = s;
    *b = e;
}

/* Matching bracket for the bracket at/before the caret; returns 1 if found. */
static int bracket_match(int *r1, int *c1, int *r2, int *c2) {
    static const char open[] = "([{", close[] = ")]}";
    const Line *l = &D.buf.lines[D.row];
    for (int k = 0; k < 2; k++) {
        int col = D.col - k;
        if (col < 0 || col >= l->len || l->chars[col] > 127) continue;
        const char *o = strchr(open, (int)l->chars[col]), *c = strchr(close, (int)l->chars[col]);
        if (!l->chars[col] || (!o && !c)) continue;
        int dir = o ? 1 : -1;
        wint_t me = l->chars[col], other = (wint_t)(o ? close[o - open] : open[c - close]);
        int depth = 0, r = D.row, i = col, budget = 20000;
        while (budget-- > 0) {
            const Line *ln = &D.buf.lines[r];
            if (i >= 0 && i < ln->len) {
                if (ln->chars[i] == me) depth++;
                else if (ln->chars[i] == other && --depth == 0) {
                    *r1 = D.row; *c1 = col; *r2 = r; *c2 = i;
                    return 1;
                }
            }
            i += dir;
            if (i < 0) { if (--r < 0) break; i = D.buf.lines[r].len - 1; }
            else if (i >= ln->len && dir > 0) { if (++r >= D.buf.count) break; i = 0; }
        }
    }
    return 0;
}

/* ================================================================== */
/* Minimal JSON reader (for vidterminal's --json / inspect / effects)  */
/* ================================================================== */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct JV {
    int t;
    double n;
    char *s;
    int len;          /* children */
    struct JV *v;
    char **k;
} JV;

static const char *jp;

static void j_ws(void) { while (*jp == ' ' || *jp == '\n' || *jp == '\r' || *jp == '\t') jp++; }

static char *j_string(void) {
    size_t cap = 32, n = 0;
    char *out = malloc(cap);
    jp++;   /* opening quote */
    while (*jp && *jp != '"') {
        if (n + 8 >= cap) { cap *= 2; out = realloc(out, cap); }
        if (*jp == '\\' && jp[1]) {
            jp++;
            char e = *jp++;
            switch (e) {
            case 'n': out[n++] = '\n'; break;
            case 't': out[n++] = '\t'; break;
            case 'r': out[n++] = '\r'; break;
            case 'b': out[n++] = '\b'; break;
            case 'f': out[n++] = '\f'; break;
            case 'u': {
                unsigned cp = (unsigned)strtoul((char[5]){ jp[0], jp[1], jp[2], jp[3], 0 }, NULL, 16);
                jp += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && jp[0] == '\\' && jp[1] == 'u') {
                    unsigned lo = (unsigned)strtoul((char[5]){ jp[2], jp[3], jp[4], jp[5], 0 }, NULL, 16);
                    if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); jp += 6; }
                }
                n += utf8_encode(cp, out + n);
                break;
            }
            default: out[n++] = e; break;
            }
            continue;
        }
        out[n++] = *jp++;
    }
    if (*jp == '"') jp++;
    out[n] = 0;
    return out;
}

static int j_parse(JV *o) {
    memset(o, 0, sizeof *o);
    j_ws();
    if (*jp == '{' || *jp == '[') {
        int obj = *jp == '{';
        char close = obj ? '}' : ']';
        o->t = obj ? J_OBJ : J_ARR;
        jp++;
        int cap = 0;
        for (;;) {
            j_ws();
            if (*jp == close) { jp++; return 1; }
            if (!*jp) return 0;
            if (o->len == cap) {
                cap = cap ? cap * 2 : 8;
                o->v = realloc(o->v, sizeof(JV) * (size_t)cap);
                if (obj) o->k = realloc(o->k, sizeof(char *) * (size_t)cap);
            }
            if (obj) {
                if (*jp != '"') return 0;
                o->k[o->len] = j_string();
                j_ws();
                if (*jp != ':') { free(o->k[o->len]); return 0; }
                jp++;
            }
            if (!j_parse(&o->v[o->len])) { if (obj) free(o->k[o->len]); return 0; }
            o->len++;
            j_ws();
            if (*jp == ',') jp++;
        }
    }
    if (*jp == '"') { o->t = J_STR; o->s = j_string(); return 1; }
    if (!strncmp(jp, "true", 4)) { o->t = J_BOOL; o->n = 1; jp += 4; return 1; }
    if (!strncmp(jp, "false", 5)) { o->t = J_BOOL; jp += 5; return 1; }
    if (!strncmp(jp, "null", 4)) { o->t = J_NULL; jp += 4; return 1; }
    char *end;
    o->n = strtod(jp, &end);
    if (end == jp) return 0;
    o->t = J_NUM;
    jp = end;
    return 1;
}

static void j_free(JV *o) {
    for (int i = 0; i < o->len; i++) {
        j_free(&o->v[i]);
        if (o->t == J_OBJ) free(o->k[i]);
    }
    free(o->v);
    free(o->k);
    free(o->s);
    memset(o, 0, sizeof *o);
}

/* Parse the first JSON value found in text. */
static int j_load(JV *o, const char *text) {
    const char *b = strchr(text, '{');
    if (!b) { memset(o, 0, sizeof *o); return 0; }
    jp = b;
    if (!j_parse(o)) { j_free(o); return 0; }
    return 1;
}

static JV *j_get(JV *o, const char *key) {
    if (!o || o->t != J_OBJ) return NULL;
    for (int i = 0; i < o->len; i++) if (!strcmp(o->k[i], key)) return &o->v[i];
    return NULL;
}
static double j_num(JV *o, const char *key, double def) {
    JV *v = j_get(o, key);
    return v && (v->t == J_NUM || v->t == J_BOOL) ? v->n : def;
}
static const char *j_str(JV *o, const char *key, const char *def) {
    JV *v = j_get(o, key);
    return v && v->t == J_STR ? v->s : def;
}

/* ================================================================== */
/* Background jobs (vidterminal subprocesses)                          */
/* ================================================================== */
enum { JOB_INSPECT, JOB_RENDER, JOB_CATALOG, JOB_TEMPLATE, JOB_GUIDE, JOB_DOCTOR, JOB_AI, JOB_AITEST, JOB_AIDETECT, JOB_COUNT };

typedef struct Job {
    pid_t pid;
    int fo, fe, active, eof_o, eof_e, ok;
    char *out, *err;
    size_t on, ocap, en, ecap, err_scan, out_scan;
    double t0;
    char tmp[PATH_MAX];
    char arg[PATH_MAX];
    long gen;
    void (*on_line)(struct Job *, char *line);       /* each stderr line */
    void (*on_out_line)(struct Job *, char *line);   /* each stdout line */
    void (*on_done)(struct Job *);
} Job;

static Job JOBS[JOB_COUNT];
static int g_redraw = 1;

static void buf_append(char **b, size_t *n, size_t *cap, const char *s, size_t k) {
    if (*n + k + 1 > *cap) {
        *cap = (*cap ? *cap : 1024);
        while (*n + k + 1 > *cap) *cap *= 2;
        *b = realloc(*b, *cap);
    }
    memcpy(*b + *n, s, k);
    *n += k;
    (*b)[*n] = 0;
}

static void job_reset(Job *j) {
    free(j->out);
    free(j->err);
    if (j->tmp[0]) unlink(j->tmp);
    void (*ol)(Job *, char *) = j->on_line;
    void (*oo)(Job *, char *) = j->on_out_line;
    void (*od)(Job *) = j->on_done;
    char arg[PATH_MAX];
    memcpy(arg, j->arg, sizeof arg);
    memset(j, 0, sizeof *j);
    j->on_line = ol;
    j->on_out_line = oo;
    j->on_done = od;
    memcpy(j->arg, arg, sizeof arg);
}

static int job_spawn(Job *j, char *const argv[], const char *cwd, const char *stdin_path) {
    int po[2], pe[2];
    if (pipe(po)) return 0;
    if (pipe(pe)) { close(po[0]); close(po[1]); return 0; }
    pid_t pid = fork();
    if (pid < 0) { close(po[0]); close(po[1]); close(pe[0]); close(pe[1]); return 0; }
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        if (cwd && *cwd && chdir(cwd) != 0) { /* keep the current directory */ }
        int in = open(stdin_path ? stdin_path : "/dev/null", O_RDONLY);
        if (in >= 0) { dup2(in, 0); close(in); }
        dup2(po[1], 1);
        dup2(pe[1], 2);
        close(po[0]); close(po[1]); close(pe[0]); close(pe[1]);
        setenv("PYTHONUNBUFFERED", "1", 1);
        setenv("PYTHONIOENCODING", "utf-8", 1);
        execvp(argv[0], argv);
        fprintf(stderr, "vidterm: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(po[1]);
    close(pe[1]);
    fcntl(po[0], F_SETFL, O_NONBLOCK);
    fcntl(pe[0], F_SETFL, O_NONBLOCK);
    fcntl(po[0], F_SETFD, FD_CLOEXEC);
    fcntl(pe[0], F_SETFD, FD_CLOEXEC);
    j->pid = pid;
    j->fo = po[0];
    j->fe = pe[0];
    j->active = 1;
    j->t0 = now_ms();
    return 1;
}

static void job_kill(Job *j) {
    if (!j->active) return;
    kill(-j->pid, SIGTERM);
    kill(j->pid, SIGTERM);
}

static void job_drain(Job *j, int fd, int is_err) {
    char tmp[4096];
    for (;;) {
        ssize_t r = read(fd, tmp, sizeof tmp);
        if (r > 0) {
            if (is_err) buf_append(&j->err, &j->en, &j->ecap, tmp, (size_t)r);
            else buf_append(&j->out, &j->on, &j->ocap, tmp, (size_t)r);
            continue;
        }
        if (r == 0) { if (is_err) j->eof_e = 1; else j->eof_o = 1; }
        break;
    }
    if (is_err && j->on_line && j->err) {
        char *nl;
        while ((nl = memchr(j->err + j->err_scan, '\n', j->en - j->err_scan)) != NULL) {
            *nl = 0;
            j->on_line(j, j->err + j->err_scan);
            *nl = '\n';
            j->err_scan = (size_t)(nl - j->err) + 1;
        }
    }
    if (!is_err && j->on_out_line && j->out) {
        char *nl;
        while ((nl = memchr(j->out + j->out_scan, '\n', j->on - j->out_scan)) != NULL) {
            char *end = nl > j->out + j->out_scan && nl[-1] == '\r' ? nl - 1 : nl;
            char sep = *end;
            *end = 0;
            j->on_out_line(j, j->out + j->out_scan);
            *end = sep;
            j->out_scan = (size_t)(nl - j->out) + 1;
        }
    }
}

static int jobs_running(void) {
    for (int i = 0; i < JOB_COUNT; i++) if (JOBS[i].active) return 1;
    return 0;
}

static void jobs_poll(void) {
    for (int i = 0; i < JOB_COUNT; i++) {
        Job *j = &JOBS[i];
        if (!j->active) continue;
        if (!j->eof_o) job_drain(j, j->fo, 0);
        if (!j->eof_e) job_drain(j, j->fe, 1);
        if (!j->eof_o || !j->eof_e) continue;
        int st;
        pid_t r = waitpid(j->pid, &st, WNOHANG);
        if (r == 0) continue;
        close(j->fo);
        close(j->fe);
        j->active = 0;
        j->ok = r == j->pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (!j->out) buf_append(&j->out, &j->on, &j->ocap, "", 0);
        if (!j->err) buf_append(&j->err, &j->en, &j->ecap, "", 0);
        if (j->on_done) j->on_done(j);
        g_redraw = 1;
    }
}

/* ================================================================== */
/* Vidterminal integration                                             */
/* ================================================================== */
static char VT[PATH_MAX], vt_dir[PATH_MAX];
static int vt_ok;

static int vt_find_command(const char *name, char out[PATH_MAX]) {
    for (const char *p = getenv("PATH"); p && *p;) {
        size_t n = strcspn(p, ":");
        if (n && n < PATH_MAX) {
            int len = snprintf(out, PATH_MAX, "%.*s/%s", (int)n, p, name);
            if (len > 0 && len < PATH_MAX && file_exists(out) && access(out, X_OK) == 0) return 1;
        }
        p = p[n] ? p + n + 1 : NULL;
    }
    return 0;
}

static void vt_init(const char *arg0) {
    char exe[PATH_MAX], path[PATH_MAX];
    int found = 0;
#ifdef __APPLE__
    uint32_t size = sizeof path;
    found = _NSGetExecutablePath(path, &size) == 0 && realpath(path, exe) != NULL;
#elif defined(__linux__)
    ssize_t len = readlink("/proc/self/exe", exe, sizeof exe);
    found = len > 0 && (size_t)len < sizeof exe;
    if (found) exe[len] = 0;
#endif
    if (!found) {
        if (!arg0 || !*arg0) return;
        if (!strchr(arg0, '/')) {
            if (!vt_find_command(arg0, path)) return;
            arg0 = path;
        }
        if (!realpath(arg0, exe)) return;
    }
    path_dir(exe, vt_dir, sizeof vt_dir);
}

static int vt_select(const char *path) {
    if (!file_exists(path)) return 0;
    path_abs(path, VT, sizeof VT);
    vt_ok = 1;
    return 1;
}

static void vt_locate(const char *dir) {
    static const char bundled[] = "dependencies/vidterminal/vidterminal.py";
    char path[PATH_MAX];
    vt_ok = 0;
    VT[0] = 0;
    if (vt_select(S.vt_path) || vt_select(getenv("VIDTERMINAL"))) return;
    if (*dir && strlen(dir) + sizeof bundled < sizeof path) {
        path_join(path, sizeof path, dir, bundled);
        if (vt_select(path)) return;
    }
    if (vt_find_command("vidterminal", path)) vt_select(path);
}

/* argv for `vidterminal <args...>`; args NULL-terminated. */
static int vt_argv(char **argv, int max, char *const *args) {
    int n = 0;
    size_t l = strlen(VT);
    if (l > 3 && !strcmp(VT + l - 3, ".py")) argv[n++] = "python3";
    argv[n++] = VT;
    for (int i = 0; args[i] && n < max - 1; i++) argv[n++] = args[i];
    argv[n] = NULL;
    return n;
}

static int vt_run(int kind, char *const *args, const char *cwd, const char *stdin_path) {
    Job *j = &JOBS[kind];
    if (!vt_ok || j->active) return 0;
    char *argv[32];
    vt_argv(argv, 32, args);
    job_reset(j);
    return job_spawn(j, argv, cwd, stdin_path);
}

/* ---- engine knowledge from `vidterminal inspect` ---------------------- */
typedef struct {
    int number, start, end, dur, trans, narr, titles, overlays, sounds;
    char title[160], bg[16];
} EScene;

static struct {
    int valid, fps, w, h, ew, eh, n, error_line, ran;
    double seconds;
    char caption[16], error[512];
    EScene sc[256];
    long gen;
} ENG;

/* ---- scenes parsed locally from the text (instant, engine-independent) */
typedef struct {
    int line;
    char title[160], transition[48];
    double dur;
    int has_dur, narr, has_color;
    uint32_t c0, c1;
} LScene;

static LScene LS[256];
static int LSn;
static long LSgen = -1;

/* Parse a timing token ("2.5s", "400ms", "3") into seconds. */
static int parse_time(const char *t, double *out) {
    char *end;
    double v = strtod(t, &end);
    if (end == t) return 0;
    if (!strcmp(end, "ms")) v /= 1000.0;
    else if (*end && strcmp(end, "s")) return 0;
    *out = v;
    return 1;
}

/* Split a .film line (UTF-8) into tokens; quotes group words. */
static int film_tokens(const char *s, char tok[][160], int max) {
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        size_t o = 0;
        if (*s == '"') {
            s++;
            while (*s && *s != '"') {
                if (*s == '\\' && s[1]) s++;
                if (o + 1 < 160) tok[n][o++] = *s;
                s++;
            }
            if (*s) s++;
        } else {
            while (*s && *s != ' ' && *s != '\t') { if (o + 1 < 160) tok[n][o++] = *s; s++; }
        }
        tok[n++][o] = 0;
    }
    return n;
}

static int parse_hex(const char *t, uint32_t *out) {
    if (t[0] != '#') return 0;
    size_t n = strlen(t + 1);
    for (size_t i = 1; i <= n; i++) if (!isxdigit((unsigned char)t[i])) return 0;
    unsigned v = (unsigned)strtoul(t + 1, NULL, 16);
    if (n == 3) v = ((v >> 8 & 0xF) * 0x11) << 16 | ((v >> 4 & 0xF) * 0x11) << 8 | (v & 0xF) * 0x11;
    else if (n != 6) return 0;
    *out = v;
    return 1;
}

static void scenes_parse(void) {
    if (LSgen == D.gen) return;
    LSgen = D.gen;
    LSn = 0;
    if (D.lang != LANG_FILM) return;
    char tok[8][160];
    for (int r = 0; r < D.buf.count && LSn < 256; r++) {
        const Line *l = &D.buf.lines[r];
        int i = line_indent(l);
        if (i >= l->len || l->chars[i] == '#') continue;
        char *s = wtext_to_utf8(l->chars + i, l->len - i);
        int n = film_tokens(s, tok, 8);
        free(s);
        if (!n) continue;
        if (!strcmp(tok[0], "scene")) {
            LScene *sc = &LS[LSn++];
            memset(sc, 0, sizeof *sc);
            sc->line = r;
            for (int k = 1; k < n; k++) {
                double t;
                if (!sc->has_dur && parse_time(tok[k], &t)) { sc->dur = t; sc->has_dur = 1; }
                else if (!sc->title[0]) scopy(sc->title, sizeof sc->title, tok[k]);
            }
            continue;
        }
        if (!LSn) continue;
        LScene *sc = &LS[LSn - 1];
        double t;
        if (!strcmp(tok[0], "duration") && n > 1 && parse_time(tok[1], &t)) { sc->dur = t; sc->has_dur = 1; }
        else if (!strcmp(tok[0], "bg") && n > 1 && parse_hex(tok[1], &sc->c0)) { sc->c1 = sc->c0; sc->has_color = 1; }
        else if (!strcmp(tok[0], "gradient") && n > 2 && parse_hex(tok[1], &sc->c0) && parse_hex(tok[2], &sc->c1))
            sc->has_color = 1;
        else if (!strcmp(tok[0], "say")) sc->narr = 1;
        else if (!strcmp(tok[0], "transition") && n > 1) snprintf(sc->transition, sizeof sc->transition, "%.47s", tok[1]);
    }
}

/* Index of the scene containing buffer row, -1 before the first scene. */
static int scene_at_row(int row) {
    int s = -1;
    for (int i = 0; i < LSn; i++) { if (LS[i].line <= row) s = i; else break; }
    return s;
}

/* Scene timing in seconds: engine values when they line up, else local.
 * Cached per text generation / engine result (callers loop over scenes). */
static double ST_START[256], ST_LEN[256];
static long st_gen = -1, st_eng = -1;
static long eng_seq;

static void scene_times(int i, double *start, double *len) {
    if (st_gen != LSgen || st_eng != eng_seq) {
        st_gen = LSgen;
        st_eng = eng_seq;
        int eng = ENG.valid && ENG.n == LSn && ENG.fps > 0;
        double t = 0;
        for (int k = 0; k < LSn; k++) {
            if (eng && ENG.sc[k].start >= 0) {
                ST_START[k] = ENG.sc[k].start / (double)ENG.fps;
                ST_LEN[k] = ENG.sc[k].dur > 0 ? ENG.sc[k].dur / (double)ENG.fps : 3.0;
            } else {
                ST_START[k] = t;
                ST_LEN[k] = LS[k].has_dur ? LS[k].dur : 3.0;
            }
            t = ST_START[k] + ST_LEN[k];
        }
    }
    *start = ST_START[i];
    *len = ST_LEN[i];
}

/* "file:LINE: message" -> line number (0 when absent) and message. */
static int parse_error_line(const char *err, char *msg, size_t n) {
    const char *p = err;
    while ((p = strchr(p, ':')) != NULL) {
        char *end;
        long ln = strtol(p + 1, &end, 10);
        if (end != p + 1 && *end == ':' && ln > 0) {
            const char *m = end + 1;
            while (*m == ' ') m++;
            scopy(msg, n, m);
            return (int)ln;
        }
        p++;
    }
    scopy(msg, n, err);
    return 0;
}

/* ---- effects catalogue (`vidterminal effects`) ------------------------ */
typedef struct { char kind[12], name[64], params[256], detail[256]; } Effect;
static Effect *FX;
static int FXn, fx_loading;

static void catalog_add_group(JV *group, const char *kind) {
    if (!group || group->t != J_OBJ) return;
    for (int i = 0; i < group->len; i++) {
        FX = realloc(FX, sizeof(Effect) * (size_t)(FXn + 1));
        Effect *e = &FX[FXn++];
        memset(e, 0, sizeof *e);
        scopy(e->kind, sizeof e->kind, kind);
        scopy(e->name, sizeof e->name, group->k[i]);
        JV *params = &group->v[i];
        size_t po = 0, dn = 0;
        for (int p = 0; p < params->len && params->t == J_OBJ; p++) {
            JV *rule = &params->v[p];
            JV *def = j_get(rule, "default");
            char val[64] = "";
            if (def && def->t == J_NUM) snprintf(val, sizeof val, "%g", def->n);
            else if (def && def->t == J_STR) scopy(val, sizeof val, def->s);
            else if (def && def->t == J_BOOL) scopy(val, sizeof val, def->n ? "true" : "false");
            else if (!strcmp(j_str(rule, "type", ""), "cube")) snprintf(val, sizeof val, "\"media/look.cube\"");
            if (val[0] && po < sizeof e->params - 1) {
                int w = snprintf(e->params + po, sizeof e->params - po, "%s%s=%s", po ? " " : "", params->k[p], val);
                if (w > 0) po = imin((int)(po + (size_t)w), (int)sizeof e->params - 1);
            }
            char rng[96];
            if (j_get(rule, "min")) snprintf(rng, sizeof rng, "%s %g..%g", params->k[p], j_num(rule, "min", 0), j_num(rule, "max", 0));
            else scopy(rng, sizeof rng, params->k[p]);
            if (dn < sizeof e->detail - 1) {
                int w = snprintf(e->detail + dn, sizeof e->detail - dn, "%s%s", dn ? " · " : "", rng);
                if (w > 0) dn = imin((int)(dn + (size_t)w), (int)sizeof e->detail - 1);
            }
        }
        if (!e->detail[0]) snprintf(e->detail, sizeof e->detail, "no parameters");
    }
}

static void on_catalog(Job *j) {
    fx_loading = 0;
    JV root;
    if (!j_load(&root, j->out)) return;
    free(FX);
    FX = NULL;
    FXn = 0;
    catalog_add_group(j_get(&root, "video"), "video");
    catalog_add_group(j_get(&root, "overlay"), "overlay");
    catalog_add_group(j_get(&root, "audio"), "audio");
    JV *tr = j_get(j_get(&root, "transitions"), "types");
    for (int i = 0; tr && tr->t == J_ARR && i < tr->len; i++) {
        if (tr->v[i].t != J_STR) continue;
        FX = realloc(FX, sizeof(Effect) * (size_t)(FXn + 1));
        Effect *e = &FX[FXn++];
        memset(e, 0, sizeof *e);
        snprintf(e->kind, sizeof e->kind, "transition");
        scopy(e->name, sizeof e->name, tr->v[i].s);
        snprintf(e->params, sizeof e->params, "400ms");
        snprintf(e->detail, sizeof e->detail, "blends this scene into the next");
    }
    j_free(&root);
}

static void catalog_request(void) {
    if (FXn || fx_loading || !vt_ok) return;
    char *args[] = { "effects", NULL };
    JOBS[JOB_CATALOG].on_done = on_catalog;
    JOBS[JOB_CATALOG].on_line = NULL;
    if (vt_run(JOB_CATALOG, args, NULL, NULL)) fx_loading = 1;
}

/* ---- media files around the storyboard -------------------------------- */
typedef struct { char rel[PATH_MAX]; long size; int type; } Media;
enum { MT_IMAGE, MT_VIDEO, MT_AUDIO, MT_SRT, MT_FONT, MT_LUT };
static Media *MEDIA;
static int MEDIAn;

static int media_type(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return -1;
    static const struct { const char *e; int t; } map[] = {
        { ".png", MT_IMAGE }, { ".jpg", MT_IMAGE }, { ".jpeg", MT_IMAGE }, { ".webp", MT_IMAGE },
        { ".gif", MT_IMAGE }, { ".bmp", MT_IMAGE }, { ".ppm", MT_IMAGE }, { ".tif", MT_IMAGE },
        { ".tiff", MT_IMAGE }, { ".mp4", MT_VIDEO }, { ".mov", MT_VIDEO }, { ".webm", MT_VIDEO },
        { ".mkv", MT_VIDEO }, { ".avi", MT_VIDEO }, { ".m4v", MT_VIDEO }, { ".wav", MT_AUDIO },
        { ".mp3", MT_AUDIO }, { ".ogg", MT_AUDIO }, { ".m4a", MT_AUDIO }, { ".aac", MT_AUDIO },
        { ".flac", MT_AUDIO }, { ".opus", MT_AUDIO }, { ".srt", MT_SRT }, { ".ttf", MT_FONT },
        { ".otf", MT_FONT }, { ".ttc", MT_FONT }, { ".cube", MT_LUT },
    };
    for (int i = 0; i < ARRAY_LEN(map); i++) if (!strcasecmp(ext, map[i].e)) return map[i].t;
    return -1;
}

static int media_cmp(const void *a, const void *b) {
    return strcmp(((const Media *)a)->rel, ((const Media *)b)->rel);
}

static void media_scan_dir(const char *root, const char *sub, int depth) {
    char dir[PATH_MAX * 2];
    if (sub[0]) path_join(dir, sizeof dir, root, sub);
    else scopy(dir, sizeof dir, root);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && MEDIAn < 400) {
        if (e->d_name[0] == '.') continue;
        char rel[PATH_MAX], full[PATH_MAX * 3];
        if (sub[0]) snprintf(rel, sizeof rel, "%.2000s/%.1000s", sub, e->d_name);
        else scopy(rel, sizeof rel, e->d_name);
        path_join(full, sizeof full, root, rel);
        struct stat st;
        if (stat(full, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0 && strcmp(e->d_name, "outputs") && strcmp(e->d_name, "node_modules") &&
                strcmp(e->d_name, "__pycache__"))
                media_scan_dir(root, rel, depth - 1);
            continue;
        }
        int t = media_type(e->d_name);
        if (t < 0) continue;
        MEDIA = realloc(MEDIA, sizeof(Media) * (size_t)(MEDIAn + 1));
        scopy(MEDIA[MEDIAn].rel, PATH_MAX, rel);
        MEDIA[MEDIAn].size = (long)st.st_size;
        MEDIA[MEDIAn].type = t;
        MEDIAn++;
    }
    closedir(d);
}

static void media_scan(void) {
    char dir[PATH_MAX];
    doc_dir(dir, sizeof dir);
    MEDIAn = 0;
    media_scan_dir(dir, "", 2);
    qsort(MEDIA, (size_t)MEDIAn, sizeof(Media), media_cmp);
}

/* ---- WAV preview: PCM16 / PCM8 / float32, any channel count ---------- */
static short *wav_samples;

static int wav_load(const char *path, long *frames, int *rate) {
    size_t len;
    unsigned char *d = (unsigned char *)read_file(path, &len);
    if (!d) return 0;
    if (len < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) { free(d); return 0; }
    int fmt = 0, ch = 0, bits = 0;
    *rate = 0;
    size_t p = 12;
    while (p + 8 <= len) {
        uint32_t sz = (uint32_t)d[p + 4] | (uint32_t)d[p + 5] << 8 | (uint32_t)d[p + 6] << 16 | (uint32_t)d[p + 7] << 24;
        const unsigned char *c = d + p + 8;
        if (!memcmp(d + p, "fmt ", 4) && sz >= 16 && p + 8 + 16 <= len) {
            fmt = c[0] | c[1] << 8;
            ch = c[2] | c[3] << 8;
            *rate = (int)((uint32_t)c[4] | (uint32_t)c[5] << 8 | (uint32_t)c[6] << 16 | (uint32_t)c[7] << 24);
            bits = c[14] | c[15] << 8;
            if (fmt == 0xFFFE && sz >= 26) fmt = c[24] | c[25] << 8;
        } else if (!memcmp(d + p, "data", 4) && ch > 0 && bits >= 8) {
            size_t avail = imin((int)sz, (int)(len - p - 8));
            int bps = bits / 8;
            long n = (long)(avail / (size_t)(bps * ch));
            if (n > (long)*rate * 60) n = (long)*rate * 60;    /* preview at most a minute */
            free(wav_samples);
            wav_samples = malloc(sizeof(short) * (size_t)(n + 1));
            for (long i = 0; i < n; i++) {
                double acc = 0;
                for (int k = 0; k < ch; k++) {
                    const unsigned char *s = c + ((size_t)i * (size_t)ch + (size_t)k) * (size_t)bps;
                    double v = 0;
                    if (fmt == 3 && bits == 32) { float f; memcpy(&f, s, 4); v = f; }
                    else if (bits == 8) v = (s[0] - 128) / 128.0;
                    else if (bits == 16) v = (short)(s[0] | s[1] << 8) / 32768.0;
                    else if (bits == 24) v = ((int)(s[0] << 8 | s[1] << 16 | s[2] << 24) >> 8) / 8388608.0;
                    else if (bits == 32) v = (int)((uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24) / 2147483648.0;
                    acc += v;
                }
                acc /= ch;
                if (acc > 1) acc = 1;
                if (acc < -1) acc = -1;
                wav_samples[i] = (short)(acc * 32767);
            }
            *frames = n;
            free(d);
            return n > 0 && *rate > 0;
        }
        p += 8 + sz + (sz & 1);
    }
    free(d);
    return 0;
}

/* ================================================================== */
/* Actions (shared by menus, palette, keys, soft labels)               */
/* ================================================================== */
enum {
    A_NONE,
    A_NEW, A_WIZARD, A_OPEN, A_RECENT, A_SAVE, A_SAVEAS, A_REVERT, A_QUIT,
    A_UNDO, A_REDO, A_CUT, A_COPY, A_PASTE, A_SELALL, A_MARK, A_DUP, A_CUTLINE, A_COMMENT,
    A_INDENT, A_OUTDENT, A_MOVEUP, A_MOVEDOWN, A_OVERWRITE,
    A_FIND, A_FINDNEXT, A_FINDPREV, A_REPLACE, A_GOTO, A_PALETTE, A_NEXTSCENE, A_PREVSCENE,
    A_GOTOSCENE, A_JUMPERR,
    A_LINENUM, A_WRAP, A_SYNTAX, A_WHITESPACE, A_SIDE, A_TIMELINE, A_STATUSBAR, A_THEME,
    A_SOUNDS, A_ANIMS, A_SETTINGS, A_REDRAW,
    A_INS_EFFECT, A_INS_MEDIA, A_INS_SCENE, A_INS_TEXT, A_INS_COLOR, A_TEMPLATES, A_TUTORIAL,
    A_CHECK, A_RENDER, A_QUICK, A_CANCEL, A_LOG, A_DOCTOR,
    A_HELP, A_GUIDE, A_KEYTEST, A_ABOUT,
    A_AGENT, A_AI_MODEL, A_AI_DETECT, A_AI_PROVIDERS, A_AI_CUSTOM, A_AI_TEST, A_AI_INSTR, A_AI_SYSTEM, A_AI_THINK, A_AGENT_DIAG, A_AI_CLEAR, A_AI_SEARCH,
    A_COUNT
};

typedef struct { int id; const char *label, *keys, *desc; } ActionInfo;

static const ActionInfo ACTIONS[] = {
    { A_NEW, "New", "Ctrl+N", "empty storyboard" },
    { A_WIZARD, "New storyboard wizard…", "", "canvas, scenes, colours and transitions" },
    { A_OPEN, "Open…", "Ctrl+O", "browse for a file" },
    { A_RECENT, "Open recent…", "", "recently edited files" },
    { A_SAVE, "Save", "Ctrl+S", "write the file" },
    { A_SAVEAS, "Save as…", "", "write under a new name" },
    { A_REVERT, "Revert", "", "reload the file from disk" },
    { A_QUIT, "Quit", "Ctrl+Q", "leave the editor" },
    { A_UNDO, "Undo", "Ctrl+Z", "" },
    { A_REDO, "Redo", "Ctrl+Y", "" },
    { A_CUT, "Cut", "Ctrl+X", "also copies to the system clipboard" },
    { A_COPY, "Copy", "Ctrl+C", "also copies to the system clipboard" },
    { A_PASTE, "Paste", "Ctrl+V", "" },
    { A_SELALL, "Select all", "Ctrl+A", "" },
    { A_MARK, "Selection mark", "Ctrl+Space", "arrows extend the selection" },
    { A_DUP, "Duplicate line", "Ctrl+D", "or the selection" },
    { A_CUTLINE, "Cut line", "Ctrl+K", "cuts whole lines" },
    { A_COMMENT, "Toggle comment", "Ctrl+/", "# comments" },
    { A_INDENT, "Indent", "Tab", "" },
    { A_OUTDENT, "Outdent", "Shift+Tab", "" },
    { A_MOVEUP, "Move line up", "", "" },
    { A_MOVEDOWN, "Move line down", "", "" },
    { A_OVERWRITE, "Overwrite mode", "Insert", "type over existing text" },
    { A_FIND, "Find…", "Ctrl+F", "incremental, all matches highlighted" },
    { A_FINDNEXT, "Find next", "F3", "" },
    { A_FINDPREV, "Find previous", "Ctrl+B", "" },
    { A_REPLACE, "Replace…", "Ctrl+R", "" },
    { A_GOTO, "Go to line…", "Ctrl+G", "" },
    { A_PALETTE, "Command palette…", "Ctrl+P", "every command, searchable" },
    { A_NEXTSCENE, "Next scene", "Ctrl+]", "" },
    { A_PREVSCENE, "Previous scene", "Ctrl+\\", "" },
    { A_GOTOSCENE, "Go to scene…", "Ctrl+T", "pick from the outline" },
    { A_JUMPERR, "Jump to problem", "F2", "check now and go to the error" },
    { A_LINENUM, "Line numbers", "", "" },
    { A_WRAP, "Word wrap", "Ctrl+W", "soft-wrap long lines" },
    { A_SYNTAX, "Syntax colours", "", "" },
    { A_WHITESPACE, "Show whitespace", "", "" },
    { A_SIDE, "Scenes panel", "F8", "outline and media" },
    { A_TIMELINE, "Timeline", "", "colour strip of the scenes" },
    { A_STATUSBAR, "Status bar", "", "status line and key hints" },
    { A_THEME, "Next theme", "", "Midnight, Daylight, Nebula, Ember" },
    { A_SOUNDS, "Sounds", "", "chimes for save, errors and renders" },
    { A_ANIMS, "Animations", "", "sliding popups and toasts" },
    { A_SETTINGS, "Settings…", "F12", "" },
    { A_REDRAW, "Redraw screen", "Ctrl+L", "" },
    { A_INS_EFFECT, "Effect or transition…", "F7", "the full catalogue" },
    { A_INS_MEDIA, "Media…", "F4", "images, video, audio, subtitles, fonts" },
    { A_INS_SCENE, "Scene", "Ctrl+E", "a new scene after this one" },
    { A_INS_TEXT, "Text title", "", "a text line in this scene" },
    { A_INS_COLOR, "Colour…", "", "palette of background colours" },
    { A_TEMPLATES, "Templates & tutorials…", "F6", "" },
    { A_TUTORIAL, "Tutorial", "", "guided lessons" },
    { A_CHECK, "Check storyboard", "", "validate with vidterminal" },
    { A_RENDER, "Render video…", "F5", "renders in the background" },
    { A_QUICK, "Quick video…", "", "one scene from a title" },
    { A_CANCEL, "Cancel render", "", "" },
    { A_LOG, "Render log", "F9", "" },
    { A_DOCTOR, "Doctor", "", "ffmpeg, fonts and speech status" },
    { A_HELP, "Keyboard & mouse", "F1", "" },
    { A_GUIDE, ".film language guide", "", "vidterminal guide" },
    { A_KEYTEST, "Key tester", "", "see what the terminal sends" },
    { A_ABOUT, "About", "", "" },
    { A_AGENT, "Agent panel", "F11", "chat with an AI that edits, checks and renders for you" },
    { A_AI_MODEL, "Model…", "Ctrl+T in panel", "opencode.json, custom and detected models" },
    { A_AI_DETECT, "Detect models…", "", "ask configured providers for their real /models list" },
    { A_AI_PROVIDERS, "Providers & API keys…", "", "keys, base URLs, detection and a connection test" },
    { A_AI_CUSTOM, "Custom provider…", "", "add another OpenAI-compatible endpoint" },
    { A_AI_TEST, "Test connection", "", "ask the model to reply OK" },
    { A_AI_INSTR, "Instructions…", "", "your own notes for the agent" },
    { A_AI_SYSTEM, "System prompt…", "", "open ~/.config/vidterm/system.prompt" },
    { A_AI_THINK, "Thinking mode…", "", "reasoning effort, where the selected model supports it" },
    { A_AGENT_DIAG, "Agent diagnosis", "", "provider, model, key, system prompt and live connection test" },
    { A_AI_CLEAR, "New conversation", "Ctrl+L in panel", "" },
    { A_AI_SEARCH, "Web search & fetch…", "", "search_web / fetch_url tools: provider, endpoint and key" },
};

static const ActionInfo *action_info(int id) {
    for (int i = 0; i < ARRAY_LEN(ACTIONS); i++) if (ACTIONS[i].id == id) return &ACTIONS[i];
    return NULL;
}

/* Toggle state (1/0), -1 when the action is not a toggle. */
static int action_state(int id) {
    switch (id) {
    case A_LINENUM: return S.line_numbers;
    case A_WRAP: return S.wrap;
    case A_SYNTAX: return S.syntax;
    case A_WHITESPACE: return S.whitespace;
    case A_SIDE: return S.side_panel;
    case A_TIMELINE: return S.timeline;
    case A_STATUSBAR: return S.status_bar;
    case A_SOUNDS: return S.sounds;
    case A_ANIMS: return S.animations;
    case A_OVERWRITE: return D.overwrite;
    case A_AGENT: return g_agent_w > 0;
    default: return -1;
    }
}

typedef struct { const char *title; int items[26]; } MenuDef;
static const MenuDef MENUS[] = {
    { "File", { A_NEW, A_WIZARD, A_OPEN, A_RECENT, 0, A_SAVE, A_SAVEAS, A_REVERT, 0, A_QUIT, -1 } },
    { "Edit", { A_UNDO, A_REDO, 0, A_CUT, A_COPY, A_PASTE, A_SELALL, A_MARK, 0, A_DUP, A_CUTLINE,
                A_COMMENT, A_INDENT, A_OUTDENT, A_MOVEUP, A_MOVEDOWN, 0, A_OVERWRITE, -1 } },
    { "Go", { A_FIND, A_FINDNEXT, A_FINDPREV, A_REPLACE, 0, A_GOTO, A_GOTOSCENE, A_NEXTSCENE,
              A_PREVSCENE, A_JUMPERR, 0, A_PALETTE, -1 } },
    { "View", { A_LINENUM, A_WRAP, A_SYNTAX, A_WHITESPACE, 0, A_SIDE, A_TIMELINE, A_STATUSBAR, 0,
                A_THEME, A_SOUNDS, A_ANIMS, 0, A_SETTINGS, A_REDRAW, -1 } },
    { "Insert", { A_INS_SCENE, A_INS_TEXT, A_INS_COLOR, 0, A_INS_EFFECT, A_INS_MEDIA, 0, A_TEMPLATES,
                  A_TUTORIAL, -1 } },
    { "Video", { A_CHECK, A_RENDER, A_QUICK, A_CANCEL, 0, A_LOG, A_DOCTOR, -1 } },
    { "AI", { A_AGENT, A_AI_MODEL, A_AI_DETECT, A_AI_PROVIDERS, A_AI_CUSTOM, A_AI_TEST, 0, A_AI_INSTR, A_AI_SYSTEM, A_AI_THINK, A_AGENT_DIAG, A_AI_CLEAR, A_AI_SEARCH, -1 } },
    { "Help", { A_HELP, A_GUIDE, A_TUTORIAL, A_KEYTEST, 0, A_ABOUT, -1 } },
};
#define NMENUS ARRAY_LEN(MENUS)

/* Soft label keys F1..F12 (labels are stored with slk_set). */
static const int FKEY_ACTION[13] = {
    0, A_HELP, A_JUMPERR, A_FINDNEXT, A_INS_MEDIA, A_RENDER, A_TEMPLATES, A_INS_EFFECT, A_SIDE,
    A_LOG, -2 /* menu */, A_AGENT, A_SETTINGS
};
static const char *FKEY_LABEL[13] = {
    "", "Help", "Check", "Next", "Media", "Render", "Templates", "Effects", "Scenes", "Log",
    "Menu", "Agent", "Settings"
};

/* ================================================================== */
/* UI state                                                            */
/* ================================================================== */
typedef struct {
    int ty0, th, gw, tx0, tw, sb_x;     /* text area */
    int side_x, side_w;                 /* scenes/media panel (0 = hidden) */
    int find_y, tl_y, status_y, hint_y; /* -1 when hidden */
    int bar_x[NMENUS + 1], bar_w[NMENUS + 1];
} Layout;

static Layout LY;
static WINDOW *w_side;
static int g_flash_r0 = -1, g_flash_r1 = -1; /* lines the agent just changed */
static double g_flash_t;
static int side_geom[4] = { -1, -1, -1, -1 };
static int g_focus = 1, g_quit, g_caret_vis = -1, g_shape = -1;
static double g_check_due;
static TUI_Animator AN_PULSE, AN_SPIN, AN_MARQUEE;

/* Mouse press-hold highlight: while a button is held over the editor, the
 * cell under the pointer is lightened until the button is released. */
static int g_hold = 0;
static int g_hold_y = -1, g_hold_x = -1;

/* Free scroll: set while the user scrolls with the wheel. While set, the
 * view is not forced to keep the caret on screen; any caret move clears it. */
static int g_manual_scroll = 0;

typedef struct { wint_t s[512]; int n, caret, scroll; } LineEdit;

static struct {
    int open, replace, focus, icase, cur, total;
    LineEdit find, repl;
} FB;

/* rendering progress (render / quick video) */
static struct {
    int active, steps, expected, cancelled;
    char stage[160], out[PATH_MAX], kind[16];
    char **log;
    int logn, logcap;
    double t0, last_secs;
} RD;

/* clickable regions on the base screen */
typedef struct { int y, x0, x1, action, arg; } Hit;
static Hit HITS[64];
static int NHITS;

static void hit_add(int y, int x0, int x1, int action, int arg) {
    if (NHITS < ARRAY_LEN(HITS) && x1 > x0) {
        HITS[NHITS].y = y; HITS[NHITS].x0 = x0; HITS[NHITS].x1 = x1;
        HITS[NHITS].action = action; HITS[NHITS].arg = arg;
        NHITS++;
    }
}

/* ---- line editor (find bar, picker filters, prompts) ----------------- */
static void le_get(const LineEdit *e, char *out, size_t n) {
    char *s = wtext_to_utf8(e->s, e->n);
    scopy(out, n, s);
    free(s);
}

static int is_wordw(wint_t c) { return is_wordc(c); }

/* Returns 1 when the key changed the text, 2 when it only moved the caret. */
static int le_key(LineEdit *e, int type, int key, wint_t ch) {
    if (type == 2) {   /* EV_CHAR */
        if (e->n >= ARRAY_LEN(e->s) - 1) return 0;
        memmove(e->s + e->caret + 1, e->s + e->caret, sizeof(wint_t) * (size_t)(e->n - e->caret));
        e->s[e->caret++] = ch;
        e->n++;
        return 1;
    }
    switch (key) {
    case KEY_LEFT: if (e->caret > 0) e->caret--; return 2;
    case KEY_RIGHT: if (e->caret < e->n) e->caret++; return 2;
    case KEY_HOME: case CTL('a'): e->caret = 0; return 2;
    case KEY_END: case CTL('e'): e->caret = e->n; return 2;
    case KEY_BACKSPACE:
        if (e->caret > 0) {
            memmove(e->s + e->caret - 1, e->s + e->caret, sizeof(wint_t) * (size_t)(e->n - e->caret));
            e->caret--;
            e->n--;
            return 1;
        }
        return 0;
    case KEY_DC:
        if (e->caret < e->n) {
            memmove(e->s + e->caret, e->s + e->caret + 1, sizeof(wint_t) * (size_t)(e->n - e->caret - 1));
            e->n--;
            return 1;
        }
        return 0;
    case CTL('u'): e->n = e->caret = 0; return 1;
    case CTL('w'): {
        int a = e->caret;
        while (a > 0 && e->s[a - 1] == ' ') a--;
        while (a > 0 && is_wordw(e->s[a - 1])) a--;
        if (a == e->caret && a > 0) a--;
        memmove(e->s + a, e->s + e->caret, sizeof(wint_t) * (size_t)(e->n - e->caret));
        e->n -= e->caret - a;
        e->caret = a;
        return 1;
    }
    default: return 0;
    }
}

/* Draw a line editor into w; returns the caret column (window-relative). */
static int le_draw(WINDOW *w, int y, int x, int width, LineEdit *e, uint32_t fg, uint32_t bg, const char *placeholder) {
    wattrset(w, A_NORMAL);
    wset_rgb(w, fg, bg);
    mvwhline(w, y, x, ' ', width);
    if (e->n == 0 && placeholder) {
        wattron(w, A_ITALIC);
        wset_fg_rgb(w, T->dim);
        mvwaddnstr(w, y, x, placeholder, -1);
        wattroff(w, A_ITALIC);
        wset_fg_rgb(w, fg);
    }
    int cx = 0;
    for (int i = 0; i < e->caret; i++) cx += cp_width(e->s[i]);
    if (cx - e->scroll >= width) e->scroll = cx - width + 1;
    if (cx < e->scroll) e->scroll = cx;
    wchar_t ws[520];
    int n = 0, col = 0, skip = e->scroll;
    for (int i = 0; i < e->n && n < 518; i++) {
        int cw = cp_width(e->s[i]);
        if (skip > 0) { skip -= cw; col += cw; continue; }
        if (col - e->scroll + cw > width) break;
        ws[n++] = (wchar_t)e->s[i];
        col += cw;
    }
    ws[n] = 0;
    mvwaddnwstr(w, y, x, ws, n);
    return x + cx - e->scroll;
}

/* ================================================================== */
/* Messages, toasts, sounds                                            */
/* ================================================================== */
enum { MSG_INFO, MSG_OK, MSG_WARN, MSG_ERR, MSG_BUSY };
static char g_msg[512];
static int g_msg_kind;
static double g_msg_t;

static void msg(int kind, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_msg, sizeof g_msg, fmt, ap);
    va_end(ap);
    g_msg_kind = kind;
    g_msg_t = now_ms();
    tui_animator_init(&AN_MARQUEE, 9000, true, false);
    g_redraw = 1;
}

static uint32_t kind_color(int kind) {
    switch (kind) {
    case MSG_OK: return T->green;
    case MSG_WARN: return T->yellow;
    case MSG_ERR: return T->red;
    case MSG_BUSY: return T->accent;
    default: return T->muted;
    }
}

static const char *kind_icon(int kind) {
    switch (kind) {
    case MSG_OK: return "✔";
    case MSG_WARN: return "▲";
    case MSG_ERR: return "✖";
    case MSG_BUSY: return "◌";
    default: return "●";
    }
}

/* Sound cues (opt-in). The ALSA mixer is started lazily on first use. */
enum { SFX_SAVE, SFX_ERROR, SFX_DONE, SFX_OPEN, SFX_CLICK };
static int sound_ready(void) {
    static int tried;
    if (!tried) { tried = 1; tui_sound_init(); }
    return tui_sound_active();
}

static void sfx(int kind) {
    if (!S.sounds || !sound_ready()) return;
    static const TUI_Note jingle[] = {
        { TUI_WAVE_TRIANGLE, 523.25f, 659.25f, 0, 0.22f, 0.5 },
        { TUI_WAVE_TRIANGLE, 659.25f, 783.99f, 0, 0.22f, 0.5 },
        { TUI_WAVE_TRIANGLE, 783.99f, 1046.5f, 0, 0.25f, 0.5 },
        { TUI_WAVE_SINE, 1046.5f, 1318.5f, 1567.98f, 0.20f, 1.5 },
    };
    static const TUI_Note chime[] = {
        { TUI_WAVE_SINE, 880.0f, 0, 0, 0.16f, 0.5 },
        { TUI_WAVE_SINE, 1318.5f, 0, 0, 0.14f, 1.0 },
    };
    switch (kind) {
    case SFX_SAVE: tui_song_play(chime, ARRAY_LEN(chime), 360, 0, 8); break;
    case SFX_DONE: if (!tui_song_active()) tui_song_play(jingle, ARRAY_LEN(jingle), 220, 0, 8); break;
    case SFX_ERROR: tui_tone_note(0, TUI_WAVE_SQUARE, 196.0f, 0.10f, 160); break;
    case SFX_OPEN: tui_tone_note(1, TUI_WAVE_SINE, 660.0f, 0.10f, 70); break;
    case SFX_CLICK: tui_tone_note(2, TUI_WAVE_TRIANGLE, 1200.0f, 0.06f, 25); break;
    }
}

static void bell(void) {
    if (S.visual_bell) flash();
    else beep();
    sfx(SFX_ERROR);
}

/* ================================================================== */
/* Popups: windows on the panel deck, animated with tweens             */
/* ================================================================== */
enum { ANIM_NONE, ANIM_DROP, ANIM_UNROLL, ANIM_RISE };

typedef struct Popup {
    WINDOW *win;
    PANEL *pan;
    int y, x, h, w;
    float dy, dx, fade;
    int reveal, caret_y, caret_x, modal, shadow, no_erase, is_toast;
    void (*draw)(struct Popup *);
    void (*resized)(struct Popup *);
    void *data;
    double t0, life;
    int kind;
    char text[400];
} Popup;

static int popup_tween(void *ud, float t, const float *v) {
    Popup *p = ud;
    (void)t;
    p->dy = v[0];
    p->fade = v[1] > 1 ? 1 : v[1];
    p->reveal = (int)lroundf(v[2]);
    g_redraw = 1;
    return 0;
}

static void popup_tween_done(void *ud) {
    Popup *p = ud;
    p->dy = 0;
    p->fade = 1;
    p->reveal = -1;
    g_redraw = 1;
}

static void popup_animate(Popup *p, int anim) {
    if (!S.animations || anim == ANIM_NONE) return;
    TUI_Tween tw;
    memset(&tw, 0, sizeof tw);
    tw.nchan = 3;
    tw.ud = p;
    tw.update = popup_tween;
    tw.done = popup_tween_done;
    if (anim == ANIM_DROP) {
        tw.duration_ms = 220;
        tw.ease = MOTION->drop;
        tw.from[0] = -2; tw.to[0] = 0;
        tw.from[1] = 0; tw.to[1] = 1;
        tw.from[2] = tw.to[2] = (float)p->h + 1;
    } else if (anim == ANIM_UNROLL) {
        tw.duration_ms = 170;
        tw.ease = MOTION->unroll;
        tw.from[1] = 0.4f; tw.to[1] = 1;
        tw.from[2] = 1; tw.to[2] = (float)p->h + 1;
    } else {
        tw.duration_ms = 200;
        tw.ease = MOTION->rise;
        tw.from[0] = 2; tw.to[0] = 0;
        tw.from[1] = 0; tw.to[1] = 1;
        tw.from[2] = tw.to[2] = (float)p->h + 1;
    }
    p->dy = tw.from[0];
    p->fade = tw.from[1];
    p->reveal = (int)tw.from[2];
    tui_tween_start(&tw);
}

static Popup *popup_new(int h, int w, int y, int x, int shadow, int anim, void (*draw)(Popup *), void *data) {
    Popup *p = calloc(1, sizeof *p);
    int sh = shadow ? 1 : 0;
    h = imax(1, imin(h, LINES - sh));
    w = imax(4, imin(w, COLS - 2 * sh));
    y = iclamp(y, 0, LINES - h - sh);
    x = iclamp(x, 0, COLS - w - 2 * sh);
    p->h = h; p->w = w; p->y = y; p->x = x;
    p->shadow = shadow;
    p->win = shadow ? newwin_overlay(h + sh, w + 2 * sh, y, x) : newwin(h, w, y, x);
    p->pan = new_panel(p->win);
    set_panel_userptr(p->pan, p);
    p->draw = draw;
    p->data = data;
    p->fade = 1;
    p->reveal = -1;
    p->caret_y = -1;
    p->modal = 1;
    p->t0 = now_ms();
    popup_animate(p, anim);
    g_redraw = 1;
    return p;
}

static Popup *popup_center(int h, int w, int anim, void (*draw)(Popup *), void *data) {
    h = imin(h, LINES - 2);
    w = imin(w, COLS - 4);
    return popup_new(h, w, (LINES - h) / 2, (COLS - w) / 2, 1, anim, draw, data);
}

static void popup_free(Popup *p) {
    if (!p) return;
    tui_tween_cancel(p);
    del_panel(p->pan);
    delwin(p->win);
    free(p);
    g_redraw = 1;
}

/* Keep a popup on screen after a resize (re-centring modal dialogs). */
static void popup_fit(Popup *p, int center) {
    int sh = p->shadow ? 1 : 0;
    int h = imax(1, imin(p->h, LINES - sh)), w = imax(4, imin(p->w, COLS - 2 * sh));
    if (h != p->h || w != p->w) {
        wresize(p->win, h + sh, w + 2 * sh);
        replace_panel(p->pan, p->win);
        p->h = h;
        p->w = w;
    }
    if (center) { p->y = (LINES - h) / 2; p->x = (COLS - w) / 2; }
    p->y = iclamp(p->y, 0, LINES - h - sh);
    p->x = iclamp(p->x, 0, COLS - w - 2 * sh);
    move_panel(p->pan, p->y, p->x);
    if (p->resized) p->resized(p);
}

/* Frame helpers for popup windows. */
static void wfill(WINDOW *w, int y, int x, int n, uint32_t bg) {
    wattrset(w, A_NORMAL);
    wset_rgb(w, bg, bg);
    if (n > 0) mvwhline(w, y, x, ' ', n);
}

static void wtext(WINDOW *w, int y, int x, const char *s, uint32_t fg, uint32_t bg, attr_t a) {
    wattrset(w, a);
    wset_rgb(w, fg, bg);
    mvwaddstr(w, y, x, s);
    wattrset(w, A_NORMAL);
}

static int wtext_fit(WINDOW *w, int y, int x, int maxw, const char *s, uint32_t fg, uint32_t bg, attr_t a) {
    char buf[1024];
    if (maxw <= 0) return 0;
    utf8_fit(buf, sizeof buf, s, maxw);
    wtext(w, y, x, buf, fg, bg, a);
    return utf8_cols(buf);
}

/* tui_effect_typewriter() blanks the part of the row it has not revealed yet;
 * on overlay popups blank cells are transparent, so paint them back. */
static void typewriter(WINDOW *w, int y, int x, const char *s, float p, uint32_t bg) {
    tui_effect_typewriter(w, y, x, s, p);
    int total = 0, shown_w = 0, k = 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t n = strlen(s);
    while (k < (int)n) { size_t adv; utf8_decode(u + k, n - (size_t)k, &adv); k += (int)adv; total++; }
    int show = iclamp((int)(p * (float)total + 0.5f), 0, total);
    k = 0;
    for (int i = 0; i < show; i++) { size_t adv; shown_w += cp_width(utf8_decode(u + k, n - (size_t)k, &adv)); k += (int)adv; }
    int maxx = getmaxx(w);
    int rest = imin(utf8_cols(s) - shown_w, maxx - x - shown_w);
    if (rest > 0) wfill(w, y, x + shown_w, rest, bg);
}

/* Panel chrome: filled box, rounded border, gradient title. */
static void popup_frame(Popup *p, const char *title, uint32_t border) {
    WINDOW *w = p->win;
    for (int y = 0; y < p->h; y++) wfill(w, y, 0, p->w, T->panel);
    WINDOW *box = derwin(w, p->h, p->w, 0, 0);
    if (box) {
        wattrset(box, A_NORMAL);
        wset_rgb(box, border, T->panel);
        box_rounded(box);
        delwin(box);
    }
    if (title && *title) {
        char t[256];
        snprintf(t, sizeof t, " %s ", title);
        wattrset(w, A_BOLD);
        wset_bg_rgb(w, T->panel);
        wmove(w, 0, 2);
        wgradstr(w, t, T->accent, T->accent2);
        wattrset(w, A_NORMAL);
    }
}

/* A double-line frame for confirmations. */
static void popup_frame_double(Popup *p, const char *title, uint32_t border) {
    WINDOW *w = p->win;
    for (int y = 0; y < p->h; y++) wfill(w, y, 0, p->w, T->panel);
    WINDOW *box = derwin(w, p->h, p->w, 0, 0);
    if (box) {
        wattrset(box, A_NORMAL);
        wset_rgb(box, border, T->panel);
        /* ncursespp draws its WACS_T_* ("thick") set with the ═║╔╗╚╝ glyphs */
        wborder_set(box, WACS_T_VLINE, WACS_T_VLINE, WACS_T_HLINE, WACS_T_HLINE,
                    WACS_T_ULCORNER, WACS_T_URCORNER, WACS_T_LLCORNER, WACS_T_LRCORNER);
        delwin(box);
    }
    if (title) {
        char t[256];
        snprintf(t, sizeof t, " %s ", title);
        wtext(w, 0, 2, t, border, T->panel, A_BOLD);
    }
}

static void popup_footer(Popup *p, const char *s) {
    char buf[512];
    utf8_fit(buf, sizeof buf, s, p->w - 4);
    wtext(p->win, p->h - 1, 2, buf, T->muted, T->panel, A_NORMAL);
}

static void popup_render(Popup *p) {
    WINDOW *w = p->win;
    tui_win_move(w, p->y + (int)lroundf(p->dy), p->x + (int)lroundf(p->dx));
    if (!p->no_erase) werase(w);
    p->caret_y = -1;
    if (p->draw) p->draw(p);
    if (p->shadow) {
        uint32_t sc = rgb_lerp(T->bg, T->shadow, 0.75f);
        for (int y = 1; y <= p->h; y++) wfill(w, y, p->w, 2, sc);
        wfill(w, p->h, 2, p->w, sc);
    }
    if (p->reveal >= 0 && p->reveal < p->h + 1)
        for (int y = imax(0, p->reveal); y <= p->h; y++) { wmove(w, y, 0); wclrtoeol(w); }
    if (p->fade < 1.0f) tui_effect_fade_win(w, p->fade < 0 ? 0 : p->fade, T->bg, TRUE);
}

/* ---- toasts: transparent overlays animated by keyframes ------------- */
#define MAX_TOASTS 4
static Popup *TOASTS[MAX_TOASTS];
static int NTOASTS;

static const TUI_Keyframe TOAST_KF[] = {
    { 0.00f, { 1.0f, 0.0f, 0, 0 } },   /* channel 0: slide offset (fraction of width) */
    { 0.07f, { 0.0f, 1.0f, 0, 0 } },   /* channel 1: opacity */
    { 0.86f, { 0.0f, 1.0f, 0, 0 } },
    { 1.00f, { 0.0f, 0.0f, 0, 0 } },
};

static void toast_draw(Popup *p) {
    WINDOW *w = p->win;
    float t = (float)((now_ms() - p->t0) / p->life);
    float off = tui_keyframe_sample(TOAST_KF, ARRAY_LEN(TOAST_KF), t, 0);
    float op = tui_keyframe_sample(TOAST_KF, ARRAY_LEN(TOAST_KF), t, 1);
    /* the motion style shapes the slide (tui_ease_map clamps its input) */
    off = 1.0f - tui_ease_map(MOTION->toast, 1.0f - off);
    if (!S.animations) { off = 0; op = 1; }
    p->dx = off * (float)(p->w + 2);
    uint32_t c = kind_color(p->kind);
    for (int y = 0; y < p->h; y++) wfill(w, y, 0, p->w, T->panel2);
    wfill(w, 0, 0, 1, c);
    wfill(w, 1, 0, 1, c);
    wtext(w, 0, 2, kind_icon(p->kind), c, T->panel2, A_BOLD);
    char line1[256], line2[256];
    const char *nl = strchr(p->text, '\n');
    if (nl) {
        snprintf(line1, sizeof line1, "%.*s", (int)(nl - p->text), p->text);
        scopy(line2, sizeof line2, nl + 1);
    } else {
        snprintf(line1, sizeof line1, "%.255s", p->text);
        line2[0] = 0;
    }
    wtext_fit(w, 0, 4, p->w - 5, line1, T->text, T->panel2, A_BOLD);
    wtext_fit(w, 1, 4, p->w - 5, line2, T->muted, T->panel2, A_NORMAL);
    if (op < 1.0f) tui_effect_fade_out(w, 1.0f - op, T->bg);
}

static void toast_layout(void) {
    int bottom = LINES;
    if (LY.status_y >= 0) bottom = LY.status_y;
    if (LY.tl_y >= 0) bottom = LY.tl_y;
    if (LY.find_y >= 0) bottom = LY.find_y;
    bottom--;
    for (int i = NTOASTS - 1; i >= 0; i--) {
        Popup *p = TOASTS[i];
        p->y = imax(1, bottom - p->h);
        p->x = imax(0, COLS - p->w - 2);
        bottom = p->y - 1;
        move_panel(p->pan, p->y, p->x);
    }
}

static void toast(int kind, const char *fmt, ...) {
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (NTOASTS == MAX_TOASTS) {
        popup_free(TOASTS[0]);
        memmove(TOASTS, TOASTS + 1, sizeof(Popup *) * (MAX_TOASTS - 1));
        NTOASTS--;
    }
    int w = 0;
    char *nl = strchr(text, '\n');
    if (nl) { *nl = 0; w = imax(utf8_cols(text), utf8_cols(nl + 1)); *nl = '\n'; }
    else w = utf8_cols(text);
    w = iclamp(w + 6, 24, imax(24, COLS / 2));
    Popup *p = popup_new(2, w, 1, COLS - w - 2, 0, ANIM_NONE, toast_draw, NULL);
    wset_transparent(p->win, TRUE);
    p->modal = 0;
    p->is_toast = 1;
    p->kind = kind;
    p->life = kind == MSG_ERR ? 6000 : 3800;
    scopy(p->text, sizeof p->text, text);
    TOASTS[NTOASTS++] = p;
    top_panel(p->pan);
    toast_layout();
}

static void toasts_tick(void) {
    double t = now_ms();
    for (int i = 0; i < NTOASTS; i++) {
        if (t - TOASTS[i]->t0 < TOASTS[i]->life) continue;
        popup_free(TOASTS[i]);
        memmove(TOASTS + i, TOASTS + i + 1, sizeof(Popup *) * (size_t)(NTOASTS - i - 1));
        NTOASTS--;
        i--;
        toast_layout();
    }
}

/* ---- the status-bar problem badge: a glowing panel at the bottom of the deck */
static Popup *BADGE;

static void badge_draw(Popup *p) {
    WINDOW *w = p->win;
    char s[64];
    snprintf(s, sizeof s, " ✖ line %d ", ENG.error_line);
    wfill(w, 0, 0, p->w, T->errline);
    wtext(w, 0, 0, s, contrast_on(T->errline), T->errline, A_BOLD);
    if (S.animations) tui_effect_glow_to_bg(w, tui_animator_progress(&AN_PULSE), T->red);
}

/* ================================================================== */
/* Layout                                                              */
/* ================================================================== */
static int find_bar_rows(void) { return FB.open ? (FB.replace ? 2 : 1) : 0; }

static void layout_compute(void) {
    int bottom = LINES;
    LY.hint_y = LY.status_y = LY.tl_y = LY.find_y = -1;
    if (S.status_bar && LINES >= 8) { LY.hint_y = --bottom; LY.status_y = --bottom; }
    scenes_parse();
    if (S.timeline && D.lang == LANG_FILM && LSn > 0 && LINES >= 12) LY.tl_y = --bottom;
    if (FB.open) { bottom -= find_bar_rows(); LY.find_y = bottom; }
    LY.ty0 = 1;
    LY.th = imax(1, bottom - LY.ty0);
    LY.side_w = 0;
    if (S.side_panel && D.lang == LANG_FILM && !g_agent_w) LY.side_w = COLS >= 120 ? 36 : COLS >= 96 ? 30 : 0;
    LY.side_x = COLS - LY.side_w;
    int digits = 1;
    for (int n = D.buf.count; n >= 10; n /= 10) digits++;
    LY.gw = S.line_numbers ? imax(3, digits) + 3 : 2;
    LY.tx0 = LY.gw;
    LY.sb_x = (LY.side_w ? LY.side_x - 1 : COLS - g_agent_w) - 1;
    LY.tw = imax(4, LY.sb_x - LY.tx0);
    vl_build(LY.tw);
    if (LY.side_w) {
        int g[4] = { LY.th, LY.side_w, LY.ty0, LY.side_x };
        if (!w_side || memcmp(g, side_geom, sizeof g)) {
            if (w_side) delwin(w_side);
            w_side = derwin(stdscr, LY.th, LY.side_w, LY.ty0, LY.side_x);
            memcpy(side_geom, g, sizeof g);
        }
    }
}

static void ensure_caret_visible(void) {
    if (g_manual_scroll) {
        /* free scroll: keep the view inside the buffer, but do not force
         * the caret into view; the collision clears g_manual_scroll */
        D.top = iclamp(D.top, 0, imax(0, VLn - LY.th));
        return;
    }
    int cv = vl_of(D.row, D.col);
    if (cv < D.top) D.top = cv;
    if (cv >= D.top + LY.th) D.top = cv - LY.th + 1;
    D.top = iclamp(D.top, 0, imax(0, VLn - 1));
    if (S.wrap) { D.left = 0; return; }
    int x = line_x(&D.buf.lines[D.row], D.col);
    if (x < D.left) D.left = imax(0, x - 8);
    if (x >= D.left + LY.tw) D.left = x - LY.tw + 8;
}

static void scroll_view(int dv) {
    D.top = iclamp(D.top + dv, 0, imax(0, VLn - LY.th));
    g_manual_scroll = 1;
    g_redraw = 1;
}

/* ================================================================== */
/* Find state helpers                                                  */
/* ================================================================== */
static int wc_eq(wint_t a, wint_t b, int icase) {
    if (a == b) return 1;
    if (!icase || a > 127 || b > 127) return 0;
    return tolower((int)a) == tolower((int)b);
}

/* Does the find term occur at (row, col)? */
static int find_at(const Line *l, int col) {
    if (!FB.find.n || col + FB.find.n > l->len) return 0;
    for (int i = 0; i < FB.find.n; i++)
        if (!wc_eq(l->chars[col + i], FB.find.s[i], FB.icase)) return 0;
    return 1;
}

static void find_count(void) {
    FB.total = FB.cur = 0;
    if (!FB.find.n) return;
    for (int r = 0; r < D.buf.count && FB.total < 99999; r++) {
        const Line *l = &D.buf.lines[r];
        for (int c = 0; c + FB.find.n <= l->len; c++) {
            if (!find_at(l, c)) continue;
            FB.total++;
            if (sel_active()) {
                int sr, sc, er, ec;
                sel_bounds(&sr, &sc, &er, &ec);
                if (sr == r && sc == c) FB.cur = FB.total;
            }
            c += FB.find.n - 1;
        }
    }
}

/* ================================================================== */
/* Base screen drawing                                                 */
/* ================================================================== */
static int g_menu_open = -1;     /* dropdown currently open (for the bar highlight) */
static int g_badge_x = -1;       /* where the status bar left room for the problem badge */
static int g_cy = -1, g_cx = -1; /* caret requested by the base screen */

static void sput(int y, int x, const char *s, uint32_t fg, uint32_t bg, attr_t a) {
    wtext(stdscr, y, x, s, fg, bg, a);
}

static int pos_from_screen(int y, int x, int *row, int *col);

static void draw_menubar(void) {
    wfill(stdscr, 0, 0, COLS, T->panel);
    wattrset(stdscr, A_BOLD);
    wset_bg_rgb(stdscr, T->panel);
    wmove(stdscr, 0, 1);
    wgradstr(stdscr, "▶ VidTerm", T->accent, T->accent2);
    wattrset(stdscr, A_NORMAL);
    int x = 12;
    for (int m = 0; m < NMENUS; m++) {
        int w = utf8_cols(MENUS[m].title) + 2;
        LY.bar_x[m] = x;
        LY.bar_w[m] = w;
        if (g_menu_open == m) {
            wfill(stdscr, 0, x, w, T->accent);
            sput(0, x + 1, MENUS[m].title, contrast_on(T->accent), T->accent, A_BOLD);
        } else {
            sput(0, x + 1, MENUS[m].title, T->text, T->panel, A_NORMAL);
        }
        x += w;
    }
    /* right side: engine state + file name */
    char right[PATH_MAX + 64];
    const char *dot = doc_dirty() ? " ●" : "";
    snprintf(right, sizeof right, "%s%s", doc_title(), dot);
    int rw = utf8_cols(right);
    int rx = COLS - rw - 1;
    if (rx > x + 12) {
        sput(0, rx, doc_title(), doc_dirty() ? T->text : T->muted, T->panel, doc_dirty() ? A_BOLD : A_NORMAL);
        if (doc_dirty()) sput(0, rx + utf8_cols(doc_title()), dot, T->accent2, T->panel, A_BOLD);
        /* engine indicator */
        const char *st = NULL;
        uint32_t sc = T->muted;
        if (!vt_ok) { st = "◌ no vidterminal"; sc = T->dim; }
        else if (D.lang == LANG_FILM) {
            if (JOBS[JOB_INSPECT].active || g_check_due) {
                st = "◌ checking";
                sc = rgb_lerp(T->muted, T->accent, tui_ease_oscillate((float)fmod(now_ms() / 900.0, 1.0)));
            }
            else if (ENG.error_line || ENG.error[0]) { st = "✖ problem"; sc = T->red; }
            else if (ENG.valid) { st = "✔ valid"; sc = T->green; }
        }
        if (st && rx - utf8_cols(st) - 3 > x) sput(0, rx - utf8_cols(st) - 3, st, sc, T->panel, A_NORMAL);
    }
}

static uint32_t sy_color(int sy) { return T->sy[sy]; }

static void draw_gutter_marker(int y, const wchar_t *glyph, uint32_t fg, uint32_t bg) {
    cchar_t cc;
    setcchar(&cc, glyph, A_BOLD, 0, NULL);
    wattrset(stdscr, A_NORMAL);
    wset_rgb(stdscr, fg, bg);
    mvwadd_wch(stdscr, y, 0, &cc);
}

static void draw_editor(void) {
    static unsigned char *st;
    static int stcap;
    static unsigned char *fm;
    int has_sel = sel_active();
    int sr = 0, sc = 0, er = 0, ec = 0;
    if (has_sel) sel_bounds(&sr, &sc, &er, &ec);
    int br1 = -1, bc1 = -1, br2 = -1, bc2 = -1;
    if (!has_sel) bracket_match(&br1, &bc1, &br2, &bc2);
    int cur_scene = scene_at_row(D.row);
    int hl_row = -1;

    /* the cell under an active mouse press-hold, lightened while held */
    int hold_r = -1, hold_c = -1;
    if (g_hold && g_hold_y >= LY.ty0 && g_hold_y < LY.ty0 + LY.th &&
        g_hold_x >= LY.tx0 && g_hold_x < LY.sb_x)
        pos_from_screen(g_hold_y, g_hold_x, &hold_r, &hold_c);

    for (int r = 0; r < LY.th; r++) {
        int v = D.top + r, y = LY.ty0 + r;
        wfill(stdscr, y, 0, LY.sb_x + 1, T->bg);
        if (v >= VLn) {
            sput(y, LY.gw - 2, "·", T->dim, T->bg, A_DIM);
            continue;
        }
        const VLine *vl = &VL[v];
        const Line *ln = &D.buf.lines[vl->row];
        int is_cur = vl->row == D.row;
        int is_err = ENG.error_line == vl->row + 1;
        uint32_t lbg = is_err ? T->errline : (is_cur && !has_sel && g_focus) ? T->curline : T->bg;
        if (vl->row >= g_flash_r0 && vl->row <= g_flash_r1) {
            float age = (float)((now_ms() - g_flash_t) / 1200.0);
            if (age < 1.0f) lbg = rgb_lerp(rgb_lerp(lbg, T->accent2, 0.35f), lbg, age);
        }
        wfill(stdscr, y, 0, LY.sb_x, lbg == T->curline ? T->bg : lbg);
        wfill(stdscr, y, LY.tx0, LY.tw, lbg);

        /* gutter */
        if (vl->c0 == 0) {
            if (is_err) draw_gutter_marker(y, L"✖", T->red, lbg);
            else if (D.lang == LANG_FILM && line_is_scene(ln))
                draw_gutter_marker(y, L"◆", scene_at_row(vl->row) == cur_scene ? T->sy[SY_SCENE] : T->dim, T->bg);
            if (S.line_numbers) {
                char num[16];
                snprintf(num, sizeof num, "%*d", LY.gw - 3, vl->row + 1);
                sput(y, 1, num, is_cur ? T->accent : T->gutter, lbg == T->curline ? T->bg : lbg, is_cur ? A_BOLD : A_NORMAL);
            }
        } else {
            sput(y, LY.gw - 2, "↪", T->dim, T->bg, A_NORMAL);
        }

        /* syntax per buffer line */
        if (hl_row != vl->row) {
            if (stcap < ln->len + 1) {
                stcap = ln->len + 64;
                st = realloc(st, (size_t)stcap);
                fm = realloc(fm, (size_t)stcap);
            }
            if (S.syntax) highlight_line(ln, st, D.lang);
            else memset(st, SY_PLAIN, (size_t)ln->len);
            memset(fm, 0, (size_t)ln->len + 1);
            if (FB.open && FB.find.n)
                for (int c = 0; c + FB.find.n <= ln->len; c++)
                    if (find_at(ln, c)) { memset(fm + c, 1, (size_t)FB.find.n); c += FB.find.n - 1; }
            hl_row = vl->row;
        }

        int base = line_x(ln, vl->c0);
        int x = base;
        uint32_t swatch = 0;
        int swatch_left = 0;
        for (int c = vl->c0; c < vl->c1; c++) {
            wint_t cp = ln->chars[c];
            int w = adv_w(cp, x);
            int sx = x - base - (S.wrap ? 0 : D.left);
            x += w;
            if (st[c] == SY_COLOR && cp == '#') {
                uint32_t col;
                int n = hex_color_at(ln->chars, c, ln->len, &col);
                if (n) { swatch = col; swatch_left = n; }
            }
            int in_swatch = swatch_left > 0;
            if (swatch_left > 0) swatch_left--;
            if (sx < 0) continue;
            if (sx + w > LY.tw) break;
            int sy = st[c];
            uint32_t fg = sy_color(sy), bg = lbg;
            attr_t a = A_NORMAL;
            if (sy == SY_COMMENT) a |= A_ITALIC;
            if (sy == SY_SCENE || sy == SY_PROJECT || sy == SY_HEADING) a |= A_BOLD;
            if (sy == SY_BAD) a |= A_UNDERLINE;
            if (in_swatch && S.syntax) { bg = swatch; fg = contrast_on(swatch); }
            if (fm[c]) { bg = T->match; fg = T->text; }
            if (has_sel && sel_contains(vl->row, c)) { bg = T->sel; if (sy == SY_PLAIN) fg = T->text; }
            if ((vl->row == br1 && c == bc1) || (vl->row == br2 && c == bc2)) { a |= A_BOLD | A_UNDERLINE; fg = T->accent; }
            if (vl->row == hold_r && c == hold_c) bg = rgb_lerp(bg, 0xFFFFFFu, 0.32f);
            wattrset(stdscr, a);
            wset_rgb(stdscr, fg, bg);
            wmove(stdscr, y, LY.tx0 + sx);
            if (cp == '\t') {
                if (S.whitespace) { wset_fg_rgb(stdscr, T->dim); waddstr(stdscr, "→"); w--; }
                for (int k = 0; k < w; k++) waddch(stdscr, ' ');
            } else if (cp == ' ' && S.whitespace) {
                wset_fg_rgb(stdscr, T->dim);
                waddstr(stdscr, "·");
            } else if (cp < 32 || cp == 127) {
                wset_fg_rgb(stdscr, T->red);
                waddch(stdscr, cp == 127 ? 0x2421 : 0x2400 + cp);
            } else {
                waddch(stdscr, (chtype)cp);
            }
        }
        wattrset(stdscr, A_NORMAL);
        /* a selected line break shows as one highlighted cell */
        if (has_sel && vl->c1 == ln->len && vl->row >= sr && vl->row < er) {
            int sx = x - base - (S.wrap ? 0 : D.left);
            if (sx >= 0 && sx < LY.tw) wfill(stdscr, y, LY.tx0 + sx, 1, T->sel);
        }
    }

    /* scrollbar with the error position marked */
    int h = LY.th;
    for (int i = 0; i < h; i++) wfill(stdscr, LY.ty0 + i, LY.sb_x, 1, T->bg);
    if (VLn > h) {
        int thumb = imax(1, h * h / VLn);
        int start = (int)((long)D.top * (h - thumb) / imax(1, VLn - h));
        for (int i = 0; i < h; i++) {
            int on = i >= start && i < start + thumb;
            sput(LY.ty0 + i, LY.sb_x, on ? "┃" : "│", on ? T->muted : T->border, T->bg, A_NORMAL);
        }
    }
    if (ENG.error_line > 0 && ENG.error_line <= D.buf.count && D.buf.count > 0) {
        int i = (int)((long)(ENG.error_line - 1) * (h - 1) / imax(1, D.buf.count - 1));
        sput(LY.ty0 + i, LY.sb_x, "■", T->red, T->bg, A_NORMAL);
    }

    /* caret */
    int cv = vl_of(D.row, D.col);
    int cy = LY.ty0 + cv - D.top;
    int cx = LY.tx0 + vl_relx(cv, D.col) - (S.wrap ? 0 : D.left);
    if (cy >= LY.ty0 && cy < LY.ty0 + LY.th && cx >= LY.tx0 && cx <= LY.tx0 + LY.tw) { g_cy = cy; g_cx = cx; }
}

static void fmt_time(double secs, char *out, size_t n) {
    int m = (int)(secs / 60);
    snprintf(out, n, "%d:%04.1f", m, secs - m * 60);
}

static void draw_side(void) {
    if (!LY.side_w || !w_side) return;
    WINDOW *w = w_side;
    int h = LY.th, wd = LY.side_w;
    for (int y = 0; y < h; y++) wfill(w, y, 0, wd, T->sidebar);
    for (int y = 0; y < h; y++) {
        wattrset(stdscr, A_NORMAL);
        wset_rgb(stdscr, T->border, T->sidebar);
        mvwvline_set(stdscr, LY.ty0 + y, LY.side_x - 1, WACS_VLINE, 1);
    }
    int y = 0;
    double total = 0;
    for (int i = 0; i < LSn; i++) { double s0, l; scene_times(i, &s0, &l); total = s0 + l; }
    if (ENG.valid && ENG.seconds > 0 && ENG.n == LSn) total = ENG.seconds;
    char head[96], tt[32];
    fmt_time(total, tt, sizeof tt);
    snprintf(head, sizeof head, "SCENES  %d · %s", LSn, tt);
    wtext(w, y, 1, "SCENES", T->accent, T->sidebar, A_BOLD);
    snprintf(head, sizeof head, "%d · %s", LSn, tt);
    wtext(w, y, wd - 1 - utf8_cols(head), head, T->muted, T->sidebar, A_NORMAL);
    y++;
    int media_rows = imax(1, imin(MEDIAn, 6)) + 2;
    if (h < 16) media_rows = 0;
    int list_h = h - 1 - media_rows - 2;
    int cur = scene_at_row(D.row);
    if (!LSn) {
        wtext_fit(w, y++, 1, wd - 2, "No scenes yet — Ctrl+E adds one", T->dim, T->sidebar, A_ITALIC);
    }
    int first = imax(0, imin(cur - list_h / 2, LSn - list_h));
    for (int i = first; i < LSn && y < 1 + list_h; i++) {
        double s0, l;
        scene_times(i, &s0, &l);
        int sel = i == cur;
        uint32_t bg = sel ? T->panel2 : T->sidebar;
        wfill(w, y, 0, wd, bg);
        if (LS[i].has_color) {
            wattrset(w, A_NORMAL);
            wset_rgb(w, LS[i].c0, rgb_lerp(LS[i].c0, LS[i].c1, 0.5f));
            mvwaddstr(w, y, 1, "▌");
            wset_rgb(w, LS[i].c1, bg);
            waddstr(w, "▌");
        } else {
            wtext(w, y, 1, "  ", T->dim, bg, A_NORMAL);
        }
        char num[16], tm[24];
        snprintf(num, sizeof num, "%2d", i + 1);
        fmt_time(s0, tm, sizeof tm);
        wtext(w, y, 4, num, sel ? T->accent : T->muted, bg, sel ? A_BOLD : A_NORMAL);
        wtext(w, y, 7, tm, T->dim, bg, A_NORMAL);
        int tx = 8 + (int)strlen(tm);
        const char *title = LS[i].title[0] ? LS[i].title : "(untitled)";
        wtext_fit(w, y, tx, wd - tx - 1, title, sel ? T->text : T->muted, bg, sel ? A_BOLD : (LS[i].title[0] ? A_NORMAL : A_ITALIC));
        hit_add(LY.ty0 + y, LY.side_x, COLS, A_GOTOSCENE, i);
        y++;
    }
    /* details of the current scene */
    if (cur >= 0 && y < 1 + list_h + 2) {
        char info[256];
        double s0, l;
        scene_times(cur, &s0, &l);
        const EScene *es = (ENG.valid && ENG.n == LSn) ? &ENG.sc[cur] : NULL;
        snprintf(info, sizeof info, "%.2fs%s%s%s%s", l, LS[cur].narr ? " · say" : "",
                 LS[cur].transition[0] ? " · → " : "", LS[cur].transition, es && es->overlays ? " · overlays" : "");
        y++;
        wtext_fit(w, y++, 2, wd - 3, info, T->muted, T->sidebar, A_NORMAL);
    }
    /* media */
    if (media_rows) {
        y = h - media_rows;
        wattrset(w, A_NORMAL);
        wset_rgb(w, T->border, T->sidebar);
        mvwhline_set(w, y++, 0, WACS_HLINE, wd);
        char mh[32];
        snprintf(mh, sizeof mh, "%d files · F4", MEDIAn);
        wtext(w, y, 1, "MEDIA", T->accent, T->sidebar, A_BOLD);
        wtext(w, y, wd - 1 - utf8_cols(mh), mh, T->muted, T->sidebar, A_NORMAL);
        y++;
        static const char *icons[] = { "▣", "▶", "♪", "≡", "Ꞙ", "◐" };
        if (!MEDIAn) wtext_fit(w, y, 1, wd - 2, "add images, video or audio here", T->dim, T->sidebar, A_ITALIC);
        for (int i = 0; i < MEDIAn && y < h; i++, y++) {
            wtext(w, y, 1, icons[MEDIA[i].type], T->accent2, T->sidebar, A_NORMAL);
            wtext_fit(w, y, 3, wd - 4, MEDIA[i].rel, T->muted, T->sidebar, A_NORMAL);
            hit_add(LY.ty0 + y, LY.side_x, COLS, A_INS_MEDIA, i);
        }
    }
}

static void draw_timeline(void) {
    if (LY.tl_y < 0) return;
    int y = LY.tl_y;
    wfill(stdscr, y, 0, COLS, T->panel);
    double total = 0;
    for (int i = 0; i < LSn; i++) { double s0, l; scene_times(i, &s0, &l); total = s0 + l; }
    if (total <= 0) return;
    char tt[32], label[48];
    fmt_time(total, tt, sizeof tt);
    snprintf(label, sizeof label, " ⏱ %s ", tt);
    sput(y, 0, label, T->muted, T->panel, A_NORMAL);
    int x0 = utf8_cols(label) + 1, width = COLS - g_agent_w - x0 - 1;
    if (width < 10) return;
    int cur = scene_at_row(D.row);
    for (int i = 0; i < LSn; i++) {
        double s0, l;
        scene_times(i, &s0, &l);
        int a = x0 + (int)(s0 / total * width), b = x0 + (int)((s0 + l) / total * width);
        if (b <= a) b = a + 1;
        if (b > x0 + width) b = x0 + width;
        uint32_t c0 = LS[i].has_color ? LS[i].c0 : (i % 2 ? T->panel2 : T->border);
        uint32_t c1 = LS[i].has_color ? LS[i].c1 : c0;
        for (int x = a; x < b; x++) {
            float t = b - a > 1 ? (float)(x - a) / (float)(b - a - 1) : 0;
            wfill(stdscr, y, x, 1, rgb_lerp(c0, c1, t));
        }
        char name[200];
        snprintf(name, sizeof name, "%d %s", i + 1, LS[i].title);
        uint32_t mid = rgb_lerp(c0, c1, 0.5f);
        if (b - a >= 3) {
            char fit[256];
            utf8_fit(fit, sizeof fit, name, b - a - 1);
            wattrset(stdscr, i == cur ? A_BOLD | A_UNDERLINE : A_NORMAL);
            wset_fg_rgb(stdscr, contrast_on(mid));
            for (int x = a + 1, k = 0; fit[k] && x < b;) {
                size_t adv;
                wint_t cp = utf8_decode((const unsigned char *)fit + k, strlen(fit + k), &adv);
                float t = b - a > 1 ? (float)(x - a) / (float)(b - a - 1) : 0;
                wset_bg_rgb(stdscr, rgb_lerp(c0, c1, t));
                mvwaddch(stdscr, y, x, cp);
                x += cp_width(cp);
                k += (int)adv;
            }
            wattrset(stdscr, A_NORMAL);
        }
        if (i == cur) {
            wattrset(stdscr, A_BOLD);
            wset_rgb(stdscr, T->accent, rgb_lerp(c0, c1, 0.0f));
            mvwaddstr(stdscr, y, a, "▎");
            wattrset(stdscr, A_NORMAL);
        }
        hit_add(y, a, b, A_GOTOSCENE, i);
    }
}

static void draw_findbar(void) {
    if (LY.find_y < 0) return;
    int y = LY.find_y;
    for (int r = 0; r < find_bar_rows(); r++) wfill(stdscr, y + r, 0, COLS, T->panel);
    sput(y, 1, "Find", FB.focus == 0 ? T->accent : T->muted, T->panel, A_BOLD);
    int fx = 10, fw = imax(10, imin(48, COLS - 46));
    int cx = le_draw(stdscr, y, fx, fw, &FB.find, T->text, T->bg, "type to search");
    if (FB.focus == 0) { g_cy = y; g_cx = cx; }
    char info[96];
    if (!FB.find.n) info[0] = 0;
    else if (!FB.total) snprintf(info, sizeof info, "no matches");
    else if (FB.cur) snprintf(info, sizeof info, "%d of %d", FB.cur, FB.total);
    else snprintf(info, sizeof info, "%d matches", FB.total);
    int ix = fx + fw + 2;
    sput(y, ix, info, FB.find.n && !FB.total ? T->red : T->muted, T->panel, A_NORMAL);
    ix += 14;
    sput(y, ix, FB.icase ? "[Aa] ignore case" : "[Aa] match case", T->muted, T->panel, A_NORMAL);
    hit_add(y, ix, ix + 16, A_NONE, 1001);
    if (FB.replace) {
        sput(y + 1, 1, "Replace", FB.focus == 1 ? T->accent : T->muted, T->panel, A_BOLD);
        int rx = le_draw(stdscr, y + 1, fx, fw, &FB.repl, T->text, T->bg, "replacement");
        if (FB.focus == 1) { g_cy = y + 1; g_cx = rx; }
        int bx = fx + fw + 2;
        sput(y + 1, bx, " Replace ", contrast_on(T->accent), T->accent, A_BOLD);
        hit_add(y + 1, bx, bx + 9, A_NONE, 1002);
        sput(y + 1, bx + 10, " All ", contrast_on(T->accent2), T->accent2, A_BOLD);
        hit_add(y + 1, bx + 10, bx + 15, A_NONE, 1003);
        sput(y + 1, bx + 17, "Enter replace · Ctrl+A all · Tab switch", T->dim, T->panel, A_NORMAL);
    } else {
        sput(y, imin(COLS - 30, ix + 18), "Enter next · ↑ previous · Esc", T->dim, T->panel, A_NORMAL);
    }
}

static void draw_status(void) {
    if (LY.status_y < 0) return;
    int y = LY.status_y;
    wfill(stdscr, y, 0, COLS, T->panel2);

    /* right-hand segments (clickable) */
    char seg[8][64];
    int act[8], n = 0;
    uint32_t col[8];
    if (sel_active()) {
        int sr, sc, er, ec;
        sel_bounds(&sr, &sc, &er, &ec);
        snprintf(seg[n], 64, "%d line%s selected", er - sr + 1, er > sr ? "s" : "");
        act[n] = A_NONE; col[n++] = T->accent;
    }
    snprintf(seg[n], 64, "Ln %d, Col %d", D.row + 1, line_x(&D.buf.lines[D.row], D.col) + 1);
    act[n] = A_GOTO; col[n++] = T->text;
    snprintf(seg[n], 64, "%s %d", S.spaces ? "Spaces" : "Tabs", S.tabw);
    act[n] = A_SETTINGS; col[n++] = T->muted;
    scopy(seg[n], 64, D.crlf ? "CRLF" : "LF");
    act[n] = A_NONE; col[n++] = T->muted;
    scopy(seg[n], 64, lang_name(D.lang));
    act[n] = A_NONE; col[n++] = T->muted;
    scopy(seg[n], 64, D.overwrite ? "OVR" : D.mark ? "MARK" : "INS");
    act[n] = A_OVERWRITE; col[n++] = D.overwrite || D.mark ? T->yellow : T->muted;
    int x = COLS - 1;
    for (int i = n - 1; i >= 0; i--) {
        int w = utf8_cols(seg[i]);
        x -= w;
        if (x < COLS / 3) break;
        sput(y, x, seg[i], col[i], T->panel2, A_NORMAL);
        hit_add(y, x, x + w, act[i], 0);
        x -= 3;
        sput(y, x + 1, "·", T->dim, T->panel2, A_NORMAL);
    }
    int room = x - 2;
    g_badge_x = -1;
    if (ENG.error_line > 0 && D.lang == LANG_FILM) {
        char b[64];
        snprintf(b, sizeof b, " ✖ line %d ", ENG.error_line);
        g_badge_x = x - utf8_cols(b) - 1;
        room = g_badge_x - 2;
    }

    /* left: render progress, else the latest message */
    if (RD.active) {
        float pct = RD.expected ? (float)RD.steps / (float)RD.expected : 0;
        if (pct > 0.97f) pct = 0.97f;
        static const char *spin[] = { "◐", "◓", "◑", "◒" };
        int si = (int)(tui_animator_progress(&AN_SPIN) * 4) % 4;
        sput(y, 1, spin[si], T->accent, T->panel2, A_BOLD);
        tui_set_terminal_background(T->panel2);
        int bw = imin(24, imax(8, room / 3));
        wprogressbar(stdscr, y, 3, bw, pct, NULL);
        char txt[256];
        snprintf(txt, sizeof txt, " %3d%%  %s · %.0fs", (int)(pct * 100), RD.stage[0] ? RD.stage : "starting",
                 (now_ms() - RD.t0) / 1000.0);
        wtext_fit(stdscr, y, 3 + bw, room - 3 - bw, txt, T->text, T->panel2, A_NORMAL);
        tui_set_terminal_background(T->bg);
    } else if (g_msg[0]) {
        char text[600];
        snprintf(text, sizeof text, "%s %s", kind_icon(g_msg_kind), g_msg);
        if (utf8_cols(text) <= room) {
            sput(y, 1, text, kind_color(g_msg_kind), T->panel2, A_NORMAL);
        } else if (room > 10) {
            /* long messages scroll through a sub-window with the marquee effect */
            WINDOW *mw = derwin(stdscr, 1, room, y, 1);
            if (mw) {
                wattrset(mw, A_NORMAL);
                wset_rgb(mw, kind_color(g_msg_kind), T->panel2);
                tui_effect_marquee(mw, 0, room, text, tui_animator_progress(&AN_MARQUEE));
                delwin(mw);
            }
        }
    }

    /* soft-label key hints */
    int hy = LY.hint_y;
    wfill(stdscr, hy, 0, COLS, T->panel);
    int hx = 0;
    for (int i = 1; i <= 12; i++) {
        const char *lab = slk_label(i);
        char key[8];
        snprintf(key, sizeof key, "F%d", i);
        int need = (int)strlen(key) + utf8_cols(lab) + 2;
        if (hx + need > COLS) break;
        sput(hy, hx, key, contrast_on(T->accent2), T->accent2, A_BOLD);
        sput(hy, hx + (int)strlen(key), " ", T->text, T->panel, A_NORMAL);
        int active = action_state(FKEY_ACTION[i]) == 1;
        sput(hy, hx + (int)strlen(key) + 1, lab, active ? T->accent : T->text, T->panel, A_NORMAL);
        hit_add(hy, hx, hx + need - 1, -100, i);
        hx += need;
    }
}

static void draw_base(void) {
    NHITS = 0;
    g_cy = g_cx = -1;
    werase(stdscr);
    draw_menubar();
    ensure_caret_visible();
    draw_editor();
    draw_side();
    draw_timeline();
    draw_findbar();
    draw_status();
    if (FB.open && FB.focus >= 0) { /* caret already placed in the find bar */ }
}

/* ================================================================== */
/* Frame composition, caret, resize, focus                             */
/* ================================================================== */
static void on_resize(void) {
    for (PANEL *pn = ground_panel(NULL); pn; pn = panel_above(pn)) {
        Popup *p = (Popup *)panel_userptr(pn);
        if (p && !p->is_toast && p != BADGE) popup_fit(p, p->modal);
    }
    toast_layout();
    clearok(curscr, TRUE);
    g_redraw = 1;
}

static int g_lines, g_cols;

/* Pick up a new terminal size (SIGWINCH) even when no key arrives; the
 * library may also have resized itself inside wgetch()/doupdate(). */
static int check_resize(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0 &&
        is_term_resized(ws.ws_row, ws.ws_col))
        resize_term(ws.ws_row, ws.ws_col);
    if (LINES == g_lines && COLS == g_cols) return 0;
    g_lines = LINES;
    g_cols = COLS;
    on_resize();
    return 1;
}

static void caret_shape(void) {
    int want = D.overwrite ? 2 : 6;
    if (want == g_shape) return;
    g_shape = want;
    putp(want == 2 ? "\x1b[2 q" : "\x1b[6 q");
}

static void place_caret(int y, int x) {
    if (y >= 0 && y < LINES && x >= 0 && x < COLS) {
        mvcur(-1, -1, y, x);
        if (g_caret_vis != 1) { curs_set(1); g_caret_vis = 1; }
    } else if (g_caret_vis != 0) {
        curs_set(0);
        g_caret_vis = 0;
    }
}

static void update_badge(void) {
    int show = ENG.error_line > 0 && LY.status_y >= 0 && D.lang == LANG_FILM && g_badge_x > 0;
    if (show && !BADGE) {
        BADGE = popup_new(1, 14, LY.status_y, COLS - 30, 0, ANIM_NONE, badge_draw, NULL);
        BADGE->modal = 0;
        bottom_panel(BADGE->pan);
    }
    if (!BADGE) return;
    if (!show) { if (!panel_hidden(BADGE->pan)) hide_panel(BADGE->pan); return; }
    char s[64];
    snprintf(s, sizeof s, " ✖ line %d ", ENG.error_line);
    BADGE->w = utf8_cols(s);
    if (getmaxx(BADGE->win) != BADGE->w) {
        wresize(BADGE->win, 1, BADGE->w);
        replace_panel(BADGE->pan, BADGE->win);
    }
    BADGE->y = LY.status_y;
    BADGE->x = g_badge_x;
    if (panel_hidden(BADGE->pan)) { show_panel(BADGE->pan); bottom_panel(BADGE->pan); }
    move_panel(BADGE->pan, BADGE->y, BADGE->x);
}

static void render_frame(void) {
    check_resize();
    layout_compute();
    draw_base();
    update_badge();
    toast_layout();
    if (!g_focus) tui_effect_fade_out(stdscr, 0.30f, T->bg);
    for (PANEL *pn = ground_panel(NULL); pn; pn = panel_above(pn)) {
        Popup *p = (Popup *)panel_userptr(pn);
        if (p) popup_render(p);
    }
    /* the topmost modal popup owns the caret; scan the deck from the ceiling down */
    int cy = g_cy, cx = g_cx;
    for (PANEL *pn = ceiling_panel(NULL); pn; pn = panel_below(pn)) {
        Popup *p = (Popup *)panel_userptr(pn);
        if (!p || (!p->modal && p->caret_y < 0)) continue;
        cy = -1;
        if (p->caret_y >= 0) {
            int by, bx;
            getbegyx(panel_window(pn), by, bx);
            cy = by + p->caret_y;
            cx = bx + p->caret_x;
        }
        break;
    }
    update_panels();
    doupdate();
    caret_shape();
    place_caret(cy, cx);
}

static double g_anim_until, g_last_frame;

/* Keep drawing frames for a while (typewriter reveals are not tweens). */
static void animate_for(double ms) { if (S.animations) g_anim_until = fmax(g_anim_until, now_ms() + ms); }

/* Milliseconds between frames while something moves; 0 = idle. */
static int frame_interval(void) {
    if (tui_tween_active() || NTOASTS > 0 || now_ms() < g_anim_until) return 16;
    if (RD.active || g_agent_busy || (BADGE && !panel_hidden(BADGE->pan) && S.animations) ||
        (g_msg[0] && LY.status_y >= 0 && utf8_cols(g_msg) + 2 > COLS / 2))
        return 80;
    return 0;
}

/* ================================================================== */
/* Live validation with `vidterminal inspect`                          */
/* ================================================================== */
static void on_inspect(Job *j) {
    if (j->tmp[0]) { unlink(j->tmp); j->tmp[0] = 0; }
    ENG.ran = 1;
    eng_seq++;
    JV root;
    if (!j_load(&root, j->out)) {
        ENG.valid = 0;
        ENG.error_line = 0;
        const char *e = j->err && j->err[0] ? j->err : "vidterminal produced no output";
        const char *last = e;
        for (const char *p = e; *p; p++) if (*p == '\n' && p[1]) last = p + 1;
        snprintf(ENG.error, sizeof ENG.error, "%.*s", (int)strcspn(last, "\n"), last);
        return;
    }
    if (j_num(&root, "ok", 0)) {
        ENG.valid = 1;
        ENG.error_line = 0;
        ENG.error[0] = 0;
        ENG.fps = (int)j_num(&root, "fps", 30);
        ENG.seconds = j_num(&root, "duration_seconds", 0);
        JV *cv = j_get(&root, "canvas"), *ex = j_get(&root, "export_size");
        if (cv && cv->t == J_ARR && cv->len == 2) { ENG.w = (int)cv->v[0].n; ENG.h = (int)cv->v[1].n; }
        if (ex && ex->t == J_ARR && ex->len == 2) { ENG.ew = (int)ex->v[0].n; ENG.eh = (int)ex->v[1].n; }
        scopy(ENG.caption, sizeof ENG.caption, j_str(&root, "caption_mode", ""));
        JV *sc = j_get(&root, "scenes");
        ENG.n = 0;
        for (int i = 0; sc && sc->t == J_ARR && i < sc->len && i < 256; i++) {
            JV *s = &sc->v[i];
            EScene *e = &ENG.sc[ENG.n++];
            memset(e, 0, sizeof *e);
            e->number = (int)j_num(s, "scene", i + 1);
            JV *sf = j_get(s, "start_frame");
            e->start = sf && sf->t == J_NUM ? (int)sf->n : -1;
            e->end = (int)j_num(s, "end_frame", -1);
            e->dur = (int)j_num(s, "duration_frames", 0);
            e->trans = (int)j_num(s, "transition_out_frames", 0);
            e->narr = (int)j_num(s, "has_narration", 0);
            e->titles = (int)j_num(s, "titles", 0);
            e->overlays = (int)j_num(s, "overlays", 0);
            e->sounds = (int)j_num(s, "sounds", 0);
            scopy(e->title, sizeof e->title, j_str(s, "title", ""));
            scopy(e->bg, sizeof e->bg, j_str(s, "background", ""));
        }
        if (g_msg_kind == MSG_ERR && !RD.active) g_msg[0] = 0;
    } else {
        ENG.valid = 0;
        char m[512];
        ENG.error_line = parse_error_line(j_str(&root, "error", "invalid storyboard"), m, sizeof m);
        scopy(ENG.error, sizeof ENG.error, m);
        if (ENG.error_line > D.buf.count) ENG.error_line = 0;
        if (!RD.active) {
            if (ENG.error_line) msg(MSG_ERR, "Line %d: %s · F2 jumps there", ENG.error_line, m);
            else msg(MSG_ERR, "%s", m);
        }
    }
    j_free(&root);
    if (ENG.gen != D.gen && D.lang == LANG_FILM && S.live_check) g_check_due = now_ms() + 200;
}

static void live_check_start(void) {
    if (!vt_ok || D.lang != LANG_FILM) return;
    Job *j = &JOBS[JOB_INSPECT];
    if (j->active) { g_check_due = now_ms() + 150; return; }
    char tmpl[] = "/tmp/vidterm-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return;
    size_t len;
    char *text = buf_to_utf8(&D.buf, 0, &len);
    ssize_t wr = write(fd, text, len);
    (void)wr;
    close(fd);
    free(text);
    char dir[PATH_MAX];
    doc_dir(dir, sizeof dir);
    char *args[] = { "inspect", "--format", "film", "-", NULL };
    j->on_done = on_inspect;
    j->on_line = NULL;
    if (vt_run(JOB_INSPECT, args, dir, tmpl)) {
        scopy(j->tmp, sizeof j->tmp, tmpl);
        ENG.gen = D.gen;
    } else {
        unlink(tmpl);
    }
}

static void doc_changed(void) {
    if (S.live_check && D.lang == LANG_FILM) g_check_due = now_ms() + 450;
    if (FB.open) find_count();
    g_redraw = 1;
}

/* ================================================================== */
/* Events                                                              */
/* ================================================================== */
enum { EV_KEY = 1, EV_CHAR = 2, EV_MOUSE = 3 };
typedef struct { int type, key, clicks; wint_t ch; MEVENT m; } Ev;

static double g_press_t;
static int g_press_y = -1, g_press_x = -1, g_clicks;

static int known_key(int c) {
    if (c >= KEY_F(1) && c <= KEY_F(12)) return 1;
    switch (c) {
    case KEY_UP: case KEY_DOWN: case KEY_LEFT: case KEY_RIGHT: case KEY_HOME: case KEY_END:
    case KEY_PPAGE: case KEY_NPAGE: case KEY_IC: case KEY_DC: case KEY_BTAB: case KEY_ENTER:
    case KEY_BACKSPACE: case KEY_MOUSE: case KEY_RESIZE: case KEY_FOCUS_IN: case KEY_FOCUS_OUT:
        return 1;
    }
    return 0;
}

static void on_focus(int in);
static void timers_tick(void);

/* Wait for the next input event, keeping jobs, animations and the screen alive. */
static void next_event(Ev *ev) {
    for (;;) {
        if (check_resize()) g_redraw = 1;
        jobs_poll();
        timers_tick();
        tui_anim_step();
        int iv = frame_interval();
        double t = now_ms();
        if (g_redraw || (iv && t - g_last_frame >= iv)) { g_redraw = 0; g_last_frame = t; render_frame(); }
        int timeout = iv ? iv : (jobs_running() || g_check_due) ? 60 : 500;
        if (!tui_wait_anim_or_input(timeout)) continue;
        wint_t c;
        if (wget_wch(stdscr, &c) == ERR) continue;
        int ci = (int)c;
        memset(ev, 0, sizeof *ev);
        if (ci == KEY_RESIZE) { check_resize(); g_redraw = 1; continue; }   /* handled above too */
        if (ci == KEY_FOCUS_IN || ci == KEY_FOCUS_OUT) { on_focus(ci == KEY_FOCUS_IN); g_redraw = 1; continue; }
        g_redraw = 1;
        if (ci == KEY_MOUSE) {
            if (getmouse(&ev->m) != OK) continue;
            /* SGR reports are 1-based; normalise and hand the fixed event back
             * to ncursespp so the menu library sees the same coordinates. */
            ev->m.x = imax(0, ev->m.x - 1);
            ev->m.y = imax(0, ev->m.y - 1);
            if (ev->m.bstate & BUTTON1_PRESSED) {
                double t = now_ms();
                if (t - g_press_t < 450 && ev->m.y == g_press_y && abs(ev->m.x - g_press_x) <= 1)
                    g_clicks = g_clicks >= 3 ? 1 : g_clicks + 1;
                else
                    g_clicks = 1;
                g_press_t = t;
                g_press_y = ev->m.y;
                g_press_x = ev->m.x;
                if (g_clicks == 2) ev->m.bstate |= BUTTON1_DOUBLE_CLICKED;
                if (g_clicks == 3) ev->m.bstate |= BUTTON1_TRIPLE_CLICKED;
            }
            ungetmouse(&ev->m);
            ev->type = EV_MOUSE;
            ev->clicks = (ev->m.bstate & BUTTON1_PRESSED) ? g_clicks : 0;
            return;
        }
        if (known_key(ci) || ci < 32 || ci == 127) {
            ev->type = EV_KEY;
            ev->key = ci == 127 ? KEY_BACKSPACE : ci;
        } else {
            ev->type = EV_CHAR;
            ev->ch = c;
        }
        return;
    }
}

/* Is more input already waiting (a paste in progress)? */
static int input_pending(void) { return tui_wait_anim_or_input(0); }

/* ================================================================== */
/* Menu-library helpers                                                */
/* ================================================================== */
static void menu_style(MENU *m) {
    set_menu_fore(m, COLOR_PAIR(PAIR[PR_MENU_SEL]) | A_BOLD);
    set_menu_back(m, COLOR_PAIR(PAIR[PR_MENU]));
    set_menu_grey(m, COLOR_PAIR(PAIR[PR_MENU_GREY]));
    set_menu_pad(m, ' ');
}

static int item_selectable(ITEM *it) { return it && (item_opts(it) & O_SELECTABLE); }

/* Move with a menu request, skipping separators / headers. */
static void menu_step(MENU *m, int req) {
    int n = item_count(m);
    for (int guard = 0; guard < n + 1; guard++) {
        if (menu_driver(m, req) != E_OK) {
            /* at an edge of a non-cyclic menu: back off to a selectable item */
            int back = req == REQ_DOWN_ITEM || req == REQ_SCR_DLINE || req == REQ_SCR_DPAGE ? REQ_UP_ITEM : REQ_DOWN_ITEM;
            while (!item_selectable(current_item(m)) && menu_driver(m, back) == E_OK) {}
            return;
        }
        if (item_selectable(current_item(m))) return;
        if (req == REQ_FIRST_ITEM) req = REQ_DOWN_ITEM;
        if (req == REQ_LAST_ITEM) req = REQ_UP_ITEM;
        if (req == REQ_SCR_DPAGE || req == REQ_SCR_DLINE) req = REQ_DOWN_ITEM;
        if (req == REQ_SCR_UPAGE || req == REQ_SCR_ULINE) req = REQ_UP_ITEM;
    }
}

/* Underline the type-ahead pattern on the current item (menu_pattern). */
static void menu_show_pattern(MENU *m, WINDOW *sub, int marklen) {
    char *pat = menu_pattern(m);
    ITEM *it = current_item(m);
    if (!pat || !*pat || !it) return;
    int row = item_index(it) - top_row(m);
    mvwchgat(sub, row, marklen, (int)strlen(pat), A_BOLD | A_UNDERLINE, PAIR[PR_MENU_MATCH], NULL);
}

/* ================================================================== */
/* Dropdown menus (menu bar)                                           */
/* ================================================================== */
typedef struct {
    MENU *menu;
    ITEM *items[32];
    char names[32][64], descs[32][48];
    int ids[32], n;
    WINDOW *sub;
} Drop;

/* Re-post a menu so it repaints, keeping its whole sub-window opaque
 * (unpost_menu() erases it, and erased cells are transparent on overlays). */
static void menu_repaint(MENU *m, WINDOW *sub) {
    unpost_menu(m);
    int h, w;
    getmaxyx(sub, h, w);
    for (int y = 0; y < h; y++) wfill(sub, y, 0, w, T->panel);
    wset_pair(sub, PAIR[PR_MENU]);   /* the menu library styles items with colour pairs */
    post_menu(m);
}

static void dropdown_draw(Popup *p) {
    Drop *d = p->data;
    popup_frame(p, NULL, T->border);
    menu_repaint(d->menu, d->sub);
    menu_show_pattern(d->menu, d->sub, 2);
    truecolorize(p->win);
}

static void drop_build(Drop *d, int m) {
    memset(d, 0, sizeof *d);
    int maxw = 8;
    for (int i = 0; MENUS[m].items[i] >= 0; i++)
        if (MENUS[m].items[i]) maxw = imax(maxw, utf8_cols(action_info(MENUS[m].items[i])->label));
    for (int i = 0; MENUS[m].items[i] >= 0 && d->n < 31; i++) {
        int id = MENUS[m].items[i];
        d->ids[d->n] = id;
        if (!id) {
            d->names[d->n][0] = 0;
            for (int k = 0; k < maxw && k < 20; k++) strcat(d->names[d->n], "─");
            d->descs[d->n][0] = 0;
        } else {
            const ActionInfo *ai = action_info(id);
            int st = action_state(id);
            scopy(d->names[d->n], 64, ai->label);
            if (st >= 0) snprintf(d->descs[d->n], 48, "%s %s", st ? "✓" : " ", ai->keys);
            else if (id == A_THEME) snprintf(d->descs[d->n], 48, "  %s · %s", ai->keys, T->name);
            else snprintf(d->descs[d->n], 48, "  %s", ai->keys);
        }
        d->items[d->n] = new_item(d->names[d->n], d->descs[d->n]);
        set_item_userptr(d->items[d->n], &d->ids[d->n]);
        if (!id) item_opts_off(d->items[d->n], O_SELECTABLE);
        if ((id == A_CANCEL && !RD.active) || (id == A_REVERT && !D.path[0])) item_opts_off(d->items[d->n], O_SELECTABLE);
        d->n++;
    }
    d->items[d->n] = NULL;
    d->menu = new_menu(d->items);
    set_menu_mark(d->menu, "› ");
    set_menu_spacing(d->menu, 3, 1, 1);
    menu_opts_on(d->menu, O_SHOWDESC | O_IGNORECASE);
    menu_style(d->menu);
}

static void drop_free(Drop *d, Popup *p) {
    unpost_menu(d->menu);
    ITEM **items = menu_items(d->menu);
    int n = item_count(d->menu);
    free_menu(d->menu);
    for (int i = 0; i < n; i++) free_item(items[i]);
    if (d->sub) delwin(d->sub);
    popup_free(p);
}

/* Number of items whose name starts with the current pattern. */
static int drop_pattern_hits(Drop *d) {
    char *pat = menu_pattern(d->menu);
    int hits = 0;
    if (!pat || !*pat) return 0;
    for (int i = 0; i < d->n; i++)
        if (d->ids[i] && item_selectable(d->items[i]) && !strncasecmp(d->names[i], pat, strlen(pat))) hits++;
    return hits;
}

/* Run the menu bar starting with menu m; returns the chosen action (0 = none). */
static int menubar_run(int m) {
    int result = 0;
    while (m >= 0 && !result) {
        Drop d;
        drop_build(&d, m);
        int rows = 1, cols = 10;
        set_menu_format(d.menu, d.n, 1);
        scale_menu(d.menu, &rows, &cols);
        Popup *p = popup_new(rows + 2, cols + 4, 1, imax(0, LY.bar_x[m] - 1), 1, ANIM_UNROLL, dropdown_draw, &d);
        d.sub = derwin(p->win, rows, cols, 1, 2);
        wset_pair(d.sub, PAIR[PR_MENU]);
        set_menu_win(d.menu, p->win);
        set_menu_sub(d.menu, d.sub);
        post_menu(d.menu);
        if (!item_selectable(current_item(d.menu))) menu_step(d.menu, REQ_DOWN_ITEM);
        g_menu_open = m;
        sfx(SFX_CLICK);
        int next = -1;
        for (;;) {
            Ev ev;
            next_event(&ev);
            if (ev.type == EV_KEY) {
                int k = ev.key;
                if (k == KEY_ESC || k == KEY_F(10)) break;
                if (k == KEY_LEFT) { next = (m + NMENUS - 1) % NMENUS; break; }
                if (k == KEY_RIGHT) { next = (m + 1) % NMENUS; break; }
                if (k == KEY_UP) menu_step(d.menu, REQ_UP_ITEM);
                else if (k == KEY_DOWN || k == '\t') menu_step(d.menu, REQ_DOWN_ITEM);
                else if (k == KEY_HOME || k == KEY_PPAGE) menu_step(d.menu, REQ_FIRST_ITEM);
                else if (k == KEY_END || k == KEY_NPAGE) menu_step(d.menu, REQ_LAST_ITEM);
                else if (k == KEY_BACKSPACE) menu_driver(d.menu, REQ_BACK_PATTERN);
                else if (k == KEY_ENTER || k == ' ') {
                    ITEM *it = current_item(d.menu);
                    if (item_selectable(it)) { result = *(int *)item_userptr(it); break; }
                }
            } else if (ev.type == EV_CHAR && ev.ch < 128) {
                if (menu_driver(d.menu, (int)ev.ch) != E_OK) { set_menu_pattern(d.menu, ""); bell(); }
                else if (drop_pattern_hits(&d) == 1) { result = *(int *)item_userptr(current_item(d.menu)); break; }
            } else if (ev.type == EV_MOUSE) {
                MEVENT *e = &ev.m;
                if (e->y == 0 && (e->bstate & BUTTON1_PRESSED)) {
                    int hit = -1;
                    for (int i = 0; i < NMENUS; i++) if (e->x >= LY.bar_x[i] && e->x < LY.bar_x[i] + LY.bar_w[i]) hit = i;
                    if (hit == m || hit < 0) break;
                    next = hit;
                    break;
                }
                if (!wenclose(p->win, e->y, e->x)) {
                    if (e->bstate & (BUTTON1_PRESSED | BUTTON3_PRESSED)) break;
                    continue;
                }
                if (e->bstate & MEV_WHEEL_UP) { menu_step(d.menu, REQ_UP_ITEM); continue; }
                if (e->bstate & MEV_WHEEL_DOWN) { menu_step(d.menu, REQ_DOWN_ITEM); continue; }
                if (!(e->bstate & BUTTON1_PRESSED)) continue;
                int rc = menu_driver(d.menu, KEY_MOUSE);
                ITEM *it = current_item(d.menu);
                if ((rc == E_OK || rc == E_UNKNOWN_COMMAND) && item_selectable(it)) { result = *(int *)item_userptr(it); break; }
            }
        }
        g_menu_open = -1;
        drop_free(&d, p);
        m = next;
    }
    return result;
}

/* ================================================================== */
/* Pickers: filterable lists on top of the menu library                */
/* ================================================================== */
typedef struct {
    char label[200], desc[200], value[600];
    int kind, idx, header;
    uint32_t swatch;
} PickItem;

typedef struct Picker {
    const char *title, *footer, *placeholder;
    PickItem *items;
    int n, cap;
    LineEdit filter;
    int *vis, nvis;
    ITEM **mi;
    char (*names)[160], (*descs)[160];
    MENU *menu;
    WINDOW *sub;
    Popup *pop;
    int list_h, list_w, name_w, desc_w, chosen, keep_open, start_sel;
    char detail[400];
    PickItem *hooked;     /* item the detail line describes */
    int (*on_key)(struct Picker *, Ev *);   /* 1 = handled, 2 = choose current, 3 = close */
    void *ctx;
} Picker;

static PickItem *pick_add(Picker *pk, const char *label, const char *desc, const char *value, int kind, int idx) {
    if (pk->n == pk->cap) {
        pk->cap = pk->cap ? pk->cap * 2 : 64;
        pk->items = realloc(pk->items, sizeof(PickItem) * (size_t)pk->cap);
    }
    PickItem *it = &pk->items[pk->n++];
    memset(it, 0, sizeof *it);
    scopy(it->label, sizeof it->label, label && *label ? label : " ");
    scopy(it->desc, sizeof it->desc, desc ? desc : "");
    scopy(it->value, sizeof it->value, value ? value : "");
    sanitize_label(it->label);
    sanitize_label(it->desc);
    it->kind = kind;
    it->idx = idx;
    return it;
}

static void pick_header(Picker *pk, const char *label) {
    char l[200];
    scopy(l, sizeof l, label);
    PickItem *it = pick_add(pk, l, "", "", -1, -1);
    it->header = 1;
}

static void picker_item_hook(MENU *m) {
    Picker *pk = menu_userptr(m);
    ITEM *it = current_item(m);
    PickItem *pi = it ? item_userptr(it) : NULL;
    if (!pk || !pi || pi == pk->hooked) return;   /* the hook also runs on every repaint */
    pk->hooked = pi;
    if (pi->value[0] && pi->kind >= 0) snprintf(pk->detail, sizeof pk->detail, "%.399s", pi->value);
    else snprintf(pk->detail, sizeof pk->detail, "%.190s%s%.190s", item_name(it), item_description(it)[0] ? " · " : "", item_description(it));
}

static void picker_free_menu(Picker *pk) {
    if (pk->menu) {
        unpost_menu(pk->menu);
        free_menu(pk->menu);
        pk->menu = NULL;
    }
    for (int i = 0; pk->mi && pk->mi[i]; i++) free_item(pk->mi[i]);
    if (pk->mi) pk->mi[0] = NULL;
}

static void picker_rebuild(Picker *pk, int keep) {
    PickItem *cur = NULL;
    if (keep && pk->menu && current_item(pk->menu)) cur = item_userptr(current_item(pk->menu));
    picker_free_menu(pk);
    char q[512];
    le_get(&pk->filter, q, sizeof q);
    pk->nvis = 0;
    pk->vis = realloc(pk->vis, sizeof(int) * (size_t)(pk->n + 1));
    pk->mi = realloc(pk->mi, sizeof(ITEM *) * (size_t)(pk->n + 1));
    pk->names = realloc(pk->names, sizeof(*pk->names) * (size_t)(pk->n + 1));
    pk->descs = realloc(pk->descs, sizeof(*pk->descs) * (size_t)(pk->n + 1));
    for (int i = 0; i < pk->n; i++) {
        PickItem *it = &pk->items[i];
        if (it->header) {
            if (q[0]) continue;
            int any = 0;
            for (int k = i + 1; k < pk->n && !pk->items[k].header; k++) any = 1;
            if (!any) continue;
        } else if (!match_terms(q, it->label, it->desc)) {
            continue;
        }
        pk->vis[pk->nvis++] = i;
    }
    if (q[0]) {
        /* stable insertion sort by relevance */
        for (int a = 1; a < pk->nvis; a++) {
            int v = pk->vis[a], sv = match_score(q, pk->items[v].label), b = a - 1;
            while (b >= 0 && match_score(q, pk->items[pk->vis[b]].label) < sv) { pk->vis[b + 1] = pk->vis[b]; b--; }
            pk->vis[b + 1] = v;
        }
    }
    int start = -1;
    for (int k = 0; k < pk->nvis; k++) {
        PickItem *it = &pk->items[pk->vis[k]];
        utf8_fit(pk->names[k], 160, it->label, pk->name_w);
        if (pk->desc_w) utf8_fit(pk->descs[k], 160, it->desc, pk->desc_w);
        else pk->descs[k][0] = 0;
        pk->mi[k] = new_item(pk->names[k], pk->descs[k]);
        set_item_userptr(pk->mi[k], it);
        if (it->header) item_opts_off(pk->mi[k], O_SELECTABLE);
        if (it == cur || (!cur && pk->start_sel >= 0 && pk->vis[k] == pk->start_sel)) start = k;
    }
    pk->mi[pk->nvis] = NULL;
    if (!pk->nvis) return;
    pk->menu = new_menu(pk->mi);
    set_menu_userptr(pk->menu, pk);
    set_menu_win(pk->menu, pk->pop->win);
    set_menu_sub(pk->menu, pk->sub);
    set_menu_format(pk->menu, pk->list_h, 1);
    set_menu_mark(pk->menu, "› ");
    set_menu_spacing(pk->menu, 2, 1, 1);
    menu_opts_on(pk->menu, O_SHOWDESC | O_NONCYCLIC);
    menu_style(pk->menu);
    set_item_init(pk->menu, picker_item_hook);
    if (post_menu(pk->menu) != E_OK) return;
    if (start >= 0) {
        /* centre a preselected entry in the list */
        int rows = 1, cols = 1;
        menu_format(pk->menu, &rows, &cols);
        int top = iclamp(start - pk->list_h / 2, 0, imax(0, pk->nvis - rows));
        set_top_row(pk->menu, top);
        set_current_item(pk->menu, pk->mi[start]);
    }
    if (!item_selectable(current_item(pk->menu))) menu_step(pk->menu, REQ_DOWN_ITEM);
    picker_item_hook(pk->menu);
}

static void picker_draw(Popup *p) {
    Picker *pk = p->data;
    WINDOW *w = p->win;
    popup_frame(p, pk->title, T->accent);
    wtext(w, 1, 2, "❯", T->accent, T->panel, A_BOLD);
    int cx = le_draw(w, 1, 4, p->w - 6, &pk->filter, T->text, T->panel, pk->placeholder ? pk->placeholder : "type to filter");
    p->caret_y = 1;
    p->caret_x = cx;
    wattrset(w, A_NORMAL);
    wset_rgb(w, T->border, T->panel);
    mvwhline_set(w, 2, 1, WACS_HLINE, p->w - 2);
    char cnt[32];
    snprintf(cnt, sizeof cnt, " %d ", pk->nvis - 0);
    wtext(w, 2, p->w - 2 - utf8_cols(cnt), cnt, T->muted, T->panel, A_NORMAL);
    if (pk->menu) {
        mvderwin(pk->sub, 3, 2);
        menu_repaint(pk->menu, pk->sub);
        menu_show_pattern(pk->menu, pk->sub, 2);
        /* colour swatches for palette entries */
        for (int r = 0; r < pk->list_h; r++) {
            int k = top_row(pk->menu) + r;
            if (k >= pk->nvis) break;
            PickItem *it = &pk->items[pk->vis[k]];
            if (it->swatch) {
                wattrset(w, A_NORMAL);
                wset_rgb(w, it->swatch, it->swatch);
                mvwaddstr(w, 3 + r, p->w - 6, "  ");
            }
        }
    } else {
        wtext(w, 4, 4, pk->n ? "No matches" : "Nothing here yet", T->muted, T->panel, A_ITALIC);
    }
    truecolorize(w);
    wattrset(w, A_NORMAL);
    wset_rgb(w, T->border, T->panel);
    mvwhline_set(w, p->h - 3, 1, WACS_HLINE, p->w - 2);
    wtext_fit(w, p->h - 2, 2, p->w - 4, pk->detail, T->muted, T->panel, A_NORMAL);
    popup_footer(p, pk->footer ? pk->footer : " ↑↓ choose · Enter select · Esc close ");
}

static void picker_geometry(Picker *pk) {
    Popup *p = pk->pop;
    pk->list_h = imax(1, p->h - 6);
    pk->list_w = imax(10, p->w - 4);
    int has_desc = 0;
    for (int i = 0; i < pk->n; i++) if (pk->items[i].desc[0]) has_desc = 1;
    pk->desc_w = has_desc ? pk->list_w * 2 / 5 : 0;
    pk->name_w = pk->list_w - 2 - (pk->desc_w ? pk->desc_w + 2 : 0);
    if (pk->sub) delwin(pk->sub);
    pk->sub = derwin(p->win, pk->list_h, pk->list_w, 3, 2);
    wset_pair(pk->sub, PAIR[PR_MENU]);
}

static void picker_resized(Popup *p) {
    Picker *pk = p->data;
    picker_free_menu(pk);
    picker_geometry(pk);
    picker_rebuild(pk, 1);
}

/* Modal list; returns the chosen item index or -1. */
static int picker_run(Picker *pk, int w, int h) {
    w = imin(w, COLS - 4);
    h = imin(h, LINES - 2);
    pk->chosen = -1;
    pk->pop = popup_center(h, w, ANIM_DROP, picker_draw, pk);
    pk->pop->resized = picker_resized;
    picker_geometry(pk);
    picker_rebuild(pk, 0);
    for (;;) {
        Ev ev;
        next_event(&ev);
        int r = pk->on_key ? pk->on_key(pk, &ev) : 0;
        if (r == 3) break;
        if (r == 1) continue;
        MENU *m = pk->menu;
        if (r == 2 || (ev.type == EV_KEY && ev.key == KEY_ENTER)) {
            if (m && item_selectable(current_item(m))) {
                pk->chosen = (int)(((PickItem *)item_userptr(current_item(m))) - pk->items);
                break;
            }
            continue;
        }
        if (ev.type == EV_KEY) {
            switch (ev.key) {
            case KEY_ESC: goto done;
            case KEY_UP: if (m) menu_step(m, REQ_UP_ITEM); continue;
            case KEY_DOWN: case '\t': if (m) menu_step(m, REQ_DOWN_ITEM); continue;
            case KEY_PPAGE: if (m) menu_step(m, REQ_SCR_UPAGE); continue;
            case KEY_NPAGE: if (m) menu_step(m, REQ_SCR_DPAGE); continue;
            default:
                if (ev.key >= KEY_F(1) && ev.key <= KEY_F(12)) { ungetch(ev.key); goto done; }
                if (le_key(&pk->filter, ev.type, ev.key, ev.ch) == 1) picker_rebuild(pk, 0);
                continue;
            }
        }
        if (ev.type == EV_CHAR) {
            le_key(&pk->filter, EV_CHAR, 0, ev.ch);
            picker_rebuild(pk, 0);
            continue;
        }
        if (ev.type == EV_MOUSE) {
            MEVENT *e = &ev.m;
            if (!wenclose(pk->pop->win, e->y, e->x)) {
                if (e->bstate & BUTTON1_PRESSED) break;
                continue;
            }
            if (!m) continue;
            if (e->bstate & MEV_WHEEL_UP) { menu_step(m, REQ_UP_ITEM); continue; }
            if (e->bstate & MEV_WHEEL_DOWN) { menu_step(m, REQ_DOWN_ITEM); continue; }
            if (!(e->bstate & BUTTON1_PRESSED)) continue;
            /* first click selects, a second click (or a double click) chooses */
            ITEM *before = current_item(m);
            int rc = menu_driver(m, KEY_MOUSE);
            ITEM *it = current_item(m);
            if (item_selectable(it) && (rc == E_UNKNOWN_COMMAND || (rc == E_OK && it == before))) {
                pk->chosen = (int)(((PickItem *)item_userptr(it)) - pk->items);
                break;
            }
        }
    }
done:
    picker_free_menu(pk);
    free(pk->vis);
    free(pk->mi);
    free(pk->names);
    free(pk->descs);
    if (pk->sub) delwin(pk->sub);
    popup_free(pk->pop);
    pk->vis = NULL; pk->mi = NULL; pk->names = NULL; pk->descs = NULL; pk->sub = NULL; pk->pop = NULL;
    return pk->chosen;
}

static void picker_free(Picker *pk) { free(pk->items); pk->items = NULL; pk->n = pk->cap = 0; }

/* ================================================================== */
/* Form dialogs (form library)                                         */
/* ================================================================== */
enum { FK_TEXT, FK_INT, FK_NUM, FK_ENUM, FK_REGEX, FK_PATH };

typedef struct {
    const char *label;
    int kind, width, optional;
    char value[PATH_MAX];
    const char **choices;
    long lo, hi;
    double dlo, dhi;
    const char *regex, *hint;
    int changed;          /* set from field_status() when the dialog closes */
    int secret;           /* masked input (the field loses O_PUBLIC) */
} FormField;

typedef struct {
    const char *title, *intro, *ok;
    FormField *ff;
    int n, focus, lw, fx, fw, result;
    FIELD *f[16];
    int caret[16];
    FORM *form;
    char error[256];
} FormDlg;

/* Field contents as the form library keeps them (field_buffer). */
static const char *fd_buf(FormDlg *fd, int i) {
    const char *s = field_buffer(fd->f[i], 0);
    return s ? s : "";
}

static void fd_focus_field(FormDlg *fd, int i) {
    fd->focus = i;
    if (i < fd->n) set_current_field(fd->form, fd->f[i]);
}

/* Library cursor moves are byte-wise; walk whole UTF-8 sequences. */
static void fd_move(FormDlg *fd, int i, int dir) {
    const char *s = fd_buf(fd, i);
    int len = (int)strlen(s), c = fd->caret[i];
    if (dir < 0 && c > 0) {
        int k = c - 1;
        while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
        for (; c > k; c--) form_driver(fd->form, REQ_LEFT_CHAR);
    } else if (dir > 0 && c < len) {
        size_t adv;
        utf8_decode((const unsigned char *)s + c, (size_t)(len - c), &adv);
        for (size_t k = 0; k < adv; k++, c++) form_driver(fd->form, REQ_RIGHT_CHAR);
    }
    fd->caret[i] = c;
}

static void fd_setbuf(FormDlg *fd, int i, const char *value, int caret) {
    char val[PATH_MAX];
    scopy(val, sizeof val, value);   /* value may be the field's own buffer */
    set_field_buffer(fd->f[i], 0, val);       /* resets the library cursor to 0 */
    set_current_field(fd->form, fd->f[i]);
    caret = iclamp(caret, 0, (int)strlen(val));
    for (int k = 0; k < caret; k++) form_driver(fd->form, REQ_RIGHT_CHAR);
    fd->caret[i] = caret;
    set_current_field(fd->form, fd->f[fd->focus < fd->n ? fd->focus : i]);
}

static void fd_insert(FormDlg *fd, int i, wint_t cp) {
    if (cp < 128) {
        form_driver(fd->form, (int)cp);
        fd->caret[i]++;
        return;
    }
    char enc[4], buf[PATH_MAX];
    size_t k = utf8_encode(cp, enc);
    const char *s = fd_buf(fd, i);
    int c = fd->caret[i];
    snprintf(buf, sizeof buf, "%.*s%.*s%s", c, s, (int)k, enc, s + c);
    fd_setbuf(fd, i, buf, c + (int)k);
}

static void fd_backspace(FormDlg *fd, int i) {
    int before = fd->caret[i];
    fd_move(fd, i, -1);
    int n = before - fd->caret[i];
    for (int k = 0; k < n; k++) form_driver(fd->form, REQ_DEL_CHAR);
}

static void fd_delete(FormDlg *fd, int i) {
    const char *s = fd_buf(fd, i);
    int c = fd->caret[i], len = (int)strlen(s);
    if (c >= len) return;
    size_t adv;
    utf8_decode((const unsigned char *)s + c, (size_t)(len - c), &adv);
    for (size_t k = 0; k < adv; k++) form_driver(fd->form, REQ_DEL_CHAR);
}

/* Tab completion for path fields. */
static void fd_complete_path(FormDlg *fd, int i) {
    char cur[PATH_MAX], dir[PATH_MAX], abs[PATH_MAX], base[PATH_MAX];
    scopy(cur, sizeof cur, fd_buf(fd, i));
    const char *slash = strrchr(cur, '/');
    if (slash) { snprintf(dir, sizeof dir, "%.*s", (int)(slash - cur + 1), cur); scopy(base, sizeof base, slash + 1); }
    else { dir[0] = 0; scopy(base, sizeof base, cur); }
    char docd[PATH_MAX];
    doc_dir(docd, sizeof docd);
    if (dir[0] == '/' || dir[0] == '~') path_abs(dir[0] ? dir : ".", abs, sizeof abs);
    else { char t[PATH_MAX * 2]; path_join(t, sizeof t, docd, dir[0] ? dir : "."); path_abs(t, abs, sizeof abs); }
    DIR *d = opendir(abs);
    if (!d) { bell(); return; }
    char common[PATH_MAX] = "";
    int hits = 0, isdir = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' && base[0] != '.') continue;
        if (strncmp(e->d_name, base, strlen(base))) continue;
        if (!hits) scopy(common, sizeof common, e->d_name);
        else { size_t k = 0; while (common[k] && common[k] == e->d_name[k]) k++; common[k] = 0; }
        char full[PATH_MAX * 2];
        path_join(full, sizeof full, abs, e->d_name);
        isdir = dir_exists(full);
        hits++;
    }
    closedir(d);
    if (!hits) { bell(); return; }
    char out[PATH_MAX * 2];
    snprintf(out, sizeof out, "%s%s%s", dir, common, hits == 1 && isdir ? "/" : "");
    out[PATH_MAX - 1] = 0;
    fd_setbuf(fd, i, out, (int)strlen(out));
}

static void form_dialog_draw(Popup *p) {
    FormDlg *fd = p->data;
    WINDOW *w = p->win;
    popup_frame(p, fd->title, T->accent);
    int y = 1;
    if (fd->intro) { wtext_fit(w, y, 2, p->w - 4, fd->intro, T->muted, T->panel, A_NORMAL); y += 2; }
    for (int i = 0; i < fd->n; i++) {
        FormField *ff = &fd->ff[i];
        int fy = 0, fx = 0;
        field_info(fd->f[i], NULL, NULL, &fy, &fx, NULL, NULL);
        int focus = fd->focus == i;
        wtext(w, fy, 2, ff->label, focus ? T->accent : T->text, T->panel, focus ? A_BOLD : A_NORMAL);
        int bad = PAIR_NUMBER(field_back(fd->f[i])) == PAIR[PR_FIELD_BAD];
        uint32_t bg = bad ? T->errline : focus ? T->curline : T->bg;
        wfill(w, fy, fx - 1, fd->fw + 2, bg);
        const char *s = fd_buf(fd, i);
        if (ff->kind == FK_ENUM) {
            char shown[256];
            snprintf(shown, sizeof shown, "‹ %s ›", s);
            wtext_fit(w, fy, fx, fd->fw, shown, T->text, bg, focus ? A_BOLD : A_NORMAL);
        } else {
            /* scroll so the caret stays visible; text drawn UTF-8 aware */
            int caret_cols = 0, k = 0, len = (int)strlen(s);
            while (k < fd->caret[i] && k < len) {
                size_t adv;
                caret_cols += cp_width(utf8_decode((const unsigned char *)s + k, (size_t)(len - k), &adv));
                k += (int)adv;
            }
            int skip = imax(0, caret_cols - fd->fw + 1), col = 0;
            wattrset(w, A_NORMAL);
            wset_rgb(w, T->text, bg);
            int jx = fx;
            if (!focus && field_just(fd->f[i]) == JUSTIFY_RIGHT) jx = fx + imax(0, fd->fw - utf8_cols(s));
            wmove(w, fy, jx);
            int masked = !(field_opts(fd->f[i]) & O_PUBLIC);
            for (k = 0; k < len;) {
                size_t adv;
                wint_t cp = utf8_decode((const unsigned char *)s + k, (size_t)(len - k), &adv);
                if (masked) cp = 0x2022;   /* • */
                int cw = cp_width(cp);
                if (col >= skip && col - skip + cw <= fd->fw) waddch(w, cp);
                col += cw;
                k += (int)adv;
            }
            if (!len && ff->optional) wtext(w, fy, fx, "optional", T->dim, bg, A_ITALIC);
            if (focus) { p->caret_y = fy; p->caret_x = fx + caret_cols - skip; }
        }
    }
    /* buttons */
    int by = p->h - 3;
    const char *labels[2] = { fd->ok ? fd->ok : "OK", "Cancel" };
    int bx = p->w - 4;
    for (int b = 1; b >= 0; b--) {
        char t[64];
        snprintf(t, sizeof t, " %s ", labels[b]);
        bx -= utf8_cols(t);
        int focus = fd->focus == fd->n + b;
        uint32_t bg = b == 0 ? T->accent : T->panel2;
        wtext(w, by, bx, t, b == 0 ? contrast_on(T->accent) : T->text, bg, focus ? A_BOLD | A_UNDERLINE : A_BOLD);
        bx -= 2;
    }
    const char *hint = fd->error[0] ? fd->error : (fd->focus < fd->n && fd->ff[fd->focus].hint) ? fd->ff[fd->focus].hint : "";
    wtext_fit(w, by, 2, bx - 3, hint, fd->error[0] ? T->red : T->dim, T->panel, A_NORMAL);
    popup_footer(p, " Tab next · Enter OK · Esc cancel ");
}

static int fd_validate(FormDlg *fd) {
    fd->error[0] = 0;
    FIELD **fields = form_fields(fd->form);
    for (int i = 0; i < field_count(fd->form) && fields[i] == fd->f[i]; i++) {
        set_field_back(fd->f[i], COLOR_PAIR(PAIR[PR_FIELD]));
        if (fd->ff[i].optional && !fd_buf(fd, i)[0]) continue;
        set_current_field(fd->form, fd->f[i]);
        if (form_driver(fd->form, REQ_VALIDATION) != E_OK || (fd->ff[i].kind != FK_ENUM && !fd->ff[i].optional && !fd_buf(fd, i)[0])) {
            set_field_back(fd->f[i], COLOR_PAIR(PAIR[PR_FIELD_BAD]));
            snprintf(fd->error, sizeof fd->error, "%s: %s", fd->ff[i].label,
                     fd->ff[i].hint ? fd->ff[i].hint : "invalid value");
            fd_focus_field(fd, i);
            bell();
            return 0;
        }
    }
    return 1;
}

/* Modal form; fills ff[].value on OK and returns 1. */
static int form_dialog(const char *title, const char *intro, FormField *ff, int n, const char *ok) {
    FormDlg fd;
    memset(&fd, 0, sizeof fd);
    fd.title = title; fd.intro = intro; fd.ok = ok; fd.ff = ff; fd.n = imin(n, 15);
    for (int i = 0; i < fd.n; i++) fd.lw = imax(fd.lw, utf8_cols(ff[i].label));
    int fw = 24;
    for (int i = 0; i < fd.n; i++) fw = imax(fw, ff[i].width);
    fd.fw = imin(fw, COLS - fd.lw - 12);
    fd.fx = fd.lw + 5;
    int top = intro ? 3 : 1;
    for (int i = 0; i < fd.n; i++) {
        fd.f[i] = new_field(1, fd.fw, top + i * 2, fd.fx, 0, 0);
        FormField *f = &ff[i];
        switch (f->kind) {
        case FK_INT: set_field_type(fd.f[i], TYPE_INTEGER, 0, f->lo, f->hi); set_field_just(fd.f[i], JUSTIFY_RIGHT); break;
        case FK_NUM: set_field_type(fd.f[i], TYPE_NUMERIC, 2, f->dlo, f->dhi); set_field_just(fd.f[i], JUSTIFY_RIGHT); break;
        case FK_ENUM: set_field_type(fd.f[i], TYPE_ENUM, f->choices, 0, 1); field_opts_off(fd.f[i], O_EDIT); break;
        case FK_REGEX: set_field_type(fd.f[i], TYPE_REGEXP, f->regex); break;
        default: break;
        }
        field_opts_off(fd.f[i], O_AUTOSKIP);
        if (f->secret) field_opts_off(fd.f[i], O_PUBLIC);
        set_field_back(fd.f[i], COLOR_PAIR(PAIR[PR_FIELD]));
        set_field_fore(fd.f[i], COLOR_PAIR(PAIR[PR_FIELD]));
        set_field_pad(fd.f[i], ' ');
        set_field_userptr(fd.f[i], f);
        set_max_field(fd.f[i], PATH_MAX - 1);
    }
    fd.f[fd.n] = NULL;
    fd.form = new_form(fd.f);
    set_form_userptr(fd.form, &fd);
    int rows = 1, cols = 10;
    scale_form(fd.form, &rows, &cols);
    int h = rows + 5, w = imax(cols + 3, 52);
    if (intro) w = imax(w, imin(COLS - 4, utf8_cols(intro) + 6));
    Popup *p = popup_center(h, w, ANIM_DROP, form_dialog_draw, &fd);
    /* post_form() flushes the screen once; keep the window off-screen until our first frame */
    tui_win_move(p->win, LINES + 2, 0);
    set_form_win(fd.form, p->win);
    set_form_sub(fd.form, p->win);
    post_form(fd.form);
    form_driver(fd.form, REQ_INS_MODE);
    for (int i = 0; i < fd.n; i++) {
        fd.focus = i;
        fd_setbuf(&fd, i, ff[i].value, (int)strlen(ff[i].value));
        set_field_status(fd.f[i], FALSE);
    }
    fd_focus_field(&fd, 0);
    fd.result = 0;
    for (;;) {
        Ev ev;
        next_event(&ev);
        int i = fd.focus < fd.n ? field_index(current_field(fd.form)) : fd.focus;
        FormField *f = i < fd.n ? (FormField *)field_userptr(fd.f[i]) : NULL;
        if (ev.type == EV_KEY) {
            int k = ev.key;
            if (k == KEY_ESC) break;
            if (k == '\t' || k == KEY_DOWN) { fd_focus_field(&fd, (i + 1) % (fd.n + 2)); continue; }
            if (k == KEY_BTAB || k == KEY_UP) { fd_focus_field(&fd, (i + fd.n + 1) % (fd.n + 2)); continue; }
            if (k == KEY_ENTER) {
                if (i == fd.n + 1) break;
                if (fd_validate(&fd)) { fd.result = 1; break; }
                continue;
            }
            if (!f) {
                if (k == KEY_LEFT || k == KEY_RIGHT) fd_focus_field(&fd, i == fd.n ? fd.n + 1 : fd.n);
                continue;
            }
            fd.error[0] = 0;
            set_field_back(fd.f[i], COLOR_PAIR(PAIR[PR_FIELD]));
            if (f->kind == FK_ENUM) {
                if (k == KEY_LEFT) form_driver(fd.form, REQ_PREV_CHOICE);
                else if (k == KEY_RIGHT) form_driver(fd.form, REQ_NEXT_CHOICE);
                fd.caret[i] = 0;
                continue;
            }
            switch (k) {
            case KEY_LEFT: fd_move(&fd, i, -1); break;
            case KEY_RIGHT: fd_move(&fd, i, 1); break;
            case KEY_HOME: case CTL('a'): while (fd.caret[i] > 0) fd_move(&fd, i, -1); break;
            case KEY_END: case CTL('e'): fd_setbuf(&fd, i, fd_buf(&fd, i), (int)strlen(fd_buf(&fd, i))); break;
            case KEY_BACKSPACE: fd_backspace(&fd, i); break;
            case KEY_DC: fd_delete(&fd, i); break;
            case KEY_IC: form_driver(fd.form, REQ_OVL_MODE); break;
            case CTL('u'): form_driver(fd.form, REQ_CLR_FIELD); fd.caret[i] = 0; break;
            default: break;
            }
            if (k == CTL('t') && f->kind == FK_PATH) fd_complete_path(&fd, i);
            continue;
        }
        if (ev.type == EV_CHAR) {
            if (!f) continue;
            fd.error[0] = 0;
            if (f->kind == FK_ENUM) {
                if (ev.ch == ' ') form_driver(fd.form, REQ_NEXT_CHOICE);
                continue;
            }
            fd_insert(&fd, i, ev.ch);
            continue;
        }
        if (ev.type == EV_MOUSE && (ev.m.bstate & BUTTON1_PRESSED)) {
            int y = ev.m.y, x = ev.m.x;
            if (!wenclose(p->win, y, x)) continue;
            wmouse_trafo(p->win, &y, &x, FALSE);
            for (int k = 0; k < fd.n; k++) {
                int fy = 0, fx = 0;
                field_info(fd.f[k], NULL, NULL, &fy, &fx, NULL, NULL);
                if (y == fy) {
                    fd_focus_field(&fd, k);
                    if (ff[k].kind == FK_ENUM) form_driver(fd.form, x < fx + fd.fw / 2 ? REQ_PREV_CHOICE : REQ_NEXT_CHOICE);
                }
            }
            if (y == p->h - 3) {
                if (x >= p->w - 14) break;   /* Cancel */
                if (x >= p->w - 14 - utf8_cols(fd.ok ? fd.ok : "OK") - 4 && fd_validate(&fd)) { fd.result = 1; break; }
            }
        }
    }
    if (fd.result)
        for (int i = 0; i < fd.n; i++) {
            ff[i].changed = field_status(fd.f[i]) && strcmp(ff[i].value, fd_buf(&fd, i));
            scopy(ff[i].value, sizeof ff[i].value, fd_buf(&fd, i));
        }
    unpost_form(fd.form);
    free_form(fd.form);
    for (int i = 0; i < fd.n; i++) free_field(fd.f[i]);
    popup_free(p);
    return fd.result;
}

/* ================================================================== */
/* Confirmation dialog                                                 */
/* ================================================================== */
typedef struct { const char *title, *text; const char **buttons; int nb, sel, bx[4], bw[4]; uint32_t color; } Confirm;

static void confirm_draw(Popup *p) {
    Confirm *c = p->data;
    WINDOW *w = p->win;
    popup_frame_double(p, c->title, c->color);
    /* wrap the message */
    int y = 2, width = p->w - 6;
    const char *s = c->text;
    while (*s && y < p->h - 3) {
        int cut = 0, last_sp = -1, cols = 0, k = 0;
        while (s[k] && s[k] != '\n') {
            if (s[k] == ' ') last_sp = k;
            if ((s[k] & 0xC0) != 0x80) cols++;
            if (cols > width) { cut = last_sp > 0 ? last_sp : k; break; }
            k++;
        }
        if (!cut) cut = k;
        char line[512];
        snprintf(line, sizeof line, "%.*s", cut, s);
        wtext(w, y++, 3, line, T->text, T->panel, A_NORMAL);
        s += cut;
        while (*s == ' ' || *s == '\n') s++;
    }
    int x = p->w - 3;
    for (int b = c->nb - 1; b >= 0; b--) {
        char t[64];
        snprintf(t, sizeof t, " %s ", c->buttons[b]);
        int bw = utf8_cols(t);
        x -= bw;
        int sel = b == c->sel;
        wtext(w, p->h - 2, x, t, sel ? contrast_on(c->color) : T->text, sel ? c->color : T->panel2, A_BOLD);
        /* underline the accelerator */
        wmove(w, p->h - 2, x + 1);
        wchgat(w, 1, (sel ? A_BOLD : A_BOLD) | A_UNDERLINE, PAIR[sel ? PR_MENU_SEL : PR_MENU], NULL);
        c->bx[b] = x;
        c->bw[b] = bw;
        x -= 2;
    }
    /* wchgat() switched the accelerator cells to pair colours: resolve them */
    truecolorize(w);
}

/* Returns the chosen button index, or -1 on Esc. */
static int confirm(const char *title, const char *text, const char **buttons, int nb, int def, uint32_t color) {
    Confirm c = { title, text, buttons, nb, def, { 0 }, { 0 }, color };
    int w = imin(COLS - 4, imax(48, imin(72, utf8_cols(text) + 8)));
    int lines = utf8_cols(text) / (w - 6) + 2;
    for (const char *q = text; *q; q++) if (*q == '\n') lines++;
    Popup *p = popup_center(lines + 5, w, ANIM_DROP, confirm_draw, &c);
    int result = -2;
    while (result == -2) {
        Ev ev;
        next_event(&ev);
        if (ev.type == EV_KEY) {
            switch (ev.key) {
            case KEY_ESC: result = -1; break;
            case KEY_LEFT: case KEY_BTAB: c.sel = (c.sel + nb - 1) % nb; break;
            case KEY_RIGHT: case '\t': c.sel = (c.sel + 1) % nb; break;
            case KEY_ENTER: result = c.sel; break;
            }
        } else if (ev.type == EV_CHAR) {
            for (int b = 0; b < nb; b++)
                if (tolower((int)ev.ch) == tolower((unsigned char)buttons[b][0])) result = b;
        } else if (ev.type == EV_MOUSE && (ev.m.bstate & BUTTON1_PRESSED)) {
            int y = ev.m.y, x = ev.m.x;
            if (wmouse_trafo(p->win, &y, &x, FALSE) && y == p->h - 2)
                for (int b = 0; b < nb; b++) if (x >= c.bx[b] && x < c.bx[b] + c.bw[b]) result = b;
        }
    }
    popup_free(p);
    return result;
}

/* ================================================================== */
/* Text viewer: content lives in a pad, copied into a panel window     */
/* ================================================================== */
typedef struct {
    const char *title;
    WINDOW *pad;
    int lines, top, width;
    char footer[128];
} Viewer;

static void viewer_draw(Popup *p) {
    Viewer *v = p->data;
    popup_frame(p, v->title, T->accent);
    int rows = p->h - 2;
    v->top = iclamp(v->top, 0, imax(0, v->lines - rows));
    /* copywin() sizes the copy as dmaxrow - sminrow + 1, so pass ranges relative to the source */
    copywin(v->pad, p->win, v->top, 0, 1, 2, v->top + rows - 1, imin(v->width, p->w - 4) - 1, FALSE);
    if (v->lines > rows) {
        int thumb = imax(1, rows * rows / v->lines);
        int start = v->top * (rows - thumb) / imax(1, v->lines - rows);
        for (int i = 0; i < rows; i++)
            wtext(p->win, 1 + i, p->w - 1, i >= start && i < start + thumb ? "┃" : "│",
                  i >= start && i < start + thumb ? T->accent : T->border, T->panel, A_NORMAL);
    }
    char f[320];
    snprintf(f, sizeof f, " %d/%d · ↑↓ PgUp PgDn scroll · Esc close %s", imin(v->top + rows, v->lines), v->lines, v->footer);
    popup_footer(p, f);
}

/* Render markdown-ish text into a pad: headings, code fences, `code`, tables. */
static WINDOW *text_to_pad(const char *text, int width, int *nlines) {
    int count = 1;
    for (const char *q = text; *q; q++) if (*q == '\n') count++;
    /* wrapped lines can grow the count; allow generous room */
    int cap = count * 3 + 8;
    WINDOW *pad = newpad(cap, width);
    wattrset(pad, A_NORMAL);
    wset_rgb(pad, T->text, T->panel);
    for (int y = 0; y < cap; y++) mvwhline(pad, y, 0, ' ', width);
    int y = 0, in_code = 0;
    const char *s = text;
    while (*s && y < cap) {
        size_t n = strcspn(s, "\n");
        char line[2048];
        snprintf(line, sizeof line, "%.*s", (int)imin((int)n, (int)sizeof line - 1), s);
        s += n;
        if (*s == '\n') s++;
        if (!strncmp(line, "```", 3)) { in_code = !in_code; continue; }
        uint32_t fg = T->text, bg = T->panel;
        attr_t a = A_NORMAL;
        const char *body = line;
        int x = 1;
        if (in_code) { fg = T->sy[SY_STRING]; bg = T->bg; x = 2; }
        else if (line[0] == '#') {
            while (*body == '#') body++;
            while (*body == ' ') body++;
            fg = T->accent;
            a = A_BOLD;
            if (y > 0) y++;
        } else if (line[0] == '|') {
            /* markdown table row: drop the outer pipes, separate cells with a dot */
            if (strspn(line, "|-: ") == strlen(line)) continue;
            char row[2048];
            size_t o = 0;
            const char *c = line + 1;
            while (*c == ' ') c++;
            for (; *c && o + 8 < sizeof row; c++) {
                if (*c == '|') {
                    while (o && row[o - 1] == ' ') o--;
                    if (c[1]) { memcpy(row + o, "  · ", 5); o += 5; }
                    while (c[1] == ' ') c++;
                } else {
                    row[o++] = *c;
                }
            }
            row[o] = 0;
            memcpy(line, row, o + 1);
            fg = T->text;
        }
        /* wrap */
        const char *b = body;
        int first = 1;
        do {
            int maxw = width - x - 1, cols = 0, k = 0, last_sp = -1, cut = 0;
            while (b[k]) {
                if (b[k] == ' ') last_sp = k;
                if (((unsigned char)b[k] & 0xC0) != 0x80) cols++;
                if (cols > maxw) { cut = last_sp > 0 ? last_sp : k; break; }
                k++;
            }
            if (!cut) cut = k;
            if (in_code) for (int xx = 0; xx < width; xx++) { wset_rgb(pad, fg, bg); mvwaddch(pad, y, xx, ' '); }
            wmove(pad, y, first ? x : x + 2);
            int code = 0;
            for (int i = 0; i < cut;) {
                size_t adv;
                wint_t cp = utf8_decode((const unsigned char *)b + i, (size_t)(cut - i), &adv);
                if (cp == '`' && !in_code) { code = !code; i += (int)adv; continue; }
                if (cp == '*' && b[i + 1] == '*' && !in_code) { a ^= A_BOLD; i += 2; continue; }
                wattrset(pad, a);
                wset_rgb(pad, code ? T->sy[SY_STRING] : fg, code ? T->panel2 : bg);
                waddch(pad, cp);
                i += (int)adv;
            }
            b += cut;
            while (*b == ' ') b++;
            y++;
            first = 0;
        } while (*b && y < cap);
        if (line[0] == '#') a = A_NORMAL;
    }
    *nlines = y;
    return pad;
}

static void viewer_run_pad(const char *title, WINDOW *pad, int lines, int width) {
    Viewer v = { title, pad, lines, 0, width, "" };
    Popup *p = popup_center(imin(LINES - 2, lines + 3), width + 5, ANIM_RISE, viewer_draw, &v);
    for (;;) {
        Ev ev;
        next_event(&ev);
        int rows = p->h - 2;
        if (ev.type == EV_KEY) {
            int k = ev.key;
            if (k == KEY_ESC || k == KEY_ENTER || k == 'q') break;
            if (k == KEY_UP) v.top--;
            else if (k == KEY_DOWN) v.top++;
            else if (k == KEY_PPAGE) v.top -= rows - 1;
            else if (k == KEY_NPAGE || k == ' ') v.top += rows - 1;
            else if (k == KEY_HOME) v.top = 0;
            else if (k == KEY_END) v.top = v.lines;
            else if (k >= KEY_F(1) && k <= KEY_F(12)) { ungetch(k); break; }
        } else if (ev.type == EV_CHAR) {
            if (ev.ch == 'q') break;
            if (ev.ch == ' ') v.top += rows - 1;
            if (ev.ch == 'j') v.top++;
            if (ev.ch == 'k') v.top--;
        } else if (ev.type == EV_MOUSE) {
            if (ev.m.bstate & MEV_WHEEL_UP) v.top -= 3;
            else if (ev.m.bstate & MEV_WHEEL_DOWN) v.top += 3;
            else if ((ev.m.bstate & BUTTON1_PRESSED) && !wenclose(p->win, ev.m.y, ev.m.x)) break;
        }
        v.top = iclamp(v.top, 0, imax(0, v.lines - rows));
    }
    popup_free(p);
    delwin(pad);
}

static void viewer_run(const char *title, const char *text) {
    int width = imin(COLS - 8, 100);
    int lines;
    WINDOW *pad = text_to_pad(text, width, &lines);
    viewer_run_pad(title, pad, lines, width);
}

/* ================================================================== */
/* Files                                                               */
/* ================================================================== */
static void set_title(void) {
    char t[PATH_MAX + 64];
    snprintf(t, sizeof t, "%s%s — %s", doc_dirty() ? "● " : "", doc_title(), APP_NAME);
    tui_title(t);
}

static void doc_reset_state(void) {
    hist_clear(UNDO, &undo_n);
    hist_clear(REDO, &redo_n);
    undo_break = 1;
    g_manual_scroll = 0;
    D.row = D.col = D.top = D.left = 0;
    D.want_x = -1;
    sel_clear();
    D.gen++;
    D.version = D.saved_version = ++vcounter;
    memset(&ENG, 0, sizeof ENG);
    eng_seq++;
    LSgen = -1;
}

static int load_file(const char *path) {
    char abs[PATH_MAX];
    path_abs(path, abs, sizeof abs);
    if (!is_film_path(abs)) {
        msg(MSG_ERR, "%s is not a .film storyboard", path_base(abs));
        bell();
        return 0;
    }
    size_t len;
    char *data = read_file(abs, &len);
    if (!data) {
        if (errno == ENOENT) {
            /* a new file: start empty under that name */
            buf_reset(&D.buf);
            scopy(D.path, sizeof D.path, abs);
            D.lang = lang_for_path(abs);
            D.crlf = 0;
            D.mtime = 0;
            doc_reset_state();
            msg(MSG_INFO, "New file %s", path_base(abs));
            media_scan();
            return 1;
        }
        msg(MSG_ERR, "Cannot open %s: %s", abs, strerror(errno));
        bell();
        return 0;
    }
    if (memchr(data, 0, len)) {
        free(data);
        msg(MSG_ERR, "%s looks like a binary file", path_base(abs));
        bell();
        return 0;
    }
    buf_from_utf8(&D.buf, data, len, &D.crlf);
    free(data);
    scopy(D.path, sizeof D.path, abs);
    D.lang = lang_for_path(abs);
    struct stat st;
    D.mtime = stat(abs, &st) == 0 ? st.st_mtime : 0;
    doc_reset_state();
    for (int i = 0; i < NRECENT; i++)
        if (!strcmp(RECENT[i].path, abs)) {
            D.row = iclamp(RECENT[i].row, 0, D.buf.count - 1);
            D.col = iclamp(RECENT[i].col, 0, D.buf.lines[D.row].len);
            D.top = imax(0, D.row - 5);
        }
    recent_touch(abs, D.row, D.col);
    media_scan();
    msg(MSG_OK, "Opened %s · %d lines%s", path_base(abs), D.buf.count, D.crlf ? " · CRLF" : "");
    if (D.lang == LANG_FILM && S.live_check) g_check_due = now_ms() + 50;
    set_title();
    sfx(SFX_OPEN);
    return 1;
}

static int write_file(const char *path) {
    char abs[PATH_MAX], tmp[PATH_MAX + 16], dir[PATH_MAX];
    path_abs(path, abs, sizeof abs);
    path_dir(abs, dir, sizeof dir);
    if (!dir_exists(dir)) mkdirs(dir);
    snprintf(tmp, sizeof tmp, "%s.vte~", abs);
    size_t len;
    char *data = buf_to_utf8(&D.buf, D.crlf, &len);
    FILE *f = fopen(tmp, "wb");
    int ok = f && fwrite(data, 1, len, f) == len;
    if (f && fclose(f)) ok = 0;
    free(data);
    struct stat st;
    if (ok && stat(abs, &st) == 0) chmod(tmp, st.st_mode & 07777);
    if (ok && rename(tmp, abs) != 0) ok = 0;
    if (!ok) {
        unlink(tmp);
        msg(MSG_ERR, "Cannot write %s: %s", abs, strerror(errno));
        toast(MSG_ERR, "Save failed\n%s", strerror(errno));
        bell();
        return 0;
    }
    int lang_was = D.lang;
    scopy(D.path, sizeof D.path, abs);
    D.lang = lang_for_path(abs);
    if (D.lang != lang_was) { LSgen = -1; D.gen++; }
    D.saved_version = D.version;
    D.mtime = stat(abs, &st) == 0 ? st.st_mtime : 0;
    recent_touch(abs, D.row, D.col);
    msg(MSG_OK, "Saved %s · %d lines", path_base(abs), D.buf.count);
    sfx(SFX_SAVE);
    set_title();
    return 1;
}

static int save_as(void) {
    FormField ff[1];
    memset(ff, 0, sizeof ff);
    ff[0].label = "Save to";
    ff[0].kind = FK_PATH;
    ff[0].width = 50;
    ff[0].hint = "path of the file · Ctrl+T completes";
    char dir[PATH_MAX];
    doc_dir(dir, sizeof dir);
    if (D.path[0]) path_rel(dir, D.path, ff[0].value, sizeof ff[0].value);
    else snprintf(ff[0].value, sizeof ff[0].value, "storyboard.film");
    if (!form_dialog("Save as", NULL, ff, 1, "Save")) return 0;
    char full[PATH_MAX * 2];
    if (ff[0].value[0] == '/' || ff[0].value[0] == '~') scopy(full, sizeof full, ff[0].value);
    else path_join(full, sizeof full, dir, ff[0].value);
    char abs[PATH_MAX];
    path_abs(full, abs, sizeof abs);
    if (file_exists(abs) && strcmp(abs, D.path)) {
        const char *b[] = { "Replace", "Cancel" };
        if (confirm("File exists", "A file with that name already exists. Replace it?", b, 2, 1, T->yellow) != 0) return 0;
    }
    return write_file(abs);
}

static int save(void) {
    if (!D.path[0]) return save_as();
    return write_file(D.path);
}

/* Ask about unsaved changes; returns 1 when it is fine to continue. */
static int maybe_save(const char *what) {
    if (!doc_dirty()) return 1;
    char text[256];
    snprintf(text, sizeof text, "%.120s has unsaved changes. Save them before you %.60s?", doc_title(), what);
    const char *b[] = { "Save", "Don't save", "Cancel" };
    int r = confirm("Unsaved changes", text, b, 3, 0, T->yellow);
    if (r == 0) return save();
    return r == 1;
}

static void new_doc(void) {
    if (!maybe_save("start a new file")) return;
    buf_reset(&D.buf);
    D.path[0] = 0;
    D.lang = LANG_FILM;
    D.crlf = 0;
    doc_reset_state();
    media_scan();
    set_title();
    msg(MSG_INFO, "New storyboard · F6 for templates and tutorials");
}

/* ---- file browser ----------------------------------------------------- */
static char browse_dir[PATH_MAX];

static int ent_cmp(const void *a, const void *b) {
    const PickItem *x = a, *y = b;
    if (x->kind != y->kind) return x->kind - y->kind;
    return strcasecmp(x->label, y->label);
}

static void browse_fill(Picker *pk) {
    pk->n = 0;
    char up[PATH_MAX];
    path_dir(browse_dir, up, sizeof up);
    if (strcmp(browse_dir, "/")) pick_add(pk, "../", "parent folder", up, 0, 0);
    DIR *d = opendir(browse_dir);
    int start = pk->n;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char full[PATH_MAX * 2];
            path_join(full, sizeof full, browse_dir, e->d_name);
            struct stat st;
            if (stat(full, &st)) continue;
            int isdir = S_ISDIR(st.st_mode);
            if (!isdir && !is_film_path(e->d_name)) continue;   /* only .film files */
            char label[PATH_MAX], desc[64];
            snprintf(label, sizeof label, "%s%s", e->d_name, isdir ? "/" : "");
            if (isdir) snprintf(desc, sizeof desc, "folder");
            else if (st.st_size < 1024) snprintf(desc, sizeof desc, "%ld B", (long)st.st_size);
            else if (st.st_size < 1 << 20) snprintf(desc, sizeof desc, "%.1f KB", st.st_size / 1024.0);
            else snprintf(desc, sizeof desc, "%.1f MB", st.st_size / 1048576.0);
            int l = lang_for_path(e->d_name);
            if (!isdir && l == LANG_FILM) strncat(desc, " · storyboard", sizeof desc - strlen(desc) - 1);
            pick_add(pk, label, desc, full, isdir ? 1 : (l == LANG_FILM ? 2 : 3), 0);
        }
        closedir(d);
    }
    qsort(pk->items + start, (size_t)(pk->n - start), sizeof(PickItem), ent_cmp);
}

static int browse_key(Picker *pk, Ev *ev) {
    if (ev->type == EV_KEY && ev->key == KEY_BACKSPACE && pk->filter.n == 0) {
        path_dir(browse_dir, browse_dir, sizeof browse_dir);
        browse_fill(pk);
        picker_rebuild(pk, 0);
        return 1;
    }
    if (ev->type == EV_KEY && ev->key == KEY_ENTER && pk->filter.n) {
        /* a typed path that does not match an entry opens/creates it */
        char q[PATH_MAX];
        le_get(&pk->filter, q, sizeof q);
        if (!pk->nvis || strchr(q, '/')) {
            char full[PATH_MAX * 2];
            if (q[0] == '/' || q[0] == '~') scopy(full, sizeof full, q);
            else path_join(full, sizeof full, browse_dir, q);
            path_abs(full, (char *)pk->ctx, PATH_MAX);
            if (dir_exists((char *)pk->ctx)) {
                scopy(browse_dir, sizeof browse_dir, (char *)pk->ctx);
                ((char *)pk->ctx)[0] = 0;
                pk->filter.n = pk->filter.caret = 0;
                browse_fill(pk);
                picker_rebuild(pk, 0);
                return 1;
            }
            return 3;
        }
    }
    return 0;
}

static void open_browser(void) {
    if (!maybe_save("open another file")) return;
    if (!browse_dir[0]) doc_dir(browse_dir, sizeof browse_dir);
    char typed[PATH_MAX] = "";
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Open";
    pk.placeholder = "filter, or type a path and press Enter";
    pk.footer = " Enter open · Backspace parent folder · Esc close ";
    pk.on_key = browse_key;
    pk.ctx = typed;
    pk.start_sel = -1;
    browse_fill(&pk);
    for (;;) {
        char title[PATH_MAX + 16];
        snprintf(title, sizeof title, "Open · %s", browse_dir);
        pk.title = title;
        int i = picker_run(&pk, 96, 26);
        if (typed[0]) { load_file(typed); break; }
        if (i < 0) break;
        PickItem *it = &pk.items[i];
        if (it->kind <= 1) {
            path_abs(it->value, browse_dir, sizeof browse_dir);
            pk.filter.n = pk.filter.caret = 0;
            browse_fill(&pk);
            continue;
        }
        load_file(it->value);
        break;
    }
    picker_free(&pk);
}

static void open_recent(void) {
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Open recent";
    pk.start_sel = -1;
    for (int i = 0; i < NRECENT; i++) {
        if (!is_film_path(RECENT[i].path)) continue;
        char dir[PATH_MAX], desc[PATH_MAX + 32];
        path_dir(RECENT[i].path, dir, sizeof dir);
        snprintf(desc, sizeof desc, "%s · line %d", dir, RECENT[i].row + 1);
        pick_add(&pk, path_base(RECENT[i].path), desc, RECENT[i].path, file_exists(RECENT[i].path) ? 0 : 1, i);
    }
    int i = picker_run(&pk, 96, 20);
    if (i >= 0 && maybe_save("open another file")) load_file(pk.items[i].value);
    picker_free(&pk);
}

/* ================================================================== */
/* Navigation                                                          */
/* ================================================================== */
static void goto_line(int line, int col) {
    sel_clear();
    g_manual_scroll = 0;
    D.row = iclamp(line, 0, D.buf.count - 1);
    D.col = iclamp(col, 0, D.buf.lines[D.row].len);
    D.want_x = -1;
    undo_break = 1;
    vl_build(LY.tw);
    int cv = vl_of(D.row, D.col);
    if (cv < D.top || cv >= D.top + LY.th) D.top = imax(0, cv - LY.th / 3);
    g_redraw = 1;
}

static void goto_scene(int i) {
    scenes_parse();
    if (i < 0 || i >= LSn) return;
    const Line *l = &D.buf.lines[LS[i].line];
    goto_line(LS[i].line, line_indent(l));
    msg(MSG_INFO, "Scene %d · %s", i + 1, LS[i].title[0] ? LS[i].title : "(untitled)");
}

static void scene_step(int dir) {
    scenes_parse();
    if (!LSn) { bell(); return; }
    int cur = scene_at_row(D.row);
    int target = dir > 0 ? cur + 1 : (cur >= 0 && LS[cur].line < D.row ? cur : cur - 1);
    if (target < 0 || target >= LSn) { bell(); return; }
    goto_scene(target);
}

static void goto_dialog(void) {
    FormField ff[2];
    memset(ff, 0, sizeof ff);
    char hint[64];
    snprintf(hint, sizeof hint, "1 – %d", D.buf.count);
    ff[0].label = "Line";
    ff[0].kind = FK_INT;
    ff[0].lo = 1;
    ff[0].hi = D.buf.count;
    ff[0].hint = hint;
    ff[0].width = 12;
    snprintf(ff[0].value, sizeof ff[0].value, "%d", D.row + 1);
    ff[1].label = "Column";
    ff[1].kind = FK_INT;
    ff[1].lo = 1;
    ff[1].hi = 100000;
    ff[1].optional = 1;
    ff[1].hint = "optional";
    if (!form_dialog("Go to line", NULL, ff, 2, "Go")) return;
    int col = ff[1].value[0] ? atoi(ff[1].value) - 1 : 0;
    int row = atoi(ff[0].value) - 1;
    goto_line(row, line_col_at(&D.buf.lines[iclamp(row, 0, D.buf.count - 1)], col));
}

static void scene_picker(void) {
    scenes_parse();
    if (!LSn) { msg(MSG_WARN, "No scenes in this storyboard"); bell(); return; }
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Go to scene";
    pk.start_sel = imax(0, scene_at_row(D.row));
    for (int i = 0; i < LSn; i++) {
        double s0, l;
        scene_times(i, &s0, &l);
        char label[200], desc[200], tm[32];
        fmt_time(s0, tm, sizeof tm);
        snprintf(label, sizeof label, "%2d  %s", i + 1, LS[i].title[0] ? LS[i].title : "(untitled)");
        snprintf(desc, sizeof desc, "%s · %.2fs · line %d%s", tm, l, LS[i].line + 1, LS[i].narr ? " · say" : "");
        PickItem *it = pick_add(&pk, label, desc, "", 0, i);
        if (LS[i].has_color) it->swatch = LS[i].c0 ? LS[i].c0 : 1;
    }
    int i = picker_run(&pk, 90, 22);
    if (i >= 0) goto_scene(pk.items[i].idx);
    picker_free(&pk);
}

/* ================================================================== */
/* Find & replace                                                      */
/* ================================================================== */
static int find_from(int row, int col, int dir) {
    if (!FB.find.n) return 0;
    int n = D.buf.count;
    for (int k = 0; k <= n; k++) {
        int r = ((row + dir * k) % n + n) % n;
        const Line *l = &D.buf.lines[r];
        if (dir > 0) {
            for (int c = k == 0 ? col : 0; c + FB.find.n <= l->len; c++)
                if (find_at(l, c)) { sel_set(r, c, r, c + FB.find.n); goto_line(r, c + FB.find.n); D.sel = 1; return 1; }
        } else {
            for (int c = k == 0 ? col : l->len - FB.find.n; c >= 0; c--)
                if (find_at(l, c)) { sel_set(r, c, r, c + FB.find.n); goto_line(r, c + FB.find.n); D.sel = 1; return 1; }
        }
    }
    return 0;
}

static void find_next(int dir) {
    if (!FB.find.n) { bell(); return; }
    int r = D.row, c = D.col;
    if (sel_active() && dir < 0) {
        int sr, sc, er, ec;
        sel_bounds(&sr, &sc, &er, &ec);
        r = sr;
        c = sc - 1;
        if (c < 0) { r = (r + D.buf.count - 1) % D.buf.count; c = D.buf.lines[r].len - FB.find.n; }
    }
    int sr0 = D.row;
    if (!find_from(r, c, dir)) { msg(MSG_WARN, "No matches"); bell(); }
    else {
        D.sel = 1;
        sel_set(D.row, D.col - FB.find.n, D.row, D.col);
        if ((dir > 0 && D.row < sr0) || (dir < 0 && D.row > sr0)) { msg(MSG_INFO, "Search wrapped"); tui_flash(); }
    }
    find_count();
}

static void find_open(int replace) {
    FB.open = 1;
    FB.replace = replace;
    FB.focus = 0;
    if (sel_active()) {
        int sr, sc, er, ec;
        sel_bounds(&sr, &sc, &er, &ec);
        if (sr == er) {
            int n;
            wint_t *w = buf_range_text(&D.buf, sr, sc, er, ec, &n);
            FB.find.n = imin(n, 500);
            memcpy(FB.find.s, w, sizeof(wint_t) * (size_t)FB.find.n);
            FB.find.caret = FB.find.n;
            free(w);
        }
    }
    find_count();
    g_redraw = 1;
}

static int replace_current(void) {
    if (!sel_active()) return 0;
    int sr, sc, er, ec;
    sel_bounds(&sr, &sc, &er, &ec);
    if (sr != er || ec - sc != FB.find.n || !find_at(&D.buf.lines[sr], sc)) return 0;
    doc_insert(FB.repl.s, FB.repl.n, HK_BULK);
    return 1;
}

static void replace_all(void) {
    if (!FB.find.n) return;
    edit_begin(HK_BULK);
    int count = 0;
    for (int r = 0; r < D.buf.count; r++) {
        Line *l = &D.buf.lines[r];
        for (int c = 0; c + FB.find.n <= l->len; c++) {
            if (!find_at(l, c)) continue;
            line_delete_n(l, c, FB.find.n);
            line_insert_n(l, c, FB.repl.s, FB.repl.n);
            c += FB.repl.n - 1;
            count++;
        }
    }
    sel_clear();
    doc_clamp();
    edit_end();
    msg(count ? MSG_OK : MSG_WARN, "Replaced %d occurrence%s", count, count == 1 ? "" : "s");
    if (count) toast(MSG_OK, "Replaced %d occurrence%s\nCtrl+Z undoes them all", count, count == 1 ? "" : "s");
}

/* ================================================================== */
/* Insert helpers (context-aware like the browser editor)              */
/* ================================================================== */
/* Insert `text` as a new line after the caret line, indented for its context. */
static void insert_command(const char *text) {
    int project = !strncmp(text, "music", 5) || !strncmp(text, "subtitle", 8) || !strncmp(text, "font", 4) ||
                  !strncmp(text, "canvas", 6) || !strncmp(text, "captions", 8);
    scenes_parse();
    int in_scene = scene_at_row(D.row) >= 0;
    if (!project && !in_scene && LSn > 0) {
        /* scene commands need a scene: put it at the top of the first one */
        D.row = LS[0].line;
        D.col = D.buf.lines[D.row].len;
        in_scene = 1;
    }
    edit_begin(HK_BULK);
    sel_clear();
    int at = D.buf.lines[D.row].len ? D.row + 1 : D.row;
    if (at != D.row) buf_insert_lines(&D.buf, at, 1);
    Line *l = &D.buf.lines[at];
    l->len = 0;
    if (!project && in_scene) {
        wint_t sp[8];
        for (int i = 0; i < S.tabw; i++) sp[i] = ' ';
        line_insert_n(l, 0, sp, S.tabw);
    }
    int n;
    wint_t *w = utf8_to_wtext(text, &n);
    line_insert_n(l, l->len, w, n);
    free(w);
    D.row = at;
    D.col = l->len;
    edit_end();
    undo_break = 1;
}

/* The nearest command above the caret (voice-fx / sound-fx / music-fx). */
static void previous_command(char *out, size_t n) {
    out[0] = 0;
    for (int r = D.row; r >= 0; r--) {
        const Line *l = &D.buf.lines[r];
        int i = line_indent(l);
        if (i >= l->len || l->chars[i] == '#') continue;
        line_first_word(l, out, n);
        return;
    }
}

/* Add a scene after the caret's scene; its title is selected for typing. */
static void insert_scene(void) {
    scenes_parse();
    int cur = scene_at_row(D.row);
    int at = D.buf.count;                       /* the new scene goes before row `at` */
    if (cur >= 0 && cur + 1 < LSn) at = LS[cur + 1].line;
    else if (cur < 0 && LSn > 0) at = LS[0].line;
    int floor = cur >= 0 ? LS[cur].line : 0;
    while (at > floor + 1 && D.buf.lines[at - 1].len == 0) at--;   /* skip trailing blank lines */
    int num = cur + 2;
    char title[32], text[256], pad[16] = "";
    snprintf(title, sizeof title, "Scene %d", num);
    for (int i = 0; i < S.tabw && i < 8; i++) strcat(pad, " ");
    snprintf(text, sizeof text, "\n\nscene \"%s\" 3s\n%sbg #1a2b3c\n%stext \"%s\" size=40", title, pad, pad, title);
    edit_begin(HK_BULK);
    sel_clear();
    int n, r = imax(0, at - 1), c = D.buf.lines[r].len;
    const char *src = text;
    if (at == 0 || (D.buf.count == 1 && D.buf.lines[0].len == 0)) { src = text + 2; r = 0; c = D.buf.lines[0].len; }
    wint_t *w = utf8_to_wtext(src, &n);
    buf_insert_text(&D.buf, &r, &c, w, n);
    free(w);
    int head = r - 2;
    edit_end();
    sel_set(head, 7, head, 7 + (int)strlen(title));
    undo_break = 1;
    msg(MSG_OK, "Added scene %d · type to rename it", num);
}

static void effects_picker(void) {
    if (!vt_ok) { msg(MSG_ERR, "vidterminal.py not found · set its path in Settings (F12)"); bell(); return; }
    catalog_request();
    if (!FXn) {
        /* wait briefly for the catalogue, keeping the UI alive */
        msg(MSG_BUSY, "Loading the effects catalogue…");
        double t0 = now_ms();
        while (fx_loading && now_ms() - t0 < 8000) {
            jobs_poll();
            if (g_redraw) { g_redraw = 0; render_frame(); }
            napms(20);
        }
        if (!FXn) {
            const char *e = JOBS[JOB_CATALOG].err;
            msg(MSG_ERR, "Could not load effects%s%s", e && *e ? ": " : "", e && *e ? e : "");
            bell();
            return;
        }
        g_msg[0] = 0;
    }
    char prev[32];
    previous_command(prev, sizeof prev);
    const char *audio_cmd = !strcmp(prev, "say") || !strcmp(prev, "voice-fx") ? "voice-fx"
                          : !strcmp(prev, "music") || !strcmp(prev, "music-fx") ? "music-fx" : "sound-fx";
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Effects & transitions";
    pk.start_sel = -1;
    pk.footer = " Enter inserts below the caret · audio effects follow say/music/sound ";
    static const char *groups[][2] = {
        { "video", "VIDEO EFFECTS · effect" }, { "transition", "TRANSITIONS · transition" },
        { "overlay", "OVERLAY EFFECTS · overlay-fx" }, { "audio", "AUDIO EFFECTS" },
    };
    for (int g = 0; g < 4; g++) {
        char h[96];
        snprintf(h, sizeof h, "%s%s%s", groups[g][1], g == 3 ? " · " : "", g == 3 ? audio_cmd : "");
        pick_header(&pk, h);
        for (int i = 0; i < FXn; i++) {
            Effect *e = &FX[i];
            if (strcmp(e->kind, groups[g][0])) continue;
            const char *cmd = g == 0 ? "effect" : g == 1 ? "transition" : g == 2 ? "overlay-fx" : audio_cmd;
            char value[600];
            snprintf(value, sizeof value, "%s %s%s%s", cmd, e->name, e->params[0] ? " " : "", e->params);
            pick_add(&pk, e->name, e->detail, value, g, i);
        }
    }
    int i = picker_run(&pk, 104, 28);
    if (i >= 0) {
        insert_command(pk.items[i].value);
        msg(MSG_OK, "Inserted: %s", pk.items[i].value);
    }
    picker_free(&pk);
}

/* Media picker: Space previews WAV files through the ALSA mixer. */
static int media_key(Picker *pk, Ev *ev) {
    if (!(ev->type == EV_CHAR && ev->ch == ' ' && pk->filter.n == 0) &&
        !(ev->type == EV_KEY && ev->key == CTL('p')))
        return 0;
    ITEM *it = pk->menu ? current_item(pk->menu) : NULL;
    PickItem *pi = it ? item_userptr(it) : NULL;
    if (!pi || pi->idx < 0) return 1;
    if (tui_wav_active(0)) { tui_wav_stop(0); snprintf(pk->detail, sizeof pk->detail, "■ stopped"); return 1; }
    const Media *m = &MEDIA[pi->idx];
    if (m->type != MT_AUDIO || strcasecmp(strrchr(m->rel, '.'), ".wav")) {
        snprintf(pk->detail, sizeof pk->detail, "Preview plays .wav files");
        return 1;
    }
    if (!sound_ready()) { snprintf(pk->detail, sizeof pk->detail, "No audio device (ALSA unavailable)"); return 1; }
    char dir[PATH_MAX], full[PATH_MAX * 2];
    doc_dir(dir, sizeof dir);
    path_join(full, sizeof full, dir, m->rel);
    long frames;
    int rate;
    if (!wav_load(full, &frames, &rate)) { snprintf(pk->detail, sizeof pk->detail, "Unsupported WAV encoding"); return 1; }
    tui_wav_play(0, wav_samples, frames, rate, 0, 0.9f);
    snprintf(pk->detail, sizeof pk->detail, "♪ playing %.200s · %.1fs · Space stops", path_base(m->rel), (double)frames / rate);
    return 1;
}

static void media_picker(int preselect) {
    media_scan();
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Media";
    pk.start_sel = -1;
    pk.on_key = media_key;
    pk.footer = " Enter insert · Space preview .wav · Esc close ";
    static const char *cmds[][2] = {
        { "image", "overlay" }, { "video", "overlay-video" }, { "sound", "music" },
        { "subtitle", NULL }, { "font", NULL }, { "effect lut file=", NULL },
    };
    static const char *heads[] = { "IMAGES", "VIDEO", "AUDIO", "SUBTITLES", "FONTS", "COLOUR LOOKS" };
    for (int t = 0; t <= MT_LUT; t++) {
        int any = 0;
        for (int i = 0; i < MEDIAn; i++) if (MEDIA[i].type == t) any = 1;
        if (!any) continue;
        pick_header(&pk, heads[t]);
        for (int i = 0; i < MEDIAn; i++) {
            if (MEDIA[i].type != t) continue;
            for (int k = 0; k < 2 && cmds[t][k]; k++) {
                char label[PATH_MAX + 32], value[PATH_MAX + 64], size[48];
                const char *cmd = cmds[t][k];
                snprintf(label, sizeof label, "%-13s %s", cmd[strlen(cmd) - 1] == '=' ? "effect lut" : cmd, MEDIA[i].rel);
                if (cmd[strlen(cmd) - 1] == '=') snprintf(value, sizeof value, "%s\"%s\"", cmd, MEDIA[i].rel);
                else snprintf(value, sizeof value, "%s \"%s\"", cmd, MEDIA[i].rel);
                if (MEDIA[i].size < 1 << 20) snprintf(size, sizeof size, "%.1f KB", MEDIA[i].size / 1024.0);
                else snprintf(size, sizeof size, "%.1f MB", MEDIA[i].size / 1048576.0);
                pick_add(&pk, label, size, value, t, i);
                if (i == preselect && k == 0 && pk.start_sel < 0) pk.start_sel = pk.n - 1;
            }
        }
    }
    if (!pk.n) {
        char dir[PATH_MAX];
        doc_dir(dir, sizeof dir);
        msg(MSG_WARN, "No media found next to the storyboard (%s)", dir);
        toast(MSG_WARN, "No media files yet\nPut images, video or audio next to the .film");
        picker_free(&pk);
        return;
    }
    int i = picker_run(&pk, 100, 26);
    tui_wav_stop(0);
    if (i >= 0) {
        insert_command(pk.items[i].value);
        msg(MSG_OK, "Inserted: %s", pk.items[i].value);
    }
    picker_free(&pk);
}

static void color_picker(void) {
    static const struct { const char *name; uint32_t c; } PALETTE[] = {
        { "Night", 0x101827 }, { "Deep indigo", 0x39376A }, { "Ink", 0x121629 }, { "Plum", 0x422D74 },
        { "Teal", 0x133C45 }, { "Ocean", 0x18304A }, { "Navy", 0x182C50 }, { "Slate", 0x273C60 },
        { "Forest", 0x0F2A1D }, { "Moss", 0x2F4A2A }, { "Ember", 0x441E1E }, { "Rust", 0x6B2B2B },
        { "Sand", 0xC2A878 }, { "Paper", 0xF4F1EA }, { "Coral", 0xFF7A6B }, { "Sky", 0x60B4FF },
        { "Violet", 0xA78BFA }, { "Mint", 0x6EE7A0 }, { "Gold", 0xF2BE5A }, { "Charcoal", 0x222222 },
    };
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Colour";
    pk.start_sel = -1;
    pk.footer = " Enter inserts a bg line · the swatch shows the colour ";
    for (int i = 0; i < ARRAY_LEN(PALETTE); i++) {
        char hex[16], val[32];
        snprintf(hex, sizeof hex, "#%06X", PALETTE[i].c);
        snprintf(val, sizeof val, "bg %s", hex);
        PickItem *it = pick_add(&pk, PALETTE[i].name, hex, val, 0, i);
        it->swatch = PALETTE[i].c ? PALETTE[i].c : 1;
    }
    int i = picker_run(&pk, 60, 26);
    if (i >= 0) insert_command(pk.items[i].value);
    picker_free(&pk);
}

/* ================================================================== */
/* Templates and tutorials                                             */
/* ================================================================== */
typedef struct { const char *title; const char *intro; const char *script; } Lesson;

static const Lesson LESSONS[] = {
    { "Your first storyboard",
      "A .film script becomes a video. Start with a canvas, then describe scenes. A scene is one "
      "shot: inside it you paint backgrounds, titles, images, effects and audio.\n\n"
      "Press Enter to load the example, then F5 to render it to an MP4.",
      "# Lesson 1 — your first storyboard\ncanvas 960x540\n\nscene \"Hello, world\" 3s\n  bg #101827\n"
      "  text \"Welcome to Vidterminal\" size=42\n" },
    { "Scenes & timing",
      "Each scene is a shot. Give it a duration on the scene line (2.5s) or let it fit its "
      "narration. canvas sets the resolution, fps the frame rate and export 720p re-encodes to a "
      "publish-ready size. Watch the timeline strip above the status bar grow as you add scenes.",
      "# Lesson 2 — scenes & timing\ncanvas 960x540\nfps 30\n\nscene \"First shot\" 2.5s\n"
      "  gradient #101827 #39376A\n\nscene \"Second shot\" 2.5s\n  bg #133C45\n\n"
      "scene \"Third shot\" 2.5s\n  bg #18304A\n" },
    { "Text & gradients",
      "text draws a title on the scene; gradient paints a two-colour backdrop. Positions are "
      "fractions of the frame (x, y), so y=0.35 is a third of the way down. Colour literals are "
      "previewed right in the editor.",
      "# Lesson 3 — text & gradients\ncanvas 960x540\n\nscene \"Titles\" 3s\n  gradient #0d1117 #39376A\n"
      "  text \"Made in the terminal\" size=44 y=0.35\n  text \"by you\" size=22 color=#9aa7c0 y=0.55\n" },
    { "Effects & transitions",
      "effect styles the picture; transition blends a scene into the next and sits before the next "
      "scene starts. Press F7 for the full catalogue with every parameter and its range.",
      "# Lesson 4 — effects & transitions\ncanvas 960x540\n\nscene \"Opening\" 3s\n"
      "  gradient #441e1e #6b2b2b\n  effect vignette\n  transition fade 400ms\n\n"
      "scene \"After the cut\" 3s\n  bg #1a2b3c\n  effect noise\n  transition wipe-left 400ms\n\n"
      "scene \"Final\" 3s\n  bg #0f2a1d\n  effect vignette\n" },
    { "Media, audio & captions",
      "Put images, clips, audio, .srt and fonts next to your .film file (or in media/). Press F4 to "
      "insert them; Space previews .wav sounds. Short clips hold their last frame; add audio=true to "
      "keep a video's sound.",
      "# Lesson 5 — media, audio & captions\ncanvas 960x540\n\nscene \"Bring your media\" 3s\n"
      "  bg #101827\n  # image \"media/wallpaper.png\"\n  # video \"media/clip.mp4\" audio=true\n"
      "  # sound \"media/hit.wav\" at=500ms\n  caption 500ms 2.5s \"[Captions are burned or soft]\"\n"
      "  text \"Press F4 to insert media\" size=26\n" },
    { "Narration",
      "say turns text into speech with Supertonic (desktop only). Without a duration a narrated "
      "scene fits its speech; voice-fx shapes the voice. captions auto adds subtitles from it.",
      "# Lesson 6 — narration\ncanvas 960x540\ncaptions auto\nlang en\n\nscene \"Hello from Vidterminal\"\n"
      "  say \"A few lines of text become a narrated video.\"\n  transition wipe-left 300ms\n\n"
      "scene \"Bonjour !\"\n  bg #273C60\n  say \"Vous pouvez aussi choisir la langue.\" lang=fr voice=F2\n"
      "  voice-fx fade-out duration=200ms\n" },
    { "Render & share",
      "F5 renders in the background while you keep editing; the status bar shows progress and F9 "
      "the live log. F2 jumps straight to a problem, and the scenes panel (F8) shows timings as "
      "the engine computes them.",
      "# Lesson 7 — render & share\ncanvas 960x540\nexport 720p\n\nscene \"That's a wrap\" 3s\n"
      "  gradient #0d1117 #39376A\n  text \"You rendered your first film\" size=38\n  effect vignette\n" },
};
#define NLESSONS ARRAY_LEN(LESSONS)

typedef struct { int idx; TUI_Animator type; } TutState;

static void tutorial_draw(Popup *p) {
    TutState *ts = p->data;
    const Lesson *l = &LESSONS[ts->idx];
    char title[160];
    snprintf(title, sizeof title, "Lesson %d/%d — %s", ts->idx + 1, NLESSONS, l->title);
    popup_frame(p, title, T->accent2);
    /* progress dots */
    int x = p->w - 2 - NLESSONS * 2;
    for (int i = 0; i < NLESSONS; i++)
        wtext(p->win, 1, x + i * 2, i == ts->idx ? "●" : "○", i == ts->idx ? T->accent2 : T->dim, T->panel, A_NORMAL);
    /* word-wrapped intro, revealed with the typewriter effect */
    char lines[16][256];
    int nl = 0;
    const char *s = l->intro;
    int width = p->w - 6;
    while (*s && nl < 16) {
        if (*s == '\n') { lines[nl++][0] = 0; s++; continue; }
        int k = 0, cols = 0, last = -1, cut = 0;
        while (s[k] && s[k] != '\n') {
            if (s[k] == ' ') last = k;
            if (((unsigned char)s[k] & 0xC0) != 0x80) cols++;
            if (cols > width) { cut = last > 0 ? last : k; break; }
            k++;
        }
        if (!cut) cut = k;
        snprintf(lines[nl++], 256, "%.*s", cut, s);
        s += cut;
        if (*s == ' ') s++;
        if (*s == '\n') s++;
    }
    float prog = S.animations ? tui_animator_progress(&ts->type) : 1.0f;
    int total = 0;
    for (int i = 0; i < nl; i++) total += (int)strlen(lines[i]) + 1;
    float done = prog * (float)total;
    wattrset(p->win, A_NORMAL);
    wset_rgb(p->win, T->text, T->panel);
    for (int i = 0; i < nl; i++) {
        int len = (int)strlen(lines[i]) + 1;
        float pp = done >= len ? 1.0f : done <= 0 ? 0.0f : done / (float)len;
        done -= (float)len;
        if (lines[i][0]) typewriter(p->win, 3 + i, 3, lines[i], pp, T->panel);
    }
    /* script preview */
    int y = 4 + nl;
    wattrset(p->win, A_NORMAL);
    wset_rgb(p->win, T->border, T->panel);
    mvwhline_set(p->win, y++, 2, WACS_HLINE, p->w - 4);
    const char *sc = l->script;
    while (*sc && y < p->h - 1) {
        size_t n = strcspn(sc, "\n");
        char line[256];
        snprintf(line, sizeof line, "%.*s", (int)imin((int)n, 255), sc);
        wtext_fit(p->win, y++, 3, p->w - 6, line, line[0] == '#' ? T->sy[SY_COMMENT] : T->sy[SY_COMMAND],
                  T->panel, line[0] == '#' ? A_ITALIC : A_NORMAL);
        sc += n;
        if (*sc) sc++;
    }
    popup_footer(p, " Enter load this lesson · ←/→ switch · Esc close ");
}

static void tutorial_run(int start) {
    TutState ts;
    ts.idx = iclamp(start, 0, NLESSONS - 1);
    tui_animator_init_eased(&ts.type, 1400, false, false, tui_ease_quad_out);
    animate_for(1500);
    Popup *p = popup_center(26, 78, ANIM_DROP, tutorial_draw, &ts);
    int load = 0;
    for (;;) {
        Ev ev;
        next_event(&ev);
        int prev = ts.idx;
        if (ev.type == EV_KEY) {
            if (ev.key == KEY_ESC) break;
            if (ev.key == KEY_ENTER || ev.key == KEY_DOWN) { load = 1; break; }
            if (ev.key == KEY_LEFT || ev.key == KEY_PPAGE) ts.idx = (ts.idx + NLESSONS - 1) % NLESSONS;
            if (ev.key == KEY_RIGHT || ev.key == KEY_NPAGE || ev.key == '\t') ts.idx = (ts.idx + 1) % NLESSONS;
        } else if (ev.type == EV_CHAR) {
            if (ev.ch == 'n') ts.idx = (ts.idx + 1) % NLESSONS;
            if (ev.ch == 'p') ts.idx = (ts.idx + NLESSONS - 1) % NLESSONS;
        } else if (ev.type == EV_MOUSE && (ev.m.bstate & BUTTON1_PRESSED)) {
            if (!wenclose(p->win, ev.m.y, ev.m.x)) break;
            int y = ev.m.y, x = ev.m.x;
            wmouse_trafo(p->win, &y, &x, FALSE);
            if (x < p->w / 3) ts.idx = (ts.idx + NLESSONS - 1) % NLESSONS;
            else if (x > p->w * 2 / 3) ts.idx = (ts.idx + 1) % NLESSONS;
            else { load = 1; break; }
        }
        if (prev != ts.idx) { tui_animator_init_eased(&ts.type, 1400, false, false, tui_ease_quad_out); animate_for(1500); }
    }
    popup_free(p);
    if (!load) return;
    doc_set_text(LESSONS[ts.idx].script);
    D.lang = LANG_FILM;
    LSgen = -1;
    msg(MSG_OK, "Lesson %d/%d: %s · edit it, then F5 renders · Ctrl+Z restores your text", ts.idx + 1,
        NLESSONS, LESSONS[ts.idx].title);
}

static void on_template(Job *j) {
    if (!j->ok || !j->out[0]) {
        msg(MSG_ERR, "Template failed: %s", j->err[0] ? j->err : "no output");
        bell();
        return;
    }
    doc_set_text(j->out);
    D.lang = LANG_FILM;
    LSgen = -1;
    msg(MSG_OK, "Template \"%s\" loaded · Ctrl+Z restores your previous text", j->arg);
    toast(MSG_OK, "Template loaded\nCtrl+Z restores your previous text");
}

static void wizard(void);

static void templates_picker(void) {
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Templates & tutorials";
    pk.start_sel = -1;
    pick_header(&pk, "LEARN");
    pick_add(&pk, "Tutorial: guided lessons", "start here · 7 short lessons", "", 1, 0);
    for (int i = 0; i < NLESSONS; i++) {
        char l[160];
        snprintf(l, sizeof l, "  Lesson %d · %s", i + 1, LESSONS[i].title);
        pick_add(&pk, l, "", "", 1, i);
    }
    pick_header(&pk, "START FROM");
    pick_add(&pk, "New storyboard wizard", "canvas, scenes, colours, transitions", "", 2, 0);
    pick_add(&pk, "Quickstart template", "vidterminal template · two scenes", "quickstart", 3, 0);
    pick_add(&pk, "Narrated template", "vidterminal template --narrated · needs Supertonic", "narrated", 3, 1);
    pick_add(&pk, "Blank storyboard", "canvas + one scene", "", 4, 0);
    int i = picker_run(&pk, 80, 22);
    if (i >= 0) {
        PickItem it = pk.items[i];
        if (it.kind == 1) tutorial_run(it.idx);
        else if (it.kind == 2) wizard();
        else if (it.kind == 4) {
            doc_set_text("canvas 1280x720\nfps 30\n\nscene \"Untitled\" 3s\n  bg #101827\n");
            D.lang = LANG_FILM;
            msg(MSG_OK, "Blank storyboard · Ctrl+Z restores your previous text");
        } else if (!vt_ok) {
            msg(MSG_ERR, "vidterminal.py not found");
            bell();
        } else {
            char *args[6] = { "template", "--format", "film", NULL, NULL, NULL };
            if (it.idx == 1) args[3] = "--narrated";
            scopy(JOBS[JOB_TEMPLATE].arg, PATH_MAX, it.value);
            JOBS[JOB_TEMPLATE].on_done = on_template;
            JOBS[JOB_TEMPLATE].on_line = NULL;
            if (vt_run(JOB_TEMPLATE, args, NULL, NULL)) msg(MSG_BUSY, "Loading template…");
        }
    }
    picker_free(&pk);
}

static const char *EXPORTS[] = { "auto", "native", "720p", "1080p", "1440p", "2160p", NULL };
static const char *TRANSITIONS_BASIC[] = {
    "none", "fade", "dissolve", "fade-black", "wipe-left", "wipe-right", "slide-left", "slide-up",
    "circleopen", "radial", "zoom-in", "pixelize", NULL
};

static void wizard(void) {
    FormField ff[8];
    memset(ff, 0, sizeof ff);
    ff[0] = (FormField){ .label = "Title", .kind = FK_TEXT, .width = 40, .hint = "shown on the first scene" };
    snprintf(ff[0].value, PATH_MAX, "My film");
    ff[1] = (FormField){ .label = "Canvas", .kind = FK_REGEX, .regex = "^[0-9]{2,5}x[0-9]{2,5}$", .hint = "WIDTHxHEIGHT, e.g. 1280x720" };
    snprintf(ff[1].value, PATH_MAX, "1280x720");
    ff[2] = (FormField){ .label = "Frame rate", .kind = FK_INT, .lo = 1, .hi = 120, .hint = "frames per second, 1–120" };
    snprintf(ff[2].value, PATH_MAX, "30");
    ff[3] = (FormField){ .label = "Export", .kind = FK_ENUM, .choices = EXPORTS, .hint = "←/→ choose the output size" };
    snprintf(ff[3].value, PATH_MAX, "auto");
    ff[4] = (FormField){ .label = "Scenes", .kind = FK_INT, .lo = 1, .hi = 30, .hint = "how many scenes, 1–30" };
    snprintf(ff[4].value, PATH_MAX, "3");
    ff[5] = (FormField){ .label = "Seconds each", .kind = FK_NUM, .dlo = 0.5, .dhi = 120, .hint = "scene length in seconds" };
    snprintf(ff[5].value, PATH_MAX, "3");
    ff[6] = (FormField){ .label = "Background", .kind = FK_REGEX, .regex = "^#[0-9A-Fa-f]{6}$", .hint = "hex colour #RRGGBB" };
    snprintf(ff[6].value, PATH_MAX, "#101827");
    ff[7] = (FormField){ .label = "Transition", .kind = FK_ENUM, .choices = TRANSITIONS_BASIC, .hint = "←/→ between scenes" };
    snprintf(ff[7].value, PATH_MAX, "fade");
    if (!form_dialog("New storyboard", "Answer a few questions and get a ready-to-render script.", ff, 8, "Create")) return;
    if (!maybe_save("replace this text")) return;
    char *out = malloc(65536);
    size_t o = 0;
    int n = atoi(ff[4].value);
    uint32_t bg = (uint32_t)strtoul(ff[6].value + 1, NULL, 16);
    o += (size_t)snprintf(out + o, 65536 - o, "# %s\ncanvas %s\nfps %s\n", ff[0].value, ff[1].value, ff[2].value);
    if (strcmp(ff[3].value, "auto")) o += (size_t)snprintf(out + o, 65536 - o, "export %s\n", ff[3].value);
    for (int i = 0; i < n && o < 60000; i++) {
        /* walk the hue a little per scene so the timeline is readable */
        uint8_t r, g, b;
        rgb_split(bg, &r, &g, &b);
        uint32_t c2 = rgb_lerp(bg, rgb((uint8_t)imin(255, b + 60), r, (uint8_t)imin(255, g + 40)), 0.18f * (float)(i + 1));
        o += (size_t)snprintf(out + o, 65536 - o, "\nscene \"%s\" %ss\n  gradient #%06X #%06X\n",
                              i == 0 ? ff[0].value : "Scene", ff[5].value, bg, c2 & 0xFFFFFF);
        if (i == 0) o += (size_t)snprintf(out + o, 65536 - o, "  effect fade-in duration=0.4\n");
        else o += (size_t)snprintf(out + o, 65536 - o, "  text \"Scene %d\" size=36\n", i + 1);
        if (i + 1 < n && strcmp(ff[7].value, "none"))
            o += (size_t)snprintf(out + o, 65536 - o, "  transition %s 400ms\n", ff[7].value);
    }
    doc_set_text(out);
    free(out);
    D.lang = LANG_FILM;
    LSgen = -1;
    msg(MSG_OK, "Storyboard created with %d scene%s · F5 renders it", n, n == 1 ? "" : "s");
    toast(MSG_OK, "Storyboard ready\n%d scene%s · F5 to render", n, n == 1 ? "" : "s");
}

/* ================================================================== */
/* Rendering                                                           */
/* ================================================================== */
static Popup *LOGP;   /* the render log window while it is open */
static void agent_render_finished(int ok, const char *out, const char *error);

static void rd_log(const char *line) {
    if (RD.logn == RD.logcap) {
        RD.logcap = RD.logcap ? RD.logcap * 2 : 64;
        RD.log = realloc(RD.log, sizeof(char *) * (size_t)RD.logcap);
    }
    RD.log[RD.logn++] = strdup(line);
    if (LOGP) {
        /* append to the scrolling region of the log window */
        WINDOW *w = LOGP->win;
        int bot = LOGP->h - 3;
        wsetscrreg(w, 2, bot);
        scrollok(w, TRUE);
        wscrl(w, 1);
        scrollok(w, FALSE);
        wfill(w, bot, 1, LOGP->w - 2, T->bg);
        wtext_fit(w, bot, 2, LOGP->w - 4, line, strstr(line, "rror") ? T->red : T->muted, T->bg, A_NORMAL);
    }
    g_redraw = 1;
}

static void on_render_line(Job *j, char *line) {
    (void)j;
    rd_log(line);
    if (!strncmp(line, "[vidterminal] ", 14)) {
        const char *label = line + 14;
        const char *colon = strchr(label, ':');
        if (colon && strncmp(label, "keeping", 7)) {
            snprintf(RD.stage, sizeof RD.stage, "%.*s", (int)(colon - label), label);
            RD.steps++;
            if (RD.steps >= RD.expected) RD.expected = RD.steps + 1;
        }
    }
}

static void on_render_done(Job *j) {
    RD.active = 0;
    double secs = (now_ms() - RD.t0) / 1000.0;
    RD.last_secs = secs;
    JV root;
    int parsed = j_load(&root, j->out);
    const char *outp = parsed ? j_str(&root, "output", RD.out) : RD.out;
    if (RD.cancelled) {
        msg(MSG_WARN, "Render cancelled");
        rd_log("— cancelled —");
        agent_render_finished(0, RD.out, "the render was cancelled");
    } else if (j->ok && (!parsed || j_num(&root, "ok", 1))) {
        scopy(RD.out, sizeof RD.out, outp);
        msg(MSG_OK, "Rendered %s in %.1fs", path_base(RD.out), secs);
        toast(MSG_OK, "Video ready in %.1fs\n%s", secs, RD.out);
        rd_log("— done —");
        sfx(SFX_DONE);
        agent_render_finished(1, RD.out, NULL);
    } else {
        char m[512] = "";
        const char *e = parsed ? j_str(&root, "error", "") : "";
        if (!*e && j->err) {
            const char *last = j->err;
            for (const char *p = j->err; *p; p++) if (*p == '\n' && p[1]) last = p + 1;
            e = last;
        }
        int ln = parse_error_line(e, m, sizeof m);
        m[strcspn(m, "\n")] = 0;
        if (ln > 0 && ln <= D.buf.count) ENG.error_line = ln;
        if (ln) msg(MSG_ERR, "Render failed at line %d: %s · F2 jumps there", ln, m);
        else msg(MSG_ERR, "Render failed: %s", m);
        toast(MSG_ERR, "Render failed\n%s", m);
        rd_log("— failed —");
        bell();
        agent_render_finished(0, RD.out, m);
    }
    if (parsed) j_free(&root);
}

static void render_start(const char *kind, char *const *args, const char *cwd, int expected) {
    for (int i = 0; i < RD.logn; i++) free(RD.log[i]);
    RD.logn = 0;
    RD.active = 1;
    RD.cancelled = 0;
    RD.steps = 0;
    RD.expected = imax(2, expected);
    RD.stage[0] = 0;
    RD.t0 = now_ms();
    scopy(RD.kind, sizeof RD.kind, kind);
    tui_animator_init(&AN_SPIN, 800, true, false);
    JOBS[JOB_RENDER].on_line = on_render_line;
    JOBS[JOB_RENDER].on_done = on_render_done;
    if (!vt_run(JOB_RENDER, args, cwd, NULL)) {
        RD.active = 0;
        msg(MSG_ERR, "Could not start vidterminal");
        bell();
        return;
    }
    char cmd[1024] = "$";
    for (int i = 0; args[i]; i++) { strncat(cmd, " ", sizeof cmd - strlen(cmd) - 1); strncat(cmd, args[i], sizeof cmd - strlen(cmd) - 1); }
    rd_log(cmd);
    msg(MSG_BUSY, "Rendering in the background · F9 shows the log");
}

static void render_dialog(void) {
    if (!vt_ok) { msg(MSG_ERR, "vidterminal.py not found · set its path in Settings (F12)"); bell(); return; }
    if (D.lang != LANG_FILM && D.lang != LANG_JSON) { msg(MSG_WARN, "Open a .film storyboard to render"); bell(); return; }
    if (RD.active) {
        const char *b[] = { "Keep rendering", "Cancel render" };
        if (confirm("Render in progress", "A render is already running.", b, 2, 0, T->accent) == 1) {
            RD.cancelled = 1;
            job_kill(&JOBS[JOB_RENDER]);
        }
        return;
    }
    if (doc_dirty() || !D.path[0]) {
        if (!D.path[0]) msg(MSG_INFO, "Save the storyboard first");
        if (!save()) return;
    }
    char dir[PATH_MAX], stem[PATH_MAX];
    doc_dir(dir, sizeof dir);
    scopy(stem, sizeof stem, path_base(D.path));
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    FormField ff[4];
    memset(ff, 0, sizeof ff);
    ff[0] = (FormField){ .label = "Output", .kind = FK_REGEX, .regex = "\\.[mM][pP]4$", .width = 44, .hint = "an .mp4 path, relative to the storyboard" };
    if (RD.out[0] && !strcmp(RD.kind, "render")) path_rel(dir, RD.out, ff[0].value, PATH_MAX);
    else snprintf(ff[0].value, PATH_MAX, "outputs/%.200s.mp4", stem);
    ff[1] = (FormField){ .label = "Export size", .kind = FK_ENUM, .choices = EXPORTS, .hint = "←/→ · auto raises small projects to 720p" };
    snprintf(ff[1].value, PATH_MAX, "auto");
    ff[2] = (FormField){ .label = "Parallel jobs", .kind = FK_INT, .lo = 1, .hi = 64, .optional = 1, .hint = "FFmpeg processes (default: CPU count)" };
    ff[3] = (FormField){ .label = "Subtitles file", .kind = FK_REGEX, .regex = "\\.srt$", .optional = 1, .hint = "optional .srt sidecar" };
    if (!form_dialog("Render video", "Renders with vidterminal in the background; keep editing meanwhile.", ff, 4, "Render")) return;
    char out[PATH_MAX * 2];
    path_join(out, sizeof out, dir, ff[0].value);
    path_abs(out, RD.out, sizeof RD.out);
    char outdir[PATH_MAX];
    path_dir(RD.out, outdir, sizeof outdir);
    mkdirs(outdir);
    char *args[16];
    int n = 0;
    args[n++] = "render";
    args[n++] = D.path;
    args[n++] = "-o";
    args[n++] = RD.out;
    args[n++] = "-v";
    args[n++] = "--json";
    if (strcmp(ff[1].value, "auto")) { args[n++] = "--export-size"; args[n++] = ff[1].value; }
    if (ff[2].value[0]) { args[n++] = "-j"; args[n++] = ff[2].value; }
    if (ff[3].value[0]) { args[n++] = "--srt"; args[n++] = ff[3].value; }
    args[n] = NULL;
    scenes_parse();
    int trans = 0;
    for (int i = 0; i + 1 < LSn; i++) if (LS[i].transition[0] && strcmp(LS[i].transition, "cut")) trans++;
    render_start("render", args, dir, LSn + trans + 2);
}

static void quick_dialog(void) {
    if (!vt_ok) { msg(MSG_ERR, "vidterminal.py not found"); bell(); return; }
    if (RD.active) { msg(MSG_WARN, "A render is already running"); bell(); return; }
    FormField ff[5];
    memset(ff, 0, sizeof ff);
    ff[0] = (FormField){ .label = "Title", .kind = FK_TEXT, .width = 44, .hint = "shown on screen" };
    ff[1] = (FormField){ .label = "Narration", .kind = FK_TEXT, .optional = 1, .hint = "optional speech (needs Supertonic)" };
    ff[2] = (FormField){ .label = "Seconds", .kind = FK_NUM, .dlo = 0.5, .dhi = 600, .optional = 1, .hint = "default: fit speech or 3s" };
    ff[3] = (FormField){ .label = "Background", .kind = FK_REGEX, .regex = "^#[0-9A-Fa-f]{6}$", .optional = 1, .hint = "hex colour #RRGGBB" };
    ff[4] = (FormField){ .label = "Output", .kind = FK_REGEX, .regex = "\\.[mM][pP]4$", .hint = "an .mp4 path" };
    snprintf(ff[4].value, PATH_MAX, "outputs/quick.mp4");
    if (!form_dialog("Quick video", "One scene from a title — no storyboard needed.", ff, 5, "Make")) return;
    char dir[PATH_MAX], out[PATH_MAX * 2];
    doc_dir(dir, sizeof dir);
    path_join(out, sizeof out, dir, ff[4].value);
    path_abs(out, RD.out, sizeof RD.out);
    char outdir[PATH_MAX];
    path_dir(RD.out, outdir, sizeof outdir);
    mkdirs(outdir);
    char *args[16];
    int n = 0;
    args[n++] = "make";
    args[n++] = ff[0].value;
    args[n++] = "-o";
    args[n++] = RD.out;
    args[n++] = "-v";
    args[n++] = "--json";
    if (ff[1].value[0]) { args[n++] = "--say"; args[n++] = ff[1].value; }
    if (ff[2].value[0]) { args[n++] = "--duration"; args[n++] = ff[2].value; }
    if (ff[3].value[0]) { args[n++] = "--bg"; args[n++] = ff[3].value; }
    args[n] = NULL;
    render_start("quick", args, dir, 3);
}

static void log_draw(Popup *p) {
    WINDOW *w = p->win;
    /* only the chrome is repainted; the log rows scroll in place (rd_log) */
    char title[64];
    snprintf(title, sizeof title, "Render log%s", RD.active ? " · running" : "");
    for (int x = 0; x < p->w; x++) { wfill(w, 0, x, 1, T->panel); wfill(w, p->h - 1, x, 1, T->panel); }
    wfill(w, 1, 0, p->w, T->panel);
    wfill(w, p->h - 2, 0, p->w, T->panel);
    for (int y = 0; y < p->h; y++) { wfill(w, y, 0, 1, T->panel); wfill(w, y, p->w - 1, 1, T->panel); }
    WINDOW *box = derwin(w, p->h, p->w, 0, 0);
    if (box) {
        wattrset(box, A_NORMAL);
        wset_rgb(box, T->accent, T->panel);
        box_set(box, WACS_VLINE, WACS_HLINE);
        delwin(box);
    }
    wtext(w, 0, 2, title, T->accent, T->panel, A_BOLD);
    if (RD.active) {
        float pct = RD.expected ? (float)RD.steps / (float)RD.expected : 0;
        tui_set_terminal_background(T->panel);
        wprogressbar(w, 1, 2, imin(40, p->w - 30), pct > 0.97f ? 0.97f : pct, NULL);
        tui_set_terminal_background(T->bg);
        char s[200];
        snprintf(s, sizeof s, " %s · %.0fs", RD.stage[0] ? RD.stage : "starting", (now_ms() - RD.t0) / 1000.0);
        wtext_fit(w, 1, imin(40, p->w - 30) + 3, p->w - imin(40, p->w - 30) - 6, s, T->text, T->panel, A_NORMAL);
    } else if (RD.out[0]) {
        char url[PATH_MAX + 16];
        snprintf(url, sizeof url, "file://%s", RD.out);
        wtext(w, 1, 2, "Output:", T->muted, T->panel, A_NORMAL);
        wattrset(w, A_UNDERLINE);
        wset_rgb(w, T->accent, T->panel);
        tui_link(w, 1, 10, url, path_base(RD.out));
        wattrset(w, A_NORMAL);
    }
    popup_footer(p, RD.active ? " Esc hide (keeps rendering) · c cancel " : " Esc close ");
}

static void log_viewer(void) {
    if (!RD.logn) { msg(MSG_INFO, "No render yet · F5 renders the storyboard"); return; }
    Popup *p = popup_center(imin(LINES - 4, iclamp(RD.logn, 6, 20) + 4), imin(COLS - 6, 110), ANIM_RISE, log_draw, NULL);
    p->no_erase = 1;
    WINDOW *w = p->win;
    for (int y = 2; y <= p->h - 3; y++) wfill(w, y, 1, p->w - 2, T->bg);
    LOGP = p;
    int rows = p->h - 4;
    for (int i = imax(0, RD.logn - rows); i < RD.logn; i++) {
        /* replay the tail through the scrolling region */
        char *l = RD.log[i];
        int bot = p->h - 3;
        wsetscrreg(w, 2, bot);
        scrollok(w, TRUE);
        wscrl(w, 1);
        scrollok(w, FALSE);
        wfill(w, bot, 1, p->w - 2, T->bg);
        wtext_fit(w, bot, 2, p->w - 4, l, strstr(l, "rror") ? T->red : T->muted, T->bg, A_NORMAL);
    }
    for (;;) {
        Ev ev;
        next_event(&ev);
        if (ev.type == EV_KEY && (ev.key == KEY_ESC || ev.key == KEY_ENTER || ev.key == KEY_F(9))) break;
        if (ev.type == EV_CHAR && ev.ch == 'c' && RD.active) { RD.cancelled = 1; job_kill(&JOBS[JOB_RENDER]); }
        if (ev.type == EV_MOUSE && (ev.m.bstate & BUTTON1_PRESSED) && !wenclose(w, ev.m.y, ev.m.x)) break;
    }
    LOGP = NULL;
    popup_free(p);
}

/* ================================================================== */
/* Help, guide, doctor, about, key tester, settings                    */
/* ================================================================== */
static void on_guide(Job *j) {
    if (!j->ok) { msg(MSG_ERR, "vidterminal guide failed"); bell(); return; }
    viewer_run(".film language guide", j->out);
}

static void on_doctor(Job *j) {
    JV root;
    if (!j_load(&root, j->out)) {
        if (strcmp(j->arg, "quiet")) { msg(MSG_ERR, "vidterminal doctor failed"); bell(); }
        return;
    }
    int ready = (int)j_num(&root, "ready", 0);
    if (!strcmp(j->arg, "quiet")) {
        if (!ready) toast(MSG_WARN, "Rendering is not ready\nVideo → Doctor explains what is missing");
        j_free(&root);
        return;
    }
    char text[4096];
    size_t o = 0;
    o += (size_t)snprintf(text + o, sizeof text - o, "# Rendering %s\n\n", ready ? "is ready" : "is NOT ready");
    const char *keys[] = { "ffmpeg", "ffprobe", "font" };
    for (int i = 0; i < 3; i++)
        o += (size_t)snprintf(text + o, sizeof text - o, "**%s** `%s`\n", keys[i], j_str(&root, keys[i], "missing"));
    JV *st = j_get(&root, "supertonic");
    o += (size_t)snprintf(text + o, sizeof text - o, "**supertonic** `%s`\n",
                          st && st->t == J_ARR && st->len ? st->v[0].s : "missing (narration disabled)");
    o += (size_t)snprintf(text + o, sizeof text - o, "**libx264** `%s`\n\n## FFmpeg filters\n",
                          j_num(&root, "libx264", 0) ? "yes" : "no");
    JV *f = j_get(&root, "filters");
    for (int i = 0; f && f->t == J_OBJ && i < f->len; i++)
        o += (size_t)snprintf(text + o, sizeof text - o, "%s %s\n", f->v[i].n ? "✔" : "✖", f->k[i]);
    j_free(&root);
    viewer_run("Doctor", text);
}

static void run_info_job(int kind, const char *cmd, void (*done)(Job *), const char *arg) {
    if (!vt_ok) { msg(MSG_ERR, "vidterminal.py not found · set its path in Settings (F12)"); bell(); return; }
    char *args[] = { (char *)cmd, NULL };
    JOBS[kind].on_done = done;
    JOBS[kind].on_line = NULL;
    scopy(JOBS[kind].arg, PATH_MAX, arg);
    if (vt_run(kind, args, NULL, NULL) && strcmp(arg, "quiet")) msg(MSG_BUSY, "Running vidterminal %s…", cmd);
}

static void help_viewer(void) {
    static const char *help =
        "# Keyboard\n"
        "**Files** `Ctrl+N` new · `Ctrl+O` open · `Ctrl+S` save · `Ctrl+Q` quit\n"
        "**Edit** `Ctrl+Z/Y` undo/redo · `Ctrl+X/C/V` cut/copy/paste · `Ctrl+A` select all\n"
        "**Lines** `Ctrl+D` duplicate · `Ctrl+K` cut line · `Ctrl+/` comment · move up/down from Edit\n"
        "**Select** `Ctrl+Space` starts a mark, arrows extend it · Esc clears\n"
        "**Indent** `Tab` / `Shift+Tab` (works on whole selections)\n"
        "**Find** `Ctrl+F` find bar · `F3` next · `Ctrl+B` previous · `Ctrl+R` replace\n"
        "**Go** `Ctrl+G` line · `Ctrl+T` scene · `Ctrl+]` / `Ctrl+\\` next/previous scene\n"
        "**Commands** `Ctrl+P` palette · `F10` menu bar · `Ctrl+W` word wrap · `Insert` overwrite\n"
        "\n# Storyboards\n"
        "`F2` check now and jump to the problem · `F4` insert media · `F5` render · `F6` templates & tutorials\n"
        "`F7` effects & transitions · `F8` scenes panel · `F9` render log · `F11` AI agent · `F12` settings\n"
        "\n# AI agent\n"
        "`F11` opens the agent panel: describe what you want and it edits, checks and renders through editor tools.\n"
        "Models come from ~/.config/opencode/opencode.json (AI → Model…); providers and multiple custom endpoints live in AI → Providers.\n"
        "AI → Detect models… queries a provider's /models endpoint and remembers the result; custom providers do this automatically when added.\n"
        "Add several custom providers in AI → Providers; press d there to remove one.\n"
        "AI → Agent diagnosis reports the selected provider, model, masked key source, system prompt and a live connection test.\n"
        "In the panel: `Enter` send · `Esc` back to the editor · `Ctrl+C` stop · `Ctrl+L` new chat · `Ctrl+T` model.\n"
        "The system prompt is ~/.config/vidterm/system.prompt (AI → System prompt…); delete it to restore the default.\n"
        "AI → Thinking mode… offers the reasoning levels advertised by the current model. Default leaves effort up to the provider.\n"
        "AI → Web search & fetch… configures the search_web and fetch_url tools (provider, endpoint, key); without setup they fall back to a free Wikipedia search, great for topical subjects.\n"
        "Choose GitHub for keyless repository search (add a token for higher limits); prefix queries with code:, issues: or users: for those GitHub APIs.\n"
        "Reasoning effort is not a time limit. The agent distinguishes waiting for the provider, receiving output and running tools.\n"
        "`Ctrl+E` adds a scene. The script is validated while you type; the failing line is marked with ✖.\n"
        "Colour literals like #39376A are previewed in place; the timeline shows each scene's colours.\n"
        "\n# Mouse\n"
        "Click places the caret · drag selects · double-click a word · triple-click a line\n"
        "Click the gutter to select a line · wheel scrolls · click scenes, media, timeline and status items\n"
        "\n# Tips\n"
        "Pasting is detected and keeps your indentation. Settings live in ~/.config/vidterm.\n"
        "Sounds are off by default (View → Sounds).\n"
        "Vidterminal is bundled. Set VIDTERMINAL only to use a different engine.\n";
    viewer_run("Help", help);
}

typedef struct { TUI_Animator type; TUI_TermInfo ti; char lines[12][160]; int n; } AboutState;

static void about_draw(Popup *p) {
    AboutState *a = p->data;
    WINDOW *w = p->win;
    popup_frame(p, NULL, T->accent);
    static const char *logo[] = {
        "█ █ █ █▀▄ ▀█▀ █▀▀ █▀█ █▄█",
        "▀▄▀ █ █▄▀  █  ██▄ █▀▄ █ █",
    };
    for (int i = 0; i < 2; i++) {
        wattrset(w, A_BOLD);
        wset_bg_rgb(w, T->panel);
        wmove(w, 1 + i, (p->w - utf8_cols(logo[i])) / 2);
        wgradstr(w, logo[i], T->accent, T->accent2);
    }
    wattrset(w, A_NORMAL);
    wset_rgb(w, T->muted, T->panel);
    const char *tag = APP_NAME " " APP_VERSION " · storyboards to video, in your terminal";
    typewriter(w, 4, (p->w - utf8_cols(tag)) / 2, tag, S.animations ? tui_animator_progress(&a->type) : 1, T->panel);
    wmove(w, 6, 3);
    char mk[64];
    snprintf(mk, sizeof mk, "[b]{fg:#%06X}Library[x]  ", T->accent);
    wset_bg_rgb(w, T->panel);
    wprintm(w, mk);
    wset_rgb(w, T->text, T->panel);
    wprintw(w, "%s · %s · %s", curses_version(), longname(), termname());
    for (int i = 0; i < a->n && 7 + i < p->h - 2; i++)
        wtext_fit(w, 7 + i, 3, p->w - 6, a->lines[i], T->text, T->panel, A_NORMAL);
    wattrset(w, A_UNDERLINE);
    wset_rgb(w, T->accent, T->panel);
    tui_link(w, p->h - 2, 3, "https://github.com/", "Vidterminal");
    wattrset(w, A_NORMAL);
    popup_footer(p, "");
    wtext(w, p->h - 1, p->w - 18, " any key closes ", T->muted, T->panel, A_NORMAL);
}

static void about(void) {
    AboutState a;
    memset(&a, 0, sizeof a);
    tui_animator_init_eased(&a.type, 900, false, false, tui_ease_sine_out);
    animate_for(1000);
    tui_terminal_info(&a.ti);
    char baud[32] = "";
    if (baudrate() > 0) snprintf(baud, sizeof baud, " · %d baud", baudrate());
    snprintf(a.lines[a.n++], 160, "Terminal   %s · %d colours (%s) · %dx%d%s", a.ti.family,
             a.ti.color_depth >= 16777216 ? 16777216 : a.ti.color_depth,
             tui_terminal_rgb_capable() ? "truecolor" : "palette", COLS, LINES, baud);
    snprintf(a.lines[a.n++], 160, "terminfo   colors=%d pairs=%d tabs=%d · COLORS=%d COLOR_PAIRS=%d",
             tigetnum("colors"), tigetnum("pairs"), tigetnum("it"), COLORS, COLOR_PAIRS);
    snprintf(a.lines[a.n++], 160, "Background #%06X%s · theme %s", a.ti.default_bg, a.ti.bg_known ? "" : " (guessed)", T->name);
    snprintf(a.lines[a.n++], 160, "Audio      %s", S.sounds ? (sound_ready() ? "ALSA mixer active" : "no audio device") : "sounds off (View → Sounds)");
    snprintf(a.lines[a.n++], 160, "Engine     %.140s", vt_ok ? VT : "vidterminal.py not found");
    snprintf(a.lines[a.n++], 160, "Config     ~/.config/vidterm · %d recent files", NRECENT);
    Popup *p = popup_center(16, 76, ANIM_DROP, about_draw, &a);
    for (;;) {
        Ev ev;
        next_event(&ev);
        if (ev.type == EV_KEY || ev.type == EV_CHAR || (ev.type == EV_MOUSE && (ev.m.bstate & BUTTON1_PRESSED))) break;
    }
    popup_free(p);
}

typedef struct { char rows[10][200]; int n, escs; } KeyTest;

static void keytest_draw(Popup *p) {
    KeyTest *k = p->data;
    popup_frame(p, "Key tester", T->accent);
    wtext(p->win, 1, 2, "Press keys to see how the terminal reports them.", T->muted, T->panel, A_NORMAL);
    for (int i = 0; i < k->n; i++)
        wtext_fit(p->win, 3 + i, 2, p->w - 4, k->rows[i], i == k->n - 1 ? T->text : T->muted, T->panel, i == k->n - 1 ? A_BOLD : A_NORMAL);
    char line[160];
    snprintf(line, sizeof line, "has_key(KEY_F(5))=%d · has_key(KEY_MOUSE)=%d · ESCDELAY=%dms",
             has_key(KEY_F(5)), has_key(KEY_MOUSE), get_escdelay());
    wtext_fit(p->win, p->h - 2, 2, p->w - 4, line, T->dim, T->panel, A_NORMAL);
    popup_footer(p, " Esc twice to close ");
}

static void key_tester(void) {
    KeyTest k;
    memset(&k, 0, sizeof k);
    Popup *p = popup_center(16, 72, ANIM_DROP, keytest_draw, &k);
    for (;;) {
        Ev ev;
        next_event(&ev);
        char row[200];
        if (ev.type == EV_KEY) {
            snprintf(row, sizeof row, "key %4d · keyname %-14s · unctrl %s", ev.key, keyname(ev.key), ev.key < 32 ? unctrl((chtype)ev.key) : "-");
            if (ev.key == KEY_ESC && ++k.escs >= 2) break;
            if (ev.key != KEY_ESC) k.escs = 0;
        } else if (ev.type == EV_CHAR) {
            char u[8] = { 0 };
            utf8_encode(ev.ch, u);
            snprintf(row, sizeof row, "char U+%04X '%s' · key_name %s · width %d", (unsigned)ev.ch, u, key_name((wchar_t)ev.ch), cp_width(ev.ch));
            k.escs = 0;
        } else {
            snprintf(row, sizeof row, "mouse y=%d x=%d bstate=%#lx clicks=%d", ev.m.y, ev.m.x, (unsigned long)ev.m.bstate, ev.clicks);
        }
        if (S.sounds && sound_ready()) {
            /* each key plays a short note: pitch from the code, sustained until the next key */
            int code = ev.type == EV_CHAR ? (int)ev.ch : ev.type == EV_KEY ? ev.key : 60;
            tui_tone_stop(3);
            tui_tone_start(3, (tui_wave_t)(code % 4), 220.0f * powf(2.0f, (float)(code % 24) / 12.0f), 0.08f);
        }
        if (k.n == 10) { memmove(k.rows, k.rows + 1, sizeof k.rows[0] * 9); k.n--; }
        scopy(k.rows[k.n++], 200, row);
    }
    tui_tone_stop(3);
    popup_free(p);
}

static void theme_apply(void) {
    T = &THEMES[iclamp(S.theme, 0, NTHEMES - 1)];
    theme_pairs();
    tui_set_terminal_background(T->bg);
    g_redraw = 1;
}

static void settings_dialog(void) {
    static const char *YESNO[] = { "yes", "no", NULL };
    FormField ff[12];
    memset(ff, 0, sizeof ff);
    int n = 0;
    ff[n] = (FormField){ .label = "Theme", .kind = FK_ENUM, .choices = THEME_NAMES, .hint = "←/→ to choose" };
    scopy(ff[n++].value, PATH_MAX, T->name);
    ff[n] = (FormField){ .label = "Tab width", .kind = FK_INT, .lo = 1, .hi = 8, .hint = "1–8 columns" };
    snprintf(ff[n++].value, PATH_MAX, "%d", S.tabw);
    int *flags[] = { &S.spaces, &S.live_check, &S.autosave_blur, &S.animations, &S.sounds, &S.visual_bell };
    const char *names[] = { "Insert spaces", "Check while typing", "Save on focus loss", "Animations", "Sounds", "Visual bell" };
    const char *hints[] = { "Tab inserts spaces instead of a tab character", "run vidterminal inspect after you pause",
                            "autosave when the terminal loses focus", "sliding popups, toasts and effects",
                            "chimes through ALSA", "flash instead of beeping" };
    for (int i = 0; i < 6; i++) {
        ff[n] = (FormField){ .label = names[i], .kind = FK_ENUM, .choices = YESNO, .hint = hints[i] };
        scopy(ff[n++].value, PATH_MAX, *flags[i] ? "yes" : "no");
    }
    ff[n] = (FormField){ .label = "Motion", .kind = FK_ENUM, .choices = MOTION_NAMES, .hint = "how popups and toasts move" };
    scopy(ff[n++].value, PATH_MAX, MOTION_NAMES[S.motion]);
    ff[n] = (FormField){ .label = "vidterminal.py", .kind = FK_PATH, .width = 46, .optional = 1, .hint = "empty = use bundled engine · Ctrl+T completes" };
    scopy(ff[n++].value, PATH_MAX, S.vt_path);
    if (!form_dialog("Settings", NULL, ff, n, "Apply")) return;
    for (int i = 0; i < NTHEMES; i++) if (!strcmp(ff[0].value, THEMES[i].name)) S.theme = i;
    S.tabw = iclamp(atoi(ff[1].value), 1, 8);
    for (int i = 0; i < 6; i++) *flags[i] = !strcmp(ff[2 + i].value, "yes");
    for (int i = 0; MOTION_NAMES[i]; i++) if (!strcmp(ff[8].value, MOTION_NAMES[i])) S.motion = i;
    scopy(S.vt_path, sizeof S.vt_path, ff[9].value);
    vt_locate(vt_dir);
    theme_apply();
    VLgen = -1;
    config_save();
    int changed = 0;
    for (int i = 0; i < n; i++) changed += ff[i].changed;
    msg(MSG_OK, "Settings saved · %d changed%s", changed, vt_ok ? "" : " · vidterminal.py not found");
}


/* ================================================================== */
/* AI agent                                                            */
/*                                                                     */
/* A chat panel docked on the right. It talks to any OpenAI-compatible */
/* chat-completions endpoint (providers and models are read from       */
/* OpenCode's opencode.json, plus multiple custom providers, and models */
/* can be discovered from each provider's /models endpoint), streams    */
/* replies through curl and lets the model drive the editor with tools. */
/* ================================================================== */

/* ---- tiny string builder / JSON writer -------------------------------- */
typedef struct { char *s; size_t n, cap; } SB;

static void sb_put(SB *b, const char *s, size_t k) { buf_append(&b->s, &b->n, &b->cap, s, k); }
static void sb_puts(SB *b, const char *s) { sb_put(b, s, strlen(s)); }
static const char *sb_str(const SB *b) { return b->s ? b->s : ""; }
static void sb_clear(SB *b) { b->n = 0; if (b->s) b->s[0] = 0; }
static void sb_free(SB *b) { free(b->s); memset(b, 0, sizeof *b); }

static void sb_printf(SB *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { sb_put(b, tmp, (size_t)n); return; }
    char *big = malloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_put(b, big, (size_t)n);
    free(big);
}

static void sb_json(SB *b, const char *s) {
    sb_put(b, "\"", 1);
    const char *run = s;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        const char *esc = NULL;
        char u[8];
        switch (*p) {
        case '"': esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n"; break;
        case '\r': esc = "\\r"; break;
        case '\t': esc = "\\t"; break;
        default:
            if (*p < 0x20) { snprintf(u, sizeof u, "\\u%04x", *p); esc = u; }
        }
        if (!esc) continue;
        sb_put(b, run, (size_t)((const char *)p - run));
        sb_puts(b, esc);
        run = (const char *)p + 1;
    }
    sb_puts(b, run);
    sb_put(b, "\"", 1);
}

/* ---- providers & models ------------------------------------------------ */
enum { AI_EFF_DEFAULT, AI_EFF_NONE, AI_EFF_LOW, AI_EFF_MEDIUM, AI_EFF_HIGH, AI_EFF_COUNT };
static const char *AI_EFFORTS[AI_EFF_COUNT] = { "default", "none", "low", "medium", "high" };

typedef struct {
    char id[160], api_id[160], name[160];
    int tools, effort;
    unsigned effort_mask;
    long ctx, out;
} AiModel;

typedef struct {
    char id[64], name[128], base[512], key[1024], key_from[200], pkg[96];
    int custom, supported, ci;      /* ci = index into AIC.custom, -1 otherwise */
    AiModel *m;
    int nm;
} AiProv;

static AiProv *AIP;
static int AIPn;

/* our own AI settings: ~/.config/vidterm/ai.conf (mode 0600, holds keys) */
#define MAX_AI_OVR 24
#define MAX_AI_CUSTOM 8
typedef struct {
    char id[64], name[128], base[512], key[1024], models[2048];
} AiCustom;
static struct {
    char model[256];
    char instructions[2048];
    char search_type[64], search_base[512], search_key[1024];
    int n;
    struct { char prov[64], key[1024], base[512], models[4096]; } ovr[MAX_AI_OVR];
    AiCustom custom[MAX_AI_CUSTOM];
    int ncustom;
} AIC;

static int AI_SEL_P = -1, AI_SEL_M = -1;
static char ai_src[PATH_MAX];       /* the opencode.json that was read */

static int ai_effort_id(const char *name) {
    for (int i = 1; name && i < AI_EFF_COUNT; i++) if (!strcmp(name, AI_EFFORTS[i])) return i;
    return AI_EFF_DEFAULT;
}

/* Having a reasoning model does not imply it accepts an effort override.
 * Only offer advertised levels, respecting disabled variants in either config format. */
static unsigned ai_effort_mask(JV *model) {
    JV *caps = j_get(j_get(model, "capabilities"), "reasoning");
    if (!j_num(caps, "supported", j_num(model, "reasoning", 1))) return 0;
    unsigned mask = j_num(caps, "toggle", 0) ? 1u << AI_EFF_NONE : 0;
    JV *levels = j_get(caps, "effort");
    for (int i = 0; levels && levels->t == J_ARR && i < levels->len; i++) {
        JV *v = &levels->v[i];
        int id = ai_effort_id(v->t == J_STR ? v->s : NULL);
        if (id) mask |= 1u << id;
    }
    JV *variants = j_get(model, "variants");
    for (int i = 0; variants && (variants->t == J_OBJ || variants->t == J_ARR) && i < variants->len; i++) {
        JV *v = &variants->v[i];
        int id = ai_effort_id(variants->t == J_OBJ ? variants->k[i] : j_str(v, "id", NULL));
        if (!id || v->t != J_OBJ) continue;
        if (j_num(v, "disabled", 0)) mask &= ~(1u << id);
        else mask |= 1u << id;
    }
    return mask;
}

static void ai_set_effort(AiModel *m, const char *level) {
    int id = ai_effort_id(level);
    m->effort = (m->effort_mask & (1u << id)) ? id : AI_EFF_DEFAULT;
}

static void ai_append_effort(SB *body, const AiProv *p, const AiModel *m) {
    if (m->effort == AI_EFF_DEFAULT) return;
    const char *level = AI_EFFORTS[m->effort];
    if (!strcmp(p->id, "openrouter")) sb_printf(body, ",\"reasoning\":{\"effort\":\"%s\"}", level);
    else sb_printf(body, ",\"reasoning_effort\":\"%s\"", level);
}

/* Strip // and block comments and trailing commas (JSONC -> JSON). */
static void jsonc_clean(char *s) {
    char *w = s;
    int in_str = 0;
    for (char *r = s; *r;) {
        if (in_str) {
            if (*r == '\\' && r[1]) { *w++ = *r++; *w++ = *r++; continue; }
            if (*r == '"') in_str = 0;
            *w++ = *r++;
            continue;
        }
        if (*r == '"') { in_str = 1; *w++ = *r++; continue; }
        if (r[0] == '/' && r[1] == '/') { while (*r && *r != '\n') r++; continue; }
        if (r[0] == '/' && r[1] == '*') {
            r += 2;
            while (*r && !(r[0] == '*' && r[1] == '/')) r++;
            if (*r) r += 2;
            continue;
        }
        if (*r == ',') {
            char *q = r + 1;
            while (*q == ' ' || *q == '\n' || *q == '\r' || *q == '\t') q++;
            if (*q == '}' || *q == ']') { r++; continue; }
        }
        *w++ = *r++;
    }
    *w = 0;
}

/* OpenCode variable substitution: {env:NAME} and {file:path}. */
static void ai_subst(const char *in, const char *cfgdir, char *out, size_t n) {
    size_t o = 0;
    out[0] = 0;
    while (*in && o + 1 < n) {
        int env = !strncmp(in, "{env:", 5), file = !strncmp(in, "{file:", 6);
        const char *close = (env || file) ? strchr(in, '}') : NULL;
        if (close) {
            int skip = env ? 5 : 6;
            char name[PATH_MAX], val[4096] = "";
            snprintf(name, sizeof name, "%.*s", (int)(close - in - skip), in + skip);
            if (env) {
                const char *e = getenv(name);
                if (e) scopy(val, sizeof val, e);
            } else {
                char p[PATH_MAX * 2];
                if (name[0] == '~' && getenv("HOME")) snprintf(p, sizeof p, "%s%s", getenv("HOME"), name + 1);
                else path_join(p, sizeof p, cfgdir, name);
                size_t l;
                char *d = read_file(p, &l);
                if (d) {
                    while (l && (d[l - 1] == '\n' || d[l - 1] == '\r' || d[l - 1] == ' ')) d[--l] = 0;
                    scopy(val, sizeof val, d);
                    free(d);
                }
            }
            scopy(out + o, n - o, val);
            o += strlen(out + o);
            in = close + 1;
            continue;
        }
        out[o++] = *in++;
        out[o] = 0;
    }
}

static const char *ai_default_base(const char *id) {
    static const struct { const char *id, *url; } known[] = {
        { "openai", "https://api.openai.com/v1" }, { "openrouter", "https://openrouter.ai/api/v1" },
        { "xai", "https://api.x.ai/v1" }, { "deepseek", "https://api.deepseek.com/v1" },
        { "groq", "https://api.groq.com/openai/v1" }, { "mistral", "https://api.mistral.ai/v1" },
        { "together", "https://api.together.xyz/v1" }, { "fireworks", "https://api.fireworks.ai/inference/v1" },
        { "ollama", "http://127.0.0.1:11434/v1" }, { "lmstudio", "http://127.0.0.1:1234/v1" },
        { "vllm", "http://127.0.0.1:8000/v1" },
    };
    for (int i = 0; i < ARRAY_LEN(known); i++) if (!strcmp(known[i].id, id)) return known[i].url;
    return "";
}

static void ai_conf_path(char *out, size_t n) {
    char dir[PATH_MAX];
    config_dir(dir, sizeof dir);
    snprintf(out, n, "%.3000s/ai.conf", dir);
}

static void ai_conf_load(void) {
    char p[PATH_MAX];
    ai_conf_path(p, sizeof p);
    memset(&AIC, 0, sizeof AIC);
    char *data = read_file(p, NULL);
    if (!data) return;
    int legacy_custom = 0;
    char *save = NULL;
    for (char *ln = strtok_r(data, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(ln, '=');
        if (!eq || ln[0] == '#') continue;
        *eq = 0;
        const char *v = eq + 1;
        if (!strcmp(ln, "model")) scopy(AIC.model, sizeof AIC.model, v);
        else if (!strcmp(ln, "instructions")) scopy(AIC.instructions, sizeof AIC.instructions, v);
        else if (!strcmp(ln, "search_type")) scopy(AIC.search_type, sizeof AIC.search_type, v);
        else if (!strcmp(ln, "search_base")) scopy(AIC.search_base, sizeof AIC.search_base, v);
        else if (!strcmp(ln, "search_key")) scopy(AIC.search_key, sizeof AIC.search_key, v);
        /* the old single-provider keys map to the first custom entry */
        else if (!strcmp(ln, "custom_name")) { scopy(AIC.custom[0].name, sizeof AIC.custom[0].name, v); legacy_custom = 1; }
        else if (!strcmp(ln, "custom_base")) { scopy(AIC.custom[0].base, sizeof AIC.custom[0].base, v); legacy_custom = 1; }
        else if (!strcmp(ln, "custom_key")) { scopy(AIC.custom[0].key, sizeof AIC.custom[0].key, v); legacy_custom = 1; }
        else if (!strcmp(ln, "custom_models")) { scopy(AIC.custom[0].models, sizeof AIC.custom[0].models, v); legacy_custom = 1; }
        else if (!strncmp(ln, "custom.", 7) && isdigit((unsigned char)ln[7])) {
            char *end = NULL;
            long idx = strtol(ln + 7, &end, 10);
            if (!end || *end != '.' || idx < 1 || idx > MAX_AI_CUSTOM) continue;
            AiCustom *c = &AIC.custom[idx - 1];
            const char *field = end + 1;
            if (!strcmp(field, "id")) scopy(c->id, sizeof c->id, v);
            else if (!strcmp(field, "name")) scopy(c->name, sizeof c->name, v);
            else if (!strcmp(field, "base")) scopy(c->base, sizeof c->base, v);
            else if (!strcmp(field, "key")) scopy(c->key, sizeof c->key, v);
            else if (!strcmp(field, "models")) scopy(c->models, sizeof c->models, v);
            else continue;
            if (idx > AIC.ncustom) AIC.ncustom = (int)idx;
        } else if (!strncmp(ln, "key.", 4) || !strncmp(ln, "base.", 5) || !strncmp(ln, "models.", 7)) {
            int kind = ln[0] == 'k' ? 1 : ln[0] == 'b' ? 2 : 3;
            const char *prov = ln + (kind == 1 ? 4 : kind == 2 ? 5 : 7);
            int at = -1;
            for (int i = 0; i < AIC.n; i++) if (!strcmp(AIC.ovr[i].prov, prov)) at = i;
            if (at < 0 && AIC.n < MAX_AI_OVR) { at = AIC.n++; scopy(AIC.ovr[at].prov, 64, prov); }
            if (at < 0) continue;
            if (kind == 1) scopy(AIC.ovr[at].key, 1024, v);
            else if (kind == 2) scopy(AIC.ovr[at].base, 512, v);
            else scopy(AIC.ovr[at].models, sizeof AIC.ovr[at].models, v);
        }
    }
    free(data);
    if (legacy_custom && AIC.ncustom < 1) AIC.ncustom = 1;
    /* close gaps, so custom.<n> indexes stay dense for the UI */
    int w = 0;
    for (int i = 0; i < AIC.ncustom; i++) {
        AiCustom *c = &AIC.custom[i];
        if (!c->base[0] && !c->name[0] && !c->key[0] && !c->models[0]) continue;
        if (w != i) AIC.custom[w] = *c;
        w++;
    }
    AIC.ncustom = w;
}

static void ai_conf_save(void) {
    char dir[PATH_MAX], p[PATH_MAX];
    config_dir(dir, sizeof dir);
    mkdirs(dir);
    ai_conf_path(p, sizeof p);
    mode_t old = umask(077);
    FILE *f = fopen(p, "w");
    umask(old);
    if (!f) return;
    chmod(p, 0600);
    fprintf(f, "# %s AI settings (holds API keys: keep private)\n", APP_NAME);
    fprintf(f, "model=%s\ninstructions=%s\n", AIC.model, AIC.instructions);
    fprintf(f, "search_type=%s\nsearch_base=%s\nsearch_key=%s\n", AIC.search_type, AIC.search_base, AIC.search_key);
    /* legacy keys keep older VidTerm versions working with the first provider */
    fprintf(f, "custom_name=%s\ncustom_base=%s\ncustom_key=%s\ncustom_models=%s\n",
            AIC.ncustom ? AIC.custom[0].name : "", AIC.ncustom ? AIC.custom[0].base : "",
            AIC.ncustom ? AIC.custom[0].key : "", AIC.ncustom ? AIC.custom[0].models : "");
    for (int i = 0; i < AIC.ncustom; i++) {
        AiCustom *c = &AIC.custom[i];
        fprintf(f, "custom.%d.id=%s\ncustom.%d.name=%s\ncustom.%d.base=%s\ncustom.%d.key=%s\ncustom.%d.models=%s\n",
                i + 1, c->id, i + 1, c->name, i + 1, c->base, i + 1, c->key, i + 1, c->models);
    }
    for (int i = 0; i < AIC.n; i++) {
        if (AIC.ovr[i].key[0]) fprintf(f, "key.%s=%s\n", AIC.ovr[i].prov, AIC.ovr[i].key);
        if (AIC.ovr[i].base[0]) fprintf(f, "base.%s=%s\n", AIC.ovr[i].prov, AIC.ovr[i].base);
        if (AIC.ovr[i].models[0]) fprintf(f, "models.%s=%s\n", AIC.ovr[i].prov, AIC.ovr[i].models);
    }
    for (int i = 0; i < AIPn; i++) {
        AiProv *pp = &AIP[i];
        for (int k = 0; k < pp->nm; k++)
            if (pp->m[k].effort != AI_EFF_DEFAULT)
                fprintf(f, "think.%s/%s=%s\n", pp->id, pp->m[k].id, AI_EFFORTS[pp->m[k].effort]);
    }
    fclose(f);
}

static int ai_ovr(const char *prov) {
    for (int i = 0; i < AIC.n; i++) if (!strcmp(AIC.ovr[i].prov, prov)) return i;
    return -1;
}

static AiProv *ai_add_prov(const char *id) {
    AIP = realloc(AIP, sizeof(AiProv) * (size_t)(AIPn + 1));
    AiProv *p = &AIP[AIPn++];
    memset(p, 0, sizeof *p);
    scopy(p->id, sizeof p->id, id);
    scopy(p->name, sizeof p->name, id);
    p->supported = 1;
    p->ci = -1;
    return p;
}

static void ai_add_model(AiProv *p, const char *id, const char *api_id, const char *name, int tools, long ctx, long out) {
    p->m = realloc(p->m, sizeof(AiModel) * (size_t)(p->nm + 1));
    AiModel *m = &p->m[p->nm++];
    memset(m, 0, sizeof *m);
    scopy(m->id, sizeof m->id, id);
    scopy(m->api_id, sizeof m->api_id, api_id && *api_id ? api_id : id);
    scopy(m->name, sizeof m->name, name && *name ? name : id);
    m->tools = tools;
    m->ctx = ctx;
    m->out = out;
}

static AiProv *ai_find_prov(const char *id) {
    for (int i = 0; i < AIPn; i++) if (!strcmp(AIP[i].id, id)) return &AIP[i];
    return NULL;
}

static int ai_model_exists(const AiProv *p, const char *id) {
    for (int i = 0; i < p->nm; i++) if (!strcmp(p->m[i].id, id)) return 1;
    return 0;
}

/* Does a comma/space separated list already contain this exact token? */
static int ai_list_has(const char *list, const char *id) {
    char tmp[2048];
    scopy(tmp, sizeof tmp, list ? list : "");
    char *save = NULL;
    for (char *t = strtok_r(tmp, ", \t\r\n", &save); t; t = strtok_r(NULL, ", \t\r\n", &save))
        if (!strcmp(t, id)) return 1;
    return 0;
}

/* Merge comma/space separated model ids into a provider without duplicates. */
static int ai_models_merge(AiProv *p, const char *list) {
    char tmp[4096];
    scopy(tmp, sizeof tmp, list ? list : "");
    int added = 0;
    char *save = NULL;
    for (char *t = strtok_r(tmp, ", \t\r\n", &save); t; t = strtok_r(NULL, ", \t\r\n", &save)) {
        if (!*t || ai_model_exists(p, t)) continue;
        ai_add_model(p, t, t, t, 1, 0, 0);
        added++;
    }
    return added;
}

/* Append ids that are not already present in `dst`. */
static void ai_list_add(char *dst, size_t n, const char *ids) {
    char tmp[2048];
    scopy(tmp, sizeof tmp, ids ? ids : "");
    char *save = NULL;
    for (char *t = strtok_r(tmp, ", \t\r\n", &save); t; t = strtok_r(NULL, ", \t\r\n", &save)) {
        if (!*t || ai_list_has(dst, t)) continue;
        size_t l = strlen(dst);
        snprintf(dst + l, n - l, "%s%s", l ? "," : "", t);
    }
}

/* Extract model ids from an OpenAI-compatible /models response, also accepting
 * Ollama's {"models":[{"name":...}]}. Returns the number of unique ids. */
static int ai_parse_model_ids(const char *json, char *out, size_t n) {
    if (!out || !n) return 0;
    out[0] = 0;
    JV root;
    if (!json || !j_load(&root, json)) return 0;
    const char *keys[] = { "data", "models" };
    int count = 0;
    for (int k = 0; k < 2; k++) {
        JV *arr = j_get(&root, keys[k]);
        for (int i = 0; arr && arr->t == J_ARR && i < arr->len; i++) {
            JV *item = &arr->v[i];
            const char *id = j_str(item, "id", j_str(item, "name", j_str(item, "model", NULL)));
            if (!id || !*id || ai_list_has(out, id)) continue;
            size_t l = strlen(out);
            if (snprintf(out + l, n - l, "%s%s", l ? "," : "", id) >= (int)(n - l)) break;
            count++;
        }
    }
    j_free(&root);
    return count;
}

/* Stable provider id for a custom entry (the first is just "custom"). */
static void ai_custom_id(int idx, char *out, size_t n) {
    if (idx >= 0 && idx < AIC.ncustom && AIC.custom[idx].id[0]) { scopy(out, n, AIC.custom[idx].id); return; }
    for (int k = 1;; k++) {
        if (k == 1) scopy(out, n, "custom");
        else snprintf(out, n, "custom%d", k);
        int used = 0;
        for (int i = 0; i < AIC.ncustom; i++)
            if (i != idx && AIC.custom[i].id[0] && !strcmp(AIC.custom[i].id, out)) used = 1;
        for (int i = 0; i < AIPn; i++)
            if (!AIP[i].custom && !strcmp(AIP[i].id, out)) used = 1;
        if (!used) return;
    }
}

static void ai_custom_assign_id(int idx) {
    char id[64];
    AIC.custom[idx].id[0] = 0;
    ai_custom_id(idx, id, sizeof id);
    scopy(AIC.custom[idx].id, sizeof AIC.custom[idx].id, id);
}

/* One provider object from opencode.json (V1 "provider" or V2 "providers"). */
static void ai_read_provider(const char *id, JV *pv, const char *cfgdir) {
    if (!pv || pv->t != J_OBJ) return;
    AiProv *p = NULL;
    for (int i = 0; i < AIPn; i++) if (!strcmp(AIP[i].id, id)) p = &AIP[i];
    if (!p) p = ai_add_prov(id);
    char tmp[4096];
    if (j_str(pv, "name", NULL)) { ai_subst(j_str(pv, "name", ""), cfgdir, tmp, sizeof tmp); scopy(p->name, sizeof p->name, tmp); }
    const char *pkg = j_str(pv, "npm", j_str(pv, "package", ""));
    scopy(p->pkg, sizeof p->pkg, pkg);
    /* native Anthropic / Google APIs are not chat-completions endpoints */
    if ((strstr(pkg, "anthropic") || strstr(pkg, "google") || strstr(pkg, "bedrock")) && !strstr(pkg, "openai"))
        p->supported = 0;
    JV *opt = j_get(pv, "options");
    if (!opt) opt = j_get(pv, "settings");
    const char *base = j_str(opt, "baseURL", NULL);
    if (base) { ai_subst(base, cfgdir, tmp, sizeof tmp); scopy(p->base, sizeof p->base, tmp); }
    if (!p->base[0]) scopy(p->base, sizeof p->base, ai_default_base(id));
    const char *key = j_str(opt, "apiKey", NULL);
    if (key) {
        ai_subst(key, cfgdir, tmp, sizeof tmp);
        scopy(p->key, sizeof p->key, tmp);
        if (!strncmp(key, "{file:", 6)) snprintf(p->key_from, sizeof p->key_from, "file %.*s", (int)(strcspn(key + 6, "}")), key + 6);
        else if (!strncmp(key, "{env:", 5)) snprintf(p->key_from, sizeof p->key_from, "env %.*s", (int)(strcspn(key + 5, "}")), key + 5);
        else snprintf(p->key_from, sizeof p->key_from, "opencode.json");
    }
    JV *env = j_get(pv, "env");
    for (int i = 0; !p->key[0] && env && env->t == J_ARR && i < env->len; i++) {
        const char *e = env->v[i].t == J_STR ? getenv(env->v[i].s) : NULL;
        if (e && *e) { scopy(p->key, sizeof p->key, e); snprintf(p->key_from, sizeof p->key_from, "env %s", env->v[i].s); }
    }
    JV *models = j_get(pv, "models");
    for (int i = 0; models && models->t == J_OBJ && i < models->len; i++) {
        JV *mv = &models->v[i];
        if (j_num(mv, "disabled", 0)) continue;
        int tools = 1;
        if (j_get(mv, "tool_call")) tools = (int)j_num(mv, "tool_call", 1);
        JV *caps = j_get(mv, "capabilities");
        if (caps && j_get(caps, "tools")) tools = (int)j_num(caps, "tools", 1);
        JV *lim = j_get(mv, "limit");
        ai_add_model(p, models->k[i], j_str(mv, "modelID", j_str(mv, "id", NULL)), j_str(mv, "name", NULL), tools,
                     (long)j_num(lim, "context", 0), (long)j_num(lim, "output", 0));
        p->m[p->nm - 1].effort_mask = ai_effort_mask(mv);
    }
}

static void ai_free(void) {
    for (int i = 0; i < AIPn; i++) free(AIP[i].m);
    free(AIP);
    AIP = NULL;
    AIPn = 0;
}

static void ai_load(void) {
    ai_free();
    ai_conf_load();
    const char *home = getenv("HOME") ? getenv("HOME") : ".";
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char dir[PATH_MAX], cands[2][PATH_MAX + 32];
    if (xdg && *xdg) snprintf(dir, sizeof dir, "%s/opencode", xdg);
    else snprintf(dir, sizeof dir, "%s/.config/opencode", home);
    snprintf(cands[0], sizeof cands[0], "%s/opencode.json", dir);
    snprintf(cands[1], sizeof cands[1], "%s/opencode.jsonc", dir);
    ai_src[0] = 0;
    char root_model[256] = "";
    for (int c = 0; c < 2; c++) {
        char *data = read_file(cands[c], NULL);
        if (!data) continue;
        jsonc_clean(data);
        JV root;
        jp = data;
        while (*jp && *jp != '{') jp++;
        if (*jp && j_parse(&root)) {
            scopy(ai_src, sizeof ai_src, cands[c]);
            const char *keys[] = { "provider", "providers" };
            for (int k = 0; k < 2; k++) {
                JV *prov = j_get(&root, keys[k]);
                for (int i = 0; prov && prov->t == J_OBJ && i < prov->len; i++) ai_read_provider(prov->k[i], &prov->v[i], dir);
            }
            if (j_str(&root, "model", NULL)) ai_subst(j_str(&root, "model", ""), dir, root_model, sizeof root_model);
            j_free(&root);
        }
        free(data);
    }
    /* overrides from ai.conf, and fallbacks from <ID>_API_KEY */
    for (int i = 0; i < AIPn; i++) {
        AiProv *p = &AIP[i];
        int o = ai_ovr(p->id);
        if (o >= 0 && AIC.ovr[o].key[0]) { scopy(p->key, sizeof p->key, AIC.ovr[o].key); snprintf(p->key_from, sizeof p->key_from, "VidTerm (ai.conf)"); }
        if (o >= 0 && AIC.ovr[o].base[0]) scopy(p->base, sizeof p->base, AIC.ovr[o].base);
        if (o >= 0 && AIC.ovr[o].models[0]) ai_models_merge(p, AIC.ovr[o].models);
        if (!p->key[0]) {
            char var[96];
            snprintf(var, sizeof var, "%s_API_KEY", p->id);
            for (char *q = var; *q; q++) *q = *q == '-' ? '_' : (char)toupper((unsigned char)*q);
            if (getenv(var) && *getenv(var)) { scopy(p->key, sizeof p->key, getenv(var)); snprintf(p->key_from, sizeof p->key_from, "env %s", var); }
        }
    }
    /* custom providers from ai.conf (IDs are stable, the first one is "custom") */
    for (int ci = 0; ci < AIC.ncustom; ci++) {
        AiCustom *c = &AIC.custom[ci];
        if (!c->base[0]) continue;
        char id[64];
        ai_custom_id(ci, id, sizeof id);
        AiProv *p = ai_find_prov(id);
        if (p && !p->custom) { snprintf(id, sizeof id, "custom%d", ci + 1); p = ai_find_prov(id); }
        if (!p) p = ai_add_prov(id);
        p->custom = 1;
        p->ci = ci;
        scopy(p->name, sizeof p->name, c->name[0] ? c->name : "Custom");
        scopy(p->base, sizeof p->base, c->base);
        scopy(p->key, sizeof p->key, c->key);
        if (c->key[0]) snprintf(p->key_from, sizeof p->key_from, "VidTerm (ai.conf)");
        ai_models_merge(p, c->models);
    }
    /* apply saved thinking effort per model: think.<provider>/<model>=none|low|medium|high */
    {
        char pth[PATH_MAX];
        ai_conf_path(pth, sizeof pth);
        char *data = read_file(pth, NULL);
        if (data) {
            char *save2 = NULL;
            for (char *ln = strtok_r(data, "\n", &save2); ln; ln = strtok_r(NULL, "\n", &save2)) {
                if (strncmp(ln, "think.", 6)) continue;
                char *eq = strchr(ln, '=');
                if (!eq) continue;
                *eq = 0;
                const char *level = eq + 1;
                const char *slash = strchr(ln + 6, '/');
                if (!slash) continue;
                char prov[80];
                size_t plen = (size_t)(slash - (ln + 6));
                if (plen >= sizeof prov) plen = sizeof prov - 1;
                memcpy(prov, ln + 6, plen);
                prov[plen] = 0;
                const char *model = slash + 1;
                for (int i = 0; i < AIPn; i++) {
                    AiProv *pp = &AIP[i];
                    if (strcmp(pp->id, prov)) continue;
                    for (int k = 0; k < pp->nm; k++) {
                        if (!strcmp(pp->m[k].id, model)) {
                            ai_set_effort(&pp->m[k], level);
                            break;
                        }
                    }
                }
            }
            free(data);
        }
    }
    /* choose the model: ours, then OpenCode's default, then the first usable one */
    AI_SEL_P = AI_SEL_M = -1;
    const char *want[2] = { AIC.model, root_model };
    for (int w = 0; w < 2 && AI_SEL_P < 0; w++) {
        const char *sl = strchr(want[w], '/');
        if (!sl) continue;
        for (int i = 0; i < AIPn; i++) {
            if (strncmp(AIP[i].id, want[w], (size_t)(sl - want[w])) || AIP[i].id[sl - want[w]]) continue;
            for (int k = 0; k < AIP[i].nm; k++)
                if (!strcmp(AIP[i].m[k].id, sl + 1)) { AI_SEL_P = i; AI_SEL_M = k; }
        }
    }
    for (int i = 0; i < AIPn && AI_SEL_P < 0; i++)
        if (AIP[i].supported && AIP[i].nm) { AI_SEL_P = i; AI_SEL_M = 0; }
}

static AiProv *ai_prov(void) { return AI_SEL_P >= 0 && AI_SEL_P < AIPn ? &AIP[AI_SEL_P] : NULL; }
static AiModel *ai_model(void) {
    AiProv *p = ai_prov();
    return p && AI_SEL_M >= 0 && AI_SEL_M < p->nm ? &p->m[AI_SEL_M] : NULL;
}

/* "••••abcd" — never show a whole key */
static void key_mask(const char *key, char *out, size_t n) {
    size_t l = strlen(key);
    if (!l) { snprintf(out, n, "no key"); return; }
    snprintf(out, n, "••••%s", l > 8 ? key + l - 4 : "");
}

/* ---- HTTP through curl --------------------------------------------------- */
static int write_private_tmp(char *path, size_t n, const char *data, size_t len) {
    char tmpl[] = "/tmp/vidterm-agent-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return 0;
    fchmod(fd, 0600);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fd);
    scopy(path, n, tmpl);
    return off == len;
}

static void ai_unlink_request(char *hdr, char *body) {
    if (*hdr) unlink(hdr);
    if (*body) unlink(body);
    *hdr = *body = 0;
}

/* Start curl POST <base>/chat/completions on job `kind`; the key goes in a
 * private header file so it never shows up in the process list. */
static int ai_post(int kind, AiProv *p, const char *body, char *hdr_path, char *body_path) {
    Job *j = &JOBS[kind];
    if (j->active) return 0;
    SB h = { 0 };
    if (p->key[0]) sb_printf(&h, "Authorization: Bearer %s\n", p->key);
    sb_puts(&h, "Content-Type: application/json\nAccept: text/event-stream\nUser-Agent: vidterm/" APP_VERSION "\n");
    hdr_path[0] = body_path[0] = 0;
    int ok = write_private_tmp(hdr_path, PATH_MAX, sb_str(&h), h.n) &&
             write_private_tmp(body_path, PATH_MAX, body, strlen(body));
    sb_free(&h);
    if (!ok) {
        ai_unlink_request(hdr_path, body_path);
        return 0;
    }
    char url[640], hdr_arg[PATH_MAX + 2], body_arg[PATH_MAX + 2];
    size_t bl = strlen(p->base);
    snprintf(url, sizeof url, "%.*s/chat/completions", (int)(bl && p->base[bl - 1] == '/' ? bl - 1 : bl), p->base);
    snprintf(hdr_arg, sizeof hdr_arg, "@%s", hdr_path);
    snprintf(body_arg, sizeof body_arg, "@%s", body_path);
    char *argv[] = { "curl", "-sS", "-N", "--connect-timeout", "15", "--max-time", kind == JOB_AI ? "180" : "30",
                     "-H", hdr_arg, "--data-binary", body_arg, url, NULL };
    job_reset(j);
    if (job_spawn(j, argv, NULL, NULL)) return 1;
    ai_unlink_request(hdr_path, body_path);
    return 0;
}

/* GET an OpenAI-compatible endpoint (used for <base>/models). The key again
 * travels in a private header file, never in argv. */
static int ai_get(int kind, AiProv *p, const char *suffix, char *hdr_path) {
    Job *j = &JOBS[kind];
    if (j->active) return 0;
    SB h = { 0 };
    if (p->key[0]) sb_printf(&h, "Authorization: Bearer %s\n", p->key);
    sb_puts(&h, "Accept: application/json\nUser-Agent: vidterm/" APP_VERSION "\n");
    hdr_path[0] = 0;
    if (!write_private_tmp(hdr_path, PATH_MAX, sb_str(&h), h.n)) { sb_free(&h); return 0; }
    sb_free(&h);
    char url[640], hdr_arg[PATH_MAX + 2];
    size_t bl = strlen(p->base);
    snprintf(url, sizeof url, "%.*s%s", (int)(bl && p->base[bl - 1] == '/' ? bl - 1 : bl), p->base, suffix);
    snprintf(hdr_arg, sizeof hdr_arg, "@%s", hdr_path);
    char *argv[] = { "curl", "-sS", "-N", "--connect-timeout", "15", "--max-time", "30",
                     "-H", hdr_arg, url, NULL };
    job_reset(j);
    if (job_spawn(j, argv, NULL, NULL)) return 1;
    unlink(hdr_path);
    hdr_path[0] = 0;
    return 0;
}

/* ---- agent state ----------------------------------------------------------- */
enum { AM_USER, AM_AI, AM_TOOL, AM_ERR, AM_INFO };
typedef struct { int kind, ok; char *text; } AMsg;

enum { AG_IDLE, AG_STREAM, AG_RUN_TOOLS, AG_WAIT_RENDER };
enum { AG_NO_OUTPUT, AG_REASONING, AG_REPLY, AG_CALLS };

#define AG_MAX_TC 16
#define AG_MAX_STEPS 24
#define AG_IDLE_SECONDS 60
#define AG_FINISH_GRACE_MS 1000

static struct {
    int open, focus, closing, state, steps, scroll;
    Popup *pop;
    float slide, sweep;
    LineEdit in;
    AMsg *msg;
    int nmsg, msgcap, live;      /* live: transcript index being streamed */
    char **hist;
    int nhist, histcap;
    SB text, sse_err;
    struct { char id[160], name[64]; SB args; } tc[AG_MAX_TC];
    int ntc, next_tc;
    int activity, stream_done, closing_stream;
    char finish[32], hdr[PATH_MAX], body[PATH_MAX], wait_id[160];
    long ptok, ctok;
    double cost, t0, last_progress, finish_at;
    TUI_Animator greet, scan;
    char *guide;
    int rev;
} AG;

static void ag_add(int kind, const char *text) {
    if (AG.nmsg == AG.msgcap) {
        AG.msgcap = AG.msgcap ? AG.msgcap * 2 : 32;
        AG.msg = realloc(AG.msg, sizeof(AMsg) * (size_t)AG.msgcap);
    }
    AG.msg[AG.nmsg].kind = kind;
    AG.msg[AG.nmsg].ok = 1;
    AG.msg[AG.nmsg].text = strdup(text ? text : "");
    AG.nmsg++;
    AG.scroll = 0;
    AG.rev++;
    g_redraw = 1;
}

static void ag_set(int i, const char *text) {
    if (i < 0 || i >= AG.nmsg) return;
    free(AG.msg[i].text);
    AG.msg[i].text = strdup(text);
    AG.rev++;
    g_redraw = 1;
}

static void ag_hist(const char *json) {
    if (AG.nhist == AG.histcap) {
        AG.histcap = AG.histcap ? AG.histcap * 2 : 32;
        AG.hist = realloc(AG.hist, sizeof(char *) * (size_t)AG.histcap);
    }
    AG.hist[AG.nhist++] = strdup(json);
}

static int ag_is_user(const char *entry) {
    static const char prefix[] = "{\"role\":\"user\",";
    return !strncmp(entry, prefix, sizeof prefix - 1);
}

static void ag_clear(void) {
    for (int i = 0; i < AG.nmsg; i++) free(AG.msg[i].text);
    for (int i = 0; i < AG.nhist; i++) free(AG.hist[i]);
    AG.nmsg = AG.nhist = 0;
    AG.ptok = AG.ctok = 0;
    AG.cost = 0;
    AG.scroll = 0;
    AG.rev++;
    tui_animator_init_eased(&AG.greet, 1300, false, false, MOTION->drop);
    animate_for(1400);
}

/* ---- the system prompt ----------------------------------------------------- */
/* Built-in default for ~/.config/vidterm/system.prompt (written there on first use). */
static const char *AGENT_SYSTEM =
    "You are VidTerm Agent, an assistant built into VidTerm, a terminal text editor for Vidterminal "
    "storyboards. A .film storyboard is a plain-text script that Vidterminal renders into an MP4 with FFmpeg "
    "(and optional Supertonic narration). You work directly in the user's open document through the provided "
    "functions; every change appears in the editor immediately and the user can undo it with Ctrl+Z.\n"
    "\n"
    "# The .film language (summary)\n"
    "One command per line; lines starting with # are comments; quote text and paths that contain spaces.\n"
    "Project commands go before the first scene: canvas WIDTHxHEIGHT; fps N; export auto|native|720p|1080p|1440p|2160p; "
    "lang CODE; font PATH; music PATH [volume=G]; music-fx NAME [k=v]; captions off|soft|burn|both|auto [options]; "
    "subtitle FILE.srt.\n"
    "scene [\"Title\"] [TIME] starts a shot (without a duration it fits its narration or lasts 3s). Inside a scene, "
    "indented by two spaces: duration TIME; bg #RRGGBB; gradient #FROM #TO; image PATH; "
    "video PATH [in= out= speed= audio=true volume=]; text \"Content\" [size= x= y= color= bold=true box= start= end=]; "
    "overlay PATH [x= y= width= opacity= start= end= x_to= y_to=]; overlay-video PATH [...]; overlay-fx NAME [k=v]; "
    "sound PATH [at= in= out= volume=]; sound-fx NAME [k=v]; caption START END \"Text\"; chapter \"Name\"; "
    "say \"Script\" [lang= voice= speed= volume= pad_before= pad_after=]; voice-fx NAME [k=v]; effect NAME [k=v]; "
    "transition NAME [TIME] (blends out to the next scene; omit it on the last scene).\n"
    "Times: 2, 2.5s or 400ms. x/y/width are fractions of the frame measured from the top-left. Media paths are "
    "relative to the storyboard file.\n"
    "\n"
    "# How to work\n"
    "- Call get_document before editing so you know the exact current lines; line numbers are 1-based.\n"
    "- Prefer replace_lines / insert_lines for focused edits; use replace_document only to rewrite most of the file.\n"
    "- After changing a .film storyboard call check_storyboard and fix every reported problem before you finish.\n"
    "- Use list_effects and list_media to find real names and paths; never invent effect names or media files. "
    "Call get_film_guide when you need the full language reference.\n"
    "- Only render (render_video) or save (save_file) when the user asks; render_video waits for the result.\n"
    "- Use select_lines to show the user what you changed, and notify for short status messages.\n"
    "- For recent or timed subjects, call search_web before writing, and fetch_url to read a key source page, so the script reflects current facts rather than outdated knowledge. Note where the facts came from.\n"
    "- When the search provider is GitHub, search_web finds repositories by default; start the query with code:, issues: or users: to search those GitHub APIs instead (a token raises rate limits).\n"
    "- Keep replies short and concrete (a few sentences). `code` and **bold** are displayed; avoid tables.\n";

static void ag_system_path(char *out, size_t n) {
    char dir[PATH_MAX];
    config_dir(dir, sizeof dir);
    snprintf(out, n, "%.3000s/system.prompt", dir);
}

/* Make sure system.prompt exists (with the default text); returns 1 when it does. */
static int ag_system_ensure(void) {
    char p[PATH_MAX], dir[PATH_MAX];
    ag_system_path(p, sizeof p);
    if (file_exists(p)) return 1;
    config_dir(dir, sizeof dir);
    mkdirs(dir);
    FILE *f = fopen(p, "w");
    if (!f) return 0;
    fputs(AGENT_SYSTEM, f);
    fclose(f);
    return 1;
}

/* The editable prompt from system.prompt, re-read for every request so edits
 * apply immediately; falls back to the built-in text if it is missing or empty. */
static void ag_system_prompt(SB *b) {
    char p[PATH_MAX];
    ag_system_ensure();
    ag_system_path(p, sizeof p);
    char *text = read_file(p, NULL);
    int empty = 1;
    for (const char *q = text; q && *q; q++) if (!isspace((unsigned char)*q)) { empty = 0; break; }
    sb_puts(b, empty ? AGENT_SYSTEM : text);
    free(text);
    sb_puts(b, "\n# Editor right now\n");
    sb_printf(b, "File: %s%s\nLanguage: %s\nLines: %d\nCaret: line %d\n", D.path[0] ? D.path : "untitled (not saved yet)",
              doc_dirty() ? " (unsaved changes)" : "", lang_name(D.lang), D.buf.count, D.row + 1);
    if (D.lang == LANG_FILM) {
        scenes_parse();
        sb_printf(b, "Scenes: %d\n", LSn);
        if (ENG.error_line || ENG.error[0]) sb_printf(b, "Validation: problem at line %d: %s\n", ENG.error_line, ENG.error);
        else if (ENG.valid) sb_printf(b, "Validation: valid, %.2fs total\n", ENG.seconds);
    }
    sb_printf(b, "Vidterminal: %s\n", vt_ok ? "available" : "not found (checking and rendering are unavailable)");
    if (AIC.instructions[0]) sb_printf(b, "\n# Instructions from the user\n%s\n", AIC.instructions);
    char ap[PATH_MAX], dir[PATH_MAX];
    config_dir(dir, sizeof dir);
    snprintf(ap, sizeof ap, "%.3000s/agent.md", dir);
    char *extra = read_file(ap, NULL);
    if (extra) { sb_printf(b, "\n# More instructions (agent.md)\n%s\n", extra); free(extra); }
}

/* ---- tool definitions (OpenAI function-calling schema) --------------------- */
static const char *AGENT_TOOLS =
    "["
    "{\"type\":\"function\",\"function\":{\"name\":\"get_document\",\"description\":\"Return the open document with 1-based line numbers, plus its path and language.\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"get_editor_state\",\"description\":\"Caret, selection, current scene, unsaved state, theme and the latest validation result.\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"replace_lines\",\"description\":\"Replace lines start_line..end_line (inclusive, 1-based) with text. text may contain several lines; an empty text deletes the lines.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"start_line\":{\"type\":\"integer\"},\"end_line\":{\"type\":\"integer\"},\"text\":{\"type\":\"string\"}},\"required\":[\"start_line\",\"end_line\",\"text\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"insert_lines\",\"description\":\"Insert text as new lines after line after_line (0 inserts at the top).\",\"parameters\":{\"type\":\"object\",\"properties\":{\"after_line\":{\"type\":\"integer\"},\"text\":{\"type\":\"string\"}},\"required\":[\"after_line\",\"text\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"replace_document\",\"description\":\"Replace the whole document with text.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"find_replace\",\"description\":\"Replace occurrences of an exact string. Returns how many were replaced.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"find\":{\"type\":\"string\"},\"replace\":{\"type\":\"string\"},\"all\":{\"type\":\"boolean\",\"description\":\"replace every occurrence (default true)\"}},\"required\":[\"find\",\"replace\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"select_lines\",\"description\":\"Scroll to and select lines start_line..end_line so the user sees them.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"start_line\":{\"type\":\"integer\"},\"end_line\":{\"type\":\"integer\"}},\"required\":[\"start_line\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"check_storyboard\",\"description\":\"Validate the open .film storyboard with vidterminal. Returns ok, or the failing line and message, plus scene timings.\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"list_effects\",\"description\":\"List supported effects/transitions with their parameters and ranges.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\",\"enum\":[\"video\",\"audio\",\"overlay\",\"transition\",\"all\"]},\"query\":{\"type\":\"string\",\"description\":\"optional substring filter\"}}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"list_media\",\"description\":\"List image, video, audio, subtitle, font and LUT files next to the storyboard, with the command that uses each.\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"get_film_guide\",\"description\":\"The full .film language reference (vidterminal guide).\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"render_video\",\"description\":\"Save the storyboard and render it to an MP4; waits until the render finishes and returns the result.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"output\":{\"type\":\"string\",\"description\":\".mp4 path relative to the storyboard (default outputs/<name>.mp4)\"},\"export_size\":{\"type\":\"string\",\"enum\":[\"auto\",\"native\",\"720p\",\"1080p\",\"1440p\",\"2160p\"]}}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"save_file\",\"description\":\"Save the document; path is required when it has never been saved.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"open_file\",\"description\":\"Open a file in the editor (fails on unsaved changes unless discard_changes is true).\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"discard_changes\":{\"type\":\"boolean\"}},\"required\":[\"path\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"editor_command\",\"description\":\"Toggle an editor view or move between scenes.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\",\"enum\":[\"word wrap\",\"line numbers\",\"syntax colours\",\"show whitespace\",\"scenes panel\",\"timeline\",\"status bar\",\"next scene\",\"previous scene\",\"add scene\",\"next theme\"]}},\"required\":[\"command\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"set_theme\",\"description\":\"Switch the editor colour theme.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"enum\":[\"Midnight\",\"Daylight\",\"Nebula\",\"Ember\"]}},\"required\":[\"name\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"notify\",\"description\":\"Show a short notification toast to the user.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"message\":{\"type\":\"string\"},\"kind\":{\"type\":\"string\",\"enum\":[\"info\",\"ok\",\"warn\",\"error\"]}},\"required\":[\"message\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"search_web\",\"description\":\"Search the web for current information about a topic. Use this for recent, topical or time-sensitive subjects so your script reflects what is happening now, not just your training data. Returns up to max_results titles, URLs and snippets. With the GitHub provider, results are repositories; prefix the query with code:, issues: or users: to use those GitHub search APIs.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"what to search for\"},\"max_results\":{\"type\":\"integer\",\"description\":\"how many results to return (1-20, default 5)\"}},\"required\":[\"query\"]}}},"
    "{\"type\":\"function\",\"function\":{\"name\":\"fetch_url\",\"description\":\"Fetch a webpage's readable text (and title) from a URL so you can ground a script in details beyond search snippets. HTML is stripped; returns at most max_chars characters.\",\"parameters\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\",\"description\":\"http(s) URL to fetch\"},\"max_chars\":{\"type\":\"integer\",\"description\":\"max characters of text to return (default 4000)\"}},\"required\":[\"url\"]}}}"
    "]";

/* ---- running vidterminal synchronously (for tools) ------------------------- */
static int run_capture(char *const *args, const char *cwd, const char *stdin_path, char **out, char **err) {
    *out = *err = NULL;
    if (!vt_ok) return -1;
    char *argv[32];
    vt_argv(argv, 32, args);
    Job j;
    memset(&j, 0, sizeof j);
    if (!job_spawn(&j, argv, cwd, stdin_path)) return -1;
    double t0 = now_ms();
    int st = 0;
    for (;;) {
        if (!j.eof_o) job_drain(&j, j.fo, 0);
        if (!j.eof_e) job_drain(&j, j.fe, 1);
        if (j.eof_o && j.eof_e) { waitpid(j.pid, &st, 0); break; }
        if (now_ms() - t0 > 60000) { job_kill(&j); waitpid(j.pid, &st, 0); break; }
        struct pollfd pf[2] = { { j.fo, POLLIN, 0 }, { j.fe, POLLIN, 0 } };
        poll(pf, 2, 20);
    }
    close(j.fo);
    close(j.fe);
    *out = j.out ? j.out : strdup("");
    *err = j.err ? j.err : strdup("");
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---- web search & fetch (agent tools) ------------------------------------- */

static void url_encode_into(char *out, size_t n, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && o + 3 < n; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[o++] = (char)c;
        else { out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15]; }
    }
    out[o] = 0;
}

static const char *ai_search_type(void) {
    if (AIC.search_type[0]) return AIC.search_type;
    char b[512];
    scopy(b, sizeof b, AIC.search_base);
    for (char *q = b; *q; q++) *q = (char)tolower((unsigned char)*q);
    if (strstr(b, "brave")) return "brave";
    if (strstr(b, "serper")) return "serper";
    if (strstr(b, "tavily")) return "tavily";
    if (strstr(b, "bing")) return "bing";
    if (strstr(b, "exa")) return "exa";
    if (strstr(b, "parallel")) return "parallel";
    if (strstr(b, "firecrawl")) return "firecrawl";
    if (strstr(b, "tinyfish")) return "tinyfish";
    if (strstr(b, "github")) return "github";
    return "wikipedia";
}

/* Run any subprocess synchronously and capture its stdout/stderr. */
static int proc_capture(char *const argv[], char **out, char **err) {
    *out = *err = NULL;
    Job j;
    memset(&j, 0, sizeof j);
    if (!job_spawn(&j, argv, NULL, NULL)) return -1;
    double t0 = now_ms();
    int st = 0;
    for (;;) {
        if (!j.eof_o) job_drain(&j, j.fo, 0);
        if (!j.eof_e) job_drain(&j, j.fe, 1);
        if (j.eof_o && j.eof_e) { waitpid(j.pid, &st, 0); break; }
        if (now_ms() - t0 > 40000) { job_kill(&j); waitpid(j.pid, &st, 0); break; }
        struct pollfd pf[2] = { { j.fo, POLLIN, 0 }, { j.fe, POLLIN, 0 } };
        poll(pf, 2, 20);
    }
    close(j.fo);
    close(j.fe);
    *out = j.out ? j.out : strdup("");
    *err = j.err ? j.err : strdup("");
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static size_t web_entity(const char *p, char *out, size_t *o, size_t n) {
    /* p points at '&' */
    if (p[1] == '#') {
        const char *semi = strchr(p, ';');
        if (!semi || semi - p > 12) { if (*o + 1 < n) out[(*o)++] = '&'; return 1; }
        const char *dig = p + 2;
        int base = 10;
        if (*dig == 'x' || *dig == 'X') { base = 16; dig++; }
        int cp = (int)strtol(dig, NULL, base);
        size_t len = (size_t)(semi - p + 1);
        if (cp == 160 || cp == 0xA0) { if (*o + 1 < n) out[(*o)++] = ' '; }
        else if (cp >= 32 && cp < 0x10FFFF) { int k = utf8_encode(cp, out + *o); if (*o + k < n) *o += (size_t)k; }
        return len;
    }
    static const struct { const char *name; const char rep; } named[] = {
        { "amp;", '&' }, { "lt;", '<' }, { "gt;", '>' },
        { "quot;", '"' }, { "apos;", '\'' }, { "nbsp;", ' ' },
    };
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++)
        if (!strncmp(p + 1, named[i].name, strlen(named[i].name))) {
            if (*o + 1 < n) out[(*o)++] = named[i].rep;
            return strlen(named[i].name) + 1;
        }
    if (*o + 1 < n) out[(*o)++] = '&';
    return 1;
}

static void html_to_text(const char *in, char *out, size_t n) {
    size_t o = 0;
    int in_tag = 0;
    const char *skip = NULL;   /* closing tag we are skipping toward (script/style) */
    const char *p = in;
    while (*p && o + 2 < n) {
        if (in_tag) {
            if (*p == '>') in_tag = 0;
            p++;
            continue;
        }
        if (skip) {
            const char *end = strcasestr(p, skip);
            if (!end) break;
            p = end;
            skip = NULL;
            continue;
        }
        if (*p == '<') {
            if (!strncasecmp(p, "<script", 7)) { skip = "</script"; p += 7; continue; }
            if (!strncasecmp(p, "<style", 6)) { skip = "</style"; p += 6; continue; }
            in_tag = 1;
            p++;
            continue;
        }
        if (*p == '&') { p += web_entity(p, out, &o, n); continue; }
        if (isspace((unsigned char)*p)) {
            while (isspace((unsigned char)*p)) p++;
            if (o && out[o - 1] != ' ') out[o++] = ' ';
            continue;
        }
        out[o++] = *p++;
    }
    while (o && out[o - 1] == ' ') o--;
    out[o] = 0;
}

static void html_extract_title(const char *in, char *out, size_t n) {
    out[0] = 0;
    const char *t = strcasestr(in, "<title");
    if (!t) return;
    const char *gt = strchr(t, '>');
    if (!gt) return;
    const char *close = strcasestr(gt + 1, "</title");
    if (!close) return;
    size_t l = (size_t)(close - (gt + 1));
    if (l >= n) l = n - 1;
    char tmp[1024];
    if (l >= sizeof tmp) l = sizeof tmp - 1;
    memcpy(tmp, gt + 1, l);
    tmp[l] = 0;
    html_to_text(tmp, out, n);
}

/* GitHub's search API exposes a separate endpoint per resource. A query may
 * start with a kind prefix ("repos:", "code:", "issues:", "users:"); when it
 * does not, repository search is used. The prefix is removed before the query
 * is sent so the API receives just the search terms. */
static const char *github_search_kind(const char *q, const char **term) {
    static const struct { const char *prefix, *kind; } map[] = {
        { "repositories:", "repositories" }, { "repos:", "repositories" }, { "repo:", "repositories" },
        { "code:", "code" },
        { "issues:", "issues" }, { "issue:", "issues" }, { "prs:", "issues" }, { "pr:", "issues" },
        { "users:", "users" }, { "user:", "users" },
    };
    *term = q ? q : "";
    while (isspace((unsigned char)**term)) (*term)++;
    for (size_t i = 0; i < ARRAY_LEN(map); i++) {
        size_t l = strlen(map[i].prefix);
        if (strncasecmp(*term, map[i].prefix, l)) continue;
        const char *t = *term + l;
        while (isspace((unsigned char)*t)) t++;
        if (!*t) break;
        *term = t;
        return map[i].kind;
    }
    return "repositories";
}

static int str_ends_with(const char *s, size_t n, const char *suffix) {
    size_t l = strlen(suffix);
    return n >= l && !strncasecmp(s + n - l, suffix, l);
}

/* Build a GitHub search URL. An empty base means the public API; a bare
 * api.github.com base is expanded to /search/<kind> so the provider works
 * without asking the user to remember the exact endpoint. */
static void github_search_url(const char *base, const char *kind, const char *term,
                              int n, char *out, size_t outn) {
    static const char *resources[] = { "repositories", "code", "issues", "users" };
    char endpoint[512];
    if (!base || !*base) {
        snprintf(endpoint, sizeof endpoint, "https://api.github.com/search/%s", kind);
    } else {
        size_t l = strlen(base);
        while (l && base[l - 1] == '/') l--;
        int done = 0;
        /* A full search URL in the config still follows the query prefix. */
        for (size_t i = 0; i < ARRAY_LEN(resources); i++) {
            char suffix[32];
            snprintf(suffix, sizeof suffix, "/search/%s", resources[i]);
            if (!str_ends_with(base, l, suffix)) continue;
            snprintf(endpoint, sizeof endpoint, "%.*s%s", (int)(l - strlen(resources[i])), base, kind);
            done = 1;
            break;
        }
        if (!done && str_ends_with(base, l, "api.github.com"))
            snprintf(endpoint, sizeof endpoint, "%.*s/search/%s", (int)l, base, kind);
        else if (!done && str_ends_with(base, l, "/search"))
            snprintf(endpoint, sizeof endpoint, "%.*s/%s", (int)l, base, kind);
        else if (!done)
            snprintf(endpoint, sizeof endpoint, "%.*s", (int)l, base);
    }
    char enc[2000];
    url_encode_into(enc, sizeof enc, term);
    const char *extra = "";
    if (!strcmp(kind, "repositories")) extra = "&sort=stars&order=desc";
    else if (!strcmp(kind, "issues")) extra = "&sort=updated&order=desc";
    else if (!strcmp(kind, "users")) extra = "&sort=followers&order=desc";
    snprintf(out, outn, "%s%sq=%s&per_page=%d%s", endpoint,
             strchr(endpoint, '?') ? "&" : "?", enc, n, extra);
}

/* Execute one web request. Returns the curl exit status; *out holds the body. */
static int web_request(const char *type, const char *base, const char *key,
                       const char *q, int n, char **out, char **err) {
    int post = !strcmp(type, "serper") || !strcmp(type, "tavily") ||
               !strcmp(type, "exa") || !strcmp(type, "parallel") || !strcmp(type, "firecrawl");
    const char *ep = (base && *base) ? base : "";

    const char *git_term = q, *git_kind = "repositories";
    if (!strcmp(type, "github")) git_kind = github_search_kind(q, &git_term);

    char htxt[1800];
    if (!strcmp(type, "github"))
        snprintf(htxt, sizeof htxt, "Accept: %s\nUser-Agent: vidterm/" APP_VERSION
                 "\nX-GitHub-Api-Version: 2022-11-28\n",
                 !strcmp(git_kind, "code") ? "application/vnd.github.text-match+json"
                                           : "application/vnd.github+json");
    else
        snprintf(htxt, sizeof htxt, "Accept: application/json\nUser-Agent: vidterm/" APP_VERSION "\n");
    if (post)
        snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "Content-Type: application/json\n");
    if (key && *key) {
        if (!strcmp(type, "brave")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "X-Subscription-Token: %s\n", key);
        else if (!strcmp(type, "bing")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "Ocp-Apim-Subscription-Key: %s\n", key);
        else if (!strcmp(type, "serper")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "X-API-KEY: %s\n", key);
        else if (!strcmp(type, "exa")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "x-api-key: %s\n", key);
        else if (!strcmp(type, "parallel")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "x-api-key: %s\n", key);
        else if (!strcmp(type, "firecrawl")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "Authorization: Bearer %s\n", key);
        else if (!strcmp(type, "tinyfish")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "X-API-Key: %s\n", key);
        else if (!strcmp(type, "github")) snprintf(htxt + strlen(htxt), sizeof htxt - strlen(htxt), "Authorization: Bearer %s\n", key);
    }

    char hdr_p[PATH_MAX], body_p[PATH_MAX] = "";
    if (!write_private_tmp(hdr_p, sizeof hdr_p, htxt, strlen(htxt))) return -1;
    char hdr_arg[PATH_MAX + 2], body_arg[PATH_MAX + 2];
    snprintf(hdr_arg, sizeof hdr_arg, "@%s", hdr_p);

    char url[3200], enc[2000];
    SB body = { 0 };
    url_encode_into(enc, sizeof enc, q);
    const char *target = url;
    if (post) {
        if (!strcmp(type, "serper")) {
            sb_printf(&body, "{\"q\":"); sb_json(&body, q);
            sb_printf(&body, ",\"num\":%d}", n);
        } else if (!strcmp(type, "tavily")) {
            sb_printf(&body, "{\"api_key\":"); sb_json(&body, key ? key : "");
            sb_printf(&body, ",\"query\":"); sb_json(&body, q);
            sb_printf(&body, ",\"max_results\":%d,\"search_depth\":\"advanced\"}", n);
        } else if (!strcmp(type, "exa")) {
            sb_printf(&body, "{\"query\":"); sb_json(&body, q);
            sb_printf(&body, ",\"numResults\":%d,\"contents\":{\"highlights\":true}}", n);
        } else if (!strcmp(type, "parallel")) {
            sb_printf(&body, "{\"objective\":"); sb_json(&body, q);
            sb_printf(&body, ",\"search_queries\":["); sb_json(&body, q);
            sb_printf(&body, "]}");
        } else { /* firecrawl */
            sb_printf(&body, "{\"query\":"); sb_json(&body, q);
            sb_printf(&body, ",\"limit\":%d}", n);
        }
        if (!write_private_tmp(body_p, sizeof body_p, sb_str(&body), body.n))
            { unlink(hdr_p); sb_free(&body); return -1; }
        snprintf(body_arg, sizeof body_arg, "@%s", body_p);
        target = ep;
    } else {
        if (!strcmp(type, "wikipedia"))
            snprintf(url, sizeof url, "https://en.wikipedia.org/w/api.php?action=query&list=search&srsearch=%s&format=json&srlimit=%d", enc, n);
        else if (!strcmp(type, "tinyfish"))
            snprintf(url, sizeof url, "%s?query=%s&location=US&language=en", ep, enc);
        else if (!strcmp(type, "github"))
            github_search_url(ep, git_kind, git_term, n, url, sizeof url);
        else
            snprintf(url, sizeof url, "%s%sq=%s&count=%d", ep, strchr(ep, '?') ? "&" : "?", enc, n);
    }

    char *argv[24];
    int ac = 0;
    argv[ac++] = "curl"; argv[ac++] = "-sS"; argv[ac++] = "-L"; argv[ac++] = "-f";
    argv[ac++] = "--connect-timeout"; argv[ac++] = "10";
    argv[ac++] = "--max-time"; argv[ac++] = "30";
    argv[ac++] = "-H"; argv[ac++] = hdr_arg;
    if (post) { argv[ac++] = "--data-binary"; argv[ac++] = body_arg; }
    argv[ac++] = (char *)target;
    argv[ac] = NULL;

    int st = proc_capture(argv, out, err);
    unlink(hdr_p);
    if (body_p[0]) unlink(body_p);
    sb_free(&body);
    return st;
}

static void web_add(SB *r, const char *title, const char *url, const char *snip, int *count) {
    sb_printf(r, "%s{\"title\":", *count ? "," : "");
    sb_json(r, title && *title ? title : "");
    sb_puts(r, ",\"url\":");
    sb_json(r, url ? url : "");
    sb_puts(r, ",\"snippet\":");
    sb_json(r, snip ? snip : "");
    sb_puts(r, "}");
    (*count)++;
}

/* Snippet fields are strings on some providers, arrays of excerpts on others. */
static const char *web_snip(JV *it, const char *key) {
    JV *v = j_get(it, key);
    if (!v) return NULL;
    if (v->t == J_STR) return v->s;
    if (v->t == J_ARR && v->len && v->v[0].t == J_STR) return v->v[0].s;
    return NULL;
}

static int web_parse(const char *type, const char *body, SB *r, int maxn) {
    JV root;
    if (!j_load(&root, body)) return 0;
    int count = 0;
    int wiki = !strcmp(type, "wikipedia");
    JV *arr = NULL;
    const char *tt = "title", *tu = "url", *ts = "snippet";
    if (!strcmp(type, "brave")) {
        arr = j_get(j_get(&root, "web"), "results");
        tt = "title"; tu = "url"; ts = "description";
    } else if (!strcmp(type, "bing")) {
        arr = j_get(j_get(&root, "webPages"), "value");
        tt = "name"; tu = "url"; ts = "snippet";
    } else if (!strcmp(type, "serper")) {
        arr = j_get(&root, "organic"); tu = "link";
    } else if (!strcmp(type, "tavily")) {
        arr = j_get(&root, "results"); ts = "content";
    } else if (!strcmp(type, "exa") || !strcmp(type, "parallel")) {
        arr = j_get(&root, "results");
        if (!strcmp(type, "parallel")) ts = "excerpts";
    } else if (!strcmp(type, "firecrawl")) {
        arr = j_get(&root, "data"); ts = "description";
    } else if (!strcmp(type, "tinyfish")) {
        arr = j_get(&root, "results"); ts = "snippet";
    } else if (!strcmp(type, "github")) {
        arr = j_get(&root, "items"); tt = "full_name"; tu = "html_url"; ts = "description";
    } else if (wiki) {
        arr = j_get(j_get(&root, "query"), "search");
    }
    if (arr && arr->t == J_ARR) {
        char snbuf[2000], urlbuf[256], tbuf[512];
        for (int i = 0; i < arr->len && count < maxn; i++) {
            JV *it = &arr->v[i];
            if (it->t != J_OBJ) continue;
            const char *t = j_str(it, tt, NULL);
            const char *ul = wiki ? NULL : j_str(it, tu, NULL);
            const char *snraw;
            char meta[120];
            meta[0] = 0;
            if (!strcmp(type, "exa")) {
                snraw = web_snip(it, "highlights");
                if (!snraw || !*snraw) snraw = j_str(it, "summary", NULL);
                if (!snraw || !*snraw) snraw = j_str(it, "text", NULL);
            } else if (!strcmp(type, "github")) {
                JV *repo = j_get(it, "repository");
                const char *full = j_str(it, "full_name", NULL);
                if (!full) full = j_str(repo, "full_name", NULL);
                const char *login = j_str(it, "login", NULL);
                const char *issue = j_str(it, "title", NULL);
                const char *path = j_str(it, "path", NULL);
                if (login && !issue && !path) {
                    /* user or organisation */
                    t = login;
                    snraw = j_str(it, "bio", NULL);
                    const char *ty = j_str(it, "type", NULL);
                    double followers = j_num(it, "followers", 0);
                    if (ty && *ty) scopy(meta, sizeof meta, ty);
                    if (followers > 0)
                        snprintf(meta + strlen(meta), sizeof meta - strlen(meta),
                                 "%s%.0f followers", meta[0] ? " · " : "", followers);
                } else if (issue) {
                    /* issue or pull request */
                    t = issue;
                    snraw = j_str(it, "body", NULL);
                    if (!full) {
                        const char *rurl = j_str(it, "repository_url", NULL);
                        const char *p = rurl ? strstr(rurl, "/repos/") : NULL;
                        if (p) full = p + 7;
                    }
                    double number = j_num(it, "number", 0);
                    const char *state = j_str(it, "state", NULL);
                    if (full && *full) snprintf(meta, sizeof meta, "%s", full);
                    if (number > 0)
                        snprintf(meta + strlen(meta), sizeof meta - strlen(meta), "%s#%.0f",
                                 meta[0] ? " " : "", number);
                    if (state && *state)
                        snprintf(meta + strlen(meta), sizeof meta - strlen(meta), "%s%s",
                                 meta[0] ? " · " : "", state);
                } else if (path) {
                    /* file found by code search */
                    snprintf(tbuf, sizeof tbuf, "%s%s%s", full && *full ? full : "",
                             full && *full && *path ? "/" : "", path);
                    t = tbuf;
                    JV *tm = j_get(it, "text_matches");
                    snraw = tm && tm->t == J_ARR && tm->len
                                ? j_str(&tm->v[0], "fragment", NULL) : NULL;
                    if (full && *full) snprintf(meta, sizeof meta, "%s", full);
                } else {
                    /* repository */
                    t = full;
                    snraw = j_str(it, "description", NULL);
                    double stars = j_num(it, "stargazers_count", 0);
                    const char *lang = j_str(it, "language", NULL);
                    if (stars > 0 || (lang && *lang)) {
                        if (lang && *lang) snprintf(meta, sizeof meta, "%s", lang);
                        if (stars > 0)
                            snprintf(meta + strlen(meta), sizeof meta - strlen(meta), "%s⭐ %.0f",
                                     meta[0] ? " · " : "", stars);
                    }
                }
            } else {
                snraw = web_snip(it, ts);
            }
            snbuf[0] = 0;
            if (snraw && *snraw) { html_to_text(snraw, snbuf, sizeof snbuf); if (!snbuf[0]) scopy(snbuf, sizeof snbuf, snraw); }
            /* issue bodies and long descriptions can dwarf the useful fields */
            if (!strcmp(type, "github") && strlen(snbuf) > 600) {
                size_t cut = 600;
                while (cut && ((unsigned char)snbuf[cut] & 0xC0) == 0x80) cut--;
                snbuf[cut] = 0;
                strcat(snbuf, "…");
            }
            const char *sn = snraw && snbuf[0] ? snbuf : snraw;
            if (meta[0]) {
                size_t l = strlen(snbuf);
                snprintf(snbuf + l, sizeof snbuf - l, "%s%s", l ? " · " : "", meta);
                sn = snbuf;
            }
            if (wiki && t && *t) {
                double pid = j_num(it, "pageid", 0);
                if (pid > 0) snprintf(urlbuf, sizeof urlbuf, "https://en.wikipedia.org/?curid=%.0f", pid);
                ul = urlbuf[0] ? urlbuf : NULL;
            }
            if ((!t || !*t) && (!ul || !*ul) && (!sn || !*sn)) continue;
            web_add(r, t, ul, sn, &count);
        }
    }
    j_free(&root);
    return count;
}

static void tool_search_web(SB *r, JV *a) {
    const char *q = j_str(a, "query", "");
    int n = iclamp((int)j_num(a, "max_results", 5), 1, 20);
    if (!*q) { sb_puts(r, "{\"ok\":false,\"error\":\"query is required\"}"); return; }
    const char *type = ai_search_type();
    int has_default = !strcmp(type, "wikipedia") || !strcmp(type, "github");
    if (!has_default && !AIC.search_base[0]) {
        sb_puts(r, "{\"ok\":false,\"error\":\"no search API base URL configured · pick a provider and URL in AI → Web search & fetch… (or leave it on auto)\"}");
        return;
    }
    char *out = NULL, *err = NULL;
    int st = web_request(type, AIC.search_base, AIC.search_key, q, n, &out, &err);
    if (st != 0 || !out[0]) {
        char why[1200];
        scopy(why, sizeof why, err && *err ? err : "web search failed");
        if (!strcmp(type, "github") && !AIC.search_key[0] &&
            (strstr(why, "401") || strstr(why, "403") || strstr(why, "429"))) {
            const char *term;
            const char *kind = github_search_kind(q, &term);
            const char *hint = !strcmp(kind, "code")
                ? " · GitHub code search requires a token (AI → Web search & fetch…)"
                : " · add a GitHub token in AI → Web search & fetch… to raise rate limits";
            snprintf(why + strlen(why), sizeof why - strlen(why), "%s", hint);
        }
        sb_printf(r, "{\"ok\":false,\"error\":"); sb_json(r, why);
        sb_puts(r, "}"); free(out); free(err); return;
    }
    SB items = { 0 };
    int count = web_parse(type, out, &items, n);
    free(out); free(err);
    sb_puts(r, "{\"ok\":true,\"query\":"); sb_json(r, q);
    sb_printf(r, ",\"provider\":\"%s\",\"results\":[", type);
    sb_puts(r, sb_str(&items));
    sb_printf(r, "],\"count\":%d}", count);
    sb_free(&items);
}

static void tool_fetch_url(SB *r, JV *a) {
    const char *u = j_str(a, "url", "");
    long cap = (long)j_num(a, "max_chars", 4000);
    if (!u || !*u || (strncmp(u, "http://", 7) && strncmp(u, "https://", 8)))
        { sb_puts(r, "{\"ok\":false,\"error\":\"url must start with http:// or https://\"}"); return; }
    static const char htxt[] = "Accept: text/html,application/xhtml+xml,*/*\nUser-Agent: Mozilla/5.0 (compatible; vidterm/1.0)\n";
    char hdr_p[PATH_MAX];
    if (!write_private_tmp(hdr_p, sizeof hdr_p, htxt, sizeof htxt - 1))
        { sb_puts(r, "{\"ok\":false,\"error\":\"cannot write temporary headers\"}"); return; }
    char hdr_arg[PATH_MAX + 2];
    snprintf(hdr_arg, sizeof hdr_arg, "@%s", hdr_p);
    char *argv[] = { "curl", "-sS", "-L", "-f", "--connect-timeout", "10", "--max-time", "40",
                     "-H", hdr_arg, (char *)u, NULL };
    char *out = NULL, *err = NULL;
    int st = proc_capture(argv, &out, &err);
    unlink(hdr_p);
    if (st != 0 || !out[0]) {
        sb_printf(r, "{\"ok\":false,\"error\":"); sb_json(r, err && *err ? err : "could not fetch URL");
        sb_puts(r, "}"); free(out); free(err); return;
    }
    char title[1024], textual[20000];
    html_extract_title(out, title, sizeof title);
    html_to_text(out, textual, sizeof textual);
    free(out); free(err);
    if (cap < 1) cap = 1;
    if ((long)strlen(textual) > cap) textual[cap] = 0;
    sb_puts(r, "{\"ok\":true,\"url\":"); sb_json(r, u);
    sb_puts(r, ",\"title\":"); sb_json(r, title);
    sb_puts(r, ",\"text\":"); sb_json(r, textual);
    sb_puts(r, "}");
}

/* ---- tool implementations ---------------------------------------------------- */
static void flash_lines(int r0, int r1) {
    g_flash_r0 = r0;
    g_flash_r1 = r1;
    g_flash_t = now_ms();
    animate_for(1300);
}

static wint_t *text_lines(const char *text, int *n) {
    char *t = strdup(text);
    size_t l = strlen(t);
    if (l && t[l - 1] == '\n') t[--l] = 0;       /* a trailing newline does not add a line */
    wint_t *w = utf8_to_wtext(t, n);
    free(t);
    return w;
}

/* Replace rows r0..r1 (0-based, inclusive; r1 = r0 - 1 inserts) with text. */
static int doc_splice(int r0, int r1, const char *text, int delete_only) {
    edit_begin(HK_BULK);
    sel_clear();
    if (r1 >= r0) buf_remove_lines(&D.buf, r0, r1 - r0 + 1);
    int added = 0;
    if (!delete_only) {
        int n;
        wint_t *w = text_lines(text, &n);
        int i = 0, r = r0;
        for (;;) {
            int k = i;
            while (k < n && w[k] != '\n') k++;
            buf_insert_lines(&D.buf, r, 1);
            line_insert_n(&D.buf.lines[r], 0, w + i, k - i);
            r++;
            added++;
            if (k >= n) break;
            i = k + 1;
        }
        free(w);
    }
    if (D.buf.count == 0) buf_insert_lines(&D.buf, 0, 1);
    D.row = iclamp(r0 + imax(0, added - 1), 0, D.buf.count - 1);
    D.col = D.buf.lines[D.row].len;
    undo_break = 1;
    edit_end();
    if (added) flash_lines(r0, r0 + added - 1);
    goto_line(D.row, D.col);
    return added;
}

static void tool_document(SB *r) {
    char *text = NULL;
    SB body = { 0 };
    int limit = imin(D.buf.count, 4000);
    for (int i = 0; i < limit; i++) {
        text = wtext_to_utf8(D.buf.lines[i].chars, D.buf.lines[i].len);
        sb_printf(&body, "%d| %s\n", i + 1, text);
        free(text);
    }
    if (limit < D.buf.count) sb_printf(&body, "... (%d more lines not shown)\n", D.buf.count - limit);
    sb_puts(r, "{\"path\":");
    sb_json(r, D.path[0] ? D.path : "untitled");
    sb_printf(r, ",\"language\":\"%s\",\"line_count\":%d,\"unsaved\":%s,\"text\":", lang_name(D.lang), D.buf.count,
              doc_dirty() ? "true" : "false");
    sb_json(r, sb_str(&body));
    sb_puts(r, "}");
    sb_free(&body);
}

static void tool_state(SB *r) {
    scenes_parse();
    int cur = scene_at_row(D.row);
    sb_printf(r, "{\"caret_line\":%d,\"caret_column\":%d,\"unsaved\":%s,\"theme\":\"%s\",\"scene_count\":%d,", D.row + 1,
              D.col + 1, doc_dirty() ? "true" : "false", T->name, LSn);
    if (cur >= 0) { sb_printf(r, "\"current_scene\":{\"number\":%d,\"line\":%d,\"title\":", cur + 1, LS[cur].line + 1); sb_json(r, LS[cur].title); sb_puts(r, "},"); }
    if (sel_active()) {
        int sr, sc, er, ec, n;
        sel_bounds(&sr, &sc, &er, &ec);
        wint_t *w = buf_range_text(&D.buf, sr, sc, er, ec, &n);
        char *s = wtext_to_utf8(w, imin(n, 4000));
        sb_printf(r, "\"selection\":{\"start_line\":%d,\"end_line\":%d,\"text\":", sr + 1, er + 1);
        sb_json(r, s);
        sb_puts(r, "},");
        free(w);
        free(s);
    }
    if (ENG.error_line || ENG.error[0]) { sb_printf(r, "\"validation\":{\"ok\":false,\"line\":%d,\"error\":", ENG.error_line); sb_json(r, ENG.error); sb_puts(r, "}"); }
    else sb_printf(r, "\"validation\":{\"ok\":%s}", ENG.valid ? "true" : "\"unknown\"");
    sb_puts(r, "}");
}

static void tool_check(SB *r) {
    if (D.lang != LANG_FILM) { sb_puts(r, "{\"ok\":false,\"error\":\"the open file is not a .film storyboard\"}"); return; }
    if (!vt_ok) { sb_puts(r, "{\"ok\":false,\"error\":\"vidterminal.py was not found\"}"); return; }
    char tmpl[PATH_MAX];
    size_t len;
    char *text = buf_to_utf8(&D.buf, 0, &len);
    int okw = write_private_tmp(tmpl, sizeof tmpl, text, len);
    free(text);
    if (!okw) { sb_puts(r, "{\"ok\":false,\"error\":\"cannot write a temporary file\"}"); return; }
    char dir[PATH_MAX];
    doc_dir(dir, sizeof dir);
    char *args[] = { "inspect", "--format", "film", "-", NULL };
    char *out, *err;
    run_capture(args, dir, tmpl, &out, &err);
    unlink(tmpl);
    /* feed the editor's own validation state too */
    Job fake;
    memset(&fake, 0, sizeof fake);
    fake.out = out;
    fake.err = err;
    on_inspect(&fake);
    ENG.gen = D.gen;
    if (ENG.valid) {
        sb_printf(r, "{\"ok\":true,\"duration_seconds\":%.2f,\"fps\":%d,\"canvas\":\"%dx%d\",\"scenes\":[", ENG.seconds, ENG.fps, ENG.w, ENG.h);
        for (int i = 0; i < ENG.n; i++) {
            sb_printf(r, "%s{\"scene\":%d,\"title\":", i ? "," : "", i + 1);
            sb_json(r, ENG.sc[i].title);
            sb_printf(r, ",\"start\":%.2f,\"seconds\":%.2f}", ENG.fps ? ENG.sc[i].start / (double)ENG.fps : 0,
                      ENG.fps ? ENG.sc[i].dur / (double)ENG.fps : 0);
        }
        sb_puts(r, "]}");
    } else {
        sb_printf(r, "{\"ok\":false,\"line\":%d,\"error\":", ENG.error_line);
        sb_json(r, ENG.error[0] ? ENG.error : "invalid storyboard");
        sb_puts(r, "}");
    }
    free(out);
    free(err);
}

static void tool_effects(SB *r, JV *a) {
    if (!FXn && vt_ok) {
        char *args[] = { "effects", NULL };
        char *out, *err;
        run_capture(args, NULL, NULL, &out, &err);
        Job fake;
        memset(&fake, 0, sizeof fake);
        fake.out = out;
        fake.err = err;
        on_catalog(&fake);
        free(out);
        free(err);
    }
    const char *kind = j_str(a, "kind", "all"), *q = j_str(a, "query", "");
    sb_puts(r, "{\"effects\":[");
    int n = 0;
    for (int i = 0; i < FXn; i++) {
        if (strcmp(kind, "all") && strcmp(kind, FX[i].kind)) continue;
        if (*q && !str_icontains(FX[i].name, q)) continue;
        const char *cmd = !strcmp(FX[i].kind, "video") ? "effect" : !strcmp(FX[i].kind, "overlay") ? "overlay-fx"
                        : !strcmp(FX[i].kind, "audio") ? "sound-fx|voice-fx|music-fx" : "transition";
        sb_printf(r, "%s{\"kind\":\"%s\",\"command\":\"%s\",\"name\":", n++ ? "," : "", FX[i].kind, cmd);
        sb_json(r, FX[i].name);
        sb_puts(r, ",\"defaults\":");
        sb_json(r, FX[i].params);
        sb_puts(r, ",\"ranges\":");
        sb_json(r, FX[i].detail);
        sb_puts(r, "}");
    }
    sb_printf(r, "],\"count\":%d}", n);
}

static void tool_media(SB *r) {
    static const char *cmds[] = { "image / overlay", "video / overlay-video", "sound / music", "subtitle", "font",
                                  "effect lut file=" };
    media_scan();
    sb_puts(r, "{\"media\":[");
    for (int i = 0; i < MEDIAn; i++) {
        sb_printf(r, "%s{\"path\":", i ? "," : "");
        sb_json(r, MEDIA[i].rel);
        sb_printf(r, ",\"bytes\":%ld,\"use_with\":\"%s\"}", MEDIA[i].size, cmds[MEDIA[i].type]);
    }
    sb_printf(r, "],\"count\":%d}", MEDIAn);
}

static int agent_start_render(const char *out_rel, const char *size, char *err, size_t errn) {
    if (!vt_ok) { snprintf(err, errn, "vidterminal.py was not found"); return 0; }
    if (RD.active) { snprintf(err, errn, "a render is already running"); return 0; }
    if (!D.path[0]) { snprintf(err, errn, "the document has never been saved: call save_file with a path first"); return 0; }
    if (doc_dirty() && !write_file(D.path)) { snprintf(err, errn, "saving failed"); return 0; }
    char dir[PATH_MAX], stem[PATH_MAX], rel[PATH_MAX], full[PATH_MAX * 2];
    doc_dir(dir, sizeof dir);
    scopy(stem, sizeof stem, path_base(D.path));
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    if (out_rel && *out_rel) scopy(rel, sizeof rel, out_rel);
    else snprintf(rel, sizeof rel, "outputs/%.200s.mp4", stem);
    if (strlen(rel) < 4 || strcasecmp(rel + strlen(rel) - 4, ".mp4")) { snprintf(err, errn, "output must end in .mp4"); return 0; }
    path_join(full, sizeof full, dir, rel);
    path_abs(full, RD.out, sizeof RD.out);
    char outdir[PATH_MAX];
    path_dir(RD.out, outdir, sizeof outdir);
    mkdirs(outdir);
    char *args[12];
    int n = 0;
    args[n++] = "render"; args[n++] = D.path; args[n++] = "-o"; args[n++] = RD.out; args[n++] = "-v"; args[n++] = "--json";
    char sz[32];
    if (size && *size && strcmp(size, "auto")) { scopy(sz, sizeof sz, size); args[n++] = "--export-size"; args[n++] = sz; }
    args[n] = NULL;
    scenes_parse();
    render_start("render", args, dir, LSn + 2);
    if (!RD.active) { snprintf(err, errn, "could not start vidterminal"); return 0; }
    return 1;
}

static int find_editor_action(const char *cmd) {
    static const struct { const char *name; int action; } map[] = {
        { "word wrap", A_WRAP }, { "line numbers", A_LINENUM }, { "syntax colours", A_SYNTAX },
        { "show whitespace", A_WHITESPACE }, { "scenes panel", A_SIDE }, { "timeline", A_TIMELINE },
        { "status bar", A_STATUSBAR }, { "next scene", A_NEXTSCENE }, { "previous scene", A_PREVSCENE },
        { "add scene", A_INS_SCENE }, { "next theme", A_THEME },
    };
    for (int i = 0; i < ARRAY_LEN(map); i++) if (!strcasecmp(map[i].name, cmd)) return map[i].action;
    return 0;
}

static void do_action(int a, int arg);

/* Run one tool; returns a JSON result (malloc'd), or NULL when it completes later (render). */
static char *agent_tool(const char *name, const char *args_json, const char *call_id, char *summary, size_t sn) {
    JV a;
    memset(&a, 0, sizeof a);
    if (args_json && strchr(args_json, '{')) j_load(&a, args_json);
    SB r = { 0 };
    char err[256] = "";
    scopy(summary, sn, name);
    if (!strcmp(name, "get_document")) {
        tool_document(&r);
        snprintf(summary, sn, "read the document (%d lines)", D.buf.count);
    } else if (!strcmp(name, "get_editor_state")) {
        tool_state(&r);
        snprintf(summary, sn, "looked at the editor state");
    } else if (!strcmp(name, "replace_lines") || !strcmp(name, "insert_lines")) {
        int ins = name[0] == 'i';
        int s = ins ? (int)j_num(&a, "after_line", 0) + 1 : (int)j_num(&a, "start_line", 0);
        int e = ins ? s - 1 : (int)j_num(&a, "end_line", s);
        const char *text = j_str(&a, "text", NULL);
        if (!text) snprintf(err, sizeof err, "text is required");
        else if (s < 1 || s > D.buf.count + 1 || e > D.buf.count || (!ins && e < s))
            snprintf(err, sizeof err, "line range %d-%d is outside 1-%d", s, e, D.buf.count);
        else {
            int del = ins ? 0 : e - s + 1;
            int added = doc_splice(s - 1, s - 1 + del - 1, text, !ins && !*text);
            sb_printf(&r, "{\"ok\":true,\"removed_lines\":%d,\"inserted_lines\":%d,\"line_count\":%d}", del, added, D.buf.count);
            if (ins) snprintf(summary, sn, "inserted %d line%s after line %d", added, added == 1 ? "" : "s", s - 1);
            else snprintf(summary, sn, "edited lines %d–%d (−%d +%d)", s, e, del, added);
        }
    } else if (!strcmp(name, "replace_document")) {
        const char *text = j_str(&a, "text", NULL);
        if (!text) snprintf(err, sizeof err, "text is required");
        else {
            doc_set_text(text);
            flash_lines(0, D.buf.count - 1);
            sb_printf(&r, "{\"ok\":true,\"line_count\":%d}", D.buf.count);
            snprintf(summary, sn, "rewrote the document (%d lines)", D.buf.count);
        }
    } else if (!strcmp(name, "find_replace")) {
        const char *f = j_str(&a, "find", ""), *rp = j_str(&a, "replace", "");
        int all = (int)j_num(&a, "all", 1);
        if (!*f) snprintf(err, sizeof err, "find must not be empty");
        else {
            int fnn, rnn, count = 0;
            wint_t *fw = utf8_to_wtext(f, &fnn), *rw = utf8_to_wtext(rp, &rnn);
            edit_begin(HK_BULK);
            int first = -1, last = -1;
            for (int row = 0; row < D.buf.count && (all || !count); row++) {
                Line *l = &D.buf.lines[row];
                for (int c = 0; c + fnn <= l->len && (all || !count); c++) {
                    if (memcmp(l->chars + c, fw, sizeof(wint_t) * (size_t)fnn)) continue;
                    line_delete_n(l, c, fnn);
                    line_insert_n(l, c, rw, rnn);
                    c += rnn - 1;
                    count++;
                    if (first < 0) first = row;
                    last = row;
                }
            }
            undo_break = 1;
            doc_clamp();
            edit_end();
            if (first >= 0) flash_lines(first, last);
            free(fw);
            free(rw);
            sb_printf(&r, "{\"ok\":true,\"replaced\":%d}", count);
            snprintf(summary, sn, "replaced %d occurrence%s", count, count == 1 ? "" : "s");
        }
    } else if (!strcmp(name, "select_lines")) {
        int s = iclamp((int)j_num(&a, "start_line", 1), 1, D.buf.count);
        int e = iclamp((int)j_num(&a, "end_line", s), s, D.buf.count);
        goto_line(s - 1, 0);
        sel_set(s - 1, 0, e - 1, D.buf.lines[e - 1].len);
        flash_lines(s - 1, e - 1);
        sb_puts(&r, "{\"ok\":true}");
        snprintf(summary, sn, "selected lines %d–%d", s, e);
    } else if (!strcmp(name, "check_storyboard")) {
        tool_check(&r);
        if (ENG.valid) snprintf(summary, sn, "checked: valid · %d scene%s · %.1fs", ENG.n, ENG.n == 1 ? "" : "s", ENG.seconds);
        else snprintf(summary, sn, "checked: line %d: %.120s", ENG.error_line, ENG.error);
    } else if (!strcmp(name, "list_effects")) {
        tool_effects(&r, &a);
        snprintf(summary, sn, "listed %s effects", j_str(&a, "kind", "all"));
    } else if (!strcmp(name, "list_media")) {
        tool_media(&r);
        snprintf(summary, sn, "listed %d media file%s", MEDIAn, MEDIAn == 1 ? "" : "s");
    } else if (!strcmp(name, "get_film_guide")) {
        if (!AG.guide) {
            char *args[] = { "guide", NULL };
            char *out, *e2;
            if (run_capture(args, NULL, NULL, &out, &e2) == 0) AG.guide = out; else free(out);
            free(e2);
        }
        if (!AG.guide) snprintf(err, sizeof err, "vidterminal guide is unavailable");
        else { sb_puts(&r, "{\"guide\":"); sb_json(&r, AG.guide); sb_puts(&r, "}"); snprintf(summary, sn, "read the .film guide"); }
    } else if (!strcmp(name, "render_video")) {
        if (agent_start_render(j_str(&a, "output", ""), j_str(&a, "export_size", "auto"), err, sizeof err)) {
            scopy(AG.wait_id, sizeof AG.wait_id, call_id);
            AG.state = AG_WAIT_RENDER;
            AG.t0 = now_ms();
            snprintf(summary, sn, "rendering %s…", path_base(RD.out));
            j_free(&a);
            sb_free(&r);
            return NULL;
        }
    } else if (!strcmp(name, "save_file")) {
        const char *p = j_str(&a, "path", "");
        char full[PATH_MAX * 2], dir[PATH_MAX];
        doc_dir(dir, sizeof dir);
        if (*p) path_join(full, sizeof full, dir, p);
        else scopy(full, sizeof full, D.path);
        if (!full[0]) snprintf(err, sizeof err, "a path is required: the document has never been saved");
        else if (!write_file(full)) snprintf(err, sizeof err, "could not write %.200s", full);
        else { sb_puts(&r, "{\"ok\":true,\"path\":"); sb_json(&r, D.path); sb_puts(&r, "}"); snprintf(summary, sn, "saved %s", path_base(D.path)); }
    } else if (!strcmp(name, "open_file")) {
        const char *p = j_str(&a, "path", "");
        char full[PATH_MAX * 2], dir[PATH_MAX];
        doc_dir(dir, sizeof dir);
        path_join(full, sizeof full, dir, p);
        if (!*p) snprintf(err, sizeof err, "path is required");
        else if (doc_dirty() && !j_num(&a, "discard_changes", 0)) snprintf(err, sizeof err, "the current document has unsaved changes: save it first or pass discard_changes=true");
        else if (!load_file(full)) snprintf(err, sizeof err, "could not open %.200s", full);
        else { sb_printf(&r, "{\"ok\":true,\"line_count\":%d}", D.buf.count); snprintf(summary, sn, "opened %s", path_base(D.path)); }
    } else if (!strcmp(name, "editor_command")) {
        int act = find_editor_action(j_str(&a, "command", ""));
        if (!act) snprintf(err, sizeof err, "unknown command");
        else { do_action(act, -1); sb_puts(&r, "{\"ok\":true}"); scopy(summary, sn, j_str(&a, "command", "")); }
    } else if (!strcmp(name, "set_theme")) {
        const char *tn = j_str(&a, "name", "");
        int found = -1;
        for (int i = 0; i < NTHEMES; i++) if (!strcasecmp(THEMES[i].name, tn)) found = i;
        if (found < 0) snprintf(err, sizeof err, "unknown theme");
        else {
            S.theme = found;
            theme_apply();
            config_save();
            sb_puts(&r, "{\"ok\":true}");
            snprintf(summary, sn, "theme → %s", T->name);
        }
    } else if (!strcmp(name, "notify")) {
        const char *k = j_str(&a, "kind", "info");
        int kind = !strcmp(k, "ok") ? MSG_OK : !strcmp(k, "warn") ? MSG_WARN : !strcmp(k, "error") ? MSG_ERR : MSG_INFO;
        toast(kind, "Agent\n%s", j_str(&a, "message", ""));
        sb_puts(&r, "{\"ok\":true}");
        snprintf(summary, sn, "notified you");
    } else if (!strcmp(name, "search_web")) {
        const char *q = j_str(&a, "query", "");
        tool_search_web(&r, &a);
        int ok = !strstr(sb_str(&r), "\"ok\":false");
        if (ok) snprintf(summary, sn, "searched the web for \"%.60s\"", q);
    } else if (!strcmp(name, "fetch_url")) {
        const char *u = j_str(&a, "url", "");
        tool_fetch_url(&r, &a);
        int ok = !strstr(sb_str(&r), "\"ok\":false");
        if (ok) {
            const char *host = u;
            if (!strncmp(host, "https://", 8)) host += 8;
            else if (!strncmp(host, "http://", 7)) host += 7;
            const char *slash = strchr(host, '/');
            snprintf(summary, sn, "fetched %.*s", slash ? (int)(slash - host) : 200, host);
        }
    } else {
        snprintf(err, sizeof err, "unknown function %s", name);
    }
    if (err[0]) {
        sb_clear(&r);
        sb_puts(&r, "{\"ok\":false,\"error\":");
        sb_json(&r, err);
        sb_puts(&r, "}");
        snprintf(summary, sn, "%s failed: %s", name, err);
    }
    j_free(&a);
    char *res = strdup(sb_str(&r));
    sb_free(&r);
    return res;
}

/* ---- the request/response loop ------------------------------------------------ */
static void agent_request(void);

static void ag_tool_result(const char *id, const char *content) {
    SB m = { 0 };
    sb_puts(&m, "{\"role\":\"tool\",\"tool_call_id\":");
    sb_json(&m, id);
    sb_puts(&m, ",\"content\":");
    sb_json(&m, content);
    sb_puts(&m, "}");
    ag_hist(sb_str(&m));
    sb_free(&m);
}

static int ag_read_error(JV *root) {
    JV *errv = j_get(root, "error");
    if (!errv || errv->t == J_NULL) return 0;
    const char *err = errv->t == J_STR ? errv->s : j_str(errv, "message", "");
    sb_puts(&AG.sse_err, *err ? err : "Provider returned an error");
    return 1;
}

/* Parse one line of the server-sent event stream. */
static void agent_sse_line(Job *j, char *line) {
    (void)j;
    if (AG.closing_stream || AG.stream_done || AG.sse_err.n) return;
    if (!strncmp(line, "data:", 5)) {
        const char *d = line + 5;
        d += strspn(d, " \t");
        if (!strncmp(d, "[DONE]", 6) && !d[6 + strspn(d + 6, " \t\r")]) {
            AG.stream_done = 1;
            return;
        }
        JV root;
        if (!j_load(&root, d)) return;
        if (ag_read_error(&root)) { j_free(&root); return; }
        JV *ch = j_get(&root, "choices");
        JV *c0 = ch && ch->t == J_ARR && ch->len ? &ch->v[0] : NULL;
        JV *delta = j_get(c0, "delta");
        int activity = AG_NO_OUTPUT;
        const char *rs = j_str(delta, "reasoning_content", "");
        if (!*rs) rs = j_str(delta, "reasoning", "");
        if (!*rs) rs = j_str(delta, "reasoning_text", "");
        if (*rs) activity = AG_REASONING;
        const char *t = j_str(delta, "content", "");
        if (*t) {
            sb_puts(&AG.text, t);
            if (AG.live < 0) { ag_add(AM_AI, ""); AG.live = AG.nmsg - 1; }
            ag_set(AG.live, sb_str(&AG.text));
            activity = AG_REPLY;
        }
        JV *tcs = j_get(delta, "tool_calls");
        for (int i = 0; tcs && tcs->t == J_ARR && i < tcs->len; i++) {
            JV *tc = &tcs->v[i], *fn = j_get(tc, "function");
            const char *id = j_str(tc, "id", ""), *name = j_str(fn, "name", ""), *args = j_str(fn, "arguments", "");
            if (!*id && !*name && !*args) continue;
            double index = j_num(tc, "index", i);
            if (!(index >= 0 && index < AG_MAX_TC) || index != (int)index) {
                sb_puts(&AG.sse_err, "Provider returned too many or invalid tool calls");
                break;
            }
            int idx = (int)index;
            if (AG.ntc <= idx) AG.ntc = idx + 1;
            if (*id) scopy(AG.tc[idx].id, sizeof AG.tc[idx].id, id);
            if (*name) scopy(AG.tc[idx].name, sizeof AG.tc[idx].name, name);
            if (*args) sb_puts(&AG.tc[idx].args, args);
            activity = AG_CALLS;
        }
        if (activity != AG_NO_OUTPUT) {
            AG.activity = activity;
            AG.last_progress = now_ms();
        }
        const char *fr = j_str(c0, "finish_reason", "");
        if (*fr && !AG.finish[0]) {
            scopy(AG.finish, sizeof AG.finish, fr);
            AG.finish_at = now_ms();
        }
        JV *u = j_get(&root, "usage");
        if (u) {
            AG.ptok += (long)j_num(u, "prompt_tokens", 0);
            AG.ctok += (long)j_num(u, "completion_tokens", 0);
            AG.cost += j_num(u, "cost", 0);
        }
        j_free(&root);
        g_redraw = 1;
    } else if (line[strspn(line, " \t\r\n")] == '{') {
        /* a plain JSON error body (HTTP 4xx/5xx) */
        JV root;
        if (j_load(&root, line)) {
            ag_read_error(&root);
            j_free(&root);
        }
    }
}

/* Heartbeats and empty deltas do not extend the time allowed without output.
 * A finished SSE stream need not wait for the HTTP connection itself to close. */
static void agent_tick(double now) {
    Job *j = &JOBS[JOB_AI];
    if (AG.state != AG_STREAM || !j->active || AG.closing_stream) return;
    if (!AG.stream_done && !AG.sse_err.n) {
        if (AG.finish[0]) {
            if (now - AG.finish_at < AG_FINISH_GRACE_MS) return;  /* allow the final usage chunk */
        } else {
            if (now - AG.last_progress < AG_IDLE_SECONDS * 1000.0) return;
            sb_printf(&AG.sse_err, "No model output for %ds · retry or switch models", AG_IDLE_SECONDS);
        }
    }
    AG.closing_stream = 1;
    job_kill(j);
}

static void ag_finish_turn(int sound) {
    AG.state = AG_IDLE;
    g_agent_busy = 0;
    AG.live = -1;
    if (sound) sfx(SFX_OPEN);
    g_redraw = 1;
}

static void ag_release_tools(void) {
    for (int i = 0; i < AG.ntc; i++) sb_free(&AG.tc[i].args);
    memset(AG.tc, 0, sizeof AG.tc);
    AG.ntc = AG.next_tc = 0;
    AG.wait_id[0] = 0;
}

static void ag_abort_turn(void) {
    ag_release_tools();
    /* Don't send a half-finished turn back to the provider. Leave prior turns and editor changes intact. */
    while (AG.nhist) {
        char *entry = AG.hist[--AG.nhist];
        int user = ag_is_user(entry);
        free(entry);
        if (user) break;
    }
    ag_finish_turn(0);
}

static void ag_fail(const char *error) {
    char line[600];
    snprintf(line, sizeof line, "%.*s", (int)strcspn(error, "\r\n"), error);
    ag_add(AM_ERR, line);
    msg(MSG_ERR, "Agent: %s", line);
    ag_abort_turn();
    bell();
}

/* A terminal marker alone doesn't make truncated tool arguments safe to run. */
static int ag_tools_complete(void) {
    for (int i = 0; i < AG.ntc; i++) {
        if (!AG.tc[i].name[0]) return 0;
        JV args;
        jp = sb_str(&AG.tc[i].args);
        j_ws();
        if (*jp != '{') return 0;
        int ok = j_parse(&args);
        j_ws();
        ok = ok && !*jp;
        j_free(&args);
        if (!ok) return 0;
    }
    return 1;
}

static void agent_continue(void);

static void agent_on_done(Job *j) {
    /* A final line without a newline, or a plain multi-line JSON error. */
    if (j->out && j->out_scan < j->on) agent_sse_line(j, j->out + j->out_scan);
    if (j->out && j->out[strspn(j->out, " \t\r\n")] == '{') agent_sse_line(j, j->out);
    ai_unlink_request(AG.hdr, AG.body);
    const char *error = NULL;
    char detail[96];
    if (AG.sse_err.n) error = sb_str(&AG.sse_err);
    else if (!AG.stream_done && !AG.finish[0]) {
        error = !j->ok && j->err && *j->err ? j->err : "Provider disconnected before completing the reply";
    } else if (!strcmp(AG.finish, "length")) {
        error = "Model reached its output limit · retry with a smaller request";
    } else if (AG.finish[0] && strcmp(AG.finish, "stop") && strcmp(AG.finish, "tool_calls")) {
        snprintf(detail, sizeof detail, "Provider ended the reply: %s", AG.finish);
        error = detail;
    } else if ((AG.ntc && !ag_tools_complete()) || (!AG.ntc && !strcmp(AG.finish, "tool_calls"))) {
        error = "Provider sent an incomplete tool call · no tool from this reply was run";
    } else if (!AG.ntc && !AG.text.n) {
        error = "Provider completed the request without a reply or tool call";
    }
    if (error) { ag_fail(error); return; }
    /* remember the assistant turn (text and/or tool calls) */
    SB m = { 0 };
    sb_puts(&m, "{\"role\":\"assistant\",\"content\":");
    if (AG.text.n) sb_json(&m, sb_str(&AG.text)); else sb_puts(&m, AG.ntc ? "null" : "\"\"");
    if (AG.ntc) {
        sb_puts(&m, ",\"tool_calls\":[");
        for (int i = 0; i < AG.ntc; i++) {
            if (!AG.tc[i].id[0]) snprintf(AG.tc[i].id, sizeof AG.tc[i].id, "call_%d_%d", AG.steps, i);
            sb_printf(&m, "%s{\"id\":", i ? "," : "");
            sb_json(&m, AG.tc[i].id);
            sb_puts(&m, ",\"type\":\"function\",\"function\":{\"name\":");
            sb_json(&m, AG.tc[i].name);
            sb_puts(&m, ",\"arguments\":");
            sb_json(&m, AG.tc[i].args.n ? sb_str(&AG.tc[i].args) : "{}");
            sb_puts(&m, "}}");
        }
        sb_puts(&m, "]");
    }
    sb_puts(&m, "}");
    ag_hist(sb_str(&m));
    sb_free(&m);
    AG.live = -1;
    if (!AG.ntc) { ag_finish_turn(1); return; }
    agent_continue();
}

/* Execute pending tool calls in order; pauses at an asynchronous one. */
static void agent_continue(void) {
    AG.state = AG_RUN_TOOLS;
    AG.t0 = now_ms();
    while (AG.next_tc < AG.ntc) {
        int i = AG.next_tc++;
        char summary[300];
        ag_add(AM_TOOL, AG.tc[i].name);
        int ti = AG.nmsg - 1;
        render_frame();
        char *res = agent_tool(AG.tc[i].name, sb_str(&AG.tc[i].args), AG.tc[i].id, summary, sizeof summary);
        ag_set(ti, summary);
        if (!res) return;    /* waiting for a render */
        AG.msg[ti].ok = !strstr(res, "\"ok\":false");
        ag_tool_result(AG.tc[i].id, res);
        free(res);
    }
    ag_release_tools();
    if (++AG.steps >= AG_MAX_STEPS) {
        ag_add(AM_INFO, "Stopped after many steps · send a message to continue");
        ag_finish_turn(0);
        return;
    }
    agent_request();
}

/* Called by the render job when it ends. */
static void agent_render_finished(int ok, const char *out, const char *error) {
    if (AG.state != AG_WAIT_RENDER) return;
    SB r = { 0 };
    if (ok) { sb_puts(&r, "{\"ok\":true,\"output\":"); sb_json(&r, out); sb_printf(&r, ",\"seconds\":%.1f}", RD.last_secs); }
    else { sb_puts(&r, "{\"ok\":false,\"error\":"); sb_json(&r, error && *error ? error : "render failed"); sb_puts(&r, "}"); }
    for (int i = AG.nmsg - 1; i >= 0; i--)
        if (AG.msg[i].kind == AM_TOOL) {
            char s[300];
            if (ok) snprintf(s, sizeof s, "rendered %.200s in %.1fs", path_base(out), RD.last_secs);
            else snprintf(s, sizeof s, "render failed: %.200s", error ? error : "");
            ag_set(i, s);
            AG.msg[i].ok = ok;
            break;
        }
    ag_tool_result(AG.wait_id, sb_str(&r));
    sb_free(&r);
    agent_continue();
}

static void ag_begin_stream(void) {
    sb_clear(&AG.text);
    sb_clear(&AG.sse_err);
    AG.live = -1;
    AG.finish[0] = 0;
    AG.stream_done = AG.closing_stream = 0;
    AG.activity = AG_NO_OUTPUT;
    AG.t0 = AG.last_progress = now_ms();
    AG.state = AG_STREAM;
    g_agent_busy = 1;
    tui_animator_init(&AG.scan, 1400, true, false);
}

static void agent_request(void) {
    AiProv *p = ai_prov();
    AiModel *m = ai_model();
    if (!p || !m) { ag_fail("No model selected · AI → Model… (Ctrl+T)"); return; }
    if (!p->supported) { ag_fail("This provider's API is not OpenAI-compatible · pick another model"); return; }
    if (!p->base[0]) { ag_fail("This provider has no base URL · AI → Providers & keys…"); return; }
    /* keep the conversation bounded: drop the oldest turns at a user message */
    size_t total = 0;
    for (int i = 0; i < AG.nhist; i++) total += strlen(AG.hist[i]);
    while (total > 600000 && AG.nhist > 2) {
        int cut = 1;
        while (cut < AG.nhist && !ag_is_user(AG.hist[cut])) cut++;
        if (cut >= AG.nhist) break;
        for (int i = 0; i < cut; i++) { total -= strlen(AG.hist[i]); free(AG.hist[i]); }
        memmove(AG.hist, AG.hist + cut, sizeof(char *) * (size_t)(AG.nhist - cut));
        AG.nhist -= cut;
    }
    SB b = { 0 }, sys = { 0 };
    ag_system_prompt(&sys);
    sb_puts(&b, "{\"model\":");
    sb_json(&b, m->api_id);
    sb_printf(&b, ",\"stream\":true,\"max_tokens\":%ld,\"messages\":[{\"role\":\"system\",\"content\":", m->out > 0 ? (m->out < 16384 ? m->out : 16384) : 8192);
    sb_json(&b, sb_str(&sys));
    sb_puts(&b, "}");
    for (int i = 0; i < AG.nhist; i++) { sb_puts(&b, ","); sb_puts(&b, AG.hist[i]); }
    sb_puts(&b, "]");
    if (m->tools) { sb_puts(&b, ",\"tools\":"); sb_puts(&b, AGENT_TOOLS); sb_puts(&b, ",\"tool_choice\":\"auto\""); }
    ai_append_effort(&b, p, m);
    sb_puts(&b, "}");
    sb_free(&sys);
    ag_begin_stream();
    JOBS[JOB_AI].on_out_line = agent_sse_line;
    JOBS[JOB_AI].on_line = NULL;
    JOBS[JOB_AI].on_done = agent_on_done;
    if (!ai_post(JOB_AI, p, sb_str(&b), AG.hdr, AG.body)) ag_fail("Could not start the provider request");
    sb_free(&b);
}

static int agent_send(const char *text) {
    if (AG.state != AG_IDLE || JOBS[JOB_AI].active) { bell(); return 0; }
    ag_add(AM_USER, text);
    SB m = { 0 };
    sb_puts(&m, "{\"role\":\"user\",\"content\":");
    sb_json(&m, text);
    sb_puts(&m, "}");
    ag_hist(sb_str(&m));
    sb_free(&m);
    AG.steps = 0;
    agent_request();
    return 1;
}

static void agent_stop(void) {
    if (AG.state == AG_IDLE) return;
    if (JOBS[JOB_AI].active) {
        JOBS[JOB_AI].on_out_line = NULL;
        JOBS[JOB_AI].on_done = NULL;
        job_kill(&JOBS[JOB_AI]);
        ai_unlink_request(AG.hdr, AG.body);
    }
    ag_add(AM_INFO, "Stopped");
    ag_abort_turn();
}

/* ---- connection test -------------------------------------------------------------- */
static char ai_test_hdr[PATH_MAX], ai_test_body[PATH_MAX];
static double ai_test_t0;
static char ai_test_what[300];

static void on_ai_test(Job *j) {
    unlink(ai_test_hdr);
    unlink(ai_test_body);
    double ms = now_ms() - ai_test_t0;
    JV root;
    char res[600];
    int ok = 0;
    if (j_load(&root, j->out)) {
        JV *errv = j_get(&root, "error");
        JV *ch = j_get(&root, "choices");
        if (errv) snprintf(res, sizeof res, "%.400s", errv->t == J_STR ? errv->s : j_str(errv, "message", "error"));
        else if (ch && ch->t == J_ARR && ch->len) {
            const char *c = j_str(j_get(&ch->v[0], "message"), "content", "");
            snprintf(res, sizeof res, "replied \"%.60s\" in %.0f ms", c, ms);
            ok = 1;
        } else snprintf(res, sizeof res, "unexpected response");
        j_free(&root);
    } else {
        snprintf(res, sizeof res, "%.400s", j->err && *j->err ? j->err : "no response (check the base URL)");
        res[strcspn(res, "\n")] = 0;
    }
    toast(ok ? MSG_OK : MSG_ERR, "%s %s\n%s", ok ? "Connected:" : "Test failed:", ai_test_what, res);
    msg(ok ? MSG_OK : MSG_ERR, "AI test %s: %s", ai_test_what, res);
    if (AG.open) ag_add(ok ? AM_INFO : AM_ERR, res);
    if (!ok) bell();
}

static void ai_test(AiProv *p, AiModel *m) {
    if (!p || !m) { msg(MSG_ERR, "Pick a model first (AI → Model…)"); bell(); return; }
    if (JOBS[JOB_AITEST].active) { msg(MSG_WARN, "A test is already running"); return; }
    SB b = { 0 };
    sb_puts(&b, "{\"model\":");
    sb_json(&b, m->api_id);
    sb_puts(&b, ",\"max_tokens\":16,\"messages\":[{\"role\":\"user\",\"content\":\"Reply with exactly: OK\"}]}");
    snprintf(ai_test_what, sizeof ai_test_what, "%s/%s", p->id, m->id);
    JOBS[JOB_AITEST].on_done = on_ai_test;
    JOBS[JOB_AITEST].on_line = NULL;
    JOBS[JOB_AITEST].on_out_line = NULL;
    ai_test_t0 = now_ms();
    if (ai_post(JOB_AITEST, p, sb_str(&b), ai_test_hdr, ai_test_body)) msg(MSG_BUSY, "Testing %s…", ai_test_what);
    else { msg(MSG_ERR, "Could not start curl"); bell(); }
    sb_free(&b);
}

/* ---- model discovery ------------------------------------------------------- */
/* GET <base>/models and merge the advertised ids into the provider. Results
 * are remembered in ai.conf, so a later launch sees them without a request.
 * Only providers that are explicitly configured (opencode.json or a custom
 * entry) are ever contacted; nothing is discovered from a built-in list. */
static char ai_detect_hdr[PATH_MAX], ai_detect_id[96];

/* Remember detected ids: custom providers store them on their entry; other
 * providers use one models.<provider> override. */
static void ai_detect_save(AiProv *p, const char *ids) {
    if (!p || !ids || !*ids) return;
    if (p->custom && p->ci >= 0 && p->ci < AIC.ncustom) {
        ai_list_add(AIC.custom[p->ci].models, sizeof AIC.custom[p->ci].models, ids);
    } else {
        int o = ai_ovr(p->id);
        if (o < 0 && AIC.n < MAX_AI_OVR) {
            o = AIC.n++;
            memset(&AIC.ovr[o], 0, sizeof AIC.ovr[o]);
            scopy(AIC.ovr[o].prov, 64, p->id);
        }
        if (o >= 0) ai_list_add(AIC.ovr[o].models, sizeof AIC.ovr[o].models, ids);
    }
    ai_conf_save();
}

static void on_ai_detect(Job *j) {
    unlink(ai_detect_hdr);
    ai_detect_hdr[0] = 0;
    char ids[4096];
    int found = (j->out && *j->out) ? ai_parse_model_ids(j->out, ids, sizeof ids) : 0;
    if (!found) {
        char res[400];
        const char *src = j->err && *j->err ? j->err : j->out && *j->out ? j->out : "no response";
        snprintf(res, sizeof res, "%.300s", src);
        res[strcspn(res, "\r\n")] = 0;
        msg(MSG_ERR, "Model detection failed for %s: %s", ai_detect_id, res);
        toast(MSG_ERR, "Model detection failed\n%s: %s", ai_detect_id, res);
        if (AG.open) { char b[600]; snprintf(b, sizeof b, "Model detection failed: %.400s", res); ag_add(AM_ERR, b); }
        bell();
        return;
    }
    AiProv *p = ai_find_prov(ai_detect_id);
    if (!p) { ai_load(); p = ai_find_prov(ai_detect_id); }
    int added = p ? ai_models_merge(p, ids) : 0;
    if (p) ai_detect_save(p, ids);
    if (p && p->nm && (AI_SEL_P < 0 || !ai_model())) {
        AI_SEL_P = (int)(p - AIP);
        AI_SEL_M = 0;
        snprintf(AIC.model, sizeof AIC.model, "%s/%s", p->id, p->m[0].id);
        ai_conf_save();
    }
    msg(MSG_OK, "%s: %d model%s found, %d new", p ? p->name : ai_detect_id, found, found == 1 ? "" : "s", added);
    toast(MSG_OK, "Models detected\n%s · %d available · %d new", p ? p->name : ai_detect_id, found, added);
    if (AG.open) {
        char b[300];
        snprintf(b, sizeof b, "%s: detected %d model%s (%d new)", p ? p->name : ai_detect_id, found, found == 1 ? "" : "s", added);
        ag_add(AM_INFO, b);
    }
    g_redraw = 1;
}

static void ai_detect_models(AiProv *p) {
    if (!p) { msg(MSG_ERR, "Pick a provider first (AI → Providers…)"); bell(); return; }
    if (!p->supported) { msg(MSG_WARN, "%s uses an API VidTerm cannot query", p->name); bell(); return; }
    if (!p->base[0]) { msg(MSG_WARN, "%s has no base URL (AI → Providers…)", p->name); bell(); return; }
    if (JOBS[JOB_AIDETECT].active) { msg(MSG_WARN, "Model detection is already running"); return; }
    scopy(ai_detect_id, sizeof ai_detect_id, p->id);
    ai_detect_hdr[0] = 0;
    JOBS[JOB_AIDETECT].on_done = on_ai_detect;
    JOBS[JOB_AIDETECT].on_line = NULL;
    JOBS[JOB_AIDETECT].on_out_line = NULL;
    if (ai_get(JOB_AIDETECT, p, "/models", ai_detect_hdr)) msg(MSG_BUSY, "Detecting models from %s…", p->name);
    else { msg(MSG_ERR, "Could not start curl"); bell(); }
}

/* ---- agent diagnosis ------------------------------------------------------- */
/* The diagnostic is a normal AI-menu command, not a second menu or panel. */
static SB agent_diag_report;
static char agent_diag_hdr[PATH_MAX], agent_diag_body[PATH_MAX];

static void agent_diag_done(Job *j) {
    unlink(agent_diag_hdr);
    unlink(agent_diag_body);
    agent_diag_hdr[0] = agent_diag_body[0] = 0;

    int liveok = 0;
    if (j->out && *j->out) {
        JV root;
        if (j_load(&root, j->out)) {
            JV *errv = j_get(&root, "error");
            JV *ch = j_get(&root, "choices");
            if (errv) {
                sb_printf(&agent_diag_report, "test failed: %.200s\n",
                          errv->t == J_STR ? errv->s : j_str(errv, "message", "request failed"));
            } else if (ch && ch->t == J_ARR && ch->len) {
                const char *reply = j_str(j_get(&ch->v[0], "message"), "content", "");
                sb_printf(&agent_diag_report, "connected · replied \"%.200s\"\n", reply);
                liveok = 1;
            } else {
                sb_printf(&agent_diag_report, "unexpected response: %.200s\n", j->out);
            }
            j_free(&root);
        } else {
            sb_printf(&agent_diag_report, "no valid response: %.200s\n", j->out);
        }
    } else {
        const char *err = j->err && *j->err ? j->err : "no response";
        sb_printf(&agent_diag_report, "test failed: %.200s\n", err);
    }
    sb_printf(&agent_diag_report, "\nResult: %s\n", liveok ? "agent connection OK" : "agent connection NOT OK");
    viewer_run("Agent diagnosis", sb_str(&agent_diag_report));
    sb_free(&agent_diag_report);
}

static void agent_diagnose(void) {
    AiProv *p = ai_prov();
    AiModel *m = ai_model();
    char km[64];
    sb_clear(&agent_diag_report);
    sb_puts(&agent_diag_report, "# Agent diagnosis\n\n");

    /* provider */
    if (!p) sb_puts(&agent_diag_report, "**Provider** `none` — pick one in AI → Model…\n");
    else {
        key_mask(p->key, km, sizeof km);
        sb_printf(&agent_diag_report, "**Provider** `%s` (%s) · supported: %s\n", p->name, p->id,
                  p->supported ? "yes" : "no (native API not OpenAI-compatible)");
        sb_printf(&agent_diag_report, "**Base URL** `%s`\n", p->base[0] ? p->base : "(none)");
        sb_printf(&agent_diag_report, "**API key** %s · %s\n", p->key[0] ? km : "none (set in AI → Providers…)",
                  p->key_from[0] ? p->key_from : "from nowhere");
    }

    /* model */
    if (!m) sb_puts(&agent_diag_report, "**Model** none selected\n");
    else sb_printf(&agent_diag_report, "**Model** `%s`/`%s` · tools: %s · reasoning effort: %s\n", p ? p->id : "?", m->id,
                   m->tools ? "yes" : "no", !m->effort_mask ? "not adjustable (provider default)" : AI_EFFORTS[m->effort]);

    /* system prompt */
    {
        char sp[PATH_MAX];
        ag_system_path(sp, sizeof sp);
        char *txt = read_file(sp, NULL);
        int empty = 1;
        for (const char *q = txt; q && *q; q++) if (!isspace((unsigned char)*q)) { empty = 0; break; }
        sb_printf(&agent_diag_report, "**System prompt** `%s` · %s\n", sp,
                  file_exists(sp) ? (empty ? "empty — using built-in default" : "present") : "missing — built-in default");
        if (txt) {
            size_t n = strlen(txt);
            if (n > 220) n = 220;
            sb_printf(&agent_diag_report, "   %.*s\n", (int)n, txt);
            free(txt);
        }
    }

    /* live connection test */
    sb_puts(&agent_diag_report, "\n---\n**Live connection test**\n");
    const char *skip = NULL;
    if (!p || !m) skip = "no provider/model selected";
    else if (!p->supported) skip = "provider API not supported";
    else if (!p->base[0]) skip = "no base URL";
    else if (!p->key[0]) skip = "no API key";
    if (skip) {
        sb_printf(&agent_diag_report, "skipped (%s)\n\nResult: agent connection NOT OK\n", skip);
        viewer_run("Agent diagnosis", sb_str(&agent_diag_report));
        sb_free(&agent_diag_report);
        return;
    }
    if (JOBS[JOB_AITEST].active) {
        sb_free(&agent_diag_report);
        msg(MSG_WARN, "An agent connection test is already running");
        return;
    }

    SB body = { 0 };
    sb_puts(&body, "{\"model\":");
    sb_json(&body, m->api_id);
    sb_puts(&body, ",\"max_tokens\":16,\"messages\":[{\"role\":\"user\",\"content\":\"Reply with exactly: OK\"}]}");
    agent_diag_hdr[0] = agent_diag_body[0] = 0;
    if (ai_post(JOB_AITEST, p, sb_str(&body), agent_diag_hdr, agent_diag_body)) {
        JOBS[JOB_AITEST].on_done = agent_diag_done;
        msg(MSG_BUSY, "Running agent diagnosis connection test…");
    } else {
        unlink(agent_diag_hdr);
        unlink(agent_diag_body);
        agent_diag_hdr[0] = agent_diag_body[0] = 0;
        sb_puts(&agent_diag_report, "could not start curl\n\nResult: agent connection NOT OK\n");
        viewer_run("Agent diagnosis", sb_str(&agent_diag_report));
        sb_free(&agent_diag_report);
    }
    sb_free(&body);
}

/* ---- pickers & dialogs ------------------------------------------------------------- */
static void ai_model_picker(void) {
    ai_load();
    Picker pk;
    memset(&pk, 0, sizeof pk);
    char title[PATH_MAX + 32];
    snprintf(title, sizeof title, "AI model · %s", ai_src[0] ? ai_src : "no opencode.json found");
    pk.title = title;
    pk.start_sel = -1;
    pk.footer = " Enter use this model · F11 back to the agent ";
    for (int i = 0; i < AIPn; i++) {
        char h[512], km[64];
        key_mask(AIP[i].key, km, sizeof km);
        snprintf(h, sizeof h, "%.100s (%.60s) · %.200s · %s%s", AIP[i].name, AIP[i].id, AIP[i].base[0] ? AIP[i].base : "no base URL",
                 km, AIP[i].supported ? "" : " · API not supported");
        pick_header(&pk, h);
        for (int k = 0; k < AIP[i].nm; k++) {
            AiModel *m = &AIP[i].m[k];
            char desc[240], val[400], *d = desc;
            d += snprintf(d, sizeof desc, "%s%s%s", m->id, m->tools ? " · tools" : " · chat only",
                          m->ctx ? (m->ctx >= 1000000 ? " · 1M+ ctx" : " · ctx") : "");
            if (m->effort != AI_EFF_DEFAULT)
                snprintf(d, (size_t)(sizeof desc - (d - desc)), " · reasoning %s", AI_EFFORTS[m->effort]);
            snprintf(val, sizeof val, "%s/%s", AIP[i].id, m->id);
            PickItem *it = pick_add(&pk, m->name, desc, val, i, k);
            if (i == AI_SEL_P && k == AI_SEL_M) pk.start_sel = pk.n - 1;
            (void)it;
        }
    }
    if (!pk.n) {
        msg(MSG_WARN, "No providers found · add one in AI → Custom provider…");
        toast(MSG_WARN, "No AI providers found\nAI → Custom provider… adds one and detects its models");
        picker_free(&pk);
        return;
    }
    int i = picker_run(&pk, 110, 28);
    if (i >= 0) {
        PickItem *it = &pk.items[i];
        if (!AIP[it->kind].supported) { msg(MSG_WARN, "%s uses an API this editor does not speak (OpenAI-compatible only)", AIP[it->kind].name); bell(); }
        else {
            AI_SEL_P = it->kind;
            AI_SEL_M = it->idx;
            scopy(AIC.model, sizeof AIC.model, it->value);
            ai_conf_save();
            msg(MSG_OK, "Agent model: %s", it->label);
            if (AG.open) { char t[300]; snprintf(t, sizeof t, "Model: %.200s", it->label); ag_add(AM_INFO, t); }
        }
    }
    picker_free(&pk);
}

static void ai_provider_dialog(AiProv *p) {
    FormField ff[2];
    memset(ff, 0, sizeof ff);
    char hint[300];
    snprintf(hint, sizeof hint, "current key: %s · leave empty to keep it", p->key_from[0] ? p->key_from : "none");
    ff[0] = (FormField){ .label = "Base URL", .kind = FK_REGEX, .regex = "^https?://", .width = 52, .hint = "OpenAI-compatible endpoint, e.g. https://api.example.com/v1" };
    scopy(ff[0].value, PATH_MAX, p->base);
    ff[1] = (FormField){ .label = "API key", .kind = FK_TEXT, .optional = 1, .secret = 1, .hint = hint };
    char title[200];
    snprintf(title, sizeof title, "%s (%s)", p->name, p->id);
    if (!form_dialog(title, "Overrides are stored in ~/.config/vidterm/ai.conf (mode 600); opencode.json is never modified.", ff, 2, "Save & test"))
        return;
    int o = ai_ovr(p->id);
    if (o < 0 && AIC.n < MAX_AI_OVR) { o = AIC.n++; memset(&AIC.ovr[o], 0, sizeof AIC.ovr[o]); scopy(AIC.ovr[o].prov, 64, p->id); }
    if (o >= 0) {
        if (strcmp(ff[0].value, p->base)) scopy(AIC.ovr[o].base, 512, ff[0].value);
        if (ff[1].value[0]) scopy(AIC.ovr[o].key, 1024, ff[1].value);
    }
    ai_conf_save();
    char id[64];
    scopy(id, sizeof id, p->id);
    ai_load();
    for (int i = 0; i < AIPn; i++)
        if (!strcmp(AIP[i].id, id)) {
            if (AIP[i].nm) ai_test(&AIP[i], AI_SEL_P == i && ai_model() ? ai_model() : &AIP[i].m[0]);
            else ai_detect_models(&AIP[i]);
        }
}

static void ai_custom_remove(int idx) {
    if (idx < 0 || idx >= AIC.ncustom) return;
    char name[128];
    scopy(name, sizeof name, AIC.custom[idx].name[0] ? AIC.custom[idx].name : "custom provider");
    memmove(&AIC.custom[idx], &AIC.custom[idx + 1], sizeof(AiCustom) * (size_t)(AIC.ncustom - idx - 1));
    AIC.ncustom--;
    memset(&AIC.custom[AIC.ncustom], 0, sizeof AIC.custom[AIC.ncustom]);
    ai_conf_save();
    ai_load();
    msg(MSG_OK, "Removed %s", name);
}

static void ai_custom_dialog(int idx) {
    int isnew = idx < 0 || idx >= AIC.ncustom;
    if (isnew && AIC.ncustom >= MAX_AI_CUSTOM) {
        msg(MSG_WARN, "At most %d custom providers · remove one first", MAX_AI_CUSTOM);
        bell();
        return;
    }
    const AiCustom *c = isnew ? NULL : &AIC.custom[idx];
    FormField ff[4];
    memset(ff, 0, sizeof ff);
    ff[0] = (FormField){ .label = "Name", .kind = FK_TEXT, .width = 52, .hint = "shown in the model list" };
    scopy(ff[0].value, PATH_MAX, c && c->name[0] ? c->name : "Custom");
    ff[1] = (FormField){ .label = "Base URL", .kind = FK_REGEX, .regex = "^https?://", .hint = "e.g. http://127.0.0.1:11434/v1 (Ollama) or https://openrouter.ai/api/v1" };
    scopy(ff[1].value, PATH_MAX, c && c->base[0] ? c->base : "http://127.0.0.1:11434/v1");
    ff[2] = (FormField){ .label = "API key", .kind = FK_TEXT, .optional = 1, .secret = 1, .hint = "optional for local servers" };
    scopy(ff[2].value, PATH_MAX, c ? c->key : "");
    ff[3] = (FormField){ .label = "Models", .kind = FK_TEXT, .optional = 1,
                         .hint = "comma separated · leave empty to detect from /models" };
    scopy(ff[3].value, PATH_MAX, c ? c->models : "");
    if (!form_dialog(isnew ? "Add custom provider" : "Custom provider",
                     "Any OpenAI-compatible chat-completions endpoint. Leave Models empty to detect them.",
                     ff, 4, isnew ? "Add & connect" : "Save & connect"))
        return;
    if (isnew) {
        idx = AIC.ncustom++;
        memset(&AIC.custom[idx], 0, sizeof AIC.custom[idx]);
    }
    AiCustom *d = &AIC.custom[idx];
    scopy(d->name, sizeof d->name, ff[0].value);
    scopy(d->base, sizeof d->base, ff[1].value);
    scopy(d->key, sizeof d->key, ff[2].value);
    scopy(d->models, sizeof d->models, ff[3].value);
    if (!d->id[0]) ai_custom_assign_id(idx);
    char id[64];
    ai_custom_id(idx, id, sizeof id);
    int has_models = ff[3].value[0] != 0;
    ai_conf_save();
    ai_load();
    AiProv *p = ai_find_prov(id);
    if (!p) { msg(MSG_ERR, "Custom provider was not saved"); bell(); return; }
    if (AI_SEL_P < 0 || !ai_model()) {
        for (int i = 0; i < AIPn; i++)
            if (!strcmp(AIP[i].id, id)) { AI_SEL_P = i; AI_SEL_M = AIP[i].nm ? 0 : -1; break; }
        if (ai_model()) { snprintf(AIC.model, sizeof AIC.model, "%s/%s", id, ai_model()->id); ai_conf_save(); }
    }
    if (has_models && p->nm) ai_test(p, &p->m[0]);
    else ai_detect_models(p);
}

/* Where search requests actually go, including keyless defaults. */
static const char *web_search_endpoint(void) {
    if (AIC.search_base[0]) return AIC.search_base;
    return !strcmp(ai_search_type(), "github")
               ? "https://api.github.com/search/repositories (default)" : "Wikipedia fallback";
}

/* Configure the agent's web search & fetch tools (search_web, fetch_url). */
static void ai_search_dialog(void) {
    static const char *types[] = { "auto", "brave", "bing", "serper", "tavily",
                                   "exa", "parallel", "firecrawl", "tinyfish", "github", NULL };
    FormField ff[3];
    memset(ff, 0, sizeof ff);
    ff[0] = (FormField){ .label = "Provider", .kind = FK_ENUM, .choices = types,
                         .hint = "←/→ choose · auto detects from the base URL" };
    scopy(ff[0].value, sizeof ff[0].value, AIC.search_type[0] ? AIC.search_type : "auto");
    ff[1] = (FormField){ .label = "Search API base URL", .kind = FK_TEXT, .optional = 1, .width = 52,
                         .hint = "empty = free Wikipedia fallback (works with no key)" };
    if (!strcmp(ai_search_type(), "github"))
        ff[1].hint = "empty = api.github.com/search/repositories (keyless)";
    scopy(ff[1].value, PATH_MAX, AIC.search_base);
    ff[2] = (FormField){ .label = "API key", .kind = FK_TEXT, .optional = 1, .secret = 1,
                         .hint = "leave empty to use the keyless fallback" };
    if (!strcmp(ai_search_type(), "github"))
        ff[2].hint = "optional GitHub token; needed for code: search, raises limits";
    scopy(ff[2].value, PATH_MAX, AIC.search_key);
    char intro[640];
    snprintf(intro, sizeof intro, "Web search for the agent (tools: search_web, fetch_url). Current provider: %s · "
             "endpoint %s · key %s.",
             AIC.search_type[0] ? AIC.search_type : "auto", web_search_endpoint(),
             AIC.search_key[0] ? "set" : "none");
    if (!form_dialog("Web search & fetch", intro, ff, 3, "Save")) return;
    scopy(AIC.search_type, sizeof AIC.search_type, !strcmp(ff[0].value, "auto") ? "" : ff[0].value);
    scopy(AIC.search_base, sizeof AIC.search_base, ff[1].value);
    scopy(AIC.search_key, sizeof AIC.search_key, ff[2].value);
    ai_conf_save();
    msg(MSG_OK, "Web search: %s · %s", ai_search_type(), web_search_endpoint());
}

static int ai_providers_key(Picker *pk, Ev *ev) {
    if (!(ev->type == EV_CHAR && (ev->ch == 'd' || ev->ch == 'D') && pk->filter.n == 0)) return 0;
    ITEM *it = pk->menu ? current_item(pk->menu) : NULL;
    PickItem *pi = it ? item_userptr(it) : NULL;
    if (!pi || pi->kind != 1 || pi->idx < 0) {
        snprintf(pk->detail, sizeof pk->detail, "Only custom providers can be removed");
        return 1;
    }
    ai_custom_remove(pi->idx);
    pk->chosen = -2;
    return 3;
}

static void ai_detect_picker(void) {
    ai_load();
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Detect models";
    pk.start_sel = -1;
    pk.footer = " Enter query the provider's /models endpoint · Esc close ";
    pick_header(&pk, "OPENAI-COMPATIBLE PROVIDERS");
    int n = 0;
    for (int i = 0; i < AIPn; i++) {
        if (!AIP[i].supported || !AIP[i].base[0]) continue;
        char label[200], desc[560], km[64];
        key_mask(AIP[i].key, km, sizeof km);
        snprintf(label, sizeof label, "%.90s (%.50s) · %d models", AIP[i].name, AIP[i].id, AIP[i].nm);
        snprintf(desc, sizeof desc, "%.400s · key %s", AIP[i].base, km);
        pick_add(&pk, label, desc, AIP[i].id, 0, i);
        n++;
    }
    if (!n) {
        msg(MSG_WARN, "No usable provider · configure one in AI → Providers");
        picker_free(&pk);
        return;
    }
    int i = picker_run(&pk, 110, 24);
    if (i >= 0) {
        PickItem it = pk.items[i];
        picker_free(&pk);
        ai_detect_models(&AIP[it.idx]);
        return;
    }
    picker_free(&pk);
}

static void ai_providers_picker(void) {
    for (;;) {
        ai_load();
        Picker pk;
        memset(&pk, 0, sizeof pk);
        pk.title = "AI providers & API keys";
        pk.start_sel = -1;
        pk.on_key = ai_providers_key;
        pk.footer = " Enter edit · d remove a custom provider · keys are never shown in full ";
        pick_header(&pk, ai_src[0] ? "FROM OPENCODE.JSON" : "NO OPENCODE.JSON FOUND");
        for (int i = 0; i < AIPn; i++) {
            if (AIP[i].custom) continue;
            char label[200], desc[512], km[64];
            key_mask(AIP[i].key, km, sizeof km);
            snprintf(label, sizeof label, "%s%s · %d models", AIP[i].name, AIP[i].supported ? "" : " (unsupported API)", AIP[i].nm);
            snprintf(desc, sizeof desc, "%.200s · key %s%s%.150s", AIP[i].base[0] ? AIP[i].base : "no URL", km,
                     AIP[i].key_from[0] ? " from " : "", AIP[i].key_from);
            pick_add(&pk, label, desc, AIP[i].id, 0, i);
        }
        pick_header(&pk, "CUSTOM PROVIDERS");
        for (int ci = 0; ci < AIC.ncustom; ci++) {
            AiCustom *c = &AIC.custom[ci];
            char id[64], label[200], desc[560], km[64];
            ai_custom_id(ci, id, sizeof id);
            AiProv *cp = ai_find_prov(id);
            key_mask(c->key, km, sizeof km);
            snprintf(label, sizeof label, "%s (%s) · %d models", c->name[0] ? c->name : "Custom", id, cp ? cp->nm : 0);
            snprintf(desc, sizeof desc, "%.400s · key %s", c->base[0] ? c->base : "no URL", km);
            pick_add(&pk, label, desc, id, 1, ci);
        }
        if (AIC.ncustom < MAX_AI_CUSTOM)
            pick_add(&pk, "Add a custom provider…", "another OpenAI-compatible endpoint, with its own key", "add", 1, -1);
        pick_header(&pk, "MODELS");
        pick_add(&pk, "Detect models…", "GET <base>/models from a configured provider", "detect", 3, 0);
        pick_header(&pk, "TEST");
        char cur[300];
        snprintf(cur, sizeof cur, "Test the agent model (%s/%s)", ai_prov() ? ai_prov()->id : "-", ai_model() ? ai_model()->id : "-");
        pick_add(&pk, cur, "sends \"Reply with exactly: OK\"", "test", 2, 0);
        int i = picker_run(&pk, 110, 26);
        if (i == -2) { picker_free(&pk); continue; }
        if (i < 0) { picker_free(&pk); return; }
        PickItem it = pk.items[i];
        picker_free(&pk);
        if (it.kind == 0) ai_provider_dialog(&AIP[it.idx]);
        else if (it.kind == 1) ai_custom_dialog(it.idx);
        else if (it.kind == 3) ai_detect_picker();
        else ai_test(ai_prov(), ai_model());
        return;
    }
}

static void ai_instructions_dialog(void) {
    FormField ff[1];
    memset(ff, 0, sizeof ff);
    char hint[PATH_MAX];
    char dir[PATH_MAX];
    config_dir(dir, sizeof dir);
    snprintf(hint, sizeof hint, "added to the system prompt · longer notes: %.3000s/agent.md", dir);
    ff[0] = (FormField){ .label = "Instructions", .kind = FK_TEXT, .optional = 1, .width = 60, .hint = hint };
    scopy(ff[0].value, PATH_MAX, AIC.instructions);
    if (!form_dialog("Agent instructions", "Tell the agent how you like to work (style, language, defaults).", ff, 1, "Save")) return;
    scopy(AIC.instructions, sizeof AIC.instructions, ff[0].value);
    ai_conf_save();
    msg(MSG_OK, "Agent instructions saved");
}

/* ---- the panel ------------------------------------------------------------------------ */
typedef struct { int msg, kind, first, code; char text[600]; } DLine;
static DLine *DL;
static int DLn, DLcap, dl_rev = -1, dl_width = -1;

static void dl_push(int msgi, int kind, int first, int code, const char *s, int n) {
    if (DLn == DLcap) { DLcap = DLcap ? DLcap * 2 : 128; DL = realloc(DL, sizeof(DLine) * (size_t)DLcap); }
    DLine *d = &DL[DLn++];
    d->msg = msgi;
    d->kind = kind;
    d->first = first;
    d->code = code;
    snprintf(d->text, sizeof d->text, "%.*s", imin(n, (int)sizeof d->text - 1), s);
}

/* Word-wrap the transcript to `width` columns. */
static void dl_build(int width) {
    if (dl_rev == AG.rev && dl_width == width) return;
    dl_rev = AG.rev;
    dl_width = width;
    DLn = 0;
    for (int i = 0; i < AG.nmsg; i++) {
        const AMsg *m = &AG.msg[i];
        if (i) dl_push(i, -1, 0, 0, "", 0);
        int in_code = 0, first = 1;
        const char *s = m->text;
        if (!*s) { dl_push(i, m->kind, 1, 0, "", 0); continue; }
        while (*s) {
            size_t n = strcspn(s, "\n");
            char para[4096];
            snprintf(para, sizeof para, "%.*s", (int)imin((int)n, (int)sizeof para - 1), s);
            s += n;
            if (*s == '\n') s++;
            if (m->kind == AM_AI && !strncmp(para, "```", 3)) { in_code = !in_code; continue; }
            const char *p = para;
            int w = width - (m->kind == AM_TOOL ? 2 : 0);
            if (!*p) { dl_push(i, m->kind, first, in_code, "", 0); first = 0; continue; }
            while (*p) {
                int cols = 0, k = 0, last = -1, cut = 0;
                while (p[k]) {
                    if (p[k] == ' ') last = k;
                    if (((unsigned char)p[k] & 0xC0) != 0x80) cols++;
                    if (cols > w) { cut = (last > 0 && !in_code) ? last : k; break; }
                    k++;
                }
                if (!cut) cut = k;
                while (cut > 0 && cut < k && ((unsigned char)p[cut] & 0xC0) == 0x80) cut--;
                dl_push(i, m->kind, first, in_code, p, cut);
                first = 0;
                p += cut;
                if (*p == ' ' && !in_code) p++;
            }
        }
    }
}

/* Draw one transcript line with inline `code` and **bold**. */
static void dl_draw(WINDOW *w, int y, int x, int width, const DLine *d, uint32_t bg) {
    uint32_t fg = T->text;
    attr_t base = A_NORMAL;
    switch (d->kind) {
    case AM_USER: fg = T->text; break;
    case AM_TOOL: fg = T->muted; break;
    case AM_ERR: fg = T->red; break;
    case AM_INFO: fg = T->dim; base = A_ITALIC; break;
    default: break;
    }
    if (d->code) { wfill(w, y, x - 1, width + 1, T->panel2); bg = T->panel2; fg = T->sy[SY_STRING]; }
    wattrset(w, base);
    wset_rgb(w, fg, bg);
    wmove(w, y, x);
    int code = 0, bold = 0, col = 0;
    const char *s = d->text;
    size_t n = strlen(s);
    for (size_t i = 0; i < n && col < width;) {
        if (d->kind == AM_AI && !d->code) {
            if (s[i] == '`') { code = !code; i++; continue; }
            if (s[i] == '*' && s[i + 1] == '*') { bold = !bold; i += 2; continue; }
        }
        size_t adv;
        wint_t cp = utf8_decode((const unsigned char *)s + i, n - i, &adv);
        wattrset(w, base | (bold ? A_BOLD : 0));
        wset_rgb(w, code ? T->sy[SY_STRING] : fg, code ? T->panel2 : bg);
        waddch(w, cp);
        col += cp_width(cp);
        i += adv;
    }
    wattrset(w, A_NORMAL);
}

static int ag_list_rows(Popup *p) { return imax(1, p->h - 6); }

static const char *ag_status_label(double now) {
    if (AG.state == AG_WAIT_RENDER) return "rendering the video";
    if (AG.state == AG_RUN_TOOLS) return "running tools";
    if (AG.stream_done || AG.finish[0] || AG.closing_stream) return "finishing reply";
    if (AG.activity == AG_NO_OUTPUT) return "waiting for provider";
    if (now - AG.last_progress >= 5000) return "waiting for output";
    if (AG.activity == AG_CALLS) return "receiving tool calls";
    if (AG.activity == AG_REPLY) return "receiving reply";
    return "receiving reasoning";
}

static void agent_draw(Popup *p) {
    WINDOW *w = p->win;
    int W = p->w, H = p->h;
    p->dx = AG.slide * (float)(W + 2);
    for (int y = 0; y < H; y++) wfill(w, y, 0, W, T->panel);
    /* border: the opening sweep lights it from top to bottom */
    float sweep = AG.sweep;
    for (int y = 0; y < H; y++) {
        float d = fabsf((float)y / (float)imax(1, H - 1) - sweep);
        float glow = sweep < 1.0f ? fmaxf(0.0f, 1.0f - d * 6.0f) : 0.0f;
        uint32_t c = rgb_lerp(AG.focus ? T->accent : T->border, T->accent2, glow);
        const char *ch = y == 0 ? "╭" : y == H - 1 ? "╰" : "│";
        wtext(w, y, 0, ch, c, T->panel, A_NORMAL);
        wtext(w, y, W - 1, y == 0 ? "╮" : y == H - 1 ? "╯" : "│", c, T->panel, A_NORMAL);
    }
    for (int x = 1; x < W - 1; x++) {
        float d = fabsf((float)x / (float)imax(1, W - 1) - sweep);
        float glow = sweep < 1.0f ? fmaxf(0.0f, 1.0f - d * 5.0f) : 0.0f;
        uint32_t c = rgb_lerp(AG.focus ? T->accent : T->border, T->accent2, glow);
        /* while the model works a light scans along the top edge */
        if (AG.state != AG_IDLE && S.animations) {
            float sc = tui_animator_progress(&AG.scan);
            float dd = fabsf((float)x / (float)imax(1, W - 1) - sc);
            c = rgb_lerp(c, T->accent2, fmaxf(0.0f, 1.0f - dd * 8.0f));
        }
        wtext(w, 0, x, "─", c, T->panel, A_NORMAL);
        wtext(w, H - 1, x, "─", T->border, T->panel, A_NORMAL);
    }
    if (sweep > 0 && sweep < 1) {
        int sx = 1 + (int)(sweep * (float)(W - 3));
        wtext(w, 0, sx, "✦", T->yellow, T->panel, A_BOLD);
    }
    /* title */
    wattrset(w, A_BOLD);
    wset_bg_rgb(w, T->panel);
    wmove(w, 0, 2);
    uint32_t g0 = rgb_lerp(T->accent2, T->accent, sweep), g1 = rgb_lerp(T->accent, T->accent2, sweep);
    wgradstr(w, " ✦ Agent ", g0, g1);
    wattrset(w, A_NORMAL);
    AiModel *m = ai_model();
    char model[200];
    snprintf(model, sizeof model, " %s ", m ? m->name : "no model");
    int mw = imin(utf8_cols(model), W - 16);
    wtext_fit(w, 0, W - 4 - mw, mw, model, T->muted, T->panel, A_NORMAL);
    wtext(w, 0, W - 3, "✕", T->muted, T->panel, A_BOLD);

    /* transcript */
    int tw = W - 4, rows = ag_list_rows(p);
    dl_build(tw - 2);
    if (!AG.nmsg) {
        /* welcome card */
        int y = 2;
        float pr = S.animations ? tui_animator_progress(&AG.greet) : 1.0f;
        wattrset(w, A_BOLD);
        wmove(w, y, 2);
        wgradstr(w, "✦ Your storyboard copilot", T->accent, T->accent2);
        wattrset(w, A_NORMAL);
        wset_rgb(w, T->text, T->panel);
        typewriter(w, y + 2, 2, "I can write scenes, pick effects, check and", pr, T->panel);
        typewriter(w, y + 3, 2, "fix errors, and render your video.", pr, T->panel);
        static const char *ex[] = {
            "Write a 3-scene intro about the Moon",
            "Add a fade transition between every scene",
            "Check the storyboard and fix any problems",
        };
        for (int i = 0; i < 3 && y + 6 + i * 2 < H - 4; i++) {
            char line[128];
            snprintf(line, sizeof line, "%d  %s", i + 1, ex[i]);
            wtext_fit(w, y + 6 + i * 2, 2, tw, line, pr >= 1.0f ? T->muted : T->dim, T->panel, A_NORMAL);
        }
        AiProv *ap = ai_prov();
        char st[300];
        if (!ap) snprintf(st, sizeof st, "No AI provider found · AI → Providers & keys…");
        else snprintf(st, sizeof st, "%s · %s", ap->name, ap->key[0] ? "key ready" : "no API key (AI → Providers)");
        wtext_fit(w, H - 5, 2, tw, st, ap && ap->key[0] ? T->dim : T->yellow, T->panel, A_ITALIC);
    } else {
        int maxscroll = imax(0, DLn - rows);
        AG.scroll = iclamp(AG.scroll, 0, maxscroll);
        int start = imax(0, DLn - rows - AG.scroll);
        for (int r = 0; r < rows && start + r < DLn; r++) {
            const DLine *d = &DL[start + r];
            int y = 1 + r;
            if (d->kind < 0) continue;
            if (d->kind == AM_USER) wtext(w, y, 1, "▌", T->accent2, T->panel, A_NORMAL);
            if (d->first && d->kind == AM_AI) wtext(w, y, 1, "✦", T->accent, T->panel, A_BOLD);
            if (d->first && d->kind == AM_TOOL)
                wtext(w, y, 2, AG.msg[d->msg].ok ? "⚙" : "✖", AG.msg[d->msg].ok ? T->green : T->red, T->panel, A_NORMAL);
            if (d->first && d->kind == AM_ERR) wtext(w, y, 1, "✖", T->red, T->panel, A_BOLD);
            dl_draw(w, y, d->kind == AM_TOOL ? 4 : 3, tw - (d->kind == AM_TOOL ? 3 : 1), d, T->panel);
        }
        if (AG.scroll) {
            char more[48];
            snprintf(more, sizeof more, " ↓ %d more ", AG.scroll);
            wtext(w, H - 4, W - 3 - utf8_cols(more), more, T->accent, T->panel2, A_NORMAL);
        }
    }
    /* status row: spinner + shimmering label, or usage */
    int sy = H - 4;
    if (AG.state != AG_IDLE) {
        static const char *spin[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
        double now = now_ms();
        int si = (int)(now / 90) % 10;
        wtext(w, sy, 2, S.animations ? spin[si] : "·", T->accent, T->panel, A_BOLD);
        const char *label = ag_status_label(now);
        float ph = (float)fmod(now / 1200.0, 1.0);
        int n = (int)strlen(label);
        for (int i = 0; i < n; i++) {
            float d = fabsf((float)i / (float)imax(1, n - 1) - ph);
            char c[2] = { label[i], 0 };
            uint32_t fg = S.animations ? rgb_lerp(T->muted, T->accent2, fmaxf(0.0f, 1.0f - d * 3.0f)) : T->muted;
            wtext(w, sy, 4 + i, c, fg, T->panel, A_NORMAL);
        }
        char el[32];
        snprintf(el, sizeof el, "%.0fs", (now - AG.t0) / 1000.0);
        wtext(w, sy, 5 + n, el, T->dim, T->panel, A_NORMAL);
    } else if (AG.ptok || AG.ctok) {
        char u[96];
        if (AG.cost > 0) snprintf(u, sizeof u, "↑%ld ↓%ld tokens · $%.4f", AG.ptok, AG.ctok, AG.cost);
        else snprintf(u, sizeof u, "↑%ld ↓%ld tokens", AG.ptok, AG.ctok);
        wtext_fit(w, sy, 2, tw, u, T->dim, T->panel, A_NORMAL);
    }
    /* input */
    wattrset(w, A_NORMAL);
    wset_rgb(w, T->border, T->panel);
    mvwhline_set(w, H - 3, 1, WACS_HLINE, W - 2);
    wtext(w, H - 2, 2, "❯", AG.focus ? T->accent : T->dim, T->panel, A_BOLD);
    int cx = le_draw(w, H - 2, 4, W - 6, &AG.in, T->text, T->panel,
                     AG.state != AG_IDLE ? "working… Ctrl+C stops" : AG.focus ? "ask the agent…" : "F11 to type here");
    if (AG.focus) { p->caret_y = H - 2; p->caret_x = cx; }
    wtext_fit(w, H - 1, 2, W - 4, AG.focus ? " Enter send · Esc editor · ^T model · ^L new chat " : " F11 focus · Esc closes from here ",
              T->dim, T->panel, A_NORMAL);
}

/* geometry: a full-height column on the right */
static void agent_geometry(int *y, int *x, int *h, int *w) {
    *w = iclamp(COLS * 2 / 5, 40, 76);
    if (COLS - *w < 40) *w = imax(30, COLS - 40);
    *y = 1;
    *h = imax(10, LINES - 1 - (S.status_bar && LINES >= 8 ? 2 : 0));
    *x = COLS - *w;
}

static void agent_resized(Popup *p) {
    int y, x, h, w;
    agent_geometry(&y, &x, &h, &w);
    wresize(p->win, h, w);
    replace_panel(p->pan, p->win);
    p->y = y; p->x = x; p->h = h; p->w = w;
    move_panel(p->pan, y, x);
    g_agent_w = w;
    dl_rev = -1;
}

static int agent_tween(void *ud, float t, const float *v) {
    (void)ud;
    (void)t;
    AG.slide = v[0];
    AG.sweep = v[1];
    g_redraw = 1;
    return 0;
}

static void agent_open_done(void *ud) { (void)ud; AG.slide = 0; AG.sweep = 1; g_redraw = 1; }

static void agent_close_done(void *ud) {
    (void)ud;
    if (AG.pop && !panel_hidden(AG.pop->pan)) hide_panel(AG.pop->pan);
    AG.closing = 0;
    g_redraw = 1;
}

static void agent_open(void) {
    if (!AIPn) ai_load();
    int y, x, h, w;
    agent_geometry(&y, &x, &h, &w);
    if (!AG.pop) {
        AG.live = -1;
        AG.pop = popup_new(h, w, y, x, 0, ANIM_NONE, agent_draw, NULL);
        AG.pop->modal = 0;
        AG.pop->resized = agent_resized;
        ag_clear();
    } else {
        tui_tween_cancel(&AG);
        if (panel_hidden(AG.pop->pan)) show_panel(AG.pop->pan);
        agent_resized(AG.pop);
    }
    /* keep toasts above the panel */
    for (int i = 0; i < NTOASTS; i++) top_panel(TOASTS[i]->pan);
    AG.open = 1;
    AG.focus = 1;
    AG.closing = 0;
    g_agent_w = w;
    VLgen = -1;
    if (S.animations) {
        /* slide in from the right while a light sweeps the frame */
        TUI_Tween tw;
        memset(&tw, 0, sizeof tw);
        tw.duration_ms = 520;
        tw.ease = MOTION->drop;
        tw.nchan = 2;
        tw.from[0] = 1; tw.to[0] = 0;
        tw.from[1] = 0; tw.to[1] = 1;
        tw.ud = &AG;
        tw.update = agent_tween;
        tw.done = agent_open_done;
        AG.slide = 1;
        AG.sweep = 0;
        tui_tween_start(&tw);
        animate_for(1500);
    } else {
        AG.slide = 0;
        AG.sweep = 1;
    }
    sfx(SFX_OPEN);
    g_redraw = 1;
}

static void agent_close(void) {
    if (!AG.open) return;
    AG.open = 0;
    AG.focus = 0;
    g_agent_w = 0;
    VLgen = -1;
    if (S.animations) {
        AG.closing = 1;
        TUI_Tween tw;
        memset(&tw, 0, sizeof tw);
        tw.duration_ms = 220;
        tw.ease = tui_ease_cubic_in;
        tw.nchan = 2;
        tw.from[0] = AG.slide; tw.to[0] = 1;
        tw.from[1] = 1; tw.to[1] = 1;
        tw.ud = &AG;
        tw.update = agent_tween;
        tw.done = agent_close_done;
        tui_tween_cancel(&AG);
        tui_tween_start(&tw);
    } else {
        agent_close_done(NULL);
    }
    g_redraw = 1;
}

static void agent_toggle(void) {
    if (!AG.open) agent_open();
    else if (!AG.focus) { AG.focus = 1; g_redraw = 1; }
    else { AG.focus = 0; g_redraw = 1; }
}

static int agent_hit(int y, int x) {
    return AG.open && AG.pop && !AG.closing && wenclose(AG.pop->win, y, x);
}

/* Keys while the panel has focus; returns 0 to let the editor handle them. */
static int agent_key(Ev *ev) {
    if (!AG.open || !AG.focus) return 0;
    if (ev->type == EV_CHAR) {
        if (!AG.in.n && AG.nmsg == 0 && ev->ch >= '1' && ev->ch <= '3') {
            static const char *ex[] = { "Write a 3-scene intro about the Moon", "Add a fade transition between every scene",
                                        "Check the storyboard and fix any problems" };
            if (AG.state == AG_IDLE) agent_send(ex[ev->ch - '1']);
            return 1;
        }
        le_key(&AG.in, EV_CHAR, 0, ev->ch);
        return 1;
    }
    if (ev->type != EV_KEY) return 0;
    int k = ev->key;
    switch (k) {
    case KEY_ESC: AG.focus = 0; return 1;
    case KEY_ENTER: {
        char text[2048];
        le_get(&AG.in, text, sizeof text);
        if (text[0] && agent_send(text)) AG.in.n = AG.in.caret = AG.in.scroll = 0;
        return 1;
    }
    case KEY_UP: AG.scroll++; return 1;
    case KEY_DOWN: AG.scroll = imax(0, AG.scroll - 1); return 1;
    case KEY_PPAGE: AG.scroll += ag_list_rows(AG.pop) - 2; return 1;
    case KEY_NPAGE: AG.scroll = imax(0, AG.scroll - ag_list_rows(AG.pop) + 2); return 1;
    case CTL('c'): if (AG.state != AG_IDLE) agent_stop(); else if (AG.in.n) AG.in.n = AG.in.caret = 0; return 1;
    case CTL('l'): if (AG.state == AG_IDLE) ag_clear(); else bell(); return 1;
    case CTL('t'): ai_model_picker(); return 1;
    default: break;
    }
    if (k >= KEY_F(1) && k <= KEY_F(12)) return 0;
    if (k == CTL('s') || k == CTL('q') || k == CTL('p') || k == CTL('z') || k == CTL('y')) return 0;
    le_key(&AG.in, EV_KEY, k, 0);
    return 1;
}

static int agent_mouse(Ev *ev) {
    if (!agent_hit(ev->m.y, ev->m.x)) {
        if (AG.open && AG.focus && (ev->m.bstate & BUTTON1_PRESSED)) AG.focus = 0;
        return 0;
    }
    int y = ev->m.y, x = ev->m.x;
    wmouse_trafo(AG.pop->win, &y, &x, FALSE);
    g_hold = 0;   /* the agent owns the event; clear any editor press-hold */
    if (ev->m.bstate & MEV_WHEEL_UP) { AG.scroll += 3; return 1; }
    if (ev->m.bstate & MEV_WHEEL_DOWN) { AG.scroll = imax(0, AG.scroll - 3); return 1; }
    if (!(ev->m.bstate & BUTTON1_PRESSED)) return 1;
    if (y == 0 && x >= AG.pop->w - 4) { agent_close(); return 1; }
    if (y == 0 && x > AG.pop->w / 2) { ai_model_picker(); return 1; }
    AG.focus = 1;
    if (!AG.nmsg && AG.state == AG_IDLE) {
        int i = (y - 8) / 2;
        static const char *ex[] = { "Write a 3-scene intro about the Moon", "Add a fade transition between every scene",
                                    "Check the storyboard and fix any problems" };
        if (y >= 8 && (y - 8) % 2 == 0 && i >= 0 && i < 3) agent_send(ex[i]);
    }
    return 1;
}

static void agent_shutdown(void) {
    if (JOBS[JOB_AI].active) { JOBS[JOB_AI].on_done = NULL; job_kill(&JOBS[JOB_AI]); waitpid(JOBS[JOB_AI].pid, NULL, 0); }
    if (JOBS[JOB_AITEST].active) { JOBS[JOB_AITEST].on_done = NULL; job_kill(&JOBS[JOB_AITEST]); waitpid(JOBS[JOB_AITEST].pid, NULL, 0); }
    if (JOBS[JOB_AIDETECT].active) { JOBS[JOB_AIDETECT].on_done = NULL; job_kill(&JOBS[JOB_AIDETECT]); waitpid(JOBS[JOB_AIDETECT].pid, NULL, 0); }
    ai_unlink_request(AG.hdr, AG.body);
    ai_unlink_request(ai_test_hdr, ai_test_body);
    ai_unlink_request(agent_diag_hdr, agent_diag_body);
    unlink(ai_detect_hdr);
    ai_detect_hdr[0] = 0;
    if (AG.pop) { popup_free(AG.pop); AG.pop = NULL; }
    for (int i = 0; i < AG.nmsg; i++) free(AG.msg[i].text);
    for (int i = 0; i < AG.nhist; i++) free(AG.hist[i]);
    free(AG.msg);
    free(AG.hist);
    sb_free(&AG.text);
    sb_free(&AG.sse_err);
    ag_release_tools();
    free(AG.guide);
    free(DL);
    ai_free();
}

/* ================================================================== */
/* Clipboard                                                           */
/* ================================================================== */
static void clip_set(const wint_t *s, int n) {
    free(CLIP);
    CLIP = malloc(sizeof(wint_t) * (size_t)(n + 1));
    memcpy(CLIP, s, sizeof(wint_t) * (size_t)n);
    CLIPn = n;
    char *u = wtext_to_utf8(s, n);
    tui_clipboard(u);          /* OSC 52: also reaches the system clipboard */
    free(u);
}

static void do_copy(int cut) {
    if (!sel_active()) {
        /* no selection: copy/cut the whole line */
        int n;
        int last = D.row == D.buf.count - 1;
        wint_t *w = buf_range_text(&D.buf, D.row, 0, last ? D.row : D.row + 1, 0, &n);
        if (last) {
            free(w);
            w = buf_range_text(&D.buf, D.row, 0, D.row, D.buf.lines[D.row].len, &n);
            w = realloc(w, sizeof(wint_t) * (size_t)(n + 2));
            w[n++] = '\n';
        }
        clip_set(w, n);
        free(w);
        if (cut) {
            edit_begin(HK_BULK);
            if (D.buf.count > 1) buf_remove_lines(&D.buf, D.row, 1);
            else D.buf.lines[0].len = 0;
            doc_clamp();
            D.col = imin(D.col, D.buf.lines[D.row].len);
            edit_end();
        }
        msg(MSG_INFO, "%s line", cut ? "Cut" : "Copied");
        return;
    }
    int sr, sc, er, ec, n;
    sel_bounds(&sr, &sc, &er, &ec);
    wint_t *w = buf_range_text(&D.buf, sr, sc, er, ec, &n);
    clip_set(w, n);
    free(w);
    if (cut) doc_delete_selection();
    msg(MSG_INFO, "%s %d character%s", cut ? "Cut" : "Copied", n, n == 1 ? "" : "s");
}

static void do_paste(void) {
    if (!CLIP || !CLIPn) { msg(MSG_INFO, "Clipboard is empty · use your terminal's paste for outside text"); return; }
    doc_insert(CLIP, CLIPn, HK_BULK);
    undo_break = 1;
}

/* ================================================================== */
/* Command palette and action dispatch                                 */
/* ================================================================== */
static void do_action(int a, int arg);

static void palette(void) {
    Picker pk;
    memset(&pk, 0, sizeof pk);
    pk.title = "Command palette";
    pk.placeholder = "type a command";
    pk.start_sel = -1;
    for (int m = 0; m < NMENUS; m++) {
        for (int i = 0; MENUS[m].items[i] >= 0; i++) {
            int id = MENUS[m].items[i];
            if (!id) continue;
            int dup = 0;
            for (int k = 0; k < pk.n; k++) if (pk.items[k].idx == id) dup = 1;
            if (dup) continue;
            const ActionInfo *ai = action_info(id);
            char label[200], desc[200];
            int st = action_state(id);
            snprintf(label, sizeof label, "%s: %s%s", MENUS[m].title, ai->label, st < 0 ? "" : st ? "  ✓" : "");
            snprintf(desc, sizeof desc, "%s%s%s", ai->keys, ai->keys[0] && ai->desc[0] ? " · " : "", ai->desc);
            pick_add(&pk, label, desc, "", 0, id);
        }
    }
    scenes_parse();
    for (int i = 0; i < LSn; i++) {
        char label[200];
        snprintf(label, sizeof label, "Scene %d: %s", i + 1, LS[i].title[0] ? LS[i].title : "(untitled)");
        pick_add(&pk, label, "go to scene", "", 1, i);
    }
    int i = picker_run(&pk, 96, 24);
    if (i >= 0) {
        PickItem it = pk.items[i];
        picker_free(&pk);
        if (it.kind == 1) goto_scene(it.idx);
        else do_action(it.idx, -1);
        return;
    }
    picker_free(&pk);
}

static void toggle(int *v, const char *name) {
    *v = !*v;
    config_save();
    VLgen = -1;
    msg(MSG_INFO, "%s %s", name, *v ? "on" : "off");
}

static void do_action(int a, int arg) {
    switch (a) {
    case A_NEW: new_doc(); break;
    case A_WIZARD: wizard(); break;
    case A_OPEN: open_browser(); break;
    case A_RECENT: open_recent(); break;
    case A_SAVE: save(); break;
    case A_SAVEAS: save_as(); break;
    case A_REVERT:
        if (D.path[0]) {
            const char *b[] = { "Revert", "Cancel" };
            if (!doc_dirty() || confirm("Revert", "Discard your changes and reload the file from disk?", b, 2, 1, T->red) == 0)
                load_file(D.path);
        }
        break;
    case A_QUIT: if (maybe_save("quit")) g_quit = 1; break;
    case A_UNDO: if (!doc_undo()) { msg(MSG_INFO, "Nothing to undo"); bell(); } break;
    case A_REDO: if (!doc_redo()) { msg(MSG_INFO, "Nothing to redo"); bell(); } break;
    case A_CUT: do_copy(1); break;
    case A_COPY: do_copy(0); break;
    case A_PASTE: do_paste(); break;
    case A_SELALL: sel_set(0, 0, D.buf.count - 1, D.buf.lines[D.buf.count - 1].len); break;
    case A_MARK:
        if (D.mark) { sel_clear(); msg(MSG_INFO, "Mark cleared"); }
        else { D.mark = 1; D.sel = 1; D.srow = D.row; D.scol = D.col; msg(MSG_INFO, "Mark set · move to select, Ctrl+C copies, Esc cancels"); }
        break;
    case A_DUP: doc_duplicate(); break;
    case A_CUTLINE: {
        int r0, r1;
        sel_rows(&r0, &r1);
        sel_set(r0, 0, r1, D.buf.lines[r1].len);
        if (r1 + 1 < D.buf.count) { D.row = r1 + 1; D.col = 0; }
        do_copy(1);
        break;
    }
    case A_COMMENT: doc_toggle_comment(); break;
    case A_INDENT: doc_indent(1); break;
    case A_OUTDENT: doc_indent(-1); break;
    case A_MOVEUP: doc_move_lines(-1); break;
    case A_MOVEDOWN: doc_move_lines(1); break;
    case A_OVERWRITE: D.overwrite = !D.overwrite; msg(MSG_INFO, "%s mode", D.overwrite ? "Overwrite" : "Insert"); break;
    case A_FIND: find_open(0); break;
    case A_REPLACE: find_open(1); break;
    case A_FINDNEXT: if (!FB.find.n) find_open(0); else find_next(1); break;
    case A_FINDPREV: if (!FB.find.n) find_open(0); else find_next(-1); break;
    case A_GOTO: goto_dialog(); break;
    case A_PALETTE: palette(); break;
    case A_NEXTSCENE: scene_step(1); break;
    case A_PREVSCENE: scene_step(-1); break;
    case A_GOTOSCENE: if (arg >= 0) goto_scene(arg); else scene_picker(); break;
    case A_JUMPERR:
        if (ENG.error_line > 0) {
            int r = ENG.error_line - 1;
            goto_line(r, line_indent(&D.buf.lines[iclamp(r, 0, D.buf.count - 1)]));
            msg(MSG_ERR, "Line %d: %s", ENG.error_line, ENG.error);
        } else if (D.lang == LANG_FILM) {
            g_check_due = now_ms();
            msg(MSG_BUSY, ENG.valid ? "Checking again… no problems last time" : "Checking…");
        }
        break;
    case A_LINENUM: toggle(&S.line_numbers, "Line numbers"); break;
    case A_WRAP: toggle(&S.wrap, "Word wrap"); break;
    case A_SYNTAX: toggle(&S.syntax, "Syntax colours"); break;
    case A_WHITESPACE: toggle(&S.whitespace, "Whitespace"); break;
    case A_SIDE: toggle(&S.side_panel, "Scenes panel"); break;
    case A_TIMELINE: toggle(&S.timeline, "Timeline"); break;
    case A_STATUSBAR: toggle(&S.status_bar, "Status bar"); break;
    case A_SOUNDS:
        toggle(&S.sounds, "Sounds");
        if (S.sounds) { if (sound_ready()) sfx(SFX_SAVE); else msg(MSG_WARN, "No audio device available (ALSA)"); }
        else { tui_song_stop(); tui_tone_all_stop(); }
        break;
    case A_ANIMS: toggle(&S.animations, "Animations"); if (!S.animations) tui_tween_cancel_all(); break;
    case A_THEME:
        S.theme = (S.theme + 1) % NTHEMES;
        theme_apply();
        config_save();
        msg(MSG_INFO, "Theme: %s", T->name);
        break;
    case A_SETTINGS: settings_dialog(); break;
    case A_REDRAW: clearok(curscr, TRUE); redrawwin(stdscr); touchwin(stdscr); g_redraw = 1; break;
    case A_INS_EFFECT: effects_picker(); break;
    case A_INS_MEDIA: media_picker(arg); break;
    case A_INS_SCENE: insert_scene(); break;
    case A_INS_TEXT: insert_command("text \"Title\" size=36 y=0.5"); break;
    case A_INS_COLOR: color_picker(); break;
    case A_TEMPLATES: templates_picker(); break;
    case A_TUTORIAL: tutorial_run(0); break;
    case A_CHECK:
        if (D.lang != LANG_FILM) { msg(MSG_WARN, "Checking works on .film storyboards"); break; }
        g_check_due = now_ms();
        msg(MSG_BUSY, "Checking…");
        break;
    case A_RENDER: render_dialog(); break;
    case A_QUICK: quick_dialog(); break;
    case A_CANCEL:
        if (RD.active) { RD.cancelled = 1; job_kill(&JOBS[JOB_RENDER]); msg(MSG_WARN, "Cancelling render…"); }
        break;
    case A_LOG: log_viewer(); break;
    case A_DOCTOR: run_info_job(JOB_DOCTOR, "doctor", on_doctor, ""); break;
    case A_HELP: help_viewer(); break;
    case A_GUIDE: run_info_job(JOB_GUIDE, "guide", on_guide, ""); break;
    case A_KEYTEST: key_tester(); break;
    case A_ABOUT: about(); break;
    case A_AGENT: agent_toggle(); break;
    case A_AI_MODEL: ai_model_picker(); break;
    case A_AI_DETECT: ai_detect_picker(); break;
    case A_AI_PROVIDERS: ai_providers_picker(); break;
    case A_AI_CUSTOM: ai_custom_dialog(-1); break;
    case A_AI_TEST: ai_load(); ai_test(ai_prov(), ai_model()); break;
    case A_AI_INSTR: ai_instructions_dialog(); break;
    case A_AI_SYSTEM: {
        char path[PATH_MAX];
        ag_system_path(path, sizeof path);
        if (!ag_system_ensure()) { msg(MSG_ERR, "Cannot create %s", path); bell(); break; }
        if (maybe_save("open the system prompt") && load_file(path))
            msg(MSG_OK, "System prompt · saved changes apply to the next agent request · delete the file to restore the default");
        break;
    }
    case A_AGENT_DIAG: agent_diagnose(); break;
    case A_AI_THINK: {
        AiModel *m = ai_model();
        if (!m) { msg(MSG_ERR, "Pick a model first (AI → Model…)"); bell(); break; }
        if (!m->effort_mask) { msg(MSG_WARN, "This model has no advertised reasoning controls · using provider default"); break; }
        const char *choices[AI_EFF_COUNT + 1];
        int n = 0;
        choices[n++] = AI_EFFORTS[AI_EFF_DEFAULT];
        for (int i = 1; i < AI_EFF_COUNT; i++) if (m->effort_mask & (1u << i)) choices[n++] = AI_EFFORTS[i];
        choices[n] = NULL;
        FormField ff[1];
        memset(ff, 0, sizeof ff);
        ff[0] = (FormField){ .label = "Thinking", .kind = FK_ENUM, .choices = choices,
                             .hint = "←/→ choose · default leaves it up to the provider" };
        scopy(ff[0].value, sizeof ff[0].value, AI_EFFORTS[m->effort]);
        char title[260];
        snprintf(title, sizeof title, "Thinking mode · %s/%s", ai_prov() ? ai_prov()->id : "?", m->id);
        if (!form_dialog(title, "Adjust reasoning effort, not how long VidTerm waits.", ff, 1, "Save")) break;
        ai_set_effort(m, ff[0].value);
        ai_conf_save();
        msg(MSG_OK, "Thinking mode: %s", AI_EFFORTS[m->effort]);
        break;
    }
    case A_AI_CLEAR: if (AG.state == AG_IDLE) { ag_clear(); msg(MSG_INFO, "New agent conversation"); } else bell(); break;
    case A_AI_SEARCH: ai_search_dialog(); break;
    default: break;
    }
    g_redraw = 1;
}

/* ================================================================== */
/* Editor input                                                        */
/* ================================================================== */
static void caret_moved(int extend) {
    undo_break = 1;
    if (!extend && !D.mark) sel_clear();
    g_manual_scroll = 0;   /* a caret move resumes follow-scrolling */
    g_redraw = 1;
}

static void move_vertical(int lines, int extend) {
    if (extend || D.mark) sel_start();
    int cv = vl_of(D.row, D.col);
    if (D.want_x < 0) D.want_x = vl_relx(cv, D.col);
    int nv = iclamp(cv + lines, 0, VLn - 1);
    if (nv == cv) {
        if (lines < 0) D.col = 0;
        else D.col = D.buf.lines[D.row].len;
    } else {
        D.row = VL[nv].row;
        D.col = vl_col_at(nv, D.want_x);
    }
    int keep = D.want_x;
    caret_moved(extend);
    D.want_x = keep;
}

static void move_horizontal(int dir, int extend) {
    if (extend || D.mark) sel_start();
    else if (sel_active()) {
        /* collapse the selection to the side we are moving towards */
        int sr, sc, er, ec;
        sel_bounds(&sr, &sc, &er, &ec);
        sel_clear();
        if (dir < 0) { D.row = sr; D.col = sc; } else { D.row = er; D.col = ec; }
        D.want_x = -1;
        caret_moved(0);
        return;
    }
    if (dir < 0) {
        if (D.col > 0) D.col--;
        else if (D.row > 0) { D.row--; D.col = D.buf.lines[D.row].len; }
    } else {
        if (D.col < D.buf.lines[D.row].len) D.col++;
        else if (D.row + 1 < D.buf.count) { D.row++; D.col = 0; }
    }
    D.want_x = -1;
    caret_moved(extend);
}

static void key_home(void) {
    if (D.mark) sel_start();
    int ind = line_indent(&D.buf.lines[D.row]);
    int cv = vl_of(D.row, D.col);
    if (S.wrap && VL[cv].c0 > 0 && D.col != VL[cv].c0) D.col = VL[cv].c0;
    else D.col = D.col == ind ? 0 : ind;
    D.want_x = -1;
    caret_moved(0);
}

static void key_end(void) {
    if (D.mark) sel_start();
    int cv = vl_of(D.row, D.col);
    int end = VL[cv].c1;
    if (S.wrap && end < D.buf.lines[D.row].len && D.col != end - 1) D.col = imax(VL[cv].c0, end - 1);
    else D.col = D.buf.lines[D.row].len;
    D.want_x = -1;
    caret_moved(0);
}

/* Keys while the find bar has focus; returns 1 when consumed. */
static int findbar_key(Ev *ev) {
    if (!FB.open || FB.focus < 0) return 0;
    LineEdit *e = FB.focus == 0 ? &FB.find : &FB.repl;
    if (ev->type == EV_KEY) {
        switch (ev->key) {
        case KEY_ESC: FB.open = 0; g_redraw = 1; return 1;
        case '\t': case KEY_BTAB:
            if (FB.replace) FB.focus = !FB.focus;
            return 1;
        case KEY_ENTER:
            if (FB.focus == 1) { if (!replace_current()) find_next(1); else find_next(1); }
            else find_next(1);
            return 1;
        case KEY_UP: find_next(-1); return 1;
        case KEY_DOWN: find_next(1); return 1;
        case CTL('a'):
            if (FB.replace) { replace_all(); return 1; }
            break;
        case CTL('t'): FB.icase = !FB.icase; find_count(); return 1;
        case CTL('f'): FB.focus = 0; return 1;
        case CTL('r'): FB.replace = 1; FB.focus = 1; return 1;
        default: break;
        }
        if (ev->key >= KEY_F(1) && ev->key <= KEY_F(12)) return 0;
        if (ev->key < 32 && ev->key != CTL('u') && ev->key != CTL('w') && ev->key != CTL('e')) return 0;
    }
    if (ev->type != EV_KEY && ev->type != EV_CHAR) return 0;
    int r = le_key(e, ev->type, ev->key, ev->ch);
    if (r == 1 && FB.focus == 0) {
        /* incremental: jump to the first match from where the search began */
        find_count();
        if (FB.find.n) {
            int sr = D.row, sc = D.col;
            if (sel_active()) { int er, ec; sel_bounds(&sr, &sc, &er, &ec); }
            if (find_from(sr, sc, 1)) find_count();
        }
    }
    return r != 0;
}

static void editor_key(Ev *ev) {
    if (agent_key(ev)) return;
    if (findbar_key(ev)) return;
    if (ev->type == EV_CHAR) {
        wint_t c = ev->ch;
        doc_insert(&c, 1, HK_TYPE);
        return;
    }
    int k = ev->key;
    if (k >= KEY_F(1) && k <= KEY_F(12)) {
        int n = k - KEY_F(0);
        if (FKEY_ACTION[n] == -2) { int a = menubar_run(0); if (a) do_action(a, -1); }
        else do_action(FKEY_ACTION[n], -1);
        return;
    }
    switch (k) {
    case KEY_UP: move_vertical(-1, 0); break;
    case KEY_DOWN: move_vertical(1, 0); break;
    case KEY_LEFT: move_horizontal(-1, 0); break;
    case KEY_RIGHT: move_horizontal(1, 0); break;
    case KEY_PPAGE: D.top = imax(0, D.top - (LY.th - 1)); move_vertical(-(LY.th - 1), 0); break;
    case KEY_NPAGE: D.top = imin(imax(0, VLn - LY.th / 2), D.top + LY.th - 1); move_vertical(LY.th - 1, 0); break;
    case KEY_HOME: key_home(); break;
    case KEY_END: key_end(); break;
    case KEY_ENTER: doc_newline(!input_pending()); break;   /* pasted newlines keep their text as-is */
    case KEY_BACKSPACE: doc_backspace(); break;
    case KEY_DC: doc_delete(); break;
    case KEY_IC: do_action(A_OVERWRITE, -1); break;
    case '\t': doc_indent(1); break;
    case KEY_BTAB: doc_indent(-1); break;
    case KEY_ESC:
        if (FB.open) FB.open = 0;
        else if (D.sel || D.mark) sel_clear();
        else if (AG.open) agent_close();
        else if (g_msg[0]) g_msg[0] = 0;
        break;
    case 0: do_action(A_MARK, -1); break;                      /* Ctrl+Space */
    case CTL('a'): do_action(A_SELALL, -1); break;
    case CTL('b'): do_action(A_FINDPREV, -1); break;
    case CTL('c'): do_action(A_COPY, -1); break;
    case CTL('d'): do_action(A_DUP, -1); break;
    case CTL('e'): do_action(A_INS_SCENE, -1); break;
    case CTL('f'): do_action(A_FIND, -1); break;
    case CTL('g'): do_action(A_GOTO, -1); break;
    case CTL('k'): do_action(A_CUTLINE, -1); break;
    case CTL('l'): do_action(A_REDRAW, -1); break;
    case CTL('n'): do_action(A_NEW, -1); break;
    case CTL('o'): do_action(A_OPEN, -1); break;
    case CTL('p'): do_action(A_PALETTE, -1); break;
    case CTL('q'): do_action(A_QUIT, -1); break;
    case CTL('r'): do_action(A_REPLACE, -1); break;
    case CTL('s'): do_action(A_SAVE, -1); break;
    case CTL('t'): do_action(A_GOTOSCENE, -1); break;
    case CTL('v'): do_action(A_PASTE, -1); break;
    case CTL('w'): do_action(A_WRAP, -1); break;
    case CTL('x'): do_action(A_CUT, -1); break;
    case CTL('y'): do_action(A_REDO, -1); break;
    case CTL('z'): do_action(A_UNDO, -1); break;
    case 0x1d: do_action(A_NEXTSCENE, -1); break;              /* Ctrl+] */
    case 0x1c: do_action(A_PREVSCENE, -1); break;              /* Ctrl+\ */
    case 0x1f: do_action(A_COMMENT, -1); break;                /* Ctrl+/ */
    default: break;
    }
}

/* Screen position -> buffer position inside the text area. */
static int pos_from_screen(int y, int x, int *row, int *col) {
    int v = D.top + (y - LY.ty0);
    if (v < 0) v = 0;
    if (v >= VLn) { *row = D.buf.count - 1; *col = D.buf.lines[*row].len; return 1; }
    int relx = x - LY.tx0 + (S.wrap ? 0 : D.left);
    *row = VL[v].row;
    *col = vl_col_at(v, imax(0, relx));
    return 1;
}

static int g_dragging;

static void editor_mouse(Ev *ev) {
    if (agent_mouse(ev)) return;
    MEVENT *m = &ev->m;
    int y = m->y, x = m->x;
    if (m->bstate & MEV_WHEEL_UP) { scroll_view(-3); return; }
    if (m->bstate & MEV_WHEEL_DOWN) { scroll_view(3); return; }
    if (m->bstate & BUTTON1_RELEASED) { g_dragging = 0; g_hold = 0; g_redraw = 1; return; }
    if ((m->bstate & MEV_MOTION) && g_dragging) {
        if (y < LY.ty0) scroll_view(-1);
        if (y >= LY.ty0 + LY.th) scroll_view(1);
        if (g_hold) {
            g_hold_y = iclamp(y, LY.ty0, LY.ty0 + LY.th - 1);
            g_hold_x = imin(x, LY.sb_x - 1);
        }
        int r, c;
        pos_from_screen(iclamp(y, LY.ty0, LY.ty0 + LY.th - 1), imin(x, LY.sb_x - 1), &r, &c);
        if (g_dragging == 2) {
            /* gutter drag selects whole lines */
            if (r >= D.srow) { D.row = imin(r + 1, D.buf.count - 1); D.col = r + 1 < D.buf.count ? 0 : D.buf.lines[r].len; }
            else { D.row = r; D.col = 0; }
        } else {
            D.row = r;
            D.col = c;
        }
        D.want_x = -1;
        g_redraw = 1;
        return;
    }
    if (!(m->bstate & BUTTON1_PRESSED)) return;
    if (y == 0) {
        for (int i = 0; i < NMENUS; i++)
            if (x >= LY.bar_x[i] && x < LY.bar_x[i] + LY.bar_w[i]) { int a = menubar_run(i); if (a) do_action(a, -1); return; }
        return;
    }
    for (int i = 0; i < NHITS; i++) {
        Hit *h = &HITS[i];
        if (y != h->y || x < h->x0 || x >= h->x1) continue;
        if (h->action == -100) { ungetch(KEY_F(h->arg)); return; }
        if (h->arg == 1001) { FB.icase = !FB.icase; find_count(); return; }
        if (h->arg == 1002) { replace_current(); find_next(1); return; }
        if (h->arg == 1003) { replace_all(); return; }
        if (h->action == A_INS_MEDIA) { media_picker(h->arg); return; }
        if (h->action == A_GOTOSCENE) { goto_scene(h->arg); return; }
        if (h->action) { do_action(h->action, -1); return; }
        return;
    }
    if (y == LY.status_y && g_msg[0] && x < COLS / 2) {
        /* read the message back from the screen and copy it */
        char text[1024];
        int n = mvwinnstr(stdscr, y, 0, text, (int)sizeof text - 1);
        if (n > 0) {
            text[n] = 0;
            char *a = text, *e = text + strlen(text);
            while (*a == ' ') a++;
            while (e > a && e[-1] == ' ') *--e = 0;
            tui_clipboard(a);
            toast(MSG_INFO, "Message copied\n%s", a);
        }
        return;
    }
    if (FB.open && y >= LY.find_y && y < LY.find_y + find_bar_rows()) {
        FB.focus = (y - LY.find_y) ? 1 : 0;
        return;
    }
    if (y < LY.ty0 || y >= LY.ty0 + LY.th) return;
    if (FB.open) FB.focus = -1;
    if (x == LY.sb_x && VLn > LY.th) {
        D.top = iclamp((int)((long)(y - LY.ty0) * VLn / LY.th) - LY.th / 2, 0, imax(0, VLn - LY.th));
        g_redraw = 1;
        return;
    }
    if (x > LY.sb_x) return;
    g_hold = 1;
    g_hold_y = y;
    g_hold_x = x;
    g_manual_scroll = 0;   /* clicking the text resumes follow-scrolling */
    int r, c;
    pos_from_screen(y, x, &r, &c);
    undo_break = 1;
    D.mark = 0;
    if (x < LY.tx0) {
        /* gutter: select the whole line */
        int end = r + 1 < D.buf.count ? r + 1 : r;
        sel_set(r, 0, end, end == r ? D.buf.lines[r].len : 0);
        g_dragging = 2;
        return;
    }
    if (ev->clicks == 2) {
        int a, b;
        word_bounds(r, c, &a, &b);
        sel_set(r, a, r, b);
        g_dragging = 0;
        return;
    }
    if (ev->clicks == 3) {
        int end = r + 1 < D.buf.count ? r + 1 : r;
        sel_set(r, 0, end, end == r ? D.buf.lines[r].len : 0);
        g_dragging = 0;
        return;
    }
    D.row = r;
    D.col = c;
    D.want_x = -1;
    D.sel = 1;
    D.srow = r;
    D.scol = c;
    g_dragging = 1;
}

/* ================================================================== */
/* Timers and focus                                                    */
/* ================================================================== */
static void on_focus(int in) {
    g_focus = in;
    if (!in && S.autosave_blur && D.path[0] && doc_dirty()) write_file(D.path);
    if (in) {
        media_scan();
        struct stat st;
        if (D.path[0] && D.mtime && stat(D.path, &st) == 0 && st.st_mtime != D.mtime) {
            D.mtime = st.st_mtime;
            toast(MSG_WARN, "%s changed on disk\nFile → Revert reloads it", doc_title());
        }
    }
}

static void timers_tick(void) {
    double t = now_ms();
    agent_tick(t);
    if (g_check_due && t >= g_check_due) { g_check_due = 0; live_check_start(); g_redraw = 1; }
    toasts_tick();
    if (g_msg[0] && g_msg_kind != MSG_ERR && g_msg_kind != MSG_BUSY && t - g_msg_t > 8000) { g_msg[0] = 0; g_redraw = 1; }
    static int last_dirty = -1;
    if (doc_dirty() != last_dirty) { last_dirty = doc_dirty(); set_title(); }
}

/* ================================================================== */
/* Welcome screen                                                      */
/* ================================================================== */
typedef struct { TUI_Animator type; int sel; } Welcome;

static const struct { const char *label, *keys; int action; } WELCOME_ITEMS[] = {
    { "New storyboard wizard", "", A_WIZARD },
    { "Templates & tutorials", "F6", A_TEMPLATES },
    { "Open a file", "Ctrl+O", A_OPEN },
    { "Start typing", "Esc", A_NONE },
};

/* Recent files filtered down to .film storyboards (indexes into RECENT). */
static int WEL_REC[MAX_RECENT];
static int NWEL_REC;

static void welcome_recent_fill(void) {
    NWEL_REC = 0;
    for (int i = 0; i < NRECENT; i++)
        if (is_film_path(RECENT[i].path)) WEL_REC[NWEL_REC++] = i;
}

static void welcome_draw(Popup *p) {
    Welcome *wl = p->data;
    WINDOW *w = p->win;
    popup_frame(p, NULL, T->border);
    static const char *logo[] = {
        "█ █ █ █▀▄ ▀█▀ █▀▀ █▀█ █▄█",
        "▀▄▀ █ █▄▀  █  ██▄ █▀▄ █ █",
    };
    for (int i = 0; i < 2; i++) {
        wattrset(w, A_BOLD);
        wset_bg_rgb(w, T->panel);
        wmove(w, 1 + i, (p->w - utf8_cols(logo[i])) / 2);
        wgradstr(w, logo[i], T->accent, T->accent2);
    }
    wattrset(w, A_NORMAL);
    wset_rgb(w, T->muted, T->panel);
    const char *tag = "Write a .film storyboard. Get a video.";
    typewriter(w, 4, (p->w - utf8_cols(tag)) / 2, tag, S.animations ? tui_animator_progress(&wl->type) : 1, T->panel);
    int y = 6;
    for (int i = 0; i < ARRAY_LEN(WELCOME_ITEMS); i++, y++) {
        int sel = wl->sel == i;
        uint32_t bg = sel ? T->accent : T->panel;
        wfill(w, y, 3, p->w - 6, bg);
        wtext(w, y, 5, WELCOME_ITEMS[i].label, sel ? contrast_on(T->accent) : T->text, bg, sel ? A_BOLD : A_NORMAL);
        wtext(w, y, p->w - 5 - utf8_cols(WELCOME_ITEMS[i].keys), WELCOME_ITEMS[i].keys, sel ? contrast_on(T->accent) : T->muted, bg, A_NORMAL);
    }
    int nrec = imin(NWEL_REC, p->h - y - 4);
    if (nrec > 0) {
        y++;
        wtext(w, y++, 3, "RECENT", T->accent2, T->panel, A_BOLD);
        for (int i = 0; i < nrec; i++, y++) {
            int idx = ARRAY_LEN(WELCOME_ITEMS) + i;
            int ri = WEL_REC[i];
            int sel = wl->sel == idx;
            uint32_t bg = sel ? T->accent : T->panel;
            wfill(w, y, 3, p->w - 6, bg);
            wtext_fit(w, y, 5, 28, path_base(RECENT[ri].path), sel ? contrast_on(T->accent) : T->text, bg, sel ? A_BOLD : A_NORMAL);
            char dir[PATH_MAX];
            path_dir(RECENT[ri].path, dir, sizeof dir);
            wtext_fit(w, y, 34, p->w - 39, dir, sel ? contrast_on(T->accent) : T->dim, bg, A_NORMAL);
        }
    }
    char foot[128];
    snprintf(foot, sizeof foot, " ↑↓ Enter · F1 help · %s ", vt_ok ? "vidterminal found" : "vidterminal.py not found");
    popup_footer(p, foot);
}

static void welcome(void) {
    Welcome wl;
    memset(&wl, 0, sizeof wl);
    tui_animator_init_eased(&wl.type, 1100, false, false, tui_ease_cubic_out);
    animate_for(1200);
    welcome_recent_fill();
    int nrec = NWEL_REC;
    int total = ARRAY_LEN(WELCOME_ITEMS) + nrec;
    Popup *p = popup_center(imin(LINES - 2, 9 + ARRAY_LEN(WELCOME_ITEMS) + (nrec ? nrec + 2 : 0)), 72, ANIM_DROP, welcome_draw, &wl);
    int choice = -1;
    for (;;) {
        Ev ev;
        next_event(&ev);
        if (ev.type == EV_KEY) {
            if (ev.key == KEY_ESC) break;
            if (ev.key == KEY_UP) wl.sel = (wl.sel + total - 1) % total;
            else if (ev.key == KEY_DOWN || ev.key == '\t') wl.sel = (wl.sel + 1) % total;
            else if (ev.key == KEY_ENTER) { choice = wl.sel; break; }
            else { ungetch(ev.key); break; }
        } else if (ev.type == EV_CHAR) {
            unget_wch((wchar_t)ev.ch);
            break;
        } else if (ev.type == EV_MOUSE && (ev.m.bstate & BUTTON1_PRESSED)) {
            int y = ev.m.y, x = ev.m.x;
            if (!wenclose(p->win, y, x)) break;
            wmouse_trafo(p->win, &y, &x, FALSE);
            int idx = y - 6;
            if (idx >= 0 && idx < ARRAY_LEN(WELCOME_ITEMS)) { choice = idx; break; }
            idx = y - 6 - ARRAY_LEN(WELCOME_ITEMS) - 2;
            if (idx >= 0 && idx < nrec) { choice = ARRAY_LEN(WELCOME_ITEMS) + idx; break; }
        }
    }
    popup_free(p);
    if (choice < 0) return;
    if (choice < ARRAY_LEN(WELCOME_ITEMS)) { if (WELCOME_ITEMS[choice].action) do_action(WELCOME_ITEMS[choice].action, -1); }
    else load_file(RECENT[WEL_REC[choice - ARRAY_LEN(WELCOME_ITEMS)]].path);
}

/* ================================================================== */
/* main                                                                */
/* ================================================================== */
static void usage(void) {
    printf("%s %s — a storyboard editor for Vidterminal\n\n"
           "usage: vidterm [file]\n\n"
           "  -h, --help      show this help\n"
           "  --version       print the version\n"
           "  --doctor        check the executable, bundled engine and external tools\n\n"
           "Uses the bundled Vidterminal engine by default.\n"
           "Override: VIDTERMINAL=/path/to/vidterminal.py\n", APP_NAME, APP_VERSION);
}

static void shutdown_ui(void) {
    for (int i = 0; i < JOB_COUNT; i++) {
        if (!JOBS[i].active) continue;
        job_kill(&JOBS[i]);
        waitpid(JOBS[i].pid, NULL, 0);
        if (JOBS[i].tmp[0]) unlink(JOBS[i].tmp);
    }
    tui_song_stop();
    tui_tone_all_stop();
    tui_wav_stop(0);
    if (tui_sound_active()) tui_sound_shutdown();
    while (NTOASTS) popup_free(TOASTS[--NTOASTS]);
    if (BADGE) { popup_free(BADGE); BADGE = NULL; }
    agent_shutdown();
    if (w_side) { delwin(w_side); w_side = NULL; }
    if (D.path[0]) recent_touch(D.path, D.row, D.col);
    focusreport(false);
    putp("\x1b[?1002l\x1b[?1000l\x1b[0 q");
    mousemask(0, NULL);
    tui_title("");
    endwin();
}

/* `--doctor` audits an installed copy without needing a terminal. It uses the
 * same executable-relative lookup as the editor, so it also catches a binary
 * that was moved away from its dependencies. */
static void doctor_indent(const char *text) {
    for (const char *p = text; p && *p;) {
        const char *nl = strchr(p, '\n');
        int n = nl ? (int)(nl - p) : (int)strlen(p);
        printf("    %.*s\n", n, p);
        if (!nl) break;
        p = nl + 1;
    }
}

static const char *doctor_tool(const char *name, char *out, size_t n) {
    if (vt_find_command(name, out)) return out;
    scopy(out, n, "missing");
    return out;
}

static int doctor_cmd(const char *arg0) {
    char path[PATH_MAX];
    char py_path[PATH_MAX], ff_path[PATH_MAX], fp_path[PATH_MAX], cu_path[PATH_MAX];

    printf("%s %s\n", APP_NAME, APP_VERSION);
#if defined(__APPLE__)
    printf("  %-11s macOS", "platform");
#elif defined(__linux__)
    printf("  %-11s Linux", "platform");
#else
    printf("  %-11s POSIX", "platform");
#endif
#if defined(__x86_64__) || defined(__amd64__)
    printf(" x86_64\n");
#elif defined(__aarch64__) || defined(__arm64__)
    printf(" arm64\n");
#else
    printf(" (unknown)\n");
#endif

    config_load();
    vt_init(arg0);
    vt_locate(vt_dir);
    printf("  %-11s %s\n", "executable", vt_dir[0] ? vt_dir : ".");
    const char *engine_src = "bundled";
    char bundled[PATH_MAX];
    if (S.vt_path[0] && file_exists(S.vt_path)) engine_src = "config override";
    else if (getenv("VIDTERMINAL") && *getenv("VIDTERMINAL") && file_exists(getenv("VIDTERMINAL")))
        engine_src = "VIDTERMINAL";
    else {
        bundled[0] = 0;
        if (vt_dir[0]) path_join(bundled, sizeof bundled, vt_dir, "dependencies/vidterminal/vidterminal.py");
        if (!file_exists(bundled)) engine_src = "PATH fallback";
    }
    if (vt_ok) printf("  %-11s %s (%s)\n", "engine", VT, engine_src);
    else printf("  %-11s %s\n", "engine", "MISSING");

    const char *py = doctor_tool("python3", py_path, sizeof py_path);
    printf("  %-11s %s\n", "python3", py);
    const char *ff = doctor_tool("ffmpeg", ff_path, sizeof ff_path);
    printf("  %-11s %s\n", "ffmpeg", ff);
    const char *fp = doctor_tool("ffprobe", fp_path, sizeof fp_path);
    printf("  %-11s %s\n", "ffprobe", fp);
    const char *cu = doctor_tool("curl", cu_path, sizeof cu_path);
    printf("  %-11s %s\n", "curl", cu);

    config_dir(path, sizeof path);
    printf("  %-11s %s\n", "config", path);

    if (!vt_ok) {
        printf("\n  The bundled engine was not found next to the executable.\n"
               "  Reinstall with ./install.sh, or set VIDTERMINAL=/path/to/vidterminal.py.\n");
        return 1;
    }
    if (!strcmp(py, "missing"))
        printf("\n  Python 3.10+ is required for checking and rendering storyboards.\n");

    char *args[] = { "doctor", NULL };
    char *out = NULL, *err = NULL;
    printf("\n  Engine report:\n");
    int st = run_capture(args, NULL, NULL, &out, &err);
    if (out && *out) doctor_indent(out);
    else if (err && *err) doctor_indent(err);
    int render_ok = strcmp(ff, "missing") && strcmp(fp, "missing");
    if (st != 0) {
        printf("\n  The engine is installed but not fully ready.\n");
        if (!render_ok)
            printf("  Install FFmpeg and FFprobe (with libx264) to check and render videos.\n");
        else
            printf("  See the engine report above for missing filters, fonts or encoders.\n");
    }
    if (!strcmp(cu, "missing"))
        printf("\n  Note: curl is missing, so the agent's web search and fetch tools are unavailable.\n");
    free(out);
    free(err);
    return st == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        if (!strcmp(argv[i], "--version")) { printf("%s %s (%s)\n", APP_NAME, APP_VERSION, curses_version()); return 0; }
        if (!strcmp(argv[i], "--doctor")) return doctor_cmd(argv[0]);
        file = argv[i];
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fputs("vidterm needs an interactive terminal.\n", stderr);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    config_load();
    recent_load();
    vt_init(argv[0]);
    vt_locate(vt_dir);
    ai_load();
    buf_init(&D.buf);
    buf_reset(&D.buf);
    D.lang = LANG_FILM;
    D.want_x = -1;

    if (!initscr()) { fputs("cannot initialise the terminal\n", stderr); return 1; }
    g_lines = LINES;
    g_cols = COLS;
    savetty();
    raw();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    meta(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    set_escdelay(25);
    set_tabsize(S.tabw);
    if (has_colors() || 1) start_color();
    g_rgb = tui_terminal_rgb_capable();
    theme_apply();
    mousemask(BUTTON1_PRESSED | BUTTON1_RELEASED | BUTTON1_CLICKED | BUTTON3_PRESSED |
              BUTTON4_PRESSED | BUTTON5_PRESSED, NULL);
    mouseinterval(0);
    putp("\x1b[?1002h");            /* report drags (button-event tracking) */
    focusreport(true);
    def_prog_mode();
    tui_animator_init_sine(&AN_PULSE, 1600);
    tui_animator_init(&AN_SPIN, 800, true, false);
    tui_animator_init(&AN_MARQUEE, 9000, true, false);
    slk_init(3);
    for (int i = 1; i <= 12; i++) slk_set(i, FKEY_LABEL[i], 0);

    if (file) load_file(file);
    else {
        D.saved_version = D.version = ++vcounter;
        media_scan();
    }
    set_title();
    catalog_request();
    if (vt_ok) run_info_job(JOB_DOCTOR, "doctor", on_doctor, "quiet");
    else msg(MSG_WARN, "vidterminal.py not found · editing works, rendering needs it (F12 Settings)");

    if (!file) welcome();
    while (!g_quit) {
        Ev ev;
        next_event(&ev);
        if (ev.type == EV_MOUSE) editor_mouse(&ev);
        else editor_key(&ev);
    }
    shutdown_ui();
    buf_free(&D.buf);
    hist_clear(UNDO, &undo_n);
    hist_clear(REDO, &redo_n);
    free(UNDO);
    free(REDO);
    free(CLIP);
    free(VL);
    free(VLfirst);
    free(FX);
    free(MEDIA);
    free(wav_samples);
    for (int i = 0; i < RD.logn; i++) free(RD.log[i]);
    free(RD.log);
    for (int i = 0; i < JOB_COUNT; i++) { free(JOBS[i].out); free(JOBS[i].err); }
    return 0;
}
