#include "composer.h"

#include <string.h>

// The completion menu shows at most this many rows, and scrolls.
constexpr int max_menu_rows = 8;

// The colour of the editor's mode: the prompt's glyph and {mode}.
uint32_t mode_colour(const Editor *editor, const Theme *theme)
{
    switch (editor->mode) {
    case MODE_INSERT:
        return theme->insert;
    case MODE_REPLACE:
        return theme_color(theme->replace, theme->accent);
    case MODE_NORMAL:
        return theme->normal;
    case MODE_VISUAL:
    case MODE_VISUAL_LINE:
    case MODE_VISUAL_BLOCK:
        return theme->visual;
    }
    return theme->insert;
}

static void draw_rule(Screen *screen, const Theme *theme, int row)
{
    Style faint = {color_default, theme->background, 0};
    faint.fg = theme_color(theme->border, theme->faint);
    const char *line = "─";
    switch (theme->prompt_border_style) {
    case RULE_SINGLE:
        break;
    case RULE_HEAVY:
        line = "━";
        break;
    case RULE_DOUBLE:
        line = "═";
        break;
    }
    for (int column = 0; column < screen->columns; column++) {
        screen_text(screen, row, column, column + 1, line, strlen(line), faint);
    }
}

// The input, wrapped at words unless one is wider than a whole line.
// Returns its height in rows and
// where the cursor is.
typedef struct {
    int rows;
    int cursor_row;
    int cursor_column;
} InputShape;

static InputShape shape_input(const Editor *editor, const Theme *theme, int start, int width, Screen *screen, int top, int first_row,
                              int max_rows)
{
    const Buf *text = &editor->text;
    InputShape shape = {1, 0, start};
    int row = 0;
    int column = start;
    size_t position = 0;
    Style text_style = {color_default, theme->background, 0};
    text_style.fg = theme_color(theme->prompt_text, theme->text);
    if (theme->prompt_panel) {
        text_style.bg = theme_color(theme->prompt_background, theme->panel);
    }
    // A known command at the start is drawn in the accent colour.
    Style command_style = text_style;
    command_style.fg = theme->accent;
    command_style.flags = STYLE_BOLD;
    size_t command_length = 0;
    if (text->length > 0 && text->data[0] == '/') {
        command_length = known_command_length(text->data, text->length);
    }
    size_t selection_start = 0;
    size_t selection_end = 0;
    bool selecting = editor_selection(editor, &selection_start, &selection_end);
    EditorBlock block = {0};
    size_t logical_column = 0;
    if (editor->mode == MODE_VISUAL_BLOCK) {
        block = editor_block(editor);
    }
    while (true) {
        bool selected = selecting && position >= selection_start && position < selection_end;
        if (position == editor->cursor) {
            shape.cursor_row = row;
            shape.cursor_column = column;
        }
        if (position >= text->length) {
            break;
        }
        uint32_t codepoint = 0;
        size_t used = utf8_decode(text->data + position, text->length - position, &codepoint);
        if (editor->mode == MODE_VISUAL_BLOCK) {
            selected = selected && codepoint != '\n' && logical_column >= block.left && logical_column < block.right;
            logical_column++;
            if (codepoint == '\n') {
                logical_column = 0;
            }
        }
        // When a word exactly fills the row, its separating space is the
        // wrap itself, not an extra column of indent on the next row.
        bool separator = column == width && codepoint == ' ' && position > 0 &&
                         text->data[position - 1] != ' ' && position + 1 < text->length &&
                         text->data[position + 1] != '\n';
        if (codepoint == '\n' || separator) {
            // A selected line break shows as one selected cell.
            int screen_row = row - first_row;
            bool visible = screen != nullptr && screen_row >= 0 && screen_row < max_rows && column < width;
            if (selected && visible) {
                Style style = text_style;
                style.bg = theme->selection;
                screen_text(screen, top + screen_row, column, column + 1, " ", 1, style);
            }
            row++;
            column = start;
            position += used;
            continue;
        }
        int character_width = codepoint_width(codepoint);
        if (codepoint == '\t') {
            character_width = 1;
            codepoint = ' ';
        }
        // Look ahead only at a word's first byte, and only as far as one
        // line. The same pass measures, draws and places the Vim cursor.
        bool wrap = column + character_width > width;
        if (!wrap && column > start && position > 0 && codepoint != ' ' &&
            (text->data[position - 1] == ' ' || text->data[position - 1] == '\t')) {
            int word = character_width;
            size_t next = position + used;
            while (next < text->length && word <= width - start) {
                uint32_t c = 0;
                next += utf8_decode(text->data + next, text->length - next, &c);
                if (c == ' ' || c == '\t' || c == '\n') {
                    break;
                }
                word += codepoint_width(c);
            }
            wrap = word <= width - start && column + word > width;
        }
        if (wrap) {
            row++;
            column = start;
            if (position == editor->cursor) {
                shape.cursor_row = row;
                shape.cursor_column = column;
            }
        }
        int screen_row = row - first_row;
        if (screen != nullptr && screen_row >= 0 && screen_row < max_rows) {
            Style style = text_style;
            if (position < command_length) {
                style = command_style;
            }
            if (selected) {
                style.bg = theme->selection;
            }
            screen_text(screen, top + screen_row, column, column + character_width, text->data + position, used,
                        style);
        }
        column += character_width;
        position += used;
    }
    shape.rows = row + 1;
    return shape;
}

