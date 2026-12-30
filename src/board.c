#include "board.h"
#include "chat.h"
#include "motion.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Pin starred chats without losing their live state.
static int board_rank(const ChatSummary *chat, ChatState state)
{
    if (chat->starred) {
        return 0;
    }
    switch (state) {
    case CHAT_WORKING:
        return 1;
    case CHAT_NEW:
    case CHAT_FAILED:
        return 2;
    case CHAT_IDLE:
        return 3;
    }
    return 3;
}

static int section(const Board *board, size_t index)
{
    return board_rank(&board->chats[index], board->states[index]);
}

static bool matches(const Board *board, size_t index)
{
    const ChatSummary *chat = &board->chats[index];
    return !board->query[0] || strcasestr(chat->title, board->query) ||
           strcasestr(chat->cwd, board->query) || strcasestr(chat->id, board->query);
}

// A folded group has a single selectable row represented by its first chat.
// Searching temporarily reveals matching chats without losing the folds.
static bool folded(const Board *board, int group)
{
    return !board->query[0] && board->folded[group];
}

static bool visible(const Board *board, size_t index)
{
    int group = section(board, index);
    if (folded(board, group)) {
        return index == 0 || section(board, index - 1) != group;
    }
    return matches(board, index);
}

void board_focus(Board *board)
{
    if (board->selected < board->count) {
        int group = section(board, board->selected);
        while (folded(board, group) && board->selected && section(board, board->selected - 1) == group) {
            board->selected--;
        }
    }
}

static void select_visible(Board *board)
{
    board_focus(board);
    if (board->selected < board->count && visible(board, board->selected)) {
        return;
    }
    board->selected = 0;
    while (board->selected < board->count && !visible(board, board->selected)) {
        board->selected++;
    }
}

// The window and the board tool share the same cutoff, states and ordering.
static bool load_board(Board *board)
{
    size_t count = 0;
    if (!chat_board_list(board->chats, max_board_chats, &count)) {
        board->count = 0;
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        ChatState state = CHAT_IDLE;
        if (!chat_state(&board->chats[i], &state)) {
            state = CHAT_IDLE;
        }
        board->states[i] = state;
    }
    // By rank, keeping the newest first within each (a stable sort).
    for (size_t i = 1; i < count; i++) {
        ChatSummary chat = board->chats[i];
        ChatState state = board->states[i];
        size_t j = i;
        int rank = board_rank(&chat, state);
        while (j > 0 && board_rank(&board->chats[j - 1], board->states[j - 1]) > rank) {
            board->chats[j] = board->chats[j - 1];
            board->states[j] = board->states[j - 1];
            j--;
        }
        board->chats[j] = chat;
        board->states[j] = state;
    }
    board->count = count;
    return true;
}

void board_read(Board *board)
{
    int selected_section = -1;
    char selected_id[32];
    selected_id[0] = '\0';
    if (board->selected < board->count) {
        int group = section(board, board->selected);
        if (folded(board, group)) {
            selected_section = group;
        }
        snprintf(selected_id, sizeof selected_id, "%s", board->chats[board->selected].id);
    }
    bool loaded = load_board(board);
    (void)loaded;
    size_t count = board->count;
    board->selected = 0;
    for (size_t i = 0; i < count; i++) {
        // A folded heading belongs to the section, not its changing first chat.
        if (section(board, i) == selected_section) {
            board->selected = i;
            break;
        }
        if (strcmp(board->chats[i].id, selected_id) == 0) {
            board->selected = i;
        }
    }
    select_visible(board);
    board->stale = false;
    board->read_ms = monotonic_ms();
}

