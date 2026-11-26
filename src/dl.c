#define _GNU_SOURCE
#include <stddef.h>
#include "dl.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "abs.h"
#include "local.h"
#include "net.h"
#include "subs.h"

#define MAXQ 32

typedef struct {
    char id[64], title[200];
    int state;
    double frac;
    char err[120];
} job;

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static job q[MAXQ];
static int nq, finished_count, cancel_flag;
static char running_id[64];

static job *find(const char *id)
{
    for (int i = 0; i < nq; i++) if (!strcmp(q[i].id, id)) return &q[i];
    return NULL;
}

void dl_queue(const char *id, const char *title)
{
    pthread_mutex_lock(&m);
    job *j = find(id);
    if (!j) {
        if (nq == MAXQ) { /* drop the oldest finished entry */
            int k;
            for (k = 0; k < nq; k++) if (q[k].state == DL_DONE || q[k].state == DL_FAILED) break;
            if (k == nq) { pthread_mutex_unlock(&m); return; }
            memmove(&q[k], &q[k + 1], sizeof q[0] * (size_t)(nq - k - 1));
            nq--;
        }
        j = &q[nq++];
    }
    memset(j, 0, sizeof *j);
    snprintf(j->id, sizeof j->id, "%s", id);
    snprintf(j->title, sizeof j->title, "%s", title);
    j->state = DL_QUEUED;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&m);
}

void dl_cancel(const char *id)
{
    pthread_mutex_lock(&m);
    job *j = find(id);
    if (j && j->state == DL_QUEUED) { j->state = DL_FAILED; snprintf(j->err, sizeof j->err, "Cancelled"); }
    if (!strcmp(running_id, id)) cancel_flag = 1;
    pthread_mutex_unlock(&m);
}

int dl_state(const char *id, double *frac, char *err, size_t errlen)
{
    pthread_mutex_lock(&m);
    job *j = find(id);
    int s = j ? j->state : DL_NONE;
    if (j && frac) *frac = j->frac;
    if (j && err) snprintf(err, errlen, "%s", j->err);
    pthread_mutex_unlock(&m);
    return s;
}

int dl_current(char *title, size_t n, double *frac, int *queued)
{
    pthread_mutex_lock(&m);
    int run = 0, qn = 0;
    for (int i = 0; i < nq; i++) {
        if (q[i].state == DL_RUNNING) { run = 1; snprintf(title, n, "%s", q[i].title); *frac = q[i].frac; }
        if (q[i].state == DL_QUEUED) qn++;
    }
    *queued = qn;
    pthread_mutex_unlock(&m);
    return run;
}

int dl_finished_count(void)
{
    pthread_mutex_lock(&m);
    int c = finished_count;
    pthread_mutex_unlock(&m);
    return c;
}

static void set_frac(const char *id, double f)
{
    pthread_mutex_lock(&m);
    job *j = find(id);
    if (j) j->frac = f;
    pthread_mutex_unlock(&m);
}

static int cancelled(void)
{
    pthread_mutex_lock(&m);
    int c = cancel_flag;
    pthread_mutex_unlock(&m);
    return c;
}

static void safe_name(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (; *in && o + 1 < n && o < 120; in++) {
        unsigned char c = (unsigned char)*in;
        out[o++] = (c < 32 || strchr("/\\:*?\"<>|", c)) ? '_' : (char)c;
    }
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;
    out[o] = 0;
    if (!o) snprintf(out, n, "Book");
}

