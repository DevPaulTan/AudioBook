#define _GNU_SOURCE
#include "player.h"

#include <SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "net.h"
#include "sonic.h"

#define RATE 44100
#define RING_FRAMES (RATE * 8)
#define MAX_ANCH 64

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_work = PTHREAD_COND_INITIALIZER, cv_space = PTHREAD_COND_INITIALIZER;
static SDL_AudioDeviceID dev;

/* book (guarded by m) */
static ptrack *tracks;
static int ntracks;
static char hdrs[4096];
static double total;
static int have_book, paused_flag, gen, input_done, err_flag, loading;
static double seek_target, speed = 1.0;
static char err_msg[160];
static int volume = 100, fade = 256;
static const char *(*auth_hook)(void);

void player_set_auth_hook(const char *(*fn)(void)) { auth_hook = fn; }

/* ring of interleaved stereo s16 */
static int16_t ring[RING_FRAMES * 2];
static uint64_t wr_total, rd_total;
typedef struct { uint64_t out; double media, speed; } anchor;
static anchor anch[MAX_ANCH];
static int nanch;

static void add_anchor(uint64_t out, double media, double sp) /* m held */
{
    if (nanch == MAX_ANCH) { memmove(anch, anch + 1, sizeof anch[0] * (MAX_ANCH - 1)); nanch--; }
    anch[nanch++] = (anchor){ out, media, sp };
}

static double pos_locked(void)
{
    if (!have_book) return 0;
    anchor a = nanch ? anch[0] : (anchor){ 0, 0, 1 };
    for (int i = nanch - 1; i >= 0; i--)
        if (anch[i].out <= rd_total) { a = anch[i]; break; }
    double p = a.media + (double)(rd_total - a.out) * a.speed / RATE;
    if (p > total && total > 0) p = total;
    if (p < 0) p = 0;
    return p;
}

/* ------------------------------------------------------------- SDL output */

static void audio_cb(void *u, Uint8 *stream, int len)
{
    (void)u;
    int16_t *out = (int16_t *)stream;
    int frames = len / 4;
    pthread_mutex_lock(&m);
    uint64_t avail = wr_total - rd_total;
    int n = avail < (uint64_t)frames ? (int)avail : frames;
    int g = volume * fade / 256; /* percent */
    for (int i = 0; i < n; i++) {
        size_t r = (size_t)((rd_total + (uint64_t)i) % RING_FRAMES) * 2;
        for (int c = 0; c < 2; c++) {
            int v = ring[r + c] * g / 100;
            if (g > 100) { /* soft limit the boost */
                if (v > 24000) v = 24000 + (v - 24000) / 4;
                else if (v < -24000) v = -24000 + (v + 24000) / 4;
            }
            out[i * 2 + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    }
    rd_total += (uint64_t)n;
    if (n < frames) memset(out + n * 2, 0, (size_t)(frames - n) * 4);
    int was = loading;
    loading = have_book && !input_done && n < frames && !err_flag;
    static Uint32 dry_logged;
    if (loading && !was && wr_total > 0 && nanch && rd_total > anch[nanch - 1].out && SDL_GetTicks() - dry_logged > 1000) {
        dry_logged = SDL_GetTicks();
        fprintf(stderr, "[player] buffer ran dry at %.1f s (waiting for data)\n", pos_locked());
    }
    pthread_cond_signal(&cv_space);
    pthread_mutex_unlock(&m);
}

/* writes decoded frames into the ring; -1 when a newer command arrived */
static int ring_write(const int16_t *buf, int n, int my_gen)
{
    while (n > 0) {
        pthread_mutex_lock(&m);
        while (gen == my_gen && wr_total - rd_total >= RING_FRAMES) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&cv_space, &m, &ts);
        }
        if (gen != my_gen) { pthread_mutex_unlock(&m); return -1; }
        int space = (int)(RING_FRAMES - (wr_total - rd_total));
        int k = n < space ? n : space;
        for (int i = 0; i < k; i++) {
            size_t w = (size_t)((wr_total + (uint64_t)i) % RING_FRAMES) * 2;
            ring[w] = buf[i * 2];
            ring[w + 1] = buf[i * 2 + 1];
        }
        wr_total += (uint64_t)k;
        pthread_mutex_unlock(&m);
        buf += k * 2;
        n -= k;
    }
    return 0;
}

