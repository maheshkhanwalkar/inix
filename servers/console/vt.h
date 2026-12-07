/* A text terminal drawn on a linear framebuffer (vt.c). */
#ifndef _CONSOLE_VT_H_
#define _CONSOLE_VT_H_

#include <stddef.h>
#include <stdint.h>

struct fb {
	uint8_t *base;              /* mapped write-combining */
	uint32_t width, height, pitch;
	uint8_t red_shift, green_shift, blue_shift;
};

int vt_init(const struct fb *fb);
void vt_write(const char *buf, size_t len);    /* interprets ANSI escapes */
void vt_flush(void);                           /* draw what changed */
void vt_size(int *cols, int *rows);

#endif
