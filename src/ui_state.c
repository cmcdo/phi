#include "ui_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

constexpr size_t max_notices = 64;
constexpr size_t max_pipe_line_bytes = 128 * 1024 * 1024;
constexpr size_t max_stream_bytes = 64 * 1024 * 1024;

ScrollPosition ui_scroll_position(const Ui *ui)
{
    return (ScrollPosition){ui->scroll, ui->anchor_item, ui->anchor_rows, ui->keep_rows, ui->collected.width};
}

// Only exec into the same chat inherits the viewport. Carry the item anchor
// as well as the offset: rebuilding adds a spinner that vanishes on restart.
bool ui_save_scroll(const Ui *ui, bool automatic)
{
    ScrollPosition pos = ui_scroll_position(ui);
    if (automatic && ui->turn.before_send.scroll) pos = ui->turn.before_send;
    if (!ui->has_chat || !pos.scroll) return true;
    char view[160];
    snprintf(view, sizeof view, "%ld %s %d %zu %d %d %d", (long)getpid(), ui->chat.id,
             pos.scroll, pos.item, pos.rows, pos.keep, pos.width);
    return setenv("PHI_RESTART_VIEW", view, 1) == 0;
}

void ui_restore_scroll(Ui *ui)
{
    const char *view = getenv("PHI_RESTART_VIEW");
    if (!view) return;
    long pid;
    char id[32];
    int scroll, rows, keep, width;
    size_t item;
    int fields = sscanf(view, "%ld %31s %d %zu %d %d %d", &pid, id, &scroll, &item, &rows, &keep, &width);
    unsetenv("PHI_RESTART_VIEW");
    if (fields != 7 || pid != getpid() || !ui->has_chat || strcmp(ui->chat.id, id) ||
        scroll <= 0 || scroll > INT_MAX - max_dimension || item > ui->chat.count ||
        rows < 0 || keep < 0 || keep > max_dimension || width < 1 || width > max_dimension) return;
    ui->scroll = scroll;
    ui->anchor_item = item;
    ui->anchor_rows = rows;
    ui->keep_rows = keep;
    rows_clear(&ui->collected, width);
}

void ui_forget_heights(Ui *ui)
{
    if (ui->has_chat) {
        for (unsigned i = 0; i < ui->chat.history_count; i++) {
            ui->chat.history[i].rows = 0;
        }
    }
}

// ---- Notices ------------------------------------------------------------

void ui_add_notice(Ui *ui, BlockKind kind, const char *text, size_t length)
{
    if (ui->notice_count == max_notices) {
        ui_forget_heights(ui);
        memmove(ui->notices, ui->notices + 1, (max_notices - 1) * sizeof *ui->notices);
        ui->notice_count--;
    }
    Notice *notice = &ui->notices[ui->notice_count];
    notice->after_items = 0;
    if (ui->has_chat) {
        notice->after_items = ui->chat.count;
    }
    notice->kind = kind;
    if (length >= sizeof notice->text) {
        length = sizeof notice->text - 1;
    }
    memcpy(notice->text, text, length);
    notice->text[length] = '\0';
    ui->notice_count++;
}

void ui_add_notice_str(Ui *ui, BlockKind kind, const char *text)
{
    ui_add_notice(ui, kind, text, strlen(text));
}

void ui_forget_submission(Ui *ui)
{
    buf_free(&ui->submitted.text);
    ui->submitted.token[0] = '\0';
}

void ui_refresh_chat(Ui *ui)
{
    if (ui->has_chat && !chat_refresh(&ui->chat)) {
        // The message is already in the notices via stderr.
        return;
    }
}

// Retrace only the visible part, four times faster than the reveal.
static void rewind_fragment(Ui *ui, const char *label, long long visible_ms, long long now_ms)
{
    int columns = text_width(label, strlen(label));
    int reveal = columns < 40 ? columns * 40 : 1600;
    ui->fragment_rewind_ms = (visible_ms < reveal ? visible_ms : reveal) / 4;
    strcpy(ui->outgoing_fragment, label);
    ui->fragment_started_ms = now_ms + ui->fragment_rewind_ms;
    ui->fragment_wait_ms = ui->fragment_started_ms - ui->turn.started_ms;
    if (ui->fragment_wait_ms < 0) ui->fragment_wait_ms = 0;
}

// One turn can span many response streams and tool calls. Cache the latest
// nonempty summary separately; only a new line restarts its reveal.
void ui_update_fragment(Ui *ui, long long now_ms)
{
    const Buf *buf = &ui->stream_reasoning;
    char line[4 * max_dimension + 1];
    fragment_summary(line, max_dimension, buf->data, buf->length);
    if (!line[0]) return;
    size_t start = buf->length;
    while (start && (unsigned char)buf->data[start - 1] <= ' ') start--;
    while (start && buf->data[start - 1] != '\n' && buf->data[start - 1] != '\r') start--;
    if (!ui->fragment[0] || ui->fragment_line != start) {
        long long age = now_ms - ui->fragment_started_ms;
        if (age >= 0) rewind_fragment(ui, ui->fragment, age, now_ms);
    }
    ui->fragment_line = start;
    strcpy(ui->fragment, line);
}

