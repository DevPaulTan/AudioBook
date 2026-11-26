/* Cover art cache: downloads + decodes (JPEG/PNG) in a background thread,
 * centre-crops to a square and scales to the requested size. */
#ifndef IMG_H
#define IMG_H

#include <stdint.h>

typedef struct {
    int size;      /* width = height */
    uint32_t *px;  /* ARGB */
    uint32_t avg;  /* average colour (for backgrounds) */
} image;

void img_start(void);
/* Ready image or NULL (then it is queued). Only call from the UI thread; the
 * pointer is valid until the next img_get call. */
const image *img_get(const char *url, int size);
/* Loads a local file synchronously (for tests), or NULL. */
int img_failed(const char *url, int size);

#endif
