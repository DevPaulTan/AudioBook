#define _GNU_SOURCE
#include "local.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "json.h"
#include "net.h"
#include "subs.h"

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static char app[512], dl_root[512], prog_path[600], cache_dir[600];
static char roots[6][512];
static int nroots;

typedef struct {
    char key[512];
    double cur, dur;
    int fin, synced;
    long long ts;
} lprog;
static lprog *lp;
static int nlp;

static int is_dir(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static void mkdirs(const char *p)
{
    char t[512];
    snprintf(t, sizeof t, "%s", p);
    for (char *s = t + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(t, 0755); *s = '/'; }
    mkdir(t, 0755);
}

static void load_progress(void)
{
    FILE *f = fopen(prog_path, "r");
    char line[800];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *tab[6] = { line };
        int k = 1;
        for (char *p = line; *p && k < 6; p++)
            if (*p == '\t') { *p = 0; tab[k++] = p + 1; }
        if (k < 6) continue;
        lp = realloc(lp, sizeof *lp * (size_t)(nlp + 1));
        lprog *e = &lp[nlp++];
        snprintf(e->key, sizeof e->key, "%s", tab[0]);
        e->cur = atof(tab[1]);
        e->dur = atof(tab[2]);
        e->fin = atoi(tab[3]);
        e->ts = atoll(tab[4]);
        e->synced = atoi(tab[5]);
    }
    if (f) fclose(f);
}

static void save_progress(void) /* m held */
{
    char tmp[620];
    snprintf(tmp, sizeof tmp, "%s.tmp", prog_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < nlp; i++)
        fprintf(f, "%s\t%.2f\t%.2f\t%d\t%lld\t%d\n", lp[i].key, lp[i].cur, lp[i].dur, lp[i].fin, lp[i].ts, lp[i].synced);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, prog_path);
}

static void add_root(const char *p)
{
    char rp[PATH_MAX];
    if (!is_dir(p) || !realpath(p, rp) || nroots >= 6) return;
    for (int i = 0; i < nroots; i++) if (!strcmp(roots[i], rp)) return;
    snprintf(roots[nroots++], sizeof roots[0], "%s", rp);
}

void local_init(const char *app_dir, const char *setting)
{
    snprintf(app, sizeof app, "%s", app_dir);
    snprintf(prog_path, sizeof prog_path, "%s/progress.txt", app_dir);
    snprintf(cache_dir, sizeof cache_dir, "%s/cache", app_dir);
    mkdir(cache_dir, 0755);
    /* download folder: setting, else the SD card (stock firmware TF2, then TF1), else the app folder */
    if (setting && setting[0]) snprintf(dl_root, sizeof dl_root, "%s", setting);
    else if (is_dir("/mnt/sdcard/Roms")) snprintf(dl_root, sizeof dl_root, "/mnt/sdcard/Audiobooks");
    else if (is_dir("/mnt/mmc/Roms")) snprintf(dl_root, sizeof dl_root, "/mnt/mmc/Audiobooks");
    else snprintf(dl_root, sizeof dl_root, "%s/books", app_dir); /* not "Audiobooks": FAT is case-insensitive and the binary is "audiobooks" */
    mkdirs(dl_root);
    add_root(dl_root);
    add_root("/mnt/sdcard/Audiobooks");
    add_root("/mnt/mmc/Audiobooks");
    add_root("/mnt/sdcard/Books/Audiobooks");
    char own[600];
    snprintf(own, sizeof own, "%s/books", app_dir);
    add_root(own);
    load_progress();
    for (int i = 0; i < nroots; i++) fprintf(stderr, "[local] library folder %s\n", roots[i]);
}

const char *local_dl_root(void) { return dl_root; }

int local_roots(char out[][512], int max)
{
    int k = 0;
    for (; k < nroots && k < max; k++) snprintf(out[k], 512, "%s", roots[k]);
    return k;
}

/* ------------------------------------------------------------ progress */

void local_set_progress(const char *key, double cur, double dur, int fin, int synced)
{
    if (!key || !key[0]) return;
    pthread_mutex_lock(&m);
    int i;
    for (i = 0; i < nlp; i++) if (!strcmp(lp[i].key, key)) break;
    if (i == nlp) {
        lp = realloc(lp, sizeof *lp * (size_t)(nlp + 1));
        memset(&lp[i], 0, sizeof lp[i]);
        snprintf(lp[i].key, sizeof lp[i].key, "%s", key);
        nlp++;
    }
    lp[i].cur = cur;
    if (dur > 0) lp[i].dur = dur;
    lp[i].fin = fin;
    lp[i].synced = synced;
    lp[i].ts = (long long)time(NULL) * 1000;
    save_progress();
    pthread_mutex_unlock(&m);
}

