#include "editor.h"

#include "screen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr size_t max_text_bytes = 8 * 1024 * 1024;
constexpr size_t max_undo_bytes = 16 * 1024 * 1024;
constexpr long max_count = 10000;

void editor_init(Editor *editor)
{
    memset(editor, 0, sizeof *editor);
    buf_init(&editor->text, max_text_bytes);
    buf_init(&editor->overwritten, 2 * max_text_bytes);
    buf_init(&editor->yank, max_text_bytes);
    buf_init(&editor->typing.pastes, max_text_bytes);
    buf_init(&editor->last_change.pastes, max_text_bytes);
    editor->mode = MODE_INSERT;
}

static void free_snapshots(Snapshot *snapshots, size_t *count)
{
    for (size_t i = 0; i < *count; i++) {
        free(snapshots[i].text);
    }
    *count = 0;
}

void editor_free(Editor *editor)
{
    buf_free(&editor->text);
    buf_free(&editor->overwritten);
    buf_free(&editor->yank);
    buf_free(&editor->typing.pastes);
    buf_free(&editor->last_change.pastes);
    free_snapshots(editor->undo, &editor->undo_count);
    free_snapshots(editor->redo, &editor->redo_count);
}

static void reset_command(Editor *editor)
{
    editor->count = 0;
    editor->operator_key = '\0';
    editor->operator_count = 0;
    editor->pending = '\0';
}

static bool command_idle(const Editor *editor)
{
    return editor->count == 0 && editor->operator_key == '\0' && editor->pending == '\0';
}

// ---- Text ---------------------------------------------------------------

static size_t length_of(const Editor *editor)
{
    return editor->text.length;
}

static uint32_t char_at(const Editor *editor, size_t position)
{
    if (position >= length_of(editor)) {
        return 0;
    }
    uint32_t codepoint = 0;
    utf8_decode(editor->text.data + position, length_of(editor) - position, &codepoint);
    return codepoint;
}

static size_t next_char(const Editor *editor, size_t position)
{
    if (position >= length_of(editor)) {
        return length_of(editor);
    }
    uint32_t codepoint = 0;
    return position + utf8_decode(editor->text.data + position, length_of(editor) - position, &codepoint);
}

static size_t prev_char(const Editor *editor, size_t position)
{
    if (position == 0) {
        return 0;
    }
    position--;
    while (position > 0 && ((unsigned char)editor->text.data[position] & 0xc0) == 0x80) {
        position--;
    }
    return position;
}

static size_t line_start(const Editor *editor, size_t position)
{
    while (position > 0 && editor->text.data[position - 1] != '\n') {
        position--;
    }
    return position;
}

// The position of the line's \n, or the end of the text.
static size_t line_end(const Editor *editor, size_t position)
{
    while (position < length_of(editor) && editor->text.data[position] != '\n') {
        position++;
    }
    return position;
}

// In normal mode the cursor sits on a character, not after the last one.
static void clamp_normal(Editor *editor)
{
    size_t start = line_start(editor, editor->cursor);
    size_t end = line_end(editor, editor->cursor);
    if (editor->cursor >= end && end > start) {
        editor->cursor = prev_char(editor, end);
    }
}

// Characters from the line start to position.
static size_t column_of(const Editor *editor, size_t position)
{
    size_t column = 0;
    size_t at = line_start(editor, position);
    while (at < position) {
        at = next_char(editor, at);
        column++;
    }
    return column;
}

// The position column characters into the line starting at start, or its end.
static size_t at_column(const Editor *editor, size_t start, size_t column)
{
    size_t end = line_end(editor, start);
    size_t at = start;
    for (size_t i = 0; i < column && at < end; i++) {
        at = next_char(editor, at);
    }
    return at;
}

static bool insert_at(Editor *editor, size_t position, const char *text, size_t length)
{
    if (length == 0) {
        return true;
    }
    size_t old_length = length_of(editor);
    if (!buf_append(&editor->text, text, length)) {
        return false;
    }
    char *data = editor->text.data;
    memmove(data + position + length, data + position, old_length - position);
    memcpy(data + position, text, length);
    editor->change_tick++;
    return true;
}

static void delete_range(Editor *editor, size_t start, size_t end)
{
    if (end <= start) {
        return;
    }
    editor->change_tick++;
    char *data = editor->text.data;
    memmove(data + start, data + end, length_of(editor) - end);
    editor->text.length -= end - start;
    data[editor->text.length] = '\0';
}

// ---- Undo ---------------------------------------------------------------

static bool take_snapshot(const Editor *editor, Snapshot *snapshot)
{
    snapshot->text = malloc(length_of(editor) + 1);
    if (snapshot->text == nullptr) {
        return false;
    }
    if (length_of(editor) > 0) {
        memcpy(snapshot->text, editor->text.data, length_of(editor));
    }
    snapshot->length = length_of(editor);
    snapshot->cursor = editor->cursor;
    return true;
}

static void push_snapshot(Snapshot *stack, size_t *count, Snapshot snapshot)
{
    size_t total = snapshot.length;
    for (size_t i = 0; i < *count; i++) {
        total += stack[i].length;
    }
    // Drop the oldest steps to stay within the step and byte limits.
    while (*count > 0 && (*count == max_undo_steps || total > max_undo_bytes)) {
        total -= stack[0].length;
        free(stack[0].text);
        memmove(stack, stack + 1, (*count - 1) * sizeof *stack);
        (*count)--;
    }
    stack[*count] = snapshot;
    (*count)++;
}

// Saves the text before a change. Typing in insert mode saves once per session.
static void save_undo(Editor *editor)
{
    if ((editor->mode == MODE_INSERT || editor->mode == MODE_REPLACE) && editor->insert_saved) {
        return;
    }
    Snapshot snapshot;
    if (!take_snapshot(editor, &snapshot)) {
        // Without memory the change still happens; it just cannot be undone.
        return;
    }
    push_snapshot(editor->undo, &editor->undo_count, snapshot);
    free_snapshots(editor->redo, &editor->redo_count);
    if (editor->mode == MODE_INSERT || editor->mode == MODE_REPLACE) {
        editor->insert_saved = true;
    }
}

static void restore(Editor *editor, Snapshot *from, size_t *from_count, Snapshot *to, size_t *to_count)
{
    if (*from_count == 0) {
        return;
    }
    Snapshot current;
    if (!take_snapshot(editor, &current)) {
        return;
    }
    Snapshot target = from[*from_count - 1];
    (*from_count)--;
    buf_clear(&editor->text);
    if (!buf_append(&editor->text, target.text, target.length)) {
        // Cannot happen: the text was this size before.
        free(current.text);
        free(target.text);
        return;
    }
    editor->cursor = target.cursor;
    if (editor->cursor > length_of(editor)) {
        editor->cursor = length_of(editor);
    }
    free(target.text);
    push_snapshot(to, to_count, current);
    clamp_normal(editor);
}

// ---- Modes --------------------------------------------------------------

static void enter_insert(Editor *editor, bool change_saved)
{
    editor->mode = MODE_INSERT;
    editor->insert_saved = change_saved;
    editor->goal_valid = false;
}

static void enter_normal(Editor *editor)
{
    editor->mode = MODE_NORMAL;
    reset_command(editor);
    // Like Vim, leaving insert mode steps back onto the last typed character.
    if (editor->cursor > line_start(editor, editor->cursor)) {
        editor->cursor = prev_char(editor, editor->cursor);
    }
    clamp_normal(editor);
}

static bool in_visual(const Editor *editor)
{
    return editor->mode == MODE_VISUAL || editor->mode == MODE_VISUAL_LINE || editor->mode == MODE_VISUAL_BLOCK;
}

static void enter_visual(Editor *editor, EditorMode mode)
{
    editor->mode = mode;
    editor->anchor = editor->cursor;
    reset_command(editor);
}

// Back to normal mode, keeping the selection for gv.
static void leave_visual(Editor *editor)
{
    editor->has_last_visual = true;
    editor->last_visual_mode = editor->mode;
    editor->last_visual_anchor = editor->anchor;
    editor->last_visual_cursor = editor->cursor;
    editor->mode = MODE_NORMAL;
    reset_command(editor);
    clamp_normal(editor);
}

// The selection's ends, the earlier first.
static void selection_ends(const Editor *editor, size_t *low, size_t *high)
{
    *low = editor->anchor;
    *high = editor->cursor;
    if (*high < *low) {
        *low = editor->cursor;
        *high = editor->anchor;
    }
}

