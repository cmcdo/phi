#include "screen.h"

#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <wchar.h>

// A cell no real drawing produces, so a forgotten front grid differs from
// every back cell.
static const Cell unknown_cell = {0xffffffffu, {0, 0, 0xff}, 1};

void screen_init(Screen *screen)
{
    screen->rows = 0;
    screen->columns = 0;
    screen->back = nullptr;
    screen->front = nullptr;
    screen->cursor_row = 0;
    screen->cursor_column = 0;
    screen->cursor_shape = CURSOR_HIDDEN;
    screen->front_cursor_row = 0;
    screen->front_cursor_column = 0;
    screen->front_cursor_shape = CURSOR_HIDDEN;
}

void screen_free(Screen *screen)
{
    free(screen->back);
    free(screen->front);
    screen->back = nullptr;
    screen->front = nullptr;
}

void screen_invalidate(Screen *screen)
{
    size_t count = (size_t)screen->rows * (size_t)screen->columns;
    for (size_t i = 0; i < count; i++) {
        screen->front[i] = unknown_cell;
    }
}

bool screen_resize(Screen *screen, int rows, int columns)
{
    if (rows < 1 || columns < 1 || rows > max_dimension || columns > max_dimension) {
        report("terminal size %dx%d is outside what Phi supports", columns, rows);
        return false;
    }
    size_t count = (size_t)rows * (size_t)columns;
    Cell *back = calloc(count, sizeof *back);
    Cell *front = calloc(count, sizeof *front);
    if (back == nullptr || front == nullptr) {
        free(back);
        free(front);
        report("out of memory for a %dx%d screen", columns, rows);
        return false;
    }
    free(screen->back);
    free(screen->front);
    screen->back = back;
    screen->front = front;
    screen->rows = rows;
    screen->columns = columns;
    Style plain = {color_default, color_default, 0};
    screen_clear(screen, plain);
    screen_invalidate(screen);
    return true;
}

static Cell *cell_at(Screen *screen, int row, int column)
{
    return &screen->back[(size_t)row * (size_t)screen->columns + (size_t)column];
}

static void set_blank(Cell *cell, Style style)
{
    cell->codepoint = ' ';
    cell->style = style;
    cell->width = 1;
}

void screen_clear(Screen *screen, Style style)
{
    size_t count = (size_t)screen->rows * (size_t)screen->columns;
    for (size_t i = 0; i < count; i++) {
        set_blank(&screen->back[i], style);
    }
}

// Before a cell is overwritten, blanks the other half of any wide
// character it belongs to, so the grid never holds half a character.
static void break_wide(Screen *screen, int row, int column)
{
    Cell *cell = cell_at(screen, row, column);
    if (cell->width == 0 && column > 0) {
        Cell *left = cell_at(screen, row, column - 1);
        set_blank(left, left->style);
    }
    if (cell->width == 2 && column + 1 < screen->columns) {
        Cell *right = cell_at(screen, row, column + 1);
        set_blank(right, right->style);
    }
}

void screen_fill(Screen *screen, int row, int column, int width, Style style)
{
    if (row < 0 || row >= screen->rows) {
        return;
    }
    for (int i = 0; i < width; i++) {
        int at = column + i;
        if (at < 0 || at >= screen->columns) {
            continue;
        }
        break_wide(screen, row, at);
        set_blank(cell_at(screen, row, at), style);
    }
}

bool screen_use_unicode_widths(void)
{
    // Only character classification changes; messages, numbers and
    // sorting stay in the C locale.
    if (setlocale(LC_CTYPE, "C.UTF-8") == nullptr) {
        report("the C.UTF-8 locale is missing, so wide characters may be drawn too narrow");
        return false;
    }
    return true;
}

int codepoint_width(uint32_t codepoint)
{
    if (codepoint < 0x20 || (codepoint >= 0x7f && codepoint < 0xa0)) {
        return 0;
    }
    int width = wcwidth((wchar_t)codepoint);
    if (width < 0) {
        // Unknown to the C library: assume one column rather than vanish.
        return 1;
    }
    if (width > 2) {
        return 2;
    }
    return width;
}