static int cur_gen(void)
{
    pthread_mutex_lock(&m);
    int g = gen;
    pthread_mutex_unlock(&m);
    return g;
}

/* ------------------------------------------------------- HTTP custom I/O */

/* A background thread downloads ahead into a big byte buffer, so short
 * network stalls (Wi-Fi, a slow server, internet hiccups) are not heard.
 * The buffer holds the file bytes [base, base+len) in a circular array;
 * the decoder reads at pos. Seeks inside the buffer cost nothing, other
 * seeks restart the download at the new place. */
#define HBUF (12 * 1024 * 1024)
#define HBACK (1536 * 1024) /* kept behind the read position for small backward seeks */

/* stream stats for the UI (written by the fetcher / reader, read without care) */
static volatile long long net_bytes;      /* downloaded in total */
static volatile long long st_ahead = -1;  /* buffered bytes ahead of the decoder, -1 = not streaming */
static volatile double st_bps;            /* bytes per second of the file being streamed */

void player_stream_stats(long long *total_bytes, double *ahead_secs)
{
    if (total_bytes) *total_bytes = net_bytes;
    if (ahead_secs) *ahead_secs = st_ahead >= 0 && st_bps > 0 ? st_ahead / st_bps : -1;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    double dur; /* of the file, for the stats */
    char url[1024];
    char hdrs[4096];
    int my_gen;
    unsigned char *buf;
    long long base, len, pos, size; /* size -1 = unknown */
    int size_known, req, eof, err, quit, refs;
} hio;

static void hio_unref(hio *h)
{
    pthread_mutex_lock(&h->mu);
    int last = --h->refs == 0;
    pthread_mutex_unlock(&h->mu);
    if (!last) return;
    pthread_mutex_destroy(&h->mu);
    pthread_cond_destroy(&h->cv);
    free(h->buf);
    free(h);
}

static void set_err_msg(const char *msg)
{
    pthread_mutex_lock(&m);
    snprintf(err_msg, sizeof err_msg, "%s", msg);
    pthread_mutex_unlock(&m);
}

/* mu held: room for more data? (drops old data far behind the reader) */
static int hio_room(hio *h)
{
    if (h->len < HBUF) return 1;
    long long behind = h->pos - h->base;
    if (behind > HBACK) {
        long long d = behind - HBACK;
        if (d > h->len) d = h->len;
        h->base += d;
        h->len -= d;
        return 1;
    }
    return 0;
}

/* fetcher: is this request still wanted? */
static int hio_stale(hio *h, int myreq)
{
    pthread_mutex_lock(&h->mu);
    int s = h->quit || h->req != myreq;
    pthread_mutex_unlock(&h->mu);
    return s;
}

