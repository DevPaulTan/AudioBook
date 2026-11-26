/* Minimal blocking HTTP/1.1 client (http + https via tls.c). */
#ifndef NET_H
#define NET_H

#include <stddef.h>

typedef struct {
    int status;   /* HTTP status, or 0 when the request failed */
    char *body;   /* malloc'd, NUL-terminated (may contain binary data, see len) */
    size_t len;
    char err[96];
} http_resp;

/* method "GET"/"POST"; body may be NULL (POST then sends an empty JSON body {}).
 * Follows up to 3 redirects. timeout_ms applies to connect and to each read. */
int http_request(const char *method, const char *url, const char *json_body, int timeout_ms, http_resp *r);
/* same with an Authorization header value (may be NULL) */
int http_request_h(const char *method, const char *url, const char *json_body, const char *auth, int timeout_ms,
                   http_resp *r);
/* same with raw extra header lines ("Name: value\r\n..."), may be NULL */
int http_request_x(const char *method, const char *url, const char *json_body, const char *hdrs, int timeout_ms,
                   http_resp *r);
void http_free(http_resp *r);

/* Streaming GET (big files): starts at byte offset (Range request). status gets the
 * HTTP status (206/200), total the full file size or -1. */
typedef struct http_stream http_stream;
http_stream *http_stream_open(const char *url, const char *hdrs, long long offset, int timeout_ms,
                              int *status, long long *total, char *err, size_t errlen);
/* >0 bytes, 0 = end, -1 error, -2 timeout */
int http_stream_read(http_stream *s, void *dst, int n);
void http_stream_close(http_stream *s);

/* Appends s to dst as a JSON string literal (with quotes), returns dst. */
char *json_quote(char *dst, size_t n, const char *s);
/* URL-encodes s (query component) into dst. */
char *url_encode(char *dst, size_t n, const char *s);

#endif
