#define _GNU_SOURCE
#include "subs.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int subs_is_sub(const char *name)
{
    const char *d = strrchr(name, '.');
    return d && (!strcasecmp(d, ".srt") || !strcasecmp(d, ".vtt") || !strcasecmp(d, ".lrc"));
}

static void add(subs *s, double a, double b, const char *txt)
{
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 256;
        s->c = realloc(s->c, sizeof *s->c * (size_t)s->cap);
    }
    s->c[s->n].start = a;
    s->c[s->n].end = b;
    s->c[s->n].text = strdup(txt);
    s->n++;
}

/* "01:02:03,456" / "02:03.456" / "1:02:03.4" -> seconds; -1 if not a time */
static double parse_time(const char *p, const char **end)
{
    double v[3] = { 0, 0, 0 };
    int k = 0;
    while (k < 3) {
        if (!isdigit((unsigned char)*p)) break;
        char *e;
        v[k++] = strtod(p, &e);
        if (*e == ',') { /* SRT decimal comma */
            char *e2;
            double frac = strtod(e + 1, &e2);
            int digits = (int)(e2 - e - 1);
            while (digits-- > 0) frac /= 10;
            v[k - 1] = (double)(long)v[k - 1] + frac;
            e = e2;
        }
        p = e;
        if (*p == ':') p++;
        else break;
    }
    if (end) *end = p;
    if (k < 2) return -1;
    return k == 3 ? v[0] * 3600 + v[1] * 60 + v[2] : v[0] * 60 + v[1];
}

/* text without tags (<i>, {\an8}), lines joined with spaces */
static void clean(const char *in, char *out, size_t n)
{
    size_t o = 0;
    int tag = 0;
    for (const char *p = in; *p && o + 1 < n; p++) {
        if (*p == '<' || *p == '{') { tag = *p; continue; }
        if (tag) { if ((tag == '<' && *p == '>') || (tag == '{' && *p == '}')) tag = 0; continue; }
        char c = *p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p;
        if (c == ' ' && (o == 0 || out[o - 1] == ' ')) continue;
        out[o++] = c;
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
    /* a few entities that show up in VTT */
    char *q;
    while ((q = strstr(out, "&amp;"))) memmove(q + 1, q + 5, strlen(q + 5) + 1);
}

void subs_parse(subs *s, const char *data, double offset)
{
    if (!data) return;
    if (!strncmp(data, "\xEF\xBB\xBF", 3)) data += 3; /* BOM */
    if (!strstr(data, "-->")) { /* LRC: [mm:ss.xx]text */
        for (const char *line = data; *line;) {
            const char *nl = strchr(line, '\n');
            size_t len = nl ? (size_t)(nl - line) : strlen(line);
            char buf[1024];
            snprintf(buf, sizeof buf, "%.*s", (int)(len < sizeof buf ? len : sizeof buf - 1), line);
            double times[16];
            int nt = 0;
            const char *p = buf;
            while (*p == '[' && nt < 16) {
                const char *e;
                double t = parse_time(p + 1, &e);
                if (t < 0 || *e != ']') break;
                times[nt++] = t;
                p = e + 1;
            }
            if (nt) {
                char txt[1024];
                clean(p, txt, sizeof txt);
                for (int i = 0; i < nt; i++) add(s, times[i] + offset, -1, txt);
            }
            line = nl ? nl + 1 : line + len;
        }
        return;
    }
    /* SRT / WebVTT: blocks with "start --> end" then text lines until a blank line */
    const char *p = data;
    while ((p = strstr(p, "-->"))) {
        const char *ls = p;
        while (ls > data && ls[-1] != '\n') ls--;
        while (*ls == ' ') ls++;
        double a = parse_time(ls, NULL);
        const char *q = p + 3;
        while (*q == ' ') q++;
        double b = parse_time(q, NULL);
        const char *t = strchr(p, '\n');
        if (!t) break;
        t++;
        const char *e = t;
        for (;;) { /* until an empty line */
            const char *nl = strchr(e, '\n');
            const char *ln = e;
            while (*ln == '\r' || *ln == ' ') ln++;
            if (!*ln || *ln == '\n') break;
            if (!nl) { e += strlen(e); break; }
            e = nl + 1;
        }
        if (a >= 0) {
            char raw[2048], txt[2048];
            size_t len = (size_t)(e - t);
            snprintf(raw, sizeof raw, "%.*s", (int)(len < sizeof raw ? len : sizeof raw - 1), t);
            clean(raw, txt, sizeof txt);
            if (txt[0]) add(s, a + offset, b >= 0 ? b + offset : -1, txt);
        }
        p = e > p + 3 ? e : p + 3;
    }
}

static int cmp_cue(const void *x, const void *y)
{
    const cue *a = x, *b = y;
    return a->start < b->start ? -1 : a->start > b->start;
}

void subs_clip(subs *s, int from, double until)
{
    int k = from;
    for (int i = from; i < s->n; i++) {
        if (s->c[i].start >= until) { free(s->c[i].text); continue; }
        if (s->c[i].end > until) s->c[i].end = until;
        s->c[k++] = s->c[i];
    }
    s->n = k;
}

void subs_finish(subs *s)
{
    if (!s->n) return;
    qsort(s->c, (size_t)s->n, sizeof *s->c, cmp_cue);
    for (int i = 0; i < s->n; i++)
        if (s->c[i].end < s->c[i].start) s->c[i].end = i + 1 < s->n ? s->c[i + 1].start : s->c[i].start + 5;
}

void subs_free(subs *s)
{
    for (int i = 0; i < s->n; i++) free(s->c[i].text);
    free(s->c);
    memset(s, 0, sizeof *s);
}

int subs_current(const subs *s, double t)
{
    int lo = 0, hi = s->n - 1, r = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (s->c[mid].start <= t) { r = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return r;
}

/* "dir/001 Name.en.srt" -> "name" */
static void norm(const char *path, char *out, size_t n)
{
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    const char *p = b;
    while (isdigit((unsigned char)*p)) p++;
    if (p > b && p - b <= 4 && *p == ' ') b = p + 1; /* our download prefix */
    snprintf(out, n, "%s", b);
    char *d = strrchr(out, '.');
    if (d) *d = 0;
    if (subs_is_sub(path)) { /* language tag: "name.en" */
        d = strrchr(out, '.');
        if (d && strlen(d + 1) >= 2 && strlen(d + 1) <= 3) *d = 0;
    }
    for (char *c = out; *c; c++) *c = (char)tolower((unsigned char)*c);
}

int subs_match(const char *subname, const bfile *files, int nfiles)
{
    char a[256], b[256];
    norm(subname, a, sizeof a);
    for (int i = 0; i < nfiles; i++) {
        norm(files[i].name, b, sizeof b);
        if (!strcmp(a, b)) return i;
    }
    return -1;
}