/* opens the connection at off (fetcher thread); NULL + h->err on fatal errors */
static http_stream *hio_connect(hio *h, long long off, int myreq)
{
    for (int attempt = 0; attempt < 6; attempt++) {
        if (hio_stale(h, myreq)) return NULL;
        int st = 0;
        long long tot = -1;
        char err[96] = "", hd[4096];
        pthread_mutex_lock(&h->mu);
        memcpy(hd, h->hdrs, sizeof hd);
        pthread_mutex_unlock(&h->mu);
        http_stream *hs = http_stream_open(h->url, hd, off, 10000, &st, &tot, err, sizeof err);
        if (hs && (st == 206 || st == 200)) {
            if (st == 200 && off > 0) { /* server ignored the Range: skip ahead */
                char tmp[16384];
                long long left = off;
                while (left > 0) {
                    int k = http_stream_read(hs, tmp, left > (long long)sizeof tmp ? (int)sizeof tmp : (int)left);
                    if (k <= 0) break;
                    left -= k;
                }
                if (left > 0) { http_stream_close(hs); continue; }
            }
            pthread_mutex_lock(&h->mu);
            if (tot > 0) h->size = tot;
            h->size_known = 1;
            pthread_cond_broadcast(&h->cv);
            pthread_mutex_unlock(&h->mu);
            return hs;
        }
        fprintf(stderr, "[player] open %s at %lld: status %d %s\n", h->url, off, st, err);
        if (hs) http_stream_close(hs);
        if (st == 401 && attempt == 0 && auth_hook) { /* access token expired */
            const char *nh = auth_hook();
            if (nh) {
                pthread_mutex_lock(&h->mu);
                snprintf(h->hdrs, sizeof h->hdrs, "%s", nh);
                pthread_mutex_unlock(&h->mu);
                pthread_mutex_lock(&m);
                snprintf(hdrs, sizeof hdrs, "%s", nh);
                pthread_mutex_unlock(&m);
                continue;
            }
        }
        if (st == 401 || st == 403 || st == 404 || st == 416) {
            set_err_msg(st == 404 ? "File not found on the server" : st == 416 ? "Bad file position" : "Server refused access");
            break;
        }
        for (int i = 0; i < 5 * (attempt + 1) && !hio_stale(h, myreq); i++) usleep(200000);
    }
    if (hio_stale(h, myreq)) return NULL;
    pthread_mutex_lock(&m);
    if (!err_msg[0]) snprintf(err_msg, sizeof err_msg, "Network error - check Wi-Fi / server");
    pthread_mutex_unlock(&m);
    pthread_mutex_lock(&h->mu);
    if (h->req == myreq) h->err = 1;
    h->size_known = 1;
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
    return NULL;
}

static void *hio_fetch(void *u)
{
    hio *h = u;
    http_stream *hs = NULL;
    long long fpos = 0;
    int myreq = -1, fails = 0;
    unsigned char *tmp = malloc(65536);
    for (;;) {
        pthread_mutex_lock(&h->mu);
        while (!h->quit && h->req == myreq && (h->eof || h->err || !hio_room(h))) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 250 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&h->cv, &h->mu, &ts);
        }
        if (h->quit) { pthread_mutex_unlock(&h->mu); break; }
        if (h->req != myreq) {
            myreq = h->req;
            fpos = h->base + h->len;
            fails = 0;
            if (hs) { http_stream_close(hs); hs = NULL; }
        }
        if (h->size >= 0 && fpos >= h->size) {
            h->eof = 1;
            pthread_cond_broadcast(&h->cv);
            pthread_mutex_unlock(&h->mu);
            continue;
        }
        long long room = HBUF - h->len;
        pthread_mutex_unlock(&h->mu);
        if (!hs && !(hs = hio_connect(h, fpos, myreq))) continue;
        int want = room < 65536 ? (int)room : 65536;
        int k = http_stream_read(hs, tmp, want);
        pthread_mutex_lock(&h->mu);
        int stale = h->quit || h->req != myreq;
        if (!stale && k > 0) {
            for (int done = 0; done < k;) { /* copy into the ring (maybe in two parts) */
                long long at = (fpos + done) % HBUF;
                int c = k - done;
                if (at + c > HBUF) c = (int)(HBUF - at);
                memcpy(h->buf + at, tmp + done, (size_t)c);
                done += c;
            }
            h->len += k;
            fpos += k;
            fails = 0;
            net_bytes += k;
            st_ahead = h->base + h->len - h->pos;
            if (h->size > 0 && h->dur > 0) st_bps = h->size / h->dur;
        } else if (!stale && k == 0 && (h->size < 0 || fpos >= h->size)) {
            h->eof = 1;
        }
        pthread_cond_broadcast(&h->cv);
        pthread_mutex_unlock(&h->mu);
        if (stale || k <= 0) { /* stale, error, timeout or early end: reconnect */
            if (hs) { http_stream_close(hs); hs = NULL; }
            if (!stale && k < 0) {
                fprintf(stderr, "[player] stream %s at %lld (attempt %d), reconnecting\n", k == -2 ? "timeout" : "error", fpos, fails + 1);
                if (++fails >= 8) {
                    set_err_msg("Network error - check Wi-Fi / server");
                    pthread_mutex_lock(&h->mu);
                    if (h->req == myreq) h->err = 1;
                    pthread_cond_broadcast(&h->cv);
                    pthread_mutex_unlock(&h->mu);
                } else
                    for (int i = 0; i < fails && !hio_stale(h, myreq); i++) usleep(250000);
            }
        }
    }
    if (hs) http_stream_close(hs);
    free(tmp);
    hio_unref(h);
    return NULL;
}