bool editor_selection(const Editor *editor, size_t *start, size_t *end)
{
    if (!in_visual(editor)) {
        return false;
    }
    size_t low = 0;
    size_t high = 0;
    selection_ends(editor, &low, &high);
    if (editor->mode == MODE_VISUAL_LINE || editor->mode == MODE_VISUAL_BLOCK) {
        *start = line_start(editor, low);
        *end = line_end(editor, high);
        if (*end < length_of(editor)) {
            (*end)++;
        }
        return true;
    }
    *start = low;
    // On an empty line the character selected is its line break.
    *end = next_char(editor, high);
    return true;
}

// The nearest character boundary at or before position, within the text.
static size_t char_boundary(const Editor *editor, size_t position)
{
    size_t length = length_of(editor);
    if (position > length) {
        position = length;
    }
    while (position > 0 && position < length && ((unsigned char)editor->text.data[position] & 0xc0) == 0x80) {
        position--;
    }
    return position;
}

// gv: the last selection again, as near as the text now allows.
static void reselect(Editor *editor)
{
    if (!editor->has_last_visual) {
        return;
    }
    editor->cursor = char_boundary(editor, editor->last_visual_anchor);
    clamp_normal(editor);
    enter_visual(editor, editor->last_visual_mode);
    editor->cursor = char_boundary(editor, editor->last_visual_cursor);
    clamp_normal(editor);
}

void editor_clear(Editor *editor)
{
    buf_clear(&editor->text);
    editor->cursor = 0;
    editor->block_rows = 0;
    enter_insert(editor, false);
    reset_command(editor);
    editor->typing_active = false;
}

// ---- Repeating (.) --------------------------------------------------------

// A command starts in normal mode with nothing typed of it yet.
static void begin_typing(Editor *editor)
{
    editor->typing.count = 0;
    buf_clear(&editor->typing.pastes);
    editor->typing_active = true;
    editor->typing_overflow = false;
    editor->typing_tick = editor->change_tick;
    editor->repeating = false;
}

static void record(Editor *editor, const Key *key, const char *paste, size_t paste_length)
{
    if (!editor->typing_active || editor->replaying) {
        return;
    }
    Recording *typing = &editor->typing;
    if (typing->count == max_repeat_keys) {
        editor->typing_overflow = true;
        return;
    }
    RecordedKey *recorded = &typing->keys[typing->count];
    recorded->key = *key;
    recorded->paste_offset = typing->pastes.length;
    recorded->paste_length = paste_length;
    if (paste_length > 0 && !buf_append(&typing->pastes, paste, paste_length)) {
        editor->typing_overflow = true;
        return;
    }
    typing->count++;
}

// After each key: a command that has ended, and changed the text, becomes
// the one . repeats. Changes made in visual mode are not repeated.
static void end_typing(Editor *editor)
{
    if (!editor->typing_active || editor->replaying) {
        return;
    }
    if (in_visual(editor)) {
        editor->typing_active = false;
        return;
    }
    if ((editor->mode == MODE_INSERT || editor->mode == MODE_REPLACE) || !command_idle(editor)) {
        return;
    }
    editor->typing_active = false;
    bool keep = !editor->repeating && !editor->typing_overflow && editor->change_tick != editor->typing_tick;
    editor->repeating = false;
    if (!keep) {
        return;
    }
    const Recording *typing = &editor->typing;
    Recording *last = &editor->last_change;
    last->count = 0;
    buf_clear(&last->pastes);
    if (typing->pastes.length > 0 && !buf_append(&last->pastes, typing->pastes.data, typing->pastes.length)) {
        // Too big to keep: . does nothing until the next change.
        return;
    }
    memcpy(last->keys, typing->keys, typing->count * sizeof typing->keys[0]);
    last->count = typing->count;
}

// Record the replaced characters, then move the suffix only once even for
// a large paste. Each stack entry ends with its byte length (zero at EOL).
static void overwrite(Editor *editor, const char *text, size_t length)
{
    Buf *stack = &editor->overwritten;
    size_t saved = stack->length;
    size_t start = editor->cursor;
    size_t end = start;
    for (size_t i = 0; i < length;) {
        size_t at = end;
        if (text[i] != '\n' && char_at(editor, at) != '\n') {
            end = next_char(editor, at);
        }
        char n = (char)(end - at);
        if ((n && !buf_append(stack, editor->text.data + at, (size_t)n)) || !buf_append(stack, &n, 1)) {
            stack->length = saved;
            return;
        }
        uint32_t cp;
        i += utf8_decode(text + i, length - i, &cp);
    }
    size_t old = end - start;
    if (length > old && !insert_at(editor, end, text + old, length - old)) {
        stack->length = saved;
        return;
    }
    if (length < old) {
        delete_range(editor, start + length, end);
    }
    memcpy(editor->text.data + start, text, length);
    editor->cursor += length;
    editor->change_tick++;
}

static void insert_text(Editor *editor, const char *text, size_t length)
{
    if (!length) {
        return;
    }
    save_undo(editor);
    if (editor->mode == MODE_REPLACE) {
        overwrite(editor, text, length);
    } else if (insert_at(editor, editor->cursor, text, length)) {
        editor->cursor += length;
    }
}

void editor_replace(Editor *editor, size_t start, size_t end, const char *text, size_t length)
{
    if (start > end || end > length_of(editor)) {
        return;
    }
    editor->block_rows = 0;
    buf_clear(&editor->overwritten);
    save_undo(editor);
    delete_range(editor, start, end);
    editor->cursor = start;
    if (insert_at(editor, start, text, length)) {
        editor->cursor = start + length;
    }
}

void editor_paste(Editor *editor, const char *text, size_t length)
{
    if (!editor->replaying) {
        if (editor->mode == MODE_NORMAL && command_idle(editor)) {
            begin_typing(editor);
        }
        Key key = {.kind = KEY_PASTE};
        record(editor, &key, text, length);
    }
    if (in_visual(editor)) {
        leave_visual(editor);
    }
    if (editor->mode == MODE_NORMAL) {
        reset_command(editor);
        enter_insert(editor, false);
    }
    // Copy with \r\n and \r turned into \n, then insert in one piece.
    char *clean = malloc(length + 1);
    if (clean == nullptr) {
        return;
    }
    size_t clean_length = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '\r') {
            clean[clean_length] = '\n';
            clean_length++;
            if (i + 1 < length && text[i + 1] == '\n') {
                i++;
            }
            continue;
        }
        clean[clean_length] = text[i];
        clean_length++;
    }
    insert_text(editor, clean, clean_length);
    free(clean);
}

static void insert_codepoint(Editor *editor, uint32_t codepoint)
{
    char bytes[4];
    size_t length = utf8_encode(codepoint, bytes);
    insert_text(editor, bytes, length);
}

// ---- Motions ------------------------------------------------------------

typedef enum {
    CLASS_SPACE,
    CLASS_WORD,
    CLASS_PUNCTUATION,
} CharClass;

static CharClass class_of(uint32_t codepoint, bool big)
{
    if (codepoint == ' ' || codepoint == '\t' || codepoint == '\n' || codepoint == 0) {
        return CLASS_SPACE;
    }
    if (big) {
        return CLASS_WORD;
    }
    bool word = codepoint >= 0x80 || codepoint == '_' || (codepoint >= '0' && codepoint <= '9') ||
                (codepoint >= 'a' && codepoint <= 'z') || (codepoint >= 'A' && codepoint <= 'Z');
    if (word) {
        return CLASS_WORD;
    }
    return CLASS_PUNCTUATION;
}

static size_t word_forward(const Editor *editor, size_t position, bool big)
{
    size_t length = length_of(editor);
    if (position >= length) {
        return length;
    }
    CharClass start_class = class_of(char_at(editor, position), big);
    // Past the rest of this word, then past the spaces after it.
    if (start_class != CLASS_SPACE) {
        while (position < length && class_of(char_at(editor, position), big) == start_class) {
            position = next_char(editor, position);
        }
    }
    while (position < length && class_of(char_at(editor, position), big) == CLASS_SPACE) {
        position = next_char(editor, position);
    }
    return position;
}

static size_t word_backward(const Editor *editor, size_t position, bool big)
{
    while (position > 0) {
        size_t before = prev_char(editor, position);
        if (class_of(char_at(editor, before), big) != CLASS_SPACE) {
            break;
        }
        position = before;
    }
    if (position == 0) {
        return 0;
    }
    position = prev_char(editor, position);
    CharClass word_class = class_of(char_at(editor, position), big);
    while (position > 0) {
        size_t before = prev_char(editor, position);
        if (class_of(char_at(editor, before), big) != word_class) {
            break;
        }
        position = before;
    }
    return position;
}