bool board_query(const JsonDoc *args, const char *chat_id, Buf *out)
{
    Board board = {0};
    int query = json_get(args, 0, "query");
    int state = json_get(args, 0, "state");
    int offset = json_get(args, 0, "offset");
    long long skip = 0;
    // Never silently turn a malformed filter into an unfiltered listing.
    if (args->count != 1u + 2u * ((query >= 0) + (state >= 0) + (offset >= 0))) {
        return buf_append_str(out, "error: expected only query, state and offset");
    }
    if (offset >= 0 && (!json_integer_value(args, offset, &skip) || skip < 0)) {
        return buf_append_str(out, "error: offset must be a nonnegative integer");
    }
    if (state >= 0 && !json_string_is(args, state, "working") && !json_string_is(args, state, "new") &&
        !json_string_is(args, state, "failed") && !json_string_is(args, state, "idle")) {
        return buf_append_str(out, "error: invalid board state");
    }
    if (query >= 0) {
        Buf text;
        buf_init(&text, sizeof board.query - 1);
        bool valid = json_string_value(args, query, &text) && !memchr(text.data, 0, text.length);
        if (valid) memcpy(board.query, text.data, text.length);
        buf_free(&text);
        if (!valid) return buf_append_str(out, "error: query must be a string of at most 159 bytes without NUL");
    }
    board.chats = calloc(max_board_chats, sizeof *board.chats);
    board.states = calloc(max_board_chats, sizeof *board.states);
    if (!board.chats || !board.states || !load_board(&board)) {
        free(board.chats);
        free(board.states);
        return buf_append_str(out, "error: unable to read the chat board");
    }
    // Bound each page even when paths and titles require JSON escaping.
    bool ok = buf_append_str(out, "{\"chats\":[");
    int total = 0, shown = 0;
    for (size_t i = 0; ok && i < board.count; i++) {
        const ChatSummary *chat = &board.chats[i];
        const char *status = board.states[i] == CHAT_IDLE ? "idle" : chat_state_name(board.states[i]);
        if (!strcmp(chat->id, chat_id) || !matches(&board, i) ||
            (state >= 0 && !json_string_is(args, state, status))) continue;
        total++;
        if (total <= skip || shown == 10) continue;
        ok = buf_appendf(out, "%s{\"id\":\"%s\",\"state\":\"%s\",\"starred\":%s,\"modified_s\":%lld,\"title\":",
                         shown ? "," : "", chat->id, status, chat->starred ? "true" : "false", chat->modified_s) &&
             json_append_string(out, chat->title, strlen(chat->title)) && buf_append_str(out, ",\"cwd\":") &&
             json_append_string(out, chat->cwd, strlen(chat->cwd)) && buf_append_str(out, "}");
        shown++;
    }
    free(board.chats);
    free(board.states);
    return ok && buf_appendf(out, "],\"total\":%d}", total);
}

static void move_selection(Board *board, int start, int step)
{
    for (int i = start; i >= 0 && i < (int)board->count; i += step) {
        if (visible(board, (size_t)i)) {
            board->selected = (size_t)i;
            break;
        }
    }
}

static void edit_line(Board *board, const Key *key, const Buf *paste)
{
    char *line = board->query;
    if (board->mode == BOARD_RENAME) {
        line = board->name;
    }
    size_t used = strlen(line);
    board->failed = false;
    if (key->kind == KEY_ESCAPE || (key->kind == KEY_CONTROL && key->letter == 'c')) {
        if (board->mode == BOARD_SEARCH) {
            board->query[0] = '\0';
        }
        board->mode = BOARD_BROWSE;
    } else if (key->kind == KEY_ENTER) {
        if (board->mode == BOARD_RENAME) {
            if (!chat_set_title(board->chats[board->selected].id, line)) {
                board->failed = true;
                return;
            }
            board->query[0] = '\0';
            board->folded[section(board, board->selected)] = false;
            board_read(board);
        }
        board->mode = BOARD_BROWSE;
    } else if (key->kind == KEY_CONTROL && key->letter == 'u') {
        line[0] = '\0';
    } else if (key->kind == KEY_BACKSPACE && used) {
        do {
            used--;
        } while (used && ((unsigned char)line[used] & 0xc0) == 0x80);
        line[used] = '\0';
    } else if (key->kind == KEY_CHARACTER || key->kind == KEY_PASTE) {
        char bytes[4];
        const char *text = bytes;
        size_t length = 0;
        if (key->kind == KEY_PASTE) {
            text = paste->data;
            length = paste->length;
        } else {
            length = utf8_encode(key->codepoint, bytes);
        }
        if (used + length >= sizeof board->name) {
            board->failed = true;
            return;
        }
        for (size_t i = 0; i < length; i++) {
            if ((unsigned char)text[i] < 32 || text[i] == 127) {
                board->failed = true;
                return;
            }
        }
        if (length) {
            memcpy(line + used, text, length);
            line[used + length] = '\0';
        }
    }
    select_visible(board);
}