static hio *hio_new(const char *url, const char *hd, int my_gen)
{
    hio *h = calloc(1, sizeof *h);
    h->buf = malloc(HBUF);
    if (!h->buf) { free(h); return NULL; }
    pthread_mutex_init(&h->mu, NULL);
    pthread_cond_init(&h->cv, NULL);
    snprintf(h->url, sizeof h->url, "%s", url);
    snprintf(h->hdrs, sizeof h->hdrs, "%s", hd ? hd : "");
    h->size = -1;
    h->my_gen = my_gen;
    h->refs = 2; /* decoder + fetcher */
    pthread_t t;
    if (pthread_create(&t, NULL, hio_fetch, h)) { h->refs = 1; hio_unref(h); return NULL; }
    pthread_detach(t);
    return h;
}

/* decoder side: stops the fetcher (it frees itself when its current read returns) */
static void hio_close(hio *h)
{
    if (!h) return;
    st_ahead = -1;
    pthread_mutex_lock(&h->mu);
    h->quit = 1;
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
    hio_unref(h);
}

/* mu held: waits a bit for the fetcher */
static void hio_wait(hio *h)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 200 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(&h->cv, &h->mu, &ts);
}

/* mu held: restart the download at pos */
static void hio_restart(hio *h)
{
    h->base = h->pos;
    h->len = 0;
    h->eof = h->err = 0;
    h->req++;
    pthread_cond_broadcast(&h->cv);
}

static int hio_read(void *opaque, uint8_t *buf, int size)
{
    hio *h = opaque;
    pthread_mutex_lock(&h->mu);
    for (;;) {
        if (cur_gen() != h->my_gen) { pthread_mutex_unlock(&h->mu); return AVERROR_EXIT; }
        if (h->size >= 0 && h->pos >= h->size) { pthread_mutex_unlock(&h->mu); return AVERROR_EOF; }
        if (h->pos < h->base || h->pos > h->base + h->len) hio_restart(h);
        long long avail = h->base + h->len - h->pos;
        if (avail > 0) {
            int n = avail < size ? (int)avail : size;
            for (int done = 0; done < n;) {
                long long at = (h->pos + done) % HBUF;
                int c = n - done;
                if (at + c > HBUF) c = (int)(HBUF - at);
                memcpy(buf + done, h->buf + at, (size_t)c);
                done += c;
            }
            h->pos += n;
            st_ahead = h->base + h->len - h->pos;
            pthread_cond_broadcast(&h->cv); /* room for the fetcher */
            pthread_mutex_unlock(&h->mu);
            return n;
        }
        if (h->eof) { pthread_mutex_unlock(&h->mu); return AVERROR_EOF; }
        if (h->err) { pthread_mutex_unlock(&h->mu); return AVERROR(EIO); }
        hio_wait(h);
    }
}