// The last character of the word ending after position.
static size_t word_end(const Editor *editor, size_t position, bool big)
{
    size_t length = length_of(editor);
    position = next_char(editor, position);
    while (position < length && class_of(char_at(editor, position), big) == CLASS_SPACE) {
        position = next_char(editor, position);
    }
    if (position >= length) {
        return prev_char(editor, length);
    }
    CharClass word_class = class_of(char_at(editor, position), big);
    while (true) {
        size_t after = next_char(editor, position);
        if (after >= length || class_of(char_at(editor, after), big) != word_class) {
            return position;
        }
        position = after;
    }
}

static size_t first_non_blank(const Editor *editor, size_t position)
{
    size_t at = line_start(editor, position);
    size_t end = line_end(editor, position);
    while (at < end && (editor->text.data[at] == ' ' || editor->text.data[at] == '\t')) {
        at++;
    }
    return at;
}

// f F t T within the line. Returns false if the character is not there.
// A repeated t or T (; and ,) looks past a target right beside the cursor,
// or it would never move.
static bool find_in_line(const Editor *editor, char kind, uint32_t codepoint, bool repeating, size_t from,
                         size_t *out)
{
    size_t start = line_start(editor, from);
    size_t end = line_end(editor, from);
    bool forward = kind == 'f' || kind == 't';
    size_t at = from;
    if (forward) {
        // t stops before the character, so a repeated t must look past it.
        at = next_char(editor, at);
        if (kind == 't' && repeating && at < end && char_at(editor, at) == codepoint) {
            at = next_char(editor, at);
        }
        while (at < end && char_at(editor, at) != codepoint) {
            at = next_char(editor, at);
        }
        if (at >= end) {
            return false;
        }
        if (kind == 't') {
            at = prev_char(editor, at);
        }
        *out = at;
        return true;
    }
    if (at == start) {
        return false;
    }
    at = prev_char(editor, at);
    if (kind == 'T' && repeating && at > start && char_at(editor, at) == codepoint) {
        at = prev_char(editor, at);
    }
    while (at > start && char_at(editor, at) != codepoint) {
        at = prev_char(editor, at);
    }
    if (char_at(editor, at) != codepoint) {
        return false;
    }
    if (kind == 'T') {
        at = next_char(editor, at);
    }
    *out = at;
    return true;
}

// Brackets are found by comparing bytes: they are ASCII, and no byte of a
// longer UTF-8 character is.

// The open bracket before position (not at it) that nothing closes before.
static bool unmatched_open_before(const Editor *editor, size_t position, char open, char close, size_t *out)
{
    long depth = 0;
    size_t at = position;
    while (at > 0) {
        at--;
        char character = editor->text.data[at];
        if (character == close) {
            depth++;
        } else if (character == open) {
            if (depth == 0) {
                *out = at;
                return true;
            }
            depth--;
        }
    }
    return false;
}

static bool matching_close_after(const Editor *editor, size_t open_at, char open, char close, size_t *out)
{
    long depth = 0;
    for (size_t at = open_at + 1; at < length_of(editor); at++) {
        char character = editor->text.data[at];
        if (character == open) {
            depth++;
        } else if (character == close) {
            if (depth == 0) {
                *out = at;
                return true;
            }
            depth--;
        }
    }
    return false;
}

static const char bracket_pairs[] = "()[]{}";

// %: from the first bracket at or after the cursor on its line, to its match.
static bool match_bracket(const Editor *editor, size_t *out)
{
    size_t end = line_end(editor, editor->cursor);
    for (size_t at = editor->cursor; at < end; at++) {
        char character = editor->text.data[at];
        const char *pair = nullptr;
        if (character != '\0') {
            pair = strchr(bracket_pairs, character);
        }
        if (pair == nullptr) {
            continue;
        }
        size_t index = (size_t)(pair - bracket_pairs);
        if (index % 2 == 0) {
            return matching_close_after(editor, at, character, bracket_pairs[index + 1], out);
        }
        return unmatched_open_before(editor, at, bracket_pairs[index - 1], character, out);
    }
    return false;
}

typedef struct {
    size_t target;
    // The character at target is part of the range (e, $, f, t).
    bool inclusive;
    // Whole lines (j, k, gg, G).
    bool linewise;
    bool valid;
} Motion;

static Motion motion_to(size_t target, bool inclusive, bool linewise)
{
    Motion motion = {target, inclusive, linewise, true};
    return motion;
}

typedef struct {
    // An operator is waiting for the motion.
    bool operating;
    // ; or , is repeating the last f F t T.
    bool repeating;
} MotionContext;

// The motion for key, repeated count times. For f F t T the character
// comes in codepoint.
static Motion motion_for(Editor *editor, char key, uint32_t codepoint, long count, MotionContext context)
{
    bool operating = context.operating;
    size_t position = editor->cursor;
    size_t start = line_start(editor, position);
    size_t end = line_end(editor, position);
    Motion none = {position, false, false, false};
    switch (key) {
    case 'h':
        for (long i = 0; i < count && position > start; i++) {
            position = prev_char(editor, position);
        }
        return motion_to(position, false, false);
    case 'l':
        for (long i = 0; i < count && position < end; i++) {
            size_t after = next_char(editor, position);
            // Without an operator the cursor stays on the last character.
            if (!operating && after >= end) {
                break;
            }
            position = after;
        }
        return motion_to(position, false, false);
    case 'j':
    case 'k': {
        if (!editor->goal_valid) {
            editor->goal_column = column_of(editor, position);
            editor->goal_valid = true;
        }
        size_t line = start;
        for (long i = 0; i < count; i++) {
            if (key == 'j') {
                size_t this_end = line_end(editor, line);
                if (this_end >= length_of(editor)) {
                    break;
                }
                line = this_end + 1;
            } else {
                if (line == 0) {
                    break;
                }
                line = line_start(editor, line - 1);
            }
        }
        if (line == start && operating) {
            return none;
        }
        return motion_to(at_column(editor, line, editor->goal_column), false, true);
    }
    case 'w':
    case 'W': {
        bool big = key == 'W';
        for (long i = 0; i < count; i++) {
            size_t next = word_forward(editor, position, big);
            // An operator's last word stops at the end of its line.
            if (operating && i == count - 1) {
                size_t this_end = line_end(editor, position);
                if (next > this_end && this_end > position) {
                    next = this_end;
                }
            }
            position = next;
        }
        return motion_to(position, false, false);
    }
    case 'b':
    case 'B':
        for (long i = 0; i < count; i++) {
            position = word_backward(editor, position, key == 'B');
        }
        return motion_to(position, false, false);
    case 'e':
    case 'E':
        if (length_of(editor) == 0) {
            return none;
        }
        for (long i = 0; i < count; i++) {
            position = word_end(editor, position, key == 'E');
        }
        return motion_to(position, true, false);
    case '0':
        return motion_to(start, false, false);
    case '^':
        return motion_to(first_non_blank(editor, position), false, false);
    case '$': {
        size_t line = position;
        for (long i = 1; i < count; i++) {
            size_t this_end = line_end(editor, line);
            if (this_end >= length_of(editor)) {
                break;
            }
            line = this_end + 1;
        }
        size_t target = line_end(editor, line);
        if (target > line_start(editor, line)) {
            target = prev_char(editor, target);
            return motion_to(target, true, false);
        }
        return motion_to(target, false, false);
    }
    case '%': {
        size_t target = 0;
        if (!match_bracket(editor, &target)) {
            return none;
        }
        return motion_to(target, true, false);
    }
    case 'g':
        return motion_to(0, false, true);
    case 'G':
        return motion_to(line_start(editor, length_of(editor)), false, true);
    case 'f':
    case 'F':
    case 't':
    case 'T': {
        size_t at = position;
        for (long i = 0; i < count; i++) {
            if (!find_in_line(editor, key, codepoint, context.repeating || i > 0, at, &at)) {
                return none;
            }
        }
        editor->last_find = key;
        editor->last_find_codepoint = codepoint;
        return motion_to(at, key == 'f' || key == 't', false);
    }
    default:
        return none;
    }
}

static Motion find_motion(Editor *editor, char key, uint32_t codepoint, long count, bool operating)
{
    MotionContext context = {operating, false};
    return motion_for(editor, key, codepoint, count, context);
}

// ; and , repeat the last f F t T, the comma in the other direction.
static Motion repeat_find(Editor *editor, bool reverse, long count, bool operating)
{
    char kind = editor->last_find;
    if (kind == '\0') {
        Motion none = {editor->cursor, false, false, false};
        return none;
    }
    if (reverse) {
        if (kind == 'f') {
            kind = 'F';
        } else if (kind == 'F') {
            kind = 'f';
        } else if (kind == 't') {
            kind = 'T';
        } else {
            kind = 't';
        }
    }
    char saved = editor->last_find;
    MotionContext context = {operating, true};
    Motion motion = motion_for(editor, kind, editor->last_find_codepoint, count, context);
    // Repeating does not change which way ; goes.
    editor->last_find = saved;
    return motion;
}

