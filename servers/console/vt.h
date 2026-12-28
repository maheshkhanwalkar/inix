/* Text terminals drawn on a linear framebuffer, one at a time (vt.c). */
#ifndef _CONSOLE_VT_H_
#define _CONSOLE_VT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct fb {
	uint8_t *base;              /* mapped write-combining */
	uint32_t width, height, pitch;
	uint8_t red_shift, green_shift, blue_shift;
};

struct vt;

int vt_init(const struct fb *fb);              /* again: a new screen (vt.c) */
struct vt *vt_new(void);                       /* a terminal; the first is shown */
void vt_write(struct vt *v, const char *buf, size_t len);  /* interprets ANSI escapes */
void vt_flush(struct vt *v);                   /* draw what changed, if shown */
void vt_show(struct vt *v);                    /* put v on the screen */
void vt_size(int *cols, int *rows);
bool vt_damage(int *top, int *bottom);         /* pixel rows drawn since asked; false: none */

#endif
