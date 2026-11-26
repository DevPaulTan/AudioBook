/* Books on the SD card (own files + downloads from Audiobookshelf) and the
 * local progress store. */
#ifndef LOCAL_H
#define LOCAL_H

#include "book.h"

void local_init(const char *app_dir, const char *dl_root_setting);
const char *local_dl_root(void);      /* where downloads go */
int local_roots(char roots[][512], int max);

/* All local books (malloc'd array, caller frees). */
int local_scan(book **out);
/* Detail + playable tracks (probes the files when there is no book.json). */
int local_detail(const char *path, book_detail *d, ptrack **tr, int *n, char *err, size_t errlen);
/* Folder of a downloaded Audiobookshelf book, 0 = found */
int local_find_download(const char *abs_id, char *path, size_t n);
int local_delete(const char *path);
/* Writes book.json for a finished download */
int local_write_bookjson(const char *dir, const book_detail *d, const char *server);

/* progress, key = Audiobookshelf id or the local path */
void local_set_progress(const char *key, double cur, double dur, int finished, int synced);
int local_get_progress(const char *key, double *cur, double *dur, int *finished, long long *ts, int *synced);
/* Audiobookshelf ids with progress not yet sent to the server */
int local_unsynced(char ids[][64], int max);
void local_apply_progress(book *b);
/* most recently played local books first (for "Continue listening") */
int local_recent(book *all, int n, book *out, int max);

#endif
