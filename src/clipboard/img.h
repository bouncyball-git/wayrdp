#ifndef WAYRDP_CLIP_IMG_H
#define WAYRDP_CLIP_IMG_H

#include <stddef.h>
#include <stdint.h>

/* Clipboard image conversion between the RDP CF_DIB format (a BITMAPINFOHEADER +
 * pixels, no file header) and PNG (what Wayland apps exchange as image/png), via
 * libavcodec's bmp/png codecs. Each fills a malloc'd *out (caller frees) and
 * returns 0 on success, <0 on failure. */

int wayrdp_img_dib_to_png(const uint8_t* dib, size_t dib_len, uint8_t** out, size_t* out_len);
int wayrdp_img_png_to_dib(const uint8_t* png, size_t png_len, uint8_t** out, size_t* out_len);

#endif /* WAYRDP_CLIP_IMG_H */
