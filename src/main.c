/* Audiobooks for Anbernic handhelds: Audiobookshelf client + local audiobook player.
 * 640x480 software UI (ui.c), SDL2 for video/input/audio, FFmpeg + Sonic for playback. */
#define _GNU_SOURCE
#include <SDL.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "abs.h"
#include "book.h"
#include "dl.h"
#include "img.h"
#include "local.h"
#include "player.h"
#include "subs.h"
#include "ui.h"

#define VERSION "1.0"

static char app_dir[512];
static pthread_mutex_t ui_m = PTHREAD_MUTEX_INITIALIZER;
#define LOCK() pthread_mutex_lock(&ui_m)
#define UNLOCK() pthread_mutex_unlock(&ui_m)

/* ================================================================ settings */

static int set_skip_back = 15, set_skip_fwd = 30, set_rewind = 3, set_scroff = 0, set_volume = 100;
static double set_speed = 1.0;
static int set_sort = 0, set_ssort = 0, set_asort = 0, set_libtab = 0;
static int set_submode = 0; /* subtitles: 0 off, 1 beside the cover, 2 full screen */
static char set_dl_root[512];

static const int skip_opts[] = { 5, 10, 15, 30, 45, 60 };
static const int rewind_opts[] = { 0, 2, 3, 5, 10, 15 };
static const int screen_opts[] = { 0, 30, 60, 120, 300 };

static void settings_save(void)
{
    char p[600], tmp[620];
    snprintf(p, sizeof p, "%s/settings.cfg", app_dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "skip_back=%d\nskip_fwd=%d\nrewind=%d\nscreen_off=%d\nvolume=%d\nspeed=%.2f\nsort=%d\nseries_sort=%d\n"
               "author_sort=%d\nlib_tab=%d\nsubtitles=%d\ntheme=%d\ndl_root=%s\n",
            set_skip_back, set_skip_fwd, set_rewind, set_scroff, set_volume, set_speed, set_sort, set_ssort, set_asort,
            set_libtab, set_submode, ui_pixel ? 1 : 0, set_dl_root);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, p);
}

static void settings_load(void)
{
    char p[600], line[700];
    snprintf(p, sizeof p, "%s/settings.cfg", app_dir);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(line, "skip_back")) set_skip_back = atoi(eq);
        else if (!strcmp(line, "skip_fwd")) set_skip_fwd = atoi(eq);
        else if (!strcmp(line, "rewind")) set_rewind = atoi(eq);
        else if (!strcmp(line, "screen_off")) set_scroff = atoi(eq);
        else if (!strcmp(line, "volume")) set_volume = atoi(eq);
        else if (!strcmp(line, "speed")) set_speed = atof(eq);
        else if (!strcmp(line, "sort")) set_sort = atoi(eq);
        else if (!strcmp(line, "series_sort")) set_ssort = atoi(eq);
        else if (!strcmp(line, "author_sort")) set_asort = atoi(eq);
        else if (!strcmp(line, "lib_tab")) set_libtab = atoi(eq);
        else if (!strcmp(line, "subtitles")) set_submode = atoi(eq);
        else if (!strcmp(line, "theme")) ui_pixel = atoi(eq) == 1;
        else if (!strcmp(line, "dl_root")) snprintf(set_dl_root, sizeof set_dl_root, "%s", eq);
    }
    if (f) fclose(f);
    if (set_speed < 0.5 || set_speed > 3.0) set_speed = 1.0;
    if (set_volume < 0 || set_volume > 150) set_volume = 100;
    if (set_sort < 0 || set_sort > 3) set_sort = 0;
    if (set_ssort < 0 || set_ssort > 2) set_ssort = 0;
    if (set_asort < 0 || set_asort > 1) set_asort = 0;
    if (set_libtab < 0 || set_libtab > 4) set_libtab = 0;
    if (set_submode < 0 || set_submode > 2) set_submode = 0;
}

/* ================================================================ controls */

enum { A_LEFT, A_RIGHT, A_UP, A_DOWN, A_A, A_B, A_X, A_Y, A_L1, A_R1, A_L2, A_R2, A_SELECT, A_START, A_MENU,
       A_VOLUP, A_VOLDN, A_COUNT };
static int btn_map[A_COUNT] = {
    [A_LEFT] = -1, [A_RIGHT] = -1, [A_UP] = -1, [A_DOWN] = -1,
    [A_A] = 0, [A_B] = 1, [A_X] = 3, [A_Y] = 2, [A_L1] = 4, [A_R1] = 5, [A_L2] = 9, [A_R2] = 10,
    [A_SELECT] = 6, [A_START] = 7, [A_MENU] = 8, [A_VOLUP] = 14, [A_VOLDN] = 13,
};
static const char *btn_names[A_COUNT] = { "left", "right", "up", "down", "a", "b", "x", "y", "l1", "r1", "l2", "r2",
                                          "select", "start", "menu", "volup", "voldn" };
static const char *btn_label[A_COUNT] = { "LEFT", "RIGHT", "UP", "DOWN", "A", "B", "X", "Y", "L1", "R1", "L2", "R2",
                                          "SELECT", "START", "MENU", "VOL+", "VOL-" };
#define BIT(a) (1u << (a))
#define RESET_MASK (BIT(A_RIGHT) | BIT(A_B) | BIT(A_A)) /* held together: all controls back to default */

/* functions the user can put on other buttons / combos (up to 3 buttons) */
enum { F_PLAY, F_SKIPB, F_SKIPF, F_BACK60, F_FWD60, F_PREVCH, F_NEXTCH, F_VOLUP, F_VOLDN, F_SPEED, F_SLEEP, F_CHAPTERS,
       F_TOGGLE, F_MENU, F_SUBS, F_SCREEN, F_LOCKBTN, F_EXIT, F_COUNT };
#define F_FIRST_GLOBAL F_TOGGLE /* from here on: work on every screen */
static const struct { const char *key, *label; unsigned def; } fdefs[F_COUNT] = {
    { "play_pause", "Play / pause", BIT(A_A) },
    { "skip_back", "Skip back", BIT(A_L1) },
    { "skip_forward", "Skip forward", BIT(A_R1) },
    { "back_minute", "Back 1 minute", BIT(A_L2) },
    { "forward_minute", "Forward 1 minute", BIT(A_R2) },
    { "prev_chapter", "Previous chapter", BIT(A_LEFT) },
    { "next_chapter", "Next chapter", BIT(A_RIGHT) },
    { "volume_up", "Volume up", BIT(A_UP) },
    { "volume_down", "Volume down", BIT(A_DOWN) },
    { "speed", "Playback speed", BIT(A_X) },
    { "sleep", "Sleep timer", BIT(A_Y) },
    { "chapters", "Chapter list", BIT(A_START) },
    { "home_player", "Home <-> Now playing", BIT(A_SELECT) },
    { "menu", "Menu", BIT(A_MENU) },
    { "subtitles", "Subtitles", BIT(A_SELECT) | BIT(A_X) },
    { "screen_off", "Screen off / on", BIT(A_SELECT) | BIT(A_B) },
    { "lock", "Lock / unlock buttons", BIT(A_SELECT) | BIT(A_MENU) },
    { "exit", "Exit the app", BIT(A_SELECT) | BIT(A_START) },
};
static unsigned kbind[F_COUNT];

static int is_global(int f) { return f >= F_FIRST_GLOBAL; }
static int popcnt(unsigned m) { return __builtin_popcount(m); }

static void mask_str(unsigned m, char *dst, size_t n) /* "SELECT + X" */
{
    static const int order[] = { A_SELECT, A_MENU, A_START, A_L1, A_R1, A_L2, A_R2, A_UP, A_DOWN, A_LEFT, A_RIGHT,
                                 A_Y, A_X, A_B, A_A };
    dst[0] = 0;
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
        if (m & BIT(order[i])) {
            size_t l = strlen(dst);
            snprintf(dst + l, n - l, "%s%s", l ? " + " : "", btn_label[order[i]]);
        }
    if (!dst[0]) snprintf(dst, n, "not set");
}

static const char *bind_str(int f)
{
    static char buf[6][64];
    static int k;
    char *b = buf[k++ % 6];
    mask_str(kbind[f], b, 64);
    return b;
}

static void controls_save(void)
{
    char p[600], tmp[620];
    snprintf(p, sizeof p, "%s/controls.cfg", app_dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# button combos (up to 3 buttons joined with +). RIGHT+B+A together resets all.\n");
    for (int i = 0; i < F_COUNT; i++) {
        char v[64] = "";
        for (int a = 0; a < A_COUNT; a++)
            if (kbind[i] & BIT(a)) { size_t l = strlen(v); snprintf(v + l, sizeof v - l, "%s%s", l ? "+" : "", btn_names[a]); }
        fprintf(f, "%s=%s\n", fdefs[i].key, v[0] ? v : "none");
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, p);
}

static void controls_defaults(void)
{
    for (int i = 0; i < F_COUNT; i++) kbind[i] = fdefs[i].def;
}

static void controls_load(void)
{
    controls_defaults();
    char p[600], line[200];
    snprintf(p, sizeof p, "%s/controls.cfg", app_dir);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq++ = 0;
        unsigned m = 0;
        for (char *tok = strtok(eq, "+ "); tok; tok = strtok(NULL, "+ "))
            for (int a = 0; a < A_VOLUP; a++)
                if (!strcasecmp(tok, btn_names[a])) m |= BIT(a);
        if (popcnt(m) > 3 || m == RESET_MASK) continue;
        for (int i = 0; i < F_COUNT; i++)
            if (!strcmp(line, fdefs[i].key)) kbind[i] = m;
    }
    if (f) fclose(f);
}

/* ================================================================ helpers */

static void fmt_hms(double s, char *dst, size_t n)
{
    if (s < 0) s = 0;
    long t = (long)s;
    if (t >= 3600) snprintf(dst, n, "%ld:%02ld:%02ld", t / 3600, t / 60 % 60, t % 60);
    else snprintf(dst, n, "%ld:%02ld", t / 60, t % 60);
}

static void fmt_len(double s, char *dst, size_t n) /* "6h 50m" */
{
    long t = (long)(s + 30) / 60;
    if (t >= 60) snprintf(dst, n, "%ldh %02ldm", t / 60, t % 60);
    else snprintf(dst, n, "%ldm", t < 1 ? 1 : t);
}

/* toasts have their own mutex: they are shown from code that already holds ui_m
 * (button handlers, playback upkeep) and from the job thread */
static char toast_msg[200];
static Uint32 toast_until;
static pthread_mutex_t toast_m = PTHREAD_MUTEX_INITIALIZER;
static void toast(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&toast_m);
    vsnprintf(toast_msg, sizeof toast_msg, fmt, ap);
    toast_until = SDL_GetTicks() + 2600;
    pthread_mutex_unlock(&toast_m);
    va_end(ap);
}

/* ================================================================ state */

enum { SC_HOME, SC_LIST, SC_BOOK, SC_PLAYER, SC_CHAPTERS, SC_SETTINGS, SC_LOGIN, SC_CONTROLS, SC_HELP };
static int screen = SC_HOME, prev_screen = SC_HOME;

/* home */
static abs_lib libs[16];
static int nlibs, home_loading, online;
static book cont[24];
static int ncont;
static book *locals;
static int nlocals;
static char home_err[200];
static int home_row, home_col; /* row 0 = continue listening carousel (if any) */

/* list */
/* L_LIB is a library page with tabs; the others are plain lists of books */
enum { L_LIB, L_LOCAL, L_SEARCH, L_SERIES, L_AUTHOR, L_COLL };
enum { T_HOME, T_BOOKS, T_SERIES, T_AUTHORS, T_COLLS, T_COUNT };
static const char *tab_names[T_COUNT] = { "Home", "Books", "Series", "Authors", "Collections" };
#define MAXSH 12
typedef struct {
    int kind, tab;
    char lib[64], title[128], query[128];
    char src[64], src_name[192]; /* series / author / collection shown */
    book *items;
    int n, total, page, loading, sel, top, done;
    abs_shelf sh[MAXSH];          /* library home shelves */
    int nsh, sh_row, sh_top, sh_col[MAXSH];
    char err[160];
    int gen;
} list_t;
static list_t L;
#define LSTACK 6
static list_t lstack[LSTACK]; /* lists to go back to */
static int nlstack, list_gen;

/* book detail */
static book_detail D;
static int d_loading, d_sel, d_gen;
static char d_err[200];
static book d_req; /* the book that was opened */
static int desc_open, desc_scroll;

/* now playing */
static book_detail NP;  /* chapters etc. of the playing book */
static int np_have, np_local, np_loading;
static char np_session[96], np_err[200];
static double np_listened, np_last_sync_pos;
static Uint32 np_last_sync, np_paused_at;
static int np_finished_sent;
static int ch_sel;
static unsigned np_gen;      /* changes with every book started */

/* subtitles of the playing book (SELECT+X: off -> beside the cover -> full screen) */
enum { SUB_NONE, SUB_LOADING, SUB_OK, SUB_FAILED };
static subs SUB;
static int sub_state;
static float sub_y;          /* smooth scrolling */

/* books known to have subtitles (for the "CC" mark in lists), by hash of id / path */
static unsigned sub_known[1024];
static int nsub_known;
static unsigned key_hash(const char *s)
{
    unsigned h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h ? h : 1;
}
static int sub_known_has(const book *b)
{
    const char *k = b->id[0] ? b->id : b->path;
    if (!k[0]) return 0;
    unsigned h = key_hash(k);
    for (int i = 0; i < nsub_known; i++) if (sub_known[i] == h) return 1;
    return 0;
}
static void sub_known_load(void)
{
    char p[600];
    snprintf(p, sizeof p, "%s/cache/subs_known.txt", app_dir);
    FILE *f = fopen(p, "r");
    unsigned h;
    while (f && nsub_known < 1024 && fscanf(f, "%x", &h) == 1) sub_known[nsub_known++] = h;
    if (f) fclose(f);
}
static void sub_known_add(const book *b) /* LOCK held */
{
    if (sub_known_has(b) || nsub_known >= 1024) return;
    const char *k = b->id[0] ? b->id : b->path;
    if (!k[0]) return;
    sub_known[nsub_known++] = key_hash(k);
    char p[600];
    snprintf(p, sizeof p, "%s/cache/subs_known.txt", app_dir);
    FILE *f = fopen(p, "a");
    if (f) { fprintf(f, "%08x\n", key_hash(k)); fclose(f); }
}

/* overlays */
static int menu_open, menu_sel;
static int speed_open, sleep_open, sleep_sel;
static double sleep_end_t; /* SDL seconds when the timer ends, 0 = off */
static int sleep_chapter;  /* pause at the end of the chapter */
static int sleep_ch_idx;

/* login */
static char lg_server[300], lg_user[128], lg_pass[128], lg_key[1024];
static int lg_sel, lg_busy, lg_use_key;
static char lg_msg[200];

/* settings */
static int st_sel, st_logout_confirm;

/* screen / buttons */
static int screen_off, locked, quit;
static Uint32 last_input;
static unsigned long disp_saved;

/* ================================================================ jobs */

enum { J_HOME, J_LIST, J_DETAIL, J_PLAY, J_LOGIN, J_SYNC, J_FINISH, J_PUSH, J_LOCAL, J_DELETE };
typedef struct {
    int type;
    book b;
    int gen, flag;
    double pos, dur, listened;
    char s1[1100], s2[300], s3[300];
} job;
#define MAXJ 32
static job jobs[MAXJ];
static int nj;
static pthread_mutex_t jm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jcv = PTHREAD_COND_INITIALIZER;

static void post(const job *j)
{
    pthread_mutex_lock(&jm);
    if (j->type == J_SYNC) /* only the newest sync matters */
        for (int i = 0; i < nj; i++)
            if (jobs[i].type == J_SYNC) { jobs[i] = *j; pthread_mutex_unlock(&jm); return; }
    if (nj < MAXJ) jobs[nj++] = *j;
    pthread_cond_signal(&jcv);
    pthread_mutex_unlock(&jm);
}

static void post_simple(int type)
{
    job j;
    memset(&j, 0, sizeof j);
    j.type = type;
    post(&j);
}

static void do_home(void)
{
    abs_lib lb[16];
    int nl = 0, nc = 0;
    book *cb = calloc(24, sizeof *cb);
    char err[200] = "";
    int on = 0;
    if (abs_logged_in()) {
        abs_refresh_progress();
        nl = abs_libraries(lb, 16, err, sizeof err);
        if (nl >= 0) {
            on = 1;
            nc = abs_in_progress(cb, 24, err, sizeof err);
            if (nc < 0) nc = 0;
        } else nl = 0;
    }
    book *lv;
    int ln = local_scan(&lv);
    /* local books in progress (not from the server, or offline) join "Continue listening" */
    book rec[12];
    int nr = local_recent(lv, ln, rec, 12);
    for (int i = 0; i < nr && nc < 24; i++) {
        int dup = 0;
        for (int k = 0; k < nc; k++) if (rec[i].id[0] && !strcmp(cb[k].id, rec[i].id)) dup = 1;
        if (!dup && (!on || !rec[i].id[0])) cb[nc++] = rec[i];
    }
    /* order by last listened */
    for (int i = 1; i < nc; i++)
        for (int k = i; k > 0 && cb[k].last_update > cb[k - 1].last_update; k--) { book t = cb[k]; cb[k] = cb[k - 1]; cb[k - 1] = t; }
    LOCK();
    nlibs = 0;
    for (int i = 0; i < nl; i++)
        if (!strcmp(lb[i].media_type, "book")) libs[nlibs++] = lb[i];
    memcpy(cont, cb, sizeof *cb * (size_t)nc);
    ncont = nc;
    free(locals);
    locals = lv;
    nlocals = ln;
    online = on;
    snprintf(home_err, sizeof home_err, "%s", abs_logged_in() && !on ? err : "");
    home_loading = 0;
    UNLOCK();
    free(cb);
}

static int cmp_title(const void *a, const void *b)
{
    return strcasecmp(((const book *)a)->title, ((const book *)b)->title);
}
static int cmp_author(const void *a, const void *b)
{
    int r = strcasecmp(((const book *)a)->author, ((const book *)b)->author);
    return r ? r : cmp_title(a, b);
}

static int cmp_count(const void *a, const void *b)
{
    int r = ((const book *)b)->count - ((const book *)a)->count;
    return r ? r : natcmp(((const book *)a)->title, ((const book *)b)->title);
}

static void shelves_free(abs_shelf *sh, int *n)
{
    for (int i = 0; i < *n; i++) free(sh[i].items);
    *n = 0;
}

/* marks books that are on the SD card, and where entries came from */
static void mark_items(book *v, int n, const book *lv, int ln, const char *lib)
{
    for (int i = 0; i < n; i++) {
        if (!v[i].lib[0]) snprintf(v[i].lib, sizeof v[i].lib, "%s", lib);
        if (v[i].kind != BK_BOOK || !v[i].id[0]) continue;
        for (int k = 0; k < ln; k++)
            if (!strcmp(v[i].id, lv[k].id)) { snprintf(v[i].path, sizeof v[i].path, "%s", lv[k].path); break; }
    }
}

