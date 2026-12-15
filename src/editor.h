// The prompt editor: Vim keys, and nothing else.
//
// Insert mode types text. Esc enters normal mode, which has the usual
// motions (h j k l w b e W B E 0 ^ $ gg G f F t T ; , %), the operators d,
// c, y, gu, gU and g~ with any motion or text object (and doubled, for
// lines), x X s S C D Y r R ~ J p P i a I A o O, counts, undo (u), redo
// (Ctrl-R) and repeat (.). The text objects are iw aw iW aW ip ap, the
// quotes i" a" i' a' i` a`, and the brackets i( a( ib ab i[ a[ i{ a{ iB aB
// i< a<. v, V and Ctrl-V select characters, lines or blocks. Motions and
// text objects move the selection, o swaps its ends, and d x y c s ~ u U J
// r p P I A (and the linewise D X Y C S R) act on it; gv selects the last
// selection again. Enter sends the prompt from any mode; Ctrl-J starts a
// new line.
//
// The text is UTF-8 and the cursor is a byte offset that always sits at
// the start of a character.
#pragma once

#include "keys.h"
#include "util.h"

typedef enum {
    MODE_INSERT,
    MODE_REPLACE,
    MODE_NORMAL,
    MODE_VISUAL,
    MODE_VISUAL_LINE,
    MODE_VISUAL_BLOCK,
} EditorMode;

typedef struct {
    char *text;
    size_t length;
    size_t cursor;
} Snapshot;

constexpr size_t max_undo_steps = 100;
// A change longer than this many keys is not kept for . to repeat.
constexpr size_t max_repeat_keys = 512;

// A key of a change, kept for . to repeat. A paste's text is kept apart.
typedef struct {
    Key key;
    size_t paste_offset;
    size_t paste_length;
} RecordedKey;

typedef struct {
    RecordedKey keys[max_repeat_keys];
    size_t count;
    Buf pastes;
} Recording;

typedef struct {
    Buf text;
    size_t cursor;
    EditorMode mode;
    // Normal mode, part-way through a command: a count, an operator, a key
    // waiting for its character (f F t T r, i and a of a text object) or
    // what follows a g.
    long count;
    char operator_key;
    long operator_count;
    char pending;
    // The last f F t T, for ; and ,
    char last_find;
    uint32_t last_find_codepoint;
    // The unnamed register.
    Buf yank;
    bool yank_linewise;
    bool yank_block;
    // R saves overwritten characters for Backspace, until the next motion.
    Buf overwritten;
    // I, A and c in visual block repeat the first row's insertion on Esc.
    size_t block_rows;
    size_t block_start;
    // Undo and redo stacks, oldest first.
    Snapshot undo[max_undo_steps];
    size_t undo_count;
    Snapshot redo[max_undo_steps];
    size_t redo_count;
    // An insert session saves one undo step, before its first change.
    bool insert_saved;
    // The column j and k try to keep, in characters.
    size_t goal_column;
    bool goal_valid;
    // Visual modes: the selection runs from anchor to the cursor, both
    // included.
    size_t anchor;
    // The last selection, for gv.
    bool has_last_visual;
    EditorMode last_visual_mode;
    size_t last_visual_anchor;
    size_t last_visual_cursor;
    // Counts changes to the text, so a command can tell it made one.
    unsigned long change_tick;
    // The command being typed, from its first key (count included) to its
    // end (Esc, for one that inserts), and the last one that changed the
    // text, for . to repeat.
    Recording typing;
    bool typing_active;
    bool typing_overflow;
    unsigned long typing_tick;
    Recording last_change;
    // . is replaying the last change, or was the command just typed.
    bool replaying;
    bool repeating;
} Editor;

typedef enum {
    EDIT_NONE,
    EDIT_SUBMIT,
} EditorResult;

void editor_init(Editor *editor);
void editor_free(Editor *editor);
// Empties the text and returns to insert mode. Undo history is kept.
void editor_clear(Editor *editor);

// Handles one key. Returns EDIT_SUBMIT when Enter asks to send the text.
[[nodiscard]] EditorResult editor_key(Editor *editor, const Key *key);
// Inserts pasted text at the cursor. Line endings become \n.
void editor_paste(Editor *editor, const char *text, size_t length);

typedef struct {
    size_t first_line, last_line;
    size_t left, right; // Character columns, right exclusive.
} EditorBlock;

EditorBlock editor_block(const Editor *editor);
// For a block this is the enclosing line range. Otherwise, the bytes selected, from start up to end (a selected
// line includes its line break). False in the other modes.
bool editor_selection(const Editor *editor, size_t *start, size_t *end);
// Replaces the bytes from start to end with text, as one undo step, and
// puts the cursor after it (completion).
void editor_replace(Editor *editor, size_t start, size_t end, const char *text, size_t length);
