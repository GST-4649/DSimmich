// Wii / DSi Browser style bitmap UI. See ui.h.
// Canvas is the real DS screen: 256x192 per screen, nothing larger.
#include <nds.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ui.h"

uint16_t *ui_top;
uint16_t *ui_bottom;

void ui_init(void)
{
    videoSetMode(MODE_5_2D);
    videoSetModeSub(MODE_5_2D);
    vramSetBankA(VRAM_A_MAIN_BG);
    vramSetBankC(VRAM_C_SUB_BG);
    int top = bgInit(3, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
    int bottom = bgInitSub(3, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
    ui_top = bgGetGfxPtr(top);
    ui_bottom = bgGetGfxPtr(bottom);
    ui_bg(ui_top);
    ui_bg(ui_bottom);
}

static void px(uint16_t *fb, int x, int y, uint16_t color)
{
    if (x >= 0 && x < UI_W && y >= 0 && y < UI_H)
        fb[y * UI_W + x] = color;
}

static uint16_t blend(uint16_t bg, uint16_t fg, int alpha) // alpha 0..15
{
    int r = ((bg & 31) * (15 - alpha) + (fg & 31) * alpha) / 15;
    int g = (((bg >> 5) & 31) * (15 - alpha) + ((fg >> 5) & 31) * alpha) / 15;
    int b = (((bg >> 10) & 31) * (15 - alpha) + ((fg >> 10) & 31) * alpha) / 15;
    return 0x8000 | (b << 10) | (g << 5) | r;
}

void ui_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t color)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            px(fb, i, j, color);
}

void ui_hline(uint16_t *fb, int x, int y, int w, uint16_t color)
{
    ui_rect(fb, x, y, w, 1, color);
}

// Rounded rect via corner distance test; screens are tiny, brute force ok.
static bool in_round(int i, int j, int x, int y, int w, int h, int r)
{
    if (i < x || i >= x + w || j < y || j >= y + h)
        return false;
    int cx = i < x + r ? x + r : (i >= x + w - r ? x + w - r - 1 : i);
    int cy = j < y + r ? y + r : (j >= y + h - r ? y + h - r - 1 : j);
    int dx = i - cx, dy = j - cy;
    return dx * dx + dy * dy <= r * r;
}

void ui_fill_round(uint16_t *fb, int x, int y, int w, int h, int r,
                   uint16_t color)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            if (in_round(i, j, x, y, w, h, r))
                px(fb, i, j, color);
}

void ui_border_round(uint16_t *fb, int x, int y, int w, int h, int r,
                     uint16_t color)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            if (in_round(i, j, x, y, w, h, r) &&
                !in_round(i, j, x + 1, y + 1, w - 2, h - 2, r > 0 ? r - 1 : 0))
                px(fb, i, j, color);
}

void ui_circle(uint16_t *fb, int cx, int cy, int r, uint16_t color)
{
    for (int j = cy - r; j <= cy + r; j++)
        for (int i = cx - r; i <= cx + r; i++)
        {
            int dx = i - cx, dy = j - cy;
            if (dx * dx + dy * dy <= r * r)
                px(fb, i, j, color);
        }
}

void ui_ring(uint16_t *fb, int cx, int cy, int r, uint16_t color)
{
    for (int j = cy - r; j <= cy + r; j++)
        for (int i = cx - r; i <= cx + r; i++)
        {
            int dx = i - cx, dy = j - cy;
            int d = dx * dx + dy * dy;
            if (d <= r * r && d > (r - 1) * (r - 1))
                px(fb, i, j, color);
        }
}

void ui_bg(uint16_t *fb)
{
    for (int y = 0; y < UI_H; y++)
    {
        uint16_t col = UI_RGB(31 - y * 3 / 384, 31 - y / 384, 31);
        for (int x = 0; x < UI_W; x++) fb[y * UI_W + x] = col;
    }
    static const struct { short x, y, r; unsigned char a; } bub[] = {
        {30,40,26,3},{228,30,34,2},{210,150,22,3},{52,162,30,2},{140,96,60,1}};
    for (unsigned k = 0; k < sizeof(bub)/sizeof(bub[0]); k++)
        for (int y = bub[k].y-bub[k].r; y < bub[k].y+bub[k].r; y++)
            for (int x = bub[k].x-bub[k].r; x < bub[k].x+bub[k].r; x++) {
                if (x<0||x>=UI_W||y<0||y>=UI_H) continue;
                int dx=x-bub[k].x, dy=y-bub[k].y, d2=dx*dx+dy*dy, r=bub[k].r;
                if (d2>=r*r) continue;
                int a = bub[k].a*(r*r-d2)/(r*r)+1;
                fb[y*UI_W+x] = blend(fb[y*UI_W+x], UI_RGB(20,28,31), a>15?15:a);
            }
    for (int x = 0; x < UI_W; x++) {
        int s = (int)(10.0f * __builtin_sinf(x * 0.025f));
        int y0 = 170 + s;
        for (int y = y0; y < y0+26 && y < UI_H; y++)
            if (y>=0) fb[y*UI_W+x] = blend(fb[y*UI_W+x], UI_RGB(18,27,31), (5-(y-y0)/6)*3);
    }
}