int local_get_progress(const char *key, double *cur, double *dur, int *fin, long long *ts, int *synced)
{
    pthread_mutex_lock(&m);
    for (int i = 0; i < nlp; i++)
        if (!strcmp(lp[i].key, key)) {
            if (cur) *cur = lp[i].cur;
            if (dur) *dur = lp[i].dur;
            if (fin) *fin = lp[i].fin;
            if (ts) *ts = lp[i].ts;
            if (synced) *synced = lp[i].synced;
            pthread_mutex_unlock(&m);
            return 0;
        }
    pthread_mutex_unlock(&m);
    return -1;
}

int local_unsynced(char ids[][64], int max)
{
    int k = 0;
    pthread_mutex_lock(&m);
    for (int i = 0; i < nlp && k < max; i++)
        if (!lp[i].synced && lp[i].key[0] != '/') snprintf(ids[k++], 64, "%s", lp[i].key);
    pthread_mutex_unlock(&m);
    return k;
}

void local_apply_progress(book *b)
{
    double cur, dur;
    int fin;
    long long ts;
    const char *key = b->id[0] ? b->id : b->path;
    if (local_get_progress(key, &cur, &dur, &fin, &ts, NULL)) return;
    if (b->id[0] && b->last_update > ts) return; /* the server knows something newer */
    b->cur = cur;
    if (dur > 0 && b->dur <= 0) b->dur = dur;
    b->finished = fin;
    b->progress = b->dur > 0 ? cur / b->dur : 0;
    b->last_update = ts;
}

int local_recent(book *all, int n, book *out, int max)
{
    int k = 0;
    int *used = calloc((size_t)(n ? n : 1), sizeof *used);
    while (k < max) {
        int best = -1;
        for (int i = 0; i < n; i++)
            if (!used[i] && all[i].cur > 0 && !all[i].finished && all[i].last_update > 0 &&
                (best < 0 || all[i].last_update > all[best].last_update)) best = i;
        if (best < 0) break;
        used[best] = 1;
        out[k++] = all[best];
    }
    free(used);
    return k;
}

/* ---------------------------------------------------------------- scan */

static int name_cmp(const void *a, const void *b)
{
    return strverscmp(*(char *const *)a, *(char *const *)b);
}

/* sorted audio file names in dir (malloc'd) */
static int list_audio(const char *dir, char ***out)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    char **v = NULL;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !media_is_audio(e->d_name)) continue;
        v = realloc(v, sizeof *v * (size_t)(n + 1));
        v[n++] = strdup(e->d_name);
    }
    closedir(d);
    if (n) qsort(v, (size_t)n, sizeof *v, name_cmp);
    *out = v;
    return n;
}

static void free_list(char **v, int n)
{
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
}

static char *read_file(const char *p)
{
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 8 * 1024 * 1024) { fclose(f); return NULL; }
    char *b = malloc((size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    else b[n] = 0;
    fclose(f);
    return b;
}

static void find_cover(const char *dir, char *dst, size_t n)
{
    static const char *names[] = { "cover.jpg", "cover.jpeg", "cover.png", "folder.jpg", "folder.png", "Cover.jpg", "Folder.jpg", NULL };
    char p[1024];
    for (int i = 0; names[i]; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (access(p, R_OK) == 0) { snprintf(dst, n, "file:%s", p); return; }
    }
    /* embedded cover found by an earlier probe */
    unsigned h = 5381;
    for (const char *s = dir; *s; s++) h = h * 33 + (unsigned char)*s;
    snprintf(p, sizeof p, "%s/%08x.img", cache_dir, h);
    if (access(p, R_OK) == 0) snprintf(dst, n, "file:%s", p);
}

static void embedded_cover_path(const char *dir, char *dst, size_t n)
{
    unsigned h = 5381;
    for (const char *s = dir; *s; s++) h = h * 33 + (unsigned char)*s;
    snprintf(dst, n, "%s/%08x.img", cache_dir, h);
}

static void base_name(const char *p, char *dst, size_t n)
{
    const char *s = strrchr(p, '/');
    snprintf(dst, n, "%s", s ? s + 1 : p);
}

static void strip_ext(char *s)
{
    char *d = strrchr(s, '.');
    if (d && d != s) *d = 0;
}

static void book_from_json(const char *dir, jnode *j, book *b)
{
    snprintf(b->id, sizeof b->id, "%s", json_str(j, "id", ""));
    snprintf(b->title, sizeof b->title, "%s", json_str(j, "title", b->title));
    snprintf(b->author, sizeof b->author, "%s", json_str(j, "author", ""));
    snprintf(b->narrator, sizeof b->narrator, "%s", json_str(j, "narrator", ""));
    snprintf(b->series, sizeof b->series, "%s", json_str(j, "series", ""));
    b->dur = json_num(j, "duration", 0);
    (void)dir;
}

static int add_book(book **v, int *n, int *cap, const book *b)
{
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *v = realloc(*v, sizeof **v * (size_t)*cap); }
    (*v)[(*n)++] = *b;
    return 0;
}