static void do_list(const job *j)
{
    LOCK();
    if (j->gen != L.gen) { UNLOCK(); return; }
    int kind = L.kind, tab = L.tab, page = L.page;
    char lib[64], q[128], src[64], src_name[192];
    snprintf(lib, sizeof lib, "%s", L.lib);
    snprintf(q, sizeof q, "%s", L.query);
    snprintf(src, sizeof src, "%s", L.src);
    snprintf(src_name, sizeof src_name, "%s", L.src_name);
    abs_lib lb[16];
    int nl = 0;
    if (kind == L_SEARCH && !lib[0]) { nl = nlibs; memcpy(lb, libs, sizeof lb[0] * (size_t)nl); }
    UNLOCK();
    book *v = NULL;
    int n = 0, total = 0, paged = 0;
    abs_shelf sh[MAXSH];
    int nsh = 0;
    char err[160] = "";
    if (kind == L_LIB && tab == T_HOME) {
        nsh = abs_personalized(lib, sh, MAXSH, err, sizeof err);
        n = nsh < 0 ? -1 : 0;
        if (nsh < 0) nsh = 0;
    } else if (kind == L_LIB && tab == T_BOOKS) {
        v = calloc(50, sizeof *v);
        n = abs_items(lib, page, 50, set_sort, v, 50, &total, err, sizeof err);
        paged = 1;
    } else if (kind == L_LIB && tab == T_SERIES) {
        v = calloc(50, sizeof *v);
        n = abs_series(lib, page, 50, set_ssort, v, 50, &total, err, sizeof err);
        paged = 1;
    } else if (kind == L_LIB && tab == T_AUTHORS) {
        n = abs_authors(lib, &v, err, sizeof err);
        if (n > 0 && set_asort == 1) qsort(v, (size_t)n, sizeof *v, cmp_count);
    } else if (kind == L_LIB && tab == T_COLLS) {
        n = abs_collections(lib, &v, err, sizeof err);
    } else if (kind == L_SERIES) {
        n = abs_series_books(lib, src, src_name, &v, err, sizeof err);
    } else if (kind == L_AUTHOR) {
        n = abs_author_books(lib, src, &v, err, sizeof err);
    } else if (kind == L_COLL) {
        n = abs_collection_books(src, &v, err, sizeof err);
    } else if (kind == L_SEARCH && lib[0]) {
        n = abs_search(lib, q, &v, err, sizeof err);
        if (n > 0) for (int i = 0; i < n; i++) snprintf(v[i].lib, sizeof v[i].lib, "%s", lib);
    } else if (kind == L_SEARCH) { /* from home: every library */
        for (int i = 0; i < nl; i++) {
            book *r = NULL;
            int k = abs_search(lb[i].id, q, &r, err, sizeof err);
            if (k <= 0) { free(r); if (k < 0 && n == 0) n = -1; continue; }
            if (n < 0) n = 0;
            for (int x = 0; x < k; x++) snprintf(r[x].lib, sizeof r[x].lib, "%s", lb[i].id);
            v = realloc(v, sizeof *v * (size_t)(n + k));
            memcpy(v + n, r, sizeof *v * (size_t)k);
            n += k;
            free(r);
        }
        if (n > 0) err[0] = 0;
    } else {
        n = local_scan(&v);
        if (set_sort == 1) qsort(v, (size_t)n, sizeof *v, cmp_author);
        else qsort(v, (size_t)n, sizeof *v, cmp_title);
    }
    if (!paged) total = n;
    /* mark books that are on the SD card */
    book *lv = NULL;
    int ln = kind == L_LOCAL ? 0 : local_scan(&lv);
    if (n > 0) mark_items(v, n, lv, ln, lib);
    for (int i = 0; i < nsh; i++) mark_items(sh[i].items, sh[i].n, lv, ln, lib);
    free(lv);
    LOCK();
    if (j->gen == L.gen) {
        if (n < 0) snprintf(L.err, sizeof L.err, "%s", err);
        else {
            if (n > 0) {
                L.items = realloc(L.items, sizeof *v * (size_t)(L.n + n + 1));
                memcpy(L.items + L.n, v, sizeof *v * (size_t)n);
            }
            L.n += n;
            L.total = total;
            L.page++;
            if (!paged || n == 0 || L.n >= total) L.done = 1;
            shelves_free(L.sh, &L.nsh);
            memcpy(L.sh, sh, sizeof sh[0] * (size_t)nsh);
            L.nsh = nsh;
            nsh = 0;
        }
        L.loading = 0;
    }
    UNLOCK();
    shelves_free(sh, &nsh);
    free(v);
}

static void do_detail(const job *j)
{
    book_detail d;
    memset(&d, 0, sizeof d);
    char err[200] = "";
    int rc = -1;
    ptrack *tr = NULL;
    int n = 0;
    char path[512] = "";
    if (j->b.path[0]) snprintf(path, sizeof path, "%s", j->b.path);
    else if (j->b.id[0]) local_find_download(j->b.id, path, sizeof path);
    if (j->b.id[0] && abs_logged_in()) {
        rc = abs_item(j->b.id, &d, err, sizeof err);
        if (rc == 0) snprintf(d.b.path, sizeof d.b.path, "%s", path);
    }
    if (rc && path[0]) { /* offline or a local book */
        rc = local_detail(path, &d, &tr, &n, err, sizeof err);
        free(tr);
        if (rc == 0 && j->b.id[0]) snprintf(d.b.id, sizeof d.b.id, "%s", j->b.id);
    }
    if (rc == 0) local_apply_progress(&d.b);
    LOCK();
    if (j->gen == d_gen) {
        detail_free(&D);
        if (rc == 0) {
            D = d;
            if (D.nsubf) sub_known_add(&j->b);
        }
        else { memset(&D, 0, sizeof D); D.b = j->b; snprintf(d_err, sizeof d_err, "%s", err); detail_free(&d); }
        d_loading = 0;
    } else detail_free(&d);
    UNLOCK();
}

static void np_set_error(const char *msg)
{
    LOCK();
    snprintf(np_err, sizeof np_err, "%s", msg);
    np_loading = 0;
    UNLOCK();
}

/* starts a book: a downloaded copy plays from the SD card, else it streams */
static void do_play(const job *j)
{
    book_detail d;
    memset(&d, 0, sizeof d);
    ptrack *tr = NULL;
    int n = 0;
    char err[200] = "", session[96] = "", path[512] = "";
    double pos = 0;
    int local = 0;
    if (j->b.path[0]) snprintf(path, sizeof path, "%s", j->b.path);
    else if (j->b.id[0]) local_find_download(j->b.id, path, sizeof path);

    /* local progress (may be newer than the server's when listened offline) */
    double lcur = 0;
    long long lts = 0;
    int lfin = 0, lsynced = 1, have_local = 0;
    const char *key = j->b.id[0] ? j->b.id : path;
    if (key[0] && local_get_progress(key, &lcur, NULL, &lfin, &lts, &lsynced) == 0) have_local = 1;

    if (path[0]) {
        if (local_detail(path, &d, &tr, &n, err, sizeof err)) { np_set_error(err); return; }
        if (j->b.id[0]) snprintf(d.b.id, sizeof d.b.id, "%s", j->b.id);
        local = 1;
        pos = have_local ? lcur : 0;
        if (j->b.id[0] && abs_logged_in()) {
            double scur;
            long long sts;
            int sfin;
            if (abs_get_progress(j->b.id, &scur, &sts, &sfin) == 0 && (!have_local || sts > lts)) pos = scur;
            book_detail sd; /* server chapters are nicer than file names */
            if (d.nch == 0 && abs_item(j->b.id, &sd, err, sizeof err) == 0) {
                if (sd.nch) { free(d.ch); d.ch = sd.ch; d.nch = sd.nch; sd.ch = NULL; }
                detail_free(&sd);
            }
        }
    } else if (j->b.id[0]) {
        if (!abs_logged_in()) { np_set_error("Not connected to Audiobookshelf"); return; }
        if (abs_item(j->b.id, &d, err, sizeof err)) { np_set_error(err); return; }
        double scur = 0;
        if (abs_play(j->b.id, &tr, &n, &scur, session, sizeof session, err, sizeof err)) {
            detail_free(&d);
            np_set_error(err);
            return;
        }
        pos = scur;
        /* listened offline later than the server knows? */
        if (have_local && !lsynced && lts > d.b.last_update) pos = lcur;
    } else {
        np_set_error("Nothing to play");
        return;
    }
    if (j->flag) pos = 0;                     /* "start from the beginning" */
    else if (j->pos >= 0) pos = j->pos;       /* explicit position */
    double total = n ? tr[n - 1].start + tr[n - 1].dur : 0;
    if (d.b.finished || (total > 0 && pos >= total - 5)) pos = j->flag ? 0 : (pos >= total - 5 ? 0 : pos);
    char hd[2200] = "";
    if (!local) abs_headers(hd, sizeof hd);
    if (d.b.dur <= 0) d.b.dur = total;
    if (!d.b.cover[0]) snprintf(d.b.cover, sizeof d.b.cover, "%s", j->b.cover);
    player_open(tr, n, hd, pos, 0);
    free(tr);
    /* copies for loading the subtitles after the book started */
    int nsf = d.nsubf, nfl = d.nfiles;
    bfile *sf = nsf ? malloc(sizeof *sf * (size_t)nsf) : NULL, *fl = nsf && nfl ? malloc(sizeof *fl * (size_t)nfl) : NULL;
    if (sf) memcpy(sf, d.subf, sizeof *sf * (size_t)nsf);
    if (fl) memcpy(fl, d.files, sizeof *fl * (size_t)nfl);
    char sid[64];
    snprintf(sid, sizeof sid, "%s", d.b.id);
    LOCK();
    unsigned my_np = ++np_gen;
    subs_free(&SUB);
    sub_state = nsf ? SUB_LOADING : SUB_NONE;
    sub_y = 0;
    if (nsf) sub_known_add(&j->b);
    detail_free(&NP);
    NP = d;
    np_have = 1;
    np_local = local;
    np_loading = 0;
    np_err[0] = 0;
    snprintf(np_session, sizeof np_session, "%s", session);
    np_listened = 0;
    np_last_sync = SDL_GetTicks();
    np_last_sync_pos = pos;
    np_finished_sent = 0;
    UNLOCK();
    fprintf(stderr, "[play] %s (%s) at %.1f s, %d file(s)\n", d.b.title, local ? "SD card" : "stream", pos, n);
    if (!nsf) return;
    subs s;
    memset(&s, 0, sizeof s);
    for (int i = 0; i < nsf; i++) {
        int k = subs_match(sf[i].name, fl, nfl);
        if (k < 0 && nfl > 1 && nsf > 1) continue; /* cannot tell which file it belongs to */
        char *txt = NULL;
        if (local) {
            FILE *f = fopen(sf[i].name, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long len = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (len > 0 && len < 16L * 1024 * 1024 && (txt = malloc((size_t)len + 1))) {
                    size_t got = fread(txt, 1, (size_t)len, f);
                    txt[got] = 0;
                }
                fclose(f);
            }
        } else txt = abs_file_text(sid, sf[i].ino);
        int first = s.n;
        subs_parse(&s, txt, k >= 0 ? fl[k].start : 0);
        if (k >= 0 && nfl > 1 && fl[k].dur > 0) subs_clip(&s, first, fl[k].start + fl[k].dur);
        free(txt);
    }
    subs_finish(&s);
    free(sf);
    free(fl);
    fprintf(stderr, "[subs] %d line(s) from %d file(s)\n", s.n, nsf);
    LOCK();
    if (my_np == np_gen) {
        SUB = s;
        sub_state = s.n ? SUB_OK : SUB_FAILED;
    } else subs_free(&s);
    UNLOCK();
}

static void do_sync(const job *j)
{
    /* j->b.id: server id ("" = local only), s1: session, s2: local key */
    int ok = 0;
    if (j->b.id[0] && abs_logged_in()) {
        if (j->s1[0]) ok = abs_sync(j->s1, j->pos, j->listened, j->dur) == 0;
        else ok = abs_set_progress(j->b.id, j->pos, j->dur, 0) == 0;
    }
    if (j->s2[0]) local_set_progress(j->s2, j->pos, j->dur, 0, ok || !j->b.id[0]);
    if (j->flag && j->s1[0]) abs_close_session(j->s1, j->pos, 0, j->dur);
}

static void do_finish(const job *j)
{
    const char *key = j->b.id[0] ? j->b.id : j->b.path;
    int ok = 0;
    if (j->b.id[0] && abs_logged_in()) ok = abs_set_progress(j->b.id, j->flag ? j->dur : 0, j->dur, j->flag) == 0;
    local_set_progress(key, j->flag ? j->dur : 0, j->dur, j->flag, ok || !j->b.id[0]);
    toast(j->flag ? "Marked as finished" : "Marked as not finished");
    post_simple(J_HOME);
}

static void do_push(void)
{
    if (!abs_logged_in()) return;
    char ids[32][64];
    int n = local_unsynced(ids, 32);
    for (int i = 0; i < n; i++) {
        double cur, dur;
        int fin;
        long long ts;
        if (local_get_progress(ids[i], &cur, &dur, &fin, &ts, NULL)) continue;
        double scur;
        long long sts;
        int sfin;
        int g = abs_get_progress(ids[i], &scur, &sts, &sfin);
        if (g < 0) return; /* offline */
        if (g == 0 && sts > ts) { local_set_progress(ids[i], scur, dur, sfin, 1); continue; } /* server newer */
        if (abs_set_progress(ids[i], cur, dur, fin) == 0) local_set_progress(ids[i], cur, dur, fin, 1);
    }
    if (n) fprintf(stderr, "[sync] pushed %d offline progress entr%s\n", n, n == 1 ? "y" : "ies");
}

static void do_login(const job *j)
{
    char err[200] = "";
    int rc = lg_use_key ? abs_login_key(j->s2, j->s1, err, sizeof err) : abs_login(j->s2, j->s3, j->s1, err, sizeof err);
    LOCK();
    lg_busy = 0;
    if (rc == 0) {
        snprintf(lg_msg, sizeof lg_msg, "Connected");
        lg_pass[0] = 0;
        screen = SC_HOME;
        home_row = home_col = 0;
        home_loading = 1;
    } else snprintf(lg_msg, sizeof lg_msg, "%s", err);
    UNLOCK();
    if (rc == 0) { toast("Connected to Audiobookshelf"); do_push(); do_home(); }
}

static void *job_thread(void *u)
{
    (void)u;
    for (;;) {
        pthread_mutex_lock(&jm);
        while (!nj) pthread_cond_wait(&jcv, &jm);
        job j = jobs[0];
        memmove(jobs, jobs + 1, sizeof jobs[0] * (size_t)(nj - 1));
        nj--;
        pthread_mutex_unlock(&jm);
        switch (j.type) {
        case J_HOME: do_home(); break;
        case J_LIST: do_list(&j); break;
        case J_DETAIL: do_detail(&j); break;
        case J_PLAY: do_play(&j); break;
        case J_LOGIN: do_login(&j); break;
        case J_SYNC: do_sync(&j); break;
        case J_FINISH: do_finish(&j); break;
        case J_PUSH: do_push(); do_home(); break;
        case J_LOCAL: do_home(); break;
        case J_DELETE:
            if (local_delete(j.s1) == 0) toast("Download deleted");
            else toast("Could not delete %s", j.s1);
            do_home();
            break;
        }
    }
    return NULL;
}

/* ================================================================ actions */

static void list_free(list_t *l)
{
    free(l->items);
    shelves_free(l->sh, &l->nsh);
    memset(l, 0, sizeof *l);
}

static void list_post(void) /* LOCK held */
{
    L.gen = ++list_gen;
    L.loading = 1;
    job j;
    memset(&j, 0, sizeof j);
    j.type = J_LIST;
    j.gen = L.gen;
    post(&j);
}

/* drops the loaded entries and loads again (tab / sort changed) */
static void list_reload(void) /* LOCK held */
{
    free(L.items);
    L.items = NULL;
    shelves_free(L.sh, &L.nsh);
    L.n = L.total = L.page = L.sel = L.top = L.done = 0;
    L.sh_row = L.sh_top = 0;
    memset(L.sh_col, 0, sizeof L.sh_col);
    L.err[0] = 0;
    list_post();
}

static void list_clear_stack(void)
{
    while (nlstack) list_free(&lstack[--nlstack]);
}

/* the current list is kept to come back to with B */
static void list_push(void)
{
    if (screen != SC_LIST && !(screen == SC_BOOK && prev_screen == SC_LIST)) { list_clear_stack(); list_free(&L); return; }
    if (nlstack == LSTACK) {
        list_free(&lstack[0]);
        memmove(lstack, lstack + 1, sizeof lstack[0] * (LSTACK - 1));
        nlstack--;
    }
    lstack[nlstack++] = L;
    memset(&L, 0, sizeof L);
}

static int list_pop(void)
{
    if (!nlstack) return 0;
    list_free(&L);
    L = lstack[--nlstack];
    if (L.loading) list_post(); /* its answer was dropped while away */
    return 1;
}

/* LOCK held. push: keep the current list for B (else start fresh) */
static void open_list(int kind, const char *lib, const char *title, const char *query)
{
    list_clear_stack();
    list_free(&L);
    L.kind = kind;
    if (kind == L_LIB) L.tab = set_libtab;
    snprintf(L.lib, sizeof L.lib, "%s", lib ? lib : "");
    snprintf(L.title, sizeof L.title, "%s", title);
    snprintf(L.query, sizeof L.query, "%s", query ? query : "");
    screen = SC_LIST;
    list_post();
}

/* a series / author / collection entry: opens its books (LOCK held) */
static void open_entity(const book *e)
{
    int kind = e->kind == BK_SERIES ? L_SERIES : e->kind == BK_AUTHOR ? L_AUTHOR : L_COLL;
    char lib[64];
    snprintf(lib, sizeof lib, "%s", e->lib[0] ? e->lib : L.lib);
    list_push();
    L.kind = kind;
    snprintf(L.lib, sizeof L.lib, "%s", lib);
    snprintf(L.src, sizeof L.src, "%s", e->id);
    snprintf(L.src_name, sizeof L.src_name, "%s", e->title);
    snprintf(L.title, sizeof L.title, "%s", e->title);
    screen = SC_LIST;
    list_post();
}

static void list_more(void) /* LOCK held */
{
    if (L.loading || L.done || L.err[0]) return;
    L.loading = 1;
    job j;
    memset(&j, 0, sizeof j);
    j.type = J_LIST;
    j.gen = L.gen;
    post(&j);
}

static void open_book(const book *b) /* LOCK held */
{
    d_req = *b;
    detail_free(&D);
    memset(&D, 0, sizeof D);
    D.b = *b;
    d_loading = 1;
    d_err[0] = 0;
    d_sel = 0;
    desc_open = 0;
    desc_scroll = 0;
    d_gen++;
    prev_screen = screen;
    screen = SC_BOOK;
    job j;
    memset(&j, 0, sizeof j);
    j.type = J_DETAIL;
    j.b = *b;
    j.gen = d_gen;
    post(&j);
}

static void sync_now(int close_session); /* below */

static void play_book(const book *b, int from_start, double pos) /* LOCK held */
{
    if (np_have) sync_now(1);
    np_loading = 1;
    np_err[0] = 0;
    np_have = 0;
    np_session[0] = 0;
    sleep_end_t = 0;
    sleep_chapter = 0;
    np_gen++;
    subs_free(&SUB);
    sub_state = SUB_NONE;
    detail_free(&NP);
    memset(&NP, 0, sizeof NP);
    NP.b = *b;
    screen = SC_PLAYER;
    job j;
    memset(&j, 0, sizeof j);
    j.type = J_PLAY;
    j.b = *b;
    j.flag = from_start;
    j.pos = pos;
    post(&j);
}

static const char *np_key(void) { return NP.b.id[0] ? NP.b.id : NP.b.path; }

/* saves progress locally and on the server (LOCK held) */
static void sync_now(int close_session)
{
    if (!np_have) return;
    job j;
    memset(&j, 0, sizeof j);
    j.type = J_SYNC;
    j.pos = player_pos();
    j.dur = player_dur();
    j.listened = np_listened;
    j.flag = close_session;
    snprintf(j.b.id, sizeof j.b.id, "%s", NP.b.id);
    snprintf(j.s1, sizeof j.s1, "%s", np_local ? "" : np_session);
    snprintf(j.s2, sizeof j.s2, "%s", np_key());
    np_listened = 0;
    np_last_sync = SDL_GetTicks();
    np_last_sync_pos = j.pos;
    if (close_session) np_session[0] = 0;
    post(&j);
}

static void mark_finished(const book *b, double dur, int fin)
{
    job j;
    memset(&j, 0, sizeof j);
    j.type = J_FINISH;
    j.b = *b;
    j.dur = dur > 0 ? dur : b->dur;
    j.flag = fin;
    post(&j);
}

static int cur_chapter(double pos) /* LOCK held */
{
    for (int i = NP.nch - 1; i >= 0; i--)
        if (pos >= NP.ch[i].start - 0.01) return i;
    return NP.nch ? 0 : -1;
}

static void toggle_pause(void) /* LOCK held */
{
    int st = player_state();
    if (st == PS_PAUSED) {
        if (set_rewind > 0 && np_paused_at && SDL_GetTicks() - np_paused_at > 5000)
            player_seek(player_pos() - set_rewind);
        player_pause(0);
    } else if (st == PS_PLAYING || st == PS_LOADING) {
        player_pause(1);
        np_paused_at = SDL_GetTicks();
        sync_now(0);
    } else if (st == PS_ENDED) {
        player_seek(0);
        player_pause(0);
    } else if (st == PS_ERROR && np_have) { /* retry */
        player_seek(player_pos());
        player_pause(0);
    }
}

static void skip(double d) /* LOCK held */
{
    player_seek(player_pos() + d);
    char a[32];
    fmt_hms(player_pos() + d < 0 ? 0 : player_pos() + d, a, sizeof a);
}

static void chapter_jump(int dir) /* LOCK held */
{
    double p = player_pos();
    int c = cur_chapter(p);
    if (c < 0) { skip(dir * 300.0); return; }
    if (dir < 0) {
        if (p - NP.ch[c].start > 3 || c == 0) player_seek(NP.ch[c].start);
        else player_seek(NP.ch[c - 1].start);
    } else if (c + 1 < NP.nch) player_seek(NP.ch[c + 1].start);
}

/* ================================================================ screen power */

static void backlight(int on)
{
#ifdef RG35XX
    int fd = open("/dev/disp", O_RDWR);
    if (fd >= 0) {
        unsigned long a[4] = { 0, 0, 0, 0 };
        if (!on) { int cur = ioctl(fd, 0x103, a); if (cur > 0 && cur <= 255) disp_saved = (unsigned long)cur; }
        a[1] = on ? (disp_saved ? disp_saved : 128) : 0;
        ioctl(fd, 0x102, a);
        close(fd);
    }
    fd = open("/dev/fb0", O_RDWR);
    if (fd >= 0) { ioctl(fd, FBIOBLANK, on ? FB_BLANK_UNBLANK : FB_BLANK_POWERDOWN); close(fd); }
#else
    (void)on;
    (void)disp_saved;
#endif
}

