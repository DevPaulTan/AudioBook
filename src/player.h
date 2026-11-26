/* Audio engine: plays a book made of one or more files (local paths or http(s)
 * URLs) as one continuous timeline. FFmpeg decodes, Sonic changes the speed
 * (pitch stays natural), SDL plays. All functions are thread-safe. */
#ifndef PLAYER_H
#define PLAYER_H

typedef struct {
    char src[1024]; /* local path or http(s) URL */
    double start;   /* position of the file inside the book (seconds) */
    double dur;     /* length of the file (seconds) */
} ptrack;

enum { PS_IDLE, PS_LOADING, PS_PLAYING, PS_PAUSED, PS_ENDED, PS_ERROR };

int player_init(void); /* opens the audio device; 0 = ok */
/* Replaces the current book. hdrs = extra HTTP header lines for URLs (auth), may be NULL.
 * Starts playing at pos (seconds into the book) unless paused is set. */
void player_open(const ptrack *tracks, int n, const char *hdrs, double pos, int paused);
void player_close(void);
void player_pause(int paused);
void player_seek(double pos); /* clamped to the book */
double player_pos(void);
double player_dur(void);
int player_state(void);      /* PS_* (PS_LOADING also while buffering) */
const char *player_err(void);
void player_set_speed(double s); /* 0.5 .. 3.0 */
double player_speed(void);
void player_set_volume(int pct); /* 0 .. 150 (above 100 = soft-limited boost) */
int player_volume(void);
/* called on HTTP 401 while streaming: returns fresh header lines or NULL */
void player_set_auth_hook(const char *(*fn)(void));
/* bytes downloaded so far (all streams), and seconds of audio buffered ahead (-1 = not streaming) */
void player_stream_stats(long long *total_bytes, double *ahead_secs);
/* audio fade (sleep timer): 0..256 */
void player_set_fade(int f);

#endif
