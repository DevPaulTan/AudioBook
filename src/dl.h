/* Background downloads of Audiobookshelf books to the SD card. */
#ifndef DL_H
#define DL_H

#include <stddef.h>

enum { DL_NONE, DL_QUEUED, DL_RUNNING, DL_DONE, DL_FAILED };

void dl_start(void);
void dl_queue(const char *abs_id, const char *title);
void dl_cancel(const char *abs_id);
/* state of one book; frac = 0..1 while running */
int dl_state(const char *abs_id, double *frac, char *err, size_t errlen);
/* the running download, for the status bar: 1 = something running */
int dl_current(char *title, size_t n, double *frac, int *queued);
/* incremented whenever a download finishes (UI rescans local books) */
int dl_finished_count(void);

#endif
