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

void board_read(Board *board)
{
    char selected_id[32];
    selected_id[0] = '\0';
    if (board->count > 0) {
        snprintf(selected_id, sizeof selected_id, "%s", board->chats[board->selected].id);
    }
    size_t count = 0;
    if (!chat_board_list(board->chats, max_board_chats, &count)) {
        count = 0;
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
    board->selected = 0;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(board->chats[i].id, selected_id) == 0) {
            board->selected = i;
        }
    }
    board->stale = false;
    board->read_ms = monotonic_ms();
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

void board_draw(const Board *board, Screen *screen, const Theme *theme)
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
    const char hint[] = "Enter opens · s star/unstar · Esc back · q quit";
    int hint_row = screen->rows - 2;
    screen_text(screen, hint_row, left, right, hint, strlen(hint), faint);
    if (board->count == 0) {
        const char empty[] = "No chats yet. Esc starts one.";
        screen_text(screen, 3, left, right, empty, strlen(empty), muted);
        return;
    }
    // The rows: a heading over each group, a gap between groups.
    BoardRow *rows = calloc(board->count + 4 + 3 * (size_t)theme->board_gap, sizeof *rows);
    if (rows == nullptr) {
        report("out of memory");
        return;
    }
    const char *headings[] = {"★ Starred", "Working", "New", "Saved"};
    size_t row_count = 0;
    size_t selected_row = 0;
    int last_rank = -1;
    for (size_t i = 0; i < board->count; i++) {
        int rank = board_rank(&board->chats[i], board->states[i]);
        if (rank != last_rank) {
            for (int gap = 0; last_rank >= 0 && gap < theme->board_gap; gap++) {
                rows[row_count] = (BoardRow){BOARD_GAP, nullptr, 0};
                row_count++;
            }
            rows[row_count] = (BoardRow){BOARD_HEADING, headings[rank], 0};
            row_count++;
            last_rank = rank;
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
    // Scroll so the chosen chat is in view.
    size_t first = 0;
    if (selected_row >= (size_t)visible) {
        first = selected_row - (size_t)visible + 1;
    }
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
            screen_text(screen, row, left, right, entry->heading, strlen(entry->heading), heading);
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
    free(rows);
}

// The board changes when a working chat's spinner moves, when the chats
// change (read again at most every board_refresh_ms), and as ages grow.
int board_wait_ms(const Board *board, const Theme *theme, long long now_ms)
{
    long long next_ms = board->read_ms + board_age_refresh_ms;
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
