#define _GNU_SOURCE
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "tls.h"

typedef struct {
    int fd;
    void *tls;
    int timeout_ms;
} conn;

static int conn_write(conn *c, const char *buf, size_t n)
{
    size_t off = 0;
    while (off < n) {
        int k = c->tls ? tls_write(c->tls, buf + off, (int)(n - off)) : (int)send(c->fd, buf + off, n - off, MSG_NOSIGNAL);
        if (k <= 0) {
            if (!c->tls && k < 0 && errno == EINTR) continue;
            return -1;
        }
        off += (size_t)k;
    }
    return 0;
}

static int conn_read(conn *c, char *buf, int n)
{
    if (!c->tls || !tls_pending(c->tls)) {
        struct pollfd p = { c->fd, POLLIN, 0 };
        int k = poll(&p, 1, c->timeout_ms);
        if (k <= 0) return -2; /* timeout */
    }
    if (c->tls) return tls_read(c->tls, buf, n);
    int k;
    do k = (int)recv(c->fd, buf, (size_t)n, 0);
    while (k < 0 && errno == EINTR);
    return k;
}

static int tcp_connect(const char *host, int port, int timeout_ms, char *err, size_t errlen)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    int g = getaddrinfo(host, ps, &hints, &res);
    if (g) {
        snprintf(err, errlen, "DNS: %s", gai_strerror(g));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        int fl = fcntl(fd, F_GETFL);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int r = connect(fd, a->ai_addr, a->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS) {
            struct pollfd p = { fd, POLLOUT, 0 };
            if (poll(&p, 1, timeout_ms) == 1) {
                int e = 0;
                socklen_t el = sizeof e;
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
                r = e ? -1 : 0;
                errno = e;
            } else {
                r = -1;
                errno = ETIMEDOUT;
            }
        }
        if (r == 0) {
            fcntl(fd, F_SETFL, fl);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            break;
        }
        snprintf(err, errlen, "connect: %s", strerror(errno));
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* splits http(s)://host[:port]/path */
static int parse_url(const char *url, int *https, char *host, size_t hl, int *port, const char **path)
{
    const char *p;
    if (!strncmp(url, "http://", 7)) { *https = 0; p = url + 7; *port = 80; }
    else if (!strncmp(url, "https://", 8)) { *https = 1; p = url + 8; *port = 443; }
    else return -1;
    const char *slash = strchr(p, '/');
    size_t n = slash ? (size_t)(slash - p) : strlen(p);
    if (n == 0 || n >= hl) return -1;
    memcpy(host, p, n);
    host[n] = 0;
    char *colon = strrchr(host, ':');
    if (colon && !strchr(host, ']')) { *port = atoi(colon + 1); *colon = 0; }
    *path = slash ? slash : "/";
    return 0;
}

static int one_request(const char *method, const char *url, const char *body, const char *hdrs, int timeout_ms,
                       http_resp *r, char *location, size_t loclen)
{
    int https, port;
    char host[256];
    const char *path;
    if (parse_url(url, &https, host, sizeof host, &port, &path)) {
        snprintf(r->err, sizeof r->err, "bad URL");
        return -1;
    }
    int fd = tcp_connect(host, port, timeout_ms, r->err, sizeof r->err);
    if (fd < 0) return -1;
    conn c = { fd, NULL, timeout_ms };
    if (https) {
        c.tls = tls_open(fd, host, r->err, sizeof r->err);
        if (!c.tls) { close(fd); return -1; }
    }
    /* POST always sends a body; PUT/DELETE when one is given. A body that is not
     * JSON is sent as a form (OAuth token requests). */
    int post = !strcmp(method, "POST") || !strcmp(method, "PATCH") ||
               (body && (!strcmp(method, "PUT") || !strcmp(method, "DELETE")));
    if (post && !body) body = "{}";
    const char *ctype = body && body[0] != '{' && body[0] != '[' ? "application/x-www-form-urlencoded" : "application/json";
    size_t bl = body ? strlen(body) : 0;
    size_t hn = 600 + strlen(path) + strlen(host) + (hdrs ? strlen(hdrs) : 0);
    char *req = malloc(hn + bl);
    int n = snprintf(req, hn,
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: rg35xx-audiobooks/1.0\r\nAccept: */*\r\n"
                     "Accept-Encoding: identity\r\nConnection: close\r\n",
                     method, path, host);
    /* hdrs: complete header lines ("Name: value\r\n...") */
    if (hdrs) n += snprintf(req + n, hn - (size_t)n, "%s", hdrs);
    if (post) n += snprintf(req + n, hn - (size_t)n, "Content-Type: %s\r\nContent-Length: %zu\r\n", ctype, bl);
    n += snprintf(req + n, hn - (size_t)n, "\r\n");
    if (bl) { memcpy(req + n, body, bl); n += (int)bl; }
    int wr = conn_write(&c, req, (size_t)n);
    free(req);
    if (wr) {
        snprintf(r->err, sizeof r->err, "send failed");
        tls_close(c.tls);
        close(fd);
        return -1;
    }

    size_t cap = 16384, len = 0;
    char *buf = malloc(cap + 1);
    int k, ok = 1;
    while ((k = conn_read(&c, buf + len, (int)(cap - len))) > 0) {
        len += (size_t)k;
        if (len == cap) {
            if (cap >= 64u * 1024 * 1024) { ok = 0; break; }
            cap *= 2;
            buf = realloc(buf, cap + 1);
        }
    }
    if (k == -2) { snprintf(r->err, sizeof r->err, "timeout"); ok = len > 0; }
    tls_close(c.tls);
    close(fd);
    buf[len] = 0;
    char *he = strstr(buf, "\r\n\r\n");
    if (!ok || !he || strncmp(buf, "HTTP/1.", 7)) {
        if (!r->err[0]) snprintf(r->err, sizeof r->err, "bad response");
        free(buf);
        return -1;
    }
    r->status = atoi(buf + 9);
    *he = 0;
    char *bodyp = he + 4;
    size_t blen = len - (size_t)(bodyp - buf);
    int chunked = 0;
    long clen = -1;
    for (char *line = strstr(buf, "\r\n"); line; line = strstr(line, "\r\n")) {
        line += 2;
        if (!strncasecmp(line, "Transfer-Encoding:", 18) && strcasestr(line, "chunked")) chunked = 1;
        else if (!strncasecmp(line, "Content-Length:", 15)) clen = atol(line + 15);
        else if (!strncasecmp(line, "Location:", 9) && location) {
            const char *v = line + 9;
            while (*v == ' ') v++;
            size_t vl = strcspn(v, "\r\n");
            if (vl < loclen) { memcpy(location, v, vl); location[vl] = 0; }
        }
    }
    if (chunked) { /* decode in place */
        char *src = bodyp, *end = bodyp + blen, *dst = bodyp;
        while (src < end) {
            long cl = strtol(src, NULL, 16);
            char *nl = strstr(src, "\r\n");
            if (!nl || cl <= 0) break;
            src = nl + 2;
            if (src + cl > end) cl = end - src;
            memmove(dst, src, (size_t)cl);
            dst += cl;
            src += cl + 2;
        }
        blen = (size_t)(dst - bodyp);
    } else if (clen >= 0 && (size_t)clen < blen) {
        blen = (size_t)clen;
    }
    memmove(buf, bodyp, blen);
    buf[blen] = 0;
    r->body = buf;
    r->len = blen;
    return 0;
}

int http_request(const char *method, const char *url, const char *json_body, int timeout_ms, http_resp *r)
{
    return http_request_h(method, url, json_body, NULL, timeout_ms, r);
}

int http_request_h(const char *method, const char *url, const char *json_body, const char *auth, int timeout_ms,
                   http_resp *r)
{
    char h[4096];
    if (auth) snprintf(h, sizeof h, "Authorization: %s\r\n", auth);
    return http_request_x(method, url, json_body, auth ? h : NULL, timeout_ms, r);
}

int http_request_x(const char *method, const char *url, const char *json_body, const char *hdrs, int timeout_ms,
                   http_resp *r)
{
    const char *auth = hdrs;
    memset(r, 0, sizeof *r);
    char cur[2048], loc[2048];
    snprintf(cur, sizeof cur, "%s", url);
    for (int hop = 0; hop < 4; hop++) {
        loc[0] = 0;
        http_free(r);
        if (one_request(method, cur, json_body, auth, timeout_ms, r, loc, sizeof loc)) {
            r->status = 0;
            return -1;
        }
        if ((r->status == 301 || r->status == 302 || r->status == 303 || r->status == 307 || r->status == 308) &&
            loc[0]) {
            if (loc[0] == '/') { /* relative: keep scheme + host */
                char base[2048];
                snprintf(base, sizeof base, "%s", cur);
                char *p = strstr(base, "://");
                p = p ? strchr(p + 3, '/') : NULL;
                if (p) *p = 0;
                snprintf(cur, sizeof cur, "%s%s", base, loc);
            } else {
                snprintf(cur, sizeof cur, "%s", loc);
            }
            continue;
        }
        return 0;
    }
    return 0;
}

/* ------------------------------------------------------------ streaming */

struct http_stream {
    conn c;
    char *pend;          /* body bytes received together with the headers */
    size_t pend_len, pend_off;
    long long remaining; /* body bytes left (-1 = unknown, until close) */
};

http_stream *http_stream_open(const char *url, const char *hdrs, long long offset, int timeout_ms,
                              int *status, long long *total, char *err, size_t errlen)
{
    char cur[2048];
    snprintf(cur, sizeof cur, "%s", url);
    *status = 0;
    if (total) *total = -1;
    for (int hop = 0; hop < 4; hop++) {
        int https, port;
        char host[256];
        const char *path;
        if (parse_url(cur, &https, host, sizeof host, &port, &path)) { snprintf(err, errlen, "bad URL"); return NULL; }
        int fd = tcp_connect(host, port, timeout_ms, err, errlen);
        if (fd < 0) return NULL;
        conn c = { fd, NULL, timeout_ms };
        if (https && !(c.tls = tls_open(fd, host, err, errlen))) { close(fd); return NULL; }
        char req[6144];
        int n = snprintf(req, sizeof req,
                         "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: rg35xx-audiobooks/1.0\r\nAccept: */*\r\n"
                         "Accept-Encoding: identity\r\nConnection: close\r\n%s",
                         path, host, hdrs ? hdrs : "");
        if (offset > 0) n += snprintf(req + n, sizeof req - (size_t)n, "Range: bytes=%lld-\r\n", offset);
        n += snprintf(req + n, sizeof req - (size_t)n, "\r\n");
        if (n >= (int)sizeof req || conn_write(&c, req, (size_t)n)) {
            snprintf(err, errlen, "send failed");
            tls_close(c.tls); close(fd);
            return NULL;
        }
        /* read until the end of the headers */
        size_t cap = 8192, len = 0;
        char *buf = malloc(cap + 1), *he = NULL;
        int k;
        while (!he && (k = conn_read(&c, buf + len, (int)(cap - len))) > 0) {
            len += (size_t)k;
            buf[len] = 0;
            he = strstr(buf, "\r\n\r\n");
            if (!he && len == cap) {
                if (cap >= 65536) break;
                cap *= 2;
                buf = realloc(buf, cap + 1);
            }
        }
        if (!he || strncmp(buf, "HTTP/1.", 7)) {
            snprintf(err, errlen, len ? "bad response" : "no response");
            free(buf); tls_close(c.tls); close(fd);
            return NULL;
        }
        *status = atoi(buf + 9);
        *he = 0;
        long long clen = -1, rtotal = -1;
        char loc[2048] = "";
        int chunked = 0;
        for (char *line = strstr(buf, "\r\n"); line; line = strstr(line, "\r\n")) {
            line += 2;
            if (!strncasecmp(line, "Content-Length:", 15)) clen = atoll(line + 15);
            else if (!strncasecmp(line, "Content-Range:", 14)) { char *sl = strchr(line, '/'); if (sl && sl[1] != '*') rtotal = atoll(sl + 1); }
            else if (!strncasecmp(line, "Transfer-Encoding:", 18) && strcasestr(line, "chunked")) chunked = 1;
            else if (!strncasecmp(line, "Location:", 9)) {
                const char *v = line + 9;
                while (*v == ' ') v++;
                size_t vl = strcspn(v, "\r\n");
                if (vl < sizeof loc) { memcpy(loc, v, vl); loc[vl] = 0; }
            }
        }
        if (*status >= 300 && *status < 400 && loc[0]) {
            free(buf); tls_close(c.tls); close(fd);
            if (loc[0] == '/') {
                char base[2048];
                snprintf(base, sizeof base, "%s", cur);
                char *p = strstr(base, "://");
                p = p ? strchr(p + 3, '/') : NULL;
                if (p) *p = 0;
                snprintf(cur, sizeof cur, "%s%s", base, loc);
            } else snprintf(cur, sizeof cur, "%s", loc);
            continue;
        }
        if (chunked) { /* only plain bodies are supported for streaming */
            snprintf(err, errlen, "chunked response not supported");
            free(buf); tls_close(c.tls); close(fd);
            return NULL;
        }
        if (total) *total = *status == 206 ? rtotal : *status == 200 ? clen : -1;
        http_stream *s = calloc(1, sizeof *s);
        s->c = c;
        s->remaining = clen;
        char *body = he + 4;
        s->pend_len = len - (size_t)(body - buf);
        memmove(buf, body, s->pend_len);
        s->pend = buf;
        return s;
    }
    snprintf(err, errlen, "too many redirects");
    return NULL;
}

int http_stream_read(http_stream *s, void *dst, int n)
{
    if (s->remaining == 0) return 0;
    if (s->remaining > 0 && n > s->remaining) n = (int)s->remaining;
    int k;
    if (s->pend_off < s->pend_len) {
        k = (int)(s->pend_len - s->pend_off);
        if (k > n) k = n;
        memcpy(dst, s->pend + s->pend_off, (size_t)k);
        s->pend_off += (size_t)k;
    } else {
        k = conn_read(&s->c, dst, n);
        if (k == -2) return -2;
        if (k <= 0) return s->remaining < 0 ? 0 : -1;
    }
    if (s->remaining > 0) s->remaining -= k;
    return k;
}

void http_stream_close(http_stream *s)
{
    if (!s) return;
    tls_close(s->c.tls);
    close(s->c.fd);
    free(s->pend);
    free(s);
}

void http_free(http_resp *r)
{
    free(r->body);
    r->body = NULL;
    r->len = 0;
}

char *json_quote(char *dst, size_t n, const char *s)
{
    size_t o = 0;
    if (n < 3) { if (n) dst[0] = 0; return dst; }
    dst[o++] = '"';
    for (; *s && o + 8 < n; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { dst[o++] = '\\'; dst[o++] = (char)ch; }
        else if (ch < 32) o += (size_t)snprintf(dst + o, n - o, "\\u%04x", ch);
        else dst[o++] = (char)ch;
    }
    dst[o++] = '"';
    dst[o] = 0;
    return dst;
}

char *url_encode(char *dst, size_t n, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *s && o + 4 < n; s++) {
        unsigned char ch = (unsigned char)*s;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || strchr("-_.~", ch))
            dst[o++] = (char)ch;
        else { dst[o++] = '%'; dst[o++] = hex[ch >> 4]; dst[o++] = hex[ch & 15]; }
    }
    dst[o] = 0;
    return dst;
}