static void set_screen_off(int off)
{
    if (off == screen_off) return;
    screen_off = off;
    backlight(!off);
}

static void screen_restore(void) { if (screen_off) { screen_off = 0; backlight(1); } }

static void fatal_sig(int s)
{
    screen_restore();
    signal(s, SIG_DFL);
    raise(s);
}

/* ================================================================ drawing */

static void round_rect(int x, int y, int w, int h, int r, uint32_t c)
{
    if (r * 2 > h) r = h / 2;
    if (ui_pixel) { /* 8-bit look: stepped pixel corners */
        int s = r >= 8 ? 4 : r >= 3 ? 2 : 0;
        for (int j = 0; j < h; j++) {
            int e = j < h - 1 - j ? j : h - 1 - j;
            int in = e < s / 2 ? s : e < s ? s / 2 : 0;
            fill(x + in, y + j, w - 2 * in, 1, c);
        }
        return;
    }
    for (int j = 0; j < h; j++) {
        int inset = 0;
        int dy = j < r ? r - j : j >= h - r ? j - (h - r - 1) : 0;
        if (dy) inset = r - (int)sqrt((double)(r * r - dy * dy));
        fill(x + inset, y + j, w - 2 * inset, 1, c);
    }
}

static void bar(int x, int y, int w, int h, double f, uint32_t fg, uint32_t bg)
{
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    round_rect(x, y, w, h, h / 2, bg);
    int fw = (int)(w * f);
    if (fw > 0) round_rect(x, y, fw < h ? h : fw, h, h / 2, fg);
}

/* centred text */
static void text_c(int cx, int y, int size, uint32_t c, const char *s)
{
    text(cx - text_w(size, s) / 2, y, size, c, s);
}

static void text_fit_draw(int x, int y, int size, uint32_t c, const char *s, int maxw)
{
    char buf[1024];
    if (text_w(size, s) <= maxw) { text(x, y, size, c, s); return; }
    /* cut at the end with ... */
    size_t len = strlen(s);
    snprintf(buf, sizeof buf, "%s", s);
    while (len > 0) {
        do len--; while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80);
        snprintf(buf, sizeof buf, "%.*s...", (int)len, s);
        if (text_w(size, buf) <= maxw) break;
    }
    text(x, y, size, c, buf);
}

/* word wrap; returns the number of lines drawn (or that would be drawn if !draw) */
static int text_wrap(int x, int y, int w, int size, int lh, uint32_t c, const char *s, int maxlines, int skip_lines)
{
    int lines = 0, drawn = 0;
    char line[1024];
    const char *p = s;
    while (*p && drawn < maxlines) {
        while (*p == ' ') p++;
        if (*p == '\n') { p++; lines++; if (lines > skip_lines) drawn++; continue; }
        size_t best = 0;
        size_t i = 0;
        for (;;) {
            size_t j = i;
            while (p[j] && p[j] != ' ' && p[j] != '\n') j++;
            snprintf(line, sizeof line, "%.*s", (int)j, p);
            if (j > 0 && text_w(size, line) > w) break;
            best = j;
            if (!p[j] || p[j] == '\n') break;
            i = j + 1;
        }
        if (best == 0) { /* single long word: hard cut */
            size_t j = 0;
            while (p[j] && p[j] != ' ' && p[j] != '\n') {
                size_t k = j + 1;
                while (((unsigned char)p[k] & 0xC0) == 0x80) k++;
                snprintf(line, sizeof line, "%.*s", (int)k, p);
                if (text_w(size, line) > w && j > 0) break;
                j = k;
            }
            best = j ? j : 1;
        }
        lines++;
        if (lines > skip_lines) {
            int last = drawn == maxlines - 1 && p[best] && p[best + 1];
            snprintf(line, sizeof line, "%.*s", (int)best, p);
            if (last) text_fit_draw(x, y + drawn * lh, size, c, p, w);
            else text(x, y + drawn * lh, size, c, line);
            drawn++;
        }
        p += best;
    }
    return drawn;
}

static void strip_html(const char *in, char *out, size_t n)
{
    size_t o = 0;
    int tag = 0;
    for (; *in && o + 2 < n; in++) {
        if (*in == '<') {
            tag = 1;
            if (!strncasecmp(in, "<br", 3) || !strncasecmp(in, "<p", 2) || !strncasecmp(in, "</p", 3)) {
                if (o && out[o - 1] != '\n') out[o++] = '\n';
            }
            continue;
        }
        if (*in == '>') { tag = 0; continue; }
        if (tag) continue;
        if (*in == '&') {
            if (!strncmp(in, "&amp;", 5)) { out[o++] = '&'; in += 4; continue; }
            if (!strncmp(in, "&quot;", 6)) { out[o++] = '"'; in += 5; continue; }
            if (!strncmp(in, "&#39;", 5)) { out[o++] = '\''; in += 4; continue; }
            if (!strncmp(in, "&lt;", 4)) { out[o++] = '<'; in += 3; continue; }
            if (!strncmp(in, "&gt;", 4)) { out[o++] = '>'; in += 3; continue; }
            if (!strncmp(in, "&nbsp;", 6)) { out[o++] = ' '; in += 5; continue; }
        }
        out[o++] = *in == '\r' ? ' ' : *in;
    }
    out[o] = 0;
}

static uint32_t mix(uint32_t a, uint32_t b, int t) /* t 0..255 towards b */
{
    uint32_t r = (((a >> 16) & 255) * (255 - t) + ((b >> 16) & 255) * t) / 255;
    uint32_t g = (((a >> 8) & 255) * (255 - t) + ((b >> 8) & 255) * t) / 255;
    uint32_t bb = ((a & 255) * (255 - t) + (b & 255) * t) / 255;
    return 0xFF000000u | r << 16 | g << 8 | bb;
}

/* cover or a placeholder with the title's initials */
/* ---- 8-bit look: covers become big pixels in the DawnBringer-32 palette with ordered dithering ---- */
static const uint32_t db32[32] = {
    0x000000, 0x222034, 0x45283c, 0x663931, 0x8f563b, 0xdf7126, 0xd9a066, 0xeec39a, 0xfbf236, 0x99e550, 0x6abe30,
    0x37946e, 0x4b692f, 0x524b24, 0x323c39, 0x3f3f74, 0x306082, 0x5b6ee1, 0x639bff, 0x5fcde4, 0xcbdbfc, 0xffffff,
    0x9badb7, 0x847e87, 0x696a6a, 0x595652, 0x76428a, 0xac3232, 0xd95763, 0xd77bba, 0x8f974a, 0x8a6f30,
};
static const int bayer4[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

static uint32_t pal_nearest(int r, int g, int b)
{
    int best = 0, bd = 1 << 30;
    for (int i = 0; i < 32; i++) {
        int dr = r - (int)((db32[i] >> 16) & 255), dg = g - (int)((db32[i] >> 8) & 255), db = b - (int)(db32[i] & 255);
        int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
        if (d < bd) { bd = d; best = i; }
    }
    return 0xFF000000u | db32[best];
}

static void blit_pixel(const image *im, int x, int y)
{
    int s = im->size, bs = s >= 200 ? 6 : s >= 90 ? 4 : 3;
    for (int by = 0; by < s; by += bs)
        for (int bx = 0; bx < s; bx += bs) {
            int r = 0, g = 0, b = 0, n = 0;
            for (int j = by; j < by + bs && j < s; j++)
                for (int i = bx; i < bx + bs && i < s; i++) {
                    uint32_t p = im->px[j * s + i];
                    r += (p >> 16) & 255; g += (p >> 8) & 255; b += p & 255; n++;
                }
            int d = (bayer4[((by / bs) & 3) * 4 + ((bx / bs) & 3)] - 8) * 3;
            r = r / n + d; g = g / n + d; b = b / n + d;
            fill(x + bx, y + by, bs < s - bx ? bs : s - bx, bs < s - by ? bs : s - by,
                 pal_nearest(r < 0 ? 0 : r > 255 ? 255 : r, g < 0 ? 0 : g > 255 ? 255 : g, b < 0 ? 0 : b > 255 ? 255 : b));
        }
}

static void draw_cover(const char *url, const char *title, int x, int y, int size)
{
    const image *im = url && url[0] ? img_get(url, size) : NULL;
    if (im && ui_pixel) { blit_pixel(im, x, y); return; }
    if (im) {
        for (int j = 0; j < size; j++) {
            int py = y + j;
            if (py < 0 || py >= H) continue;
            for (int i = 0; i < size; i++) {
                int px = x + i;
                if (px >= 0 && px < W) fb[py * W + px] = im->px[j * size + i];
            }
        }
        return;
    }
    unsigned h = 0;
    for (const char *s = title; s && *s; s++) h = h * 31 + (unsigned char)*s;
    static const uint32_t pal[] = { 0xFF2B4C6Fu, 0xFF5B3A6Bu, 0xFF2F5D50u, 0xFF6B4A2Bu, 0xFF4A4F6Bu, 0xFF6B2F3Au };
    uint32_t c = pal[h % 6];
    fill(x, y, size, size, c);
    tint(x, y + size * 2 / 3, size, size / 3, 0xFF000000u, 60);
    char ini[8] = "";
    if (title && title[0]) {
        const char *s = title;
        size_t k = 1;
        while (((unsigned char)s[k] & 0xC0) == 0x80) k++;
        snprintf(ini, sizeof ini, "%.*s", (int)k, s);
    }
    int ts = size / 2;
    text_c(x + size / 2, y + size / 2 - ts * 2 / 3, ts, 0xFFFFFFFFu, ini);
}

static int battery_pct(void)
{
    static int cached = -2;
    static Uint32 at;
    if (cached != -2 && SDL_GetTicks() - at < 30000) return cached;
    at = SDL_GetTicks();
    cached = -1;
    if (getenv("AB_BATTERY")) return cached = atoi(getenv("AB_BATTERY")); /* tests */
    const char *paths[] = { "/sys/class/power_supply/axp2202-battery/capacity", "/sys/class/power_supply/battery/capacity", NULL };
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (f) { if (fscanf(f, "%d", &cached) != 1) cached = -1; fclose(f); break; }
    }
    return cached;
}

/* Wi-Fi signal: 0..4 bars, -1 = no Wi-Fi interface, -2 = Wi-Fi not connected; dbm filled if known */
/* Wi-Fi state, read by a background thread every 3 s (iw can take a moment) */
static volatile int wifi_state = -1, wifi_dbm; /* bars 0..4, -1 no Wi-Fi, -2 not connected, -3 connected, strength unknown */

static int dbm_bars(int d) { return d >= -55 ? 4 : d >= -65 ? 3 : d >= -72 ? 2 : d >= -80 ? 1 : 0; }

static int read_first_line(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int ok = fgets(buf, (int)n, f) != NULL;
    fclose(f);
    return ok ? 0 : -1;
}

/* signal in dBm from the sources this kernel / driver offers; 1 = found */
static int wifi_signal(const char *ifn, int *dbm, int verbose)
{
    char line[256];
    /* 1. /proc/net/wireless: "wlan0: 0000   54.  -56.  -256 ..." */
    FILE *f = fopen("/proc/net/wireless", "r");
    for (int ln = 0; f && fgets(line, sizeof line, f); ln++) {
        if (verbose) fprintf(stderr, "[wifi] /proc/net/wireless: %s", line);
        char name[32];
        unsigned status;
        double q, lvl;
        if (ln < 2 || sscanf(line, " %31[^:]: %x %lf %lf", name, &status, &q, &lvl) != 4 || strcmp(name, ifn)) continue;
        if (lvl > 0 && lvl < 256 && lvl > 100) lvl -= 256; /* unsigned dBm */
        if (lvl < -5 && lvl > -110) { *dbm = (int)lvl; fclose(f); return 1; }
        if (q > 0 && q <= 100) { *dbm = (int)(-100 + q * 50 / 70); fclose(f); return 1; } /* quality of 70 */
    }
    if (f) fclose(f);
    /* 2. iw: "signal: -56 dBm" */
    char cmd[96];
    snprintf(cmd, sizeof cmd, "iw dev %s link 2>/dev/null", ifn);
    FILE *p = popen(cmd, "r");
    int found = 0;
    while (p && fgets(line, sizeof line, p)) {
        if (verbose) fprintf(stderr, "[wifi] iw: %s", line);
        int v;
        if (!found && sscanf(line, " signal: %d", &v) == 1 && v < 0) { *dbm = v; found = 1; }
    }
    if (p) pclose(p);
    if (found) return 1;
    /* 3. Realtek drivers: /proc/net/rtlXXXX/<if>/rx_signal ("rssi:-56" / "signal_strength:80") */
    static const char *drv[] = { "rtl8821cs", "rtl8723ds", "rtl8188fu", "rtl8189fs", "rtl88x2bu", "rtl8822cs", NULL };
    for (int i = 0; drv[i]; i++) {
        char path[160];
        snprintf(path, sizeof path, "/proc/net/%s/%s/rx_signal", drv[i], ifn);
        FILE *r = fopen(path, "r");
        int rssi = 1, ss = -1;
        while (r && fgets(line, sizeof line, r)) {
            if (verbose) fprintf(stderr, "[wifi] %s: %s", path, line);
            sscanf(line, "rssi:%d", &rssi);
            sscanf(line, "signal_strength:%d", &ss);
        }
        if (r) fclose(r);
        if (rssi < 0 && rssi > -110) { *dbm = rssi; return 1; }
        if (ss >= 0 && ss <= 100) { *dbm = -100 + ss / 2; return 1; }
    }
    return 0;
}

static void *wifi_thread(void *u)
{
    (void)u;
    int logged = 0;
    for (;;) {
        const char *fake = getenv("AB_WIFI"); /* tests: dBm */
        if (fake) { wifi_dbm = atoi(fake); wifi_state = dbm_bars(wifi_dbm); sleep(3); continue; }
        /* the Wi-Fi interface: wlan0, else the first one with a "wireless" folder */
        char ifn[32] = "", path[160], buf[64];
        if (access("/sys/class/net/wlan0", F_OK) == 0) snprintf(ifn, sizeof ifn, "wlan0");
        else {
            DIR *d = opendir("/sys/class/net");
            struct dirent *e;
            while (d && (e = readdir(d)) && !ifn[0]) {
                snprintf(path, sizeof path, "/sys/class/net/%.40s/wireless", e->d_name);
                if (e->d_name[0] != '.' && access(path, F_OK) == 0) snprintf(ifn, sizeof ifn, "%.31s", e->d_name);
            }
            if (d) closedir(d);
        }
        int st = -1, dbm = 0;
        if (ifn[0]) {
            /* connected = link up (operstate "up", or carrier 1 when operstate is "unknown") */
            int up = 0;
            snprintf(path, sizeof path, "/sys/class/net/%s/operstate", ifn);
            if (read_first_line(path, buf, sizeof buf) == 0) up = !strncmp(buf, "up", 2);
            if (!up && read_first_line(path, buf, sizeof buf) == 0 && !strncmp(buf, "unknown", 7)) {
                snprintf(path, sizeof path, "/sys/class/net/%s/carrier", ifn);
                up = read_first_line(path, buf, sizeof buf) == 0 && buf[0] == '1';
            }
            int have = wifi_signal(ifn, &dbm, !logged);
            if (have) st = dbm_bars(dbm);
            else st = up ? -3 : -2;
            if (!logged) {
                fprintf(stderr, "[wifi] %s: link %s, signal %s%d dBm -> %d\n", ifn, up ? "up" : "down", have ? "" : "unknown ", dbm, st);
                logged = 1;
            }
        }
        wifi_dbm = dbm;
        wifi_state = st;
        sleep(3);
    }
    return NULL;
}

static int wifi_bars(int *dbm_out)
{
    static int started;
    if (!started) {
        started = 1;
        pthread_t t;
        if (pthread_create(&t, NULL, wifi_thread, NULL) == 0) pthread_detach(t);
    }
    if (dbm_out) *dbm_out = wifi_dbm;
    return wifi_state;
}

static void wifi_icon(int x, int y, int bars) /* 4 bars, 18x14 */
{
    for (int i = 0; i < 4; i++) {
        int h = 4 + i * 3;
        uint32_t c = bars == -3 ? C_DIM /* connected, strength unknown */ : bars > i ? (bars <= 1 ? C_WARN : C_TEXT) : C_LINE;
        fill(x + i * 5, y + 14 - h, 3, h, c);
    }
    if (bars == -2) { /* not connected: a small x */
        for (int i = 0; i < 5; i++) { fill(x + 13 + i, y + i, 1, 1, C_BAD); fill(x + 17 - i, y + i, 1, 1, C_BAD); }
    }
}

/* download speed of the stream, bytes/s (smoothed); 0 when idle */
static double stream_rate(void)
{
    static long long last_b = -1;
    static Uint32 last_t, last_active;
    static double rate;
    long long b;
    player_stream_stats(&b, NULL);
    Uint32 now = SDL_GetTicks();
    if (last_b < 0) { last_b = b; last_t = now; }
    if (now - last_t >= 1000) {
        double r = (double)(b - last_b) * 1000.0 / (now - last_t);
        rate = rate * 0.5 + r * 0.5;
        if (b != last_b) last_active = now;
        last_b = b;
        last_t = now;
    }
    return now - last_active < 3000 ? rate : 0;
}

static void fmt_rate(double r, char *dst, size_t n)
{
    if (r >= 1024 * 1024) snprintf(dst, n, "%.1f MB/s", r / (1024 * 1024));
    else snprintf(dst, n, "%.0f KB/s", r / 1024);
}

static void top_bar(const char *title)
{
    fill(0, 0, W, 34, C_PANEL);
    fill(0, 34, W, 1, C_LINE);
    text_fit_draw(14, 7, 19, C_TEXT, title, 380);
    int x = W - 12;
    char s[64];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(s, sizeof s, "%02d:%02d", tm.tm_hour, tm.tm_min);
    x -= text_w(16, s);
    text(x, 9, 16, C_TEXT, s);
    int b = battery_pct();
    if (b >= 0) {
        snprintf(s, sizeof s, "%d%%", b);
        x -= text_w(15, s) + 14;
        text(x, 10, 15, b <= 15 ? C_BAD : C_DIM, s);
    }
    int wb = wifi_bars(NULL);
    if (wb != -1) {
        x -= 30;
        wifi_icon(x, 10, wb);
    }
    /* connection dot */
    if (abs_logged_in()) {
        x -= 16;
        round_rect(x, 13, 9, 9, 4, online ? C_GOOD : C_WARN);
    }
    double rate = stream_rate();
    if (getenv("AB_RATE")) rate = atof(getenv("AB_RATE")); /* tests */
    if (rate > 0 && ((np_have && !np_local) || getenv("AB_RATE"))) { /* streaming: download speed */
        fmt_rate(rate, s, sizeof s);
        x -= text_w(14, s) + 14;
        text(x, 10, 14, C_ACCENT, s);
    }
    char dt[200];
    double f;
    int qn;
    int have_dl = dl_current(dt, sizeof dt, &f, &qn);
    if (getenv("AB_DL")) { have_dl = 1; f = atof(getenv("AB_DL")) / 100; qn = 1; } /* tests */
    if (have_dl) {
        snprintf(s, sizeof s, "DL %d%%%s", (int)(f * 100), qn ? "+" : "");
        x -= text_w(14, s) + 12;
        text(x, 10, 14, C_ACCENT, s);
    }
}

/* button hints at the bottom: pairs "A","Open",... NULL-terminated */
static void hints(const char *const *h)
{
    fill(0, H - 30, W, 30, C_PANEL);
    fill(0, H - 31, W, 1, C_LINE);
    int x = 10;
    for (int i = 0; h[i] && h[i + 1]; i += 2) {
        int bw = text_w(13, h[i]) + 12;
        if (x + bw + text_w(14, h[i + 1]) + 16 > W) break;
        round_rect(x, H - 24, bw, 18, 9, C_LINE);
        text(x + 6, H - 23, 13, C_TEXT, h[i]);
        x += bw + 5;
        x = text(x, H - 23, 14, C_DIM, h[i + 1]) + 14;
    }
}

/* text centred in a rounded box of height h; returns its width */
static int pill(int x, int y, int h, int size, uint32_t bg, uint32_t fg, const char *s)
{
    int w = text_w(size, s) + (h - size) + 6;
    if (w < h) w = h;
    round_rect(x, y, w, h, h / 2 < 7 ? h / 2 : 7, bg);
    text(x + (w - text_w(size, s)) / 2, y + (h - size) / 2 - 1, size, fg, s);
    return w;
}

static int cc_badge(int x, int y, const char *s) { return pill(x, y, 18, 12, C_LINE, C_TEXT, s); }

static void spinner(int cx, int cy)
{
    Uint32 t = SDL_GetTicks() / 90;
    for (int i = 0; i < 8; i++) {
        double a = i * M_PI / 4;
        int px = cx + (int)(cos(a) * 12), py = cy + (int)(sin(a) * 12);
        int on = (int)((t + (Uint32)i) % 8);
        round_rect(px - 3, py - 3, 6, 6, 3, mix(C_LINE, C_ACCENT, on * 32));
    }
}

