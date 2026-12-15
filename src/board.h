#pragma once

#include "runner.h"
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
    // The chats changed since they were read, and when they last were.
    bool stale;
    long long read_ms;
} Board;

void board_read(Board *board);
void board_draw(const Board *board, Screen *screen, const Theme *theme);
int board_wait_ms(const Board *board, const Theme *theme, long long now_ms);