static int64_t hio_seek(void *opaque, int64_t off, int whence)
{
    hio *h = opaque;
    whence &= ~AVSEEK_FORCE;
    pthread_mutex_lock(&h->mu);
    if (whence == AVSEEK_SIZE) {
        while (!h->size_known && !h->err && cur_gen() == h->my_gen) hio_wait(h);
        long long s = h->size;
        pthread_mutex_unlock(&h->mu);
        return s;
    }
    long long np = whence == SEEK_SET ? off : whence == SEEK_CUR ? h->pos + off : whence == SEEK_END && h->size >= 0 ? h->size + off : -1;
    if (np < 0) { pthread_mutex_unlock(&h->mu); return -1; }
    h->pos = np;
    /* inside the buffer, or just ahead of the download: no new connection */
    if (np < h->base || np > h->base + h->len + 384 * 1024 || ((h->eof || h->err) && np > h->base + h->len)) hio_restart(h);
    pthread_mutex_unlock(&h->mu);
    return np;
}

static int interrupt_cb(void *opaque)
{
    return cur_gen() != *(int *)opaque;
}

/* --------------------------------------------------------------- decoder */

typedef struct {
    AVFormatContext *fmt;
    AVIOContext *avio;
    hio *h;
    AVCodecContext *dec;
    SwrContext *swr;
    int si;
    int gen_box;
} source;

static void src_close(source *s)
{
    swr_free(&s->swr);
    avcodec_free_context(&s->dec);
    if (s->fmt) avformat_close_input(&s->fmt);
    if (s->avio) { av_freep(&s->avio->buffer); avio_context_free(&s->avio); }
    hio_close(s->h);
    memset(s, 0, sizeof *s);
}

