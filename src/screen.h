// A grid of character cells drawn into, then sent to the terminal as the
// smallest change from what is already there.
//
// Everything is drawn into the back grid. screen_render compares it with
// the front grid (what the terminal shows) and writes escape sequences for
// the rows that changed, from their first to last changed cell, inside one
// synchronized update so the terminal never shows half a frame. Animated
// widgets also refresh a rolling band to retire old terminal patches.
#pragma once

#include "util.h"

#include <stdint.h>

constexpr int max_dimension = 2000;

// 0xRRGGBB, the terminal default, or a palette index in the low byte.
constexpr uint32_t color_default = 0x01000000u;
constexpr uint32_t color_indexed = 0x02000000u;

enum {
    STYLE_BOLD = 1,
    STYLE_DIM = 2,
    STYLE_ITALIC = 4,
    STYLE_UNDERLINE = 8,
    STYLE_REVERSE = 16,
};

typedef struct {
    uint32_t fg;
    uint32_t bg;
    uint8_t flags;
} Style;

typedef struct {
    uint32_t codepoint;
    Style style;
    // 1 or 2 columns; 0 marks the right half of a wide character.
    uint8_t width;
} Cell;

typedef enum {
    CURSOR_HIDDEN,
    CURSOR_BLOCK,
    CURSOR_BAR,
} CursorShape;

typedef struct {
    int rows;
    int columns;
    Cell *back;
    Cell *front;
    int cursor_row;
    int cursor_column;
    CursorShape cursor_shape;
    int front_cursor_row;
    int front_cursor_column;
    CursorShape front_cursor_shape;
} Screen;

void screen_init(Screen *screen);
void screen_free(Screen *screen);
// Sets the size and forgets what the terminal shows, so the next render
// redraws everything.
[[nodiscard]] bool screen_resize(Screen *screen, int rows, int columns);
// Forgets what the terminal shows (after anything else drew on it).
void screen_invalidate(Screen *screen);

// Fills the whole back grid with spaces in style.
void screen_clear(Screen *screen, Style style);
// Fills width cells of a row with spaces in style.
void screen_fill(Screen *screen, int row, int column, int width, Style style);
// Draws UTF-8 text from column up to (not including) end_column, and
// returns the column after the last character drawn. Characters that do
// not fit are not drawn; a wide character never goes half on screen.
int screen_text(Screen *screen, int row, int column, int end_column, const char *text, size_t length, Style style);
// Copies a row of cells (as laid out elsewhere) onto row.
void screen_put_cells(Screen *screen, int row, const Cell *cells, int count);
void screen_set_cursor(Screen *screen, int row, int column, CursorShape shape);

// Appends the escape sequences that bring the terminal up to date to out.
// Appends nothing if neither the cells nor the visible cursor changed.
[[nodiscard]] bool screen_render(Screen *screen, Buf *out);

// Makes codepoint_width use the C library's Unicode tables whatever the
// user's locale is. Call once at startup; reports if it cannot.
[[nodiscard]] bool screen_use_unicode_widths(void);
// Columns a character takes: 0, 1 or 2.
int codepoint_width(uint32_t codepoint);
// Decodes one UTF-8 character at text[0]; invalid bytes give U+FFFD and
// length 1. Returns the bytes used (at least 1 when length > 0).
size_t utf8_decode(const char *text, size_t length, uint32_t *codepoint);
// Encodes codepoint as UTF-8 into out; returns the length (1 to 4).
size_t utf8_encode(uint32_t codepoint, char out[4]);
// Columns the UTF-8 text takes.
int text_width(const char *text, size_t length);
