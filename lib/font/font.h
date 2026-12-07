/* Built-in 8x16 bitmap console font (ISO-8859-1), MSB is the leftmost pixel. */
#ifndef LIB_FONT_H
#define LIB_FONT_H

#define FONT_WIDTH  8
#define FONT_HEIGHT 16

extern const unsigned char font8x16[256][FONT_HEIGHT];

#endif
