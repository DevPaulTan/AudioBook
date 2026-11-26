/* Audiobookshelf REST client (blocking; call from worker threads). */
#ifndef ABS_H
#define ABS_H

#include "book.h"

typedef struct {
    char id[64], name[128], media_type[16];
} abs_lib;

void abs_init(const char *app_dir);   /* loads abs.cfg */
int abs_logged_in(void);
const char *abs_server(void);
const char *abs_user(void);
void abs_logout(void);

/* Checks the URL (GET /status) and logs in. 0 = ok, else err filled. */
int abs_login(const char *server, const char *user, const char *pass, char *err, size_t errlen);
/* Uses an API key (Settings > API Keys in Audiobookshelf 2.26+) instead of a password */
int abs_login_key(const char *server, const char *key, char *err, size_t errlen);

int abs_libraries(abs_lib *out, int max, char *err, size_t errlen);
/* sort: 0 title, 1 author, 2 recently added, 3 duration */
int abs_items(const char *lib, int page, int limit, int sort, book *out, int max, int *total, char *err, size_t errlen);
/* matching series + authors first, then books; *out is malloc'ed */
int abs_search(const char *lib, const char *q, book **out, char *err, size_t errlen);
/* series sort: 0 name, 1 recently added, 2 number of books */
int abs_series(const char *lib, int page, int limit, int sort, book *out, int max, int *total, char *err, size_t errlen);
int abs_series_books(const char *lib, const char *sid, const char *sname, book **out, char *err, size_t errlen);
int abs_authors(const char *lib, book **out, char *err, size_t errlen);
int abs_author_books(const char *lib, const char *aid, book **out, char *err, size_t errlen);
int abs_collections(const char *lib, book **out, char *err, size_t errlen);
int abs_collection_books(const char *cid, book **out, char *err, size_t errlen);
typedef struct {
    char id[48], label[96];
    book *items;
    int n;
} abs_shelf;
int abs_personalized(const char *lib, abs_shelf *out, int max, char *err, size_t errlen);
int natcmp(const char *a, const char *b);
/* a small text file of an item (subtitles); malloc'ed, NULL on error */
char *abs_file_text(const char *id, const char *ino);
int abs_in_progress(book *out, int max, char *err, size_t errlen);
int abs_item(const char *id, book_detail *d, char *err, size_t errlen);
int abs_refresh_progress(void); /* re-reads the user's progress list */
void abs_apply_progress(book *b);

/* play session: fills tracks (URLs) and the server's position */
int abs_play(const char *id, ptrack **tr, int *n, double *cur, char *session, size_t slen, char *err, size_t errlen);
int abs_sync(const char *session, double cur, double listened, double dur);
int abs_close_session(const char *session, double cur, double listened, double dur);
int abs_set_progress(const char *id, double cur, double dur, int finished);
/* 0 = ok (found), 1 = no progress yet, -1 = error */
int abs_get_progress(const char *id, double *cur, long long *last_update, int *finished);

/* "Authorization: Bearer ...\r\n" for streaming / downloads (current token) */
void abs_headers(char *dst, size_t n);
/* called by the player on HTTP 401: refreshes the token, returns new headers or NULL */
const char *abs_refresh_headers(void);
void abs_cover_url(const char *id, int width, char *dst, size_t n);
/* absolute URL for a server path ("/api/...") */
void abs_url(const char *path, char *dst, size_t n);

#endif