/* downloads url to path (resumes a partial file); size = expected bytes or 0 */
static int fetch(const char *id, const char *url, const char *path, long long size, long long *done_bytes,
                 long long total_bytes, char *err, size_t errlen)
{
    for (int attempt = 0; attempt < 6; attempt++) {
        if (cancelled()) { snprintf(err, errlen, "Cancelled"); return -1; }
        struct stat st;
        long long have = stat(path, &st) == 0 ? (long long)st.st_size : 0;
        if (size > 0 && have == size) return 0;
        if (size > 0 && have > size) { unlink(path); have = 0; }
        char hd[2200];
        abs_headers(hd, sizeof hd);
        int status;
        long long tot;
        http_stream *s = http_stream_open(url, hd, have, 20000, &status, &tot, err, errlen);
        if (s && status == 401) {
            http_stream_close(s);
            s = NULL;
            const char *nh = abs_refresh_headers();
            if (nh) s = http_stream_open(url, nh, have, 20000, &status, &tot, err, errlen);
        }
        if (!s) { sleep(2); continue; }
        if (status == 200 && have > 0) have = 0; /* no range support: start over */
        if (status != 200 && status != 206) {
            snprintf(err, errlen, "Server answered %d", status);
            http_stream_close(s);
            if (status == 404 || status == 403 || status == 401) return -1;
            sleep(2);
            continue;
        }
        FILE *f = fopen(path, have ? "ab" : "wb");
        if (!f) { snprintf(err, errlen, "Cannot write to the SD card"); http_stream_close(s); return -1; }
        static char buf[65536];
        int k, werr = 0;
        long long base = *done_bytes;
        long long got = have;
        while ((k = http_stream_read(s, buf, sizeof buf)) > 0) {
            if (fwrite(buf, 1, (size_t)k, f) != (size_t)k) { werr = 1; break; }
            got += k;
            if (total_bytes > 0) set_frac(id, (double)(base + got) / (double)total_bytes);
            if (cancelled()) break;
        }
        fflush(f);
        fsync(fileno(f));
        fclose(f);
        http_stream_close(s);
        if (werr) { snprintf(err, errlen, "SD card full or write error"); return -1; }
        if (cancelled()) { snprintf(err, errlen, "Cancelled"); return -1; }
        if (k == 0 && (size <= 0 || got >= size)) { *done_bytes = base + got; return 0; }
        snprintf(err, errlen, "Connection lost - retrying");
        sleep(2);
    }
    if (!err[0]) snprintf(err, errlen, "Download failed");
    return -1;
}