/* mini player strip (home / lists) */
static int mini_player(void)
{
    if (!np_have && !np_loading) return 0;
    int y = H - 30 - 54;
    fill(0, y, W, 54, C_PANEL2);
    fill(0, y, W, 1, C_LINE);
    draw_cover(NP.b.cover, NP.b.title, 8, y + 5, 44);
    text_fit_draw(62, y + 7, 16, C_TEXT, NP.b.title, 420);
    double p = player_pos(), d = player_dur();
    int st = player_state();
    char s[96], a[32], b[32];
    fmt_hms(p, a, sizeof a);
    fmt_hms(d, b, sizeof b);
    snprintf(s, sizeof s, "%s  %s / %s", np_loading ? "Loading..." : st == PS_PAUSED ? "Paused" : st == PS_LOADING ? "Buffering" : st == PS_ERROR ? "Error" : "Playing", a, b);
    text(62, y + 28, 14, C_DIM, s);
    bar(62, y + 47, W - 80, 3, d > 0 ? p / d : 0, C_ACCENT, C_LINE);
    { char k[80]; snprintf(k, sizeof k, "%s: player", bind_str(F_TOGGLE)); text(W - 12 - text_w(14, k), y + 8, 14, C_DIM, k); }
    return 54;
}

/* ---------------------------------------------------------------- home */

typedef struct { int kind; int idx; char label[160]; char sub[160]; } hrow;
enum { HR_CONT, HR_LIB, HR_LOCAL, HR_SEARCH, HR_LOGIN, HR_SETTINGS };
static hrow hrows[32];
static int nhrows;

static void build_home_rows(void)
{
    nhrows = 0;
    if (ncont) { hrows[nhrows].kind = HR_CONT; nhrows++; }
    for (int i = 0; i < nlibs && nhrows < 24; i++) {
        hrow *r = &hrows[nhrows++];
        r->kind = HR_LIB;
        r->idx = i;
        snprintf(r->label, sizeof r->label, "%s", libs[i].name);
        snprintf(r->sub, sizeof r->sub, "Library  -  shelves, books, series, authors, collections");
    }
    if (nlibs) {
        hrow *r = &hrows[nhrows++];
        r->kind = HR_SEARCH;
        snprintf(r->label, sizeof r->label, "Search");
        snprintf(r->sub, sizeof r->sub, nlibs > 1 ? "Books, series and authors in all libraries" : "Books, series and authors");
    }
    hrow *r = &hrows[nhrows++];
    r->kind = HR_LOCAL;
    snprintf(r->label, sizeof r->label, "On this device");
    snprintf(r->sub, sizeof r->sub, "%d book%s on the SD card (downloads + your own files)", nlocals, nlocals == 1 ? "" : "s");
    if (!abs_logged_in()) {
        r = &hrows[nhrows++];
        r->kind = HR_LOGIN;
        snprintf(r->label, sizeof r->label, "Connect to Audiobookshelf");
        snprintf(r->sub, sizeof r->sub, "Log in to your server");
    }
    r = &hrows[nhrows++];
    r->kind = HR_SETTINGS;
    snprintf(r->label, sizeof r->label, "Settings");
    snprintf(r->sub, sizeof r->sub, abs_logged_in() ? "Account, skip times, screen" : "Skip times, screen");
    if (home_row >= nhrows) home_row = nhrows - 1;
    if (home_row < 0) home_row = 0;
}

static void draw_home(void)
{
    build_home_rows();
    fill(0, 0, W, H, C_BG);
    top_bar("Audiobooks");
    int y = 44;
    int bottom = H - 30 - ((np_have || np_loading) ? 54 : 0);
    for (int r = 0; r < nhrows; r++) {
        hrow *h = &hrows[r];
        int sel = r == home_row;
        if (h->kind == HR_CONT) {
            text(16, y, 16, sel ? C_ACCENT : C_DIM, "Continue listening");
            y += 24;
            int cs = 104, gap = 14;
            int first = home_col > 4 ? home_col - 4 : 0;
            for (int i = first; i < ncont && i < first + 6; i++) {
                int x = 16 + (i - first) * (cs + gap);
                if (x + cs > W) break;
                int csel = sel && i == home_col;
                if (csel) round_rect(x - 4, y - 4, cs + 8, cs + 8 + 32, 6, C_SEL);
                draw_cover(cont[i].cover, cont[i].title, x, y, cs);
                bar(x, y + cs + 4, cs, 4, cont[i].progress, C_ACCENT, C_LINE);
                text_fit_draw(x, y + cs + 10, 13, csel ? C_TEXT : C_DIM, cont[i].title, cs);
            }
            y += cs + 38;
            continue;
        }
        if (y + 48 > bottom) break;
        if (sel) round_rect(8, y, W - 16, 46, 6, C_SEL);
        uint32_t ic = h->kind == HR_LIB ? C_ACCENT : h->kind == HR_LOCAL ? C_GOOD : h->kind == HR_LOGIN ? C_WARN : C_DIM;
        round_rect(18, y + 13, 20, 20, 5, ic);
        text(52, y + 4, 18, C_TEXT, h->label);
        text_fit_draw(52, y + 26, 14, C_DIM, h->sub, W - 80);
        y += 50;
    }
    if (home_loading) spinner(W - 30, 60);
    if (home_err[0]) text_fit_draw(16, bottom - 22, 14, C_WARN, home_err, W - 32);
    mini_player();
    static const char *const h1[] = { "A", "Open", "X", "Play", "Y", "Search", "START", "Refresh", "MENU", "Menu", NULL };
    hints(h1);
}

/* ---------------------------------------------------------------- list */

static const char *sort_names[] = { "Title", "Author", "Recently added", "Length" };
static const char *ssort_names[] = { "Name", "Recently added", "Number of books" };
static const char *asort_names[] = { "Name", "Number of books" };

/* a cover with two more behind it: a series / collection */
static void stack_cover(const book *b, int x, int y, int size)
{
    int o = size / 12 + 1;
    fill(x + 2 * o, y, size - 2 * o, size - 2 * o, C_LINE);
    fill(x + o, y + o, size - 2 * o, size - 2 * o, mix(C_LINE, C_DIM, 90));
    draw_cover(b->cover, b->title, x, y + 2 * o, size - 2 * o);
}

static void entity_row(const book *b, int x, int y, int w, int sel)
{
    if (sel) round_rect(x, y, w, 62, 6, C_SEL);
    if (b->kind == BK_AUTHOR) draw_cover(b->cover, b->title, x + 6, y + 5, 52);
    else stack_cover(b, x + 6, y + 5, 52);
    int tx = x + 70, tw = w - 70 - 120;
    text_fit_draw(tx, y + 11, 17, C_TEXT, b->title, tw);
    char sub[400], r[64];
    const char *what = b->kind == BK_SERIES ? "Series" : b->kind == BK_AUTHOR ? "Author" : "Collection";
    if (b->kind == BK_SERIES && b->author[0]) snprintf(sub, sizeof sub, "%s  -  %d book%s  -  %s", what, b->count, b->count == 1 ? "" : "s", b->author);
    else snprintf(sub, sizeof sub, "%s  -  %d book%s", what, b->count, b->count == 1 ? "" : "s");
    text_fit_draw(tx, y + 34, 14, C_DIM, sub, tw);
    if (b->kind == BK_SERIES && b->count) {
        if (b->finished) text(x + w - 110, y + 12, 14, C_GOOD, "Finished");
        else if (b->nfin || b->progress > 0.005) {
            snprintf(r, sizeof r, "%d of %d done", b->nfin, b->count);
            text(x + w - 110, y + 12, 14, C_ACCENT, r);
        }
        if (b->progress > 0.005 && !b->finished) bar(tx, y + 55, tw, 3, b->progress, C_ACCENT, C_LINE);
    }
    if (b->dur > 0 && b->kind != BK_AUTHOR) { fmt_len(b->dur, r, sizeof r); text(x + w - 110, y + 34, 14, C_DIM, r); }
    text(x + w - 20, y + 19, 20, C_DIM, ">");
}

static void book_row(const book *b, int x, int y, int w, int sel)
{
    if (b->kind != BK_BOOK) { entity_row(b, x, y, w, sel); return; }
    if (sel) round_rect(x, y, w, 62, 6, C_SEL);
    draw_cover(b->cover, b->title, x + 6, y + 5, 52);
    int tx = x + 70, tw = w - 70 - 110;
    if (b->seq[0]) { /* inside a series: the book number in front */
        char n[24];
        snprintf(n, sizeof n, "%s", b->seq);
        int bw = pill(tx, y + 11, 20, 14, C_ACCENT, C_BG, n);
        text_fit_draw(tx + bw + 8, y + 11, 17, C_TEXT, b->title, tw - bw - 8);
    } else text_fit_draw(tx, y + 11, 17, C_TEXT, b->title, tw);
    char sub[400];
    if (b->author[0] && b->narrator[0]) snprintf(sub, sizeof sub, "%s  -  read by %s", b->author, b->narrator);
    else snprintf(sub, sizeof sub, "%s", b->author[0] ? b->author : b->series);
    if (L.kind == L_AUTHOR && b->series[0]) snprintf(sub, sizeof sub, "%s", b->series);
    text_fit_draw(tx, y + 34, 14, C_DIM, sub, tw);
    char r[64];
    if (b->finished) { text(x + w - 100, y + 12, 14, C_GOOD, "Finished"); }
    else if (b->progress > 0.005) {
        snprintf(r, sizeof r, "%d%%", (int)(fmin(b->progress, 1.0) * 100 + 0.5));
        text(x + w - 100, y + 12, 14, C_ACCENT, r);
    }
    if (b->dur > 0) { fmt_len(b->dur, r, sizeof r); text(x + w - 100, y + 34, 14, C_DIM, r); }
    if (b->progress > 0.005 && !b->finished) bar(tx, y + 55, tw, 3, b->progress, C_ACCENT, C_LINE);
    if (sub_known_has(b)) cc_badge(x + w - 138, y + 34, "CC"); /* has subtitles */
    if (b->path[0] && b->id[0]) pill(x + w - 30, y + 22, 18, 13, C_GOOD, C_BG, "v"); /* downloaded */
}

/* library home: shelves of covers like the web app */
#define SH_CS 92
#define SH_H 142
static void draw_shelves(int y0, int bottom)
{
    int vis = (bottom - y0) / SH_H;
    if (vis < 1) vis = 1;
    if (L.sh_row < L.sh_top) L.sh_top = L.sh_row;
    if (L.sh_row >= L.sh_top + vis) L.sh_top = L.sh_row - vis + 1;
    int y = y0;
    for (int r = L.sh_top; r < L.nsh && r < L.sh_top + vis; r++) {
        abs_shelf *s = &L.sh[r];
        int sel = r == L.sh_row;
        char lab[140];
        snprintf(lab, sizeof lab, "%s", s->label);
        text(16, y, 16, sel ? C_ACCENT : C_DIM, lab);
        y += 22;
        int col = L.sh_col[r], gap = 12;
        int per = (W - 16) / (SH_CS + gap);
        int first = col >= per ? col - per + 1 : 0;
        for (int i = first; i < s->n && i < first + per; i++) {
            const book *b = &s->items[i];
            int x = 16 + (i - first) * (SH_CS + gap);
            int csel = sel && i == col;
            if (csel) round_rect(x - 4, y - 4, SH_CS + 8, SH_CS + 30, 6, C_SEL);
            if (b->kind == BK_SERIES) {
                stack_cover(b, x, y, SH_CS);
                char c[16];
                snprintf(c, sizeof c, "%d", b->count);
                int bw = text_w(13, c) + 11 < 18 ? 18 : text_w(13, c) + 11;
                pill(x + SH_CS - bw - 2, y + SH_CS - 22, 18, 13, C_ACCENT, C_BG, c);
            } else draw_cover(b->cover, b->title, x, y, SH_CS);
            if (b->kind == BK_BOOK && b->progress > 0.005) bar(x, y + SH_CS + 2, SH_CS, 3, b->progress, b->finished ? C_GOOD : C_ACCENT, C_LINE);
            text_fit_draw(x, y + SH_CS + 6, 13, csel ? C_TEXT : C_DIM, b->title, SH_CS);
        }
        if (first > 0) text(4, y + SH_CS / 2 - 10, 18, C_DIM, "<");
        if (first + per < s->n) text(W - 12, y + SH_CS / 2 - 10, 18, C_DIM, ">");
        y += SH_H - 22;
    }
}

static void tab_bar(int y)
{
    fill(0, y, W, 32, C_PANEL2);
    int x = 12;
    for (int i = 0; i < T_COUNT; i++) {
        int tw = text_w(15, tab_names[i]) + 22;
        if (i == L.tab) round_rect(x, y + 4, tw, 24, 12, C_ACCENT);
        text(x + 11, y + 7, 15, i == L.tab ? C_BG : C_DIM, tab_names[i]);
        x += tw + 6;
    }
    text(W - text_w(13, "L1 / R1") - 12, y + 9, 13, C_DIM, "L1 / R1");
}

static void draw_list(void)
{
    fill(0, 0, W, H, C_BG);
    char t[200];
    if (L.kind == L_SEARCH) snprintf(t, sizeof t, "Search: %s", L.query);
    else snprintf(t, sizeof t, "%s", L.title);
    top_bar(t);
    int mp = (np_have || np_loading) ? 54 : 0;
    int y0 = 40, rowh = 64;
    if (L.kind == L_LIB) { tab_bar(35); y0 = 74; }
    if (L.kind == L_LIB && L.tab == T_HOME) {
        draw_shelves(y0 + 2, H - 30 - mp);
        if (L.loading) spinner(W / 2, 220);
        else if (L.err[0]) text_wrap(24, 200, W - 48, 16, 22, C_WARN, L.err, 4, 0);
        else if (!L.nsh) text_c(W / 2, 200, 17, C_DIM, "Nothing here yet");
        mini_player();
        static const char *const hh[] = { "L1/R1", "Tabs", "A", "Open", "X", "Play", "Y", "Search", "B", "Back", NULL };
        hints(hh);
        return;
    }
    int vis = (H - 30 - mp - y0 - 18) / rowh;
    char info[200];
    if (L.kind == L_SEARCH) snprintf(info, sizeof info, "%d result%s", L.n, L.n == 1 ? "" : "s");
    else if (L.kind == L_LIB && L.tab == T_SERIES) snprintf(info, sizeof info, "%d series  -  sorted by %s", L.total, ssort_names[set_ssort]);
    else if (L.kind == L_LIB && L.tab == T_AUTHORS) snprintf(info, sizeof info, "%d author%s  -  sorted by %s", L.total, L.total == 1 ? "" : "s", asort_names[set_asort]);
    else if (L.kind == L_LIB && L.tab == T_COLLS) snprintf(info, sizeof info, "%d collection%s", L.total, L.total == 1 ? "" : "s");
    else if (L.kind == L_SERIES) snprintf(info, sizeof info, "Series  -  %d book%s in reading order", L.n, L.n == 1 ? "" : "s");
    else if (L.kind == L_AUTHOR) snprintf(info, sizeof info, "%d book%s by %s", L.n, L.n == 1 ? "" : "s", L.src_name);
    else if (L.kind == L_COLL) snprintf(info, sizeof info, "Collection  -  %d book%s", L.n, L.n == 1 ? "" : "s");
    else snprintf(info, sizeof info, "%d book%s  -  sorted by %s", L.total, L.total == 1 ? "" : "s", sort_names[L.kind == L_LOCAL && set_sort > 1 ? 0 : set_sort]);
    if (!L.loading || L.n) text(16, y0, 13, C_DIM, info);
    y0 += 18;
    if (L.sel < L.top) L.top = L.sel;
    if (L.sel >= L.top + vis) L.top = L.sel - vis + 1;
    for (int i = L.top; i < L.n && i < L.top + vis; i++) book_row(&L.items[i], 8, y0 + (i - L.top) * rowh, W - 16, i == L.sel);
    if (L.n > vis) { /* scroll bar */
        int th = vis * rowh;
        int bh = th * vis / L.n;
        if (bh < 16) bh = 16;
        int by = y0 + (th - bh) * L.top / (L.n - vis > 0 ? L.n - vis : 1);
        fill(W - 5, y0, 3, th, C_PANEL);
        fill(W - 5, by, 3, bh, C_DIM);
    }
    if (L.loading) spinner(W / 2, L.n ? H - 30 - mp - 20 : 200);
    else if (L.err[0]) text_wrap(24, 200, W - 48, 16, 22, C_WARN, L.err, 4, 0);
    else if (!L.n) text_c(W / 2, 200, 17, C_DIM, L.kind == L_LOCAL ? "No books on the SD card yet" : "Nothing found");
    if (L.kind == L_LOCAL && !L.n && !L.loading) {
        char roots[6][512];
        int nr = local_roots(roots, 6);
        text_c(W / 2, 230, 14, C_DIM, "Copy books (one folder per book) into:");
        for (int i = 0; i < nr && i < 4; i++) text_c(W / 2, 252 + i * 20, 14, C_TEXT, roots[i]);
    }
    if (L.sel >= L.n - 8) list_more();
    mini_player();
    static const char *const hlib[] = { "L1/R1", "Tabs", "A", "Open", "START", "Sort", "L2/R2", "Jump", "Y", "Search", "B", "Back", NULL };
    static const char *const hcol[] = { "L1/R1", "Tabs", "A", "Open", "Y", "Search", "B", "Back", NULL };
    static const char *const hsub[] = { "A", "Details", "X", "Play", "B", "Back", "Y", "Search", NULL };
    static const char *const hloc[] = { "A", "Details", "X", "Play", "B", "Back", "START", "Sort", "L2/R2", "Jump", NULL };
    hints(L.kind == L_LOCAL ? hloc : L.kind == L_LIB ? (L.tab == T_COLLS ? hcol : hlib) : hsub);
}

/* ---------------------------------------------------------------- book */

enum { BA_PLAY, BA_CHAPTERS, BA_SERIES, BA_DOWNLOAD, BA_FINISH, BA_RESTART };
static int bacts[8], nbacts;

static void build_book_actions(void)
{
    nbacts = 0;
    bacts[nbacts++] = BA_PLAY;
    if (D.nch > 1) bacts[nbacts++] = BA_CHAPTERS;
    if (D.series_id[0] && D.b.lib[0] && !(L.kind == L_SERIES && !strcmp(L.src, D.series_id) && prev_screen == SC_LIST))
        bacts[nbacts++] = BA_SERIES;
    if (D.b.id[0] || D.b.path[0]) bacts[nbacts++] = BA_DOWNLOAD;
    bacts[nbacts++] = BA_FINISH;
    if (D.b.cur > 0) bacts[nbacts++] = BA_RESTART;
    if (d_sel >= nbacts) d_sel = nbacts - 1;
}