void ui_on_event_line(Ui *ui, const char *line, size_t length)
{
    Event event;
    if (!events_decode(line, length, &event, &ui->scratch)) {
        return;
    }
    bool kept = true;
    switch (event.kind) {
    case EVENT_TEXT:
        kept = buf_append(&ui->stream_text, event.text, event.text_length);
        if (ui->stream_text.length && ui->fragment[0]) {
            ui->fragment[0] = '\0';
            ui->fragment_started_ms = ui->turn.started_ms;
            ui->fragment_rewind_ms = ui->fragment_wait_ms = 0;
        }
        break;
    case EVENT_REASONING:
        kept = buf_append(&ui->stream_reasoning, event.text, event.text_length);
        if (kept && ui->theme.spinner_fragments && ui->theme.spinner_summaries) {
            ui_update_fragment(ui, monotonic_ms());
        }
        break;
    case EVENT_REASONING_BREAK:
        if (ui->stream_reasoning.length > 0) {
            kept = buf_append_str(&ui->stream_reasoning, "\n\n");
        }
        break;
    case EVENT_STREAM_END:
        ui_refresh_chat(ui);
        ui->turn.compacting = false;
        buf_clear(&ui->stream_text);
        buf_clear(&ui->stream_reasoning);
        ui->fragment_line = SIZE_MAX;
        if (event.completed) {
            ui->input_tokens = event.input_tokens;
            ui->cached_tokens = event.cached_tokens;
        }
        break;
    case EVENT_TOOL_START:
        ui_refresh_chat(ui);
        buf_clear(&ui->running_tool);
        kept = buf_append(&ui->running_tool, event.text, event.text_length);
        ui->tool_started_ms = monotonic_ms();
        ui->tool_action_shown = false;
        break;
    case EVENT_TOOL_DONE:
        ui_refresh_chat(ui);
        if (ui->tool_action_shown && ui->running_tool.length) {
            rewind_fragment(ui, ui_tool_action(ui->running_tool.data), 1600, monotonic_ms());
            ui->fragment[0] = '\0';
        }
        buf_clear(&ui->running_tool);
        break;
    case EVENT_NOTICE:
        ui_add_notice(ui, BLOCK_NOTICE, event.text, event.text_length);
        break;
    case EVENT_RESTART:
        if (event.token[0] && !strcmp(event.token, ui->turn.sent_token)) {
            snprintf(ui->turn.restart_token, sizeof ui->turn.restart_token, "%s", event.token);
        }
        break;
    case EVENT_COMPACTING:
        ui_refresh_chat(ui);
        ui->turn.compacting = true;
        // The old size no longer holds; the next response gives the new one.
        ui->input_tokens = 0;
        ui->cached_tokens = 0;
        break;
    }
    if (!kept) {
        // Streamed text past its limit is still in the chat once the
        // response completes; only the live view stops growing.
        return;
    }
}

// ---- Work ---------------------------------------------------------------

bool ui_turn_running(const Ui *ui)
{
    return ui->turn.working || ui->turn.sent_token[0] != '\0';
}

// Lets go of what the work in hand was doing; the next events start afresh.
void ui_clear_response(Ui *ui)
{
    buf_clear(&ui->stream_text);
    buf_clear(&ui->stream_reasoning);
    buf_clear(&ui->running_tool);
    ui->fragment_line = SIZE_MAX;
    ui->turn.compacting = false;
}

void ui_clear_live(Ui *ui)
{
    ui_clear_response(ui);
    ui->fragment[0] = '\0';
}

void ui_begin_turn(Ui *ui, long long started_ms)
{
    ui->done_pending = false;
    ui->done_until_ms = 0;
    ui->turn.started_ms = started_ms;
    ui->fragment_started_ms = started_ms;
    ui->fragment_wait_ms = 0;
    ui->fragment_rewind_ms = 0;
    ui->fragment[0] = '\0';
    ui->turn.stops_sent = 0;
    ui->turn.first_word = 0;
    if (ui->theme.spinner_words.count > 0) {
        ui->turn.first_word = (int)(started_ms % ui->theme.spinner_words.count);
    }
    if (!ui->theme.welcome_keep && !ui->welcome_gone && ui->welcome_leaving_ms == 0) {
        if (ui->theme.transition == TRANSITION_NONE) {
            ui->welcome_gone = true;
        } else {
            ui->welcome_leaving_ms = monotonic_ms();
        }
    }
}