static int src_open(source *s, const char *src, const char *hd, int my_gen, char *err, size_t errlen)
{
    memset(s, 0, sizeof *s);
    s->gen_box = my_gen;
    s->fmt = avformat_alloc_context();
    s->fmt->interrupt_callback.callback = interrupt_cb;
    s->fmt->interrupt_callback.opaque = &s->gen_box;
    const char *open_name = src;
    if (!strncmp(src, "http://", 7) || !strncmp(src, "https://", 8)) {
        s->h = hio_new(src, hd, my_gen);
        if (!s->h) {
            snprintf(err, errlen, "Out of memory");
            avformat_free_context(s->fmt);
            s->fmt = NULL;
            return -1;
        }
        unsigned char *b = av_malloc(65536);
        s->avio = avio_alloc_context(b, 65536, 0, s->h, hio_read, NULL, hio_seek);
        s->fmt->pb = s->avio;
        s->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        open_name = NULL;
    }
    int r = avformat_open_input(&s->fmt, open_name, NULL, NULL);
    if (r < 0) {
        s->fmt = NULL;
        char e[64];
        av_strerror(r, e, sizeof e);
        snprintf(err, errlen, "Cannot open file (%s)", e);
        src_close(s);
        return r;
    }
    s->fmt->probesize = 512 * 1024;
    if (avformat_find_stream_info(s->fmt, NULL) < 0) fprintf(stderr, "[player] no stream info for %s\n", src);
    const AVCodec *codec = NULL;
    s->si = av_find_best_stream(s->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (s->si < 0 || !codec) {
        snprintf(err, errlen, "No playable audio in the file");
        src_close(s);
        return -1;
    }
    s->dec = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(s->dec, s->fmt->streams[s->si]->codecpar);
    if (avcodec_open2(s->dec, codec, NULL) < 0) {
        snprintf(err, errlen, "Audio format not supported");
        src_close(s);
        return -1;
    }
    AVChannelLayout out = AV_CHANNEL_LAYOUT_STEREO;
    if (s->dec->ch_layout.nb_channels == 0) av_channel_layout_default(&s->dec->ch_layout, 2);
    if (swr_alloc_set_opts2(&s->swr, &out, AV_SAMPLE_FMT_S16, RATE, &s->dec->ch_layout, s->dec->sample_fmt,
                            s->dec->sample_rate, 0, NULL) < 0 || swr_init(s->swr) < 0) {
        snprintf(err, errlen, "Audio conversion failed");
        src_close(s);
        return -1;
    }
    return 0;
}

/* converted output buffer */
static int16_t *cbuf, *sbuf;
static int cbuf_cap, sbuf_cap;

static int push_sonic(sonicStream son, const int16_t *pcm, int n, int my_gen)
{
    if (n > 0) sonicWriteShortToStream(son, pcm, n);
    int avail;
    while ((avail = sonicSamplesAvailable(son)) > 0) {
        if (avail > sbuf_cap) { sbuf_cap = avail + 4096; sbuf = realloc(sbuf, (size_t)sbuf_cap * 4); }
        int k = sonicReadShortFromStream(son, sbuf, avail);
        if (k <= 0) break;
        if (ring_write(sbuf, k, my_gen)) return -1;
    }
    return 0;
}

static void set_error(int my_gen, const char *msg)
{
    pthread_mutex_lock(&m);
    if (gen == my_gen) {
        err_flag = 1;
        if (!err_msg[0]) snprintf(err_msg, sizeof err_msg, "%s", msg);
        loading = 0;
    }
    pthread_mutex_unlock(&m);
}

/* decodes the book from target until the end, or until a newer command */
static void decode_from(const ptrack *tr, int n, const char *hd, double target, double sp, int my_gen)
{
    int i = 0;
    while (i < n - 1 && target >= tr[i].start + tr[i].dur) i++;
    sonicStream son = sonicCreateStream(RATE, 2);
    sonicSetSpeed(son, (float)sp);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    for (; i < n; i++) {
        double off = target - tr[i].start; /* seek inside this file */
        if (off < 0.05) off = 0;
        if (i > 0 && off == 0) { /* re-anchor the clock at each file start */
            pthread_mutex_lock(&m);
            if (gen == my_gen) add_anchor(wr_total, tr[i].start, sp);
            pthread_mutex_unlock(&m);
        }
        source s;
        char err[160] = "";
        if (src_open(&s, tr[i].src, hd, my_gen, err, sizeof err)) {
            if (cur_gen() == my_gen) {
                fprintf(stderr, "[player] %s: %s\n", tr[i].src, err);
                set_error(my_gen, err);
            }
            goto done;
        }
        if (s.h) {
            pthread_mutex_lock(&s.h->mu);
            s.h->dur = tr[i].dur;
            if (s.h->size > 0 && tr[i].dur > 0) st_bps = s.h->size / tr[i].dur;
            pthread_mutex_unlock(&s.h->mu);
        }
        AVStream *st = s.fmt->streams[s.si];
        double tb = av_q2d(st->time_base);
        if (off > 0) {
            int64_t ts = (int64_t)(off / tb);
            if (st->start_time != AV_NOPTS_VALUE) ts += st->start_time;
            if (av_seek_frame(s.fmt, s.si, ts, AVSEEK_FLAG_BACKWARD) < 0)
                av_seek_frame(s.fmt, -1, (int64_t)(off * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(s.dec);
        }
        double t0 = st->start_time != AV_NOPTS_VALUE ? st->start_time * tb : 0;
        int aborted = 0, eof = 0;
        while (!aborted) {
            int r = eof ? 0 : av_read_frame(s.fmt, pkt);
            if (r < 0) {
                if (cur_gen() != my_gen) { aborted = 1; break; }
                eof = 1;
                avcodec_send_packet(s.dec, NULL); /* drain */
            } else if (!eof) {
                if (pkt->stream_index == s.si) avcodec_send_packet(s.dec, pkt);
                av_packet_unref(pkt);
            }
            int got = 0;
            while (avcodec_receive_frame(s.dec, fr) == 0) {
                got = 1;
                int drop = 0;
                if (off > 0) { /* sample-accurate start after a seek */
                    int64_t pts = fr->best_effort_timestamp;
                    if (pts != AV_NOPTS_VALUE) {
                        double fs = pts * tb - t0, fe = fs + (double)fr->nb_samples / fr->sample_rate;
                        if (fe <= off) { av_frame_unref(fr); continue; }
                        if (fs < off) drop = (int)((off - fs) * RATE);
                    }
                    off = 0;
                }
                int outn = swr_get_out_samples(s.swr, fr->nb_samples);
                if (outn > cbuf_cap) { cbuf_cap = outn + 4096; cbuf = realloc(cbuf, (size_t)cbuf_cap * 4); }
                uint8_t *o = (uint8_t *)cbuf;
                int k = swr_convert(s.swr, &o, outn, (const uint8_t **)fr->extended_data, fr->nb_samples);
                av_frame_unref(fr);
                if (k > drop && push_sonic(son, cbuf + drop * 2, k - drop, my_gen)) { aborted = 1; break; }
            }
            if (eof && !got) break;
        }
        if (!aborted) { /* flush the resampler */
            int outn = swr_get_out_samples(s.swr, 0);
            if (outn > 0) {
                if (outn > cbuf_cap) { cbuf_cap = outn + 4096; cbuf = realloc(cbuf, (size_t)cbuf_cap * 4); }
                uint8_t *o = (uint8_t *)cbuf;
                int k = swr_convert(s.swr, &o, outn, NULL, 0);
                if (k > 0 && push_sonic(son, cbuf, k, my_gen)) aborted = 1;
            }
        }
        int net_failed = 0;
        if (s.h) {
            pthread_mutex_lock(&s.h->mu);
            net_failed = s.h->err;
            pthread_mutex_unlock(&s.h->mu);
        }
        src_close(&s);
        if (aborted) goto done;
        if (net_failed && cur_gen() == my_gen) { /* do not skip the rest of the file */
            set_error(my_gen, "Network error - check Wi-Fi / server");
            goto done;
        }
        target = tr[i].start + tr[i].dur; /* next file from its start */
    }
    sonicFlushStream(son);
    if (push_sonic(son, NULL, 0, my_gen) == 0) {
        pthread_mutex_lock(&m);
        if (gen == my_gen) input_done = 1;
        pthread_mutex_unlock(&m);
    }
done:
    av_frame_free(&fr);
    av_packet_free(&pkt);
    sonicDestroyStream(son);
}

static void *decoder_thread(void *u)
{
    (void)u;
    int done_gen = -1;
    for (;;) {
        pthread_mutex_lock(&m);
        while (!have_book || done_gen == gen) pthread_cond_wait(&cv_work, &m);
        int my_gen = gen;
        double target = seek_target, sp = speed;
        int n = ntracks;
        ptrack *tr = malloc(sizeof *tr * (size_t)n);
        memcpy(tr, tracks, sizeof *tr * (size_t)n);
        char hd[sizeof hdrs];
        memcpy(hd, hdrs, sizeof hd);
        pthread_mutex_unlock(&m);
        decode_from(tr, n, hd, target, sp, my_gen);
        free(tr);
        done_gen = my_gen;
    }
    return NULL;
}

/* -------------------------------------------------------------------- API */

int player_init(void)
{
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "[player] SDL audio: %s\n", SDL_GetError());
        return -1;
    }
    SDL_AudioSpec want = { 0 }, have;
    want.freq = RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 2048;
    want.callback = audio_cb;
    dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!dev) {
        fprintf(stderr, "[player] open audio: %s\n", SDL_GetError());
        return -1;
    }
    fprintf(stderr, "[player] audio %d Hz, %d ch, driver %s\n", have.freq, have.channels, SDL_GetCurrentAudioDriver());
    pthread_t t;
    pthread_create(&t, NULL, decoder_thread, NULL);
    pthread_detach(t);
    return 0;
}

