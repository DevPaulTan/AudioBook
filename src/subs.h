/* Subtitles / captions for audiobooks: .srt, .vtt and .lrc files next to the audio. */
#ifndef SUBS_H
#define SUBS_H

#include "book.h"

typedef struct {
    double start, end; /* book time, seconds */
    char *text;
} cue;

typedef struct {
    cue *c;
    int n, cap;
} subs;

int subs_is_sub(const char *name);
/* adds the cues of one file (SRT, WebVTT or LRC), shifted by offset seconds */
void subs_parse(subs *s, const char *data, double offset);
void subs_finish(subs *s); /* sorts, fills missing end times */
/* drops cues (index >= from) that start after until (the end of their audio file) */
void subs_clip(subs *s, int from, double until);
void subs_free(subs *s);
/* the cue being spoken (last one started), -1 before the first */
int subs_current(const subs *s, double t);
/* audio file a subtitle file belongs to (same name without extension and
 * "001 " prefix), -1 = none */
int subs_match(const char *subname, const bfile *files, int nfiles);

#endif