// ---- Text objects -------------------------------------------------------

typedef struct {
    size_t start;
    // Past the last byte; for whole lines, the end of the last line.
    size_t end;
    bool linewise;
} TextRange;

static bool is_blank(uint32_t codepoint)
{
    return codepoint == ' ' || codepoint == '\t';
}

// The run of characters of one class (word, punctuation, spaces) around
// position, within its line: where it ends, and where it starts.
static size_t run_end(const Editor *editor, size_t position, bool big)
{
    size_t end = line_end(editor, position);
    if (position >= end) {
        return position;
    }
    CharClass run = class_of(char_at(editor, position), big);
    while (position < end && class_of(char_at(editor, position), big) == run) {
        position = next_char(editor, position);
    }
    return position;
}

static size_t run_start(const Editor *editor, size_t position, bool big)
{
    size_t start = line_start(editor, position);
    if (position >= line_end(editor, position)) {
        return position;
    }
    CharClass run = class_of(char_at(editor, position), big);
    while (position > start) {
        size_t before = prev_char(editor, position);
        if (class_of(char_at(editor, before), big) != run) {
            break;
        }
        position = before;
    }
    return position;
}

// iw: the word (or the spaces) under the cursor. aw: with the spaces after
// it, or, if there are none, those before.
static bool word_object(const Editor *editor, bool around, bool big, long count, TextRange *out)
{
    size_t position = editor->cursor;
    size_t begin = line_start(editor, position);
    size_t finish = line_end(editor, position);
    if (position >= finish) {
        return false;
    }
    size_t start = run_start(editor, position, big);
    size_t end = run_end(editor, position, big);
    bool on_space = class_of(char_at(editor, position), big) == CLASS_SPACE;
    if (around) {
        if (on_space) {
            end = run_end(editor, end, big);
        } else if (end < finish && is_blank(char_at(editor, end))) {
            end = run_end(editor, end, big);
        } else if (start > begin && is_blank(char_at(editor, prev_char(editor, start)))) {
            start = run_start(editor, prev_char(editor, start), big);
        }
    }
    for (long i = 1; i < count && end < finish; i++) {
        end = run_end(editor, end, big);
        if (around && end < finish && is_blank(char_at(editor, end))) {
            end = run_end(editor, end, big);
        }
    }
    *out = (TextRange){start, end, false};
    return true;
}

// i" a" and the like: quotes pair up from the start of the line, and a
// backslash keeps a quote from counting. The pair around the cursor, or
// else the first one after it.
static bool quote_object(const Editor *editor, bool around, char quote, TextRange *out)
{
    const char *data = editor->text.data;
    size_t begin = line_start(editor, editor->cursor);
    size_t finish = line_end(editor, editor->cursor);
    size_t open = 0;
    bool have_open = false;
    for (size_t at = begin; at < finish; at++) {
        bool escaped = at > begin && data[at - 1] == '\\';
        if (data[at] != quote || escaped) {
            continue;
        }
        if (!have_open) {
            open = at;
            have_open = true;
            continue;
        }
        have_open = false;
        size_t close = at;
        if (editor->cursor > close) {
            continue;
        }
        if (!around) {
            *out = (TextRange){open + 1, close, false};
            return true;
        }
        size_t start = open;
        size_t end = close + 1;
        if (end < finish && is_blank((unsigned char)data[end])) {
            while (end < finish && is_blank((unsigned char)data[end])) {
                end++;
            }
        } else {
            while (start > begin && is_blank((unsigned char)data[start - 1])) {
                start--;
            }
        }
        *out = (TextRange){start, end, false};
        return true;
    }
    return false;
}

static bool only_blanks(const Editor *editor, size_t start, size_t end)
{
    for (size_t at = start; at < end; at++) {
        if (!is_blank((unsigned char)editor->text.data[at])) {
            return false;
        }
    }
    return true;
}

// i( a( and the like: the count-th pair of brackets around the cursor. A
// block whose brackets sit on lines of their own keeps those lines.
static bool bracket_object(const Editor *editor, bool around, char open, char close, long count, TextRange *out)
{
    size_t position = editor->cursor;
    size_t open_at = 0;
    bool found = false;
    if (position < length_of(editor) && editor->text.data[position] == open) {
        open_at = position;
        found = true;
    } else {
        found = unmatched_open_before(editor, position, open, close, &open_at);
    }
    for (long i = 1; found && i < count; i++) {
        found = unmatched_open_before(editor, open_at, open, close, &open_at);
    }
    size_t close_at = 0;
    if (!found || !matching_close_after(editor, open_at, open, close, &close_at)) {
        return false;
    }
    if (around) {
        *out = (TextRange){open_at, close_at + 1, false};
        return true;
    }
    size_t start = open_at + 1;
    size_t end = close_at;
    if (start < end && editor->text.data[start] == '\n') {
        start++;
        size_t close_line = line_start(editor, close_at);
        if (close_line >= start && only_blanks(editor, close_line, close_at)) {
            end = close_line;
        }
    }
    *out = (TextRange){start, end, false};
    return true;
}

static bool line_is_blank(const Editor *editor, size_t line)
{
    return only_blanks(editor, line, line_end(editor, line));
}

// The lines around line that are, like it, blank or not: the first line's
// start and the last line's start.
static void line_group(const Editor *editor, size_t line, size_t *first, size_t *last)
{
    bool blank = line_is_blank(editor, line);
    *first = line;
    while (*first > 0) {
        size_t above = line_start(editor, *first - 1);
        if (line_is_blank(editor, above) != blank) {
            break;
        }
        *first = above;
    }
    *last = line;
    while (true) {
        size_t end = line_end(editor, *last);
        if (end >= length_of(editor) || line_is_blank(editor, end + 1) != blank) {
            break;
        }
        *last = end + 1;
    }
}

// ip: the paragraph (or the blank lines) the cursor is in. ap: with the
// blank lines after it, or, at the end of the text, those before it.
static bool paragraph_object(const Editor *editor, bool around, long count, TextRange *out)
{
    size_t first = 0;
    size_t last = 0;
    line_group(editor, line_start(editor, editor->cursor), &first, &last);
    long groups = count;
    if (around) {
        groups = count * 2;
    }
    long added = 0;
    for (long i = 1; i < groups; i++) {
        size_t end = line_end(editor, last);
        if (end >= length_of(editor)) {
            break;
        }
        size_t next_first = 0;
        line_group(editor, end + 1, &next_first, &last);
        added++;
    }
    if (around && added < groups - 1 && first > 0 && !line_is_blank(editor, first)) {
        size_t before_first = 0;
        size_t before_last = 0;
        line_group(editor, line_start(editor, first - 1), &before_first, &before_last);
        first = before_first;
    }
    *out = (TextRange){first, line_end(editor, last), true};
    return true;
}

static bool text_object(const Editor *editor, char kind, uint32_t object, long count, TextRange *out)
{
    bool around = kind == 'a';
    switch (object) {
    case 'w':
        return word_object(editor, around, false, count, out);
    case 'W':
        return word_object(editor, around, true, count, out);
    case 'p':
        return paragraph_object(editor, around, count, out);
    case '"':
    case '\'':
    case '`':
        return quote_object(editor, around, (char)object, out);
    case '(':
    case ')':
    case 'b':
        return bracket_object(editor, around, '(', ')', count, out);
    case '[':
    case ']':
        return bracket_object(editor, around, '[', ']', count, out);
    case '{':
    case '}':
    case 'B':
        return bracket_object(editor, around, '{', '}', count, out);
    case '<':
    case '>':
        return bracket_object(editor, around, '<', '>', count, out);
    default:
        return false;
    }
}

// ---- Operators ----------------------------------------------------------

static void yank_range(Editor *editor, size_t start, size_t end, bool linewise)
{
    buf_clear(&editor->yank);
    if (!buf_append(&editor->yank, editor->text.data + start, end - start)) {
        // Too big to keep; the register stays empty.
        buf_clear(&editor->yank);
    }
    editor->yank_block = false;
    editor->yank_linewise = linewise;
    if (linewise && (editor->yank.length == 0 || editor->yank.data[editor->yank.length - 1] != '\n')) {
        if (!buf_append(&editor->yank, "\n", 1)) {
            buf_clear(&editor->yank);
        }
    }
}

// gu gU g~ (and u U ~ in visual mode): ASCII letters only.
static void case_range(char *data, char operator_key, size_t start, size_t end)
{
    for (size_t at = start; at < end; at++) {
        char character = data[at];
        bool lower = character >= 'a' && character <= 'z';
        bool upper = character >= 'A' && character <= 'Z';
        if (lower && operator_key != 'u') {
            data[at] = (char)(character - 'a' + 'A');
        } else if (upper && operator_key != 'U') {
            data[at] = (char)(character - 'A' + 'a');
        }
    }
}