static void draw_book(void)
{
    build_book_actions();
    fill(0, 0, W, H, C_BG);
    top_bar("Book");
    int cs = 200;
    draw_cover(D.b.cover, D.b.title, 20, 48, cs);
    int x = 238, w = W - x - 16;
    int y = 46;
    int nl = text_wrap(x, y, w, 21, 25, C_TEXT, D.b.title, 2, 0);
    y += nl * 25 + 2;
    if (D.subtitle[0]) { text_fit_draw(x, y, 15, C_TEXT, D.subtitle, w); y += 21; }
    y += 2;
    if (D.b.author[0]) { text_fit_draw(x, y, 16, C_ACCENT, D.b.author, w); y += 22; }
    if (D.b.narrator[0]) { char s[220]; snprintf(s, sizeof s, "Read by %s", D.b.narrator); text_fit_draw(x, y, 14, C_DIM, s, w); y += 20; }
    if (D.b.series[0]) { text_fit_draw(x, y, 14, C_DIM, D.b.series, w); y += 20; }
    char s[200], a[48], b[48];
    double dur = D.b.dur;
    if (dur > 0) {
        fmt_len(dur, a, sizeof a);
        if (D.b.finished) snprintf(s, sizeof s, "%s  -  finished", a);
        else if (D.b.cur > 0) { fmt_len(dur - D.b.cur, b, sizeof b); snprintf(s, sizeof s, "%s  -  %s left (%d%%)", a, b, (int)(D.b.cur / dur * 100)); }
        else snprintf(s, sizeof s, "%s", a);
        int tx2 = text(x, y, 14, C_TEXT, s);
        if (D.nsubf) cc_badge(tx2 + 10, y - 1, "CC  Subtitles");
        y += 20;
        if (D.b.cur > 0 && !D.b.finished) { bar(x, y, w, 5, D.b.cur / dur, C_ACCENT, C_LINE); y += 12; }
    }
    /* actions */
    y += 4;
    double dfrac = 0;
    char derr[120] = "";
    int ds = D.b.id[0] ? dl_state(D.b.id, &dfrac, derr, sizeof derr) : DL_NONE;
    for (int i = 0; i < nbacts; i++) {
        int sel = i == d_sel && !desc_open;
        char lab[96];
        uint32_t col = C_TEXT;
        switch (bacts[i]) {
        case BA_PLAY:
            if (D.b.finished) snprintf(lab, sizeof lab, "Play again");
            else if (D.b.cur > 0) { fmt_hms(D.b.cur, a, sizeof a); snprintf(lab, sizeof lab, "Resume from %s", a); }
            else snprintf(lab, sizeof lab, "Play");
            col = C_ACCENT;
            break;
        case BA_CHAPTERS: snprintf(lab, sizeof lab, "Chapters (%d)", D.nch); break;
        case BA_SERIES: snprintf(lab, sizeof lab, "Series: %.70s", D.series_name); break;
        case BA_DOWNLOAD:
            if (D.b.path[0]) snprintf(lab, sizeof lab, D.b.id[0] ? "Delete download" : "Delete from SD card");
            else if (ds == DL_RUNNING) snprintf(lab, sizeof lab, "Downloading %d%% (A: cancel)", (int)(dfrac * 100));
            else if (ds == DL_QUEUED) snprintf(lab, sizeof lab, "Waiting to download (A: cancel)");
            else if (ds == DL_FAILED) snprintf(lab, sizeof lab, "Download failed - retry");
            else snprintf(lab, sizeof lab, "Download to SD card");
            if (D.b.path[0]) col = C_WARN;
            break;
        case BA_FINISH: snprintf(lab, sizeof lab, D.b.finished ? "Mark as not finished" : "Mark as finished"); break;
        case BA_RESTART: snprintf(lab, sizeof lab, "Start from the beginning"); break;
        default: lab[0] = 0;
        }
        if (sel) round_rect(x - 8, y - 2, w + 8, 28, 6, C_SEL);
        text(x, y + 2, 16, col, lab);
        y += 30;
    }
    if (ds == DL_FAILED && derr[0]) { text_fit_draw(x, y, 13, C_WARN, derr, w); y += 18; }
    /* description below the cover */
    int dy = 48 + cs + 14;
    if (dy < y + 6) dy = y + 6;
    char desc[3000];
    strip_html(D.desc, desc, sizeof desc);
    if (d_loading) spinner(120, 300);
    else if (d_err[0]) text_wrap(20, dy, W - 40, 15, 20, C_WARN, d_err, 3, 0);
    else if (desc[0]) {
        int lines_room = (H - 34 - dy) / 19;
        if (desc_open) {
            fill(0, 35, W, H - 65, C_BG);
            text(20, 44, 17, C_ACCENT, "Description");
            text_wrap(20, 70, W - 40, 15, 19, C_TEXT, desc, (H - 30 - 74) / 19, desc_scroll);
        } else if (lines_room > 0) text_wrap(20, dy, W - 40, 14, 19, C_DIM, desc, lines_room, 0);
    }
    static const char *const hb[] = { "A", "Select", "B", "Back", "Y", "Description", "SELECT", "Player", NULL };
    static const char *const hd[] = { "UP/DOWN", "Scroll", "B / Y", "Close", NULL };
    hints(desc_open ? hd : hb);
}

/* ---------------------------------------------------------------- player */

/* word wrap without drawing; returns the number of lines (the last one is
 * shortened with "..." when the text does not fit) */
static int wrap_lines(const char *s, int size, int w, char lines[][300], int max)
{
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ') s++;
        if (!*s) break;
        int len = (int)strlen(s), fit = 0, last_sp = -1;
        char tmp[300];
        for (int i = 1; i <= len && i < 299; i++) {
            if (s[i] != ' ' && s[i] != 0) continue;
            snprintf(tmp, sizeof tmp, "%.*s", i, s);
            if (text_w(size, tmp) > w) break;
            fit = i;
            last_sp = i;
        }
        if (n == max - 1 || fit == 0) { /* last allowed line, or one very long word */
            text_fit(lines[n], 300, s, size, w);
            n++;
            break;
        }
        snprintf(lines[n++], 300, "%.*s", last_sp, s);
        s += last_sp;
    }
    return n;
}

/* subtitle lines in x0..x0+w, top..bottom: the line being spoken big and
 * white in the middle, the others dimmed above / below (like lyrics) */
static void draw_sub_lines(int x0, int w, int top, int bottom, int size, int size_cur, int lh, int max_rows)
{
    int cx = x0 + w / 2, cy = (top + bottom) / 2;
    if (sub_state == SUB_LOADING) {
        spinner(cx, cy - 14);
        text_c(cx, cy + 12, 16, C_DIM, "Loading subtitles...");
        return;
    }
    if (sub_state != SUB_OK) {
        text_c(cx, cy - 22, 17, C_DIM, sub_state == SUB_FAILED ? "Could not read the subtitles" : "No subtitles for this book");
        text_c(cx, cy + 6, 13, C_DIM, "Subtitles come from .srt / .vtt / .lrc files");
        { char k[120]; snprintf(k, sizeof k, "next to the audio files.  %s hides this.", bind_str(F_SUBS)); text_c(cx, cy + 24, 13, C_DIM, k); }
        return;
    }
    double pos = player_pos();
    int cur = subs_current(&SUB, pos);
    int sel = cur < 0 ? 0 : cur;
    /* rows of the lines around the current one (only those can be on screen) */
    int from = sel - 12 < 0 ? 0 : sel - 12, to = sel + 12 >= SUB.n ? SUB.n - 1 : sel + 12;
    static int rows[25];
    char lines[3][300];
    for (int i = from; i <= to; i++) rows[i - from] = wrap_lines(SUB.c[i].text, size_cur, w, lines, max_rows);
    /* positions relative to the current line; sub_y eases the jump to the next line */
    static int last_sel = -1;
    static void *last_subs;
    if (last_subs != SUB.c) { last_subs = SUB.c; last_sel = sel; sub_y = 0; }
    if (last_sel != sel) {
        if (sel == last_sel + 1) sub_y += rows[last_sel - from] * lh + 6;
        else if (sel == last_sel - 1) sub_y -= rows[sel - from] * lh + 6;
        else sub_y = 0;
        last_sel = sel;
    }
    sub_y *= 0.75f;
    if (fabsf(sub_y) < 0.5f) sub_y = 0;
    float rel[25];
    rel[sel - from] = 0;
    for (int i = sel + 1; i <= to; i++) rel[i - from] = rel[i - 1 - from] + rows[i - 1 - from] * lh + 6;
    for (int i = sel - 1; i >= from; i--) rel[i - from] = rel[i + 1 - from] - (rows[i - from] * lh + 6);
    int sel_h = rows[sel - from] * lh;
    int mid = cy - sel_h / 2;
    int s0 = clip_x0, s1 = clip_x1;
    clip_x0 = x0;
    clip_x1 = x0 + w;
    for (int i = from; i <= to; i++) {
        int y = mid + (int)(rel[i - from] + sub_y);
        int hgt = rows[i - from] * lh;
        if (y + hgt < top || y > bottom - lh + 4) continue;
        int big = i == cur;
        int sz = big ? size_cur : size;
        int gap = pos > SUB.c[i].end && big; /* a pause after the line */
        uint32_t c = big ? (gap ? mix(C_TEXT, C_DIM, 120) : 0xFFFFFFFFu) : i < cur ? mix(C_DIM, C_BG, 60) : C_DIM;
        int n = wrap_lines(SUB.c[i].text, size_cur, w, lines, max_rows);
        for (int k = 0; k < n; k++) {
            int ry = y + k * lh + (lh - sz) / 2 - 2;
            if (ry < top - 4 || ry > bottom - sz) continue;
            text_c(cx, ry, sz, c, lines[k]);
        }
    }
    clip_x0 = s0;
    clip_x1 = s1;
}

static void player_bottom(void);
static void draw_player(void)
{
    fill(0, 0, W, H, C_BG);
    const image *im = NP.b.cover[0] ? img_get(NP.b.cover, 250) : NULL;
    if (im) { /* tinted background from the cover colour */
        uint32_t c = mix(C_BG, im->avg, 70);
        for (int y = 0; y < H; y++) {
            int t = y * 255 / H;
            if (ui_pixel) t = t / 43 * 43; /* 8-bit look: colour bands */
            fill(0, y, W, 1, mix(c, C_BG, t));
        }
    }
    top_bar("Now playing");
    int cs = 250;
    if (set_submode) { /* subtitles: beside the cover, or across the screen */
        double p = player_pos(), d = player_dur();
        int c = cur_chapter(p);
        double cs0 = 0, ce = d;
        if (c >= 0) {
            cs0 = NP.ch[c].start;
            ce = NP.ch[c].end > cs0 ? NP.ch[c].end : (c + 1 < NP.nch ? NP.ch[c + 1].start : d);
        }
        const char *chn = c >= 0 && NP.ch[c].title[0] ? NP.ch[c].title : NP.b.author;
        int bx, bw, by;
        if (set_submode == 1) {
            draw_cover(NP.b.cover, NP.b.title, 22, 54, cs);
            int x = 292, w = W - x - 18;
            text_fit_draw(x, 52, 19, C_TEXT, NP.b.title, w);
            text_fit_draw(x, 77, 14, C_ACCENT, chn, w);
            fill(x, 100, w, 1, C_LINE);
            draw_sub_lines(x, w, 106, 276, 15, 17, 22, 3);
            bx = x; bw = w; by = 284;
        } else {
            draw_cover(NP.b.cover, NP.b.title, 22, 44, 56);
            text_fit_draw(92, 46, 20, C_TEXT, NP.b.title, W - 110);
            text_fit_draw(92, 74, 15, C_ACCENT, chn, W - 110);
            draw_sub_lines(30, W - 60, 108, 290, 18, 22, 30, 2);
            bx = 22; bw = W - 44; by = 294;
        }
        char a[32], b[32];
        bar(bx, by, bw, 4, ce > cs0 ? (p - cs0) / (ce - cs0) : 0, C_ACCENT, C_LINE);
        fmt_hms(p - cs0, a, sizeof a);
        b[0] = '-';
        fmt_hms(ce - p, b + 1, sizeof b - 1);
        text(bx, by + 8, 13, C_DIM, a);
        text(bx + bw - text_w(13, b), by + 8, 13, C_DIM, b);
        player_bottom();
        return;
    }
    draw_cover(NP.b.cover, NP.b.title, 22, 54, cs);
    int x = 292, w = W - x - 18, y = 50;
    int nl = text_wrap(x, y, w, 21, 25, C_TEXT, NP.b.title, 2, 0);
    y += nl * 25 + 2;
    if (NP.b.author[0]) { text_fit_draw(x, y, 16, C_DIM, NP.b.author, w); y += 24; }
    double p = player_pos(), d = player_dur();
    int c = cur_chapter(p);
    double cs0 = 0, ce = d;
    char s[300], a[32], b[32];
    y += 6;
    if (c >= 0) {
        cs0 = NP.ch[c].start;
        ce = NP.ch[c].end > cs0 ? NP.ch[c].end : (c + 1 < NP.nch ? NP.ch[c + 1].start : d);
        text_wrap(x, y, w, 18, 22, C_ACCENT, NP.ch[c].title[0] ? NP.ch[c].title : "Chapter", 2, 0);
        y += 46;
        snprintf(s, sizeof s, "Chapter %d of %d", c + 1, NP.nch);
        text(x, y, 14, C_DIM, s);
        y += 24;
    }
    /* chapter progress */
    bar(x, y, w, 6, ce > cs0 ? (p - cs0) / (ce - cs0) : 0, C_ACCENT, C_LINE);
    y += 12;
    fmt_hms(p - cs0, a, sizeof a);
    snprintf(b, sizeof b, "-");
    fmt_hms(ce - p, b + 1, sizeof b - 1);
    text(x, y, 14, C_TEXT, a);
    text(x + w - text_w(14, b), y, 14, C_TEXT, b);
    y += 28;
    /* whole book */
    fmt_hms(p, a, sizeof a);
    fmt_hms(d, b, sizeof b);
    char left[32];
    fmt_len((d - p) / player_speed(), left, sizeof left);
    snprintf(s, sizeof s, "Book %s / %s", a, b);
    text(x, y, 14, C_DIM, s);
    y += 18;
    snprintf(s, sizeof s, "%s left%s  -  %d%%", left, player_speed() != 1.0 ? " at this speed" : "", d > 0 ? (int)(p / d * 100) : 0);
    text(x, y, 14, C_DIM, s);
    y += 8 + 14;
    bar(x, y, w, 3, d > 0 ? p / d : 0, C_DIM, C_LINE);
    player_bottom();
}

/* state, chips and button hints under the cover */
static void player_bottom(void)
{
    int st = player_state();
    char s[300], a[32];
    int by = 54 + 250 + 22;
    const char *stt = np_loading ? "Loading..." : st == PS_PAUSED ? "Paused" : st == PS_LOADING ? "Buffering..."
                    : st == PS_ENDED ? "Finished" : st == PS_ERROR ? "Error" : "Playing";
    uint32_t sc = st == PS_ERROR || np_err[0] ? C_BAD : st == PS_PAUSED ? C_WARN : C_GOOD;
    /* play / pause glyph */
    int gx = 22, gy = by;
    round_rect(gx, gy, 44, 44, 22, sc);
    if (st == PS_PLAYING || st == PS_LOADING) { fill(gx + 14, gy + 12, 6, 20, C_BG); fill(gx + 25, gy + 12, 6, 20, C_BG); }
    else for (int i = 0; i < 20; i++) fill(gx + 16, gy + 12 + i, (i < 10 ? i : 20 - i) + 1, 1, C_BG);
    text(gx + 54, gy + 2, 18, C_TEXT, np_err[0] ? "Could not play" : stt);
    if (np_err[0] || st == PS_ERROR) text_fit_draw(gx + 54, gy + 24, 14, C_BAD, np_err[0] ? np_err : player_err(), W - gx - 70);
    else if (np_loading || st == PS_LOADING) spinner(gx + 54 + text_w(18, stt) + 24, gy + 12);
    else {
        double ahead;
        player_stream_stats(NULL, &ahead);
        if (np_local) snprintf(s, sizeof s, "Playing from the SD card");
        else if (ahead >= 0) {
            char r[32] = "", ab[32];
            double rt = stream_rate();
            if (rt > 0) { r[0] = ' '; r[1] = ' '; r[2] = '-'; r[3] = ' '; r[4] = ' '; fmt_rate(rt, r + 5, sizeof r - 5); }
            ahead /= player_speed();
            if (ahead >= 60) snprintf(ab, sizeof ab, "%d min", (int)(ahead / 60));
            else snprintf(ab, sizeof ab, "%d s", (int)ahead);
            snprintf(s, sizeof s, "Streaming  -  %s buffered%s", ab, r);
        } else snprintf(s, sizeof s, "Streaming from Audiobookshelf");
        text(gx + 54, gy + 24, 13, C_DIM, s);
    }
    /* chips: speed, sleep, volume */
    int cx = 22, cy = by + 56;
    snprintf(s, sizeof s, "Speed %.2fx", player_speed());
    int cw = text_w(14, s) + 20;
    round_rect(cx, cy, cw, 24, 12, C_PANEL2);
    text(cx + 10, cy + 4, 14, player_speed() != 1.0 ? C_ACCENT : C_TEXT, s);
    cx += cw + 8;
    if (sleep_chapter) snprintf(s, sizeof s, "Sleep: end of chapter");
    else if (sleep_end_t > 0) {
        double left_s = sleep_end_t - SDL_GetTicks() / 1000.0;
        fmt_hms(left_s, a, sizeof a);
        snprintf(s, sizeof s, "Sleep %s", a);
    } else snprintf(s, sizeof s, "Sleep off");
    cw = text_w(14, s) + 20;
    round_rect(cx, cy, cw, 24, 12, C_PANEL2);
    text(cx + 10, cy + 4, 14, sleep_end_t > 0 || sleep_chapter ? C_WARN : C_TEXT, s);
    cx += cw + 8;
    snprintf(s, sizeof s, "Vol %d%%", player_volume());
    cw = text_w(14, s) + 20;
    round_rect(cx, cy, cw, 24, 12, C_PANEL2);
    text(cx + 10, cy + 4, 14, player_volume() > 100 ? C_WARN : C_TEXT, s);
    if (sub_state != SUB_NONE) { /* subtitles available: CC chip, lit when shown */
        cx += cw + 8;
        snprintf(s, sizeof s, "CC  %s", bind_str(F_SUBS));
        cw = text_w(14, s) + 20;
        round_rect(cx, cy, cw, 24, 12, set_submode ? C_ACCENT : C_PANEL2);
        text(cx + 10, cy + 4, 14, set_submode ? C_BG : C_TEXT, s);
    }
    if (locked) { cx += cw + 8; round_rect(cx, cy, 80, 24, 12, C_BAD); text(cx + 10, cy + 4, 14, C_TEXT, "LOCKED"); }

    char back[24], fwd[24];
    snprintf(back, sizeof back, "-%ds", set_skip_back);
    snprintf(fwd, sizeof fwd, "+%ds", set_skip_fwd);
    const char *hp[] = { bind_str(F_PLAY), "Play/Pause", bind_str(F_SKIPB), back, bind_str(F_SKIPF), fwd, bind_str(F_PREVCH), "Chapter", bind_str(F_SPEED), "Speed", bind_str(F_SLEEP), "Sleep", "MENU", "More", NULL };
    hints(hp);
}

/* speed + sleep pickers */
static const int sleep_opts[] = { 0, 5, 10, 15, 20, 30, 45, 60, 90, -1 }; /* -1 = end of chapter */
#define NSLEEP 10

static void draw_overlay_box(int w, int h, const char *title, int *ox, int *oy)
{
    tint(0, 0, W, H, 0xFF000000u, 150);
    int x = (W - w) / 2, y = (H - h) / 2;
    round_rect(x, y, w, h, 10, C_PANEL2);
    text(x + 18, y + 12, 19, C_TEXT, title);
    *ox = x;
    *oy = y;
}

static void draw_speed(void)
{
    int x, y;
    draw_overlay_box(400, 190, "Playback speed", &x, &y);
    char s[32];
    snprintf(s, sizeof s, "%.2fx", player_speed());
    text_c(x + 200, y + 50, 40, C_ACCENT, s);
    bar(x + 30, y + 110, 340, 6, (player_speed() - 0.5) / 2.5, C_ACCENT, C_LINE);
    text(x + 30, y + 124, 13, C_DIM, "0.5x");
    text(x + 340, y + 124, 13, C_DIM, "3.0x");
    text_c(x + 200, y + 150, 14, C_DIM, "LEFT/RIGHT 0.05  -  L1/R1 0.25  -  Y reset  -  A/B close");
}

static void draw_sleep(void)
{
    int x, y;
    draw_overlay_box(300, 64 + NSLEEP * 30, "Sleep timer", &x, &y);
    for (int i = 0; i < NSLEEP; i++) {
        int yy = y + 46 + i * 30;
        if (i == sleep_sel) round_rect(x + 10, yy - 2, 280, 28, 6, C_SEL);
        char s[64];
        if (sleep_opts[i] == 0) snprintf(s, sizeof s, "Off");
        else if (sleep_opts[i] < 0) snprintf(s, sizeof s, "End of chapter");
        else snprintf(s, sizeof s, "%d minutes", sleep_opts[i]);
        text(x + 24, yy + 2, 16, C_TEXT, s);
    }
}

/* ---------------------------------------------------------------- chapters */

static void draw_chapters(void)
{
    fill(0, 0, W, H, C_BG);
    top_bar("Chapters");
    book_detail *src = &NP; /* chapters of the playing book, or of the book page */
    int from_book = prev_screen == SC_BOOK && screen == SC_CHAPTERS && !(np_have && !strcmp(NP.b.id, D.b.id) && !strcmp(NP.b.path, D.b.path));
    if (from_book) src = &D;
    int y0 = 42, rowh = 34, vis = (H - 30 - y0) / rowh;
    int cur = from_book ? -1 : cur_chapter(player_pos());
    static int top;
    if (ch_sel < top) top = ch_sel;
    if (ch_sel >= top + vis) top = ch_sel - vis + 1;
    for (int i = top; i < src->nch && i < top + vis; i++) {
        int y = y0 + (i - top) * rowh;
        if (i == ch_sel) round_rect(8, y, W - 16, rowh - 2, 6, C_SEL);
        char s[32];
        fmt_hms(src->ch[i].start, s, sizeof s);
        text(20, y + 7, 15, i == cur ? C_ACCENT : C_DIM, s);
        text_fit_draw(110, y + 6, 16, i == cur ? C_ACCENT : C_TEXT, src->ch[i].title, W - 140 - 70);
        double len = src->ch[i].end - src->ch[i].start;
        if (len > 0) { fmt_hms(len, s, sizeof s); text(W - 20 - text_w(14, s), y + 8, 14, C_DIM, s); }
    }
    static const char *const hc[] = { "A", "Play chapter", "B", "Back", "L1/R1", "Page", NULL };
    hints(hc);
}

/* ---------------------------------------------------------------- keyboard */

static int kb_open, kb_r, kb_c, kb_shift, kb_mode; /* mode 0 text, 1 url, 2 password */
static char kb_title[64];
static char *kb_target;
static size_t kb_cap;
static void (*kb_done)(int ok);