bool board_input(Board *board, const Key *key, const Buf *paste)
{
    if (board->mode != BOARD_BROWSE) {
        edit_line(board, key, paste);
        return false;
    }
    uint32_t ch = 0;
    if (key->kind == KEY_CHARACTER) {
        ch = key->codepoint;
    }
    if (ch == '/') {
        board->mode = BOARD_SEARCH;
        return false;
    }
    if (key->kind == KEY_ESCAPE) {
        board->query[0] = '\0';
        select_visible(board);
        return false;
    }
    if (board->selected >= board->count) {
        return false;
    }
    int group = section(board, board->selected);
    bool closed = folded(board, group);
    const ChatSummary *chat = &board->chats[board->selected];
    if (ch == 'j' || key->kind == KEY_DOWN || key->kind == KEY_WHEEL_DOWN ||
        (key->kind == KEY_CONTROL && key->letter == 'n')) {
        move_selection(board, (int)board->selected + 1, 1);
    } else if (ch == 'k' || key->kind == KEY_UP || key->kind == KEY_WHEEL_UP ||
               (key->kind == KEY_CONTROL && key->letter == 'p')) {
        move_selection(board, (int)board->selected - 1, -1);
    } else if (ch == 'g' || key->kind == KEY_HOME) {
        move_selection(board, 0, 1);
    } else if (ch == 'G' || key->kind == KEY_END) {
        move_selection(board, (int)board->count - 1, -1);
    } else if (key->kind == KEY_ENTER && !closed) {
        return true;
    } else if (!board->query[0] && (ch == ' ' || ch == 'h' || ch == 'l' || key->kind == KEY_LEFT ||
               key->kind == KEY_RIGHT || key->kind == KEY_ENTER || key->kind == KEY_TAB)) {
        bool collapse = !closed;
        if (ch == 'h' || key->kind == KEY_LEFT) {
            collapse = true;
        } else if (ch == 'l' || key->kind == KEY_RIGHT) {
            collapse = false;
        }
        board->folded[group] = collapse;
        board_focus(board);
    } else if (!closed && ch == 'r') {
        board->mode = BOARD_RENAME;
        board->name[0] = '\0';
    } else if (!closed && ch == 's') {
        if (chat_set_starred(chat->id, !chat->starred)) {
            board_read(board);
        }
    }
    return false;
}

typedef enum {
    BOARD_HEADING,
    BOARD_CHAT,
    BOARD_GAP,
} BoardRowKind;

typedef struct {
    BoardRowKind kind;
    // BOARD_HEADING: its text; BOARD_CHAT: the chat's index.
    const char *heading;
    size_t index;
} BoardRow;