static void change_case(Editor *editor, char operator_key, size_t start, size_t end)
{
    case_range(editor->text.data, operator_key, start, end);
    editor->change_tick++;
}

// Applies operator_key (d c y u U ~) to the bytes from start to end. For
// whole lines, start is the first line's start and end the last line's
// end.
static void operate(Editor *editor, char operator_key, size_t start, size_t end, bool linewise)
{
    // From here, so that undo comes back to the start of the change.
    editor->cursor = start;
    if (operator_key == 'u' || operator_key == 'U' || operator_key == '~') {
        save_undo(editor);
        change_case(editor, operator_key, start, end);
        editor->cursor = start;
        clamp_normal(editor);
        return;
    }
    if (linewise) {
        if (end < length_of(editor)) {
            // Include the line break after the last line.
            end++;
        } else if (start > 0 && operator_key == 'd') {
            // The last line has no break after it: take the one before.
            start--;
        }
    }
    if (operator_key == 'y') {
        yank_range(editor, start, end, linewise);
        editor->cursor = start;
        if (linewise) {
            editor->cursor = line_start(editor, editor->cursor);
        }
        clamp_normal(editor);
        return;
    }
    save_undo(editor);
    yank_range(editor, start, end, linewise);
    if (operator_key == 'c' && linewise) {
        // cc keeps an empty line to type on: leave the final line break.
        if (end > start && editor->text.data[end - 1] == '\n') {
            end--;
        }
    }
    delete_range(editor, start, end);
    editor->cursor = start;
    if (operator_key == 'c') {
        enter_insert(editor, true);
        return;
    }
    if (linewise) {
        if (editor->cursor >= length_of(editor) && editor->cursor > 0) {
            editor->cursor = line_start(editor, editor->cursor - 1);
        }
        editor->cursor = first_non_blank(editor, editor->cursor);
    }
    clamp_normal(editor);
}

// Applies operator_key to the range from the cursor to the motion's target.
static void apply_operator(Editor *editor, char operator_key, Motion motion)
{
    size_t start = editor->cursor;
    size_t end = motion.target;
    if (end < start) {
        start = motion.target;
        end = editor->cursor;
    }
    if (motion.linewise) {
        start = line_start(editor, start);
        end = line_end(editor, end);
    } else if (motion.inclusive) {
        end = next_char(editor, end);
    }
    operate(editor, operator_key, start, end, motion.linewise);
}

EditorBlock editor_block(const Editor *editor)
{
    size_t low, high;
    selection_ends(editor, &low, &high);
    size_t a = column_of(editor, low);
    size_t b = column_of(editor, high);
    if (a > b) {
        size_t swap = a;
        a = b;
        b = swap;
    }
    return (EditorBlock){line_start(editor, low), line_start(editor, high), a, b + 1};
}

// Build the edited rows separately: a tall block should not move the entire
// tail of the prompt once per line, or leave a half-applied edit on overflow.
static void block_edit(Editor *editor, EditorBlock block, char op, uint32_t cp, long count)
{
    bool copying = strchr("dxysc", op) != nullptr;
    bool inserting = strchr("IAcs", op) != nullptr;
    bool putting = op == 'p' || op == 'P';
    bool repeat = op == 'i';
    bool visual = in_visual(editor);
    if (putting && !editor->yank.length) {
        return;
    }
    Buf result, yank;
    buf_init(&result, max_text_bytes);
    buf_init(&yank, max_text_bytes);
    const char *text = editor->text.data;
    if (text == nullptr) {
        text = "";
    }
    size_t row = block.first_line;
    size_t cursor = editor->cursor;
    size_t source = 0;
    size_t rows = 0;
    bool ok = buf_append(&result, text, row);
    while (ok) {
        size_t end = line_end(editor, row);
        size_t left = at_column(editor, row, block.left);
        size_t right = at_column(editor, row, block.right);
        if (op == 'A') {
            left = right;
        } else if (op == 'I' || op == 'y') {
            right = left;
        }
        if (copying) {
            size_t stop = at_column(editor, row, block.right);
            if (rows > 0) {
                ok = buf_append(&yank, "\n", 1);
            }
            ok = ok && buf_append(&yank, text + left, stop - left);
        }
        ok = ok && buf_append(&result, text + row, left - row);
        if (putting || repeat || op == 'A') {
            size_t target = block.left;
            if (op == 'A') {
                target = block.right;
            }
            for (size_t col = column_of(editor, left); ok && col < target; col++) {
                ok = buf_append(&result, " ", 1);
            }
        }
        if (!rows && !repeat) {
            cursor = result.length;
        }
        if (putting) {
            size_t stop = buf_line_end(&editor->yank, source);
            for (long i = 0; ok && i < count; i++) {
                ok = buf_append(&result, editor->yank.data + source, stop - source);
            }
            if (stop < editor->yank.length) {
                source = stop + 1;
            } else if (!visual) {
                block.last_line = row;
            }
        } else if (repeat) {
            ok = ok && buf_append(&result, text + editor->block_start, cursor - editor->block_start);
        } else if (op == 'r') {
            char bytes[4];
            size_t n = utf8_encode(cp, bytes);
            for (size_t at = left; ok && at < right; at = next_char(editor, at)) {
                ok = buf_append(&result, bytes, n);
            }
        } else if (op == 'u' || op == 'U' || op == '~') {
            size_t start = result.length;
            ok = ok && buf_append(&result, text + left, right - left);
            if (ok) {
                case_range(result.data, op, start, result.length);
            }
        }
        rows++;
        if (row == block.last_line || (repeat && rows == editor->block_rows)) {
            ok = ok && buf_append(&result, text + right, length_of(editor) - right);
            break;
        }
        ok = ok && buf_append(&result, text + right, end - right) && buf_append(&result, "\n", 1);
        row = end;
        if (end < length_of(editor)) {
            row++;
        } else if (repeat) {
            ok = false;
        }
    }
    if (ok) {
        if (visual) {
            leave_visual(editor);
        }
        if (copying) {
            buf_free(&editor->yank);
            editor->yank = yank;
            editor->yank_linewise = false;
            editor->yank_block = true;
        }
        if (op != 'y') {
            save_undo(editor);
            buf_free(&editor->text);
            editor->text = result;
            editor->change_tick++;
        } else {
            buf_free(&result);
        }
        editor->cursor = cursor;
        if (inserting) {
            enter_insert(editor, true);
            editor->block_start = cursor;
            editor->block_rows = rows - 1;
        } else if (!repeat) {
            clamp_normal(editor);
        }
    } else {
        buf_free(&result);
        buf_free(&yank);
    }
}

static void finish_block(Editor *editor)
{
    if (editor->block_rows && editor->cursor > editor->block_start &&
        line_start(editor, editor->cursor) <= editor->block_start) {
        size_t next = line_end(editor, editor->cursor) + 1;
        size_t col = column_of(editor, editor->block_start);
        if (next <= length_of(editor)) {
            block_edit(editor, (EditorBlock){next, SIZE_MAX, col, col}, 'i', 0, 1);
        }
    }
    editor->block_rows = 0;
}

static void put(Editor *editor, bool before, long count)
{
    if (editor->yank.length == 0) {
        return;
    }
    if (editor->yank_block) {
        size_t col = column_of(editor, editor->cursor);
        if (!before && editor->cursor < line_end(editor, editor->cursor)) {
            col++;
        }
        size_t row = line_start(editor, editor->cursor);
        block_edit(editor, (EditorBlock){row, SIZE_MAX, col, col}, 'p', 0, count);
        return;
    }
    save_undo(editor);
    for (long i = 0; i < count; i++) {
        size_t at = editor->cursor;
        if (editor->yank_linewise) {
            if (before) {
                at = line_start(editor, editor->cursor);
            } else {
                at = line_end(editor, editor->cursor);
                if (at < length_of(editor)) {
                    at++;
                } else if (!insert_at(editor, at, "\n", 1)) {
                    return;
                } else {
                    at++;
                }
            }
            size_t length = editor->yank.length;
            // A put at the very end needs no trailing break.
            if (at >= length_of(editor) && editor->yank.data[length - 1] == '\n') {
                length--;
            }
            if (!insert_at(editor, at, editor->yank.data, length)) {
                return;
            }
            editor->cursor = at;
        } else {
            if (!before && at < line_end(editor, at)) {
                at = next_char(editor, at);
            }
            if (!insert_at(editor, at, editor->yank.data, editor->yank.length)) {
                return;
            }
            editor->cursor = prev_char(editor, at + editor->yank.length);
        }
    }
    clamp_normal(editor);
}