// The completion menu, its last row at bottom: labels, then what each one
// is, the chosen one on the panel's colour.
void composer_menu(Screen *screen, const Theme *theme, const Completion *completion, int selected, int bottom)
{
    int rows = completion->count;
    if (rows > max_menu_rows) {
        rows = max_menu_rows;
    }
    if (rows > bottom + 1) {
        rows = bottom + 1;
    }
    if (rows <= 0) {
        return;
    }
    // Scroll so the chosen one is in view.
    int first = 0;
    if (selected >= rows) {
        first = selected - rows + 1;
    }
    int label_width = 0;
    for (int i = 0; i < completion->count; i++) {
        const char *label = completion->items[i].label;
        int width = text_width(label, strlen(label));
        if (width > label_width) {
            label_width = width;
        }
    }
    int left = theme->margin;
    int right = screen->columns - theme->margin;
    if (theme->margin == 0) {
        right = screen->columns - 1;
    }
    int label_column = left + 2;
    int detail_column = label_column + label_width + 3;
    for (int i = 0; i < rows; i++) {
        int index = first + i;
        const Candidate *candidate = &completion->items[index];
        int row = bottom - rows + 1 + i;
        bool chosen = index == selected;
        Style base = {color_default, theme->background, 0};
        screen_fill(screen, row, 0, screen->columns, base);
        if (chosen) {
            base.bg = theme->panel;
            screen_fill(screen, row, left, right - left, base);
        }
        Style label = base;
        label.fg = theme->text;
        if (chosen) {
            label.fg = theme->accent;
            label.flags = STYLE_BOLD;
        }
        Style detail = base;
        detail.fg = theme->muted;
        screen_text(screen, row, label_column, right, candidate->label, strlen(candidate->label), label);
        if (detail_column < right) {
            screen_text(screen, row, detail_column, right, candidate->detail, strlen(candidate->detail), detail);
        }
    }
}

// The panel behind the prompt: rows of its colour inside the margins, with
// half-block edges above and below if the theme has them.
static void draw_prompt_panel(Screen *screen, const Theme *theme, int top, int rows, int edge)
{
    int left = theme->margin;
    int right = screen->columns - theme->margin;
    Style panel = {color_default, theme->background, 0};
    panel.bg = theme_color(theme->prompt_background, theme->panel);
    for (int i = 0; i < rows; i++) {
        screen_fill(screen, top + i, left, right - left, panel);
    }
    if (edge == 0) {
        return;
    }
    Style half = {color_default, theme->background, 0};
    half.fg = panel.bg;
    for (int column = left; column < right; column++) {
        if (top - 1 >= 0) {
            screen_text(screen, top - 1, column, column + 1, "▄", strlen("▄"), half);
        }
        screen_text(screen, top + rows, column, column + 1, "▀", strlen("▀"), half);
    }
}