size_t utf8_decode(const char *text, size_t length, uint32_t *codepoint)
{
    const unsigned char *bytes = (const unsigned char *)text;
    unsigned char first = bytes[0];
    size_t needed = 0;
    uint32_t value = 0;
    if (first < 0x80) {
        *codepoint = first;
        return 1;
    }
    if (first >= 0xc2 && first <= 0xdf) {
        needed = 2;
        value = first & 0x1f;
    } else if (first >= 0xe0 && first <= 0xef) {
        needed = 3;
        value = first & 0x0f;
    } else if (first >= 0xf0 && first <= 0xf4) {
        needed = 4;
        value = first & 0x07;
    } else {
        *codepoint = 0xfffd;
        return 1;
    }
    if (length < needed) {
        *codepoint = 0xfffd;
        return 1;
    }
    for (size_t i = 1; i < needed; i++) {
        if ((bytes[i] & 0xc0) != 0x80) {
            *codepoint = 0xfffd;
            return 1;
        }
        value = (value << 6) | (bytes[i] & 0x3f);
    }
    bool overlong = (needed == 3 && value < 0x800) || (needed == 4 && value < 0x10000);
    if (overlong || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
        *codepoint = 0xfffd;
        return 1;
    }
    *codepoint = value;
    return needed;
}

int text_width(const char *text, size_t length)
{
    int width = 0;
    size_t position = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        position += utf8_decode(text + position, length - position, &codepoint);
        width += codepoint_width(codepoint);
    }
    return width;
}

int screen_text(Screen *screen, int row, int column, int end_column, const char *text, size_t length, Style style)
{
    if (row < 0 || row >= screen->rows) {
        return column;
    }
    if (end_column > screen->columns) {
        end_column = screen->columns;
    }
    size_t position = 0;
    while (position < length && column < end_column) {
        uint32_t codepoint = 0;
        position += utf8_decode(text + position, length - position, &codepoint);
        int width = codepoint_width(codepoint);
        if (width == 0) {
            continue;
        }
        if (column + width > end_column) {
            break;
        }
        if (column < 0) {
            column += width;
            continue;
        }
        break_wide(screen, row, column);
        Cell *cell = cell_at(screen, row, column);
        cell->codepoint = codepoint;
        cell->style = style;
        cell->width = (uint8_t)width;
        if (width == 2) {
            break_wide(screen, row, column + 1);
            Cell *right = cell_at(screen, row, column + 1);
            right->codepoint = 0;
            right->style = style;
            right->width = 0;
        }
        column += width;
    }
    return column;
}

void screen_put_cells(Screen *screen, int row, const Cell *cells, int count)
{
    if (row < 0 || row >= screen->rows) {
        return;
    }
    if (count > screen->columns) {
        count = screen->columns;
    }
    Cell *target = cell_at(screen, row, 0);
    memcpy(target, cells, (size_t)count * sizeof *target);
    // A wide character cut at the edge would leave half of it behind.
    if (count > 0 && target[count - 1].width == 2) {
        set_blank(&target[count - 1], target[count - 1].style);
    }
}

void screen_set_cursor(Screen *screen, int row, int column, CursorShape shape)
{
    screen->cursor_row = row;
    screen->cursor_column = column;
    screen->cursor_shape = shape;
}

// ---- Rendering ----------------------------------------------------------

static bool same_style(Style a, Style b)
{
    return a.fg == b.fg && a.bg == b.bg && a.flags == b.flags;
}

static bool same_cell(const Cell *a, const Cell *b)
{
    return a->codepoint == b->codepoint && a->width == b->width && same_style(a->style, b->style);
}

// base is 38 for the foreground and 48 for the background; one more (39,
// 49) selects the terminal's own colour.
static bool append_color(Buf *out, uint32_t color, int base, const char *prefix)
{
    if (color == color_default) {
        return buf_appendf(out, "%s%d", prefix, base + 1);
    }
    if ((color & 0xffffff00u) == color_indexed) {
        return buf_appendf(out, "%s%d;5;%u", prefix, base, color & 255u);
    }
    return buf_appendf(out, "%s%d;2;%u;%u;%u", prefix, base, (color >> 16) & 0xff, (color >> 8) & 0xff, color & 0xff);
}

static bool append_style(Buf *out, Style style)
{
    bool ok = buf_append_str(out, "\x1b[0");
    if (ok && (style.flags & STYLE_BOLD) != 0) {
        ok = buf_append_str(out, ";1");
    }
    if (ok && (style.flags & STYLE_DIM) != 0) {
        ok = buf_append_str(out, ";2");
    }
    if (ok && (style.flags & STYLE_ITALIC) != 0) {
        ok = buf_append_str(out, ";3");
    }
    if (ok && (style.flags & STYLE_UNDERLINE) != 0) {
        ok = buf_append_str(out, ";4");
    }
    if (ok && (style.flags & STYLE_REVERSE) != 0) {
        ok = buf_append_str(out, ";7");
    }
    ok = ok && append_color(out, style.fg, 38, ";") && append_color(out, style.bg, 48, ";") && buf_append_str(out, "m");
    return ok;
}

