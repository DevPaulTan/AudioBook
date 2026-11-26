/* Shared book model (Audiobookshelf items and local books). */
#ifndef BOOK_H
#define BOOK_H

#include <stddef.h>

#include "media.h"
#include "player.h"

/* what a list entry is: a book, or something that opens a list of books */
enum { BK_BOOK, BK_SERIES, BK_AUTHOR, BK_COLL };

typedef struct {
    int kind;           /* BK_* */
    int count;          /* series / author / collection: number of books; series: books finished in nfin */
    int nfin;
    char seq[16];       /* sequence inside the series being shown ("1", "2.5") */
    char lib[48];       /* Audiobookshelf library the entry came from */
    char id[64];        /* Audiobookshelf library item id ("" = local only); or series / author / collection id */
    char path[512];     /* local folder or file ("" = server only) */
    char title[256], author[160], narrator[160], series[192];
    double dur, cur, progress; /* seconds, seconds, 0..1 */
    int finished;
    long long last_update; /* progress time (ms since 1970) */
    char cover[768];    /* http(s) URL or file:/path */
} book;

typedef struct {
    double start, dur;
    char ino[48];       /* server file id */
    char name[256];     /* file name (local path for local books) */
    long long size;
} bfile;

typedef struct {
    book b;
    char desc[3000];
    char publisher[128], year[16], genres[160];
    char series_id[64], series_name[160]; /* first series of the book (server) */
    chapter *ch;
    int nch;
    bfile *files;
    int nfiles;
    bfile *subf;        /* subtitle files (.srt/.vtt/.lrc): server ino + name, or local path in name */
    int nsubf;
    char subtitle[256]; /* the book's subtitle text (metadata), not captions */
} book_detail;

void detail_free(book_detail *d);

#endif
