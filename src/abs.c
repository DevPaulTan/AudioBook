#define _GNU_SOURCE
#include "abs.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "json.h"
#include "net.h"
#include "subs.h"

#define TMO 15000

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static char cfg_path[600];
static char server[512], user[128], token[2048], refresh[2048], device_id[48];

/* the user's progress list (from /api/me) */
typedef struct {
    char id[64];
    double cur, dur, progress;
    int finished;
    long long upd;
} prog;
static prog *progs;
static int nprogs;

void detail_free(book_detail *d)
{
    free(d->ch);
    free(d->files);
    free(d->subf);
    d->ch = NULL;
    d->files = NULL;
    d->subf = NULL;
    d->nch = d->nfiles = d->nsubf = 0;
}

/* ----------------------------------------------------------------- config */

static void save_cfg(void) /* m held */
{
    char tmp[620];
    snprintf(tmp, sizeof tmp, "%s.tmp", cfg_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "server=%s\nuser=%s\ntoken=%s\nrefresh=%s\ndevice_id=%s\n", server, user, token, refresh, device_id);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, cfg_path);
}

void abs_init(const char *app_dir)
{
    snprintf(cfg_path, sizeof cfg_path, "%s/abs.cfg", app_dir);
    FILE *f = fopen(cfg_path, "r");
    char line[2400];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(line, "server")) snprintf(server, sizeof server, "%s", eq);
        else if (!strcmp(line, "user")) snprintf(user, sizeof user, "%s", eq);
        else if (!strcmp(line, "token")) snprintf(token, sizeof token, "%s", eq);
        else if (!strcmp(line, "refresh")) snprintf(refresh, sizeof refresh, "%s", eq);
        else if (!strcmp(line, "device_id")) snprintf(device_id, sizeof device_id, "%s", eq);
        /* abs.cfg can also be written by hand: server=... + apikey=... */
        else if (!strcmp(line, "apikey")) snprintf(token, sizeof token, "%s", eq);
    }
    if (f) fclose(f);
    if (!device_id[0]) {
        srand((unsigned)time(NULL) ^ (unsigned)getpid());
        snprintf(device_id, sizeof device_id, "rg35xx-%08x%04x", (unsigned)rand(), (unsigned)rand() & 0xffff);
        pthread_mutex_lock(&m);
        save_cfg();
        pthread_mutex_unlock(&m);
    }
}

int abs_logged_in(void)
{
    pthread_mutex_lock(&m);
    int r = server[0] && token[0];
    pthread_mutex_unlock(&m);
    return r;
}

const char *abs_server(void) { return server; }
const char *abs_user(void) { return user; }

void abs_logout(void)
{
    pthread_mutex_lock(&m);
    token[0] = refresh[0] = 0;
    save_cfg();
    free(progs);
    progs = NULL;
    nprogs = 0;
    pthread_mutex_unlock(&m);
}

/* ---------------------------------------------------------------- helpers */

/* scheme://host[:port] of the server URL */
static void origin(char *dst, size_t n)
{
    snprintf(dst, n, "%s", server);
    char *p = strstr(dst, "://");
    p = p ? strchr(p + 3, '/') : NULL;
    if (p) *p = 0;
}

void abs_url(const char *path, char *dst, size_t n)
{
    pthread_mutex_lock(&m);
    if (!strncmp(path, "http://", 7) || !strncmp(path, "https://", 8)) snprintf(dst, n, "%s", path);
    else {
        /* a server under a sub path (https://host/audiobookshelf): paths from the
         * server already contain that prefix */
        const char *sp = strstr(server, "://");
        sp = sp ? strchr(sp + 3, '/') : NULL;
        if (sp && *sp && strcmp(sp, "/") && !strncmp(path, sp, strlen(sp))) {
            char o[512];
            origin(o, sizeof o);
            snprintf(dst, n, "%s%s", o, path);
        } else snprintf(dst, n, "%s%s", server, path);
    }
    pthread_mutex_unlock(&m);
}

void abs_headers(char *dst, size_t n)
{
    pthread_mutex_lock(&m);
    snprintf(dst, n, "Authorization: Bearer %s\r\n", token);
    pthread_mutex_unlock(&m);
}

static void normalize_server(const char *in, char *out, size_t n)
{
    while (*in == ' ') in++;
    if (strncmp(in, "http://", 7) && strncmp(in, "https://", 8)) snprintf(out, n, "http://%s", in);
    else snprintf(out, n, "%s", in);
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == '/' || out[l - 1] == ' ')) out[--l] = 0;
}

/* stores tokens from a login / refresh response */
static int take_tokens(jnode *root)
{
    jnode *u = json_get(root, "user");
    const char *at = json_str(u, "accessToken", NULL);
    if (!at) at = json_str(root, "accessToken", NULL);
    if (!at) at = json_str(u, "token", NULL); /* servers before 2.26 */
    if (!at || !at[0]) return -1;
    const char *rt = json_str(u, "refreshToken", NULL);
    if (!rt) rt = json_str(root, "refreshToken", NULL);
    pthread_mutex_lock(&m);
    snprintf(token, sizeof token, "%s", at);
    if (rt) snprintf(refresh, sizeof refresh, "%s", rt);
    const char *un = json_str(u, "username", NULL);
    if (un) snprintf(user, sizeof user, "%s", un);
    save_cfg();
    pthread_mutex_unlock(&m);
    return 0;
}

