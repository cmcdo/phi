#include "shell.h"

#include <pty.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "shell_builtin.h"

static bool init_grid(Grid *g, int rows, int cols)
{
    g->cursor_visible = true;
    g->style = plain;
    return resize_grid(g, rows, cols);
}

static void destroy_grid(Grid *g)
{
    screen_free(&g->cells);
}

struct ShellSession {
    Grid grid;
    Pty pty;
    Buf input;
    size_t sent;
};

static bool fits(const Screen *screen)
{
    return screen->columns >= 32 && screen->rows >= 10;
}

static void dimensions(const Screen *screen, unsigned *rows, unsigned *cols)
{
    // Sprigvim's popup proportions, minus the one-cell frame.
    *rows = screen->rows * 76 / 100 - 2;
    *cols = screen->columns * 82 / 100 - 2;
}

const char *shell_toggle(Shell *shell, const Screen *screen, const char *cwd)
{
    if (!shell->open && !fits(screen)) {
        return "Terminal needs at least 32 columns and 10 rows";
    }
    if (!shell->session) {
        unsigned rows, cols;
        dimensions(screen, &rows, &cols);
        struct ShellSession *s = calloc(1, sizeof *s);
        if (!s || !init_grid(&s->grid, rows, cols)) {
            free(s);
            return "cannot allocate terminal";
        }
        char *program = getenv("SHELL");
        if (!program || !*program) {
            program = "/bin/sh";
        }
        char *argv[] = {program, "-i", nullptr};
        if (spawn_pty(&s->pty, argv, cwd, rows, cols) < 0) {
            int error = errno;
            destroy_grid(&s->grid);
            free(s);
            return strerror(error);
        }
        buf_init(&s->input, 16 * 1024 * 1024 + 16384 + 12);
        shell->session = s;
    }
    shell->open = !shell->open;
    return nullptr;
}

void shell_close(Shell *shell)
{
    struct ShellSession *s = shell->session;
    if (s) {
        destroy_pty(&s->pty);
        destroy_grid(&s->grid);
        buf_free(&s->input);
        free(s);
    }
    *shell = (Shell){};
}

struct pollfd shell_poll(const Shell *shell)
{
    struct ShellSession *s = shell->session;
    if (!s) {
        return (struct pollfd){.fd = -1};
    }
    short events = POLLIN;
    if (s->input.length) {
        events |= POLLOUT;
    }
    return (struct pollfd){.fd = s->pty.fd, .events = events};
}

static bool queue(struct ShellSession *s, const char *bytes, size_t length)
{
    Buf *b = &s->input;
    if (s->sent && length > b->limit_bytes - b->length) {
        b->length -= s->sent;
        memmove(b->data, b->data + s->sent, b->length + 1);
        s->sent = 0;
    }
    return buf_append(b, bytes, length);
}

bool shell_pump(Shell *shell, short events)
{
    struct ShellSession *s = shell->session;
    if (events & (POLLERR | POLLHUP | POLLNVAL)) {
        return false;
    }
    if ((events & POLLOUT) && s->input.length) {
        ssize_t n = write(s->pty.fd, s->input.data + s->sent, s->input.length - s->sent);
        if (n < 0) {
            return errno == EAGAIN || errno == EINTR;
        }
        s->sent += n;
        if (s->sent == s->input.length) {
            buf_clear(&s->input);
            s->sent = 0;
        }
    }
    // Bound each turn so a noisy hidden shell cannot starve the editor.
    for (int i = 0; i < 8 && (events & POLLIN); ++i) {
        char bytes[16384];
        ssize_t n = read(s->pty.fd, bytes, sizeof bytes);
        if (n < 0) {
            return errno == EAGAIN || errno == EINTR;
        }
        if (n == 0) {
            return false;
        }
        for (ssize_t j = 0; j < n; j++) {
            feed(&s->grid, bytes[j]);
        }
    }
    return true;
}