static void restart_locked(double pos)
{
    gen++;
    if (pos < 0) pos = 0;
    if (total > 0 && pos > total) pos = total;
    seek_target = pos;
    rd_total = wr_total; /* drop what is buffered */
    nanch = 0;
    add_anchor(wr_total, pos, speed);
    input_done = 0;
    err_flag = 0;
    err_msg[0] = 0;
    loading = 1;
    pthread_cond_broadcast(&cv_work);
    pthread_cond_broadcast(&cv_space);
}

void player_open(const ptrack *t, int n, const char *hd, double pos, int paused)
{
    pthread_mutex_lock(&m);
    free(tracks);
    tracks = malloc(sizeof *t * (size_t)(n > 0 ? n : 1));
    memcpy(tracks, t, sizeof *t * (size_t)n);
    ntracks = n;
    snprintf(hdrs, sizeof hdrs, "%s", hd ? hd : "");
    total = n ? t[n - 1].start + t[n - 1].dur : 0;
    have_book = n > 0;
    paused_flag = paused;
    fade = 256;
    restart_locked(pos);
    pthread_mutex_unlock(&m);
    if (dev) SDL_PauseAudioDevice(dev, paused);
}

void player_close(void)
{
    pthread_mutex_lock(&m);
    have_book = 0;
    gen++;
    rd_total = wr_total;
    nanch = 0;
    loading = 0;
    pthread_cond_broadcast(&cv_space);
    pthread_mutex_unlock(&m);
    if (dev) SDL_PauseAudioDevice(dev, 1);
}