static int do_refresh(void)
{
    char rt[2048], url[700], hd[2200];
    pthread_mutex_lock(&m);
    snprintf(rt, sizeof rt, "%s", refresh);
    pthread_mutex_unlock(&m);
    if (!rt[0]) return -1;
    abs_url("/auth/refresh", url, sizeof url);
    snprintf(hd, sizeof hd, "x-refresh-token: %s\r\n", rt);
    http_resp r;
    int ok = -1;
    if (http_request_x("POST", url, "{}", hd, TMO, &r) == 0 && r.status == 200) {
        jnode *j = json_parse(r.body, NULL);
        ok = take_tokens(j);
        json_free(j);
    }
    fprintf(stderr, "[abs] token refresh: %s (HTTP %d)\n", ok ? "failed" : "ok", r.status);
    http_free(&r);
    return ok;
}

const char *abs_refresh_headers(void)
{
    static char h[2200];
    if (do_refresh()) return NULL;
    abs_headers(h, sizeof h);
    return h;
}

/* authorized request; refreshes the access token once on 401 */
static int req(const char *method, const char *path, const char *body, http_resp *r, char *err, size_t errlen)
{
    char url[1400], hd[2200];
    abs_url(path, url, sizeof url);
    for (int attempt = 0; attempt < 2; attempt++) {
        abs_headers(hd, sizeof hd);
        if (http_request_x(method, url, body, hd, TMO, r) != 0) {
            if (err) snprintf(err, errlen, "Server not reachable (%s)", r->err);
            return -1;
        }
        if (r->status == 401 && attempt == 0 && do_refresh() == 0) { http_free(r); continue; }
        break;
    }
    if (r->status == 401) {
        if (err) snprintf(err, errlen, "Login expired - please log in again");
        return -2;
    }
    if (r->status < 200 || r->status >= 300) {
        if (err) snprintf(err, errlen, "Server error %d on %s", r->status, path);
        return -1;
    }
    return 0;
}

static jnode *get_json(const char *path, char *err, size_t errlen)
{
    http_resp r;
    if (req("GET", path, NULL, &r, err, errlen)) { http_free(&r); return NULL; }
    jnode *j = json_parse(r.body, NULL);
    http_free(&r);
    if (!j && err) snprintf(err, errlen, "Bad answer from the server");
    return j;
}

/* ----------------------------------------------------------------- login */

static int check_status(const char *srv, char *err, size_t errlen)
{
    char url[600];
    snprintf(url, sizeof url, "%s/status", srv);
    http_resp r;
    int rc = http_request("GET", url, NULL, 8000, &r);
    if (rc) { snprintf(err, errlen, "Cannot reach %s (%s)", srv, r.err); http_free(&r); return -1; }
    jnode *j = r.status == 200 ? json_parse(r.body, NULL) : NULL;
    int ok = j && json_get(j, "isInit");
    if (ok) fprintf(stderr, "[abs] server %s version %s\n", srv, json_str(j, "serverVersion", "?"));
    else snprintf(err, errlen, "%s is not an Audiobookshelf server (HTTP %d)", srv, r.status);
    json_free(j);
    http_free(&r);
    return ok ? 0 : -1;
}

int abs_login(const char *srv_in, const char *u, const char *p, char *err, size_t errlen)
{
    char srv[512];
    normalize_server(srv_in, srv, sizeof srv);
    if (check_status(srv, err, errlen)) return -1;
    char url[600], body[1200], qu[400], qp[600];
    snprintf(url, sizeof url, "%s/login", srv);
    snprintf(body, sizeof body, "{\"username\":%s,\"password\":%s}", json_quote(qu, sizeof qu, u), json_quote(qp, sizeof qp, p));
    http_resp r;
    if (http_request_x("POST", url, body, "x-return-tokens: true\r\n", TMO, &r)) {
        snprintf(err, errlen, "Login failed (%s)", r.err);
        http_free(&r);
        return -1;
    }
    if (r.status == 401 || r.status == 403) {
        snprintf(err, errlen, "Wrong username or password");
        http_free(&r);
        return -1;
    }
    if (r.status != 200) {
        snprintf(err, errlen, "Login failed (HTTP %d)", r.status);
        http_free(&r);
        return -1;
    }
    jnode *j = json_parse(r.body, NULL);
    pthread_mutex_lock(&m);
    snprintf(server, sizeof server, "%s", srv);
    snprintf(user, sizeof user, "%s", u);
    refresh[0] = 0;
    pthread_mutex_unlock(&m);
    int rc = take_tokens(j);
    json_free(j);
    http_free(&r);
    if (rc) { snprintf(err, errlen, "Login answer had no token"); return -1; }
    abs_refresh_progress();
    return 0;
}