void ui_card(uint16_t *fb, int x, int y, int w, int h)
{
    ui_fill_round(fb, x, y + 2, w, h, 14, UI_RGB(20, 25, 28));
    ui_fill_round(fb, x, y, w, h, 14, COL_BORDER);
    ui_fill_round(fb, x + 1, y + 1, w - 2, h - 2, 13, COL_CARD);
}

int ui_header(uint16_t *fb, const char *title)
{
    ui_text(fb, &font20b, 14, 8, COL_INK, title);
    ui_rect(fb, 14, 36, UI_W - 28, 3, COL_BLUE);
    return 44;
}

// --------------------------------------------------------------------- text

int ui_text_width(const Font *font, const char *s)
{
    int w = 0;
    for (; *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c < 32 || c > 126)
            c = '?';
        w += font->glyphs[c - 32].adv;
    }
    return w;
}

int ui_text(uint16_t *fb, const Font *font, int x, int y, uint16_t color,
            const char *s)
{
    int cx = x;
    for (; *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c < 32 || c > 126)
            c = '?';
        const Glyph *g = &font->glyphs[c - 32];
        for (int j = 0; j < g->h; j++)
            for (int i = 0; i < g->w; i++)
            {
                int idx = j * g->w + i;
                uint8_t packed = font->data[g->off + idx / 2];
                int alpha = (idx % 2) ? (packed >> 4) : (packed & 15);
                if (alpha == 0)
                    continue;
                int dx = cx + g->xoff + i;
                int dy = y + g->yoff + j;
                if (dx >= 0 && dx < UI_W && dy >= 0 && dy < UI_H)
                    fb[dy * UI_W + dx] =
                        blend(fb[dy * UI_W + dx], color, alpha);
            }
        cx += g->adv;
    }
    return cx;
}

void ui_text_center(uint16_t *fb, const Font *font, int cx, int y,
                    uint16_t color, const char *s)
{
    ui_text(fb, font, cx - ui_text_width(font, s) / 2, y, color, s);
}

int ui_text_wrap(uint16_t *fb, const Font *font, int x, int y, int w,
                 uint16_t color, const char *s)
{
    int line_h = font->height + 2;
    int cy = y;
    char line[96];
    while (*s)
    {
        // Take words until the line is full.
        int len = 0;
        line[0] = '\0';
        while (*s)
        {
            const char *word = s;
            while (*s && *s != ' ' && *s != '\n')
                s++;
            int wlen = s - word;
            char trial[96];
            snprintf(trial, sizeof(trial), "%s%s%.*s", line,
                     len ? " " : "", wlen, word);
            if (len && ui_text_width(font, trial) > w)
            {
                s = word;
                break;
            }
            snprintf(line, sizeof(line), "%s", trial);
            len += wlen + 1;
            if (*s == '\n')
            {
                s++;
                break;
            }
            while (*s == ' ')
                s++;
        }
        if (cy + font->height <= UI_H - 2)
            ui_text(fb, font, x, cy, color, line);
        cy += line_h;
    }
    return cy - y;
}

// ------------------------------------------------------------------ buttons

static void pill_label(uint16_t *fb, int x, int y, int w, int h,
                       const char *label, uint16_t color)
{
    // One line if it fits, else split at the space nearest the middle.
    if (ui_text_width(&font15b, label) <= w - 16)
    {
        ui_text_center(fb, &font15b, x + w / 2,
                       y + (h - font15b.height) / 2 + 1, color, label);
        return;
    }
    int best = -1, best_diff = 1000;
    for (int i = 0; label[i]; i++)
        if (label[i] == ' ')
        {
            int diff = (int)strlen(label) / 2 - i;
            if (diff < 0)
                diff = -diff;
            if (diff < best_diff)
            {
                best_diff = diff;
                best = i;
            }
        }
    if (best < 0)
    {
        ui_text_center(fb, &font12b, x + w / 2,
                       y + (h - font12b.height) / 2 + 1, color, label);
        return;
    }
    char first[48], second[48];
    snprintf(first, sizeof(first), "%.*s", best, label);
    snprintf(second, sizeof(second), "%s", label + best + 1);
    int top = y + (h - 2 * font15b.height) / 2 + 1;
    ui_text_center(fb, &font15b, x + w / 2, top, color, first);
    ui_text_center(fb, &font15b, x + w / 2, top + font15b.height, color,
                   second);
}