static void scan_dir(const char *dir, const char *parent_name, int depth, book **v, int *n, int *cap)
{
    char **files = NULL;
    int nf = list_audio(dir, &files);
    char bj[1024];
    snprintf(bj, sizeof bj, "%s/book.json", dir);
    int has_json = access(bj, R_OK) == 0;
    if ((nf > 0 || has_json) && depth > 0) { /* this folder is a book */
        book b;
        memset(&b, 0, sizeof b);
        snprintf(b.path, sizeof b.path, "%s", dir);
        base_name(dir, b.title, sizeof b.title);
        if (depth >= 2 && parent_name) snprintf(b.author, sizeof b.author, "%s", parent_name);
        if (has_json) {
            char *txt = read_file(bj);
            jnode *j = txt ? json_parse(txt, NULL) : NULL;
            if (j) book_from_json(dir, j, &b);
            json_free(j);
            free(txt);
        }
        find_cover(dir, b.cover, sizeof b.cover);
        local_apply_progress(&b);
        add_book(v, n, cap, &b);
        free_list(files, nf);
        return;
    }
    if (depth == 0) /* single audio files directly in a library folder = books */
        for (int i = 0; i < nf; i++) {
            book b;
            memset(&b, 0, sizeof b);
            snprintf(b.path, sizeof b.path, "%s/%s", dir, files[i]);
            snprintf(b.title, sizeof b.title, "%s", files[i]);
            strip_ext(b.title);
            find_cover(b.path, b.cover, sizeof b.cover);
            local_apply_progress(&b);
            add_book(v, n, cap, &b);
        }
    free_list(files, nf);
    if (depth >= 3) return;
    DIR *d = opendir(dir);
    if (!d) return;
    char **subs = NULL;
    int ns = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (!is_dir(p)) continue;
        subs = realloc(subs, sizeof *subs * (size_t)(ns + 1));
        subs[ns++] = strdup(e->d_name);
    }
    closedir(d);
    if (ns) qsort(subs, (size_t)ns, sizeof *subs, name_cmp);
    char me[256];
    base_name(dir, me, sizeof me);
    for (int i = 0; i < ns; i++) {
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, subs[i]);
        scan_dir(p, depth >= 1 ? me : NULL, depth + 1, v, n, cap);
    }
    free_list(subs, ns);
}

int local_scan(book **out)
{
    book *v = NULL;
    int n = 0, cap = 0;
    for (int i = 0; i < nroots; i++) scan_dir(roots[i], NULL, 0, &v, &n, &cap);
    *out = v;
    return n;
}

int local_find_download(const char *abs_id, char *path, size_t pn)
{
    if (!abs_id || !abs_id[0]) return -1;
    book *v;
    int n = local_scan(&v), rc = -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(v[i].id, abs_id)) { snprintf(path, pn, "%s", v[i].path); rc = 0; break; }
    free(v);
    return rc;
}

/* ---------------------------------------------------------------- detail */