bool shell_key(Shell *shell, const Key *key, const Buf *paste)
{
    struct ShellSession *s = shell->session;
    char bytes[4];
    const char *seq = "";
    char cursor = 0;
    switch (key->kind) {
    case KEY_NONE: case KEY_CLICK: case KEY_HOVER: case KEY_DRAG: case KEY_RELEASE:
    case KEY_WHEEL_UP: case KEY_WHEEL_DOWN:
        return true;
    case KEY_PASTE:
        if (!s->grid.bracketed_paste) {
            return queue(s, paste->data, paste->length);
        }
        return queue(s, "\033[200~", 6) && queue(s, paste->data, paste->length) && queue(s, "\033[201~", 6);
    case KEY_CHARACTER:
        return queue(s, bytes, utf8_encode(key->codepoint, bytes));
    case KEY_CONTROL:
        bytes[0] = key->letter & 31;
        return queue(s, bytes, 1);
    case KEY_ENTER: seq = "\r"; break;
    case KEY_ESCAPE: seq = "\033"; break;
    case KEY_TAB: seq = "\t"; break;
    case KEY_BACKSPACE: seq = "\177"; break;
    case KEY_DELETE: seq = "\033[3~"; break;
    case KEY_PAGE_UP: seq = "\033[5~"; break;
    case KEY_PAGE_DOWN: seq = "\033[6~"; break;
    case KEY_UP: cursor = 'A'; break;
    case KEY_DOWN: cursor = 'B'; break;
    case KEY_RIGHT: cursor = 'C'; break;
    case KEY_LEFT: cursor = 'D'; break;
    case KEY_HOME: cursor = 'H'; break;
    case KEY_END: cursor = 'F'; break;
    }
    if (cursor) {
        if (key->alt) {
            seq = "\033[1;3";
        } else if (s->grid.application_cursor) {
            seq = "\033O";
        } else {
            seq = "\033[";
        }
        return queue(s, seq, strlen(seq)) && queue(s, &cursor, 1);
    }
    return queue(s, seq, strlen(seq));
}

static void frame(Screen *screen, const Theme *theme, int top, int left, int rows, int cols)
{
    // Flatten transcript highlights behind the popup, including user panels.
    Style backdrop = {theme->faint, theme->background, STYLE_DIM};
    for (int i = 0; i < screen->rows * screen->columns; i++) {
        screen->back[i].style = backdrop;
    }

    // Take padding from the margins rather than shrinking the PTY.
    int pad = 1;
    if (left >= 5) {
        pad = 2;
    }
    int right = left + cols + pad;
    left -= pad + 1;
    int bottom = top + rows;
    top--;
    if (top >= 3) {
        top--;
        bottom++;
    }
    Style border = {theme->faint, theme->background, 0};
    for (int y = top; y <= bottom; y++) {
        screen_fill(screen, y, left, right - left + 1, border);
        if (y == top || y == bottom) {
            for (int x = left + 1; x < right; x++) {
                screen_text(screen, y, x, right, "─", strlen("─"), border);
            }
        } else {
            screen_text(screen, y, left, left + 1, "│", strlen("│"), border);
            screen_text(screen, y, right, right + 1, "│", strlen("│"), border);
        }
    }
    screen_text(screen, top, left, left + 1, "╭", strlen("╭"), border);
    screen_text(screen, top, right, right + 1, "╮", strlen("╮"), border);
    screen_text(screen, bottom, left, left + 1, "╰", strlen("╰"), border);
    screen_text(screen, bottom, right, right + 1, "╯", strlen("╯"), border);
    const char title[] = " Terminal ";
    const char hint[] = " Ctrl-\\ hide ";
    Style label = {theme->accent, theme->background, STYLE_BOLD};
    screen_text(screen, top, left + 2, right, title, sizeof title - 1, label);
    screen_text(screen, top, right - (int)sizeof hint, right, hint, sizeof hint - 1, border);
}

bool shell_draw(Shell *shell, Screen *screen, const Theme *theme)
{
    struct ShellSession *s = shell->session;
    if (!fits(screen)) {
        // Keep the session alive across a resize below the minimum.
        shell->open = false;
        return true;
    }
    Grid *t = &s->grid;
    unsigned rows, cols;
    dimensions(screen, &rows, &cols);
    if ((int)rows != t->cells.rows || (int)cols != t->cells.columns) {
        struct winsize size = {.ws_row = rows, .ws_col = cols};
        if (!resize_grid(t, rows, cols) || ioctl(s->pty.fd, TIOCSWINSZ, &size) < 0) {
            return false;
        }
    }
    int top = (screen->rows - (int)rows) / 2;
    int left = (screen->columns - (int)cols) / 2;
    frame(screen, theme, top, left, rows, cols);
    for (unsigned y = 0; y < rows; ++y) {
        for (unsigned x = 0; x < cols; ++x) {
            Cell cell = t->cells.back[y * cols + x];
            if (cell.width == 0) {
                continue;
            }
            Style style = cell.style;
            uint32_t cp = cell.codepoint;
            if (style.bg == color_default) {
                style.bg = theme->background;
            }
            if (style.fg == color_default) {
                style.fg = theme->text;
            }
            char bytes[4];
            size_t length = utf8_encode(cp, bytes);
            screen_text(screen, top + y, left + x, left + cols, bytes, length, style);
        }
    }
    screen_set_cursor(screen, 0, 0, CURSOR_HIDDEN);
    if (t->cursor_visible) {
        screen_set_cursor(screen, top + t->y, left + clamp(t->x, cols - 1), CURSOR_BLOCK);
    }
    return true;
}