static const char *kb_rows_lower[] = { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.@" };
static const char *kb_rows_upper[] = { "!#$%&*()+=", "QWERTYUIOP", "ASDFGHJKL'", "ZXCVBNM,?/" };
static const char *kb_special[] = { "Shift", "Space", "Del", "Done" };
static const char *kb_url[] = { "http://", "https://", ":13378", ".local", "/", ":" };
#define KB_SP_ROW 4
#define KB_URL_ROW 5

static void keyboard(const char *title, char *target, size_t cap, int mode, void (*done)(int))
{
    kb_open = 1;
    kb_r = 1;
    kb_c = 0;
    kb_shift = 0;
    kb_mode = mode;
    snprintf(kb_title, sizeof kb_title, "%s", title);
    kb_target = target;
    kb_cap = cap;
    kb_done = done;
}

static int kb_nrows(void) { return kb_mode == 1 ? 6 : 5; }
static int kb_ncols(int r) { return r < 4 ? 10 : r == KB_SP_ROW ? 4 : 6; }

static void kb_type(const char *s)
{
    size_t l = strlen(kb_target);
    if (l + strlen(s) < kb_cap) strcat(kb_target, s);
}

static void kb_backspace(void)
{
    size_t l = strlen(kb_target);
    while (l > 0) {
        l--;
        if (((unsigned char)kb_target[l] & 0xC0) != 0x80) break;
    }
    kb_target[l] = 0;
}

static void kb_press(void)
{
    if (kb_r < 4) {
        char s[2] = { (kb_shift ? kb_rows_upper : kb_rows_lower)[kb_r][kb_c], 0 };
        kb_type(s);
        return;
    }
    if (kb_r == KB_SP_ROW) {
        switch (kb_c) {
        case 0: kb_shift = !kb_shift; break;
        case 1: kb_type(" "); break;
        case 2: kb_backspace(); break;
        case 3: kb_open = 0; if (kb_done) kb_done(1); break;
        }
        return;
    }
    kb_type(kb_url[kb_c]);
}

static void draw_keyboard(void)
{
    tint(0, 0, W, H, 0xFF000000u, 170);
    int x0 = 20, y0 = 60, w = W - 40;
    round_rect(x0, y0, w, H - 100, 10, C_PANEL2);
    text(x0 + 16, y0 + 10, 17, C_DIM, kb_title);
    /* field */
    round_rect(x0 + 14, y0 + 36, w - 28, 38, 6, C_BG);
    char shown[1100];
    if (kb_mode == 2) {
        size_t l = strlen(kb_target), k = 0;
        for (size_t i = 0; i < l && k + 4 < sizeof shown; i++) {
            if (((unsigned char)kb_target[i] & 0xC0) == 0x80) continue;
            if (i + 1 == l || (i + 1 < l && ((unsigned char)kb_target[i + 1] & 0xC0) == 0x80 && strlen(kb_target + i) < 4)) shown[k++] = kb_target[i];
            else shown[k++] = '*';
        }
        shown[k] = 0;
        if (l) shown[k - 1] = kb_target[l - 1] & 0x80 ? '*' : kb_target[l - 1];
    } else snprintf(shown, sizeof shown, "%s", kb_target);
    /* show the end of long text */
    const char *vis = shown;
    while (text_w(18, vis) > w - 60 && *vis) vis++;
    int tx = text(x0 + 24, y0 + 44, 18, C_TEXT, vis);
    if ((SDL_GetTicks() / 500) % 2) fill(tx + 1, y0 + 44, 2, 20, C_ACCENT);
    int ky = y0 + 90;
    for (int r = 0; r < kb_nrows(); r++) {
        int nc = kb_ncols(r);
        int kw = (w - 28 - (nc - 1) * 6) / nc;
        for (int c = 0; c < nc; c++) {
            int kx = x0 + 14 + c * (kw + 6);
            int sel = r == kb_r && c == kb_c;
            round_rect(kx, ky, kw, 34, 6, sel ? C_ACCENT : C_LINE);
            char lab[16];
            if (r < 4) { lab[0] = (kb_shift ? kb_rows_upper : kb_rows_lower)[r][c]; lab[1] = 0; }
            else if (r == KB_SP_ROW) snprintf(lab, sizeof lab, "%s", c == 0 && kb_shift ? "SHIFT" : kb_special[c]);
            else snprintf(lab, sizeof lab, "%s", kb_url[c]);
            text_c(kx + kw / 2, ky + 7, 17, sel ? C_BG : C_TEXT, lab);
        }
        ky += 40;
    }
    static const char *const hk[] = { "A", "Type", "B", "Delete", "X", "Space", "Y", "Shift", "START", "Done", "SELECT", "Cancel", NULL };
    hints(hk);
}

/* ---------------------------------------------------------------- login */

static void login_kb_done(int ok) { (void)ok; }

static void draw_login(void)
{
    fill(0, 0, W, H, C_BG);
    top_bar("Connect to Audiobookshelf");
    int y = 48;
    text_wrap(20, y, W - 40, 14, 19, C_DIM,
              "Enter your server address as you open it in a browser, e.g. 192.168.1.20:13378 or https://abs.example.com",
              2, 0);
    y += 46;
    const char *labels[] = { "Server address", lg_use_key ? "API key" : "Username", lg_use_key ? "" : "Password", "Log in",
                             lg_use_key ? "Use username + password instead" : "Use an API key instead" };
    for (int i = 0; i < 5; i++) {
        if (lg_use_key && i == 2) continue;
        int sel = i == lg_sel;
        if (i < 3) {
            text(24, y, 14, sel ? C_ACCENT : C_DIM, labels[i]);
            round_rect(20, y + 18, W - 40, 36, 6, sel ? C_SEL : C_PANEL);
            char v[1100];
            const char *src = i == 0 ? lg_server : i == 1 ? (lg_use_key ? lg_key : lg_user) : lg_pass;
            if (i == 2 || (i == 1 && lg_use_key && src[0])) {
                size_t l = strlen(src);
                if (l > 40) l = 40;
                memset(v, '*', l);
                v[l] = 0;
            } else snprintf(v, sizeof v, "%s", src);
            text_fit_draw(32, y + 26, 17, src[0] ? C_TEXT : C_DIM, src[0] ? v : "(press A to type)", W - 70);
            y += 62;
        } else if (i == 3) {
            y += 6;
            round_rect(20, y, 200, 40, 8, sel ? C_ACCENT : C_PANEL2);
            text_c(120, y + 10, 18, sel ? C_BG : C_TEXT, lg_busy ? "Connecting..." : "Log in");
            if (lg_busy) spinner(250, y + 20);
            y += 52;
        } else {
            if (sel) round_rect(16, y - 2, W - 32, 28, 6, C_SEL);
            text(24, y + 2, 15, C_DIM, labels[i]);
            y += 34;
        }
    }
    if (lg_msg[0]) text_wrap(20, y + 4, W - 40, 15, 20, strcmp(lg_msg, "Connected") ? C_WARN : C_GOOD, lg_msg, 3, 0);
    static const char *const hl[] = { "A", "Edit / select", "B", "Back", NULL };
    hints(hl);
}

/* ---------------------------------------------------------------- settings */

enum { ST_ACCOUNT, ST_THEME, ST_CONTROLS, ST_HELP, ST_SKIPB, ST_SKIPF, ST_REWIND, ST_SCREEN, ST_SYNC, ST_FOLDER, ST_ABOUT, ST_COUNT };
static int st_top;

static void draw_settings(void)
{
    fill(0, 0, W, H, C_BG);
    top_bar("Settings");
    int y = 46, vis = (H - 30 - 46) / 50;
    if (st_sel < st_top) st_top = st_sel;
    if (st_sel >= st_top + vis) st_top = st_sel - vis + 1;
    for (int i = st_top; i < ST_COUNT && i < st_top + vis; i++) {
        char lab[200], val[600];
        lab[0] = val[0] = 0;
        switch (i) {
        case ST_THEME: snprintf(lab, sizeof lab, "Theme"); snprintf(val, sizeof val, "<  %s  >", ui_pixel ? "8-bit look" : "Default"); break;
        case ST_CONTROLS: snprintf(lab, sizeof lab, "Controls"); snprintf(val, sizeof val, "Change buttons and combos  (RIGHT + B + A resets)"); break;
        case ST_HELP: snprintf(lab, sizeof lab, "Help"); snprintf(val, sizeof val, "All buttons and what they do"); break;
        case ST_ACCOUNT:
            snprintf(lab, sizeof lab, "Audiobookshelf");
            if (abs_logged_in()) snprintf(val, sizeof val, st_logout_confirm ? "Press A again to log out" : "%s @ %s  (A: log out)", abs_user(), abs_server());
            else snprintf(val, sizeof val, "Not connected (A: log in)");
            break;
        case ST_SKIPB: snprintf(lab, sizeof lab, "Skip back (%s)", bind_str(F_SKIPB)); snprintf(val, sizeof val, "< %d seconds >", set_skip_back); break;
        case ST_SKIPF: snprintf(lab, sizeof lab, "Skip forward (%s)", bind_str(F_SKIPF)); snprintf(val, sizeof val, "< %d seconds >", set_skip_fwd); break;
        case ST_REWIND:
            snprintf(lab, sizeof lab, "Rewind when resuming");
            if (set_rewind) snprintf(val, sizeof val, "< %d seconds >", set_rewind);
            else snprintf(val, sizeof val, "< off >");
            break;
        case ST_SCREEN:
            snprintf(lab, sizeof lab, "Screen off while playing");
            if (set_scroff) snprintf(val, sizeof val, "< after %d %s >", set_scroff >= 60 ? set_scroff / 60 : set_scroff,
                                         set_scroff >= 60 ? (set_scroff == 60 ? "minute" : "minutes") : "seconds");
            else snprintf(val, sizeof val, "< never >");
            break;
        case ST_SYNC: snprintf(lab, sizeof lab, "Sync offline progress now"); snprintf(val, sizeof val, "Sends progress of downloaded books"); break;
        case ST_FOLDER: snprintf(lab, sizeof lab, "Downloads folder"); snprintf(val, sizeof val, "%s", local_dl_root()); break;
        case ST_ABOUT: snprintf(lab, sizeof lab, "About"); snprintf(val, sizeof val, "Audiobooks %s - FFmpeg (LGPL), Sonic (Apache 2.0)", VERSION); break;
        }
        int sel = i == st_sel;
        if (sel) round_rect(8, y, W - 16, 46, 6, C_SEL);
        text(20, y + 4, 17, C_TEXT, lab);
        text_fit_draw(20, y + 26, 14, sel ? C_ACCENT : C_DIM, val, W - 50);
        y += 50;
    }
    static const char *const hs[] = { "A", "Select", "LEFT/RIGHT", "Change", "B", "Back", NULL };
    hints(hs);
}

/* ---------------------------------------------------------------- controls */

static unsigned held_mask(void);
static void list_move(int *sel, int n, int d, int repeat);
static int ctl_sel, ctl_top;
static int cap_on, cap_f, cap_any;
static unsigned cap_mask, cap_ignore;
static Uint32 cap_start;

/* rows: -1 "In the player" header, -2 "Everywhere" header, F_* functions, F_COUNT = reset all */
static int ctl_rows[F_COUNT + 3], nctl_rows;
static void build_ctl_rows(void)
{
    nctl_rows = 0;
    ctl_rows[nctl_rows++] = -1;
    for (int f = 0; f < F_FIRST_GLOBAL; f++) ctl_rows[nctl_rows++] = f;
    ctl_rows[nctl_rows++] = -2;
    for (int f = F_FIRST_GLOBAL; f < F_COUNT; f++) ctl_rows[nctl_rows++] = f;
    ctl_rows[nctl_rows++] = F_COUNT;
}

static void draw_controls(void)
{
    build_ctl_rows();
    fill(0, 0, W, H, C_BG);
    top_bar("Controls");
    int rh = 31, y0 = 42, vis = (H - 30 - y0 - 4) / rh;
    if (ctl_sel < ctl_top) ctl_top = ctl_sel > 0 && ctl_rows[ctl_sel - 1] < 0 ? ctl_sel - 1 : ctl_sel;
    if (ctl_sel >= ctl_top + vis) ctl_top = ctl_sel - vis + 1;
    for (int i = ctl_top; i < nctl_rows && i < ctl_top + vis; i++) {
        int r = ctl_rows[i], y = y0 + (i - ctl_top) * rh;
        if (r < 0) {
            text(16, y + 9, 14, C_ACCENT, r == -1 ? "IN THE PLAYER" : "EVERYWHERE");
            continue;
        }
        int sel = i == ctl_sel;
        if (sel) round_rect(8, y, W - 16, rh - 2, 6, C_SEL);
        if (r == F_COUNT) { text(24, y + 5, 16, C_WARN, "Reset all to default   (or hold RIGHT + B + A)"); continue; }
        text(24, y + 5, 16, C_TEXT, fdefs[r].label);
        const char *v = bind_str(r);
        text(W - 24 - text_w(15, v), y + 6, 15, kbind[r] == fdefs[r].def ? C_DIM : C_ACCENT, v);
    }
    if (cap_on) {
        if (!cap_any && SDL_GetTicks() - cap_start > 6000) { cap_on = 0; toast("Not changed"); }
        int bw = 460, bh = 170, x = (W - bw) / 2, y = 130;
        round_rect(x, y, bw, bh, 10, C_PANEL2);
        frame(x, y, bw, bh, C_ACCENT);
        char t[160], now[80];
        snprintf(t, sizeof t, "New button for: %s", fdefs[cap_f].label);
        text_c(W / 2, y + 16, 18, C_TEXT, t);
        text_c(W / 2, y + 48, 14, C_DIM, "Hold one button or a combo (up to 3), then let go");
        mask_str(cap_mask, now, sizeof now);
        text_c(W / 2, y + 82, 22, C_ACCENT, cap_any ? now : "...");
        snprintf(t, sizeof t, "Now: %s", bind_str(cap_f));
        text_c(W / 2, y + 122, 14, C_DIM, t);
        if (!cap_any) {
            snprintf(t, sizeof t, "Cancels in %d s if nothing is pressed", 6 - (int)((SDL_GetTicks() - cap_start) / 1000));
            text_c(W / 2, y + 142, 13, C_DIM, t);
        }
    }
    static const char *const hc[] = { "A", "Change", "Y", "Default", "B", "Back", "R+B+A", "Reset all", NULL };
    hints(hc);
}

static void capture_press(void) /* LOCK held, a button went down while capturing */
{
    cap_mask |= held_mask() & ~cap_ignore;
    if (cap_mask) cap_any = 1;
}

static void capture_finish(void) /* LOCK held, all buttons released */
{
    unsigned m = cap_mask;
    int f = cap_f;
    cap_mask = 0;
    cap_any = 0;
    cap_start = SDL_GetTicks();
    if (popcnt(m) > 3) { toast("Up to 3 buttons - try again"); return; }
    if (is_global(f) && popcnt(m) == 1 && m != BIT(A_SELECT) && m != BIT(A_MENU)) {
        toast("This one needs a combo, e.g. SELECT + a button");
        return;
    }
    if (!is_global(f) && m == BIT(A_B)) { toast("B is always Back - pick another"); return; }
    cap_on = 0;
    if (m == kbind[f]) { toast("Not changed"); return; }
    int swapped = -1;
    for (int g = 0; g < F_COUNT; g++)
        if (g != f && kbind[g] == m) { kbind[g] = kbind[f]; swapped = g; } /* taken: swap */
    kbind[f] = m;
    controls_save();
    if (swapped >= 0) toast("Swapped: \"%s\" is now %s", fdefs[swapped].label, bind_str(swapped));
    else toast("%s: %s", fdefs[f].label, bind_str(f));
}

static void controls_action(int a, int repeat)
{
    build_ctl_rows();
    switch (a) {
    case A_UP: do list_move(&ctl_sel, nctl_rows, -1, repeat); while (ctl_rows[ctl_sel] < 0); break;
    case A_DOWN: do list_move(&ctl_sel, nctl_rows, 1, repeat); while (ctl_rows[ctl_sel] < 0); break;
    case A_B: if (!repeat) screen = SC_SETTINGS; break;
    case A_Y:
        if (!repeat && ctl_rows[ctl_sel] >= 0 && ctl_rows[ctl_sel] < F_COUNT) {
            int f = ctl_rows[ctl_sel];
            for (int g = 0; g < F_COUNT; g++)
                if (g != f && kbind[g] == fdefs[f].def) kbind[g] = kbind[f]; /* whoever had it gets ours */
            kbind[f] = fdefs[f].def;
            controls_save();
            toast("%s: back to %s", fdefs[f].label, bind_str(f));
        }
        break;
    case A_A:
        if (repeat) break;
        if (ctl_rows[ctl_sel] == F_COUNT) { controls_defaults(); controls_save(); toast("Controls reset to default"); break; }
        cap_on = 1;
        cap_f = ctl_rows[ctl_sel];
        cap_mask = 0;
        cap_any = 0;
        cap_ignore = held_mask(); /* the A that opened this */
        cap_start = SDL_GetTicks();
        break;
    }
}

/* ---------------------------------------------------------------- help */

static int help_scroll, help_prev = SC_SETTINGS;

static void draw_help(void)
{
    fill(0, 0, W, H, C_BG);
    top_bar("Help");
    /* rows: "#Header", "label|keys", or plain text */
    char rows[64][200];
    int n = 0;
#define HROW(...) snprintf(rows[n++], sizeof rows[0], __VA_ARGS__)
    HROW("#BROWSING");
    HROW("Move|D-pad");
    HROW("Open / select|A");
    HROW("Back|B");
    HROW("Play the selected book|X");
    HROW("Search|Y");
    HROW("Library tabs|L1 / R1");
    HROW("Sort|START");
    HROW("Jump to next / previous letter|L2 / R2");
    HROW("#IN THE PLAYER");
    for (int f = 0; f < F_FIRST_GLOBAL; f++) HROW("%s|%s", fdefs[f].label, bind_str(f));
    HROW("Back|B");
    HROW("#EVERYWHERE");
    for (int f = F_FIRST_GLOBAL; f < F_COUNT; f++) HROW("%s|%s", fdefs[f].label, bind_str(f));
    HROW("Volume|VOL+ / VOL-");
    HROW("Reset all buttons to default|RIGHT + B + A");
    HROW("#TIPS");
    HROW("Change buttons in Settings > Controls (combos up to 3 buttons).");
    HROW("Subtitles: .srt / .vtt / .lrc files next to the audio files.");
    HROW("Books with subtitles show CC. Downloads keep them.");
    HROW("Download a book (book page) to listen without Wi-Fi;");
    HROW("progress is sent to the server when it is back.");
#undef HROW
    int y0 = 44, rh = 26, vis = (H - 30 - y0) / rh;
    if (help_scroll > n - vis) help_scroll = n - vis;
    if (help_scroll < 0) help_scroll = 0;
    for (int i = help_scroll; i < n && i < help_scroll + vis; i++) {
        int y = y0 + (i - help_scroll) * rh;
        char *r = rows[i];
        if (r[0] == '#') { text(16, y + 6, 14, C_ACCENT, r + 1); continue; }
        char *bar_ = strchr(r, '|');
        if (!bar_) { text(24, y + 4, 14, C_DIM, r); continue; }
        *bar_ = 0;
        text(24, y + 3, 16, C_TEXT, r);
        text(W - 24 - text_w(15, bar_ + 1), y + 4, 15, C_ACCENT, bar_ + 1);
    }
    if (n > vis) { /* scroll bar */
        int th = vis * rh, bh = th * vis / n, by = y0 + (th - bh) * help_scroll / (n - vis);
        fill(W - 5, y0, 3, th, C_PANEL);
        fill(W - 5, by, 3, bh, C_DIM);
    }
    static const char *const hh[] = { "UP/DOWN", "Scroll", "B", "Back", NULL };
    hints(hh);
}

static void help_action(int a, int repeat)
{
    if (a == A_UP || a == A_L1) help_scroll -= a == A_L1 ? 8 : 1;
    else if (a == A_DOWN || a == A_R1) help_scroll += a == A_R1 ? 8 : 1;
    else if (a == A_B && !repeat) screen = help_prev;
}

/* ---------------------------------------------------------------- menu */

enum { M_PLAYER, M_HOME, M_CHAPTERS, M_SPEED, M_SLEEP, M_SCREEN, M_LOCK, M_SETTINGS, M_HELP, M_EXIT, M_COUNT };
static const char *menu_labels[] = { "Now playing", "Home", "Chapters", "Playback speed", "Sleep timer", "Screen off",
                                     "Lock buttons", "Settings", "Help", "Exit" };
static const int menu_func[] = { F_TOGGLE, -1, F_CHAPTERS, F_SPEED, F_SLEEP, F_SCREEN, F_LOCKBTN, -1, -1, F_EXIT };

static void draw_menu(void)
{
    int x, y;
    draw_overlay_box(380, 50 + M_COUNT * 30, "Menu", &x, &y);
    for (int i = 0; i < M_COUNT; i++) {
        int yy = y + 44 + i * 30;
        if (i == menu_sel) round_rect(x + 10, yy - 2, 360, 28, 6, C_SEL);
        text(x + 24, yy + 2, 16, (i <= M_SLEEP && i != M_HOME && !np_have) ? C_DIM : C_TEXT, menu_labels[i]);
        if (menu_func[i] >= 0) { /* the button for it, as set in Controls */
            const char *k = bind_str(menu_func[i]);
            text(x + 366 - text_w(13, k), yy + 4, 13, C_DIM, k);
        }
    }
}

/* ---------------------------------------------------------------- frame */

static void draw(void)
{
    switch (screen) {
    case SC_HOME: draw_home(); break;
    case SC_LIST: draw_list(); break;
    case SC_BOOK: draw_book(); break;
    case SC_PLAYER: draw_player(); break;
    case SC_CHAPTERS: draw_chapters(); break;
    case SC_SETTINGS: draw_settings(); break;
    case SC_LOGIN: draw_login(); break;
    case SC_CONTROLS: draw_controls(); break;
    case SC_HELP: draw_help(); break;
    }
    if (speed_open) draw_speed();
    if (sleep_open) draw_sleep();
    if (menu_open) draw_menu();
    if (kb_open) draw_keyboard();
    char tmsg[200];
    pthread_mutex_lock(&toast_m);
    int show = toast_msg[0] && SDL_GetTicks() < toast_until;
    snprintf(tmsg, sizeof tmsg, "%s", toast_msg);
    pthread_mutex_unlock(&toast_m);
    if (show) {
        int tw = text_w(16, tmsg) + 32;
        if (tw > W - 20) tw = W - 20;
        int x = (W - tw) / 2, y = H - 30 - 54 - 50;
        round_rect(x, y, tw, 36, 18, 0xFF2A3A4Au);
        text_fit_draw(x + 16, y + 9, 16, C_TEXT, tmsg, tw - 32);
    }
    if (ui_pixel) /* 8-bit look: faint CRT scanlines */
        for (int y = 1; y < H; y += 2) {
            uint32_t *p = fb + y * W;
            for (int x = 0; x < W; x++) {
                uint32_t v = p[x];
                p[x] = 0xFF000000u | ((((v >> 16) & 255) * 7 / 8) << 16) | ((((v >> 8) & 255) * 7 / 8) << 8) | ((v & 255) * 7 / 8);
            }
        }
}

/* ================================================================ input */

static int pressed[A_COUNT];
static unsigned used_mask; /* buttons that were part of a combo while held (no single action on release) */
static unsigned defer_mask; /* presses waiting for their release */
static Uint32 held_since[A_COUNT], last_rep[A_COUNT];

/* buttons.cfg: "a=0" lines override the joystick button numbers (other handhelds / firmwares) */
static void load_buttons(void)
{
    char p[600], line[128];
    snprintf(p, sizeof p, "%s/buttons.cfg", app_dir);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        for (int a = 0; a < A_COUNT; a++)
            if (!strcmp(line, btn_names[a])) btn_map[a] = atoi(eq + 1);
    }
    if (f) fclose(f);
}