// ---- Normal-mode commands -----------------------------------------------

static void replace_chars(Editor *editor, uint32_t codepoint, long count)
{
    size_t end = line_end(editor, editor->cursor);
    size_t stop = editor->cursor;
    for (long i = 0; i < count; i++) {
        if (stop >= end) {
            // Like Vim: not enough characters means nothing is replaced.
            return;
        }
        stop = next_char(editor, stop);
    }
    save_undo(editor);
    delete_range(editor, editor->cursor, stop);
    size_t start = editor->cursor;
    for (long i = 0; i < count; i++) {
        insert_codepoint(editor, codepoint);
    }
    editor->cursor = prev_char(editor, editor->cursor);
    if (editor->cursor < start) {
        editor->cursor = start;
    }
}

static void toggle_case(Editor *editor, long count)
{
    size_t end = line_end(editor, editor->cursor);
    if (editor->cursor >= end) {
        return;
    }
    save_undo(editor);
    for (long i = 0; i < count && editor->cursor < end; i++) {
        char character = editor->text.data[editor->cursor];
        if (character >= 'a' && character <= 'z') {
            editor->text.data[editor->cursor] = (char)(character - 'a' + 'A');
        } else if (character >= 'A' && character <= 'Z') {
            editor->text.data[editor->cursor] = (char)(character - 'A' + 'a');
        }
        editor->cursor = next_char(editor, editor->cursor);
    }
    editor->change_tick++;
    clamp_normal(editor);
}

static void join_lines(Editor *editor, long count)
{
    long joins = count - 1;
    if (joins < 1) {
        joins = 1;
    }
    save_undo(editor);
    for (long i = 0; i < joins; i++) {
        size_t end = line_end(editor, editor->cursor);
        if (end >= length_of(editor)) {
            break;
        }
        size_t after = end + 1;
        while (after < length_of(editor) && (editor->text.data[after] == ' ' || editor->text.data[after] == '\t')) {
            after++;
        }
        delete_range(editor, end, after);
        if (end > line_start(editor, end) && end < length_of(editor) && editor->text.data[end] != '\n') {
            if (!insert_at(editor, end, " ", 1)) {
                return;
            }
        }
        editor->cursor = end;
    }
    clamp_normal(editor);
}

static void open_line(Editor *editor, bool above)
{
    enter_insert(editor, false);
    save_undo(editor);
    if (above) {
        size_t start = line_start(editor, editor->cursor);
        if (insert_at(editor, start, "\n", 1)) {
            editor->cursor = start;
        }
        return;
    }
    size_t end = line_end(editor, editor->cursor);
    if (insert_at(editor, end, "\n", 1)) {
        editor->cursor = end + 1;
    }
}

// ---- Visual mode --------------------------------------------------------

// Leaves visual mode and applies operator_key to what was selected, as
// whole lines if lines is set or the selection was.
static void visual_operate(Editor *editor, char operator_key, bool lines)
{
    size_t low = 0;
    size_t high = 0;
    selection_ends(editor, &low, &high);
    bool linewise = lines || editor->mode == MODE_VISUAL_LINE;
    leave_visual(editor);
    size_t start = low;
    size_t end = next_char(editor, high);
    if (linewise) {
        start = line_start(editor, low);
        end = line_end(editor, high);
    }
    operate(editor, operator_key, start, end, linewise);
}

// p and P: the register takes the selection's place, and the selection
// goes into the register.
static void visual_put(Editor *editor)
{
    size_t low = 0;
    size_t high = 0;
    selection_ends(editor, &low, &high);
    bool lines = editor->mode == MODE_VISUAL_LINE;
    leave_visual(editor);
    if (editor->yank.length == 0) {
        return;
    }
    size_t put_length = editor->yank.length;
    char *put_text = malloc(put_length);
    if (put_text == nullptr) {
        return;
    }
    memcpy(put_text, editor->yank.data, put_length);
    bool put_lines = editor->yank_linewise;
    save_undo(editor);
    if (lines) {
        size_t start = line_start(editor, low);
        size_t end = line_end(editor, high);
        // The lines' text goes; their last line break stays.
        if (put_lines && put_text[put_length - 1] == '\n') {
            put_length--;
        }
        yank_range(editor, start, end, true);
        delete_range(editor, start, end);
        bool put_ok = insert_at(editor, start, put_text, put_length);
        (void)put_ok;
        editor->cursor = start;
    } else {
        size_t start = low;
        size_t end = next_char(editor, high);
        yank_range(editor, start, end, false);
        delete_range(editor, start, end);
        if (put_lines) {
            // Lines go on lines of their own.
            bool put_ok = insert_at(editor, start, "\n", 1) && insert_at(editor, start + 1, put_text, put_length);
            (void)put_ok;
            editor->cursor = start + 1;
        } else if (insert_at(editor, start, put_text, put_length)) {
            editor->cursor = prev_char(editor, start + put_length);
        }
    }
    free(put_text);
    clamp_normal(editor);
}

// r in visual mode: every selected character but the line breaks.
static void visual_replace(Editor *editor, uint32_t codepoint)
{
    size_t start = 0;
    size_t end = 0;
    if (!editor_selection(editor, &start, &end)) {
        return;
    }
    leave_visual(editor);
    char bytes[4];
    size_t width = utf8_encode(codepoint, bytes);
    Buf replaced;
    buf_init(&replaced, max_text_bytes);
    bool ok = true;
    for (size_t at = start; ok && at < end; at = next_char(editor, at)) {
        if (editor->text.data[at] == '\n') {
            ok = buf_append(&replaced, "\n", 1);
        } else {
            ok = buf_append(&replaced, bytes, width);
        }
    }
    if (ok && end > start) {
        save_undo(editor);
        delete_range(editor, start, end);
        ok = insert_at(editor, start, replaced.data, replaced.length);
        (void)ok;
    }
    buf_free(&replaced);
    editor->cursor = start;
    clamp_normal(editor);
}

static void join_lines(Editor *editor, long count);

// J in visual mode: the selected lines become one (two at least).
static void visual_join(Editor *editor)
{
    size_t low = 0;
    size_t high = 0;
    selection_ends(editor, &low, &high);
    leave_visual(editor);
    long lines = 1;
    for (size_t at = low; at < high; at++) {
        if (editor->text.data[at] == '\n') {
            lines++;
        }
    }
    editor->cursor = low;
    join_lines(editor, lines);
}

// I and A: insert before the selection, or after it.
static void visual_insert(Editor *editor, bool after)
{
    size_t low = 0;
    size_t high = 0;
    selection_ends(editor, &low, &high);
    bool lines = editor->mode == MODE_VISUAL_LINE;
    leave_visual(editor);
    if (!after) {
        editor->cursor = low;
        if (lines) {
            editor->cursor = line_start(editor, low);
        }
    } else if (lines) {
        editor->cursor = line_end(editor, high);
    } else {
        editor->cursor = high;
        if (high < line_end(editor, high)) {
            editor->cursor = next_char(editor, high);
        }
    }
    enter_insert(editor, false);
}

// A text object in visual mode becomes the selection.
static void select_range(Editor *editor, const TextRange *range)
{
    if (range->end <= range->start) {
        return;
    }
    editor->anchor = range->start;
    if (range->linewise) {
        editor->mode = MODE_VISUAL_LINE;
        editor->cursor = range->end;
        clamp_normal(editor);
        return;
    }
    editor->mode = MODE_VISUAL;
    editor->cursor = prev_char(editor, range->end);
}

// Commands that take a character: f F t T r, and i a for a text object.
// Called with that character.
static void finish_pending(Editor *editor, uint32_t codepoint)
{
    char pending = editor->pending;
    long count = editor->count;
    if (count == 0) {
        count = 1;
    }
    char operator_key = editor->operator_key;
    long total = count;
    if (operator_key != '\0' && editor->operator_count > 0) {
        total = count * editor->operator_count;
    }
    reset_command(editor);
    bool visual = in_visual(editor);
    if (pending == 'r') {
        if (editor->mode == MODE_VISUAL_BLOCK) {
            block_edit(editor, editor_block(editor), 'r', codepoint, 1);
        } else if (visual) {
            visual_replace(editor, codepoint);
        } else {
            replace_chars(editor, codepoint, count);
        }
        return;
    }
    if (pending == 'i' || pending == 'a') {
        TextRange range;
        if (!text_object(editor, pending, codepoint, total, &range)) {
            return;
        }
        if (visual) {
            select_range(editor, &range);
        } else if (operator_key != '\0') {
            operate(editor, operator_key, range.start, range.end, range.linewise);
        }
        return;
    }
    Motion motion = find_motion(editor, pending, codepoint, total, operator_key != '\0');
    if (!motion.valid) {
        return;
    }
    if (operator_key != '\0') {
        apply_operator(editor, operator_key, motion);
        return;
    }
    editor->cursor = motion.target;
}

