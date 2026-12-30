// Populate the same UI state and draw the same frame as the terminal client.
#include "ui_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pango/pangocairo.h>

// Only this binary links with the two clock wrappers. No real sleeps, and
// the spinner, board ages and mascot all see the same instant.
static long long frame_ms;

long long __wrap_monotonic_ms(void)
{
    return frame_ms;
}

long long __wrap_wall_time_s(void)
{
    return 1800000000 + frame_ms / 1000;
}

typedef struct {
    const char *scene;
    const char *chat_id;
    const char *theme;
    const char *theme_file;
    const char *output;
    const char *font;
    const char *mode;
    int columns;
    int rows;
    int scroll;
    int time_ms;
    bool expanded;
} Preview;

static void usage(FILE *file)
{
    fputs("usage: phi preview [options]\n"
          "  --scene conversation|done|tools|command|stream|steering|summary|welcome|departure|editor|board\n"
          "  --chat ID          saved transcript instead of a sample scene\n"
          "  --theme NAME       installed theme (default: current theme)\n"
          "  --theme-file FILE  standalone theme over built-in defaults\n"
          "  --size COLSxROWS   terminal dimensions (default: 100x36)\n"
          "  --time MS          scene time, 0–3600000 (default: 0)\n"
          "  --mode MODE        insert, normal, replace, visual, line or block\n"
          "  --scroll ROWS      rows above the bottom of the transcript\n"
          "  --expanded         show tool calls individually\n"
          "  --font FAMILY      monospace font (default: Monospace)\n"
          "  --output FILE      destination PNG (default: preview.png)\n", file);
}

static bool decimal(const char **at, int limit, int *value)
{
    const char *start = *at;
    int n = 0;
    while (**at >= '0' && **at <= '9') {
        n = n * 10 + **at - '0';
        if (n > limit) {
            return false;
        }
        (*at)++;
    }
    *value = n;
    return *at != start;
}

static bool options(Preview *p, int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *key = argv[i];
        if (strcmp(key, "--expanded") == 0) {
            p->expanded = true;
            continue;
        }
        i++;
        if (i == argc) {
            return false;
        }
        const char *arg = argv[i];
        if (strcmp(key, "--scene") == 0) {
            p->scene = arg;
        } else if (strcmp(key, "--chat") == 0) {
            p->chat_id = arg;
        } else if (strcmp(key, "--theme") == 0) {
            p->theme = arg;
        } else if (strcmp(key, "--theme-file") == 0) {
            p->theme_file = arg;
        } else if (strcmp(key, "--output") == 0) {
            p->output = arg;
        } else if (strcmp(key, "--mode") == 0) {
            p->mode = arg;
        } else if (strcmp(key, "--font") == 0) {
            p->font = arg;
        } else if (strcmp(key, "--size") == 0) {
            if (!decimal(&arg, 400, &p->columns) || *arg != 'x') {
                return false;
            }
            arg++;
            if (!decimal(&arg, 200, &p->rows) || *arg || !p->columns || !p->rows) {
                return false;
            }
        } else if (strcmp(key, "--time") == 0) {
            if (!decimal(&arg, 3600000, &p->time_ms) || *arg) {
                return false;
            }
        } else if (strcmp(key, "--scroll") == 0) {
            if (!decimal(&arg, 10000000, &p->scroll) || *arg) {
                return false;
            }
        } else {
            return false;
        }
    }
    if ((p->scene != nullptr && p->chat_id != nullptr) || (p->theme && p->theme_file)) {
        return false;
    }
    if (p->scene == nullptr) {
        p->scene = "conversation";
    }
    if (p->mode && strcmp(p->scene, "editor") != 0) {
        return false;
    }
    if (!p->mode) {
        p->mode = "insert";
    }
    return true;
}

static void sample_board(Board *board)
{
    static const struct {
        const char *title;
        const char *cwd;
        ChatState state;
        int age;
    } rows[] = {
        {"A quieter palette for the terminal", "~/work/phi", CHAT_IDLE, 86400},
        {"Check the route planner for edge cases", "~/work/atlas", CHAT_WORKING, 12},
        {"Add keyboard navigation to the calendar", "~/work/almanac", CHAT_NEW, 240},
        {"Investigate the failing parser test", "~/work/atlas", CHAT_FAILED, 780},
        {"Document the offline build", "~/work/phi", CHAT_IDLE, 7200},
        {"Measure startup time", "~/work/atlas", CHAT_IDLE, 172800},
    };
    board->open = true;
    board->count = sizeof rows / sizeof rows[0];
    board->selected = 1;
    for (size_t i = 0; i < board->count; i++) {
        ChatSummary *chat = &board->chats[i];
        snprintf(chat->title, sizeof chat->title, "%s", rows[i].title);
        snprintf(chat->cwd, sizeof chat->cwd, "%s", rows[i].cwd);
        chat->modified_s = 1800000000 - rows[i].age;
        chat->starred = i == 0;
        board->states[i] = rows[i].state;
    }
}