static int download(const char *id, char *err, size_t errlen)
{
    book_detail d;
    if (abs_item(id, &d, err, errlen)) return -1;
    if (d.nfiles == 0) { snprintf(err, errlen, "The book has no audio files"); detail_free(&d); return -1; }
    long long total = 0;
    for (int i = 0; i < d.nfiles; i++) total += d.files[i].size;
    const char *root = local_dl_root();
    struct statvfs vs;
    if (statvfs(root, &vs) == 0) {
        long long freeb = (long long)vs.f_bavail * (long long)vs.f_frsize;
        if (freeb < total + 20LL * 1024 * 1024) {
            snprintf(err, errlen, "Not enough space: needs %lld MB, %lld MB free", total >> 20, freeb >> 20);
            detail_free(&d);
            return -1;
        }
    }
    char tmpdir[700];
    snprintf(tmpdir, sizeof tmpdir, "%s/.dl-%s", root, id);
    mkdir(tmpdir, 0755);
    long long done = 0;
    int rc = 0;
    for (int i = 0; i < d.nfiles && rc == 0; i++) {
        char path[1024], url[900], rel[256];
        /* keep the order with a number prefix (file names could repeat in sub folders) */
        char fname[256];
        safe_name(d.files[i].name, fname, sizeof fname);
        snprintf(d.files[i].name, sizeof d.files[i].name, "%03d %s", i + 1, fname);
        snprintf(path, sizeof path, "%s/%s", tmpdir, d.files[i].name);
        snprintf(rel, sizeof rel, "/api/items/%s/file/%s/download", id, d.files[i].ino);
        abs_url(rel, url, sizeof url);
        rc = fetch(id, url, path, d.files[i].size, &done, total, err, errlen);
        if (rc == 0) { /* recount from the file sizes (a resumed file was counted partly) */
            done = 0;
            for (int k = 0; k <= i; k++) done += d.files[k].size;
        }
    }
    for (int i = 0; i < d.nsubf && rc == 0; i++) { /* subtitles (optional), named like their audio file */
        char path[1024], url[900], rel[256], fname[256], sname[256];
        int k = subs_match(d.subf[i].name, d.files, d.nfiles); /* files[] already have the "001 " names */
        safe_name(d.subf[i].name, fname, sizeof fname);
        if (k >= 0) {
            const char *ext = strrchr(fname, '.');
            char ab[256];
            snprintf(ab, sizeof ab, "%s", d.files[k].name);
            char *dot = strrchr(ab, '.');
            if (dot) *dot = 0;
            snprintf(sname, sizeof sname, "%s%s", ab, ext ? ext : ".srt");
        } else snprintf(sname, sizeof sname, "%s", fname);
        snprintf(path, sizeof path, "%s/%s", tmpdir, sname);
        snprintf(rel, sizeof rel, "/api/items/%s/file/%s/download", id, d.subf[i].ino);
        abs_url(rel, url, sizeof url);
        long long dummy = 0;
        char e2[96] = "";
        if (fetch(id, url, path, 0, &dummy, 0, e2, sizeof e2)) unlink(path);
    }
    if (rc == 0) { /* cover (optional) */
        char url[1400], path[1024];
        abs_cover_url(id, 600, url, sizeof url);
        snprintf(path, sizeof path, "%s/cover.jpg", tmpdir);
        long long dummy = 0;
        char e2[96] = "";
        if (fetch(id, url, path, 0, &dummy, 0, e2, sizeof e2)) unlink(path);
    }
    if (rc == 0) rc = local_write_bookjson(tmpdir, &d, abs_server());
    if (rc == 0) {
        char base[200], name[260], final[800];
        char a[160], t[256];
        safe_name(d.b.author[0] ? d.b.author : "Unknown", a, sizeof a);
        safe_name(d.b.title, t, sizeof t);
        snprintf(base, sizeof base, "%.60s - %.120s", a, t);
        snprintf(name, sizeof name, "%s", base);
        snprintf(final, sizeof final, "%s/%s", root, name);
        for (int k = 2; access(final, F_OK) == 0 && k < 50; k++) {
            snprintf(name, sizeof name, "%s (%d)", base, k);
            snprintf(final, sizeof final, "%s/%s", root, name);
        }
        if (rename(tmpdir, final)) { snprintf(err, errlen, "Cannot rename the download folder"); rc = -1; }
        else {
            sync();
            /* start the local copy where the server is */
            if (d.b.cur > 0) local_set_progress(id, d.b.cur, d.b.dur, d.b.finished, 1);
            fprintf(stderr, "[dl] finished %s -> %s\n", d.b.title, final);
        }
    }
    detail_free(&d);
    return rc;
}

static void *worker(void *u)
{
    (void)u;
    for (;;) {
        pthread_mutex_lock(&m);
        job *j = NULL;
        while (!j) {
            for (int i = 0; i < nq && !j; i++) if (q[i].state == DL_QUEUED) j = &q[i];
            if (!j) pthread_cond_wait(&cv, &m);
        }
        j->state = DL_RUNNING;
        j->frac = 0;
        cancel_flag = 0;
        char id[64];
        snprintf(id, sizeof id, "%s", j->id);
        snprintf(running_id, sizeof running_id, "%s", id);
        pthread_mutex_unlock(&m);

        char err[120] = "";
        int rc = download(id, err, sizeof err);
        if (rc) fprintf(stderr, "[dl] %s failed: %s\n", id, err);

        pthread_mutex_lock(&m);
        running_id[0] = 0;
        j = find(id);
        if (j) {
            j->state = rc ? DL_FAILED : DL_DONE;
            snprintf(j->err, sizeof j->err, "%s", rc ? err : "");
            if (!rc) j->frac = 1;
        }
        finished_count++;
        pthread_mutex_unlock(&m);
    }
    return NULL;
}

void dl_start(void)
{
    pthread_t t;
    pthread_create(&t, NULL, worker, NULL);
    pthread_detach(t);
}