static void list_move(int *sel, int n, int d, int repeat)
{
    if (n <= 0) { *sel = 0; return; }
    int s = *sel + d;
    if (s < 0) s = repeat || d < -1 ? 0 : n - 1;
    if (s >= n) s = repeat || d > 1 ? n - 1 : 0;
    *sel = s;
}

static void vol_step(int d)
{
    int v = player_volume() + d;
    if (v < 0) v = 0;
    if (v > 150) v = 150;
    player_set_volume(v);
    set_volume = v;
    toast("Volume %d%%%s", v, v > 100 ? " (boost)" : "");
}

static void open_search(void);

static void home_action(int a, int repeat)
{
    build_home_rows();
    hrow *h = &hrows[home_row];
    switch (a) {
    case A_UP: list_move(&home_row, nhrows, -1, repeat); break;
    case A_DOWN: list_move(&home_row, nhrows, 1, repeat); break;
    case A_LEFT: if (h->kind == HR_CONT && home_col > 0) home_col--; break;
    case A_RIGHT: if (h->kind == HR_CONT && home_col < ncont - 1) home_col++; break;
    case A_A:
    case A_X:
        if (repeat) break;
        if (h->kind == HR_CONT && home_col < ncont) {
            if (a == A_X) play_book(&cont[home_col], 0, -1);
            else open_book(&cont[home_col]);
        } else if (h->kind == HR_LIB) {
            open_list(L_LIB, libs[h->idx].id, libs[h->idx].name, NULL);
        } else if (h->kind == HR_LOCAL) {
            open_list(L_LOCAL, NULL, "On this device", NULL);
        } else if (h->kind == HR_SEARCH) {
            open_search();
        } else if (h->kind == HR_LOGIN) {
            screen = SC_LOGIN;
            lg_sel = lg_server[0] ? 1 : 0;
            lg_msg[0] = 0;
        } else if (h->kind == HR_SETTINGS) {
            screen = SC_SETTINGS;
            st_sel = 0;
            st_logout_confirm = 0;
        }
        break;
    case A_Y:
        if (!repeat && nlibs) open_search();
        break;
    case A_START:
        if (!repeat) { home_loading = 1; post_simple(J_PUSH); }
        break;
    }
}

static char search_q[128];
static char kb_search_buf[128];
static void search_kb_done(int ok)
{
    if (!ok || !kb_search_buf[0]) return;
    snprintf(search_q, sizeof search_q, "%s", kb_search_buf);
    if (screen == SC_LIST) { /* search this library, B comes back here */
        char lb[64];
        snprintf(lb, sizeof lb, "%s", L.lib);
        list_push();
        L.kind = L_SEARCH;
        snprintf(L.lib, sizeof L.lib, "%s", lb);
        snprintf(L.title, sizeof L.title, "Search");
        snprintf(L.query, sizeof L.query, "%s", search_q);
        list_post();
    } else open_list(L_SEARCH, nlibs == 1 ? libs[0].id : "", "Search", search_q); /* all libraries */
}

static void open_search(void)
{
    kb_search_buf[0] = 0;
    const char *t = "Search all libraries (title, author, series)";
    if (screen == SC_LIST && L.lib[0]) {
        static char tt[64];
        snprintf(tt, sizeof tt, "Search %.40s", L.kind == L_LIB ? L.title : "this library");
        t = tt;
    }
    keyboard(t, kb_search_buf, sizeof kb_search_buf, 0, search_kb_done);
}

/* A on an entry: book details, or the books of a series / author / collection */
static void open_entry(const book *b)
{
    if (b->kind == BK_BOOK) open_book(b);
    else open_entity(b);
}

static int first_letter(const char *s)
{
    if (!strncasecmp(s, "the ", 4)) s += 4;
    int c = (unsigned char)s[0];
    if (c >= 'a' && c <= 'z') c -= 32;
    return c >= 'A' && c <= 'Z' ? c : '#';
}

/* L2/R2: next / previous first letter when sorted by name, else 50 entries */
static void list_jump(int dir)
{
    int by_name = (L.kind == L_LIB && ((L.tab == T_BOOKS && set_sort == 0) || (L.tab == T_SERIES && set_ssort == 0) ||
                                       (L.tab == T_AUTHORS && set_asort == 0))) ||
                  (L.kind == L_LOCAL && set_sort == 0);
    if (!L.n) return;
    if (!by_name) { list_move(&L.sel, L.n, dir * 50, 1); return; }
    int cur = first_letter(L.items[L.sel].title), i = L.sel;
    if (dir > 0) {
        while (i < L.n - 1 && first_letter(L.items[i].title) == cur) i++;
        if (first_letter(L.items[i].title) == cur && !L.done) { list_move(&L.sel, L.n, 50, 1); return; } /* not loaded yet */
    } else {
        while (i > 0 && first_letter(L.items[i - 1].title) == cur) i--; /* start of this letter */
        if (i == L.sel && i > 0) { /* already there: start of the previous letter */
            int p = first_letter(L.items[i - 1].title);
            while (i > 0 && first_letter(L.items[i - 1].title) == p) i--;
        }
    }
    L.sel = i;
    toast("%c", first_letter(L.items[i].title));
}

static void shelves_action(int a, int repeat)
{
    abs_shelf *s = L.nsh ? &L.sh[L.sh_row] : NULL;
    int *col = &L.sh_col[L.sh_row];
    switch (a) {
    case A_UP: list_move(&L.sh_row, L.nsh, -1, repeat); break;
    case A_DOWN: list_move(&L.sh_row, L.nsh, 1, repeat); break;
    case A_LEFT: if (s && *col > 0) (*col)--; break;
    case A_RIGHT: if (s && *col < s->n - 1) (*col)++; break;
    case A_A:
    case A_X:
        if (repeat || !s || *col >= s->n) break;
        if (a == A_X && s->items[*col].kind == BK_BOOK) play_book(&s->items[*col], 0, -1);
        else open_entry(&s->items[*col]);
        break;
    }
}

static void list_action(int a, int repeat)
{
    if (L.kind == L_LIB && (a == A_L1 || a == A_R1)) { /* tabs */
        L.tab = (L.tab + (a == A_R1 ? 1 : T_COUNT - 1)) % T_COUNT;
        set_libtab = L.tab;
        settings_save();
        list_reload();
        return;
    }
    if (a == A_B) {
        if (!repeat && !list_pop()) screen = SC_HOME;
        return;
    }
    if (a == A_Y) {
        if (!repeat && L.kind != L_LOCAL && nlibs) open_search();
        return;
    }
    if (L.kind == L_LIB && L.tab == T_HOME) { shelves_action(a, repeat); return; }
    switch (a) {
    case A_UP: list_move(&L.sel, L.n, -1, repeat); break;
    case A_DOWN: list_move(&L.sel, L.n, 1, repeat); break;
    case A_L1: case A_LEFT: list_move(&L.sel, L.n, -6, 1); break;
    case A_R1: case A_RIGHT: list_move(&L.sel, L.n, 6, 1); break;
    case A_L2: case A_R2: list_jump(a == A_R2 ? 1 : -1); break;
    case A_A: if (!repeat && L.sel < L.n) open_entry(&L.items[L.sel]); break;
    case A_X:
        if (repeat || L.sel >= L.n) break;
        if (L.items[L.sel].kind == BK_BOOK) play_book(&L.items[L.sel], 0, -1);
        else open_entity(&L.items[L.sel]);
        break;
    case A_START:
        if (repeat) break;
        if (L.kind == L_LOCAL) {
            set_sort = set_sort == 0 ? 1 : 0;
            toast("Sorted by %s", sort_names[set_sort]);
        } else if (L.kind == L_LIB && L.tab == T_BOOKS) {
            set_sort = (set_sort + 1) % 4;
            toast("Sorted by %s", sort_names[set_sort]);
        } else if (L.kind == L_LIB && L.tab == T_SERIES) {
            set_ssort = (set_ssort + 1) % 3;
            toast("Sorted by %s", ssort_names[set_ssort]);
        } else if (L.kind == L_LIB && L.tab == T_AUTHORS) {
            set_asort = !set_asort;
            toast("Sorted by %s", asort_names[set_asort]);
        } else break;
        settings_save();
        list_reload();
        break;
    }
}

static void book_action(int a, int repeat)
{
    if (desc_open) {
        if (a == A_DOWN || a == A_R1) desc_scroll += a == A_R1 ? 8 : 1;
        else if (a == A_UP || a == A_L1) { desc_scroll -= a == A_L1 ? 8 : 1; if (desc_scroll < 0) desc_scroll = 0; }
        else if ((a == A_B || a == A_Y) && !repeat) desc_open = 0;
        return;
    }
    build_book_actions();
    switch (a) {
    case A_UP: list_move(&d_sel, nbacts, -1, repeat); break;
    case A_DOWN: list_move(&d_sel, nbacts, 1, repeat); break;
    case A_B: if (!repeat) screen = prev_screen == SC_BOOK || prev_screen == SC_PLAYER ? SC_HOME : prev_screen; break;
    case A_Y: if (!repeat && D.desc[0]) { desc_open = 1; desc_scroll = 0; } break;
    case A_X: if (!repeat && !d_loading) play_book(&D.b, 0, -1); break;
    case A_A:
        if (repeat || d_loading) break;
        switch (bacts[d_sel]) {
        case BA_PLAY: play_book(&D.b, 0, -1); break;
        case BA_RESTART: play_book(&D.b, 1, -1); break;
        case BA_CHAPTERS: ch_sel = 0; prev_screen = SC_BOOK; screen = SC_CHAPTERS; break;
        case BA_SERIES: {
            book e;
            memset(&e, 0, sizeof e);
            e.kind = BK_SERIES;
            snprintf(e.id, sizeof e.id, "%s", D.series_id);
            snprintf(e.title, sizeof e.title, "%s", D.series_name);
            snprintf(e.lib, sizeof e.lib, "%s", D.b.lib);
            open_entity(&e);
            break;
        }
        case BA_FINISH:
            D.b.finished = !D.b.finished;
            if (D.b.finished) D.b.cur = D.b.dur;
            else D.b.cur = 0;
            mark_finished(&D.b, D.b.dur, D.b.finished);
            break;
        case BA_DOWNLOAD:
            if (D.b.path[0]) {
                static Uint32 confirm;
                if (SDL_GetTicks() - confirm > 3000) { confirm = SDL_GetTicks(); toast("Press A again to delete it from the SD card"); break; }
                confirm = 0;
                if (np_have && !strcmp(NP.b.path, D.b.path)) { player_close(); np_have = 0; }
                job j;
                memset(&j, 0, sizeof j);
                j.type = J_DELETE;
                snprintf(j.s1, sizeof j.s1, "%s", D.b.path);
                post(&j);
                D.b.path[0] = 0;
                if (!D.b.id[0]) screen = SC_HOME;
            } else if (D.b.id[0]) {
                int ds = dl_state(D.b.id, NULL, NULL, 0);
                if (ds == DL_RUNNING || ds == DL_QUEUED) { dl_cancel(D.b.id); toast("Download cancelled"); }
                else { dl_queue(D.b.id, D.b.title); toast("Downloading \"%s\"", D.b.title); }
            }
            break;
        }
        break;
    }
}

static void player_func(int f, int repeat);
static void player_action(int a, int repeat)
{
    if (speed_open) {
        double s = player_speed();
        if (a == A_LEFT) player_set_speed(s - 0.05);
        else if (a == A_RIGHT) player_set_speed(s + 0.05);
        else if (a == A_L1) player_set_speed(s - 0.25);
        else if (a == A_R1) player_set_speed(s + 0.25);
        else if (a == A_Y) player_set_speed(1.0);
        else if ((a == A_A || a == A_B || a == A_X) && !repeat) speed_open = 0;
        set_speed = player_speed();
        if (!speed_open) settings_save();
        return;
    }
    if (sleep_open) {
        if (a == A_UP) list_move(&sleep_sel, NSLEEP, -1, repeat);
        else if (a == A_DOWN) list_move(&sleep_sel, NSLEEP, 1, repeat);
        else if (a == A_B && !repeat) sleep_open = 0;
        else if (a == A_A && !repeat) {
            int o = sleep_opts[sleep_sel];
            sleep_chapter = o < 0;
            sleep_ch_idx = cur_chapter(player_pos());
            sleep_end_t = o > 0 ? SDL_GetTicks() / 1000.0 + o * 60 : 0;
            player_set_fade(256);
            sleep_open = 0;
            if (o == 0) toast("Sleep timer off");
            else if (o < 0) toast("Pausing at the end of this chapter");
            else toast("Pausing in %d minutes", o);
        }
        return;
    }
    if (!np_have && !np_loading) { if (a == A_B && !repeat) screen = SC_HOME; return; }
    if (a == A_B) { /* always Back */
        if (!repeat) screen = prev_screen == SC_PLAYER || prev_screen == SC_CHAPTERS ? SC_HOME : prev_screen;
        return;
    }
    for (int f = 0; f < F_FIRST_GLOBAL; f++)
        if (kbind[f] == BIT(a)) { player_func(f, repeat); return; }
}

static void player_func(int f, int repeat)
{
    switch (f) {
    case F_PLAY: if (!repeat) toggle_pause(); break;
    case F_SKIPB: skip(-set_skip_back); break;
    case F_SKIPF: skip(set_skip_fwd); break;
    case F_BACK60: skip(-60); break;
    case F_FWD60: skip(60); break;
    case F_PREVCH: if (!repeat) chapter_jump(-1); break;
    case F_NEXTCH: if (!repeat) chapter_jump(1); break;
    case F_VOLUP: vol_step(5); break;
    case F_VOLDN: vol_step(-5); break;
    case F_SPEED: if (!repeat) speed_open = 1; break;
    case F_SLEEP: if (!repeat) { sleep_open = 1; sleep_sel = 0; } break;
    case F_CHAPTERS:
        if (!repeat && NP.nch > 0) { ch_sel = cur_chapter(player_pos()); if (ch_sel < 0) ch_sel = 0; prev_screen = SC_PLAYER; screen = SC_CHAPTERS; }
        break;
    }
}

static void chapters_action(int a, int repeat)
{
    int from_book = prev_screen == SC_BOOK && !(np_have && !strcmp(NP.b.id, D.b.id) && !strcmp(NP.b.path, D.b.path));
    book_detail *src = from_book ? &D : &NP;
    switch (a) {
    case A_UP: list_move(&ch_sel, src->nch, -1, repeat); break;
    case A_DOWN: list_move(&ch_sel, src->nch, 1, repeat); break;
    case A_L1: case A_LEFT: list_move(&ch_sel, src->nch, -10, 1); break;
    case A_R1: case A_RIGHT: list_move(&ch_sel, src->nch, 10, 1); break;
    case A_B: if (!repeat) screen = prev_screen; break;
    case A_A:
        if (repeat || ch_sel >= src->nch) break;
        if (from_book) play_book(&D.b, 0, src->ch[ch_sel].start);
        else {
            player_seek(NP.ch[ch_sel].start);
            if (player_state() == PS_PAUSED) player_pause(0);
            screen = SC_PLAYER;
        }
        break;
    }
}

static void login_action(int a, int repeat)
{
    if (repeat && a != A_UP && a != A_DOWN) return;
    int skip2 = lg_use_key;
    switch (a) {
    case A_UP: do { list_move(&lg_sel, 5, -1, 0); } while (skip2 && lg_sel == 2); break;
    case A_DOWN: do { list_move(&lg_sel, 5, 1, 0); } while (skip2 && lg_sel == 2); break;
    case A_B: screen = SC_HOME; break;
    case A_A:
        if (lg_busy) break;
        if (lg_sel == 0) keyboard("Server address", lg_server, sizeof lg_server, 1, login_kb_done);
        else if (lg_sel == 1 && lg_use_key) keyboard("API key", lg_key, sizeof lg_key, 0, login_kb_done);
        else if (lg_sel == 1) keyboard("Username", lg_user, sizeof lg_user, 0, login_kb_done);
        else if (lg_sel == 2) keyboard("Password", lg_pass, sizeof lg_pass, 2, login_kb_done);
        else if (lg_sel == 3) {
            if (!lg_server[0]) { snprintf(lg_msg, sizeof lg_msg, "Enter the server address first"); break; }
            if (!lg_use_key && !lg_user[0]) { snprintf(lg_msg, sizeof lg_msg, "Enter your username"); break; }
            if (lg_use_key && !lg_key[0]) { snprintf(lg_msg, sizeof lg_msg, "Enter the API key"); break; }
            lg_busy = 1;
            snprintf(lg_msg, sizeof lg_msg, "Connecting to %s ...", lg_server);
            job j;
            memset(&j, 0, sizeof j);
            j.type = J_LOGIN;
            snprintf(j.s1, sizeof j.s1, "%s", lg_use_key ? lg_key : lg_pass);
            snprintf(j.s2, sizeof j.s2, "%s", lg_server);
            snprintf(j.s3, sizeof j.s3, "%s", lg_user);
            post(&j);
        } else {
            lg_use_key = !lg_use_key;
            lg_msg[0] = 0;
        }
        break;
    }
}

static int cycle(const int *opts, int n, int cur, int d)
{
    int i = 0;
    while (i < n && opts[i] != cur) i++;
    if (i == n) i = 0;
    i = (i + d + n) % n;
    return opts[i];
}

static void settings_action(int a, int repeat)
{
    int d = a == A_LEFT ? -1 : a == A_RIGHT ? 1 : 0;
    switch (a) {
    case A_UP: list_move(&st_sel, ST_COUNT, -1, repeat); st_logout_confirm = 0; return;
    case A_DOWN: list_move(&st_sel, ST_COUNT, 1, repeat); st_logout_confirm = 0; return;
    case A_B: if (!repeat) screen = SC_HOME; return;
    }
    if (repeat) return;
    if (a == A_A && st_sel == ST_ACCOUNT) {
        if (!abs_logged_in()) {
            screen = SC_LOGIN;
            snprintf(lg_server, sizeof lg_server, "%s", abs_server());
            snprintf(lg_user, sizeof lg_user, "%s", abs_user());
            lg_sel = lg_server[0] ? 2 : 0;
            lg_msg[0] = 0;
        } else if (!st_logout_confirm) st_logout_confirm = 1;
        else {
            if (np_have && !np_local) { sync_now(1); player_close(); np_have = 0; }
            snprintf(lg_server, sizeof lg_server, "%s", abs_server());
            snprintf(lg_user, sizeof lg_user, "%s", abs_user());
            abs_logout();
            st_logout_confirm = 0;
            nlibs = 0;
            ncont = 0;
            online = 0;
            toast("Logged out");
            post_simple(J_HOME);
        }
        return;
    }
    if (a == A_A && st_sel == ST_SYNC) { toast("Syncing progress..."); post_simple(J_PUSH); return; }
    if (a == A_A && st_sel == ST_CONTROLS) { screen = SC_CONTROLS; ctl_sel = 1; ctl_top = 0; return; }
    if (a == A_A && st_sel == ST_HELP) { help_prev = SC_SETTINGS; help_scroll = 0; screen = SC_HELP; return; }
    if (st_sel == ST_THEME && (a == A_A || d)) { ui_pixel = !ui_pixel; settings_save(); return; }
    if (!d) return;
    switch (st_sel) {
    case ST_SKIPB: set_skip_back = cycle(skip_opts, 6, set_skip_back, d); break;
    case ST_SKIPF: set_skip_fwd = cycle(skip_opts, 6, set_skip_fwd, d); break;
    case ST_REWIND: set_rewind = cycle(rewind_opts, 6, set_rewind, d); break;
    case ST_SCREEN: set_scroff = cycle(screen_opts, 5, set_scroff, d); break;
    default: return;
    }
    settings_save();
}