static bool is_motion_key(char key)
{
    return key != '\0' && strchr("hjklwWbBeE0^$G%", key) != nullptr;
}

static bool is_count_key(const Key *key, bool first)
{
    if (key->kind != KEY_CHARACTER) {
        return false;
    }
    if (first) {
        return key->codepoint >= '1' && key->codepoint <= '9';
    }
    return key->codepoint >= '0' && key->codepoint <= '9';
}

static EditorResult handle_key(Editor *editor, const Key *key);

// .: the last change again. A count takes the place of the one it had.
static void repeat_change(Editor *editor, long count)
{
    editor->repeating = true;
    const Recording *last = &editor->last_change;
    if (last->count == 0) {
        return;
    }
    size_t first = 0;
    char digits[24];
    digits[0] = '\0';
    if (count > 0) {
        while (first < last->count && is_count_key(&last->keys[first].key, first == 0)) {
            first++;
        }
        snprintf(digits, sizeof digits, "%ld", count);
    }
    editor->replaying = true;
    for (size_t i = 0; digits[i] != '\0'; i++) {
        Key digit = {.kind = KEY_CHARACTER, .codepoint = (uint32_t)digits[i]};
        EditorResult result = handle_key(editor, &digit);
        (void)result;
    }
    for (size_t i = first; i < last->count; i++) {
        const RecordedKey *recorded = &last->keys[i];
        if (recorded->key.kind == KEY_PASTE) {
            editor_paste(editor, last->pastes.data + recorded->paste_offset, recorded->paste_length);
            continue;
        }
        // A change never holds an Enter, so nothing is sent.
        EditorResult result = handle_key(editor, &recorded->key);
        (void)result;
    }
    editor->replaying = false;
}

static void visual_key(Editor *editor, char key)
{
    if ((key >= '1' && key <= '9') || (key == '0' && editor->count > 0)) {
        long count = editor->count * 10 + (key - '0');
        if (count > max_count) {
            count = max_count;
        }
        editor->count = count;
        return;
    }
    long count = editor->count;
    if (count == 0) {
        count = 1;
    }
    if (key != 'j' && key != 'k') {
        editor->goal_valid = false;
    }
    if (editor->pending == 'g') {
        editor->pending = '\0';
        if (key != 'g') {
            reset_command(editor);
            return;
        }
    } else if (key == 'g') {
        editor->pending = 'g';
        return;
    }
    if (key != '\0' && strchr("fFtTria", key) != nullptr) {
        editor->pending = key;
        return;
    }
    reset_command(editor);
    if (key == 'g' || is_motion_key(key)) {
        Motion motion = find_motion(editor, key, 0, count, false);
        if (motion.valid) {
            editor->cursor = motion.target;
            clamp_normal(editor);
        }
        return;
    }
    if (editor->mode == MODE_VISUAL_BLOCK && key != '\0' && strchr("dxycsIAuU~pP", key) != nullptr) {
        block_edit(editor, editor_block(editor), key, 0, count);
        return;
    }
    switch (key) {
    case ';':
    case ',': {
        Motion motion = repeat_find(editor, key == ',', count, false);
        if (motion.valid) {
            editor->cursor = motion.target;
        }
        return;
    }
    case 'v':
    case 'V': {
        EditorMode mode = MODE_VISUAL;
        if (key == 'V') {
            mode = MODE_VISUAL_LINE;
        }
        if (editor->mode == mode) {
            leave_visual(editor);
        } else {
            editor->mode = mode;
        }
        return;
    }
    case 'o':
    case 'O': {
        size_t anchor = editor->anchor;
        editor->anchor = editor->cursor;
        editor->cursor = anchor;
        return;
    }
    case 'd':
    case 'x':
        visual_operate(editor, 'd', false);
        return;
    case 'D':
    case 'X':
        visual_operate(editor, 'd', true);
        return;
    case 'y':
        visual_operate(editor, 'y', false);
        return;
    case 'Y':
        visual_operate(editor, 'y', true);
        return;
    case 'c':
    case 's':
        visual_operate(editor, 'c', false);
        return;
    case 'C':
    case 'S':
    case 'R':
        visual_operate(editor, 'c', true);
        return;
    case '~':
    case 'u':
    case 'U':
        visual_operate(editor, key, false);
        return;
    case 'p':
    case 'P':
        visual_put(editor);
        return;
    case 'J':
        visual_join(editor);
        return;
    case 'I':
        visual_insert(editor, false);
        return;
    case 'A':
        visual_insert(editor, true);
        return;
    default:
        return;
    }
}

static void normal_key(Editor *editor, char key)
{
    // Counts: 1-9 start one, 0 continues it (a lone 0 is a motion).
    if ((key >= '1' && key <= '9') || (key == '0' && editor->count > 0)) {
        long count = editor->count * 10 + (key - '0');
        if (count > max_count) {
            count = max_count;
        }
        editor->count = count;
        return;
    }
    long given_count = editor->count;
    long count = editor->count;
    if (count == 0) {
        count = 1;
    }
    if (key != 'j' && key != 'k') {
        editor->goal_valid = false;
    }
    if (editor->pending == 'g') {
        editor->pending = '\0';
        // gu gU g~ are operators; doubled (guu, gUgU) they take lines.
        bool case_operator = key == 'u' || key == 'U' || key == '~';
        if (case_operator && editor->operator_key == '\0') {
            editor->operator_key = key;
            editor->operator_count = count;
            editor->count = 0;
            return;
        }
        if (key == 'v' && editor->operator_key == '\0') {
            reset_command(editor);
            reselect(editor);
            return;
        }
        bool doubled = case_operator && editor->operator_key == key;
        if (key != 'g' && !doubled) {
            reset_command(editor);
            return;
        }
    } else if (key == 'g') {
        editor->pending = 'g';
        return;
    }
    if (editor->operator_key != '\0' && (key == 'i' || key == 'a')) {
        editor->pending = key;
        return;
    }
    if (key != '\0' && strchr("fFtTr", key) != nullptr) {
        if (key == 'r' && editor->operator_key != '\0') {
            reset_command(editor);
            return;
        }
        editor->pending = key;
        return;
    }
    if (editor->operator_key != '\0') {
        char operator_key = editor->operator_key;
        long total = count * editor->operator_count;
        reset_command(editor);
        Motion motion = {editor->cursor, false, false, false};
        if (key == operator_key) {
            // dd cc yy: whole lines, count of them.
            size_t last = editor->cursor;
            for (long i = 1; i < total; i++) {
                size_t this_end = line_end(editor, last);
                if (this_end >= length_of(editor)) {
                    break;
                }
                last = this_end + 1;
            }
            motion = motion_to(last, false, true);
        } else if (key == 'g' || is_motion_key(key)) {
            // cw works like ce when on a word, as in Vim.
            if (operator_key == 'c' && (key == 'w' || key == 'W') &&
                class_of(char_at(editor, editor->cursor), key == 'W') != CLASS_SPACE) {
                motion = find_motion(editor, (char)(key - 'w' + 'e'), 0, total, true);
            } else {
                motion = find_motion(editor, key, 0, total, true);
            }
        } else if (key == ';' || key == ',') {
            motion = repeat_find(editor, key == ',', total, true);
        }
        if (motion.valid) {
            apply_operator(editor, operator_key, motion);
        }
        return;
    }
    reset_command(editor);
    if (key == 'g' || is_motion_key(key)) {
        Motion motion = find_motion(editor, key, 0, count, false);
        if (motion.valid) {
            editor->cursor = motion.target;
            clamp_normal(editor);
        }
        return;
    }
    switch (key) {
    case ';':
    case ',': {
        Motion motion = repeat_find(editor, key == ',', count, false);
        if (motion.valid) {
            editor->cursor = motion.target;
        }
        return;
    }
    case 'd':
    case 'c':
    case 'y':
        editor->operator_key = key;
        editor->operator_count = count;
        return;
    case 'Y':
        apply_operator(editor, 'y', find_motion(editor, '$', 0, count, true));
        return;
    case 'R':
        enter_insert(editor, false);
        editor->mode = MODE_REPLACE;
        buf_clear(&editor->overwritten);
        return;
    case 'v':
        enter_visual(editor, MODE_VISUAL);
        return;
    case 'V':
        enter_visual(editor, MODE_VISUAL_LINE);
        return;
    case '.':
        repeat_change(editor, given_count);
        return;
    case 'x':
        if (editor->cursor < line_end(editor, editor->cursor)) {
            apply_operator(editor, 'd', find_motion(editor, 'l', 0, count, true));
        }
        return;
    case 'X':
        if (editor->cursor > line_start(editor, editor->cursor)) {
            apply_operator(editor, 'd', find_motion(editor, 'h', 0, count, true));
        }
        return;
    case 's':
        apply_operator(editor, 'c', find_motion(editor, 'l', 0, count, true));
        return;
    case 'S':
        apply_operator(editor, 'c', motion_to(editor->cursor, false, true));
        return;
    case 'C':
    case 'D': {
        Motion motion = find_motion(editor, '$', 0, count, true);
        apply_operator(editor, (char)(key - 'C' + 'c'), motion);
        return;
    }
    case 'p':
    case 'P':
        put(editor, key == 'P', count);
        return;
    case '~':
        toggle_case(editor, count);
        return;
    case 'J':
        join_lines(editor, count);
        return;
    case 'u':
        for (long i = 0; i < count; i++) {
            restore(editor, editor->undo, &editor->undo_count, editor->redo, &editor->redo_count);
        }
        return;
    case 'i':
        enter_insert(editor, false);
        return;
    case 'a':
        if (editor->cursor < line_end(editor, editor->cursor)) {
            editor->cursor = next_char(editor, editor->cursor);
        }
        enter_insert(editor, false);
        return;
    case 'I':
        editor->cursor = first_non_blank(editor, editor->cursor);
        enter_insert(editor, false);
        return;
    case 'A':
        editor->cursor = line_end(editor, editor->cursor);
        enter_insert(editor, false);
        return;
    case 'o':
    case 'O':
        open_line(editor, key == 'O');
        return;
    default:
        return;
    }
}

