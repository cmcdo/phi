// Lays out what the chat shows: each item becomes a block, and each block
// becomes rows of styled cells wrapped to the screen's width. How it looks
// (glyphs, the user's band, margins, gaps, tool titles, how much tool
// output shows) comes from the theme.
//
// The answer gets light Markdown: headings, lists, quotes, code blocks,
// `code` and **bold**. Tool results show their last lines only; the whole
// output is kept in the chat for the model.
#pragma once

#include "chat.h"
#include "screen.h"
#include "theme.h"

typedef enum {
    BLOCK_USER,
    BLOCK_ANSWER,
    BLOCK_REASONING,
    BLOCK_CALL,
    BLOCK_JOB,
    BLOCK_JOB_OPEN,
    BLOCK_EDIT,
    BLOCK_RESULT,
    BLOCK_TOOL_SUMMARY,
    BLOCK_NOTICE,
    BLOCK_SPINNER,
    BLOCK_ERROR,
    // The line after a turn: "Baked for 12s".
    BLOCK_DONE,
    // A compaction: the summary that replaced the chat before it.
    BLOCK_SUMMARY,
} BlockKind;

typedef enum {
    // Not known yet: the tool is still running, or it is not a call.
    STATUS_NONE,
    STATUS_RUNNING,
    STATUS_OK,
    STATUS_FAILED,
} BlockStatus;

typedef struct {
    BlockKind kind;
    const char *text;
    size_t length;
    // BLOCK_USER and BLOCK_RESULT: how many images came with it.
    int image_count;
    // BLOCK_CALL: how the call went, from its result.
    BlockStatus status;
} Block;

typedef struct {
    int width;
    int count;
    int capacity;
    Cell *cells;
} Rows;

void rows_init(Rows *rows, int width);
void rows_free(Rows *rows);
void rows_clear(Rows *rows, int width);
// Row index of rows: width cells.
Cell *rows_at(const Rows *rows, int index);
// Adds a blank row in style.
[[nodiscard]] bool rows_add(Rows *rows, Style style);
// Writes text into row from column, stopping before the last column.
// Returns the column after it.
int rows_put_text(Rows *rows, int row, int column, const char *text, Style style);

// Half-open range of call item indices, stable across redraws and appends.
typedef struct {
    size_t first;
    size_t end;
    // A standalone title toggles its output instead of opening a summary.
    bool fold_output;
} ToolGroup;

typedef struct {
    // Local overrides: expanded summaries or folded individual outputs.
    const ToolGroup *expanded;
    size_t expanded_count;
    // The UI discovers the whole run before deciding whether to expand it.
    bool group_tools;
    size_t result_end;
    ToolGroup group;
    ToolGroup visible; // Click target owning this title or result.
    size_t reads;
    char read_path[96];
    size_t failures;
    size_t commands;
    bool live;
    char pending[512];
} ToolActivity;

// Empty when the call has no local override.
ToolGroup transcript_expanded(const ToolActivity *activity, size_t index);

// Formats and clears a compact group, including its pending shell call. Empty if none.
void transcript_activity(ToolActivity *activity, char *line, size_t size);

// Turns item index of the chat into a block. Compact calls accumulate in
// activity instead; show them before the next visible block. Returns false if the item
// shows nothing (empty reasoning, hidden thinking or tool output). Text is
// written into scratch, which the block points into.
bool transcript_block(const Chat *chat, size_t index, const Theme *theme, Block *block, Buf *scratch,
                      ToolActivity *activity);

// Shared by wrapping, panel edges, spinner and hover highlighting.
int transcript_margin(const Theme *theme, int width);

// Blank rows between a block of kind before and one of kind after.
int transcript_gap(const Theme *theme, BlockKind before, BlockKind after);

// Appends the block's rows.
[[nodiscard]] bool transcript_layout(const Block *block, const Theme *theme, Rows *rows);

typedef struct {
    int centring;
    int available_rows;
    long long now_ms;
    int collapse;
    int *interval_ms; // Optional output: requested only if the widget fits.
    long long elapsed_ms;
    int glint_row;    // The picture row the glint is on, from 1; 0 for none.
} WelcomeFrame;

// Appends the welcome block: the picture (rows of text) beside the title
// and lines, already expanded. centring, from 0 to 1000, is how far it
// sits from the margin towards the middle of the width.
[[nodiscard]] bool transcript_welcome(const Theme *theme, const char *const *picture, int picture_rows,
                                      const char *title, const char *const *lines, int line_count, WelcomeFrame frame,
                                      Rows *rows);