static int detail_from_json(const char *dir, jnode *j, book_detail *d, ptrack **tr, int *n)
{
    book_from_json(dir, j, &d->b);
    snprintf(d->desc, sizeof d->desc, "%s", json_str(j, "description", ""));
    jnode *ch = json_get(j, "chapters"), *fl = json_get(j, "files");
    int nc = json_len(ch), nf = json_len(fl);
    if (nf == 0) return -1;
    if (nc) {
        d->ch = calloc((size_t)nc, sizeof *d->ch);
        for (jnode *e = ch->child; e; e = e->next) {
            chapter *c = &d->ch[d->nch++];
            c->start = json_num(e, "start", 0);
            c->end = json_num(e, "end", 0);
            snprintf(c->title, sizeof c->title, "%s", json_str(e, "title", ""));
        }
    }
    *tr = calloc((size_t)nf, sizeof **tr);
    d->files = calloc((size_t)nf, sizeof *d->files);
    *n = 0;
    for (jnode *e = fl->child; e; e = e->next) {
        ptrack *t = &(*tr)[*n];
        bfile *f = &d->files[*n];
        snprintf(t->src, sizeof t->src, "%s/%s", dir, json_str(e, "name", ""));
        t->start = f->start = json_num(e, "start", 0);
        t->dur = f->dur = json_num(e, "dur", 0);
        snprintf(f->name, sizeof f->name, "%s", json_str(e, "name", ""));
        (*n)++;
        d->nfiles++;
    }
    return 0;
}

/* .srt/.vtt/.lrc files of the book (full paths). A single-file book in a
 * shared folder only takes the ones named like its file. */
static void scan_subs(const char *dir, book_detail *d, int only_matching)
{
    DIR *dp = opendir(dir);
    struct dirent *e;
    while (dp && (e = readdir(dp))) {
        if (e->d_name[0] == '.' || !subs_is_sub(e->d_name)) continue;
        if (only_matching && subs_match(e->d_name, d->files, d->nfiles) < 0) continue;
        d->subf = realloc(d->subf, sizeof *d->subf * (size_t)(d->nsubf + 1));
        bfile *f = &d->subf[d->nsubf++];
        memset(f, 0, sizeof *f);
        snprintf(f->name, sizeof f->name, "%s/%s", dir, e->d_name);
    }
    if (dp) closedir(dp);
}

int local_detail(const char *path, book_detail *d, ptrack **tr, int *n, char *err, size_t errlen)
{
    memset(d, 0, sizeof *d);
    *tr = NULL;
    *n = 0;
    snprintf(d->b.path, sizeof d->b.path, "%s", path);
    char bj[1024];
    snprintf(bj, sizeof bj, "%s/book.json", path);
    char *txt = is_dir(path) ? read_file(bj) : NULL;
    if (txt) {
        jnode *j = json_parse(txt, NULL);
        free(txt);
        int rc = j ? detail_from_json(path, j, d, tr, n) : -1;
        json_free(j);
        if (rc == 0) {
            find_cover(path, d->b.cover, sizeof d->b.cover);
            scan_subs(path, d, 0);
            local_apply_progress(&d->b);
            return 0;
        }
        detail_free(d);
        snprintf(d->b.path, sizeof d->b.path, "%s", path);
    }
    /* plain files: probe them */
    char **files = NULL;
    int nf;
    char dir[512];
    if (is_dir(path)) {
        snprintf(dir, sizeof dir, "%s", path);
        nf = list_audio(dir, &files);
        base_name(path, d->b.title, sizeof d->b.title);
    } else {
        snprintf(dir, sizeof dir, "%s", path);
        char *sl = strrchr(dir, '/');
        if (sl) *sl = 0;
        files = malloc(sizeof *files);
        char bn[256];
        base_name(path, bn, sizeof bn);
        files[0] = strdup(bn);
        nf = 1;
        snprintf(d->b.title, sizeof d->b.title, "%s", bn);
        strip_ext(d->b.title);
    }
    if (nf == 0) { snprintf(err, errlen, "No audio files in this folder"); free(files); return -1; }
    *tr = calloc((size_t)nf, sizeof **tr);
    d->files = calloc((size_t)nf, sizeof *d->files);
    d->ch = calloc((size_t)nf, sizeof *d->ch);
    char cover_tmp[700];
    embedded_cover_path(path, cover_tmp, sizeof cover_tmp);
    int have_cover = 0;
    find_cover(path, d->b.cover, sizeof d->b.cover);
    if (d->b.cover[0]) have_cover = 1;
    double t = 0;
    for (int i = 0; i < nf; i++) {
        ptrack *tk = &(*tr)[*n];
        snprintf(tk->src, sizeof tk->src, "%s/%s", dir, files[i]);
        media_info mi;
        if (media_probe(tk->src, &mi, have_cover ? NULL : cover_tmp)) {
            fprintf(stderr, "[local] cannot read %s\n", tk->src);
            continue;
        }
        if (!have_cover && access(cover_tmp, R_OK) == 0) {
            snprintf(d->b.cover, sizeof d->b.cover, "file:%s", cover_tmp);
            have_cover = 1;
        }
        if (i == 0) {
            if (mi.artist[0]) snprintf(d->b.author, sizeof d->b.author, "%s", mi.artist);
            if (mi.narrator[0]) snprintf(d->b.narrator, sizeof d->b.narrator, "%s", mi.narrator);
            const char *tt = nf > 1 ? mi.album : (mi.album[0] ? mi.album : mi.title);
            if (tt[0]) snprintf(d->b.title, sizeof d->b.title, "%s", tt);
        }
        tk->start = t;
        tk->dur = mi.dur;
        bfile *f = &d->files[*n];
        f->start = t;
        f->dur = mi.dur;
        snprintf(f->name, sizeof f->name, "%s", files[i]);
        if (nf == 1 && mi.nch > 0) { /* chapters inside one file (m4b) */
            free(d->ch);
            d->ch = mi.ch;
            d->nch = mi.nch;
            mi.ch = NULL;
        } else if (nf > 1) {
            chapter *c = &d->ch[d->nch++];
            c->start = t;
            c->end = t + mi.dur;
            if (mi.title[0]) snprintf(c->title, sizeof c->title, "%s", mi.title);
            else { snprintf(c->title, sizeof c->title, "%s", files[i]); strip_ext(c->title); }
        }
        media_free(&mi);
        t += tk->dur;
        (*n)++;
        d->nfiles++;
    }
    free_list(files, nf);
    d->b.dur = t;
    if (*n == 0) { snprintf(err, errlen, "Could not read the audio files"); return -1; }
    scan_subs(dir, d, !is_dir(path));
    local_apply_progress(&d->b);
    return 0;
}

