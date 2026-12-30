#pragma once

#include "runner.h"
#include "keys.h"
#include "json.h"
#include "screen.h"
#include "theme.h"

constexpr size_t max_board_chats = 200;
// The board reads the chats again at most this often while they change,
// and at least this often for the ages it shows.
constexpr long long board_refresh_ms = 250;
constexpr long long board_age_refresh_ms = 60 * 1000;

typedef struct {
    bool open;
    ChatSummary *chats;
    ChatState *states;
    size_t count;
    size_t selected;
    // Board rows include headings and gaps, not just chats.
    size_t first_row;
    size_t cursor_row;
    char cursor_id[32];
    bool folded[4];
    enum { BOARD_BROWSE, BOARD_SEARCH, BOARD_RENAME } mode;
    char query[160];
    char name[160];
    bool failed;
    // The chats changed since they were read, and when they last were.
    bool stale;
    long long read_ms;
} Board;

void board_read(Board *board);
// Read-only agent view. Never selects a chat or changes its seen marker.
[[nodiscard]] bool board_query(const JsonDoc *args, const char *chat_id, Buf *out);
void board_focus(Board *board);
// True when the user wants to open the selected chat.
bool board_input(Board *board, const Key *key, const Buf *paste);
void board_draw(Board *board, Screen *screen, const Theme *theme);
int board_wait_ms(const Board *board, const Theme *theme, long long now_ms);
