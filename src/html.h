/* html.h - render HTML mail as styled text */
#ifndef HOOPOE_HTML_H
#define HOOPOE_HTML_H

#include <stddef.h>
#include "mime.h"

/* Lay out html for width columns. Returns the text (lines joined by
 * \n) and fills ri (may be NULL): the links in it (sorted; links
 * without visible text have start = end = SIZE_MAX), the style spans,
 * placed images (asking ri->image_cb) and remote images not shown.
 * NULL if the document cannot be parsed at all. */
char *html_render(const char *html, size_t len, int width, mime_render_info *ri);
/* use ascii instead of box drawing / bullets */
void html_set_ascii(int on);

#endif
