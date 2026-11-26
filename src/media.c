#define _GNU_SOURCE
#include "media.h"

#include <libavformat/avformat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static void tag(AVDictionary *d, const char *key, char *dst, size_t n)
{
    AVDictionaryEntry *e = av_dict_get(d, key, NULL, 0);
    if (e && e->value && e->value[0] && !dst[0]) snprintf(dst, n, "%s", e->value);
}

int media_probe(const char *path, media_info *mi, const char *cover_out)
{
    memset(mi, 0, sizeof *mi);
    AVFormatContext *f = NULL;
    if (avformat_open_input(&f, path, NULL, NULL) < 0) return -1;
    /* mp3 durations come from the header (Xing/bitrate); no full scan */
    if (f->duration == AV_NOPTS_VALUE || f->nb_streams == 0) avformat_find_stream_info(f, NULL);
    if (f->duration != AV_NOPTS_VALUE) mi->dur = f->duration / (double)AV_TIME_BASE;
    tag(f->metadata, "title", mi->title, sizeof mi->title);
    tag(f->metadata, "artist", mi->artist, sizeof mi->artist);
    tag(f->metadata, "album_artist", mi->artist, sizeof mi->artist);
    tag(f->metadata, "author", mi->artist, sizeof mi->artist);
    tag(f->metadata, "album", mi->album, sizeof mi->album);
    tag(f->metadata, "composer", mi->narrator, sizeof mi->narrator);
    for (unsigned i = 0; i < f->nb_streams; i++) {
        tag(f->streams[i]->metadata, "title", mi->title, sizeof mi->title);
        if (cover_out && (f->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC) && f->streams[i]->attached_pic.size > 0) {
            FILE *o = fopen(cover_out, "wb");
            if (o) {
                fwrite(f->streams[i]->attached_pic.data, 1, (size_t)f->streams[i]->attached_pic.size, o);
                fclose(o);
            }
            cover_out = NULL;
        }
    }
    if (f->nb_chapters > 0) {
        mi->ch = calloc(f->nb_chapters, sizeof *mi->ch);
        for (unsigned i = 0; i < f->nb_chapters; i++) {
            AVChapter *c = f->chapters[i];
            double tb = av_q2d(c->time_base);
            chapter *o = &mi->ch[mi->nch++];
            o->start = c->start * tb;
            o->end = c->end * tb;
            tag(c->metadata, "title", o->title, sizeof o->title);
            if (!o->title[0]) snprintf(o->title, sizeof o->title, "Chapter %u", i + 1);
        }
    }
    avformat_close_input(&f);
    return 0;
}

void media_free(media_info *mi)
{
    free(mi->ch);
    mi->ch = NULL;
    mi->nch = 0;
}

int media_is_audio(const char *name)
{
    const char *d = strrchr(name, '.');
    if (!d) return 0;
    static const char *ext[] = { ".mp3", ".m4b", ".m4a", ".mp4", ".aac", ".ogg", ".oga", ".opus", ".flac", ".wav",
                                 ".wma", ".mka", ".aiff", NULL };
    for (int i = 0; ext[i]; i++)
        if (!strcasecmp(d, ext[i])) return 1;
    return 0;
}