int abs_login_key(const char *srv_in, const char *key, char *err, size_t errlen)
{
    char srv[512];
    normalize_server(srv_in, srv, sizeof srv);
    if (check_status(srv, err, errlen)) return -1;
    pthread_mutex_lock(&m);
    snprintf(server, sizeof server, "%s", srv);
    snprintf(token, sizeof token, "%s", key);
    refresh[0] = 0;
    pthread_mutex_unlock(&m);
    jnode *j = get_json("/api/me", err, errlen);
    if (!j) { abs_logout(); return -1; }
    pthread_mutex_lock(&m);
    snprintf(user, sizeof user, "%s", json_str(j, "username", "api key"));
    save_cfg();
    pthread_mutex_unlock(&m);
    json_free(j);
    abs_refresh_progress();
    return 0;
}

/* -------------------------------------------------------------- progress */

int abs_refresh_progress(void)
{
    jnode *j = get_json("/api/me", NULL, 0);
    if (!j) return -1;
    jnode *mp = json_get(j, "mediaProgress");
    int n = json_len(mp), k = 0;
    prog *p = calloc((size_t)(n ? n : 1), sizeof *p);
    for (jnode *e = mp ? mp->child : NULL; e; e = e->next) {
        if (json_str(e, "episodeId", NULL)) continue; /* podcasts */
        snprintf(p[k].id, sizeof p[k].id, "%s", json_str(e, "libraryItemId", ""));
        p[k].cur = json_num(e, "currentTime", 0);
        p[k].dur = json_num(e, "duration", 0);
        p[k].progress = json_num(e, "progress", 0);
        p[k].finished = (int)json_num(e, "isFinished", 0);
        p[k].upd = (long long)json_num(e, "lastUpdate", 0);
        k++;
    }
    pthread_mutex_lock(&m);
    free(progs);
    progs = p;
    nprogs = k;
    pthread_mutex_unlock(&m);
    json_free(j);
    return 0;
}

void abs_apply_progress(book *b)
{
    pthread_mutex_lock(&m);
    for (int i = 0; i < nprogs; i++)
        if (!strcmp(progs[i].id, b->id)) {
            b->cur = progs[i].cur;
            b->progress = progs[i].progress;
            b->finished = progs[i].finished;
            b->last_update = progs[i].upd;
            break;
        }
    pthread_mutex_unlock(&m);
}

static void set_local_prog(const char *id, double cur, double dur, int fin)
{
    pthread_mutex_lock(&m);
    int i;
    for (i = 0; i < nprogs; i++) if (!strcmp(progs[i].id, id)) break;
    if (i == nprogs) {
        progs = realloc(progs, sizeof *progs * (size_t)(nprogs + 1));
        memset(&progs[i], 0, sizeof progs[i]);
        snprintf(progs[i].id, sizeof progs[i].id, "%s", id);
        nprogs++;
    }
    progs[i].cur = cur;
    progs[i].dur = dur;
    progs[i].progress = dur > 0 ? cur / dur : 0;
    progs[i].finished = fin;
    progs[i].upd = (long long)time(NULL) * 1000;
    pthread_mutex_unlock(&m);
}

int abs_set_progress(const char *id, double cur, double dur, int finished)
{
    char path[200], body[300];
    snprintf(path, sizeof path, "/api/me/progress/%s", id);
    snprintf(body, sizeof body, "{\"currentTime\":%.2f,\"duration\":%.2f,\"progress\":%.5f,\"isFinished\":%s}", cur, dur,
             dur > 0 ? cur / dur : 0, finished ? "true" : "false");
    http_resp r;
    int rc = req("PATCH", path, body, &r, NULL, 0);
    http_free(&r);
    if (rc == 0) set_local_prog(id, cur, dur, finished);
    return rc;
}

int abs_get_progress(const char *id, double *cur, long long *upd, int *fin)
{
    char path[200];
    snprintf(path, sizeof path, "/api/me/progress/%s", id);
    http_resp r;
    int rc = req("GET", path, NULL, &r, NULL, 0);
    if (r.status == 404) { http_free(&r); return 1; }
    if (rc) { http_free(&r); return -1; }
    jnode *j = json_parse(r.body, NULL);
    http_free(&r);
    if (!j) return -1;
    *cur = json_num(j, "currentTime", 0);
    *upd = (long long)json_num(j, "lastUpdate", 0);
    *fin = (int)json_num(j, "isFinished", 0);
    json_free(j);
    return 0;
}

/* ----------------------------------------------------------------- items */

void abs_cover_url(const char *id, int width, char *dst, size_t n)
{
    char p[256], tok[2048];
    pthread_mutex_lock(&m);
    snprintf(tok, sizeof tok, "%s", token);
    pthread_mutex_unlock(&m);
    snprintf(p, sizeof p, "/api/items/%s/cover?width=%d&format=jpeg&token=", id, width);
    char u[900];
    abs_url(p, u, sizeof u);
    snprintf(dst, n, "%s%s", u, tok);
}