void ui_welcome_again(Ui *ui)
{
    ui->welcome_gone = !ui->theme.welcome;
    ui->welcome_leaving_ms = 0;
    ui->welcome_slide_ms = 0;
    ui->welcome_was_alone = false;
    long long now_ms = monotonic_ms();
    ui->welcome_open_ms = now_ms;
    mascot_start(&ui->mascot, &ui->theme, now_ms, (uint32_t)now_ms);
}

// ---- Shared by drawing and input ----------------------------------------

const char *ui_extension_status(const ExtensionEntry *entry)
{
    if (!entry->installed) {
        return "linked · no source";
    }
    if (entry->disabled) {
        if (entry->active != nullptr) {
            return "disable on /restart";
        }
        return "disabled";
    }
    if (entry->active == nullptr) {
        return "enable on /restart";
    }
    return "enabled";
}

bool ui_can_edit_steering(const Ui *ui)
{
    return ui->steering.latest.length && !ui->editor.text.length &&
           !ui->mode_owner && ui->editor.mode == MODE_INSERT;
}

// The word being completed, as typed.
bool ui_word_is(const Ui *ui, const char *candidate)
{
    const Completion *completion = &ui->completion;
    size_t length = completion->end - completion->start;
    return strlen(candidate) == length && memcmp(ui->editor.text.data + completion->start, candidate, length) == 0;
}

bool ui_menu_open(const Ui *ui)
{
    const Completion *completion = &ui->completion;
    if (ui->editor.mode != MODE_INSERT || completion->count == 0) {
        return false;
    }
    // Only for the text it was made from: the prompt may have been
    // cleared or sent since.
    if (completion->end != ui->editor.text.length || ui->editor.cursor != completion->end) {
        return false;
    }
    // A word already typed in full needs no menu.
    return !(completion->count == 1 && ui_word_is(ui, completion->items[0].text));
}

// The anchor moves with the transcript; the other end stays under the mouse.
void ui_end_drag(Ui *ui)
{
    ui->selecting_rows = false;
    ui->drag_direction = 0;
    rows_free(&ui->drag_rows);
}

// ---- Lifetime -----------------------------------------------------------

// The offscreen preview needs the same drawing state, but no terminal,
// watches, model cache, chat selection or runner.
bool ui_allocate(Ui *ui)
{
    memset(ui, 0, sizeof *ui);
    ui->hover_row = -1;
    ui->temporary_fd = -1;
    ui->watch_fd = -1;
    events_tail_init(&ui->turn.events, "");
    ui->own_errors_fd = -1;
    ui->saved_stderr = -1;
    ui->models_pid = -1;
    ui->models_done_fd = -1;
    ui->build_pid = -1;
    ui->build_fd = -1;
    buf_init(&ui->build_output, max_notice_bytes - 16);
    buf_init(&ui->own_errors_in, max_pipe_line_bytes);
    buf_init(&ui->steering.text, max_stream_bytes);
    buf_init(&ui->steering.latest, 32);
    buf_init(&ui->stream_text, max_stream_bytes);
    buf_init(&ui->stream_reasoning, max_stream_bytes);
    buf_init(&ui->running_tool, 64 * 1024);
    buf_init(&ui->frame, 64 * 1024 * 1024);
    buf_init(&ui->scratch, max_pipe_line_bytes);
    rows_init(&ui->block_rows, 1);
    rows_init(&ui->collected, 1);
    screen_init(&ui->screen);
    editor_init(&ui->editor);
    keys_init(&ui->keys);
    ui->notices = calloc(max_notices, sizeof *ui->notices);
    ui->board.chats = calloc(max_board_chats, sizeof *ui->board.chats);
    ui->board.states = calloc(max_board_chats, sizeof *ui->board.states);
    if (ui->notices == nullptr || ui->board.chats == nullptr || ui->board.states == nullptr) {
        report("out of memory");
        return false;
    }
    return true;
}

void ui_free(Ui *ui)
{
    if (ui->has_chat) {
        chat_close(&ui->chat);
    }
    events_tail_free(&ui->turn.events);
    if (ui->watch_fd >= 0) {
        close(ui->watch_fd);
    }
    if (ui->temporary_fd >= 0) {
        close(ui->temporary_fd);
    }
    shell_close(&ui->shell);
    free(ui->board.chats);
    free(ui->board.states);
    buf_free(&ui->own_errors_in);
    buf_free(&ui->build_output);
    buf_free(&ui->steering.text);
    buf_free(&ui->steering.latest);
    buf_free(&ui->stream_text);
    buf_free(&ui->stream_reasoning);
    buf_free(&ui->running_tool);
    buf_free(&ui->frame);
    buf_free(&ui->scratch);
    rows_free(&ui->block_rows);
    rows_free(&ui->collected);
    ui_end_drag(ui);
    screen_free(&ui->screen);
    ui_forget_submission(ui);
    editor_free(&ui->editor);
    keys_free(&ui->keys);
    theme_free(&ui->theme);
    free(ui->notices);
}