static bool snapshot(Ui *ui, const Preview *p)
{
    char path[PATH_MAX + 64];
    const char *id = p->chat_id;
    if (id != nullptr) {
        if (!chat_side_path(id, ".jsonl", path, sizeof path)) {
            return false;
        }
    } else {
        id = "preview";
        ssize_t n = readlink("/proc/self/exe", path, PATH_MAX);
        if (n <= 0 || n >= PATH_MAX) {
            return false;
        }
        path[n] = '\0';
        char *base = strrchr(path, '/');
        if (base == nullptr) {
            return false;
        }
        const char *file = "conversation";
        if (strcmp(p->scene, "tools") == 0) {
            file = "tools";
        } else if (strcmp(p->scene, "command") == 0) {
            file = "command";
        }
        snprintf(base, 64, "/../tests/preview/%s.jsonl", file);
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        report("open %s: %s", path, strerror(errno));
        return false;
    }
    if (!chat_snapshot(&ui->chat, id, fd)) {
        return false;
    }
    ui->has_chat = true;
    ui->welcome_gone = !ui->theme.welcome || (ui->chat.count && !ui->theme.welcome_keep);
    snprintf(ui->path, sizeof ui->path, "%s", ui->chat.cwd.data);
    abbreviate_home(ui->path, strlen(ui->path));
    snprintf(ui->model, sizeof ui->model, "%s", ui->chat.model.data);
    snprintf(ui->effort, sizeof ui->effort, "%s", ui->chat.effort.data);
    return true;
}

static bool sample_editor(Editor *editor, const char *mode)
{
    static const char draft[] = "Review the parser changes.\nCheck the empty input case.\nKeep the existing API.";
    editor_paste(editor, draft, sizeof draft - 1);
    if (strcmp(mode, "insert") == 0) {
        return true;
    }
    editor->cursor = 7;
    editor->anchor = 0;
    if (strcmp(mode, "normal") == 0) {
        editor->mode = MODE_NORMAL;
    } else if (strcmp(mode, "replace") == 0) {
        editor->mode = MODE_REPLACE;
    } else if (strcmp(mode, "visual") == 0) {
        editor->mode = MODE_VISUAL;
        editor->cursor = 16;
    } else if (strcmp(mode, "line") == 0) {
        editor->mode = MODE_VISUAL_LINE;
        editor->cursor = 26;
    } else if (strcmp(mode, "block") == 0) {
        editor->mode = MODE_VISUAL_BLOCK;
        editor->cursor = 58;
    } else {
        report("unknown editor mode: %s", mode);
        return false;
    }
    return true;
}