static void join_names(jnode *arr, const char *field, char *dst, size_t n)
{
    dst[0] = 0;
    for (jnode *e = arr ? arr->child : NULL; e; e = e->next) {
        const char *s = e->t == J_STR ? e->str : json_str(e, field, NULL);
        if (!s) continue;
        size_t l = strlen(dst);
        snprintf(dst + l, n - l, "%s%s", l ? ", " : "", s);
    }
}

/* fills a book from a library item (minified or expanded) */
static void parse_item(jnode *it, book *b)
{
    memset(b, 0, sizeof *b);
    snprintf(b->id, sizeof b->id, "%s", json_str(it, "id", ""));
    jnode *media = json_get(it, "media");
    jnode *md = json_get(media, "metadata");
    snprintf(b->title, sizeof b->title, "%s", json_str(md, "title", "Untitled"));
    const char *a = json_str(md, "authorName", NULL);
    if (a) snprintf(b->author, sizeof b->author, "%s", a);
    else join_names(json_get(md, "authors"), "name", b->author, sizeof b->author);
    const char *nn = json_str(md, "narratorName", NULL);
    if (nn) snprintf(b->narrator, sizeof b->narrator, "%s", nn);
    else join_names(json_get(md, "narrators"), "name", b->narrator, sizeof b->narrator);
    const char *sn = json_str(md, "seriesName", NULL);
    if (sn) snprintf(b->series, sizeof b->series, "%s", sn);
    else {
        jnode *sr = json_get(md, "series");
        jnode *s0 = sr && sr->t == J_ARR ? json_at(sr, 0) : sr && sr->t == J_OBJ ? sr : NULL;
        if (s0) {
            const char *seq = json_str(s0, "sequence", NULL);
            snprintf(b->series, sizeof b->series, "%s%s%s", json_str(s0, "name", ""), seq ? " #" : "", seq ? seq : "");
        }
    }
    b->dur = json_num(media, "duration", 0);
    jnode *mp = json_get(it, "mediaProgress"); /* "include=progress" / in-progress lists */
    if (mp) {
        b->cur = json_num(mp, "currentTime", 0);
        b->progress = json_num(mp, "progress", 0);
        b->finished = (int)json_num(mp, "isFinished", 0);
        b->last_update = (long long)json_num(mp, "lastUpdate", 0);
    } else abs_apply_progress(b);
    if (json_get(media, "coverPath") && json_get(media, "coverPath")->t == J_STR) abs_cover_url(b->id, 240, b->cover, sizeof b->cover);
}

static int parse_list(jnode *arr, book *out, int max)
{
    int k = 0;
    for (jnode *e = arr ? arr->child : NULL; e && k < max; e = e->next) {
        jnode *it = json_get(e, "libraryItem") ? json_get(e, "libraryItem") : e;
        const char *mt = json_str(it, "mediaType", "book");
        if (strcmp(mt, "book")) continue;
        parse_item(it, &out[k++]);
    }
    return k;
}

int abs_libraries(abs_lib *out, int max, char *err, size_t errlen)
{
    jnode *j = get_json("/api/libraries", err, errlen);
    if (!j) return -1;
    jnode *arr = j->t == J_ARR ? j : json_get(j, "libraries");
    int k = 0;
    for (jnode *e = arr ? arr->child : NULL; e && k < max; e = e->next) {
        snprintf(out[k].id, sizeof out[k].id, "%s", json_str(e, "id", ""));
        snprintf(out[k].name, sizeof out[k].name, "%s", json_str(e, "name", "Library"));
        snprintf(out[k].media_type, sizeof out[k].media_type, "%s", json_str(e, "mediaType", "book"));
        k++;
    }
    json_free(j);
    return k;
}

int abs_items(const char *lib, int page, int limit, int sort, book *out, int max, int *total, char *err, size_t errlen)
{
    static const char *sorts[] = { "media.metadata.title&desc=0", "media.metadata.authorName&desc=0", "addedAt&desc=1",
                                   "media.duration&desc=0" };
    char path[400];
    snprintf(path, sizeof path, "/api/libraries/%s/items?limit=%d&page=%d&minified=1&sort=%s", lib, limit, page,
             sorts[sort < 0 || sort > 3 ? 0 : sort]);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    int k = parse_list(json_get(j, "results"), out, max);
    if (total) *total = (int)json_num(j, "total", k);
    json_free(j);
    return k;
}

/* ------------------------------------------------- series / authors / ... */

