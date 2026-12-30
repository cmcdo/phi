// Small line-oriented terminal for interactive shells. Only decoded glyphs
// reach Phi's screen; never pass child escape sequences to the outer tty.
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>

typedef struct {
    Screen cells;
    Style style;
    int x, y;
    bool cursor_visible, bracketed_paste, application_cursor;
    enum { TEXT, ESCAPE, CSI, STRING, STRING_ESCAPE, CHARSET } state;
    int args[16], last;
    bool private_mode;
    char bytes[4];
    int used, need;
} Grid;

typedef struct {
    int fd;
    pid_t pid;
} Pty;

static const Style plain = {color_default, color_default, 0};

static void destroy_pty(Pty *p)
{
    close(p->fd);
    for (int i = 0; i < 10; i++) {
        pid_t done = waitpid(p->pid, nullptr, WNOHANG);
        if (done > 0 || (done < 0 && errno == ECHILD)) return;
        usleep(5000);
    }
    kill(p->pid, SIGKILL);
    while (waitpid(p->pid, nullptr, 0) < 0 && errno == EINTR) {
    }
}

static int spawn_pty(Pty *p, char **argv, const char *cwd, int rows, int cols)
{
    struct winsize size = {.ws_row = rows, .ws_col = cols};
    p->pid = forkpty(&p->fd, nullptr, nullptr, &size);
    if (p->pid < 0) return -1;
    if (!p->pid) {
        close_range(3, ~0U, 0);
        signal(SIGPIPE, SIG_DFL);
        if ((!cwd || !chdir(cwd)) && !setenv("TERM", "vt100", 1)) execvp(argv[0], argv);
        _exit(127);
    }
    if (fcntl(p->fd, F_SETFD, FD_CLOEXEC) || fcntl(p->fd, F_SETFL, O_NONBLOCK)) {
        int error = errno;
        destroy_pty(p);
        errno = error;
        return -1;
    }
    return 0;
}

static int clamp(int n, int max) { return n < 0 ? 0 : n > max ? max : n; }

static bool resize_grid(Grid *g, int rows, int cols)
{
    Screen next = {};
    if (!screen_resize(&next, rows, cols)) return false;
    Screen *old = &g->cells;
    int skip = clamp(g->y + 1 - rows, g->y);
    for (int y = 0; y < rows && y + skip < old->rows; y++) {
        Cell *line = old->back + (y + skip) * old->columns;
        int n = clamp(old->columns, cols);
        if (line[n - 1].width == 2) n--;
        memcpy(next.back + y * cols, line, n * sizeof(Cell));
    }
    screen_free(old);
    *old = next;
    g->y -= skip;
    g->x = clamp(g->x, cols - 1);
    return true;
}

static void newline(Grid *g)
{
    Screen *s = &g->cells;
    if (++g->y < s->rows) return;
    g->y--;
    memmove(s->back, s->back + s->columns, g->y * s->columns * sizeof(Cell));
    screen_fill(s, g->y, 0, s->columns, plain);
}

static void attributes(Grid *g)
{
    Style *s = &g->style;
    for (int i = 0; i <= g->last; i++) {
        int a = g->args[i];
        if (!a)
            *s = plain;
        else if (a >= 1 && a <= 4)
            s->flags |= 1 << (a - 1);
        else if (a == 7)
            s->flags |= STYLE_REVERSE;
        else if (a == 22)
            s->flags &= ~(STYLE_BOLD | STYLE_DIM);
        else if (a == 23)
            s->flags &= ~STYLE_ITALIC;
        else if (a == 24)
            s->flags &= ~STYLE_UNDERLINE;
        else if (a == 27)
            s->flags &= ~STYLE_REVERSE;
        else if (a == 39)
            s->fg = color_default;
        else if (a == 49)
            s->bg = color_default;
        else if (a >= 30 && a <= 37)
            s->fg = color_indexed + a - 30;
        else if (a >= 40 && a <= 47)
            s->bg = color_indexed + a - 40;
        else if (a == 38 || a == 48)
            break;
    }
}