static bool prepare(Ui *ui, const Preview *p)
{
    if (!ui_allocate(ui) || !screen_resize(&ui->screen, p->rows, p->columns)) {
        return false;
    }
    if (p->theme_file != nullptr) {
        if (!theme_load_file(&ui->theme, p->theme_file)) {
            return false;
        }
    } else if (p->theme != nullptr) {
        if (!theme_load_named(&ui->theme, p->theme)) {
            return false;
        }
    } else if (!theme_load(&ui->theme, ui->theme_name, sizeof ui->theme_name)) {
        return false;
    }
    if (p->expanded) {
        ui->theme.tool_compact = false;
    }
    snprintf(ui->path, sizeof ui->path, "~/work/atlas");
    snprintf(ui->model, sizeof ui->model, "%s", default_model);
    snprintf(ui->effort, sizeof ui->effort, "%s", default_effort);
    ui_welcome_again(ui);
    frame_ms = p->time_ms;
    while (ui->mascot.next_ms <= frame_ms) {
        bool moved = mascot_step(&ui->mascot, &ui->theme, ui->mascot.next_ms);
        (void)moved;
    }
    ui->scroll = p->scroll;
    if (strcmp(p->scene, "board") == 0) {
        sample_board(&ui->board);
    } else if (strcmp(p->scene, "editor") == 0) {
        ui->welcome_gone = true;
        return sample_editor(&ui->editor, p->mode);
    } else if (strcmp(p->scene, "welcome") == 0) {
        return true;
    } else if (strcmp(p->scene, "departure") == 0) {
        frame_ms = 1;
        ui_begin_turn(ui, frame_ms);
        ui->turn.working = true;
        frame_ms += p->time_ms;
        if (ui->theme.welcome_widget == &inscription_widget) {
            strcpy(ui->submitted.token, "preview");
            buf_init(&ui->submitted.text, 1024);
            return buf_append_str(&ui->submitted.text, "Check the last stop.") &&
                   buf_append_str(&ui->stream_text, "Checking the loop.");
        }
    } else if (strcmp(p->scene, "command") == 0) {
        ui->turn.working = true;
        if (!buf_append_str(&ui->running_tool, "bash  grep -n parse_field src/parser.c")) return false;
        return snapshot(ui, p);
    } else if (strcmp(p->scene, "summary") == 0) {
        ui->turn.working = true;
        ui->welcome_gone = true;
        // Exercise a real response boundary and a tool without a new summary.
        const char *events[] = {
            "{\"kind\":\"reasoning\",\"text\":\"**Checking the last iteration of the loop**\",\"detail\":\"\",\"input\":0,\"cached\":0,\"output\":0}",
            "{\"kind\":\"stream_end\",\"text\":\"\",\"detail\":\"\",\"input\":0,\"cached\":0,\"output\":0}",
            "{\"kind\":\"tool_start\",\"text\":\"read  src/parser.c\",\"detail\":\"\",\"input\":0,\"cached\":0,\"output\":0}",
            "{\"kind\":\"tool_done\",\"text\":\"\",\"detail\":\"\",\"input\":0,\"cached\":0,\"output\":0}",
        };
        if (p->time_ms < 200) return true;
        frame_ms = 200;
        ui_on_event_line(ui, events[0], strlen(events[0]));
        if (p->time_ms >= 1501) {
            frame_ms = 1501;
            for (size_t i = 1; i < sizeof events / sizeof events[0]; i++) {
                ui_on_event_line(ui, events[i], strlen(events[i]));
            }
            ui_clear_response(ui);
        }
        if (p->time_ms >= 2000) {
            if (!buf_append_str(&ui->stream_reasoning, "Checking the empty route")) return false;
            ui_update_fragment(ui, 2000);
        }
        frame_ms = p->time_ms;
    } else if (strcmp(p->scene, "steering") == 0) {
        ui->turn.working = true;
        ui->welcome_gone = true;
        return buf_append_str(&ui->steering.latest, "preview") &&
               buf_append_str(&ui->steering.text, "Keep the original function signature.\n\nCheck empty routes too.");
    } else if (strcmp(p->scene, "stream") == 0) {
        ui->turn.working = true;
        ui->welcome_gone = true;
        if (!buf_append_str(&ui->stream_reasoning, "Checking the last iteration of the loop.")) return false;
        ui_update_fragment(ui, 0);
        return buf_append_str(&ui->stream_text, "The **last stop** is missing because `count - 1` excludes it. "
                              "I'll check the empty route too.");
    } else if (strcmp(p->scene, "done") == 0) {
        if (!snapshot(ui, p)) return false;
        if (ui->theme.done_fade && ui->chat.run_count) {
            // The completion may precede the spinner leaving by longer
            // than the entire fade. Measure preview time from its release.
            ui->done_pending = true;
            ui->turn.working = true;
            frame_ms = 0;
            ui_draw(ui);
            frame_ms = 4000;
            ui->turn.working = false;
            ui_draw(ui);
            frame_ms += p->time_ms;
        }
    } else if (strcmp(p->scene, "conversation") == 0 || strcmp(p->scene, "tools") == 0) {
        if (!snapshot(ui, p)) {
            return false;
        }
        if (p->chat_id == nullptr) {
            const char *draft = "What about an empty input?";
            editor_paste(&ui->editor, draft, strlen(draft));
        }
    } else {
        report("unknown preview scene: %s", p->scene);
        return false;
    }
    return true;
}

// Keep glyphs on a fixed grid even when Pango falls back to another font.
constexpr int cell_width = 10;
constexpr int cell_height = 20;

static void ink(cairo_t *cr, uint32_t rgb)
{
    cairo_set_source_rgb(cr, (rgb >> 16) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0);
}

