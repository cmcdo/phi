#include "ui.h"
#include "video.h"

#include "agent.h"
#include "bindings.h"
#include "board.h"
#include "clipboard.h"
#include "complete.h"
#include "composer.h"
#include "editor.h"
#include "events.h"
#include "extensions.h"
#include "keys.h"
#include "models.h"
#include "motion.h"
#include "runner.h"
#include "screen.h"
#include "shell.h"
#include "term.h"
#include "theme.h"
#include "tools.h"
#include "transcript.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

constexpr int escape_wait_ms = 25;
constexpr int drag_edge_delay_ms = 160;
constexpr int drag_row_ms = 55;
constexpr size_t max_drag_cells = 4 * 1024 * 1024;
constexpr size_t max_notices = 64;
constexpr size_t max_notice_bytes = 4096;
constexpr size_t max_pipe_line_bytes = 128 * 1024 * 1024;
constexpr size_t max_stream_bytes = 64 * 1024 * 1024;
// Frames of the welcome's transition and slide come this often.
constexpr long long transition_frame_ms = 16;
constexpr long long done_hold_ms = 3000;
constexpr long long done_fade_ms = 400;
// How long the welcome takes to slide from the middle to its place.
constexpr long long welcome_slide_ms = 350;

typedef struct {
    // Shown after this many chat items.
    size_t after_items;
    BlockKind kind;
    char text[max_notice_bytes];
} Notice;

// The work on the chat shown, as seen from its runner's files.
typedef struct {
    // The runner is at a piece of work.
    bool working;
    // The last work sent from here, until its run record appears.
    char sent_token[32];
    char restart_token[32];
    bool stranded;
    // When the work in hand began, on the monotonic clock.
    long long started_ms;
    int stops_sent;
    // Where the spinner's words start this time.
    int first_word;
    // The model is writing a compaction summary.
    bool compacting;
    EventsTail events;
} Turn;

// The file Phi was started from, read at the start: /restart runs what is
// at that path then, which a rebuild may have replaced.
static char exe_path[PATH_MAX];

typedef struct {
    ExtensionList list;
    bool open;
    bool details;
    size_t selected;
    size_t offset;
} ExtensionView;

typedef struct {
    Chat chat;
    bool has_chat;
    // New chats are temporary; the lock that marks the one shown as ours.
    bool temporary;
    int temporary_fd;
    Board board;
    Shell shell;
    ExtensionView extensions;
    const Extension *mode_owner;
    ExtensionMode mode;
    // Changes in the chats folder.
    int watch_fd;
    char model[256];
    char effort[64];
    char images[max_prompt_images][4096];
    size_t image_count;

    Theme theme;
    char theme_name[64];
    Mascot mascot;
    // The welcome showed at the last frame, so its picture moves.
    bool welcome_drawn;
    int widget_interval_ms;
    // Nothing else showed with it: it is centred on the screen.
    bool welcome_alone;
    bool welcome_was_alone;
    // When it began to slide from the middle to its place, or 0.
    long long welcome_open_ms;
    long long welcome_slide_ms;
    // Its rows in collected: from welcome_first_row to the end.
    int welcome_first_row;
    // Where in collected the last block pushed begins.
    int block_first_row;
    // The welcome has gone (it stays only while the chat is empty, unless
    // the theme keeps it); while it goes, when it began to.
    bool welcome_gone;
    long long welcome_leaving_ms;
    // The working directory, with ~ for home, for {path}.
    char path[4096];
    Screen screen;
    Editor editor;
    // Local echo and exact draft for our own first, still retractable request.
    struct {
        Buf text;
        size_t cursor;
        size_t offset;
        size_t after_items;
        char token[32];
        char images[max_prompt_images][4096];
        size_t image_count;
    } submitted;
    // The queue is replaced by rename. Only decode it when it changes.
    struct {
        Buf text;
        Buf latest;
        ino_t inode;
        struct timespec changed;
    } steering;
    Bindings bindings;
    Key chord[max_chord];
    size_t chord_length;
    long long chord_deadline;
    // Completion of the command being typed, and the one chosen in it.
    Completion completion;
    int completion_selected;
    // The server's models, from the cache, and the process fetching a
    // newer list (pid -1 when none): its pipe closes when it is done.
    ModelList models;
    bool has_server_models;
    pid_t models_pid;
    int models_done_fd;
    // /restart's `make` (pid -1 when none), its output so far, and when it
    // started, for the spinner.
    pid_t build_pid;
    // Nonempty only for a model-requested build. Recheck before handoff.
    char restart_chat[32];
    int build_fd;
    Buf build_output;
    bool build_cut;
    long long build_started_ms;
    KeyDecoder keys;
    Buf frame;

    Turn turn;
    Buf stream_text;
    Buf stream_reasoning;
    Buf running_tool;
    long long tool_started_ms;
    char fragment[4 * max_dimension + 1];
    size_t fragment_line;
    long long fragment_started_ms;
    long long fragment_wait_ms;
    long long input_tokens;
    long long cached_tokens;

    Notice *notices;
    size_t notice_count;

    // Rows scrolled up from the bottom of the chat.
    int scroll;
    // While reading above the bottom, keep the same item boundary at the
    // same height. Rows below it include the live answer and spinner.
    size_t anchor_item;
    int anchor_rows;
    // Rows in the chat view at the last frame, for paging.
    int view_top;
    int view_rows;
    bool selecting_rows;
    char confirmation[512];
    long long confirmation_until_ms;
    bool done_pending;
    long long done_until_ms;
    int select_from;
    int select_to;
    int drag_direction;
    long long drag_next_ms;
    // Rows between the viewport and an offscreen selection anchor, oldest first.
    Rows drag_rows;
    bool quit;

    // Phi's own stderr goes to this pipe while the screen is in use.
    int own_errors_fd;
    int saved_stderr;
    Buf own_errors_in;

    Buf scratch;
    Rows block_rows;
    ToolActivity activity;
    bool job_visible;
    ToolGroup expanded[64];
    size_t expanded_count;
    // Indexed from the bottom of the last frame, like collected.
    ToolGroup tool_rows[max_dimension];
    int chat_bottom;
    int hover_row;
    bool hover_only;
    // The visible rows of the chat, bottom row first.
    Rows collected;
    // Rows of the chat below the first one kept in collected, and how many
    // to keep.
    int skip_rows;
    int keep_rows;
    // Rows passed so far while collecting, from the bottom.
    int seen_rows;
} Ui;

static void forget_heights(Ui *ui)
{
    if (ui->has_chat) {
        for (unsigned i = 0; i < ui->chat.history_count; i++) {
            ui->chat.history[i].rows = 0;
        }
    }
}

// ---- Notices ------------------------------------------------------------