void board_draw(Board *board, Screen *screen, const Theme *theme)
{
    Style base = {color_default, theme->background, 0};
    screen_clear(screen, base);
    screen_set_cursor(screen, 0, 0, CURSOR_HIDDEN);
    int left = theme->margin;
    if (left < 1) {
        left = 1;
    }
    if (screen->columns > 2 * (left + theme->board_padding) + 8) {
        left += theme->board_padding;
    }
    int right = screen->columns - left;
    Style title = base;
    title.fg = theme_color(theme->board_title, theme->accent);
    title.flags = STYLE_BOLD;
    Style muted = base;
    muted.fg = theme->muted;
    Style faint = base;
    faint.fg = theme->faint;
    screen_text(screen, 1, left, right, "Chats", strlen("Chats"), title);
    const char *hint = "Enter open · / search · r rename · s star · Space fold · Esc back";
    if (right - left < 65) {
        hint = "/ search · r rename · Space fold · s star · Esc back";
    }
    const char *label = nullptr;
    const char *value = board->query;
    if (board->mode == BOARD_RENAME) {
        label = "Rename  ";
        value = board->name;
        hint = "Enter save · empty resets title · Ctrl-U clear · Esc cancel";
    } else if (board->mode == BOARD_SEARCH || board->query[0]) {
        label = "Search  ";
        hint = "Enter filter · Ctrl-U clear · Esc clear search";
        if (board->mode == BOARD_BROWSE) {
            hint = "Enter open · / edit search · r rename · s star · Esc clear";
        }
    }
    if (board->failed) {
        hint = "Couldn't apply that change · one line, up to 159 bytes";
    }
    if (label != nullptr) {
        int start = screen_text(screen, 1, left + 8, right, label, strlen(label), muted);
        while (*value && text_width(value, strlen(value)) >= right - start) {
            uint32_t cp;
            value += utf8_decode(value, strlen(value), &cp);
        }
        int end = screen_text(screen, 1, start, right, value, strlen(value), title);
        if (board->mode != BOARD_BROWSE) {
            screen_set_cursor(screen, 1, end, CURSOR_BAR);
        }
    }
    int hint_row = screen->rows - 2;
    screen_text(screen, hint_row, left, right, hint, strlen(hint), faint);
    if (board->selected >= board->count) {
        const char *empty = "No chats yet. Esc starts one.";
        if (board->query[0]) {
            empty = "No matching chats.";
        }
        screen_text(screen, 3, left, right, empty, strlen(empty), muted);
        return;
    }
    // The rows: a heading over each group, a gap between groups.
    BoardRow rows[max_board_chats + 4 + 3 * 2];
    int counts[4] = {0};
    int working = 0, unread = 0, failed = 0;
    for (size_t i = 0; i < board->count; i++) {
        if (matches(board, i)) {
            counts[section(board, i)]++;
            switch (board->states[i]) {
            case CHAT_WORKING: working++; break;
            case CHAT_NEW: unread++; break;
            case CHAT_FAILED: failed++; break;
            case CHAT_IDLE: break;
            }
        }
    }
    // Include starred and folded chats, even when their marks are offscreen.
    if (!label && (working || unread || failed)) {
        char summary[96];
        snprintf(summary, sizeof summary, "%d working   %d new   %d failed", working, unread, failed);
        int start = right - text_width(summary, strlen(summary));
        if (start >= left + 8) {
            screen_text(screen, 1, start, right, summary, strlen(summary), muted);
        }
    }
    const char *headings[] = {"★ Starred", "Working", "Inbox", "Saved"};
    size_t row_count = 0;
    size_t selected_row = 0;
    int last_rank = -1;
    for (size_t i = 0; i < board->count; i++) {
        if (!visible(board, i)) {
            continue;
        }
        int rank = board_rank(&board->chats[i], board->states[i]);
        if (rank != last_rank) {
            for (int gap = 0; last_rank >= 0 && gap < theme->board_gap; gap++) {
                rows[row_count] = (BoardRow){BOARD_GAP, nullptr, 0};
                row_count++;
            }
            rows[row_count] = (BoardRow){BOARD_HEADING, headings[rank], i};
            row_count++;
            last_rank = rank;
        }
        if (folded(board, rank)) {
            if (i == board->selected) {
                selected_row = row_count - 1;
            }
            continue;
        }
        if (i == board->selected) {
            selected_row = row_count;
        }
        rows[row_count] = (BoardRow){BOARD_CHAT, nullptr, i};
        row_count++;
    }
    int top = 3;
    int visible = hint_row - 1 - top;
    if (visible < 1) {
        visible = 1;
    }
    // On refresh, follow the selected chat without moving the cursor. On
    // navigation, scroll only when the cursor would leave the viewport.
    const char *id = board->chats[board->selected].id;
    size_t first = board->first_row;
    if (id[0] && strcmp(id, board->cursor_id) == 0) {
        first = 0;
        if (selected_row > board->cursor_row) {
            first = selected_row - board->cursor_row;
        }
    }
    if (first > selected_row) {
        first = selected_row;
    } else if (selected_row >= first + (size_t)visible) {
        first = selected_row - (size_t)visible + 1;
    }
    if (row_count <= (size_t)visible) {
        first = 0;
    } else if (first + (size_t)visible > row_count) {
        first = row_count - (size_t)visible;
    }
    board->first_row = first;
    board->cursor_row = selected_row - first;
    snprintf(board->cursor_id, sizeof board->cursor_id, "%s", id);
    long long now_ms = monotonic_ms();
    long long now_s = wall_time_s();
    for (size_t r = first; r < row_count && (int)(r - first) < visible; r++) {
        int row = top + (int)(r - first);
        const BoardRow *entry = &rows[r];
        if (entry->kind == BOARD_GAP) {
            continue;
        }
        if (entry->kind == BOARD_HEADING) {
            Style heading = muted;
            heading.fg = theme_color(theme->board_heading, theme->muted);
            heading.flags = STYLE_BOLD;
            int group = section(board, entry->index);
            const char *arrow = "▾";
            if (folded(board, group)) {
                arrow = "▸";
                if (r == selected_row) {
                    heading.bg = theme_color(theme->board_highlight, theme->panel);
                    heading.fg = theme_color(theme->board_selected, theme->accent);
                    screen_fill(screen, row, left, right - left, heading);
                }
            }
            char label_text[64];
            snprintf(label_text, sizeof label_text, "%s %s  %d", arrow, entry->heading, counts[group]);
            screen_text(screen, row, left, right, label_text, strlen(label_text), heading);
            continue;
        }
        const ChatSummary *chat = &board->chats[entry->index];
        ChatState state = board->states[entry->index];
        bool chosen = entry->index == board->selected;
        Style row_style = base;
        if (chosen) {
            row_style.bg = theme_color(theme->board_highlight, theme->panel);
            screen_fill(screen, row, left, right - left, row_style);
        }
        // The mark: a spinner while working, a dot for news, a cross for failure.
        char mark[32];
        mark[0] = '\0';
        Style mark_style = row_style;
        switch (state) {
        case CHAT_WORKING:
            spinner_frame(theme, now_ms, mark, sizeof mark);
            mark_style.fg = theme->spinner;
            break;
        case CHAT_NEW:
            snprintf(mark, sizeof mark, "%s", theme_text(theme, theme->board_new));
            mark_style.fg = theme_color(theme->board_new_color, theme->accent);
            break;
        case CHAT_FAILED:
            snprintf(mark, sizeof mark, "%s", theme_text(theme, theme->board_failed));
            if (mark[0] == '\0') {
                snprintf(mark, sizeof mark, "%s", theme_text(theme, theme->glyph_fail));
            }
            if (mark[0] == '\0') {
                snprintf(mark, sizeof mark, "✗");
            }
            mark_style.fg = theme_color(theme->board_failed_color, theme->error);
            break;
        case CHAT_IDLE:
            break;
        }
        screen_text(screen, row, left + 1, left + 3, mark, strlen(mark), mark_style);
        // Where it works and how long ago it changed, at the right.
        char age[16];
        format_age(now_s - chat->modified_s, age, sizeof age);
        char where[600];
        snprintf(where, sizeof where, "%.40s  %4s", chat->cwd, age);
        int where_width = text_width(where, strlen(where));
        int where_column = right - 1 - where_width;
        Style where_style = row_style;
        where_style.fg = theme->muted;
        int title_end = right - 1;
        if (where_column > left + 24) {
            screen_text(screen, row, where_column, right - 1, where, strlen(where), where_style);
            title_end = where_column - 2;
        }
        const char *text = chat->title;
        if (text[0] == '\0') {
            text = "(nothing said yet)";
        }
        Style title_style = row_style;
        title_style.fg = theme->text;
        if (chosen) {
            title_style.fg = theme_color(theme->board_selected, theme->accent);
            title_style.flags = STYLE_BOLD;
        }
        screen_text(screen, row, left + 4, title_end, text, strlen(text), title_style);
    }
}

// The board changes when a working chat's spinner moves, when the chats
// change (read again at most every board_refresh_ms), and as ages grow.
int board_wait_ms(const Board *board, const Theme *theme, long long now_ms)
{
    long long next_ms = board->read_ms + board_age_refresh_ms;
    if (board->mode == BOARD_RENAME) {
        return -1;
    }
    if (board->stale) {
        next_ms = board->read_ms + board_refresh_ms;
    }
    for (size_t i = 0; i < board->count; i++) {
        if (board->states[i] == CHAT_WORKING) {
            long long spinner_ms = spinner_next_ms(theme, now_ms);
            if (spinner_ms < next_ms) {
                next_ms = spinner_ms;
            }
            break;
        }
    }
    if (next_ms <= now_ms) {
        return 0;
    }
    return (int)(next_ms - now_ms);
}