static void menu_action(int a, int repeat)
{
    switch (a) {
    case A_UP: list_move(&menu_sel, M_COUNT, -1, repeat); return;
    case A_DOWN: list_move(&menu_sel, M_COUNT, 1, repeat); return;
    case A_B: case A_MENU: if (!repeat) menu_open = 0; return;
    case A_A: break;
    default: return;
    }
    if (repeat) return;
    menu_open = 0;
    switch (menu_sel) {
    case M_PLAYER: if (np_have || np_loading) screen = SC_PLAYER; break;
    case M_HOME: screen = SC_HOME; break;
    case M_CHAPTERS: if (np_have && NP.nch) { ch_sel = cur_chapter(player_pos()); prev_screen = SC_PLAYER; screen = SC_CHAPTERS; } break;
    case M_SPEED: if (np_have) { screen = SC_PLAYER; speed_open = 1; } break;
    case M_SLEEP: if (np_have) { screen = SC_PLAYER; sleep_open = 1; sleep_sel = 0; } break;
    case M_SCREEN: set_screen_off(1); break;
    case M_LOCK: locked = 1; toast("Buttons locked - %s unlocks", bind_str(F_LOCKBTN)); break;
    case M_SETTINGS: screen = SC_SETTINGS; st_sel = 0; st_logout_confirm = 0; break;
    case M_HELP: if (screen != SC_HELP) help_prev = screen; help_scroll = 0; screen = SC_HELP; break;
    case M_EXIT: quit = 1; break;
    }
}

static unsigned held_mask(void)
{
    unsigned m = 0;
    for (int a = 0; a < A_VOLUP; a++) if (pressed[a]) m |= BIT(a);
    return m;
}

/* player functions only count on the player screen without an overlay open */
static int player_ctx(void)
{
    return screen == SC_PLAYER && (np_have || np_loading) && !speed_open && !sleep_open && !menu_open && !kb_open;
}

/* the function bound to exactly these buttons here, -1 = none */
static int find_binding(unsigned m)
{
    if (!m) return -1;
    for (int f = F_FIRST_GLOBAL; f < F_COUNT; f++) if (kbind[f] == m) return f;
    if (player_ctx())
        for (int f = 0; f < F_FIRST_GLOBAL; f++) if (kbind[f] == m) return f;
    return -1;
}

/* a button with its own function that is also part of a combo acts on release */
static int deferred(int a)
{
    /* only modifier-style buttons wait; face buttons and the d-pad act at once */
    if (a != A_SELECT && a != A_MENU && a != A_START && a != A_L1 && a != A_R1 && a != A_L2 && a != A_R2) return 0;
    if (find_binding(BIT(a)) < 0) return 0;
    for (int f = 0; f < F_COUNT; f++) if (popcnt(kbind[f]) > 1 && (kbind[f] & BIT(a))) return 1;
    return 0;
}

static void global_func(int f) /* LOCK held */
{
    switch (f) {
    case F_TOGGLE:
        if (screen_off) set_screen_off(0);
        else if (!locked && !kb_open && !menu_open) {
            if (screen == SC_PLAYER) screen = SC_HOME;
            else if (np_have || np_loading) { prev_screen = screen; screen = SC_PLAYER; speed_open = sleep_open = 0; }
        }
        break;
    case F_MENU:
        if (locked || screen_off || kb_open) break;
        if (menu_open) menu_open = 0;
        else { menu_open = 1; menu_sel = np_have ? 0 : 1; }
        break;
    case F_SUBS: /* off -> beside the cover -> full screen */
        if (locked || screen_off) break;
        set_submode = (set_submode + 1) % 3;
        settings_save();
        toast(set_submode == 1 ? "Subtitles beside the cover" : set_submode == 2 ? "Subtitles: full screen" : "Subtitles off");
        if (set_submode && np_have && screen != SC_PLAYER && !kb_open) { prev_screen = screen; screen = SC_PLAYER; }
        break;
    case F_SCREEN: set_screen_off(!screen_off); break;
    case F_LOCKBTN:
        locked = !locked;
        if (locked) toast("Buttons locked - %s unlocks", bind_str(F_LOCKBTN));
        else toast("Buttons unlocked");
        break;
    case F_EXIT: quit = 1; break;
    }
}

static void run_func(int f, int repeat) /* LOCK held */
{
    if (is_global(f)) { if (!repeat) global_func(f); }
    else player_func(f, repeat);
}

static void capture_press(void);
static void action(int a, int repeat)
{
    last_input = SDL_GetTicks();
    LOCK();
    if (!repeat && a != A_VOLUP && a != A_VOLDN) {
        unsigned s = held_mask();
        if (s == RESET_MASK) { /* the way out of any mapping */
            controls_defaults();
            controls_save();
            used_mask |= s;
            locked = 0;
            cap_on = 0;
            toast("Controls reset to default");
            UNLOCK();
            return;
        }
        if (cap_on) { capture_press(); UNLOCK(); return; }
        if (popcnt(s) >= 2) {
            int f = find_binding(s);
            used_mask |= s & ~BIT(a); /* the buttons held before were used as modifiers */
            if (f >= 0 && (!locked || f == F_LOCKBTN) && (!screen_off || f == F_SCREEN || f == F_LOCKBTN || f == F_EXIT)) {
                used_mask |= s;
                run_func(f, 0);
                UNLOCK();
                return;
            }
        }
    }
    if (cap_on) { UNLOCK(); return; }
    if (a == A_VOLUP || a == A_VOLDN) { vol_step(a == A_VOLUP ? 5 : -5); UNLOCK(); return; }
    if (screen_off) { /* any key just wakes the screen */
        if (!repeat && !locked) { set_screen_off(0); used_mask |= BIT(a); }
        UNLOCK();
        return;
    }
    if (locked) {
        if (!repeat && deferred(a)) defer_mask |= BIT(a); /* e.g. lock on a single button: on release */
        else if (!repeat && find_binding(BIT(a)) == F_LOCKBTN) run_func(F_LOCKBTN, 0);
        else if (!repeat) toast("Buttons locked - %s unlocks", bind_str(F_LOCKBTN));
        UNLOCK();
        return;
    }
    if (kb_open) {
        switch (a) {
        case A_UP: kb_r = (kb_r + kb_nrows() - 1) % kb_nrows(); if (kb_c >= kb_ncols(kb_r)) kb_c = kb_ncols(kb_r) - 1; break;
        case A_DOWN: kb_r = (kb_r + 1) % kb_nrows(); if (kb_c >= kb_ncols(kb_r)) kb_c = kb_ncols(kb_r) - 1; break;
        case A_LEFT: kb_c = (kb_c + kb_ncols(kb_r) - 1) % kb_ncols(kb_r); break;
        case A_RIGHT: kb_c = (kb_c + 1) % kb_ncols(kb_r); break;
        case A_A: kb_press(); break;
        case A_B: kb_backspace(); break;
        case A_X: if (!repeat) kb_type(" "); break;
        case A_Y: if (!repeat) kb_shift = !kb_shift; break;
        case A_START: if (!repeat) { kb_open = 0; if (kb_done) kb_done(1); } break;
        case A_SELECT: if (!repeat) { kb_open = 0; if (kb_done) kb_done(0); } break;
        }
        UNLOCK();
        return;
    }
    if (deferred(a)) { defer_mask |= BIT(a); UNLOCK(); return; } /* acts on release (if not used in a combo) */
    if (menu_open) { menu_action(a, repeat); UNLOCK(); return; }
    {
        int f = find_binding(BIT(a)); /* single-button global functions (MENU); the player's are in player_action */
        if (f >= 0 && is_global(f)) { run_func(f, repeat); UNLOCK(); return; }
    }
    switch (screen) {
    case SC_HOME: home_action(a, repeat); break;
    case SC_LIST: list_action(a, repeat); break;
    case SC_BOOK: book_action(a, repeat); break;
    case SC_PLAYER: player_action(a, repeat); break;
    case SC_CHAPTERS: chapters_action(a, repeat); break;
    case SC_SETTINGS: settings_action(a, repeat); break;
    case SC_LOGIN: login_action(a, repeat); break;
    case SC_CONTROLS: controls_action(a, repeat); break;
    case SC_HELP: help_action(a, repeat); break;
    }
    UNLOCK();
}

static int repeats(int a)
{
    return a == A_UP || a == A_DOWN || a == A_LEFT || a == A_RIGHT || a == A_L1 || a == A_R1 || a == A_VOLUP ||
           a == A_VOLDN || a == A_B;
}

static void set_pressed(int a, int down)
{
    if (down && !pressed[a]) {
        if (!held_mask()) used_mask = 0; /* a fresh press */
        pressed[a] = 1;
        held_since[a] = last_rep[a] = SDL_GetTicks();
        action(a, 0);
    } else if (!down && pressed[a]) {
        pressed[a] = 0;
        LOCK();
        if (cap_on) {
            cap_ignore &= ~BIT(a);
            if (cap_any && !held_mask()) capture_finish();
        } else if (!quit && (defer_mask & BIT(a)) && !(used_mask & BIT(a)) && !kb_open) {
            /* its own function, now that it was not used in a combo */
            int f = find_binding(BIT(a));
            last_input = SDL_GetTicks();
            if (f >= 0 && (!locked || f == F_LOCKBTN)) {
                if (menu_open && f != F_MENU && f != F_TOGGLE) menu_action(a, 0);
                else run_func(f, 0);
            }
        }
        used_mask &= ~BIT(a);
        defer_mask &= ~BIT(a);
        UNLOCK();
    }
}

static void key_repeat(void)
{
    Uint32 now = SDL_GetTicks();
    for (int a = 0; a < A_COUNT; a++) {
        if (!pressed[a] || !repeats(a) || (used_mask & BIT(a)) || cap_on) continue;
        if (now - held_since[a] > 400 && now - last_rep[a] >= (a == A_L1 || a == A_R1 ? 250u : 110u)) {
            last_rep[a] = now;
            action(a, 1);
        }
    }
}

static void handle(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_QUIT: quit = 1; break;
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        if (e->key.repeat) break;
        int a = -1;
        switch (e->key.keysym.sym) {
        case SDLK_LEFT: a = A_LEFT; break;
        case SDLK_RIGHT: a = A_RIGHT; break;
        case SDLK_UP: a = A_UP; break;
        case SDLK_DOWN: a = A_DOWN; break;
        case SDLK_z: a = A_A; break;
        case SDLK_x: a = A_B; break;
        case SDLK_a: a = A_Y; break;
        case SDLK_s: a = A_X; break;
        case SDLK_q: a = A_L1; break;
        case SDLK_w: a = A_R1; break;
        case SDLK_1: a = A_L2; break;
        case SDLK_2: a = A_R2; break;
        case SDLK_BACKSPACE: a = A_SELECT; break;
        case SDLK_RETURN: a = A_START; break;
        case SDLK_ESCAPE: a = A_MENU; break;
        case SDLK_MINUS: a = A_VOLDN; break;
        case SDLK_EQUALS: a = A_VOLUP; break;
        }
        if (a >= 0) set_pressed(a, e->type == SDL_KEYDOWN);
        break;
    }
    case SDL_JOYBUTTONDOWN:
    case SDL_JOYBUTTONUP:
        for (int a = A_A; a < A_COUNT; a++)
            if (btn_map[a] == e->jbutton.button) set_pressed(a, e->type == SDL_JOYBUTTONDOWN);
        break;
    case SDL_JOYHATMOTION: {
        int v = e->jhat.value;
        set_pressed(A_UP, (v & SDL_HAT_UP) != 0);
        set_pressed(A_DOWN, (v & SDL_HAT_DOWN) != 0);
        set_pressed(A_LEFT, (v & SDL_HAT_LEFT) != 0);
        set_pressed(A_RIGHT, (v & SDL_HAT_RIGHT) != 0);
        break;
    }
    case SDL_JOYAXISMOTION: /* some firmwares report the d-pad / triggers as axes */
        if (e->jaxis.axis == 0 || e->jaxis.axis == 6) {
            set_pressed(A_LEFT, e->jaxis.value < -16000);
            set_pressed(A_RIGHT, e->jaxis.value > 16000);
        } else if (e->jaxis.axis == 1 || e->jaxis.axis == 7) {
            set_pressed(A_UP, e->jaxis.value < -16000);
            set_pressed(A_DOWN, e->jaxis.value > 16000);
        }
        break;
    }
}

/* AB_SIM="down,a,..." : simulated presses (screenshot tests) */
static void sim_step(void)
{
    static const char *p;
    static Uint32 next = 2500;
    if (!p) p = getenv("AB_SIM");
    if (!p || !*p || SDL_GetTicks() < next) return;
    next = SDL_GetTicks() + 900;
    char tok[16];
    size_t n = strcspn(p, ",");
    snprintf(tok, sizeof tok, "%.*s", (int)n, p);
    p += n + (p[n] == ',');
    if (!strncmp(tok, "wait", 4)) { next += 1500; return; }
    if (strchr(tok, '+')) { /* combo: "select+menu", "right+b+a" */
        int ks[3], nk = 0;
        for (char *t = strtok(tok, "+"); t && nk < 3; t = strtok(NULL, "+"))
            for (int a = 0; a < A_COUNT; a++) if (!strcmp(t, btn_names[a])) ks[nk++] = a;
        for (int i = 0; i < nk; i++) set_pressed(ks[i], 1);
        for (int i = nk - 1; i >= 0; i--) set_pressed(ks[i], 0);
        return;
    }
    for (int a = 0; a < A_COUNT; a++)
        if (!strcmp(tok, btn_names[a])) { set_pressed(a, 1); set_pressed(a, 0); }
}

/* ================================================================ playback upkeep */

static void tick_playback(void)
{
    static Uint32 last;
    Uint32 now = SDL_GetTicks();
    Uint32 dt = last ? now - last : 0;
    last = now;
    LOCK();
    if (!np_have) { UNLOCK(); return; }
    int st = player_state();
    if (st == PS_PLAYING) np_listened += dt / 1000.0;
    /* save every 15 s while playing (SD card + server) */
    if (st == PS_PLAYING && now - np_last_sync > 15000) sync_now(0);
    /* finished */
    if (st == PS_ENDED && !np_finished_sent) {
        np_finished_sent = 1;
        double d = player_dur();
        NP.b.finished = 1;
        if (np_session[0]) sync_now(1);
        mark_finished(&NP.b, d, 1);
        toast("You finished \"%s\"", NP.b.title);
    }
    /* sleep timer */
    if (st == PS_PLAYING && (sleep_end_t > 0 || sleep_chapter)) {
        double left;
        if (sleep_chapter) {
            double p = player_pos();
            int c = sleep_ch_idx;
            double end = c >= 0 && c < NP.nch ? (NP.ch[c].end > 0 ? NP.ch[c].end : player_dur()) : player_dur();
            left = (end - p) / player_speed();
        } else left = sleep_end_t - now / 1000.0;
        if (left <= 0) {
            player_pause(1);
            player_set_fade(256);
            np_paused_at = now;
            sleep_end_t = 0;
            sleep_chapter = 0;
            sync_now(0);
            toast("Sleep timer: paused");
        } else if (left < 12) player_set_fade((int)(left / 12 * 256));
        else player_set_fade(256);
    }
    /* auto screen off */
    if (set_scroff > 0 && !screen_off && st == PS_PLAYING && now - last_input > (Uint32)set_scroff * 1000 && !kb_open)
        set_screen_off(1);
    UNLOCK();
}

/* ================================================================ main */

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    ssize_t el = readlink("/proc/self/exe", app_dir, sizeof app_dir - 1);
    if (el > 0) { app_dir[el] = 0; char *sl = strrchr(app_dir, '/'); if (sl) *sl = 0; }
    else snprintf(app_dir, sizeof app_dir, ".");
    if (chdir(app_dir) != 0) perror("chdir");
    const char *shot = argc >= 4 && !strcmp(argv[1], "--shot") ? argv[2] : NULL;
    int shot_secs = shot ? atoi(argv[3]) : 0;
    fprintf(stderr, "[start] Audiobooks %s, dir %s\n", VERSION, app_dir);

    settings_load();
    load_buttons();
    controls_load();
    sub_known_load();
    abs_init(app_dir);
    local_init(app_dir, set_dl_root);
    snprintf(lg_server, sizeof lg_server, "%s", abs_server());
    snprintf(lg_user, sizeof lg_user, "%s", abs_user());

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
#ifdef RG35XX
    Uint32 wf = SDL_WINDOW_FULLSCREEN;
#else
    Uint32 wf = 0;
#endif
    SDL_Window *win = SDL_CreateWindow("Audiobooks", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, W, H, wf);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
    SDL_RenderSetLogicalSize(ren, W, H);
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, W, H);
    SDL_ShowCursor(SDL_DISABLE);
    for (int i = 0; i < SDL_NumJoysticks(); i++) SDL_JoystickOpen(i);
    font_init(app_dir);
    atexit(screen_restore);
    signal(SIGSEGV, fatal_sig);
    signal(SIGTERM, fatal_sig);
    signal(SIGINT, fatal_sig);

    if (player_init()) toast("No audio device!");
    player_set_auth_hook(abs_refresh_headers);
    player_set_volume(set_volume);
    player_set_speed(set_speed);
    img_start();
    dl_start();
    pthread_t jt;
    pthread_create(&jt, NULL, job_thread, NULL);
    pthread_detach(jt);
    home_loading = 1;
    post_simple(J_PUSH); /* offline progress first, then the home screen */
    if (!abs_logged_in() && !getenv("AB_SCREEN")) {
        /* first start: straight to the login unless there are local books */
        book *v;
        int n = local_scan(&v);
        free(v);
        if (n == 0) screen = SC_LOGIN;
    }
    if (getenv("AB_SCREEN")) { /* tests */
        const char *s = getenv("AB_SCREEN");
        screen = !strcmp(s, "login") ? SC_LOGIN : !strcmp(s, "settings") ? SC_SETTINGS : SC_HOME;
    }
    last_input = SDL_GetTicks();
    int last_dl = 0;

    while (!quit) {
        Uint32 t0 = SDL_GetTicks();
        SDL_Event e;
        while (SDL_PollEvent(&e)) handle(&e);
        key_repeat();
        sim_step();
        tick_playback();
        if (dl_finished_count() != last_dl) { /* a download finished: refresh */
            last_dl = dl_finished_count();
            post_simple(J_LOCAL);
            LOCK();
            if (screen == SC_BOOK && D.b.id[0] && !D.b.path[0]) {
                char p[512];
                if (local_find_download(D.b.id, p, sizeof p) == 0) snprintf(D.b.path, sizeof D.b.path, "%s", p);
            }
            UNLOCK();
        }
        if (screen_off && !shot) { SDL_Delay(60); continue; }
        LOCK();
        draw();
        UNLOCK();
        SDL_UpdateTexture(tex, NULL, fb, W * 4);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);
        Uint32 dt = SDL_GetTicks() - t0;
        if (dt < 33) SDL_Delay(33 - dt);
        if (shot && SDL_GetTicks() > (Uint32)shot_secs * 1000) {
            SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(fb, W, H, 32, W * 4, SDL_PIXELFORMAT_ARGB8888);
            SDL_SaveBMP(s, shot);
            SDL_FreeSurface(s);
            break;
        }
    }
    fprintf(stderr, "[exit] saving progress\n");
    screen_restore();
    /* final save, synchronously (the job thread may be busy) */
    LOCK();
    if (np_have) {
        double p = player_pos(), d = player_dur();
        local_set_progress(np_key(), p, d, NP.b.finished, 0);
        char id[64], sess[96];
        snprintf(id, sizeof id, "%s", NP.b.id);
        snprintf(sess, sizeof sess, "%s", np_local ? "" : np_session);
        double lis = np_listened;
        player_pause(1);
        UNLOCK();
        if (id[0] && abs_logged_in()) {
            int ok = sess[0] ? abs_close_session(sess, p, lis, d) == 0 : abs_set_progress(id, p, d, 0) == 0;
            if (ok) local_set_progress(id, p, d, 0, 1);
        }
    } else UNLOCK();
    settings_save();
    SDL_Quit();
    return 0;
}
