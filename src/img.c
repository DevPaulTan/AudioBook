#define _GNU_SOURCE
#include "img.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "net.h"

#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

enum { E_FREE, E_QUEUED, E_LOADING, E_READY, E_FAILED };

typedef struct {
    int state;
    char url[1024];
    int size;
    unsigned long used; /* request counter, for LRU + priority */
    image im;
} entry;

#define NENT 64
static entry ents[NENT];
static unsigned long counter;
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;

/* centre crop to a square and area-average scale to size x size */
static void scale_square(const unsigned char *rgb, int w, int h, int size, uint32_t *out, uint32_t *avg)
{
    int side = w < h ? w : h, ox = (w - side) / 2, oy = (h - side) / 2;
    unsigned long long tr = 0, tg = 0, tb = 0;
    for (int y = 0; y < size; y++) {
        int y0 = oy + y * side / size, y1 = oy + (y + 1) * side / size;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < size; x++) {
            int x0 = ox + x * side / size, x1 = ox + (x + 1) * side / size;
            if (x1 <= x0) x1 = x0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    const unsigned char *p = rgb + ((size_t)yy * w + xx) * 3;
                    r += p[0]; g += p[1]; b += p[2]; n++;
                }
            r /= n; g /= n; b /= n;
            tr += r; tg += g; tb += b;
            out[y * size + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    unsigned long long n = (unsigned long long)size * size;
    *avg = 0xFF000000u | (uint32_t)(tr / n) << 16 | (uint32_t)(tg / n) << 8 | (uint32_t)(tb / n);
}

static int decode(const unsigned char *data, size_t len, int size, image *im)
{
    int w, h, ch;
    unsigned char *rgb = stbi_load_from_memory(data, (int)len, &w, &h, &ch, 3);
    if (!rgb) return -1;
    im->px = malloc(sizeof(uint32_t) * (size_t)size * size);
    im->size = size;
    scale_square(rgb, w, h, size, im->px, &im->avg);
    stbi_image_free(rgb);
    return 0;
}

static void *worker(void *u)
{
    (void)u;
    for (;;) {
        pthread_mutex_lock(&m);
        entry *e = NULL;
        while (!e) {
            for (int i = 0; i < NENT; i++) /* newest request first */
                if (ents[i].state == E_QUEUED && (!e || ents[i].used > e->used)) e = &ents[i];
            if (!e) pthread_cond_wait(&cv, &m);
        }
        e->state = E_LOADING;
        char url[1024];
        snprintf(url, sizeof url, "%s", e->url);
        int size = e->size;
        pthread_mutex_unlock(&m);

        image im = { 0, NULL, 0 };
        int ok = -1;
        if (!strncmp(url, "file:", 5)) { /* local test images */
            FILE *f = fopen(url + 5, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long n = ftell(f);
                fseek(f, 0, SEEK_SET);
                unsigned char *b = malloc((size_t)n);
                if (fread(b, 1, (size_t)n, f) == (size_t)n) ok = decode(b, (size_t)n, size, &im);
                free(b);
                fclose(f);
            }
        } else {
            http_resp r;
            if (http_request("GET", url, NULL, 8000, &r) == 0 && r.status == 200) ok = decode((unsigned char *)r.body, r.len, size, &im);
            else fprintf(stderr, "[img] %s: %d %s\n", url, r.status, r.err);
            http_free(&r);
        }
        pthread_mutex_lock(&m);
        e->im = im;
        e->state = ok ? E_FAILED : E_READY;
        pthread_mutex_unlock(&m);
    }
    return NULL;
}

void img_start(void)
{
    pthread_t t;
    for (int i = 0; i < 2; i++)
        if (pthread_create(&t, NULL, worker, NULL) == 0) pthread_detach(t);
}

static entry *find(const char *url, int size)
{
    for (int i = 0; i < NENT; i++)
        if (ents[i].state != E_FREE && ents[i].size == size && !strcmp(ents[i].url, url)) return &ents[i];
    return NULL;
}

const image *img_get(const char *url, int size)
{
    if (!url || !url[0]) return NULL;
    pthread_mutex_lock(&m);
    entry *e = find(url, size);
    if (!e) {
        /* free slot, else evict the least recently used finished (or still queued) one */
        for (int i = 0; i < NENT && !e; i++) if (ents[i].state == E_FREE) e = &ents[i];
        for (int i = 0; i < NENT; i++) {
            entry *c = &ents[i];
            if (e && e->state == E_FREE) break;
            if (c->state == E_LOADING) continue;
            if (!e || c->used < e->used) e = c;
        }
        if (!e) { pthread_mutex_unlock(&m); return NULL; }
        free(e->im.px);
        memset(e, 0, sizeof *e);
        snprintf(e->url, sizeof e->url, "%s", url);
        e->size = size;
        e->state = E_QUEUED;
        pthread_cond_signal(&cv);
    }
    e->used = ++counter;
    const image *r = e->state == E_READY ? &e->im : NULL;
    pthread_mutex_unlock(&m);
    return r;
}

int img_failed(const char *url, int size)
{
    pthread_mutex_lock(&m);
    entry *e = find(url, size);
    int f = e && e->state == E_FAILED;
    pthread_mutex_unlock(&m);
    return f;
}