/* "series." + base64(id), URL-encoded: the filter format of the web app */
static void filter_param(const char *group, const char *id, char *dst, size_t n)
{
    static const char tb[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char b[256];
    size_t l = strlen(id), o = 0;
    for (size_t i = 0; i < l && o + 5 < sizeof b; i += 3) {
        unsigned v = (unsigned char)id[i] << 16 | (i + 1 < l ? (unsigned char)id[i + 1] << 8 : 0) | (i + 2 < l ? (unsigned char)id[i + 2] : 0);
        b[o++] = tb[v >> 18 & 63];
        b[o++] = tb[v >> 12 & 63];
        b[o++] = i + 1 < l ? tb[v >> 6 & 63] : '=';
        b[o++] = i + 2 < l ? tb[v & 63] : '=';
    }
    b[o] = 0;
    char e[400];
    snprintf(dst, n, "%s.%s", group, url_encode(e, sizeof e, b));
}

/* compares numbers inside strings by value: "Book 2" < "Book 10" */
int natcmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            char *ea, *eb;
            double x = strtod(a, &ea), y = strtod(b, &eb);
            if (x != y) return x < y ? -1 : 1;
            a = ea;
            b = eb;
            continue;
        }
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static void parse_series(jnode *s, book *b)
{
    memset(b, 0, sizeof *b);
    b->kind = BK_SERIES;
    snprintf(b->id, sizeof b->id, "%s", json_str(s, "id", ""));
    snprintf(b->title, sizeof b->title, "%s", json_str(s, "name", "Series"));
    jnode *books = json_get(s, "books");
    double dur = 0;
    long long upd = 0;
    int fin = 0, n = 0;
    for (jnode *e = books ? books->child : NULL; e; e = e->next) {
        book t;
        parse_item(e, &t);
        if (n == 0) {
            snprintf(b->cover, sizeof b->cover, "%s", t.cover);
            snprintf(b->author, sizeof b->author, "%s", t.author);
        }
        n++;
        dur += t.dur;
        fin += t.finished;
        if (t.last_update > upd) upd = t.last_update;
        if (!t.finished) b->progress += t.progress;
    }
    b->count = n;
    b->nfin = fin;
    b->dur = json_num(s, "totalDuration", dur);
    b->last_update = upd;
    b->progress = n ? (fin + b->progress) / n : 0;
    b->finished = n && fin == n;
}

static void parse_author(jnode *a, book *b)
{
    memset(b, 0, sizeof *b);
    b->kind = BK_AUTHOR;
    snprintf(b->id, sizeof b->id, "%s", json_str(a, "id", ""));
    snprintf(b->title, sizeof b->title, "%s", json_str(a, "name", "Author"));
    b->count = (int)json_num(a, "numBooks", 0);
    if (!b->count) b->count = json_len(json_get(a, "libraryItems"));
    jnode *ip = json_get(a, "imagePath");
    if (ip && ip->t == J_STR && ip->str[0]) {
        char p[256], tok[2048], u[900];
        pthread_mutex_lock(&m);
        snprintf(tok, sizeof tok, "%s", token);
        pthread_mutex_unlock(&m);
        snprintf(p, sizeof p, "/api/authors/%s/image?width=240&format=jpeg&token=", b->id);
        abs_url(p, u, sizeof u);
        snprintf(b->cover, sizeof b->cover, "%s%s", u, tok);
    }
}

static void parse_collection(jnode *c, book *b)
{
    parse_series(c, b); /* same shape: id, name, books[] */
    b->kind = BK_COLL;
    b->author[0] = 0;
    snprintf(b->narrator, sizeof b->narrator, "%s", json_str(c, "description", ""));
}

int abs_search(const char *lib, const char *q, book **out, char *err, size_t errlen)
{
    char path[600], qe[400];
    snprintf(path, sizeof path, "/api/libraries/%s/search?limit=25&q=%s", lib, url_encode(qe, sizeof qe, q));
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *sr = json_get(j, "series"), *au = json_get(j, "authors"), *bk = json_get(j, "book");
    int cap = json_len(sr) + json_len(au) + json_len(bk) + 1, k = 0;
    book *v = calloc((size_t)cap, sizeof *v);
    /* series and authors that match first, then the books */
    for (jnode *e = sr ? sr->child : NULL; e && k < 6; e = e->next) {
        jnode *s = json_get(e, "series");
        if (!s) continue;
        parse_series(e, &v[k]); /* books are next to "series" */
        snprintf(v[k].id, sizeof v[k].id, "%s", json_str(s, "id", ""));
        snprintf(v[k].title, sizeof v[k].title, "%s", json_str(s, "name", "Series"));
        k++;
    }
    for (jnode *e = au ? au->child : NULL; e && k < 10; e = e->next) parse_author(e, &v[k++]);
    k += parse_list(bk, v + k, cap - k);
    json_free(j);
    *out = v;
    return k;
}

/* sort: 0 name, 1 recently added, 2 number of books */
int abs_series(const char *lib, int page, int limit, int sort, book *out, int max, int *total, char *err, size_t errlen)
{
    static const char *sorts[] = { "name&desc=0", "addedAt&desc=1", "numBooks&desc=1" };
    char path[400];
    snprintf(path, sizeof path, "/api/libraries/%s/series?limit=%d&page=%d&minified=1&sort=%s", lib, limit, page,
             sorts[sort < 0 || sort > 2 ? 0 : sort]);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *res = json_get(j, "results");
    int k = 0;
    for (jnode *e = res ? res->child : NULL; e && k < max; e = e->next) parse_series(e, &out[k++]);
    if (total) *total = (int)json_num(j, "total", k);
    json_free(j);
    return k;
}