void ui_pill(uint16_t *fb, int x, int y, int w, int h, const char *label,
             bool highlighted)
{
    int r = 14;
    if (highlighted)
    {
        ui_fill_round(fb, x, y + 2, w, h, r, UI_RGB(8, 21, 26));
        ui_fill_round(fb, x, y, w, h, r, UI_RGB(4, 19, 24));
        for (int j = y + 1; j < y + h - 1; j++)
            for (int i = x + 1; i < x + w - 1; i++)
                if (in_round(i, j, x + 1, y + 1, w - 2, h - 2, r - 1))
                    px(fb, i, j, blend(UI_RGB(9, 24, 29), UI_RGB(5, 20, 26), (j - y) * 15 / h));
        // Gloss on the top half.
        for (int j = y + 2; j < y + h / 2; j++)
            for (int i = x + 2; i < x + w - 2; i++)
                if (in_round(i, j, x, y, w, h, r))
                    px(fb, i, j, blend(fb[j * UI_W + i], COL_CARD, 4));
        ui_border_round(fb, x, y, w, h, r, COL_BLUE_D);
        pill_label(fb, x, y, w, h, label, COL_CARD);
    }
    else
    {
        ui_fill_round(fb, x, y + 2, w, h, r, UI_RGB(20, 25, 28));
        ui_fill_round(fb, x, y, w, h, r, COL_BORDER);
        ui_fill_round(fb, x + 1, y + 1, w - 2, h - 2, r - 1, COL_CARD);
        pill_label(fb, x, y, w, h, label, COL_INK);
    }
}

void ui_pill_small(uint16_t *fb, int x, int y, int w, int h,
                   const char *label, bool highlighted)
{
    int r = 14;
    if (highlighted)
    {
        ui_fill_round(fb, x, y + 2, w, h, r, UI_RGB(8, 21, 26));
        ui_fill_round(fb, x, y, w, h, r, UI_RGB(4, 19, 24));
        for (int j = y + 1; j < y + h - 1; j++)
            for (int i = x + 1; i < x + w - 1; i++)
                if (in_round(i, j, x + 1, y + 1, w - 2, h - 2, r - 1))
                    px(fb, i, j, blend(UI_RGB(9, 24, 29), UI_RGB(5, 20, 26), (j - y) * 15 / h));
        ui_border_round(fb, x, y, w, h, r, COL_BLUE_D);
        ui_text_center(fb, &font12b, x + w / 2,
                       y + (h - font12b.height) / 2 + 1, COL_CARD, label);
    }
    else
    {
        ui_fill_round(fb, x, y + 2, w, h, r, UI_RGB(20, 25, 28));
        ui_fill_round(fb, x, y, w, h, r, COL_BORDER);
        ui_fill_round(fb, x + 1, y + 1, w - 2, h - 2, r - 1, COL_CARD);
        ui_text_center(fb, &font12b, x + w / 2,
                       y + (h - font12b.height) / 2 + 1, COL_INK, label);
    }
}

void ui_progress(uint16_t *fb, int x, int y, int w, int h, int permille)
{
    if (permille < 0)
        permille = 0;
    if (permille > 1000)
        permille = 1000;
    ui_fill_round(fb, x, y, w, h, h / 2, UI_RGB(24, 27, 30));
    int fill = (w - 4) * permille / 1000;
    if (fill > 0)
        ui_fill_round(fb, x + 2, y + 2, fill, h - 4, (h - 4) / 2, COL_BLUE);
    ui_border_round(fb, x, y, w, h, h / 2, COL_BORDER);
}

// ---------------------------------------------------------------------- log

#define LOG_LINES 5
static char log_title[48];
static char log_lines[LOG_LINES][64];
static int log_count;

static void log_redraw(void)
{
    ui_bg(ui_top);
    int y = ui_header(ui_top, log_title);
    ui_card(ui_top, 10, y, UI_W - 20, UI_H - y - 10);
    int cy = y + 8;
    int bottom = UI_H - 18;
    for (int i = 0; i < log_count && cy + font12.height <= bottom; i++)
    {
        cy += ui_text_wrap(ui_top, &font12, 20, cy, UI_W - 40, COL_INK,
                           log_lines[i]);
        cy += 2;
    }
}

void ui_log_clear(const char *title)
{
    snprintf(log_title, sizeof(log_title), "%s", title);
    log_count = 0;
    log_redraw();
}

void ui_log(const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    // Split on newlines; empty lines become spacers.
    char *p = buf;
    while (1)
    {
        char *nl = strchr(p, '\n');
        if (nl)
            *nl = '\0';
        if (log_count == LOG_LINES)
        {
            memmove(log_lines, log_lines + 1,
                    sizeof(log_lines[0]) * (LOG_LINES - 1));
            log_count--;
        }
        snprintf(log_lines[log_count++], sizeof(log_lines[0]), "%s", p);
        if (!nl)
            break;
        p = nl + 1;
        if (*p == '\0')
            break;
    }
    log_redraw();
}

void ui_bottom_hint(const char *hint)
{
    ui_bg(ui_bottom);
    if (hint)
        ui_pill_small(ui_bottom, 48, 150, 160, 28, hint, false);
}
