/* sixel.h - inline images in the terminal via DEC sixel graphics */
#ifndef HOOPOE_SIXEL_H
#define HOOPOE_SIXEL_H

#include <stddef.h>

/* Probe the terminal (must be called before curses initialisation):
 * whether it advertises sixel support (DA1 attribute 4) and the size
 * of a character cell in pixels. */
void sixel_probe(int *supported, int *cell_w, int *cell_h);

/* Refresh the cell size from TIOCGWINSZ (after a resize). Returns 0 if
 * the terminal does not report pixel sizes. */
int sixel_cell_size(int *cell_w, int *cell_h);

/* Encode an image (any format ImageMagick understands) as a sixel
 * sequence fitting max_w x max_h pixels (never upscaled). Returns NULL
 * on failure. *w / *h receive the final pixel size. */
char *sixel_encode(const unsigned char *data, size_t len, int max_w, int max_h,
                   size_t *outlen, int *w, int *h);

/* A sixel sequence decoded for cropping (only sequences hoopoe made). */
typedef struct sixel_img sixel_img;
sixel_img *sixel_decode(const char *six, size_t len); /* NULL if unusable */
void sixel_img_free(sixel_img *im);
int sixel_img_height(const sixel_img *im);            /* in pixels */
/* a sixel sequence of pixel rows y0 .. y0+h-1 (malloc'd) */
char *sixel_crop(const sixel_img *im, int y0, int h, size_t *outlen);

#endif