typedef struct { double seq; int has; book b; } seqbook;
static int cmp_seq(const void *x, const void *y)
{
    const seqbook *a = x, *b = y;
    if (a->has != b->has) return a->has ? -1 : 1;
    if (a->has && a->seq != b->seq) return a->seq < b->seq ? -1 : 1;
    return natcmp(a->b.title, b->b.title);
}

/* sequence of a book in one series, from whatever the server sent */
static int find_seq(jnode *it, const char *sid, const char *sname, char *dst, size_t n)
{
    jnode *md = json_get(json_get(it, "media"), "metadata");
    jnode *sr = json_get(md, "series");
    if (sr && sr->t == J_ARR) {
        for (jnode *e = sr->child; e; e = e->next)
            if (!strcmp(json_str(e, "id", ""), sid)) { snprintf(dst, n, "%s", json_str(e, "sequence", "")); return dst[0] != 0; }
    } else if (sr && sr->t == J_OBJ) {
        snprintf(dst, n, "%s", json_str(sr, "sequence", ""));
        if (dst[0]) return 1;
    }
    jnode *sq = json_get(it, "sequence");
    if (sq && sq->t == J_STR && sq->str[0]) { snprintf(dst, n, "%s", sq->str); return 1; }
    if (sq && sq->t == J_NUM) { snprintf(dst, n, "%g", sq->num); return 1; }
    /* minified: seriesName "Name #3, Other #1" */
    const char *sn = json_str(md, "seriesName", "");
    size_t nl = strlen(sname);
    for (const char *p = sn; nl && (p = strstr(p, sname)); p += nl)
        if ((p == sn || (p - sn >= 2 && p[-2] == ',')) &&!strncmp(p + nl, " #", 2)) {
            size_t k = strcspn(p + nl + 2, ",");
            snprintf(dst, n, "%.*s", (int)k, p + nl + 2);
            return 1;
        }
    dst[0] = 0;
    return 0;
}

/* books of a series in reading order */
int abs_series_books(const char *lib, const char *sid, const char *sname, book **out, char *err, size_t errlen)
{
    char path[600], f[300];
    filter_param("series", sid, f, sizeof f);
    snprintf(path, sizeof path, "/api/libraries/%s/items?limit=500&page=0&minified=1&sort=media.metadata.title&filter=%s", lib, f);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *res = json_get(j, "results");
    int cap = json_len(res) + 1, k = 0;
    seqbook *sb = calloc((size_t)cap, sizeof *sb);
    for (jnode *e = res ? res->child : NULL; e; e = e->next) {
        if (strcmp(json_str(e, "mediaType", "book"), "book")) continue;
        parse_item(e, &sb[k].b);
        sb[k].has = find_seq(e, sid, sname, sb[k].b.seq, sizeof sb[k].b.seq);
        sb[k].seq = sb[k].has ? strtod(sb[k].b.seq, NULL) : 0;
        k++;
    }
    json_free(j);
    qsort(sb, (size_t)k, sizeof *sb, cmp_seq);
    book *v = calloc((size_t)cap, sizeof *v);
    for (int i = 0; i < k; i++) v[i] = sb[i].b;
    free(sb);
    *out = v;
    return k;
}

static int cmp_author_books(const void *x, const void *y)
{
    const book *a = x, *b = y;
    /* series together (in order), then books without a series */
    if (!a->series[0] != !b->series[0]) return a->series[0] ? -1 : 1;
    int r = natcmp(a->series, b->series);
    return r ? r : natcmp(a->title, b->title);
}

int abs_author_books(const char *lib, const char *aid, book **out, char *err, size_t errlen)
{
    char path[600], f[300];
    filter_param("authors", aid, f, sizeof f);
    snprintf(path, sizeof path, "/api/libraries/%s/items?limit=500&page=0&minified=1&sort=media.metadata.title&filter=%s", lib, f);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *res = json_get(j, "results");
    book *v = calloc((size_t)json_len(res) + 1, sizeof *v);
    int k = parse_list(res, v, json_len(res));
    json_free(j);
    qsort(v, (size_t)k, sizeof *v, cmp_author_books);
    *out = v;
    return k;
}

static int cmp_name(const void *x, const void *y) { return natcmp(((const book *)x)->title, ((const book *)y)->title); }