size_t utf8_encode(uint32_t codepoint, char out[4])
{
    if (codepoint < 0x80) {
        out[0] = (char)codepoint;
        return 1;
    }
    if (codepoint < 0x800) {
        out[0] = (char)(0xc0 | (codepoint >> 6));
        out[1] = (char)(0x80 | (codepoint & 0x3f));
        return 2;
    }
    if (codepoint < 0x10000) {
        out[0] = (char)(0xe0 | (codepoint >> 12));
        out[1] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        out[2] = (char)(0x80 | (codepoint & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | (codepoint >> 18));
    out[1] = (char)(0x80 | ((codepoint >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
    out[3] = (char)(0x80 | (codepoint & 0x3f));
    return 4;
}

static bool append_codepoint(Buf *out, uint32_t codepoint)
{
    char bytes[4];
    size_t length = utf8_encode(codepoint, bytes);
    return buf_append(out, bytes, length);
}

bool screen_render(Screen *screen, Buf *out)
{
    // Start a synchronized update only when there's something to show.
    bool changed = screen->cursor_shape != screen->front_cursor_shape ||
                   (screen->cursor_shape != CURSOR_HIDDEN &&
                    (screen->cursor_row != screen->front_cursor_row ||
                     screen->cursor_column != screen->front_cursor_column));
    const char *begin = "\x1b[?2026h\x1b[?25l";
    bool ok = !changed || buf_append_str(out, begin);
    // An invalidated front already forces every cell to be overwritten.
    // Clearing first would expose a blank frame on some terminals.
    Style current = {0, 0, 0xff};
    bool style_known = false;
    for (int row = 0; ok && row < screen->rows; row++) {
        Cell *back = cell_at(screen, row, 0);
        Cell *front = &screen->front[(size_t)row * (size_t)screen->columns];
        int first = -1;
        int last = -1;
        for (int column = 0; column < screen->columns; column++) {
            if (!same_cell(&back[column], &front[column])) {
                if (first < 0) {
                    first = column;
                }
                last = column;
            }
        }
        if (first < 0) {
            continue;
        }
        if (!changed) {
            if (!buf_append_str(out, begin)) return false;
            changed = true;
        }
        // Widen the span to whole wide characters, old and new.
        if (first > 0 && (back[first].width == 0 || front[first].width == 0)) {
            first--;
        }
        if (last + 1 < screen->columns && (back[last].width == 2 || front[last].width == 2)) {
            last++;
        }
        ok = buf_appendf(out, "\x1b[%d;%dH", row + 1, first + 1);
        for (int column = first; ok && column <= last; column++) {
            // Skip untouched islands between changing cells. Never resume
            // on the trailing half of a wide glyph.
            if (column > first && same_cell(&back[column], &front[column])) {
                int next = column + 1;
                while (next < last && same_cell(&back[next], &front[next])) {
                    next++;
                }
                if (next - column >= 4 && back[next].width && front[next].width) {
                    ok = buf_appendf(out, "\x1b[%d;%dH", row + 1, next + 1);
                    if (!ok) break;
                    column = next;
                }
            }
            Cell *cell = &back[column];
            front[column] = *cell;
            if (cell->width == 0) {
                continue;
            }
            if (style_known && current.bg == cell->style.bg && current.flags == cell->style.flags &&
                current.fg != cell->style.fg) {
                // SGR 22 etc. are unnecessary for a foreground-only change.
                ok = buf_append_str(out, "\x1b[") && append_color(out, cell->style.fg, 38, "") &&
                     buf_append_str(out, "m");
                current = cell->style;
            } else if (!style_known || !same_style(current, cell->style)) {
                ok = append_style(out, cell->style);
                current = cell->style;
                style_known = true;
            }
            ok = ok && append_codepoint(out, cell->codepoint);
        }
    }
    if (!changed) return true;
    if (ok && screen->cursor_shape != CURSOR_HIDDEN) {
        int shape = 2;
        if (screen->cursor_shape == CURSOR_BAR) {
            shape = 6;
        }
        ok = buf_appendf(out, "\x1b[%d;%dH\x1b[%d q\x1b[?25h", screen->cursor_row + 1, screen->cursor_column + 1, shape);
    }
    ok = ok && buf_append_str(out, "\x1b[0m\x1b[?2026l");
    if (ok) {
        screen->front_cursor_row = screen->cursor_row;
        screen->front_cursor_column = screen->cursor_column;
        screen->front_cursor_shape = screen->cursor_shape;
    }
    return ok;
}