// A terminal joins these shapes across cell boundaries. Font side bearings
// otherwise leave seams through panel edges, table borders and pixel art.
static bool geometry(cairo_t *cr, uint32_t cp, int x, int y)
{
    if (cp == 0x2501) {
        cairo_rectangle(cr, x, y + cell_height / 2 - 1, cell_width, 2);
    } else if (cp == 0x2550) {
        cairo_rectangle(cr, x, y + cell_height / 2 - 2, cell_width, 1);
        cairo_rectangle(cr, x, y + cell_height / 2 + 1, cell_width, 1);
    } else if (cp >= 0x2500 && cp <= 0x253c) {
        // Light lines used by the table renderer. Bits: left, right, up, down.
        static const unsigned char lines[] = {
            [0x00] = 3, [0x02] = 12, [0x0c] = 10, [0x10] = 9, [0x14] = 6, [0x18] = 5,
            [0x1c] = 14, [0x24] = 13, [0x2c] = 11, [0x34] = 7, [0x3c] = 15,
        };
        unsigned mask = lines[cp - 0x2500];
        if (!mask) {
            return false;
        }
        int cx = x + cell_width / 2 - 1;
        int cy = y + cell_height / 2 - 1;
        if (mask & 1) {
            cairo_rectangle(cr, x, cy, cx - x + 1, 1);
        }
        if (mask & 2) {
            cairo_rectangle(cr, cx, cy, x + cell_width - cx, 1);
        }
        if (mask & 4) {
            cairo_rectangle(cr, cx, y, 1, cy - y + 1);
        }
        if (mask & 8) {
            cairo_rectangle(cr, cx, cy, 1, y + cell_height - cy);
        }
    } else if (cp >= 0x2580 && cp <= 0x259f) {
        // Top left, top right, bottom left, bottom right, in Unicode order.
        static const unsigned char quadrants[] = {
            3, 0, 0, 0, 12, 0, 0, 0, 15, 0, 0, 0, 5, 0, 0, 0,
            10, 0, 0, 0, 0, 0, 4, 8, 1, 13, 9, 7, 11, 2, 6, 14,
        };
        unsigned mask = quadrants[cp - 0x2580];
        if (!mask) {
            return false;
        }
        for (int i = 0; i < 4; i++) {
            if (mask & (1u << i)) {
                cairo_rectangle(cr, x + (i % 2) * cell_width / 2, y + (i / 2) * cell_height / 2,
                                cell_width / 2, cell_height / 2);
            }
        }
    } else {
        return false;
    }
    cairo_fill(cr);
    return true;
}

// A terminal can redefine its palette. Use xterm's reference colours offline.
static uint32_t preview_rgb(uint32_t color, uint32_t fallback)
{
    if (color == color_default) {
        return fallback;
    }
    if (color < color_indexed) {
        return color;
    }
    static const uint32_t ansi[] = {
        0x000000, 0xcd0000, 0x00cd00, 0xcdcd00, 0x0000ee, 0xcd00cd, 0x00cdcd, 0xe5e5e5,
        0x7f7f7f, 0xff0000, 0x00ff00, 0xffff00, 0x5c5cff, 0xff00ff, 0x00ffff, 0xffffff,
    };
    unsigned i = color & 255;
    if (i < 16) {
        return ansi[i];
    }
    if (i >= 232) {
        return (8 + 10 * (i - 232)) * 0x010101u;
    }
    static const uint32_t levels[] = {0, 95, 135, 175, 215, 255};
    i -= 16;
    return (levels[i / 36] << 16) | (levels[i / 6 % 6] << 8) | levels[i % 6];
}

static void paint_cell(cairo_t *cr, PangoLayout *layout, const Cell *cell, int x, int y, CursorShape cursor)
{
    uint32_t fg = preview_rgb(cell->style.fg, 0xe0e0e0);
    uint32_t bg = preview_rgb(cell->style.bg, 0x101010);
    int flags = cell->style.flags;
    if (((flags & STYLE_REVERSE) != 0) != (cursor == CURSOR_BLOCK)) {
        uint32_t swap = fg;
        fg = bg;
        bg = swap;
    }
    int width = cell->width * cell_width;
    ink(cr, bg);
    cairo_rectangle(cr, x, y, width, cell_height);
    cairo_fill(cr);
    ink(cr, fg);
    if (flags & STYLE_DIM) {
        cairo_set_source_rgba(cr, (fg >> 16) / 255.0, ((fg >> 8) & 255) / 255.0, (fg & 255) / 255.0, 0.6);
    }
    if (cell->codepoint != ' ' && cell->codepoint != 0 && !geometry(cr, cell->codepoint, x, y)) {
        char text[4];
        size_t n = utf8_encode(cell->codepoint, text);
        pango_layout_set_text(layout, text, (int)n);
        int w, h;
        pango_layout_get_pixel_size(layout, &w, &h);
        cairo_save(cr);
        cairo_rectangle(cr, x, y, width, cell_height);
        cairo_clip(cr);
        cairo_move_to(cr, x + (width - w) / 2, y + (cell_height - h) / 2);
        pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);
    }
    if (flags & STYLE_UNDERLINE) {
        cairo_rectangle(cr, x, y + cell_height - 2, width, 1);
        cairo_fill(cr);
    }
    if (cursor == CURSOR_BAR) {
        cairo_rectangle(cr, x, y, 2, cell_height);
        cairo_fill(cr);
    }
}