int abs_authors(const char *lib, book **out, char *err, size_t errlen)
{
    char path[300];
    snprintf(path, sizeof path, "/api/libraries/%s/authors", lib);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *arr = j->t == J_ARR ? j : json_get(j, "authors");
    if (!arr) arr = json_get(j, "results");
    book *v = calloc((size_t)json_len(arr) + 1, sizeof *v);
    int k = 0;
    for (jnode *e = arr ? arr->child : NULL; e; e = e->next) {
        parse_author(e, &v[k]);
        if (v[k].count > 0 || !json_get(e, "numBooks")) k++;
    }
    json_free(j);
    qsort(v, (size_t)k, sizeof *v, cmp_name);
    *out = v;
    return k;
}

int abs_collections(const char *lib, book **out, char *err, size_t errlen)
{
    char path[300];
    snprintf(path, sizeof path, "/api/libraries/%s/collections?minified=1&limit=500&page=0", lib);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *arr = j->t == J_ARR ? j : json_get(j, "results");
    book *v = calloc((size_t)json_len(arr) + 1, sizeof *v);
    int k = 0;
    for (jnode *e = arr ? arr->child : NULL; e; e = e->next) parse_collection(e, &v[k++]);
    json_free(j);
    *out = v;
    return k;
}

int abs_collection_books(const char *cid, book **out, char *err, size_t errlen)
{
    char path[300];
    snprintf(path, sizeof path, "/api/collections/%s", cid);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *arr = json_get(j, "books");
    book *v = calloc((size_t)json_len(arr) + 1, sizeof *v);
    int k = parse_list(arr, v, json_len(arr));
    json_free(j);
    *out = v;
    return k;
}

/* the shelves of the library's home page in the web app */
int abs_personalized(const char *lib, abs_shelf *out, int max, char *err, size_t errlen)
{
    char path[300];
    snprintf(path, sizeof path, "/api/libraries/%s/personalized?limit=12", lib);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    jnode *arr = j->t == J_ARR ? j : json_get(j, "shelves");
    int k = 0;
    for (jnode *e = arr ? arr->child : NULL; e && k < max; e = e->next) {
        const char *type = json_str(e, "type", "");
        jnode *ents = json_get(e, "entities");
        int n = json_len(ents);
        if (!n) continue;
        int t = !strcmp(type, "book") ? BK_BOOK : !strcmp(type, "series") ? BK_SERIES : !strcmp(type, "authors") ? BK_AUTHOR : -1;
        if (t < 0) continue;
        abs_shelf *s = &out[k];
        memset(s, 0, sizeof *s);
        snprintf(s->id, sizeof s->id, "%s", json_str(e, "id", ""));
        snprintf(s->label, sizeof s->label, "%s", json_str(e, "label", "Shelf"));
        s->items = calloc((size_t)n, sizeof *s->items);
        if (t == BK_BOOK) s->n = parse_list(ents, s->items, n);
        else
            for (jnode *x = ents->child; x; x = x->next) {
                if (t == BK_SERIES) parse_series(x, &s->items[s->n]);
                else parse_author(x, &s->items[s->n]);
                s->n++;
            }
        if (s->n) k++;
        else free(s->items);
    }
    json_free(j);
    return k;
}

int abs_in_progress(book *out, int max, char *err, size_t errlen)
{
    jnode *j = get_json("/api/me/items-in-progress?limit=25", err, errlen);
    if (!j) return -1;
    int k = parse_list(json_get(j, "libraryItems"), out, max);
    json_free(j);
    return k;
}