static void control(Grid *g, char op)
{
    Screen *s = &g->cells;
    int w = s->columns, h = s->rows;
    int a = g->args[0], n = a ? a : 1;
    if (g->private_mode) {
        if (op != 'h' && op != 'l') return;
        if (a == 1) g->application_cursor = op == 'h';
        if (a == 25) g->cursor_visible = op == 'h';
        if (a == 2004) g->bracketed_paste = op == 'h';
        return;
    }
    if (op == 'm') {
        attributes(g);
        return;
    }
    int x = clamp(g->x, w - 1), y = g->y;
    switch (op) {
    case 'A':
        y -= n;
        break;
    case 'B':
        y += n;
        break;
    case 'C':
        x += n;
        break;
    case 'D':
        x -= n;
        break;
    case 'G':
        x = n - 1;
        break;
    case 'H':
    case 'f':
        y = n - 1;
        x = g->args[1] - 1;
        break;
    case 'J':
    case 'K':
        if (op == 'J') {
            for (int i = 0; i < h; i++) {
                if ((i < y && a != 0) || (i > y && a != 1)) screen_fill(s, i, 0, w, plain);
            }
        }
        screen_fill(s, y, a ? 0 : x, a == 1 ? x + 1 : w - (a ? 0 : x), plain);
        break;
    case 'P':
    case '@': {
        Cell *line = s->back + y * w + x;
        n = clamp(n, w - x);
        size_t bytes = (w - x - n) * sizeof(Cell);
        if (op == 'P')
            memmove(line, line + n, bytes);
        else
            memmove(line + n, line, bytes);
        screen_fill(s, y, op == 'P' ? w - n : x, n, plain);
        break;
    }
    default:
        return;
    }
    g->x = clamp(x, w - 1);
    g->y = clamp(y, h - 1);
}

static void feed(Grid *g, unsigned char c)
{
    int w = g->cells.columns;
    switch (g->state) {
    case STRING:
    case STRING_ESCAPE:
        if (c == 7 || (g->state == STRING_ESCAPE && c == '\\'))
            g->state = TEXT;
        else
            g->state = c == 27 ? STRING_ESCAPE : STRING;
        return;
    case CHARSET:
        g->state = TEXT;
        return;
    case ESCAPE:
        g->state = TEXT;
        if (c == '[') {
            g->state = CSI;
            memset(g->args, 0, sizeof g->args);
            g->last = 0;
            g->private_mode = false;
        } else if (c == ']' || c == 'P' || c == '_' || c == '^')
            g->state = STRING;
        else if (c == '(' || c == ')')
            g->state = CHARSET;
        else if (c == '=' || c == '>')
            g->application_cursor = c == '=';
        return;
    case CSI:
        if (c >= '0' && c <= '9') {
            int *n = &g->args[g->last];
            if (*n < 10000) *n = *n * 10 + c - '0';
        } else if (c == '?')
            g->private_mode = true;
        else if (c == ';' && g->last < 15)
            g->last++;
        else if (c >= 64) {
            control(g, c);
            g->state = TEXT;
        }
        return;
    case TEXT:
        break;
    }
    if ((c & 0xc0) != 0x80) g->used = 0;
    if (c == 27)
        g->state = ESCAPE;
    else if (c == '\r')
        g->x = 0;
    else if (c == '\n')
        newline(g);
    else if (c == '\b')
        g->x = clamp(g->x - 1, w - 1);
    else if (c == '\t')
        g->x = clamp((g->x / 8 + 1) * 8, w - 1);
    else if (c >= 32 && c != 127) {
        if (!g->used) g->need = c < 192 ? 1 : c < 224 ? 2 : c < 240 ? 3 : 4;
        g->bytes[g->used++] = c;
        if (g->used < g->need) return;
        g->used = 0;
        uint32_t cp;
        utf8_decode(g->bytes, g->need, &cp);
        if (g->x + codepoint_width(cp) > w) {
            g->x = 0;
            newline(g);
        }
        g->x = screen_text(&g->cells, g->y, g->x, w, g->bytes, g->need, g->style);
    }
}