// ---- Keys ---------------------------------------------------------------

static void delete_before_cursor(Editor *editor, size_t start)
{
    if (start >= editor->cursor) {
        return;
    }
    save_undo(editor);
    delete_range(editor, start, editor->cursor);
    editor->cursor = start;
}

static EditorResult insert_key(Editor *editor, const Key *key)
{
    bool newline = key->kind == KEY_CONTROL && key->letter == 'j';
    if (key->kind != KEY_CHARACTER && key->kind != KEY_TAB && key->kind != KEY_BACKSPACE && !newline) {
        buf_clear(&editor->overwritten);
        if (key->kind != KEY_ESCAPE && key->kind != KEY_ENTER) {
            editor->block_rows = 0;
        }
    }
    if (newline) {
        editor->block_rows = 0;
    }
    switch (key->kind) {
    case KEY_CHARACTER:
        insert_codepoint(editor, key->codepoint);
        return EDIT_NONE;
    case KEY_ENTER:
        finish_block(editor);
        return EDIT_SUBMIT;
    case KEY_TAB:
        insert_text(editor, "    ", 4);
        return EDIT_NONE;
    case KEY_BACKSPACE:
        if (editor->mode == MODE_REPLACE) {
            Buf *stack = &editor->overwritten;
            if (stack->length > 0) {
                size_t n = (unsigned char)stack->data[stack->length - 1];
                stack->length -= n + 1;
                delete_before_cursor(editor, prev_char(editor, editor->cursor));
                bool restored = insert_at(editor, editor->cursor, stack->data + stack->length, n);
                (void)restored;
            } else if (editor->cursor > line_start(editor, editor->cursor)) {
                editor->cursor = prev_char(editor, editor->cursor);
            }
            return EDIT_NONE;
        }
        if (editor->block_rows > 0 && editor->cursor <= editor->block_start) {
            return EDIT_NONE;
        }
        delete_before_cursor(editor, prev_char(editor, editor->cursor));
        return EDIT_NONE;
    case KEY_DELETE:
        if (editor->cursor < length_of(editor)) {
            save_undo(editor);
            delete_range(editor, editor->cursor, next_char(editor, editor->cursor));
        }
        return EDIT_NONE;
    case KEY_ESCAPE:
        finish_block(editor);
        enter_normal(editor);
        return EDIT_NONE;
    case KEY_LEFT:
        if (editor->cursor > line_start(editor, editor->cursor)) {
            editor->cursor = prev_char(editor, editor->cursor);
        }
        return EDIT_NONE;
    case KEY_RIGHT:
        if (editor->cursor < line_end(editor, editor->cursor)) {
            editor->cursor = next_char(editor, editor->cursor);
        }
        return EDIT_NONE;
    case KEY_UP:
    case KEY_DOWN: {
        char motion_key = 'j';
        if (key->kind == KEY_UP) {
            motion_key = 'k';
        }
        Motion motion = find_motion(editor, motion_key, 0, 1, false);
        editor->cursor = motion.target;
        return EDIT_NONE;
    }
    case KEY_HOME:
        editor->cursor = line_start(editor, editor->cursor);
        return EDIT_NONE;
    case KEY_END:
        editor->cursor = line_end(editor, editor->cursor);
        return EDIT_NONE;
    case KEY_CONTROL:
        if (key->letter == 'j') {
            insert_text(editor, "\n", 1);
        } else if (key->letter == 'w') {
            delete_before_cursor(editor, word_backward(editor, editor->cursor, false));
        } else if (key->letter == 'u') {
            delete_before_cursor(editor, line_start(editor, editor->cursor));
        }
        return EDIT_NONE;
    case KEY_NONE:
    case KEY_PAGE_UP:
    case KEY_PAGE_DOWN:
    case KEY_WHEEL_UP:
    case KEY_WHEEL_DOWN:
    case KEY_CLICK:
    case KEY_HOVER:
    case KEY_DRAG:
    case KEY_RELEASE:
    case KEY_PASTE:
        return EDIT_NONE;
    }
    return EDIT_NONE;
}

static void command_key(Editor *editor, char key)
{
    if (in_visual(editor)) {
        visual_key(editor, key);
    } else {
        normal_key(editor, key);
    }
}

static EditorResult handle_key(Editor *editor, const Key *key)
{
    if (editor->mode == MODE_INSERT || editor->mode == MODE_REPLACE) {
        EditorResult result = insert_key(editor, key);
        if (key->kind != KEY_UP && key->kind != KEY_DOWN) {
            editor->goal_valid = false;
        }
        return result;
    }
    bool visual = in_visual(editor);
    if (key->kind == KEY_ENTER) {
        reset_command(editor);
        if (visual) {
            leave_visual(editor);
        }
        return EDIT_SUBMIT;
    }
    if (key->kind == KEY_ESCAPE) {
        reset_command(editor);
        if (visual) {
            leave_visual(editor);
        }
        return EDIT_NONE;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'v') {
        if (editor->mode == MODE_VISUAL_BLOCK) {
            leave_visual(editor);
        } else if (visual) {
            editor->mode = MODE_VISUAL_BLOCK;
            reset_command(editor);
        } else {
            enter_visual(editor, MODE_VISUAL_BLOCK);
        }
        return EDIT_NONE;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'r' && !visual) {
        long count = editor->count;
        if (count == 0) {
            count = 1;
        }
        reset_command(editor);
        for (long i = 0; i < count; i++) {
            restore(editor, editor->redo, &editor->redo_count, editor->undo, &editor->undo_count);
        }
        return EDIT_NONE;
    }
    if (key->kind != KEY_CHARACTER) {
        // Arrows and the like act as the matching motion.
        char motion_key = '\0';
        if (key->kind == KEY_LEFT) {
            motion_key = 'h';
        } else if (key->kind == KEY_RIGHT) {
            motion_key = 'l';
        } else if (key->kind == KEY_UP) {
            motion_key = 'k';
        } else if (key->kind == KEY_DOWN) {
            motion_key = 'j';
        } else if (key->kind == KEY_HOME) {
            motion_key = '0';
        } else if (key->kind == KEY_END) {
            motion_key = '$';
        } else if (key->kind == KEY_BACKSPACE) {
            motion_key = 'h';
        }
        if (motion_key != '\0') {
            command_key(editor, motion_key);
        }
        return EDIT_NONE;
    }
    if (editor->pending != '\0' && editor->pending != 'g') {
        finish_pending(editor, key->codepoint);
        return EDIT_NONE;
    }
    if (key->codepoint == 0 || key->codepoint >= 0x80) {
        reset_command(editor);
        return EDIT_NONE;
    }
    command_key(editor, (char)key->codepoint);
    return EDIT_NONE;
}

EditorResult editor_key(Editor *editor, const Key *key)
{
    if (editor->replaying) {
        return handle_key(editor, key);
    }
    if (editor->mode == MODE_NORMAL && command_idle(editor)) {
        begin_typing(editor);
    }
    record(editor, key, nullptr, 0);
    EditorResult result = handle_key(editor, key);
    if (result == EDIT_SUBMIT) {
        editor->typing_active = false;
        return result;
    }
    end_typing(editor);
    return result;
}
