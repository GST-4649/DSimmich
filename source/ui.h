// Wii / DSi Browser style bitmap UI for DSimmich.
// Both screens are 256x192, 15-bit bitmap framebuffers, drawn in software.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "font_data.h"

#define UI_W 256
#define UI_H 192

extern uint16_t *ui_top;
extern uint16_t *ui_bottom;

// Palette (DS BGR555 with alpha bit).
#define UI_RGB(r, g, b) (0x8000 | ((b) << 10) | ((g) << 5) | (r))
#define COL_INK    UI_RGB(7, 7, 8)    // #33475b-ish
#define COL_MUTED  UI_RGB(20, 22, 24)  // #7d93a8-ish
#define COL_BLUE   UI_RGB(6, 22, 27)   // #2f9be8-ish
#define COL_BLUE_D UI_RGB(5, 20, 26)   // #1b78c4-ish
#define COL_BORDER UI_RGB(24, 28, 30)  // #b9d2e6-ish
#define COL_CARD   UI_RGB(31, 31, 31)
#define COL_GREEN  UI_RGB(7, 22, 10)
#define COL_RED    UI_RGB(26, 8, 8)
#define COL_ROW_HL UI_RGB(27, 30, 31)  // pale blue highlight row

void ui_init(void);

// Background: soft blue gradient with faint bubble circles.
void ui_bg(uint16_t *fb);
// White rounded card with border.
void ui_card(uint16_t *fb, int x, int y, int w, int h);
// Title at top-left with blue rule under it. Returns y below the rule.
int ui_header(uint16_t *fb, const char *title);

void ui_fill_round(uint16_t *fb, int x, int y, int w, int h, int r,
                   uint16_t color);
void ui_border_round(uint16_t *fb, int x, int y, int w, int h, int r,
                     uint16_t color);
void ui_circle(uint16_t *fb, int cx, int cy, int r, uint16_t color);
void ui_ring(uint16_t *fb, int cx, int cy, int r, uint16_t color);
void ui_hline(uint16_t *fb, int x, int y, int w, uint16_t color);
void ui_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t color);

// Text. y is the top of the line box. Returns x after the text.
int ui_text_width(const Font *font, const char *s);
int ui_text(uint16_t *fb, const Font *font, int x, int y, uint16_t color,
            const char *s);
void ui_text_center(uint16_t *fb, const Font *font, int cx, int y,
                    uint16_t color, const char *s);
// Word-wrapped block inside width w. Returns height used.
int ui_text_wrap(uint16_t *fb, const Font *font, int x, int y, int w,
                 uint16_t color, const char *s);

// Pill button with gloss. Label wraps to two lines, centered.
void ui_pill(uint16_t *fb, int x, int y, int w, int h, const char *label,
             bool highlighted);
void ui_pill_small(uint16_t *fb, int x, int y, int w, int h,
                   const char *label, bool highlighted);

// Progress bar, fraction 0..1 as permille.
void ui_progress(uint16_t *fb, int x, int y, int w, int h, int permille);

// Log screen on top: header plus appended lines, auto-scrolling.
void ui_log_clear(const char *title);
void ui_log(const char *fmt, ...);
// Bottom screen: background plus a centered hint pill (no hint if NULL).
void ui_bottom_hint(const char *hint);