Composer composer_draw(Screen *screen, const Editor *editor, const Theme *theme)
{
    // The prompt: its glyph, then the text, wrapped inside the margins.
    const char *glyph = theme_text(theme, theme->glyph_prompt);
    int glyph_width = text_width(glyph, strlen(glyph));
    int text_column = theme->margin + glyph_width;
    if (glyph_width > 0) {
        text_column++;
    }
    int right_margin = theme->margin;
    if (right_margin < 1) {
        right_margin = 1;
    }
    int width = screen->columns - right_margin;
    // On the panel, a column of room before its right side.
    if (theme->prompt_panel) {
        width--;
    }
    int padding = theme->prompt_padding;
    if (width - text_column < 2 * padding + 2) {
        padding = 0;
    }
    text_column += padding;
    width -= padding;
    InputShape shape = shape_input(editor, theme, text_column, width, nullptr, 0, 0, 0);
    int max_input = screen->rows / 3;
    if (theme->prompt_max_percent > 0) {
        max_input = screen->rows * theme->prompt_max_percent / 100;
    }
    if (max_input > theme->prompt_max_rows) {
        max_input = theme->prompt_max_rows;
    }
    if (max_input < 1) {
        max_input = 1;
    }
    int input_rows = shape.rows;
    if (input_rows < theme->prompt_min_rows) {
        input_rows = theme->prompt_min_rows;
    }
    if (input_rows > max_input) {
        input_rows = max_input;
    }
    // The status line, and the blank rows the theme puts above it.
    int status_row = screen->rows - 1;
    int footer_gap = theme->footer_gap;
    if (footer_gap > status_row - 1) {
        footer_gap = 0;
    }
    int rule_below = 0;
    if (theme->prompt_border == BORDER_BOTH) {
        rule_below = 1;
    }
    int rule_above = 0;
    if (theme->prompt_border != BORDER_NONE) {
        rule_above = 1;
    }
    // The panel's soft edges above and below the prompt, and a gap between
    // it and the chat.
    int edge = 0;
    int panel_gap = 0;
    if (theme->prompt_panel) {
        panel_gap = theme->gap;
        if (theme->panel_edges) {
            edge = 1;
        }
    }
    int available = status_row - footer_gap - rule_below - rule_above - 2 * edge;
    if (available > 0 && input_rows > available) {
        input_rows = available;
    }
    // Scroll the input so the cursor's row is visible.
    int first_row = 0;
    if (shape.cursor_row >= input_rows) {
        first_row = shape.cursor_row - input_rows + 1;
    }
    int pad_y = theme->prompt_padding_y;
    if (2 * pad_y + input_rows > available) {
        pad_y = 0;
    }
    int panel_top = status_row - footer_gap - rule_below - edge - input_rows - 2 * pad_y;
    int input_top = panel_top + pad_y;
    int view_rows = panel_top - edge - panel_gap - rule_above;
    if (view_rows < 0) {
        view_rows = 0;
    }
    if (rule_above > 0 && panel_top - 1 >= 0) {
        draw_rule(screen, theme, panel_top - 1);
    }
    if (rule_below > 0) {
        draw_rule(screen, theme, status_row - footer_gap - 1);
    }
    if (theme->prompt_panel) {
        draw_prompt_panel(screen, theme, panel_top, input_rows + 2 * pad_y, edge);
    }
    // Keep the prompt distinct from the muted insert-mode footer.
    Style glyph_style = {color_default, theme->background, 0};
    glyph_style.fg = mode_colour(editor, theme);
    if (editor->mode == MODE_INSERT) {
        glyph_style.fg = theme->accent;
    }
    if (theme->prompt_panel) {
        glyph_style.bg = theme_color(theme->prompt_background, theme->panel);
    }
    int glyph_rows = 1;
    if (theme->panel_rail) {
        glyph_rows = input_rows;
    }
    for (int i = 0; i < glyph_rows; i++) {
        screen_text(screen, input_top + i, theme->margin + padding, text_column, glyph, strlen(glyph), glyph_style);
    }
    shape = shape_input(editor, theme, text_column, width, screen, input_top, first_row, input_rows);
    CursorShape cursor = CURSOR_BLOCK;
    if (editor->mode == MODE_INSERT) {
        cursor = CURSOR_BAR;
    }
    screen_set_cursor(screen, input_top + shape.cursor_row - first_row, shape.cursor_column, cursor);
    int notice_row = status_row;
    if (rule_above > 0 && panel_top > 0) {
        notice_row = panel_top - 1;
    }
    return (Composer){view_rows, panel_top - edge - rule_above - 1, notice_row};
}
