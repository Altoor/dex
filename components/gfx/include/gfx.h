#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Tiny 1-bpp canvas.
 * Pixel value 1 = white, 0 = black, matching the e-paper controller RAM.
 */

typedef enum {
    GFX_BLACK = 0,
    GFX_WHITE = 1,
} gfx_color_t;

typedef struct {
    uint8_t *buffer;
    int width;
    int height;
    int stride;
} gfx_canvas_t;

void gfx_init(gfx_canvas_t *canvas, uint8_t *buffer, int width, int height);
void gfx_clear(gfx_canvas_t *canvas, gfx_color_t color);

void gfx_set_pixel(gfx_canvas_t *canvas, int x, int y, gfx_color_t color);
void gfx_fill_rect(gfx_canvas_t *canvas, int x, int y, int w, int h, gfx_color_t color);
void gfx_draw_rect(gfx_canvas_t *canvas, int x, int y, int w, int h, gfx_color_t color);
void gfx_fill_circle(gfx_canvas_t *canvas, int cx, int cy, int radius, gfx_color_t color);
void gfx_draw_line(gfx_canvas_t *canvas, int x0, int y0, int x1, int y1,
                   gfx_color_t color);

int gfx_text_width(const char *text, int scale);
void gfx_draw_text(gfx_canvas_t *canvas, int x, int y, const char *text, int scale,
                   gfx_color_t color);
void gfx_draw_text_centered(gfx_canvas_t *canvas, int y, const char *text, int scale,
                            gfx_color_t color);

/*
 * A larger 10x10 rendering of the same 5x7 glyphs, for the todo names.
 * Its line height is 11 px so three lines still fit in a 33 px row.
 */
int gfx_text_width_10x10(const char *text);
void gfx_draw_text_10x10(gfx_canvas_t *canvas, int x, int y, const char *text,
                         gfx_color_t color);
int gfx_draw_text_wrapped_10x10(gfx_canvas_t *canvas, int x, int y,
                                int max_width, const char *text, int max_lines,
                                gfx_color_t color);

/* Word-wrapped text; returns the number of lines drawn (at most max_lines). */
int gfx_draw_text_wrapped(gfx_canvas_t *canvas, int x, int y, int max_width,
                          const char *text, int scale, int max_lines,
                          gfx_color_t color);

/* Small static UI glyphs. */
void gfx_draw_hourglass(gfx_canvas_t *canvas, int x, int y, int w, int h,
                        gfx_color_t color);
void gfx_draw_battery(gfx_canvas_t *canvas, int x, int y, int percent,
                      bool charging, gfx_color_t color);