static cairo_status_t png_bytes(void *context, const unsigned char *data, unsigned int length)
{
    if (!buf_append(context, data, length)) {
        return CAIRO_STATUS_WRITE_ERROR;
    }
    return CAIRO_STATUS_SUCCESS;
}

// Repeated renders can replace a PNG, never a transcript or a theme file.
static bool output_available(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return errno == ENOENT;
    }
    char header[8];
    ssize_t n = read(fd, header, sizeof header);
    close(fd);
    return n == 8 && memcmp(header, "\x89PNG\r\n\x1a\n", 8) == 0;
}

static bool write_png(const Screen *screen, const Preview *p)
{
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, screen->columns * cell_width,
                                                          screen->rows * cell_height);
    cairo_t *cr = cairo_create(surface);
    PangoLayout *layouts[4];
    for (int i = 0; i < 4; i++) {
        layouts[i] = pango_cairo_create_layout(cr);
        PangoFontDescription *font = pango_font_description_new();
        pango_font_description_set_family(font, p->font);
        pango_font_description_set_absolute_size(font, 16 * PANGO_SCALE);
        if (i & 1) {
            pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
        }
        if (i & 2) {
            pango_font_description_set_style(font, PANGO_STYLE_ITALIC);
        }
        pango_layout_set_font_description(layouts[i], font);
        pango_font_description_free(font);
    }
    for (int row = 0; row < screen->rows; row++) {
        for (int col = 0; col < screen->columns; col++) {
            const Cell *cell = &screen->back[row * screen->columns + col];
            if (!cell->width) {
                continue;
            }
            CursorShape cursor = CURSOR_HIDDEN;
            if (row == screen->cursor_row && col == screen->cursor_column) {
                cursor = screen->cursor_shape;
            }
            int index = 0;
            if (cell->style.flags & STYLE_BOLD) {
                index++;
            }
            if (cell->style.flags & STYLE_ITALIC) {
                index += 2;
            }
            paint_cell(cr, layouts[index], cell, col * cell_width, row * cell_height, cursor);
        }
    }
    for (int i = 0; i < 4; i++) {
        g_object_unref(layouts[i]);
    }
    Buf png;
    buf_init(&png, 64 * 1024 * 1024);
    cairo_status_t status = cairo_status(cr);
    if (status == CAIRO_STATUS_SUCCESS) {
        status = cairo_surface_write_to_png_stream(surface, png_bytes, &png);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    bool ok = false;
    if (status != CAIRO_STATUS_SUCCESS) {
        report("rendering PNG: %s", cairo_status_to_string(status));
    } else if (!output_available(p->output)) {
        report("refusing to replace %s: not a readable PNG", p->output);
    } else {
        ok = write_file_atomic(p->output, png.data, png.length, 0600);
    }
    buf_free(&png);
    return ok;
}

int main(int argc, char **argv)
{
    Preview p = {.columns = 100, .rows = 36, .font = "Monospace", .output = "preview.png"};
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (!options(&p, argc, argv)) {
        usage(stderr);
        return 2;
    }
    if (!screen_use_unicode_widths()) {
        return 1;
    }
    Ui *ui = malloc(sizeof *ui);
    if (ui == nullptr) {
        report("out of memory");
        return 1;
    }
    bool ok = prepare(ui, &p);
    if (ok) {
        ui_draw(ui);
        ok = write_png(&ui->screen, &p);
    }
    ui_free(ui);
    free(ui);
    if (!ok) {
        return 1;
    }
    printf("%s (%dx%d cells)\n", p.output, p.columns, p.rows);
    return 0;
}