/* ------------------------------------------------------------- downloads */

int local_write_bookjson(const char *dir, const book_detail *d, const char *server)
{
    char p[1024], tmp[1100];
    snprintf(p, sizeof p, "%s/book.json", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    char q[6200];
    fprintf(f, "{\"id\":%s", json_quote(q, sizeof q, d->b.id));
    fprintf(f, ",\"server\":%s", json_quote(q, sizeof q, server));
    fprintf(f, ",\"title\":%s", json_quote(q, sizeof q, d->b.title));
    fprintf(f, ",\"author\":%s", json_quote(q, sizeof q, d->b.author));
    fprintf(f, ",\"narrator\":%s", json_quote(q, sizeof q, d->b.narrator));
    fprintf(f, ",\"series\":%s", json_quote(q, sizeof q, d->b.series));
    fprintf(f, ",\"duration\":%.3f", d->b.dur);
    fprintf(f, ",\"description\":%s", json_quote(q, sizeof q, d->desc));
    fprintf(f, ",\n\"chapters\":[");
    for (int i = 0; i < d->nch; i++)
        fprintf(f, "%s{\"start\":%.3f,\"end\":%.3f,\"title\":%s}", i ? ",\n" : "", d->ch[i].start, d->ch[i].end,
                json_quote(q, sizeof q, d->ch[i].title));
    fprintf(f, "],\n\"files\":[");
    for (int i = 0; i < d->nfiles; i++)
        fprintf(f, "%s{\"name\":%s,\"start\":%.3f,\"dur\":%.3f}", i ? ",\n" : "", json_quote(q, sizeof q, d->files[i].name),
                d->files[i].start, d->files[i].dur);
    fprintf(f, "]}\n");
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return rename(tmp, p);
}

static int rm_rf(const char *p)
{
    struct stat st;
    if (lstat(p, &st)) return -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(p);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char c[1024];
            snprintf(c, sizeof c, "%s/%s", p, e->d_name);
            rm_rf(c);
        }
        if (d) closedir(d);
        return rmdir(p);
    }
    return unlink(p);
}

int local_delete(const char *path)
{
    /* only inside a library folder, never a library folder itself */
    for (int i = 0; i < nroots; i++) {
        size_t l = strlen(roots[i]);
        if (!strncmp(path, roots[i], l) && path[l] == '/' && path[l + 1]) {
            int rc = rm_rf(path);
            sync();
            return rc;
        }
    }
    return -1;
}