int abs_item(const char *id, book_detail *d, char *err, size_t errlen)
{
    char path[200];
    snprintf(path, sizeof path, "/api/items/%s?expanded=1&include=progress", id);
    jnode *j = get_json(path, err, errlen);
    if (!j) return -1;
    memset(d, 0, sizeof *d);
    parse_item(j, &d->b);
    jnode *media = json_get(j, "media");
    jnode *md = json_get(media, "metadata");
    snprintf(d->desc, sizeof d->desc, "%s", json_str(md, "description", ""));
    snprintf(d->publisher, sizeof d->publisher, "%s", json_str(md, "publisher", ""));
    snprintf(d->year, sizeof d->year, "%s", json_str(md, "publishedYear", ""));
    join_names(json_get(md, "genres"), "name", d->genres, sizeof d->genres);
    snprintf(d->b.lib, sizeof d->b.lib, "%s", json_str(j, "libraryId", ""));
    snprintf(d->subtitle, sizeof d->subtitle, "%s", json_str(md, "subtitle", ""));
    jnode *lf = json_get(j, "libraryFiles"); /* caption files next to the audio */
    for (jnode *e = lf ? lf->child : NULL; e; e = e->next) {
        jnode *fm = json_get(e, "metadata");
        const char *fn = json_str(fm, "filename", "");
        if (!subs_is_sub(fn)) continue;
        d->subf = realloc(d->subf, sizeof *d->subf * (size_t)(d->nsubf + 1));
        bfile *f = &d->subf[d->nsubf++];
        memset(f, 0, sizeof *f);
        snprintf(f->ino, sizeof f->ino, "%s", json_str(e, "ino", ""));
        snprintf(f->name, sizeof f->name, "%s", fn);
        f->size = (long long)json_num(fm, "size", 0);
    }
    jnode *sr = json_get(md, "series");
    jnode *s0 = sr && sr->t == J_ARR ? json_at(sr, 0) : sr && sr->t == J_OBJ ? sr : NULL;
    if (s0 && json_str(s0, "id", NULL)) {
        snprintf(d->series_id, sizeof d->series_id, "%s", json_str(s0, "id", ""));
        snprintf(d->series_name, sizeof d->series_name, "%s", json_str(s0, "name", ""));
    }
    jnode *ch = json_get(media, "chapters");
    int nch = json_len(ch);
    if (nch) {
        d->ch = calloc((size_t)nch, sizeof *d->ch);
        for (jnode *e = ch->child; e; e = e->next) {
            chapter *c = &d->ch[d->nch++];
            c->start = json_num(e, "start", 0);
            c->end = json_num(e, "end", 0);
            snprintf(c->title, sizeof c->title, "%s", json_str(e, "title", ""));
        }
    }
    jnode *af = json_get(media, "audioFiles");
    int naf = json_len(af);
    if (naf) {
        d->files = calloc((size_t)naf, sizeof *d->files);
        /* already sorted by index on the server; skip excluded / broken files */
        double t = 0;
        for (jnode *e = af->child; e; e = e->next) {
            if (json_num(e, "exclude", 0) || json_num(e, "invalid", 0)) continue;
            bfile *f = &d->files[d->nfiles++];
            const char *ino = json_str(e, "ino", "");
            snprintf(f->ino, sizeof f->ino, "%s", ino);
            jnode *fm = json_get(e, "metadata");
            snprintf(f->name, sizeof f->name, "%s", json_str(fm, "filename", "track"));
            f->size = (long long)json_num(fm, "size", 0);
            f->dur = json_num(e, "duration", 0);
            f->start = t;
            t += f->dur;
        }
    }
    json_free(j);
    return 0;
}

char *abs_file_text(const char *id, const char *ino)
{
    char path[300];
    snprintf(path, sizeof path, "/api/items/%s/file/%s/download", id, ino);
    http_resp r;
    char *out = NULL;
    if (req("GET", path, NULL, &r, NULL, 0) == 0 && r.body) out = strdup(r.body);
    http_free(&r);
    return out;
}

/* -------------------------------------------------------------- sessions */

int abs_play(const char *id, ptrack **tr, int *n, double *cur, char *session, size_t slen, char *err, size_t errlen)
{
    char path[200], body[800];
    snprintf(path, sizeof path, "/api/items/%s/play", id);
    snprintf(body, sizeof body,
             "{\"deviceInfo\":{\"deviceId\":\"%s\",\"clientName\":\"RG35XX Audiobooks\",\"clientVersion\":\"1.0\","
             "\"manufacturer\":\"Anbernic\",\"model\":\"Handheld\"},\"forceDirectPlay\":true,\"forceTranscode\":false,"
             "\"supportedMimeTypes\":[\"audio/flac\",\"audio/mpeg\",\"audio/mp4\",\"audio/ogg\",\"audio/aac\",\"audio/x-m4b\","
             "\"audio/wav\",\"audio/x-ms-wma\",\"audio/opus\"],\"mediaPlayer\":\"rg35xx-ffmpeg\"}",
             device_id);
    http_resp r;
    if (req("POST", path, body, &r, err, errlen)) { http_free(&r); return -1; }
    jnode *j = json_parse(r.body, NULL);
    http_free(&r);
    jnode *at = json_get(j, "audioTracks");
    int k = json_len(at);
    if (!j || k == 0) {
        snprintf(err, errlen, "The server sent no audio for this book");
        json_free(j);
        return -1;
    }
    *tr = calloc((size_t)k, sizeof **tr);
    *n = 0;
    for (jnode *e = at->child; e; e = e->next) {
        ptrack *t = &(*tr)[(*n)++];
        abs_url(json_str(e, "contentUrl", ""), t->src, sizeof t->src);
        t->start = json_num(e, "startOffset", 0);
        t->dur = json_num(e, "duration", 0);
    }
    *cur = json_num(j, "currentTime", 0);
    snprintf(session, slen, "%s", json_str(j, "id", ""));
    json_free(j);
    return 0;
}

static int session_post(const char *session, const char *what, double cur, double listened, double dur)
{
    if (!session || !session[0]) return -1;
    char path[200], body[200];
    snprintf(path, sizeof path, "/api/session/%s/%s", session, what);
    snprintf(body, sizeof body, "{\"currentTime\":%.2f,\"timeListened\":%.1f,\"duration\":%.2f}", cur, listened, dur);
    http_resp r;
    int rc = req("POST", path, body, &r, NULL, 0);
    http_free(&r);
    return rc;
}

int abs_sync(const char *session, double cur, double listened, double dur)
{
    return session_post(session, "sync", cur, listened, dur);
}

int abs_close_session(const char *session, double cur, double listened, double dur)
{
    return session_post(session, "close", cur, listened, dur);
}
