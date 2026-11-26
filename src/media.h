/* Reads metadata of local audio files with FFmpeg. */
#ifndef MEDIA_H
#define MEDIA_H

typedef struct {
    double start, end;
    char title[160];
} chapter;

typedef struct {
    double dur;
    char title[256], artist[160], album[256], narrator[160];
    chapter *ch; /* malloc'd, may be NULL */
    int nch;
} media_info;

/* 0 = ok. cover_out (optional) receives the embedded picture as a file. */
int media_probe(const char *path, media_info *mi, const char *cover_out);
void media_free(media_info *mi);
int media_is_audio(const char *name); /* by extension */

#endif