static void add_notice(Ui *ui, BlockKind kind, const char *text, size_t length)
{
    if (ui->notice_count == max_notices) {
        forget_heights(ui);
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

static void add_notice_str(Ui *ui, BlockKind kind, const char *text)
{
    add_notice(ui, kind, text, strlen(text));
}

// One short-lived footer message. Replacing it never moves the transcript.
static void confirm(Ui *ui, const char *message)
{
    snprintf(ui->confirmation, sizeof ui->confirmation, "%s", message);
    ui->confirmation_until_ms = monotonic_ms() + 1800;
}

// Error lines read from a stderr pipe, without the "phi: " prefix.
static void add_error_line(void *ui, const char *line, size_t length)
{
    const char prefix[] = "phi: ";
    if (length >= sizeof prefix - 1 && memcmp(line, prefix, sizeof prefix - 1) == 0) {
        line += sizeof prefix - 1;
        length -= sizeof prefix - 1;
    }
    if (length > 0) {
        add_notice(ui, BLOCK_ERROR, line, length);
    }
}

// ---- Reading pipes ------------------------------------------------------

// Reads what fd has, then hands over each whole line. Returns false at the
// end of the input (or on an error, which is reported).
static bool read_lines(Ui *ui, int fd, Buf *pending)
{
    char chunk[16384];
    bool open = true;
    while (true) {
        ssize_t got = read(fd, chunk, sizeof chunk);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        if (got < 0) {
            report("reading from the turn failed: %s", strerror(errno));
            open = false;
            break;
        }
        if (got == 0) {
            open = false;
            break;
        }
        if (!buf_append(pending, chunk, (size_t)got)) {
            // A line this long cannot be real; drop what is held.
            buf_clear(pending);
        }
    }
    take_lines(pending, add_error_line, ui);
    if (!open && pending->length > 0) {
        add_error_line(ui, pending->data, pending->length);
        buf_clear(pending);
    }
    return open;
}

static void forget_submission(Ui *ui)
{
    buf_free(&ui->submitted.text);
    ui->submitted.token[0] = '\0';
}

static void refresh_chat(Ui *ui)
{
    if (ui->has_chat && !chat_refresh(&ui->chat)) {
        // The message is already in the notices via stderr.
        return;
    }
}

// One turn can span many response streams and tool calls. Cache the latest
// nonempty summary separately; only a new line restarts its reveal.
static void update_fragment(Ui *ui, long long now_ms)
{
    const Buf *buf = &ui->stream_reasoning;
    char line[4 * max_dimension + 1];
    fragment_summary(line, max_dimension, buf->data, buf->length);
    if (!line[0]) return;
    size_t start = buf->length;
    while (start && (unsigned char)buf->data[start - 1] <= ' ') start--;
    while (start && buf->data[start - 1] != '\n' && buf->data[start - 1] != '\r') start--;
    if (!ui->fragment[0] || ui->fragment_line != start) {
        ui->fragment_wait_ms = 0;
        if (!ui->fragment[0] && now_ms > ui->fragment_started_ms) {
            ui->fragment_wait_ms = now_ms - ui->fragment_started_ms;
        }
        ui->fragment_started_ms = now_ms;
    }
    ui->fragment_line = start;
    strcpy(ui->fragment, line);
}

static void on_event_line(Ui *ui, const char *line, size_t length)
{
    Event event;
    if (!events_decode(line, length, &event, &ui->scratch)) {
        return;
    }
    bool kept = true;
    switch (event.kind) {
    case EVENT_TEXT:
        kept = buf_append(&ui->stream_text, event.text, event.text_length);
        break;
    case EVENT_REASONING:
        kept = buf_append(&ui->stream_reasoning, event.text, event.text_length);
        if (kept && ui->theme.spinner_fragments && ui->theme.spinner_summaries) {
            update_fragment(ui, monotonic_ms());
        }
        break;
    case EVENT_REASONING_BREAK:
        if (ui->stream_reasoning.length > 0) {
            kept = buf_append_str(&ui->stream_reasoning, "\n\n");
        }
        break;
    case EVENT_STREAM_END:
        refresh_chat(ui);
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
        refresh_chat(ui);
        buf_clear(&ui->running_tool);
        kept = buf_append(&ui->running_tool, event.text, event.text_length);
        ui->tool_started_ms = monotonic_ms();
        break;
    case EVENT_TOOL_DONE:
        refresh_chat(ui);
        buf_clear(&ui->running_tool);
        break;
    case EVENT_NOTICE:
        add_notice(ui, BLOCK_NOTICE, event.text, event.text_length);
        break;
    case EVENT_RESTART:
        if (event.token[0] && !strcmp(event.token, ui->turn.sent_token)) {
            snprintf(ui->turn.restart_token, sizeof ui->turn.restart_token, "%s", event.token);
        }
        break;
    case EVENT_COMPACTING:
        refresh_chat(ui);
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

static bool turn_running(const Ui *ui)
{
    return ui->turn.working || ui->turn.sent_token[0] != '\0';
}

// Lets go of what the work in hand was doing; the next events start afresh.
static void clear_response(Ui *ui)
{
    buf_clear(&ui->stream_text);
    buf_clear(&ui->stream_reasoning);
    buf_clear(&ui->running_tool);
    ui->fragment_line = SIZE_MAX;
    ui->turn.compacting = false;
}

static void clear_live(Ui *ui)
{
    clear_response(ui);
    ui->fragment[0] = '\0';
}

// Follows the events of the chat shown (none without a chat).
static void follow_events(Ui *ui)
{
    events_tail_free(&ui->turn.events);
    char path[4200];
    path[0] = '\0';
    if (ui->has_chat && !chat_side_path(ui->chat.id, ".events", path, sizeof path)) {
        path[0] = '\0';
    }
    events_tail_init(&ui->turn.events, path);
}

static void on_events_line(void *context, const char *line, size_t length)
{
    on_event_line(context, line, length);
}

static void read_events(Ui *ui)
{
    if (!ui->has_chat) {
        return;
    }
    bool restarted = true;
    while (restarted) {
        if (!events_tail_read(&ui->turn.events, &restarted, on_events_line, ui)) {
            return;
        }
        if (restarted) {
            clear_response(ui);
        }
    }
}

static void begin_turn(Ui *ui, long long started_ms)
{
    ui->done_pending = false;
    ui->done_until_ms = 0;
    ui->turn.started_ms = started_ms;
    ui->fragment_started_ms = started_ms;
    ui->fragment_wait_ms = 0;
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

static const RunRecord *find_run(const Chat *chat, const char *token)
{
    for (size_t i = chat->run_count; i > 0; i--) {
        if (strcmp(chat->runs[i - 1].work, token) == 0) {
            return &chat->runs[i - 1];
        }
    }
    return nullptr;
}

static void restart(Ui *ui);

static bool allow_agent_restart(Ui *ui, const char *id)
{
    if (!ui->has_chat || strcmp(id, ui->chat.id) || ui->temporary || ui->chat.temporary ||
        ui->editor.text.length || ui->image_count || ui->shell.session || ui->board.open || ui->extensions.open ||
        ui->selecting_rows || ui->chord_length || ui->keys.in_paste || runner_has_queued(id)) {
        add_notice_str(ui, BLOCK_NOTICE, "automatic restart skipped to keep your session intact; use /restart when ready");
        return false;
    }
    return true;
}

static void clear_steering(Ui *ui)
{
    buf_clear(&ui->steering.text);
    buf_clear(&ui->steering.latest);
    ui->steering.inode = 0;
}

static void refresh_steering(Ui *ui)
{
    char path[4200];
    struct stat info;
    if (!chat_side_path(ui->chat.id, ".queue", path, sizeof path) || stat(path, &info) != 0 || !info.st_size) {
        clear_steering(ui);
        return;
    }
    if (ui->steering.inode == info.st_ino && ui->steering.changed.tv_sec == info.st_ctim.tv_sec &&
        ui->steering.changed.tv_nsec == info.st_ctim.tv_nsec) {
        return;
    }
    ui->steering.inode = info.st_ino;
    ui->steering.changed = info.st_ctim;
    if (!runner_pending_steering(ui->chat.id, &ui->steering.text, &ui->steering.latest)) {
        buf_clear(&ui->steering.latest);
    }
}

// Reads what the runner has done since the last look: the chat, whether
// it is at work, and its events.
static void watch_runner(Ui *ui)
{
    if (!ui->has_chat) {
        return;
    }
    size_t items = ui->chat.count;
    size_t runs = ui->chat.run_count;
    RunnerState state;
    if (!runner_state(ui->chat.id, &state)) {
        return;
    }
    refresh_chat(ui);
    bool working = state.working && state.started_ms > 0;
    if (working) {
        long long started_ms = monotonic_ms() - (wall_time_ms() - state.started_ms);
        if (!ui->turn.working) {
            begin_turn(ui, started_ms);
        }
        ui->turn.started_ms = started_ms;
        ui->turn.working = true;
        read_events(ui);
    } else if (ui->turn.working) {
        ui->turn.working = false;
        clear_live(ui);
    }
    if (!state.working && runner_has_queued(ui->chat.id)) {
        if (!ui->turn.stranded) {
            add_notice_str(ui, BLOCK_ERROR, "work is waiting without a runner; /resume runs it");
        }
        ui->turn.stranded = true;
    } else {
        ui->turn.stranded = false;
    }
    if (ui->turn.sent_token[0] != '\0') {
        const RunRecord *run = find_run(&ui->chat, ui->turn.sent_token);
        bool ended = run != nullptr;
        bool done = ended && run->outcome == RUN_DONE;
        bool lost = !ended && !state.working;
        if (done && !working) {
            // A fast final response can finish between two passes of the UI.
            read_events(ui);
            clear_live(ui);
        }
        if (ended || lost) {
            bool requested = done && !strcmp(ui->turn.restart_token, ui->turn.sent_token) &&
                             (!working || !strcmp(state.token, ui->turn.sent_token));
            ui->turn.sent_token[0] = '\0';
            ui->turn.restart_token[0] = '\0';
            if (requested && ui->build_pid < 0 && allow_agent_restart(ui, ui->chat.id)) {
                restart(ui);
                if (ui->build_pid > 0) {
                    snprintf(ui->restart_chat, sizeof ui->restart_chat, "%s", ui->chat.id);
                }
            }
        }
        if (lost && !ui->turn.stranded) {
            add_notice_str(ui, BLOCK_ERROR, "runner stopped without a result");
        }
    }
    if (!turn_running(ui)) {
        ui->turn.stops_sent = 0;
    }
    if (ui->submitted.token[0] && (ui->chat.count != ui->submitted.after_items || !state.working ||
                                   find_run(&ui->chat, ui->submitted.token))) {
        forget_submission(ui);
    }
    // Only newly observed completions get a timer, never saved history.
    if (ui->theme.done_fade && ui->chat.run_count > runs) {
        ui->done_pending = ui->chat.runs[ui->chat.run_count - 1].outcome == RUN_DONE;
        ui->done_until_ms = 0;
    }
    refresh_steering(ui);
    bool changed = ui->chat.count != items || ui->chat.run_count != runs;
    if (changed && !chat_mark_seen(ui->chat.id, (long long)ui->chat.file_bytes)) {
        // Reported; the board will just call it new.
        return;
    }
}

static bool ensure_chat(Ui *ui)
{
    if (ui->has_chat) {
        return true;
    }
    if (!agent_new_chat(&ui->chat, ui->model, ui->effort, ui->temporary)) {
        return false;
    }
    ui->has_chat = true;
    if (ui->temporary) {
        // Without the claim the chat is left for a later sweep to delete.
        ui->temporary_fd = chat_claim_temporary(ui->chat.id);
    }
    follow_events(ui);
    return true;
}

static bool start_turn(Ui *ui, WorkKind kind, const char *text, bool from_editor)
{
    if (!ensure_chat(ui)) {
        return false;
    }
    const char *images[max_prompt_images];
    size_t image_count = 0;
    if (kind != WORK_COMPACT) {
        for (size_t i = 0; i < ui->image_count; i++) {
            images[i] = ui->images[i];
        }
        image_count = ui->image_count;
    }
    Buf payload;
    buf_init(&payload, 64 * 1024 * 1024);
    if (ui->mode_owner) {
        const Extension *ext = ui->mode_owner;
        if (!from_editor || image_count) {
            add_notice_str(ui, BLOCK_ERROR, "This mode only accepts typed text. Leave the mode first.");
            return false;
        }
        Buf error;
        buf_init(&error, max_notice_bytes);
        bool valid = !ext->mode_validate || ext->mode_validate(ui->mode.state, text, &error);
        if (!valid) add_notice_str(ui, BLOCK_ERROR, error.data ? error.data : "Invalid message");
        buf_free(&error);
        if (!valid) return false;
        if (!buf_appendf(&payload, "%s\n%s\n%s", ext->command.name, ui->mode.state, text)) {
            buf_free(&payload);
            return false;
        }
        kind = WORK_EXTENSION;
    }
    Work work = {kind, payload.data ? payload.data : text, ui->model, ui->effort, images, image_count};
    bool behind = turn_running(ui);
    char token[32];
    bool offered = false;
    bool *offer = nullptr;
    if (from_editor && !behind) {
        offer = &offered;
    }
    bool sent = runner_submit(ui->chat.id, &work, token, sizeof token, offer);
    buf_free(&payload);
    if (!sent) {
        return false;
    }
    if (offered) {
        forget_submission(ui);
        ui->submitted.offset = (size_t)(text - ui->editor.text.data);
        ui->submitted.cursor = ui->editor.cursor;
        ui->submitted.text = ui->editor.text;
        buf_init(&ui->editor.text, ui->submitted.text.limit_bytes);
        ui->submitted.after_items = ui->chat.count;
        ui->submitted.image_count = image_count;
        memcpy(ui->submitted.images, ui->images, image_count * sizeof ui->images[0]);
        snprintf(ui->submitted.token, sizeof ui->submitted.token, "%s", token);
    }
    // A correction consumed in the current turn shares its run record.
    if (kind != WORK_STEER && !(kind == WORK_EXTENSION && behind)) {
        snprintf(ui->turn.sent_token, sizeof ui->turn.sent_token, "%s", token);
    }
    if (kind == WORK_STEER) {
        refresh_steering(ui);
    } else if (behind) {
        add_notice_str(ui, BLOCK_NOTICE, "queued: it goes when the work in hand is done");
    } else {
        begin_turn(ui, monotonic_ms());
    }
    if (kind != WORK_COMPACT) {
        ui->image_count = 0;
    }
    ui->scroll = 0;
    return true;
}

static void stop_turn(Ui *ui)
{
    if (ui->has_chat && runner_stop(ui->chat.id, ui->turn.sent_token)) {
        ui->turn.stops_sent++;
    }
}

// Stops chat id's work and waits (a few seconds at most) for it to end.
static void stop_and_wait(const char *id)
{
    constexpr int max_checks = 100;
    for (int check = 0; check < max_checks; check++) {
        RunnerState state;
        if (!runner_state(id, &state) || !state.working) {
            return;
        }
        // Asked once, then a second later, by force.
        if (check == 0 || check == 20) {
            bool asked = runner_stop(id, nullptr);
            (void)asked;
        }
        struct timespec pause = {0, 50 * 1000 * 1000};
        nanosleep(&pause, nullptr);
    }
    report("the work of chat %s would not stop", id);
}

// Lets go of the chat shown. A temporary one is stopped and deleted.
static void leave_chat(Ui *ui)
{
    ui->mode_owner = nullptr;
    ui->mode = (ExtensionMode){};
    forget_submission(ui);
    clear_steering(ui);
    ui->done_pending = false;
    ui->done_until_ms = 0;
    ui->expanded_count = 0;
    ui->image_count = 0;
    if (!ui->has_chat) {
        return;
    }
    char id[32];
    snprintf(id, sizeof id, "%s", ui->chat.id);
    bool temporary = ui->chat.temporary;
    bool marked = chat_mark_seen(id, (long long)ui->chat.file_bytes);
    (void)marked;
    chat_close(&ui->chat);
    ui->has_chat = false;
    ui->turn.working = false;
    ui->turn.sent_token[0] = '\0';
    ui->turn.stranded = false;
    ui->turn.restart_token[0] = '\0';
    ui->turn.stops_sent = 0;
    clear_live(ui);
    follow_events(ui);
    ui->notice_count = 0;
    ui->confirmation_until_ms = 0;
    ui->input_tokens = 0;
    ui->cached_tokens = 0;
    ui->scroll = 0;
    if (!temporary) {
        return;
    }
    // Nothing queued may start once the work in hand is stopped.
    char queue[4200];
    if (chat_side_path(id, ".queue", queue, sizeof queue) && unlink(queue) != 0 && errno != ENOENT) {
        report("remove %s: %s", queue, strerror(errno));
    }
    stop_and_wait(id);
    bool deleted = chat_delete(id);
    (void)deleted;
    if (ui->temporary_fd >= 0) {
        close(ui->temporary_fd);
        ui->temporary_fd = -1;
    }
}

static void welcome_again(Ui *ui);

// Shows chat id, leaving the one shown.
static bool switch_chat(Ui *ui, const char *id)
{
    leave_chat(ui);
    if (!chat_open(&ui->chat, id)) {
        return false;
    }
    ui->has_chat = true;
    chat_check_images(&ui->chat);
    snprintf(ui->model, sizeof ui->model, "%s", ui->chat.model.data);
    snprintf(ui->effort, sizeof ui->effort, "%s", ui->chat.effort.data);
    follow_events(ui);
    welcome_again(ui);
    // A chat that has begun shows the welcome only if the theme keeps it.
    if (ui->chat.count > 0 && !ui->theme.welcome_keep) {
        ui->welcome_gone = true;
    }
    screen_invalidate(&ui->screen);
    bool marked = chat_mark_seen(id, (long long)ui->chat.file_bytes);
    (void)marked;
    return true;
}

// "Baked for 12s · 14:03", as the theme says, for work that ended well.
static void format_done_line(const Ui *ui, const RunRecord *run, char *line, size_t size)
{
    const ThemeList *words = &ui->theme.done_words;
    char duration[64];
    format_duration(run->ended_ms - run->started_ms, duration, sizeof duration);
    // With no words, the line is just the time.
    snprintf(line, size, "%s", duration);
    if (words->count > 0) {
        long long pick = run->ended_ms % words->count;
        if (pick < 0) {
            pick = -pick;
        }
        const char *word = theme_text(&ui->theme, words->items[pick]);
        snprintf(line, size, "%s for %s", word, duration);
    }
    if (ui->theme.done_clock) {
        time_t ended = (time_t)(run->ended_ms / 1000);
        struct tm local;
        char clock[32];
        if (localtime_r(&ended, &local) != nullptr && strftime(clock, sizeof clock, "%H:%M", &local) > 0) {
            size_t used = strlen(line);
            snprintf(line + used, size - used, " · %s", clock);
        }
    }
}

// ---- Commands -----------------------------------------------------------

static const char help_keys[] =
    "Enter sends; Esc before output takes the prompt back. Shift-Enter or Ctrl-J starts a new line.\n"
    "Esc enters normal mode; there, Esc stops a turn.\n"
    "Ctrl-V in insert mode pastes text or an image path (Wayland, wl-paste).\n"
    "Click a summary or expanded title to toggle that group. Ctrl-O toggles all tools.\n"
    "Enter while working steers. Up on empty edits pending steering. /queue waits. @ completes paths.\n"
    "Drag to copy transcript text; /copy copies the last answer as Markdown.\n"
    "Ctrl-C stops a turn, or clears the prompt; Ctrl-D on an empty prompt quits.\n"
    "Normal mode: Ctrl-U / Ctrl-D scroll half a page, Ctrl-E / Ctrl-Y a line; PageUp / PageDown and the mouse wheel too.\n"
    "v and V select (by character, by line); text objects (iw, i\", a( ...) and . work as in Vim.\n"
    "Ctrl-V in normal mode selects a block. I/A insert across rows on Esc. R overwrites; Backspace restores.\n"
    "Try /bind <C-b> /board or /bind normal <Space>a ggVG. Scopes: chat, normal, insert, visual, replace, board, term.\n"
    "Macros use <Esc> <CR> <C-j> <Tab> <BS> <Space> <lt> and arrow keys. /unbind <C-b> restores the default.\n"
    "Typing / offers the commands: Tab takes one, Up and Down (or Ctrl-N, Ctrl-P) choose.\n"
    "/board: / search, r rename, Space fold, s star. /term: Ctrl-\\ hides the shell, exit closes it.\n"
    "Quitting leaves work going in the background; /board, phi board or phi --resume ID come back to it.\n";

// The keys, then every command with what it does.
static void show_help(Ui *ui)
{
    char text[2048];
    size_t used = (size_t)snprintf(text, sizeof text, "%s", help_keys);
    const Command *command;
    for (size_t i = 0; used < sizeof text && (command = command_at(i)); i++) {
        char name[64];
        snprintf(name, sizeof name, "%s %s", command->name, command->argument);
        used += (size_t)snprintf(text + used, sizeof text - used, "\n%-15s %s", name, command->description);
    }
    add_notice_str(ui, BLOCK_NOTICE, text);
}

// The word after a command, trimmed, or "" if there is none.
static const char *command_argument(char *text)
{
    char *space = strchr(text, ' ');
    if (space == nullptr) {
        return "";
    }
    char *argument = space;
    while (*argument == ' ') {
        argument++;
    }
    size_t length = strlen(argument);
    while (length > 0 && (argument[length - 1] == ' ' || argument[length - 1] == '\n')) {
        length--;
    }
    argument[length] = '\0';
    return argument;
}

static bool command_is(const char *text, const char *name)
{
    size_t length = strlen(name);
    return strncmp(text, name, length) == 0 && (text[length] == '\0' || text[length] == ' ');
}

// Says when the model, or its effort level, is not in the server's list.
// It is still sent: the list may be old, and the server has the last word.
static void warn_unlisted(Ui *ui)
{
    if (!ui->has_server_models || strncmp(ui->model, "local:", 6) == 0) {
        return;
    }
    char message[512];
    const Model *model = models_find(&ui->models, ui->model);
    if (model == nullptr) {
        snprintf(message, sizeof message, "%s is not in the server's model list", ui->model);
        add_notice_str(ui, BLOCK_ERROR, message);
        return;
    }
    for (int i = 0; i < model->effort_count; i++) {
        if (strcmp(model->efforts[i], ui->effort) == 0) {
            return;
        }
    }
    snprintf(message, sizeof message, "%s does not list effort %s", ui->model, ui->effort);
    add_notice_str(ui, BLOCK_ERROR, message);
}

static void set_setting(Ui *ui, char *setting, size_t size, const char *value, const char *what)
{
    char message[512];
    if (value[0] == '\0') {
        snprintf(message, sizeof message, "%s · %s", what, setting);
        confirm(ui, message);
        return;
    }
    if (strlen(value) >= size) {
        add_notice_str(ui, BLOCK_ERROR, "that name is too long");
        return;
    }
    snprintf(setting, size, "%s", value);
    snprintf(message, sizeof message, "%s · %s", what, setting);
    confirm(ui, message);
    warn_unlisted(ui);
}

static void welcome_again(Ui *ui)
{
    ui->welcome_gone = !ui->theme.welcome;
    ui->welcome_leaving_ms = 0;
    ui->welcome_slide_ms = 0;
    ui->welcome_was_alone = false;
    long long now_ms = monotonic_ms();
    ui->welcome_open_ms = now_ms;
    mascot_start(&ui->mascot, &ui->theme, now_ms, (uint32_t)now_ms);
}

// "/theme" names the themes there are; "/theme NAME" changes to one, and
// keeps it for next time.
static void theme_command(Ui *ui, const char *name)
{
    if (name[0] == '\0') {
        Buf names;
        buf_init(&names, 64 * 1024);
        Buf message;
        buf_init(&message, 64 * 1024);
        bool ok = theme_list(&names) && buf_appendf(&message, "theme %s; there are:", ui->theme_name);
        size_t start = 0;
        while (ok && start < names.length) {
            size_t end = buf_line_end(&names, start);
            ok = buf_appendf(&message, " %.*s", (int)(end - start), names.data + start);
            start = end + 1;
        }
        if (ok) {
            add_notice_str(ui, BLOCK_NOTICE, message.data);
        }
        buf_free(&message);
        buf_free(&names);
        return;
    }
    // Load it first, so a broken theme leaves the current one in place.
    Theme next;
    if (!theme_load_named(&next, name)) {
        return;
    }
    if (!theme_select(name)) {
        theme_free(&next);
        return;
    }
    theme_free(&ui->theme);
    ui->theme = next;
    ui->done_pending = false;
    ui->done_until_ms = 0;
    forget_heights(ui);
    ui->expanded_count = 0;
    snprintf(ui->theme_name, sizeof ui->theme_name, "%s", name);
    bool chat_empty = !ui->has_chat || ui->chat.count == 0;
    welcome_again(ui);
    if (!chat_empty && !ui->theme.welcome_keep) {
        ui->welcome_gone = true;
    }
    screen_invalidate(&ui->screen);
    char message[128];
    snprintf(message, sizeof message, "theme · %s", name);
    confirm(ui, message);
}

static void add_attachment(Ui *ui, const char *path, bool video)
{
    if (path[0] == '\0') {
        add_notice_str(ui, BLOCK_ERROR, video ? "usage: /video FILE" : "usage: /image FILE");
        return;
    }
    if (ui->image_count == max_prompt_images) {
        add_notice_str(ui, BLOCK_ERROR, "no more attachments fit in one prompt");
        return;
    }
    char expanded[PATH_MAX];
    const char *home = getenv("HOME");
    if (video && !strncmp(path, "~/", 2) && home) {
        int n = snprintf(expanded, sizeof expanded, "%s%s", home, path + 1);
        if (n < 0 || (size_t)n >= sizeof expanded) {
            add_notice_str(ui, BLOCK_ERROR, "that path is too long");
            return;
        }
        path = expanded;
    }
    if (!video && !chat_file_is_image(path)) {
        add_notice_str(ui, BLOCK_ERROR, "that is not a PNG, JPEG, GIF or WebP image");
        return;
    }
    // The runner works elsewhere, so it gets the full path.
    char full[PATH_MAX];
    if (realpath(path, full) == nullptr) {
        char message[512];
        snprintf(message, sizeof message, "%.400s: %s", path, strerror(errno));
        add_notice_str(ui, BLOCK_ERROR, message);
        return;
    }
    if ((video && !video_tag_path(full, sizeof full)) || strlen(full) >= sizeof ui->images[0]) {
        add_notice_str(ui, BLOCK_ERROR, "that path is too long");
        return;
    }
    snprintf(ui->images[ui->image_count], sizeof ui->images[0], "%s", full);
    ui->image_count++;
}

static void copy_to_clipboard(Ui *ui, const char *text, size_t length)
{
    ui->confirmation_until_ms = 0;
    if (!clipboard_copy(text, length)) {
        add_notice_str(ui, BLOCK_ERROR, "could not copy with wl-copy");
        return;
    }
    size_t chars = 0;
    for (size_t i = 0; i < length; i++) {
        if ((text[i] & 0xc0) != 0x80) {
            chars++;
        }
    }
    const char *unit = "chars";
    if (chars == 1) {
        unit = "char";
    }
    char message[64];
    snprintf(message, sizeof message, "copied %zu %s", chars, unit);
    confirm(ui, message);
}

static void copy_answer(Ui *ui)
{
    ToolActivity activity = {0};
    for (size_t i = ui->chat.count; ui->has_chat && i > 0; i--) {
        Block block;
        if (transcript_block(&ui->chat, i - 1, &ui->theme, &block, &ui->scratch, &activity) &&
            block.kind == BLOCK_ANSWER) {
            copy_to_clipboard(ui, block.text, block.length);
            return;
        }
    }
    add_notice_str(ui, BLOCK_NOTICE, "no answer to copy yet");
}

static void branch_chat(Ui *ui, const char *argument)
{
    if (!ui->has_chat || ui->temporary) {
        add_notice_str(ui, BLOCK_ERROR, "branch needs a saved chat");
        return;
    }
    size_t back = 0;
    if (*argument != '\0') {
        char *end;
        errno = 0;
        back = strtoul(argument, &end, 10);
        if (errno != 0 || *end != '\0' || *argument == '-') {
            add_notice_str(ui, BLOCK_ERROR, "usage: /branch [number of prompts to go back]");
            return;
        }
    }
    if (turn_running(ui) && back == 0) {
        add_notice_str(ui, BLOCK_NOTICE, "still working; /branch 1 branches before the latest prompt");
        return;
    }
    char parent[32];
    snprintf(parent, sizeof parent, "%s", ui->chat.id);
    char id[32];
    if (chat_branch(&ui->chat, back, id) && switch_chat(ui, id)) {
        char line[128];
        snprintf(line, sizeof line, "branched from %s · %s", parent, id);
        add_notice_str(ui, BLOCK_NOTICE, line);
    }
}

static void new_chat(Ui *ui)
{
    char left[32];
    left[0] = '\0';
    if (ui->has_chat && !ui->chat.temporary && turn_running(ui)) {
        snprintf(left, sizeof left, "%s", ui->chat.id);
    }
    leave_chat(ui);
    welcome_again(ui);
    if (left[0] != '\0') {
        char message[256];
        snprintf(message, sizeof message, "chat %s goes on in the background; /board shows it", left);
        add_notice_str(ui, BLOCK_NOTICE, message);
    }
}

static const char *extension_status(const ExtensionEntry *entry)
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

static void extensions_command(Ui *ui, const char *argument)
{
    ExtensionView *view = &ui->extensions;
    if (!extensions_list(&view->list, exe_path)) {
        add_notice_str(ui, BLOCK_ERROR, "cannot read extensions or phi.config");
        return;
    }
    view->selected = 0;
    view->offset = 0;
    view->details = false;
    if (!*argument) {
        view->open = true;
        return;
    }
    bool disable = command_is(argument, "disable");
    bool info = command_is(argument, "info");
    const char *name = strchr(argument, ' ');
    if (name == nullptr || (!info && !disable && !command_is(argument, "enable"))) {
        add_notice_str(ui, BLOCK_ERROR, "usage: /extensions [enable|disable|info NAME]");
        return;
    }
    name += strspn(name, " ");
    for (size_t i = 0; i < view->list.count; i++) {
        ExtensionEntry *entry = &view->list.entries[i];
        if (strcmp(entry->name, name) != 0) {
            continue;
        }
        if (info) {
            view->selected = i;
            view->details = true;
            view->open = true;
        } else if (!entry->installed) {
            add_notice_str(ui, BLOCK_ERROR, "extension source not found beside this binary");
        } else if (!extension_disable(entry, disable)) {
            add_notice_str(ui, BLOCK_ERROR, "could not update phi.config");
        } else {
            char message[384];
            snprintf(message, sizeof message, "%s · %s", name, extension_status(entry));
            add_notice_str(ui, BLOCK_NOTICE, message);
        }
        return;
    }
    add_notice_str(ui, BLOCK_ERROR, "unknown extension; /extensions lists installed extensions");
}

static void extensions_key(Ui *ui, const Key *key)
{
    ExtensionView *view = &ui->extensions;
    if (key->kind == KEY_CONTROL && key->letter == 'l') {
        screen_invalidate(&ui->screen);
        return;
    }
    uint32_t ch = 0;
    if (key->kind == KEY_CHARACTER) {
        ch = key->codepoint;
    }
    if (key->kind == KEY_ESCAPE || ch == 'q' || (key->kind == KEY_CONTROL && key->letter == 'c')) {
        if (view->details) {
            view->details = false;
        } else {
            view->open = false;
        }
        return;
    }
    if (!view->list.count) {
        return;
    }
    ExtensionEntry *entry = &view->list.entries[view->selected];
    if (ch == ' ') {
        if (entry->installed && !extension_disable(entry, !entry->disabled)) {
            view->open = false;
            add_notice_str(ui, BLOCK_ERROR, "could not update phi.config");
        }
        return;
    }
    if (key->kind == KEY_ENTER) {
        view->details = !view->details;
        view->offset = 0;
        return;
    }
    size_t *index = &view->selected;
    size_t count = view->list.count;
    if (view->details) {
        if (entry->active == nullptr) {
            return;
        }
        index = &view->offset;
        count = entry->active->tool_count;
    }
    if ((ch == 'j' || key->kind == KEY_DOWN || key->kind == KEY_WHEEL_DOWN) && *index + 1 < count) {
        (*index)++;
    } else if ((ch == 'k' || key->kind == KEY_UP || key->kind == KEY_WHEEL_UP) && *index > 0) {
        (*index)--;
    }
}

static void open_board(Ui *ui);
static void close_board(Ui *ui);

static void run_command(Ui *ui, char *text)
{
    const char *argument = command_argument(text);
    if (command_is(text, "/bind") || command_is(text, "/unbind")) {
        Buf notice;
        buf_init(&notice, max_bindings * max_binding_bytes);
        bool ok = bindings_command(&ui->bindings, argument, command_is(text, "/unbind"), &notice);
        BlockKind kind = BLOCK_NOTICE;
        if (!ok) {
            kind = BLOCK_ERROR;
        }
        for (size_t at = 0; at < notice.length;) {
            size_t end = buf_line_end(&notice, at);
            while (end < notice.length && end - at + max_binding_bytes < max_notice_bytes) {
                end = buf_line_end(&notice, end + 1);
            }
            add_notice(ui, kind, notice.data + at, end - at);
            at = end + 1;
        }
        buf_free(&notice);
    } else if (command_is(text, "/queue")) {
        if (*argument) {
            // A shortcut must not send images attached to the draft.
            size_t images = ui->image_count;
            ui->image_count = 0;
            start_turn(ui, WORK_PROMPT, argument, false);
            ui->image_count = images;
        } else {
            add_notice_str(ui, BLOCK_ERROR, "usage: /queue TEXT");
        }
    } else if (command_is(text, "/quit")) {
        ui->quit = true;
    } else if (command_is(text, "/help")) {
        show_help(ui);
    } else if (command_is(text, "/copy")) {
        copy_answer(ui);
    } else if (command_is(text, "/branch")) {
        branch_chat(ui, argument);
    } else if (command_is(text, "/model")) {
        set_setting(ui, ui->model, sizeof ui->model, argument, "model");
    } else if (command_is(text, "/effort")) {
        set_setting(ui, ui->effort, sizeof ui->effort, argument, "effort");
    } else if (command_is(text, "/theme")) {
        theme_command(ui, argument);
    } else if (command_is(text, "/compact")) {
        if (!ui->has_chat || ui->chat.count == ui->chat.context_start) {
            add_notice_str(ui, BLOCK_NOTICE, "there is nothing to compact yet");
            return;
        }
        start_turn(ui, WORK_COMPACT, argument, false);
    } else if (command_is(text, "/new")) {
        new_chat(ui);
    } else if (command_is(text, "/extensions")) {
        extensions_command(ui, argument);
    } else if (command_is(text, "/term")) {
        const char *cwd = nullptr;
        if (ui->has_chat) {
            cwd = ui->chat.cwd.data;
        }
        const char *error = shell_toggle(&ui->shell, &ui->screen, cwd);
        if (error != nullptr) {
            add_notice_str(ui, BLOCK_ERROR, error);
        }
    } else if (command_is(text, "/board")) {
        if (ui->temporary) {
            add_notice_str(ui, BLOCK_ERROR, "a temporary chat stays on its own; quitting ends it");
            return;
        }
        open_board(ui);
    } else if (command_is(text, "/restart")) {
        restart(ui);
    } else if (command_is(text, "/resume")) {
        if (!ui->has_chat || !runner_resume(ui->chat.id)) {
            add_notice_str(ui, BLOCK_ERROR, "no pending work resumed");
        }
    } else if (command_is(text, "/image")) {
        add_attachment(ui, argument, false);
    } else if (command_is(text, "/video")) {
        add_attachment(ui, argument, true);
    } else {
        const Extension *ext;
        for (size_t i = 0; (ext = extensions_command_at(i)); i++) {
            if (!command_is(text, ext->command.name)) continue;
            if (!ensure_chat(ui)) return;
            Buf notice;
            buf_init(&notice, 32 * 1024);
            bool ok;
            if (ext->mode_command && ext->mode_run) {
                ExtensionMode next = ui->mode;
                if (ui->mode_owner && ui->mode_owner != ext) {
                    ok = false;
                    if (!buf_append_str(&notice, "Leave the current mode first.")) report("notice failed");
                } else {
                    ok = ext->mode_command(&ui->chat, argument, &next, &notice) && !strchr(next.state, '\n');
                    if (ok) {
                        ui->mode_owner = next.label[0] ? ext : nullptr;
                        ui->mode = next;
                    }
                }
            } else {
                ok = ext->command_run(&ui->chat, argument, &notice);
            }
            add_notice_str(ui, ok ? BLOCK_NOTICE : BLOCK_ERROR, notice.data ? notice.data : "Extension command failed");
            buf_free(&notice);
            return;
        }
        add_notice_str(ui, BLOCK_ERROR, "unknown command; /help lists them");
    }
}

static void submit(Ui *ui)
{
    Buf *text = &ui->editor.text;
    // Ignore a prompt of only spaces and line breaks.
    size_t start = 0;
    while (start < text->length && (text->data[start] == ' ' || text->data[start] == '\n')) {
        start++;
    }
    if (start == text->length) {
        return;
    }
    // An absolute path such as /tmp/phi-clipboard-.../image.png is a prompt.
    const char *first = text->data + start;
    bool queue = command_is(first, "/queue");
    if (!queue && *first == '/' && strcspn(first + 1, "/.") >= strcspn(first + 1, " \t\n")) {
        char command[4096];
        snprintf(command, sizeof command, "%s", text->data + start);
        editor_clear(&ui->editor);
        run_command(ui, command);
        return;
    }
    const char *prompt = text->data;
    WorkKind kind = WORK_PROMPT;
    if (queue) {
        prompt = first + strlen("/queue");
        prompt += strspn(prompt, " \t\n");
        if (*prompt == '\0') {
            add_notice_str(ui, BLOCK_ERROR, "usage: /queue TEXT");
            return;
        }
    } else if (turn_running(ui) && ui->image_count == 0 && ui->turn.stops_sent == 0) {
        kind = WORK_STEER;
    }
    if (start_turn(ui, kind, prompt, true)) {
        editor_clear(&ui->editor);
    }
}

// ---- Keys ---------------------------------------------------------------

static void scroll_by(Ui *ui, int rows)
{
    ui->scroll += rows;
    if (ui->scroll < 0) {
        ui->scroll = 0;
    }
    // The upper limit is applied when the chat is drawn.
}

// ---- Completion ---------------------------------------------------------

static void update_completion(Ui *ui)
{
    Editor *editor = &ui->editor;
    const char *text = editor->text.data;
    if (text == nullptr) {
        text = "";
    }
    const char *cwd = ".";
    if (ui->has_chat) {
        cwd = ui->chat.cwd.data;
    }
    complete(text, editor->text.length, editor->cursor, &ui->models, ui->model, cwd, &ui->completion);
    if (ui->mode_owner && ui->mode_owner->mode_complete && editor->cursor == editor->text.length) {
        ui->mode_owner->mode_complete(ui->mode.state, text, &ui->completion);
    }
    ui->completion_selected = 0;
}

static bool can_edit_steering(const Ui *ui)
{
    return ui->steering.latest.length && !ui->editor.text.length && !ui->image_count &&
           !ui->mode_owner && ui->editor.mode == MODE_INSERT;
}

static void edit_steering(Ui *ui)
{
    Buf draft;
    buf_init(&draft, ui->editor.text.limit_bytes);
    if (runner_recall_steering(ui->chat.id, ui->steering.latest.data, &draft)) {
        editor_clear(&ui->editor);
        buf_free(&ui->editor.text);
        ui->editor.text = draft;
        ui->editor.cursor = draft.length;
        ui->scroll = 0;
        update_completion(ui);
    } else {
        buf_free(&draft);
        confirm(ui, "Steering could not be taken back");
    }
    refresh_steering(ui);
}

static bool undo_send(Ui *ui, const Key *key)
{
    if (!ui->submitted.token[0] || ui->editor.text.length || ui->image_count ||
        ui->board.open || ui->extensions.open || ui->shell.open) {
        return false;
    }
    if (key->kind != KEY_ESCAPE && !(key->kind == KEY_CONTROL && key->letter == 'c')) {
        return false;
    }
    // Reasoning summaries only count as visible output in themes showing them.
    if ((ui->theme.thinking || (ui->theme.spinner_fragments && ui->theme.spinner_summaries)) &&
        ui->stream_reasoning.length) {
        return false;
    }
    if (!runner_retract(ui->chat.id, ui->submitted.token)) {
        return false;
    }
    ui->turn.sent_token[0] = '\0';
    ui->turn.working = false;
    clear_live(ui);
    editor_clear(&ui->editor);
    buf_free(&ui->editor.text);
    ui->editor.text = ui->submitted.text;
    ui->submitted.text = (Buf){};
    ui->editor.cursor = ui->submitted.cursor;
    ui->image_count = ui->submitted.image_count;
    memcpy(ui->images, ui->submitted.images, ui->image_count * sizeof ui->images[0]);
    forget_submission(ui);
    ui->hover_only = false;
    update_completion(ui);
    return true;
}

// The word being completed, as typed.
static bool word_is(const Ui *ui, const char *candidate)
{
    const Completion *completion = &ui->completion;
    size_t length = completion->end - completion->start;
    return strlen(candidate) == length && memcmp(ui->editor.text.data + completion->start, candidate, length) == 0;
}

static bool menu_open(const Ui *ui)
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
    return !(completion->count == 1 && word_is(ui, completion->items[0].text));
}

static void accept_completion(Ui *ui)
{
    const Completion *completion = &ui->completion;
    const Candidate *chosen = &completion->items[ui->completion_selected];
    editor_replace(&ui->editor, completion->start, completion->end, chosen->text, strlen(chosen->text));
    update_completion(ui);
}

// Keys the open menu takes: Tab takes the chosen one; Up and Down choose;
// Enter takes it and sends, if it finishes the command.
static bool menu_key(Ui *ui, const Key *key)
{
    int count = ui->completion.count;
    bool next = key->kind == KEY_DOWN || (key->kind == KEY_CONTROL && key->letter == 'n');
    bool previous = key->kind == KEY_UP || (key->kind == KEY_CONTROL && key->letter == 'p');
    if (next) {
        ui->completion_selected = (ui->completion_selected + 1) % count;
        return true;
    }
    if (previous) {
        ui->completion_selected = (ui->completion_selected + count - 1) % count;
        return true;
    }
    if (key->kind == KEY_TAB) {
        accept_completion(ui);
        return true;
    }
    if (key->kind != KEY_ENTER) {
        return false;
    }
    const Candidate *chosen = &ui->completion.items[ui->completion_selected];
    if (word_is(ui, chosen->text)) {
        // Already there: Enter sends as usual.
        return false;
    }
    size_t length = strlen(chosen->text);
    // A folder, or a command waiting for its argument, is not finished.
    bool mention = ui->completion.start > 0 && ui->editor.text.data[ui->completion.start - 1] == '@';
    bool finished = !mention && chosen->final && !(length > 0 && chosen->text[length - 1] == ' ');
    accept_completion(ui);
    if (finished) {
        submit(ui);
        update_completion(ui);
    }
    return true;
}

static bool board_key(Ui *ui, const Key *key);

static ToolGroup tool_at_row(const Ui *ui, int row)
{
    int index = ui->chat_bottom - row;
    if (row < ui->view_top || row >= ui->view_top + ui->view_rows || index < 0 || index >= ui->collected.count ||
        ui->extensions.open || ui->board.open || ui->shell.open || menu_open(ui)) {
        return (ToolGroup){0};
    }
    return ui->tool_rows[index];
}

// The anchor moves with the transcript; the other end stays under the mouse.
static void end_drag(Ui *ui)
{
    ui->selecting_rows = false;
    ui->drag_direction = 0;
    rows_free(&ui->drag_rows);
}

static bool dragging_rows(const Ui *ui)
{
    return ui->selecting_rows && (ui->select_from != ui->select_to || ui->drag_direction != 0);
}

// Offscreen positions can be negative. Rows are stacked in the order
// they left the screen, so the one next to the viewport is always last.
static Cell selection_cell(const Ui *ui, int position)
{
    int width = ui->screen.columns;
    int top = ui->view_top * width;
    int bottom = top + ui->view_rows * width;
    int row = ui->drag_rows.count - 1;
    if (position < top) {
        int distance = top - 1 - position;
        return rows_at(&ui->drag_rows, row - distance / width)[width - 1 - distance % width];
    }
    if (position >= bottom) {
        int distance = position - bottom;
        return rows_at(&ui->drag_rows, row - distance / width)[distance % width];
    }
    return ui->screen.back[position];
}

static void selection_bounds(const Ui *ui, int *first, int *last)
{
    *first = ui->select_from;
    *last = ui->select_to;
    if (*first > *last) {
        *first = ui->select_to;
        *last = ui->select_from;
    }
    if (*first % ui->screen.columns != 0 && selection_cell(ui, *first).width == 0) {
        (*first)--;
    }
}

static void copy_selection(Ui *ui)
{
    int first, last;
    selection_bounds(ui, &first, &last);
    Buf *text = &ui->scratch;
    buf_clear(text);
    bool ok = true;
    size_t keep = 0;
    for (int i = first; ok && i <= last; i++) {
        if (i > first && i % ui->screen.columns == 0) {
            text->length = keep;
            ok = buf_append_str(text, "\n");
            keep = text->length;
        }
        Cell cell = selection_cell(ui, i);
        if (cell.width > 0) {
            char bytes[4];
            size_t n = utf8_encode(cell.codepoint, bytes);
            ok = ok && buf_append(text, bytes, n);
            if (cell.codepoint != ' ') {
                keep = text->length;
            }
        }
    }
    if (!ok) {
        add_notice_str(ui, BLOCK_ERROR, "could not collect selected text");
    } else if (keep > 0) {
        copy_to_clipboard(ui, text->data, keep);
    }
}

static bool dispatch_key(Ui *ui, const Key *key)
{
    if (undo_send(ui, key)) {
        return true;
    }
    if (key->kind == KEY_HOVER) {
        // Motion with no buttons down also ends a drag whose release
        // was lost outside the terminal. Never copy on a guessed release.
        if (ui->selecting_rows) {
            end_drag(ui);
            ui->hover_only = false;
        }
        ui->hover_row = key->row;
        return true;
    }
    ui->hover_only = false;
    ui->hover_row = -1;
    if (ui->shell.open) {
        if (key->kind == KEY_CONTROL && key->letter == '\\') {
            ui->shell.open = false;
        } else if (!shell_key(&ui->shell, key, &ui->keys.paste)) {
            ui->shell.open = false;
            add_notice_str(ui, BLOCK_ERROR, "terminal input buffer full");
        }
        return true;
    }
    if (ui->extensions.open) {
        extensions_key(ui, key);
        return true;
    }
    if (ui->board.open) {
        return board_key(ui, key);
    }
    if (key->kind == KEY_CLICK || key->kind == KEY_DRAG || key->kind == KEY_RELEASE) {
        if (key->kind == KEY_CLICK) {
            end_drag(ui);
            ui->selecting_rows = key->row >= ui->view_top && key->row < ui->view_top + ui->view_rows &&
                                 key->row < ui->screen.rows &&
                                 key->column < ui->screen.columns;
            ui->select_from = key->row * ui->screen.columns + key->column;
        }
        if (!ui->selecting_rows) {
            return true;
        }
        ui->select_to = key->row * ui->screen.columns + key->column;
        if (ui->select_to < ui->view_top * ui->screen.columns) {
            ui->select_to = ui->view_top * ui->screen.columns;
        }
        if (ui->select_to >= (ui->view_top + ui->view_rows) * ui->screen.columns) {
            ui->select_to = (ui->view_top + ui->view_rows) * ui->screen.columns - 1;
        }
        if (key->kind != KEY_RELEASE) {
            int direction = 0;
            if (ui->select_from != ui->select_to && !menu_open(ui)) {
                if (key->row <= ui->view_top) {
                    direction = 1;
                } else if (key->row >= ui->view_top + ui->view_rows - 1) {
                    direction = -1;
                }
            }
            if (direction != ui->drag_direction) {
                ui->drag_direction = direction;
                ui->drag_next_ms = monotonic_ms() + drag_edge_delay_ms;
            }
            return true;
        }
        if (ui->select_from != ui->select_to) {
            copy_selection(ui);
            end_drag(ui);
            return true;
        }
        end_drag(ui);
        ui->hover_row = key->row;
        ToolGroup group = tool_at_row(ui, key->row);
        if (group.end == 0) {
            return true;
        }
        forget_heights(ui);
        for (size_t i = 0; i < ui->expanded_count; i++) {
            if (ui->expanded[i].first == group.first) {
                ui->expanded_count--;
                ui->expanded[i] = ui->expanded[ui->expanded_count];
                return true;
            }
        }
        if (ui->expanded_count == sizeof ui->expanded / sizeof ui->expanded[0]) {
            add_notice_str(ui, BLOCK_NOTICE, "close a group or use Ctrl-O to expand all");
        } else {
            ui->expanded[ui->expanded_count] = group;
            ui->expanded_count++;
        }
        return true;
    }
    if (key->kind == KEY_ESCAPE && ui->editor.mode == MODE_NORMAL && turn_running(ui)) {
        stop_turn(ui);
        return true;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'o') {
        ui->expanded_count = 0;
        ui->theme.tool_compact = !ui->theme.tool_compact;
        forget_heights(ui);
        return true;
    }
    int half_page = ui->view_rows / 2;
    if (half_page < 1) {
        half_page = 1;
    }
    bool normal = ui->editor.mode != MODE_INSERT && ui->editor.mode != MODE_REPLACE &&
                  ui->editor.pending == '\0' && ui->editor.operator_key == '\0';
    // Ctrl-C leaves visual mode, as Esc does.
    size_t selection_start = 0;
    size_t selection_end = 0;
    bool selecting = editor_selection(&ui->editor, &selection_start, &selection_end);
    if (key->kind == KEY_CONTROL && key->letter == 'c' && selecting) {
        Key escape = {.kind = KEY_ESCAPE};
        EditorResult result = editor_key(&ui->editor, &escape);
        (void)result;
        return true;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'c') {
        if (turn_running(ui)) {
            stop_turn(ui);
        } else if (ui->editor.text.length > 0 || ui->image_count > 0) {
            ui->image_count = 0;
            editor_clear(&ui->editor);
            update_completion(ui);
        } else {
            ui->quit = true;
        }
        return true;
    }
    // Quitting leaves the work going in the background.
    if (key->kind == KEY_CONTROL && key->letter == 'd' && !normal) {
        if (ui->editor.text.length == 0) {
            ui->quit = true;
        }
        return true;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'l') {
        screen_invalidate(&ui->screen);
        return true;
    }
    if (key->kind == KEY_WHEEL_UP) {
        scroll_by(ui, ui->theme.scroll_lines);
        return true;
    }
    if (key->kind == KEY_WHEEL_DOWN) {
        scroll_by(ui, -ui->theme.scroll_lines);
        return true;
    }
    if (key->kind == KEY_PAGE_UP) {
        scroll_by(ui, ui->view_rows - 1);
        return true;
    }
    if (key->kind == KEY_PAGE_DOWN) {
        scroll_by(ui, -(ui->view_rows - 1));
        return true;
    }
    if (key->kind == KEY_CONTROL && normal) {
        if (key->letter == 'u') {
            scroll_by(ui, half_page);
            return true;
        }
        if (key->letter == 'd') {
            scroll_by(ui, -half_page);
            return true;
        }
        if (key->letter == 'y') {
            scroll_by(ui, 1);
            return true;
        }
        if (key->letter == 'e') {
            scroll_by(ui, -1);
            return true;
        }
        if (key->letter == 'b') {
            scroll_by(ui, ui->view_rows - 1);
            return true;
        }
        if (key->letter == 'f') {
            scroll_by(ui, -(ui->view_rows - 1));
            return true;
        }
    }
    if (key->kind == KEY_UP && can_edit_steering(ui) && !menu_open(ui)) {
        edit_steering(ui);
        return true;
    }
    if (menu_open(ui) && menu_key(ui, key)) {
        return true;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'v' &&
        (ui->editor.mode == MODE_INSERT || ui->editor.mode == MODE_REPLACE)) {
        const char *error = clipboard_paste(&ui->editor);
        if (error != nullptr) {
            add_notice_str(ui, BLOCK_ERROR, error);
        }
        update_completion(ui);
        return true;
    }
    if (key->kind == KEY_PASTE) {
        editor_paste(&ui->editor, ui->keys.paste.data, ui->keys.paste.length);
        update_completion(ui);
        return true;
    }
    if (editor_key(&ui->editor, key) == EDIT_SUBMIT) {
        submit(ui);
    }
    update_completion(ui);
    return true;
}

// Delayed keys and macro expansions go straight to dispatch, not back
// through the matcher. A binding cannot accidentally call itself.
static bool flush_chord(Ui *ui)
{
    size_t count = ui->chord_length;
    ui->chord_length = 0;
    for (size_t i = 0; i < count && !ui->quit; i++) {
        if (!dispatch_key(ui, &ui->chord[i])) {
            return false;
        }
    }
    return true;
}

static bool on_key(void *context, const Key *key)
{
    Ui *ui = context;
    // A shortcut may switch windows without going through dispatch_key.
    if (ui->selecting_rows && key->kind != KEY_DRAG && key->kind != KEY_RELEASE && key->kind != KEY_HOVER) {
        end_drag(ui);
    }
    // Type binding definitions literally, including the chord being removed.
    const char *draft = ui->editor.text.data;
    bool defining = ui->editor.mode == MODE_INSERT && draft != nullptr &&
                    (command_is(draft, "/bind") || command_is(draft, "/unbind"));
    if (ui->extensions.open || (ui->board.open && ui->board.mode != BOARD_BROWSE) ||
        key->kind == KEY_HOVER || (defining && !ui->board.open && !ui->shell.open && !ui->chord_length)) {
        return dispatch_key(ui, key);
    }
    ui->hover_only = false;
    ui->chord[ui->chord_length] = *key;
    ui->chord_length++;
    unsigned scope = ui->editor.mode;
    if (ui->shell.open) {
        scope = bind_term;
    } else if (ui->board.open) {
        scope = bind_board;
    }
    const char *action = bindings_match(&ui->bindings, scope, ui->chord, ui->chord_length);
    if (action == nullptr) {
        // A missed prefix is ordinary input. The new key may start another binding.
        ui->chord_length--;
        if (!ui->chord_length) {
            return dispatch_key(ui, key);
        }
        if (!flush_chord(ui)) {
            return false;
        }
        if (ui->quit) {
            return true;
        }
        return on_key(ui, key);
    }
    if (!*action) {
        ui->chord_deadline = monotonic_ms() + 650;
        return true;
    }
    ui->chord_length = 0;
    // A command in the expansion may itself change the bindings.
    char copy[max_binding_bytes];
    snprintf(copy, sizeof copy, "%s", action);
    if (*copy == '/') {
        if (ui->board.open) {
            close_board(ui);
            if (command_is(copy, "/board")) {
                return true;
            }
        }
        if (!command_is(copy, "/term")) {
            ui->shell.open = false;
        }
        run_command(ui, copy);
        update_completion(ui);
        return true;
    }
    const char *at = copy;
    while (*at && !ui->quit) {
        Key next;
        if (!binding_key(&at, &next) || !dispatch_key(ui, &next)) {
            return false;
        }
    }
    return true;
}

// ---- Drawing ------------------------------------------------------------


// Empty cells: the theme's background.
static Style fill_style(const Ui *ui)
{
    Style style = {color_default, ui->theme.background, 0};
    return style;
}

// Formats a token count: 950, 12.3k, 1.2M.
static void format_tokens(long long tokens, char *out, size_t size)
{
    if (tokens < 1000) {
        snprintf(out, size, "%lld", tokens);
    } else if (tokens < 1000000) {
        snprintf(out, size, "%.1fk", (double)tokens / 1000.0);
    } else {
        snprintf(out, size, "%.1fM", (double)tokens / 1000000.0);
    }
}

// The values of {mode}, {model}, … for the footer and the welcome.
typedef struct {
    TemplateVariable list[7];
    char chat[64];
    char usage[128];
    char elapsed[32];
} Variables;

static void fill_variables(const Ui *ui, Variables *variables)
{
    const char *mode = "INSERT";
    switch (ui->editor.mode) {
    case MODE_INSERT:
        break;
    case MODE_REPLACE:
        mode = "REPLACE";
        break;
    case MODE_VISUAL_BLOCK:
        mode = "VISUAL BLOCK";
        break;
    case MODE_NORMAL:
        mode = "NORMAL";
        break;
    case MODE_VISUAL:
        mode = "VISUAL";
        break;
    case MODE_VISUAL_LINE:
        mode = "VISUAL LINE";
        break;
    }
    snprintf(variables->chat, sizeof variables->chat, "new chat");
    if (ui->has_chat) {
        snprintf(variables->chat, sizeof variables->chat, "%s", ui->chat.id);
    }
    variables->usage[0] = '\0';
    if (ui->input_tokens > 0) {
        char context[32];
        format_tokens(ui->input_tokens, context, sizeof context);
        long long percent = ui->cached_tokens * 100 / ui->input_tokens;
        snprintf(variables->usage, sizeof variables->usage, "%s context · %lld%% cached", context, percent);
    } else if (ui->has_chat && ui->chat.context_tokens > 0) {
        // Not seen live: what the chat recorded at its last response.
        char context[32];
        format_tokens(ui->chat.context_tokens, context, sizeof context);
        snprintf(variables->usage, sizeof variables->usage, "%s context", context);
    }
    variables->elapsed[0] = '\0';
    if (turn_running(ui)) {
        format_duration(monotonic_ms() - ui->turn.started_ms, variables->elapsed, sizeof variables->elapsed);
    }
    variables->list[0] = (TemplateVariable){"mode", mode};
    variables->list[1] = (TemplateVariable){"model", ui->model};
    variables->list[2] = (TemplateVariable){"effort", ui->effort};
    variables->list[3] = (TemplateVariable){"path", ui->path};
    variables->list[4] = (TemplateVariable){"chat", variables->chat};
    variables->list[5] = (TemplateVariable){"usage", variables->usage};
    variables->list[6] = (TemplateVariable){"elapsed", variables->elapsed};
}

static bool welcome_shown(const Ui *ui)
{
    return ui->theme.welcome && !ui->welcome_gone;
}

// Passes one row, bottom first. It is kept, as a copy of cells (or blank
// if nullptr), only if it falls in the visible window.
static bool push_row(Ui *ui, const Cell *cells)
{
    int index = ui->seen_rows;
    ui->seen_rows++;
    if (index < ui->skip_rows || index >= ui->skip_rows + ui->keep_rows) {
        return true;
    }
    Rows *rows = &ui->collected;
    if (rows->count == rows->capacity) {
        int capacity = rows->capacity * 2;
        if (capacity == 0) {
            capacity = 64;
        }
        Cell *grown = realloc(rows->cells, (size_t)capacity * (size_t)rows->width * sizeof *grown);
        if (grown == nullptr) {
            report("out of memory drawing the chat");
            return false;
        }
        rows->cells = grown;
        rows->capacity = capacity;
    }
    Cell *row = rows_at(rows, rows->count);
    if (cells != nullptr) {
        memcpy(row, cells, (size_t)rows->width * sizeof *row);
    } else {
        for (int i = 0; i < rows->width; i++) {
            row[i].codepoint = ' ';
            row[i].style = fill_style(ui);
            row[i].width = 1;
        }
    }
    rows->count++;
    return true;
}

static bool window_full(const Ui *ui)
{
    return ui->seen_rows >= ui->skip_rows + ui->keep_rows;
}

// Adds the rows in ui->block_rows, a block of kind, bottom row first, with
// the theme's gap to the block below it (after, if have_after).
static bool push_block(Ui *ui, BlockKind kind, bool *have_after, BlockKind *after)
{
    if (ui->block_rows.count == 0) {
        return true;
    }
    if (*have_after) {
        int gap = transcript_gap(&ui->theme, kind, *after);
        for (int i = 0; i < gap; i++) {
            if (!push_row(ui, nullptr)) {
                return false;
            }
        }
    }
    *have_after = true;
    *after = kind;
    ui->block_first_row = ui->collected.count;
    for (int i = ui->block_rows.count - 1; i >= 0; i--) {
        if (window_full(ui)) {
            // Still measuring to the anchor, but no more cells are visible.
            ui->seen_rows += i + 1;
            break;
        }
        if (!push_row(ui, rows_at(&ui->block_rows, i))) {
            return false;
        }
    }
    return true;
}

static bool collect_one(Ui *ui, const Block *block, ToolGroup group, bool *have_after, BlockKind *after)
{
    rows_clear(&ui->block_rows, ui->collected.width);
    if (!transcript_layout(block, &ui->theme, &ui->block_rows)) {
        return false;
    }
    if (!push_block(ui, block->kind, have_after, after)) {
        return false;
    }
    if (block->status == STATUS_RUNNING && ui->collected.count > ui->block_first_row) {
        ui->job_visible = true;
    }
    if (group.end > 0 && ui->block_rows.count > 0) {
        for (int i = ui->block_first_row; i < ui->collected.count; i++) {
            ui->tool_rows[i] = group;
        }
    }
    return true;
}

static bool collect_activity(Ui *ui, bool *have_after, BlockKind *after)
{
    char text[704];
    ToolGroup group = ui->activity.group;
    transcript_activity(&ui->activity, text, sizeof text);
    if (text[0] == '\0') {
        return true;
    }
    Block block = {BLOCK_TOOL_SUMMARY, text, strlen(text), 0, STATUS_NONE};
    return collect_one(ui, &block, group, have_after, after);
}

static bool collect_block(Ui *ui, const Block *block, bool *have_after, BlockKind *after)
{
    return collect_activity(ui, have_after, after) && collect_one(ui, block, (ToolGroup){0}, have_after, after);
}

static bool collect_notices_after(Ui *ui, size_t items, bool *have_after, BlockKind *after)
{
    for (size_t i = ui->notice_count; i > 0; i--) {
        const Notice *notice = &ui->notices[i - 1];
        if (notice->after_items != items) {
            continue;
        }
        Block block = {notice->kind, notice->text, strlen(notice->text), 0, STATUS_NONE};
        if (!collect_block(ui, &block, have_after, after)) {
            return false;
        }
    }
    return true;
}

// The same ruled duration can be a history row or a transient completion.
static bool collect_completion(Ui *ui, const RunRecord *run, long long left, bool *have_after, BlockKind *after)
{
    char duration[64], line[96];
    format_duration(run->ended_ms - run->started_ms, duration, sizeof duration);
    snprintf(line, sizeof line, "── %s ──", duration);
    Rows *rows = &ui->block_rows;
    rows_clear(rows, ui->collected.width);
    Style ink = fill_style(ui);
    if (!rows_add(rows, ink)) return false;
    ink.fg = ui->theme.muted;
    if (left < done_fade_ms && ink.fg < color_default && ink.bg < color_default) {
        uint32_t color = 0;
        for (int shift = 0; shift < 24; shift += 8) {
            int fg = (ink.fg >> shift) & 255;
            int bg = (ink.bg >> shift) & 255;
            color |= (uint32_t)(bg + (fg - bg) * left / done_fade_ms) << shift;
        }
        ink.fg = color;
    }
    int column = transcript_margin(&ui->theme, rows->width) + ui->theme.tool_padding;
    if (column + text_width(line, strlen(line)) <= rows->width) {
        rows_put_text(rows, 0, column, line, ink);
    } else {
        rows_put_text(rows, 0, 0, duration, ink);
    }
    return push_block(ui, BLOCK_DONE, have_after, after);
}

// How runs ended, after this many items: the done line, "stopped", or the
// errors, bottom first.
static bool collect_runs_after(Ui *ui, size_t items, bool *have_after, BlockKind *after)
{
    if (!ui->has_chat) {
        return true;
    }
    for (size_t i = ui->chat.run_count; i > 0; i--) {
        const RunRecord *run = &ui->chat.runs[i - 1];
        if (run->after_items != items) {
            continue;
        }
        bool ok = true;
        switch (run->outcome) {
        case RUN_DONE: {
            if (ui->theme.done_fade) break;
            if (ui->theme.done_rules) {
                if (run->ended_ms - run->started_ms < 60000) break;
                ok = collect_activity(ui, have_after, after) &&
                     collect_completion(ui, run, done_fade_ms, have_after, after);
                break;
            }
            char line[512];
            format_done_line(ui, run, line, sizeof line);
            Block block = {BLOCK_DONE, line, strlen(line), 0, STATUS_NONE};
            ok = collect_block(ui, &block, have_after, after);
            break;
        }
        case RUN_STOPPED: {
            const char stopped[] = "stopped";
            Block block = {BLOCK_NOTICE, stopped, strlen(stopped), 0, STATUS_NONE};
            ok = collect_block(ui, &block, have_after, after);
            break;
        }
        case RUN_FAILED:
        case RUN_CRASHED: {
            const char *errors = ui->chat.run_errors.data + run->errors_offset;
            size_t length = run->errors_length;
            if (length == 0) {
                errors = "the work failed";
                length = strlen(errors);
            }
            // One block per line, the last line first.
            size_t end = length;
            while (ok && end > 0) {
                size_t start = end;
                while (start > 0 && errors[start - 1] != '\n') {
                    start--;
                }
                if (end > start) {
                    Block block = {BLOCK_ERROR, errors + start, end - start, 0, STATUS_NONE};
                    ok = collect_block(ui, &block, have_after, after);
                }
                if (start == 0) {
                    break;
                }
                end = start - 1;
            }
            break;
        }
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

// Notices, then how runs ended, bottom first: so runs show above notices
// made after them.
static bool collect_after(Ui *ui, size_t items, bool *have_after, BlockKind *after)
{
    return collect_notices_after(ui, items, have_after, after) && collect_runs_after(ui, items, have_after, after);
}

// Halfway to white: the shimmer's bright spot.
static uint32_t lighten(uint32_t color)
{
    if (color >= color_default) {
        return color;
    }
    uint32_t red = (((color >> 16) & 0xff) + 0xff) / 2;
    uint32_t green = (((color >> 8) & 0xff) + 0xff) / 2;
    uint32_t blue = ((color & 0xff) + 0xff) / 2;
    return (red << 16) | (green << 8) | blue;
}

static bool spinner_ellipsis(const char *word, size_t length)
{
    return length >= 3 && (!memcmp(word + length - 3, "…", 3) || !memcmp(word + length - 3, "...", 3));
}

// A spinner row: the theme's frame, word shimmering, then inner (the time
// and so on) in brackets, or alone if there is no word.
static bool spinner_row(Ui *ui, long long elapsed_ms, const char *word, const char *inner, bool *have_after,
                        BlockKind *after)
{
    const Theme *theme = &ui->theme;
    Rows *rows = &ui->block_rows;
    rows_clear(rows, ui->collected.width);
    if (!rows_add(rows, fill_style(ui))) {
        return false;
    }
    Style spinner = fill_style(ui);
    spinner.fg = theme->spinner;
    Style muted = fill_style(ui);
    muted.fg = theme->muted;
    int column = transcript_margin(theme, rows->width);
    // Line up with tool summaries, including their narrow-window fallback.
    if (rows->width >= 2 * (column + theme->tool_padding) + 8) {
        column += theme->tool_padding;
    }
    if (theme->spinner_fragments) {
        int width = rows->width - column - 1;
        if (theme->spinner_stats && width >= 14) {
            char timer[40];
            snprintf(timer, sizeof timer, "(%.32s)", inner);
            int offset = width - (int)strlen(timer);
            if (offset >= 8) {
                rows_put_text(rows, 0, column + offset, timer, muted);
                width = offset - 1;
            }
        }
        if (width > 0) {
            char line[4 * max_dimension + 1];
            fragment_summary(line, width, word, strlen(word));
            long long wait_ms = 0;
            if (word == ui->fragment && line[0]) {
                wait_ms = ui->fragment_wait_ms;
            }
            fragment_draw(rows_at(rows, 0) + column, width, theme, line, elapsed_ms, wait_ms);
        }
        return push_block(ui, BLOCK_NOTICE, have_after, after);
    }
    // A pulsing word replaces the moving frame here, not on the board.
    bool pulse = word[0] && theme->spinner_pulse < color_default && theme->spinner < color_default;
    char frame[8] = "";
    if (pulse) {
        frame[0] = ' '; // Keep the word aligned with the transcript text.
    } else {
        spinner_frame(theme, elapsed_ms, frame, sizeof frame);
    }
    if (frame[0] != '\0') {
        column = rows_put_text(rows, 0, column, frame, spinner);
        column = rows_put_text(rows, 0, column, " ", spinner);
    }
    int word_start = column;
    // The word, one character at a time for the shimmer.
    size_t length = strlen(word);
    bool dots = pulse && spinner_ellipsis(word, length);
    if (dots) {
        length -= 3;
    }
    int characters = 0;
    size_t position = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        position += utf8_decode(word + position, length - position, &codepoint);
        characters++;
    }
    int bright = -1;
    if (!pulse) {
        bright = spinner_shimmer_position(theme, elapsed_ms, characters);
    }
    position = 0;
    int index = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        size_t used = utf8_decode(word + position, length - position, &codepoint);
        char character[8];
        memcpy(character, word + position, used);
        character[used] = '\0';
        Style style = spinner;
        if (pulse) {
            style = spinner_letter(theme, elapsed_ms, characters, index, style);
        } else if (bright >= 0 && (index == bright || index == bright + 1)) {
            style.fg = lighten(theme->spinner);
            style.flags = STYLE_BOLD;
        }
        column = rows_put_text(rows, 0, column, character, style);
        position += used;
        index++;
    }
    if (dots) {
        column = rows_put_text(rows, 0, column, spinner_dots(elapsed_ms), spinner);
    }
    if (theme->spinner_stats) {
        char stats[256];
        // After a word the numbers go in brackets; alone, they are the line.
        if (word[0] == '\0') {
            snprintf(stats, sizeof stats, "%s", inner);
        } else {
            snprintf(stats, sizeof stats, " (%s)", inner);
        }
        // Reserve the widest rotating word, in terminal cells. Prefer
        // the timer over padding on narrow screens.
        if (theme->spinner_rotate_s > 0 && word[0]) {
            int widest = 0;
            for (int i = 0; i < theme->spinner_words.count; i++) {
                const char *candidate = theme_text(theme, theme->spinner_words.items[i]);
                size_t bytes = strlen(candidate);
                int width = text_width(candidate, bytes);
                if (pulse && spinner_ellipsis(candidate, bytes)) {
                    width = text_width(candidate, bytes - 3) + 3;
                }
                if (width > widest) {
                    widest = width;
                }
            }
            int target = word_start + widest;
            if (target > column && target + text_width(stats, strlen(stats)) < rows->width) {
                column = target;
            }
        }
        rows_put_text(rows, 0, column, stats, muted);
    }
    return push_block(ui, BLOCK_NOTICE, have_after, after);
}

// The work's spinner: its word, time, and the tool running.
static bool collect_spinner(Ui *ui, long long now_ms, bool *have_after, BlockKind *after)
{
    long long elapsed_ms = now_ms - ui->turn.started_ms;
    const char *word = spinner_word(&ui->theme, elapsed_ms, ui->turn.first_word);
    if (ui->turn.compacting) {
        word = "Compacting…";
    }
    if (ui->turn.stops_sent > 0) {
        word = "Stopping…";
    }
    char duration[32];
    format_duration(elapsed_ms, duration, sizeof duration);
    char inner[200];
    snprintf(inner, sizeof inner, "%s", duration);
    if (ui->theme.spinner_fragments) {
        long long age = now_ms - ui->fragment_started_ms;
        word = "";
        if (ui->theme.spinner_summaries) {
            word = ui->fragment;
        }
        return spinner_row(ui, age, word, duration, have_after, after);
    }
    if (ui->running_tool.length > 0 && ui->turn.stops_sent == 0) {
        const char *name = ui->running_tool.data;
        size_t name_length = strcspn(name, " ");
        char tool_duration[32];
        format_duration(now_ms - ui->tool_started_ms, tool_duration, sizeof tool_duration);
        snprintf(inner, sizeof inner, "%s · %.*s %s", duration, (int)name_length, name, tool_duration);
    }
    return spinner_row(ui, elapsed_ms, word, inner, have_after, after);
}

// /restart's build, while it runs.
static bool collect_build(Ui *ui, long long now_ms, bool *have_after, BlockKind *after)
{
    long long elapsed_ms = now_ms - ui->build_started_ms;
    char duration[32];
    format_duration(elapsed_ms, duration, sizeof duration);
    return spinner_row(ui, elapsed_ms, "Rebuilding Phi…", duration, have_after, after);
}

// Changes the welcome's rows as it goes: progress from 0 to 1000.
static void transition_rows(Ui *ui, int progress)
{
    Rows *rows = &ui->block_rows;
    switch (ui->theme.transition) {
    case TRANSITION_NONE:
        return;
    case TRANSITION_SLIDE: {
        // The rows leave from the top, and what is below moves up.
        int cut = rows->count * progress / 1000;
        int kept = rows->count - cut;
        memmove(rows_at(rows, 0), rows_at(rows, cut), (size_t)kept * (size_t)rows->width * sizeof(Cell));
        rows->count = kept;
        return;
    }
    case TRANSITION_COLLAPSE:
        if (ui->theme.welcome_widget != nullptr) {
            return;
        }
        [[fallthrough]];
    case TRANSITION_DISSOLVE:
        for (int row = 0; row < rows->count; row++) {
            Cell *cells = rows_at(rows, row);
            for (int column = 0; column < rows->width; column++) {
                if (dissolve_rank(row, column) < progress) {
                    cells[column].codepoint = ' ';
                    cells[column].width = 1;
                    cells[column].style = fill_style(ui);
                }
            }
        }
        // A wide character with half of it gone goes entirely.
        for (int row = 0; row < rows->count; row++) {
            Cell *cells = rows_at(rows, row);
            for (int column = 0; column + 1 < rows->width; column++) {
                bool orphan_left = cells[column].width == 2 && cells[column + 1].width != 0;
                bool orphan_right = cells[column + 1].width == 0 && cells[column].width != 2;
                if (orphan_left) {
                    cells[column].codepoint = ' ';
                    cells[column].width = 1;
                }
                if (orphan_right) {
                    cells[column + 1].codepoint = ' ';
                    cells[column + 1].width = 1;
                }
            }
        }
        return;
    }
}

// How far the welcome's slide has gone, from 0 to 1000, easing out.
static int welcome_slide_progress(const Ui *ui, long long now_ms)
{
    long long elapsed_ms = now_ms - ui->welcome_slide_ms;
    if (elapsed_ms >= welcome_slide_ms) {
        return 1000;
    }
    // 1 - (1 - t)^3: quick at first, settling gently.
    long long rest = 1000 - elapsed_ms * 1000 / welcome_slide_ms;
    return (int)(1000 - rest * rest / 1000 * rest / 1000);
}

// The welcome: the picture beside the title and lines, at the very top.
static bool prepare_welcome(Ui *ui, long long now_ms, int centring)
{
    const Theme *theme = &ui->theme;
    Variables variables;
    fill_variables(ui, &variables);
    Buf text;
    buf_init(&text, 256 * 1024);
    size_t starts[theme_max_list + 1];
    bool ok = template_expand(theme_text(theme, theme->welcome_title), variables.list, 7, &text) &&
              buf_append(&text, "", 1);
    for (int i = 0; ok && i < theme->welcome_lines.count; i++) {
        starts[i] = text.length;
        ok = template_expand(theme_text(theme, theme->welcome_lines.items[i]), variables.list, 7, &text) &&
             buf_append(&text, "", 1);
    }
    if (!ok) {
        buf_free(&text);
        return false;
    }
    const char *lines[theme_max_list];
    for (int i = 0; i < theme->welcome_lines.count; i++) {
        lines[i] = text.data + starts[i];
    }
    const char *picture[theme_max_art_rows];
    int picture_rows = mascot_rows(&ui->mascot, theme, picture, theme_max_art_rows);
    rows_clear(&ui->block_rows, ui->collected.width);
    WelcomeFrame frame = {
        .centring = centring,
        .available_rows = ui->keep_rows,
        .now_ms = now_ms,
        .interval_ms = &ui->widget_interval_ms,
        .elapsed_ms = now_ms - ui->welcome_open_ms,
        .glint_row = mascot_glint_row(&ui->mascot),
    };
    int progress = 0;
    if (ui->welcome_leaving_ms > 0) {
        if (theme->welcome_widget == &inscription_widget) {
            frame.elapsed_ms = ui->welcome_leaving_ms - ui->welcome_open_ms;
        }
        progress = (int)((now_ms - ui->welcome_leaving_ms) * 1000 / theme->transition_ms);
        if (theme->transition == TRANSITION_COLLAPSE && theme->welcome_widget != nullptr) {
            frame.collapse = progress;
        }
    }
    ok = transcript_welcome(theme, picture, picture_rows, text.data, lines, theme->welcome_lines.count, frame,
                            &ui->block_rows);
    buf_free(&text);
    if (!ok) {
        return false;
    }
    if (progress > 0) {
        transition_rows(ui, progress);
    }
    return true;
}

static bool fading_inscription(const Ui *ui)
{
    return ui->welcome_leaving_ms > 0 && ui->theme.welcome_widget == &inscription_widget &&
           ui->theme.transition == TRANSITION_DISSOLVE;
}

static bool collect_welcome(Ui *ui, long long now_ms, bool *have_after, BlockKind *after)
{
    // Alone on the screen, it sits in the middle; when the chat begins, it
    // slides to its place.
    ui->welcome_alone = !*have_after;
    if (ui->welcome_was_alone && !ui->welcome_alone && ui->scroll == 0) {
        ui->welcome_slide_ms = now_ms;
    }
    ui->welcome_was_alone = ui->welcome_alone;
    int centring = 0;
    if (ui->welcome_alone) {
        centring = 1000;
    } else if (ui->welcome_slide_ms > 0) {
        centring = 1000 - welcome_slide_progress(ui, now_ms);
    }
    if (!prepare_welcome(ui, now_ms, centring)) {
        return false;
    }
    int before = ui->seen_rows;
    if (!push_block(ui, BLOCK_NOTICE, have_after, after)) {
        return false;
    }
    ui->welcome_first_row = ui->block_first_row;
    ui->welcome_drawn = before < ui->skip_rows + ui->keep_rows && ui->seen_rows > ui->skip_rows;
    return true;
}

// Fills ui->collected, bottom row first, with the rows from skip to
// skip + keep counted from the bottom of the chat. Returns false if the
// chat ran out first, in which case seen_rows is its whole height.
static bool collect_rows(Ui *ui, int width, int skip, int keep, long long now_ms)
{
    if (width != ui->collected.width) {
        forget_heights(ui);
    }
    bool seeking = skip > 0 && ui->anchor_rows > 0 && ui->collected.width == width;
    rows_clear(&ui->collected, width);
    ui->skip_rows = skip;
    int previous_height = ui->keep_rows;
    ui->keep_rows = keep;
    ui->seen_rows = 0;
    ui->activity = (ToolActivity){.live = turn_running(ui), .expanded = ui->expanded, .expanded_count = ui->expanded_count};
    ui->job_visible = false;
    memset(ui->tool_rows, 0, sizeof ui->tool_rows);
    ui->welcome_drawn = false;
    ui->widget_interval_ms = 0;
    ui->welcome_alone = false;
    bool have_after = false;
    BlockKind after = BLOCK_NOTICE;
    bool ok = true;
    // Other widgets retain their full-screen exit.
    if (ui->welcome_leaving_ms > 0 && !fading_inscription(ui) && (ui->theme.transition == TRANSITION_COLLAPSE ||
        (ui->theme.welcome_widget != nullptr && ui->theme.transition == TRANSITION_DISSOLVE))) {
        ok = collect_welcome(ui, now_ms, &have_after, &after);
        return ok && window_full(ui);
    }
    // Collect bottom first: pending steering stays just above the composer.
    if (ui->steering.text.length) {
        const Buf *text = &ui->steering.text;
        Block pending = {BLOCK_NOTICE, text->data, text->length, 0, STATUS_NONE};
        ok = collect_block(ui, &pending, &have_after, &after);
        const char *label = "Steering · pending";
        if (can_edit_steering(ui)) label = "Steering · ↑ edit latest";
        Block heading = {BLOCK_NOTICE, label, strlen(label), 0, STATUS_NONE};
        ok = ok && collect_block(ui, &heading, &have_after, &after);
    }
    if (ok && ui->build_pid > 0) {
        ok = collect_build(ui, now_ms, &have_after, &after);
    }
    if (ok && turn_running(ui)) {
        ok = collect_spinner(ui, now_ms, &have_after, &after);
    } else if (ok && ui->done_until_ms > now_ms && ui->chat.run_count) {
        const RunRecord *run = &ui->chat.runs[ui->chat.run_count - 1];
        ok = collect_completion(ui, run, ui->done_until_ms - now_ms, &have_after, &after);
    }
    // What is streaming now, bottom first. A running tool's call is already
    // in the chat; the spinner says how long it has run.
    if (ok && ui->stream_text.length > 0) {
        Block block = {BLOCK_ANSWER, ui->stream_text.data, ui->stream_text.length, 0, STATUS_NONE};
        ok = collect_block(ui, &block, &have_after, &after);
    }
    if (ok && ui->theme.thinking && ui->stream_reasoning.length > 0) {
        Block block = {BLOCK_REASONING, ui->stream_reasoning.data, ui->stream_reasoning.length, 0, STATUS_NONE};
        ok = collect_block(ui, &block, &have_after, &after);
    }
    size_t count = 0;
    if (ui->has_chat) {
        count = ui->chat.count;
    }
    if (ok && ui->submitted.token[0] && count == ui->submitted.after_items) {
        const Buf *text = &ui->submitted.text;
        Block prompt = {BLOCK_USER, text->data + ui->submitted.offset, text->length - ui->submitted.offset,
                        (int)ui->submitted.image_count, STATUS_NONE};
        ok = collect_block(ui, &prompt, &have_after, &after);
    }
    ok = ok && collect_after(ui, count, &have_after, &after);
    size_t i = count;
    unsigned focus = 0;
    if (ui->has_chat) {
        focus = ui->chat.history_count;
    }
    HistoryChunk *measuring = nullptr;
    int start_rows = 0;
    int below = 0;
    size_t next_anchor = count;
    int next_height = 0;
    while (ok) {
        // Paging down can fill the view before we reach the old anchor.
        // Follow the viewport, not the furthest point ever visited.
        if (next_height == 0 && window_full(ui)) {
            next_anchor = i;
            next_height = ui->seen_rows;
        }
        if (seeking && i == ui->anchor_item) {
            seeking = false;
            // The scroll offset counts from the bottom, but the reader's
            // position is relative to the top. A taller draft hides rows
            // at the bottom just like new output arriving below the view.
            int growth = ui->seen_rows - ui->anchor_rows + previous_height - keep;
            if (growth != 0) {
                // Recollect once with the corrected offset.
                ui->anchor_rows = 0;
                ui->scroll += growth;
                if (ui->scroll < 0) {
                    ui->scroll = 0;
                }
                return false;
            }
        }
        if (i == 0 || (!seeking && window_full(ui))) {
            break;
        }
        // A summary separates tool groups. Jump over already measured
        // chunks below the viewport, but never jump past the scroll anchor.
        if (ui->chat.spans[i - 1].chunk < ui->chat.history_count) {
            unsigned index = ui->chat.spans[i - 1].chunk;
            HistoryChunk *chunk = &ui->chat.history[index];
            if (i == chunk->end && have_after && ui->activity.group.end == 0) {
                if (chunk->rows > 0 && chunk->below == (int)after && chunk->rows <= skip - ui->seen_rows &&
                    (!seeking || ui->anchor_item <= chunk->first)) {
                    ui->seen_rows += chunk->rows;
                    after = (BlockKind)chunk->above;
                    i = chunk->first;
                    continue;
                }
                measuring = chunk;
                start_rows = ui->seen_rows;
                below = (int)after;
            }
            if (next_height == 0) {
                focus = index;
            }
        }
        i--;
        Block block;
        if (transcript_block(&ui->chat, i, &ui->theme, &block, &ui->scratch, &ui->activity)) {
            ToolGroup group = ui->activity.visible;
            ok = collect_activity(ui, &have_after, &after) && collect_one(ui, &block, group, &have_after, &after);
        }
        ok = ok && collect_after(ui, i, &have_after, &after);
        if (ok && measuring != nullptr && i == measuring->first) {
            if (ui->activity.group.end == 0) {
                measuring->rows = ui->seen_rows - start_rows;
                measuring->below = below;
                measuring->above = (int)after;
            }
            measuring = nullptr;
        }
    }
    if (ui->has_chat) {
        chat_trim_history(&ui->chat, focus);
    }
    ui->anchor_item = i;
    ui->anchor_rows = 0;
    if (skip > 0) {
        ui->anchor_rows = ui->seen_rows;
        if (next_height > 0) {
            ui->anchor_item = next_anchor;
            ui->anchor_rows = next_height;
        }
    }
    ok = ok && collect_activity(ui, &have_after, &after);
    if (ok && welcome_shown(ui) && !fading_inscription(ui) && !window_full(ui)) {
        ok = collect_welcome(ui, now_ms, &have_after, &after);
    }
    return window_full(ui);
}

// Draws a header or footer template from column (or, if !draw, only measures it).
// {mode} is styled as the theme says; the rest is muted. Returns the
// column after it.
static int draw_template(Ui *ui, bool draw, int row, int column, const char *template_text,
                         const Variables *variables, Style muted)
{
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    size_t length = strlen(template_text);
    size_t position = 0;
    while (position < length) {
        const char *text = template_text + position;
        size_t text_length = 0;
        Style style = muted;
        char badge[32];
        const char *open = memchr(template_text + position, '{', length - position);
        if (open == template_text + position) {
            const char *close = memchr(open, '}', length - position);
            // The theme was checked when loaded, so every { is closed.
            size_t name_length = (size_t)(close - open) - 1;
            text = "";
            for (int i = 0; i < 7; i++) {
                const char *name = variables->list[i].name;
                if (strlen(name) == name_length && memcmp(name, open + 1, name_length) == 0) {
                    text = variables->list[i].value;
                }
            }
            if (name_length == 4 && memcmp(open + 1, "mode", 4) == 0) {
                uint32_t mode_color = mode_colour(&ui->editor, theme);
                switch (theme->footer_mode) {
                case MODE_STYLE_PLAIN:
                    break;
                case MODE_STYLE_COLOR:
                    style.fg = mode_color;
                    style.flags = STYLE_BOLD;
                    break;
                case MODE_STYLE_BADGE:
                    snprintf(badge, sizeof badge, " %s ", text);
                    text = badge;
                    style.fg = mode_color;
                    style.flags = STYLE_BOLD | STYLE_REVERSE;
                    break;
                }
            }
            text_length = strlen(text);
            position = (size_t)(close - template_text) + 1;
        } else {
            text_length = length - position;
            if (open != nullptr) {
                text_length = (size_t)(open - text);
            }
            position += text_length;
        }
        if (draw) {
            column = screen_text(screen, row, column, screen->columns, text, text_length, style);
        } else {
            column += text_width(text, text_length);
        }
    }
    return column;
}

static void draw_status(Ui *ui, int row, bool header)
{
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    Style base = fill_style(ui);
    base.fg = theme_color(theme->footer_text, theme->muted);
    base.bg = theme_color(theme->footer_background, theme->background);
    const char *left = theme_text(theme, theme->footer_left);
    const char *right = theme_text(theme, theme->footer_right);
    if (header) {
        base.fg = theme_color(theme->header_text, theme->muted);
        base.bg = theme_color(theme->header_background, theme->background);
        left = theme_text(theme, theme->header_left);
        right = theme_text(theme, theme->header_right);
    }
    screen_fill(screen, row, 0, screen->columns, base);
    Variables variables;
    fill_variables(ui, &variables);
    int column = theme->margin;
    if (!header && ui->mode_owner) {
        Style accent = {theme->accent, base.bg, STYLE_BOLD};
        column = screen_text(screen, row, column, screen->columns, ui->mode.label, strlen(ui->mode.label), accent);
        column += 2;
        right = ""; // The ordinary model and token count need not apply here.
    }
    if (!header && ui->confirmation_until_ms > monotonic_ms()) {
        Style mark = {theme->accent, base.bg, 0};
        column = screen_text(screen, row, column, screen->columns, "✓ ", strlen("✓ "), mark);
        column = screen_text(screen, row, column, screen->columns, ui->confirmation, strlen(ui->confirmation), base);
    } else {
        if (!header) {
            ui->confirmation_until_ms = 0;
        }
        column = draw_template(ui, true, row, column, left, &variables, base);
    }
    if (!header && ui->image_count > 0) {
        char images[64];
        const char *plural = "s";
        if (ui->image_count == 1) {
            plural = "";
        }
        snprintf(images, sizeof images, "  [%zu %s%s]", ui->image_count,
                 ui->image_count > 1 ? "attachment" :
                 !strncmp(ui->images[0], VIDEO_PATH, sizeof VIDEO_PATH - 1) ? "video" : "image", plural);
        Style accent = base;
        accent.fg = theme->accent;
        column = screen_text(screen, row, column, screen->columns, images, strlen(images), accent);
    }
    // The scroll position belongs to the footer, never over the answer.
    char more[64];
    if (!header && ui->scroll > 0) {
        snprintf(more, sizeof more, "↓ %d more", ui->scroll);
        right = more;
    }
    int right_width = draw_template(ui, false, row, 0, right, &variables, base);
    int right_start = screen->columns - theme->margin - right_width;
    if (theme->margin == 0) {
        right_start = screen->columns - 1 - right_width;
    }
    if (right_start > column + 1) {
        draw_template(ui, true, row, right_start, right, &variables, base);
    }
}

static void draw_extensions(Ui *ui)
{
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    const ExtensionView *view = &ui->extensions;
    Style base = fill_style(ui);
    base.fg = theme->text;
    Style title = {theme->accent, base.bg, STYLE_BOLD};
    Style muted = {theme->muted, base.bg, 0};
    screen_clear(screen, base);
    screen_set_cursor(screen, 0, 0, CURSOR_HIDDEN);
    int left = theme->margin + 1;
    int right = screen->columns - left;
    int bottom = screen->rows - 2;
    char line[1024];
    size_t enabled = 0;
    for (size_t i = 0; i < view->list.count; i++) {
        if (view->list.entries[i].active != nullptr) {
            enabled++;
        }
    }
    int col = screen_text(screen, 1, left, right, "Extensions", 10, title);
    snprintf(line, sizeof line, "   %zu linked · %zu total", enabled, view->list.count);
    screen_text(screen, 1, col, right, line, strlen(line), muted);
    const char *hint = "↑↓ move · Space toggle · Enter details · Esc back";
    if (!view->list.count) {
        const char *empty = "No extensions yet. Add C files in extensions/NAME/ and /restart.";
        screen_text(screen, 3, left, right, empty, strlen(empty), muted);
        hint = "Esc back";
    } else if (view->details) {
        hint = "Space toggle · Esc back";
        const ExtensionEntry *entry = &view->list.entries[view->selected];
        const Extension *ext = entry->active;
        snprintf(line, sizeof line, "%s   ·   %s", entry->name, extension_status(entry));
        screen_text(screen, 3, left, right, line, strlen(line), title);
        snprintf(line, sizeof line, "extensions/%s/", entry->name);
        screen_text(screen, 4, left, right, line, strlen(line), muted);
        if (ext == nullptr) {
            const char *missing = "Not linked. Enable and /restart to see tools and instructions.";
            screen_text(screen, 6, left, right, missing, strlen(missing), muted);
        } else {
            if (ext->description != nullptr) {
                screen_text(screen, 5, left, right, ext->description, strlen(ext->description), base);
            }
            const char *instructions = "no instructions";
            if (ext->instructions != nullptr) {
                instructions = "adds instructions to new chats";
            }
            snprintf(line, sizeof line, "%zu tools · %s", ext->tool_count, instructions);
            screen_text(screen, 7, left, right, line, strlen(line), muted);
            int row = 9;
            for (size_t i = view->offset; ext->tools != nullptr && i < ext->tool_count && row < bottom; i++) {
                const ExtensionTool *tool = &ext->tools[i];
                if (tool->name != nullptr && tool->description != nullptr) {
                    col = screen_text(screen, row, left, right, tool->name, strlen(tool->name), base);
                    screen_text(screen, row, col + 2, right, tool->description, strlen(tool->description), muted);
                    row++;
                }
            }
        }
    } else {
        size_t first = 0;
        if (bottom > 3 && view->selected >= (size_t)(bottom - 3)) {
            first = view->selected - (size_t)(bottom - 3) + 1;
        }
        int row = 3;
        for (size_t i = first; i < view->list.count && row < bottom; i++) {
            const ExtensionEntry *entry = &view->list.entries[i];
            Style style = base;
            if (i == view->selected) {
                style = title;
                screen_text(screen, row, left, right, "❯", strlen("❯"), title);
            }
            const char *dot = "○";
            if (entry->active != nullptr) {
                dot = "●";
            }
            snprintf(line, sizeof line, "%s %s", dot, entry->name);
            col = screen_text(screen, row, left + 2, right, line, strlen(line), style);
            const char *status = extension_status(entry);
            col = screen_text(screen, row, col + 2, right, status, strlen(status), muted);
            if (entry->active != nullptr && entry->active->description != nullptr) {
                const char *summary = entry->active->description;
                screen_text(screen, row, col + 3, right, summary, strlen(summary), muted);
            }
            row++;
        }
    }
    screen_text(screen, bottom, left, right, hint, strlen(hint), muted);
}

static int welcome_bottom(const Theme *theme, int view_rows, int height)
{
    switch (theme->welcome_position) {
    case WELCOME_TOP:
        return height - 1;
    case WELCOME_BOTTOM:
        return view_rows - 1;
    case WELCOME_CENTER:
        return (view_rows + height) / 2 - 1;
    }
    return height - 1;
}

static void draw(Ui *ui)
{
    if (ui->extensions.open) {
        draw_extensions(ui);
        return;
    }
    if (ui->board.open) {
        board_draw(&ui->board, &ui->screen, &ui->theme);
        return;
    }
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    long long now_ms = monotonic_ms();
    // A run record can arrive while the spinner still owns this row.
    // Give the duration its full hold starting with the first visible frame.
    if (ui->done_pending && !turn_running(ui) && !ui->shell.open && !ui->scroll) {
        ui->done_pending = false;
        ui->done_until_ms = now_ms + done_hold_ms + done_fade_ms;
    }
    if (now_ms >= ui->done_until_ms) ui->done_until_ms = 0;
    if (ui->welcome_leaving_ms > 0 && now_ms - ui->welcome_leaving_ms >= theme->transition_ms) {
        ui->welcome_gone = true;
        ui->welcome_leaving_ms = 0;
    }
    screen_clear(screen, fill_style(ui));

    Composer composer = composer_draw(screen, &ui->editor, theme);
    int status_row = screen->rows - 1;
    ui->view_top = 0;
    if (composer.view_rows > 1 && (theme->header_left.length > 0 || theme->header_right.length > 0)) {
        ui->view_top = 1;
        draw_status(ui, 0, true);
    }
    int view_rows = composer.view_rows - ui->view_top;
    ui->view_rows = view_rows;

    bool filled = collect_rows(ui, screen->columns, ui->scroll, view_rows, now_ms);
    if (ui->skip_rows != ui->scroll) {
        filled = collect_rows(ui, screen->columns, ui->scroll, view_rows, now_ms);
    }
    if (!filled && ui->scroll > 0 && ui->scroll > ui->seen_rows - view_rows) {
        // Scrolled past the top: show the top, collected again.
        ui->scroll = ui->seen_rows - view_rows;
        if (ui->scroll < 0) {
            ui->scroll = 0;
        }
        filled = collect_rows(ui, screen->columns, ui->scroll, view_rows, now_ms);
    }
    // Keep the dissolving logo out of transcript layout. Live rows paint
    // over it immediately and stay put when the last dots disappear.
    if (fading_inscription(ui) && !filled && prepare_welcome(ui, now_ms, 1000)) {
        int height = ui->block_rows.count;
        int top = welcome_bottom(theme, view_rows, height) + 1 - height;
        for (int i = 0; i < height; i++) {
            if (top + i >= 0 && top + i < view_rows) {
                screen_put_cells(screen, ui->view_top + top + i, rows_at(&ui->block_rows, i), screen->columns);
            }
        }
    }
    int total = ui->collected.count;
    // The chat hangs from the top until it fills the view, if the theme
    // anchors it there.
    int bottom = view_rows - 1;
    if (!filled && theme->anchor == ANCHOR_TOP) {
        bottom = total - 1;
    }
    if (!filled && ui->welcome_alone) {
        bottom = welcome_bottom(theme, view_rows, total);
    }
    if (ui->welcome_slide_ms > 0 && now_ms - ui->welcome_slide_ms >= welcome_slide_ms) {
        ui->welcome_slide_ms = 0;
    }
    // While it slides, the whole chat moves as one piece: from where the
    // welcome stood in the middle to where everything now belongs. What
    // came below it slides up into view.
    int shift = 0;
    if (ui->welcome_slide_ms > 0 && ui->welcome_drawn && !filled) {
        int height = total - ui->welcome_first_row;
        int middle_bottom = welcome_bottom(theme, view_rows, height);
        int place_bottom = bottom - ui->welcome_first_row;
        int progress = welcome_slide_progress(ui, now_ms);
        int at = middle_bottom + (place_bottom - middle_bottom) * progress / 1000;
        shift = at - place_bottom;
    }
    ui->chat_bottom = ui->view_top + bottom + shift;
    for (int i = 0; i < total; i++) {
        int row = ui->chat_bottom - i;
        if (row >= ui->view_top && row < composer.view_rows) {
            screen_put_cells(screen, row, rows_at(&ui->collected, i), ui->collected.width);
            extensions_style_row(screen->back + row * screen->columns, screen->columns);
        }
    }
    if (menu_open(ui)) {
        composer_menu(screen, theme, &ui->completion, ui->completion_selected, composer.menu_bottom);
    }
    draw_status(ui, status_row, false);
    if (ui->shell.open && !shell_draw(&ui->shell, screen, theme)) {
        shell_close(&ui->shell);
        add_notice_str(ui, BLOCK_ERROR, "could not resize the shell");
    }
}

// ---- The board ----------------------------------------------------------

static void open_board(Ui *ui)
{
    Board *board = &ui->board;
    board->count = 0;
    board->first_row = 0;
    board->cursor_id[0] = '\0';
    board->mode = BOARD_BROWSE;
    board->failed = false;
    board->query[0] = '\0';
    board_read(&ui->board);
    for (size_t i = 0; ui->has_chat && i < board->count; i++) {
        if (strcmp(board->chats[i].id, ui->chat.id) == 0) {
            board->selected = i;
        }
    }
    if (board->count) {
        board_focus(board);
    }
    board->open = true;
    screen_invalidate(&ui->screen);
}

static void close_board(Ui *ui)
{
    ui->board.open = false;
    screen_invalidate(&ui->screen);
}

static bool board_key(Ui *ui, const Key *key)
{
    Board *board = &ui->board;
    bool browsing = board->mode == BOARD_BROWSE;
    bool quit = (key->kind == KEY_CHARACTER && key->codepoint == 'q') ||
                (key->kind == KEY_CONTROL && (key->letter == 'c' || key->letter == 'd'));
    if (browsing && quit) {
        ui->quit = true;
    } else if (browsing && key->kind == KEY_ESCAPE && !board->query[0]) {
        close_board(ui);
    } else if (key->kind == KEY_CONTROL && key->letter == 'l') {
        screen_invalidate(&ui->screen);
    } else if (board_input(board, key, &ui->keys.paste)) {
        const char *id = board->chats[board->selected].id;
        bool shown = ui->has_chat && strcmp(id, ui->chat.id) == 0;
        if (!shown) {
            char chosen[32];
            snprintf(chosen, sizeof chosen, "%s", id);
            bool switched = switch_chat(ui, chosen);
            // A failure is in the notices of the empty chat shown instead.
            (void)switched;
        }
        close_board(ui);
    }
    return true;
}

// ---- Restarting ---------------------------------------------------------

static void release_stderr(Ui *ui);

static void remember_exe_path(void)
{
    ssize_t length = readlink("/proc/self/exe", exe_path, sizeof exe_path - 1);
    if (length <= 0) {
        exe_path[0] = '\0';
        return;
    }
    exe_path[length] = '\0';
}

// Runs the binary open at exe with arguments, its stderr Phi's (so what it
// says shows as a notice), and says whether it exited well.
static bool run_check(int exe, char *const *arguments)
{
    pid_t child = fork();
    if (child < 0) {
        report("starting the check failed: %s", strerror(errno));
        return false;
    }
    if (child == 0) {
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd < 0 || dup2(null_fd, STDIN_FILENO) < 0 || dup2(null_fd, STDOUT_FILENO) < 0) {
            _exit(126);
        }
        fexecve(exe, arguments, environ);
        _exit(127);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            report("waiting for the check failed: %s", strerror(errno));
            return false;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Checks the binary now at exe_path and, if it starts, becomes it.
static void restart_now(Ui *ui)
{
    // Opened once, so the check and the restart run the same file even if
    // it is rebuilt again meanwhile.
    int exe = open(exe_path, O_RDONLY | O_CLOEXEC);
    if (exe < 0) {
        char message[PATH_MAX + 128];
        snprintf(message, sizeof message, "open %s: %s", exe_path, strerror(errno));
        add_notice_str(ui, BLOCK_ERROR, message);
        return;
    }
    char id[32];
    id[0] = '\0';
    if (ui->has_chat) {
        snprintf(id, sizeof id, "%s", ui->chat.id);
    }
    char *check[] = {"phi", "check", "--resume", id, nullptr};
    if (id[0] == '\0') {
        check[2] = nullptr;
    }
    if (!run_check(exe, check)) {
        // What the check said first, so the notice comes after it.
        bool still_open = read_lines(ui, ui->own_errors_fd, &ui->own_errors_in);
        (void)still_open;
        add_notice_str(ui, BLOCK_ERROR, "the Phi now built did not start (see above); staying on this one");
        close(exe);
        return;
    }
    char *arguments[] = {"phi", "--model", ui->model, "--effort", ui->effort, "--resume", id, nullptr};
    if (id[0] == '\0') {
        arguments[5] = nullptr;
    }
    if (ui->has_chat) {
        bool marked = chat_mark_seen(id, (long long)ui->chat.file_bytes);
        (void)marked;
    }
    if (!term_handoff()) {
        close(exe);
        return;
    }
    release_stderr(ui);
    fexecve(exe, arguments, environ);
    int error = errno;
    term_close();
    fprintf(stderr, "phi: restarting failed: %s\n", strerror(error));
    if (id[0] != '\0') {
        fprintf(stderr, "chat %s  (continue with: phi --resume %s)\n", id, id);
    }
    exit(1);
}

// Room kept at the end of the build's output for the "…" of a cut.
constexpr size_t build_mark_bytes = 8;

// Starts `make -s` in the folder of the binary, its output into a pipe the
// loop reads; when it ends well, finish_build restarts.
static void start_build(Ui *ui, const char *directory)
{
    int output_pipe[2];
    if (pipe2(output_pipe, O_CLOEXEC) != 0) {
        report("creating a pipe failed: %s", strerror(errno));
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        report("starting the build failed: %s", strerror(errno));
        close(output_pipe[0]);
        close(output_pipe[1]);
        return;
    }
    if (pid == 0) {
        term_forget_in_child();
        // Its own group, so leaving stops the compilers too.
        if (setpgid(0, 0) != 0) {
            _exit(126);
        }
        int null_fd = open("/dev/null", O_RDONLY);
        if (null_fd < 0 || dup2(null_fd, STDIN_FILENO) < 0 || dup2(output_pipe[1], STDOUT_FILENO) < 0 ||
            dup2(output_pipe[1], STDERR_FILENO) < 0) {
            _exit(126);
        }
        close_range(3, ~0U, 0);
        execlp("make", "make", "-s", "-C", directory, (char *)nullptr);
        dprintf(STDERR_FILENO, "running make failed: %s\n", strerror(errno));
        _exit(127);
    }
    close(output_pipe[1]);
    int flags = fcntl(output_pipe[0], F_GETFL);
    if (flags < 0 || fcntl(output_pipe[0], F_SETFL, flags | O_NONBLOCK) != 0) {
        // Reading would then wait for the build; it still ends.
        report("the build's pipe cannot be read without waiting: %s", strerror(errno));
    }
    ui->build_pid = pid;
    ui->build_fd = output_pipe[0];
    buf_clear(&ui->build_output);
    ui->build_cut = false;
    ui->build_started_ms = monotonic_ms();
}

// Collects the build once its output has ended: restarts if it went well,
// or shows what it said.
static void finish_build(Ui *ui)
{
    close(ui->build_fd);
    ui->build_fd = -1;
    int status = 0;
    pid_t waited = 0;
    do {
        waited = waitpid(ui->build_pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    ui->build_pid = -1;
    char requested[32];
    snprintf(requested, sizeof requested, "%s", ui->restart_chat);
    ui->restart_chat[0] = '\0';
    if (waited < 0) {
        report("collecting the build failed: %s", strerror(errno));
        return;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        if (requested[0] && (!allow_agent_restart(ui, requested) || turn_running(ui))) {
            return;
        }
        restart_now(ui);
        return;
    }
    Buf *output = &ui->build_output;
    while (output->length > 0 && output->data[output->length - 1] == '\n') {
        output->length--;
    }
    if (ui->build_cut) {
        // The rest did not fit in a notice; read_build kept room for this.
        bool marked = buf_append(output, "\n…", strlen("\n…"));
        (void)marked;
    }
    if (output->length > 0) {
        add_notice(ui, BLOCK_ERROR, output->data, output->length);
    }
    add_notice_str(ui, BLOCK_ERROR, "the build failed (see above); staying on this Phi");
}

// Reads what the build said; at its end, finishes it.
static void read_build(Ui *ui)
{
    while (true) {
        char bytes[4096];
        ssize_t got = read(ui->build_fd, bytes, sizeof bytes);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0 && errno == EAGAIN) {
            return;
        }
        if (got <= 0) {
            // The end, or an error that ends the reading all the same.
            finish_build(ui);
            return;
        }
        // Room is kept for the "…" that marks a cut.
        size_t room = ui->build_output.limit_bytes - build_mark_bytes - ui->build_output.length;
        size_t keep = (size_t)got;
        if (keep > room) {
            keep = room;
            ui->build_cut = true;
        }
        if (keep > 0 && !buf_append(&ui->build_output, bytes, keep)) {
            ui->build_cut = true;
        }
    }
}

// Rebuilds Phi with `make` where its binary is, if a Makefile is there,
// then checks the new binary and restarts into it.
static void restart(Ui *ui)
{
    if (ui->temporary) {
        add_notice_str(ui, BLOCK_ERROR, "a temporary chat cannot restart: it would be deleted");
        return;
    }
    if (exe_path[0] == '\0') {
        add_notice_str(ui, BLOCK_ERROR, "Phi does not know which file it was started from");
        return;
    }
    if (ui->build_pid > 0) {
        add_notice_str(ui, BLOCK_NOTICE, "Phi is already rebuilding");
        return;
    }
    char directory[PATH_MAX];
    snprintf(directory, sizeof directory, "%s", exe_path);
    char *slash = strrchr(directory, '/');
    if (slash == nullptr) {
        add_notice_str(ui, BLOCK_ERROR, "Phi's own path has no folder");
        return;
    }
    *slash = '\0';
    char makefile[PATH_MAX + 16];
    snprintf(makefile, sizeof makefile, "%s/Makefile", directory);
    if (access(makefile, F_OK) != 0) {
        // Not a build folder (an installed Phi): only restart.
        restart_now(ui);
        return;
    }
    start_build(ui, directory);
}

// Hover follows the same group as a click, including wrapped titles and
// output rows. Restore the original cells after emitting the frame.
static void tint_group(Ui *ui, ToolGroup group, bool restore)
{
    if (group.end == 0) {
        return;
    }
    for (int i = 0; i < ui->collected.count; i++) {
        int row = ui->chat_bottom - i;
        if (row < ui->view_top || row >= ui->view_top + ui->view_rows || ui->tool_rows[i].end != group.end) {
            continue;
        }
        if (restore) {
            screen_put_cells(&ui->screen, row, rows_at(&ui->collected, i), ui->collected.width);
            continue;
        }
        Cell *line = ui->screen.back + row * ui->screen.columns;
        int margin = transcript_margin(&ui->theme, ui->screen.columns);
        for (int x = margin; x < ui->screen.columns - margin; x++) {
            line[x].style.bg = theme_color(ui->theme.tool_hover, ui->theme.panel);
            if (line[x].style.fg == ui->theme.muted) {
                line[x].style.fg = ui->theme.accent;
            }
        }
    }
}

// Advance one row even if the pointer is held still at the edge. Keep
// only selected rows that leave the viewport, and pop them on reversal.
static void drag_scroll(Ui *ui)
{
    int step = ui->drag_direction;
    if (!step || monotonic_ms() < ui->drag_next_ms) {
        return;
    }
    int width = ui->screen.columns;
    int top = ui->view_top * width;
    int bottom = top + ui->view_rows * width;
    int anchor = ui->select_from + step * width;
    Rows *saved = &ui->drag_rows;
    bool push = (step > 0 && anchor >= bottom) || (step < 0 && anchor < top);
    bool pop = (step > 0 && ui->select_from < top) || (step < 0 && ui->select_from >= bottom);
    if (push) {
        if (!saved->count) {
            rows_clear(saved, width);
        }
        if ((size_t)(saved->count + 1) * width > max_drag_cells || !rows_add(saved, (Style){})) {
            ui->drag_direction = 0;
            return;
        }
        int edge = top;
        if (step > 0) {
            edge = bottom - width;
        }
        memcpy(rows_at(saved, saved->count - 1), ui->screen.back + edge, (size_t)width * sizeof(Cell));
    }
    int before = ui->scroll;
    scroll_by(ui, step);
    draw(ui);
    if (ui->scroll == before) {
        if (push) {
            saved->count--;
        }
        ui->drag_direction = 0;
        return;
    }
    if (pop) {
        saved->count--;
    }
    ui->select_from = anchor;
    ui->drag_next_ms = monotonic_ms() + drag_row_ms;
}

static bool render(Ui *ui)
{
    int first = 0;
    int last = -1;
    if (dragging_rows(ui)) {
        drag_scroll(ui);
        selection_bounds(ui, &first, &last);
        int top = ui->view_top * ui->screen.columns;
        int bottom = top + ui->view_rows * ui->screen.columns;
        if (first < top) {
            first = top;
        }
        if (last >= bottom) {
            last = bottom - 1;
        }
    } else if (!ui->hover_only) {
        draw(ui);
    }
    ToolGroup hover = {0};
    if (!ui->selecting_rows) {
        hover = tool_at_row(ui, ui->hover_row);
    }
    tint_group(ui, hover, false);
    for (int i = first; i <= last; i++) {
        ui->screen.back[i].style.flags ^= STYLE_REVERSE;
    }
    buf_clear(&ui->frame);
    bool ok = screen_render(&ui->screen, &ui->frame) && term_write(ui->frame.data, ui->frame.length);
    tint_group(ui, hover, true);
    for (int i = first; i <= last; i++) {
        ui->screen.back[i].style.flags ^= STYLE_REVERSE;
    }
    return ok;
}

// How long the loop may sleep before something on screen must change:
// -1 for as long as it likes.
static int wait_ms(Ui *ui)
{
    if (keys_pending_escape(&ui->keys)) {
        return escape_wait_ms;
    }
    long long now_ms = monotonic_ms();
    long long next_ms = -1;
    if (ui->shell.open || ui->board.open) {
        int delay = -1;
        if (ui->board.open) {
            delay = board_wait_ms(&ui->board, &ui->theme, now_ms);
        }
        if (ui->chord_length && (delay < 0 || ui->chord_deadline < now_ms + delay)) {
            if (ui->chord_deadline <= now_ms) {
                return 0;
            }
            return (int)(ui->chord_deadline - now_ms);
        }
        return delay;
    }
    if (turn_running(ui)) {
        long long elapsed_ms = now_ms - ui->turn.started_ms;
        next_ms = ui->turn.started_ms + spinner_next_ms(&ui->theme, elapsed_ms);
    }
    if (ui->job_visible && !dragging_rows(ui)) {
        long long frame = now_ms + ui->theme.spinner_interval_ms;
        if (next_ms < 0 || frame < next_ms) {
            next_ms = frame;
        }
    }
    if (ui->build_pid > 0) {
        long long elapsed_ms = now_ms - ui->build_started_ms;
        long long build_next_ms = ui->build_started_ms + spinner_next_ms(&ui->theme, elapsed_ms);
        if (next_ms < 0 || build_next_ms < next_ms) {
            next_ms = build_next_ms;
        }
    }
    bool picture_moves = ui->theme.welcome_widget == nullptr &&
                         (ui->theme.blink_rows > 0 || ui->theme.gesture_count > 0 || ui->mascot.glint > 0);
    if (ui->welcome_drawn && ui->widget_interval_ms > 0 && !ui->extensions.open && !dragging_rows(ui)) {
        long long frame = now_ms + ui->widget_interval_ms;
        if (next_ms < 0 || frame < next_ms) {
            next_ms = frame;
        }
    }
    if (ui->welcome_drawn && picture_moves && (next_ms < 0 || ui->mascot.next_ms < next_ms)) {
        next_ms = ui->mascot.next_ms;
    }
    bool moving = ui->welcome_leaving_ms > 0 || ui->welcome_slide_ms > 0;
    if (moving && (next_ms < 0 || now_ms + transition_frame_ms < next_ms)) {
        next_ms = now_ms + transition_frame_ms;
    }
    if (ui->done_until_ms && !dragging_rows(ui) && !ui->extensions.open) {
        long long frame = ui->done_until_ms - done_fade_ms;
        if (frame <= now_ms) frame = now_ms + 40;
        if (frame > ui->done_until_ms) frame = ui->done_until_ms;
        if (next_ms < 0 || frame < next_ms) next_ms = frame;
    }
    if (!dragging_rows(ui) && ui->confirmation_until_ms > 0 && (next_ms < 0 || ui->confirmation_until_ms < next_ms)) {
        next_ms = ui->confirmation_until_ms;
    }
    if (ui->drag_direction && (next_ms < 0 || ui->drag_next_ms < next_ms)) {
        next_ms = ui->drag_next_ms;
    }
    if (ui->chord_length && (next_ms < 0 || ui->chord_deadline < next_ms)) {
        next_ms = ui->chord_deadline;
    }
    if (next_ms < 0) {
        return -1;
    }
    if (next_ms <= now_ms) {
        return 0;
    }
    return (int)(next_ms - now_ms);
}

// ---- Setup and the loop -------------------------------------------------

// Sends Phi's own stderr into a pipe the UI reads, so messages appear in
// the chat instead of on top of the screen.
// ---- The model list -----------------------------------------------------

// Fetches a newer model list in the background if the cache is old. The
// fetch reports what goes wrong on stderr, which shows as a notice.
static void start_models_refresh(Ui *ui)
{
    if (!models_stale()) {
        return;
    }
    int done_pipe[2];
    if (pipe2(done_pipe, O_CLOEXEC) != 0) {
        report("creating a pipe failed: %s", strerror(errno));
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        report("fetching the model list failed: %s", strerror(errno));
        close(done_pipe[0]);
        close(done_pipe[1]);
        return;
    }
    if (pid == 0) {
        term_forget_in_child();
        close(done_pipe[0]);
        // The list is large; this child has nothing else to do with memory.
        ModelList *list = malloc(sizeof *list);
        bool ok = list != nullptr && models_fetch(list) && models_save(list);
        if (!ok) {
            _exit(1);
        }
        _exit(0);
    }
    close(done_pipe[1]);
    ui->models_pid = pid;
    ui->models_done_fd = done_pipe[0];
}

static void finish_models_refresh(Ui *ui)
{
    close(ui->models_done_fd);
    ui->models_done_fd = -1;
    int status = 0;
    pid_t waited = waitpid(ui->models_pid, &status, 0);
    ui->models_pid = -1;
    if (waited < 0) {
        report("collecting the model fetch failed: %s", strerror(errno));
        return;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        // A list that cannot be read keeps the one in use.
        ModelList *fresh = malloc(sizeof *fresh);
        if (fresh == nullptr) {
            report("out of memory");
            return;
        }
        if (models_load(fresh) && fresh->count > 0) {
            extensions_add_models(fresh);
            ui->models = *fresh;
            ui->has_server_models = true;
        }
        free(fresh);
    }
}

static bool capture_stderr(Ui *ui)
{
    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        report("creating a pipe failed: %s", strerror(errno));
        return false;
    }
    ui->saved_stderr = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    if (ui->saved_stderr < 0 || dup2(fds[1], STDERR_FILENO) < 0) {
        report("redirecting messages failed: %s", strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    close(fds[1]);
    ui->own_errors_fd = fds[0];
    return true;
}

static void release_stderr(Ui *ui)
{
    if (ui->saved_stderr >= 0) {
        // Nothing useful can be done if this fails; stderr stays the pipe.
        int restored = dup2(ui->saved_stderr, STDERR_FILENO);
        (void)restored;
        close(ui->saved_stderr);
        ui->saved_stderr = -1;
    }
    if (ui->own_errors_fd >= 0) {
        close(ui->own_errors_fd);
        ui->own_errors_fd = -1;
    }
}

// The working directory, with ~ for the home directory.
static bool current_path(char *out, size_t size)
{
    if (getcwd(out, size) == nullptr) {
        report("finding the working directory failed: %s", strerror(errno));
        return false;
    }
    abbreviate_home(out, strlen(out));
    return true;
}

// The offscreen preview needs the same drawing state, but no terminal,
// watches, model cache, chat selection or runner.
static bool ui_allocate(Ui *ui)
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

static bool ui_init(Ui *ui, const UiOptions *options)
{
    if (!ui_allocate(ui)) {
        return false;
    }
    ui->temporary = options->temporary;
    ui->has_server_models = models_load(&ui->models) && ui->models.count > 0;
    extensions_add_models(&ui->models);
    if (!bindings_load(&ui->bindings)) {
        add_notice_str(ui, BLOCK_ERROR, "could not load bindings; check phi.config");
    }
    if (!theme_load(&ui->theme, ui->theme_name, sizeof ui->theme_name)) {
        return false;
    }
    if (!current_path(ui->path, sizeof ui->path)) {
        return false;
    }
    snprintf(ui->model, sizeof ui->model, "%s", default_model);
    snprintf(ui->effort, sizeof ui->effort, "%s", default_effort);
    if (options->resume_id != nullptr) {
        if (!chat_open(&ui->chat, options->resume_id)) {
            return false;
        }
        ui->has_chat = true;
        if (ui->chat.temporary) {
            report("%s is a temporary chat; only the window that made it shows it", options->resume_id);
            return false;
        }
        snprintf(ui->model, sizeof ui->model, "%s", ui->chat.model.data);
        snprintf(ui->effort, sizeof ui->effort, "%s", ui->chat.effort.data);
        follow_events(ui);
    }
    if (options->model != nullptr) {
        snprintf(ui->model, sizeof ui->model, "%s", options->model);
    }
    if (options->effort != nullptr) {
        snprintf(ui->effort, sizeof ui->effort, "%s", options->effort);
    }
    welcome_again(ui);
    // A chat that has begun shows the welcome only if the theme keeps it.
    if (ui->has_chat && ui->chat.count > 0 && !ui->theme.welcome_keep) {
        ui->welcome_gone = true;
    }
    if (options->check_only) {
        return true;
    }
    chat_sweep_temporary();
    char directory[4096];
    if (!chat_directory(directory, sizeof directory)) {
        return false;
    }
    ui->watch_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    uint32_t mask = IN_MODIFY | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB;
    if (ui->watch_fd < 0 || inotify_add_watch(ui->watch_fd, directory, mask) < 0) {
        report("watching %s failed: %s", directory, strerror(errno));
        return false;
    }
    if (options->board) {
        open_board(ui);
    }
    if (ui->has_chat) {
        bool marked = chat_mark_seen(ui->chat.id, (long long)ui->chat.file_bytes);
        (void)marked;
    }
    return true;
}

static void ui_free(Ui *ui)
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
    end_drag(ui);
    screen_free(&ui->screen);
    forget_submission(ui);
    editor_free(&ui->editor);
    keys_free(&ui->keys);
    theme_free(&ui->theme);
    free(ui->notices);
}

static bool resize(Ui *ui)
{
    ui->hover_row = -1;
    end_drag(ui);
    int rows = 0;
    int columns = 0;
    if (!term_size(&rows, &columns)) {
        return false;
    }
    if (rows == ui->screen.rows && columns == ui->screen.columns) {
        return true;
    }
    return screen_resize(&ui->screen, rows, columns);
}

static void drain(int fd)
{
    char bytes[256];
    while (read(fd, bytes, sizeof bytes) > 0) {
        // Only that something arrived matters.
    }
}

// Reads what changed in the chats folder. Changes to the chat shown are
// read by watch_runner on every pass; the board reads the chats again.
static void read_changes(Ui *ui)
{
    alignas(struct inotify_event) char bytes[16 * 1024];
    while (true) {
        ssize_t got = read(ui->watch_fd, bytes, sizeof bytes);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            // EAGAIN: all read. Any other error would only end the watching,
            // and the board can still be read again by hand.
            return;
        }
        size_t offset = 0;
        while (offset < (size_t)got) {
            const struct inotify_event *event = (const struct inotify_event *)(bytes + offset);
            offset += sizeof *event + event->len;
            const char *name = "";
            if (event->len > 0) {
                name = event->name;
            }
            // A response's events change too often to read every chat for.
            bool events_file = strstr(name, ".events") != nullptr;
            if (!events_file) {
                ui->board.stale = true;
            }
        }
    }
}

static bool loop(Ui *ui)
{
    while (!ui->quit) {
        // The runner writes the chat and its events as it goes; show them.
        // Keep the transcript stable until the selected cells are copied.
        if (!dragging_rows(ui)) {
            watch_runner(ui);
        }
        long long now_ms = monotonic_ms();
        if (ui->chord_length && now_ms >= ui->chord_deadline && !flush_chord(ui)) {
            return false;
        }
        if (ui->board.open && ui->board.mode != BOARD_RENAME &&
            (now_ms - ui->board.read_ms >= board_age_refresh_ms ||
             (ui->board.stale && now_ms - ui->board.read_ms >= board_refresh_ms))) {
            board_read(&ui->board);
        }
        bool moved = mascot_step(&ui->mascot, &ui->theme, now_ms);
        // Each pass draws anyway; the step only moves the picture on.
        (void)moved;
        if (!render(ui)) {
            return false;
        }
        // A negative descriptor (no fetch running, no watch) is skipped.
        struct pollfd fds[7] = {
            {STDIN_FILENO, POLLIN, 0},
            {term_resize_fd(), POLLIN, 0},
            {ui->own_errors_fd, POLLIN, 0},
            {ui->models_done_fd, POLLIN, 0},
            {ui->watch_fd, POLLIN, 0},
            {ui->build_fd, POLLIN, 0},
            shell_poll(&ui->shell),
        };
        int timeout_ms = wait_ms(ui);
        int ready = poll(fds, sizeof fds / sizeof fds[0], timeout_ms);
        ui->hover_only = false;
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready < 0) {
            report("waiting for input failed: %s", strerror(errno));
            return false;
        }
        if (ready == 0 && keys_pending_escape(&ui->keys)) {
            if (!keys_flush_escape(&ui->keys, on_key, ui)) {
                return false;
            }
        }
        if ((fds[1].revents & POLLIN) != 0) {
            drain(term_resize_fd());
            if (!resize(ui)) {
                return false;
            }
        }
        if ((fds[0].revents & (POLLIN | POLLHUP)) != 0) {
            ui->hover_only = ready == 1 && timeout_ms < 0;
            char bytes[4096];
            ssize_t got = read(STDIN_FILENO, bytes, sizeof bytes);
            if (got == 0) {
                // The terminal went away.
                return true;
            }
            if (got > 0 && !keys_feed(&ui->keys, bytes, (size_t)got, on_key, ui)) {
                return false;
            }
        }
        if (fds[6].revents && !shell_pump(&ui->shell, fds[6].revents)) {
            if (ui->shell.open) {
                ui->chord_length = 0;
            }
            shell_close(&ui->shell);
            screen_invalidate(&ui->screen);
        }
        if ((fds[2].revents & POLLIN) != 0) {
            bool still_open = read_lines(ui, ui->own_errors_fd, &ui->own_errors_in);
            (void)still_open;
        }
        if ((fds[3].revents & (POLLIN | POLLHUP)) != 0) {
            finish_models_refresh(ui);
            update_completion(ui);
        }
        if ((fds[4].revents & POLLIN) != 0) {
            read_changes(ui);
        }
        if ((fds[5].revents & (POLLIN | POLLHUP)) != 0) {
            read_build(ui);
        }
    }
    return true;
}

// What to say on leaving, about the chat left.
static void say_goodbye(Ui *ui)
{
    if (!ui->has_chat) {
        return;
    }
    RunnerState state;
    bool working = runner_state(ui->chat.id, &state) && state.working;
    if (working) {
        fprintf(stderr, "chat %s goes on in the background  (watch: phi --resume %s, stop: phi stop %s)\n",
                ui->chat.id, ui->chat.id, ui->chat.id);
        return;
    }
    fprintf(stderr, "chat %s  (continue with: phi --resume %s)\n", ui->chat.id, ui->chat.id);
}

bool ui_run(const UiOptions *options)
{
    remember_exe_path();
    Ui *ui = malloc(sizeof *ui);
    if (ui == nullptr) {
        report("out of memory");
        return false;
    }
    if (!ui_init(ui, options)) {
        ui_free(ui);
        free(ui);
        return false;
    }
    if (options->check_only) {
        ui_free(ui);
        free(ui);
        return true;
    }
    if (!term_open()) {
        ui_free(ui);
        free(ui);
        return false;
    }
    bool ok = resize(ui) && capture_stderr(ui);
    if (ok && ui->has_chat) {
        chat_check_images(&ui->chat);
    }
    if (ok) {
        start_models_refresh(ui);
        ok = loop(ui);
    }
    if (ui->build_pid > 0) {
        // Leaving stops the build; its compilers are in its group.
        int stopped = kill(-ui->build_pid, SIGTERM);
        (void)stopped;
        int status = 0;
        pid_t waited = 0;
        do {
            waited = waitpid(ui->build_pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        close(ui->build_fd);
    }
    if (ui->models_pid > 0) {
        // Leaving does not wait for a slow server.
        int killed = kill(ui->models_pid, SIGTERM);
        (void)killed;
        finish_models_refresh(ui);
    }
    release_stderr(ui);
    term_close();
    if (ui->has_chat && ui->chat.temporary) {
        leave_chat(ui);
    }
    say_goodbye(ui);
    if (ui->has_chat) {
        bool marked = chat_mark_seen(ui->chat.id, (long long)ui->chat.file_bytes);
        (void)marked;
    }
    ui_free(ui);
    free(ui);
    return ok;
}