void player_pause(int p)
{
    pthread_mutex_lock(&m);
    paused_flag = p;
    pthread_mutex_unlock(&m);
    if (dev) SDL_PauseAudioDevice(dev, p);
}

void player_seek(double pos)
{
    pthread_mutex_lock(&m);
    if (have_book) restart_locked(pos);
    pthread_mutex_unlock(&m);
}

double player_pos(void)
{
    pthread_mutex_lock(&m);
    double p = pos_locked();
    pthread_mutex_unlock(&m);
    return p;
}

double player_dur(void)
{
    pthread_mutex_lock(&m);
    double d = total;
    pthread_mutex_unlock(&m);
    return d;
}

int player_state(void)
{
    pthread_mutex_lock(&m);
    int s = !have_book ? PS_IDLE
            : err_flag ? PS_ERROR
            : input_done && rd_total >= wr_total ? PS_ENDED
            : paused_flag ? PS_PAUSED
            : loading ? PS_LOADING
            : PS_PLAYING;
    pthread_mutex_unlock(&m);
    return s;
}

const char *player_err(void)
{
    static char copy[160];
    pthread_mutex_lock(&m);
    snprintf(copy, sizeof copy, "%s", err_msg[0] ? err_msg : "Playback error");
    pthread_mutex_unlock(&m);
    return copy;
}

void player_set_speed(double s)
{
    if (s < 0.5) s = 0.5;
    if (s > 3.0) s = 3.0;
    pthread_mutex_lock(&m);
    if (fabs(s - speed) > 0.001) {
        double p = pos_locked();
        speed = s;
        if (have_book) restart_locked(p);
    }
    pthread_mutex_unlock(&m);
}

double player_speed(void)
{
    pthread_mutex_lock(&m);
    double s = speed;
    pthread_mutex_unlock(&m);
    return s;
}

void player_set_volume(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 150) pct = 150;
    pthread_mutex_lock(&m);
    volume = pct;
    pthread_mutex_unlock(&m);
}

int player_volume(void)
{
    pthread_mutex_lock(&m);
    int v = volume;
    pthread_mutex_unlock(&m);
    return v;
}

void player_set_fade(int f)
{
    pthread_mutex_lock(&m);
    fade = f < 0 ? 0 : f > 256 ? 256 : f;
    pthread_mutex_unlock(&m);
}
