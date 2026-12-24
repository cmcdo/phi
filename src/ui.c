#include "ui.h"
#include "ui_internal.h"

#include "clipboard.h"
#include "runner.h"
#include "term.h"
#include "tools.h"
#include "video.h"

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
// Frames of the welcome's transition and slide come this often.
constexpr long long transition_frame_ms = 16;

// The file Phi was started from, read at the start: /restart runs what is
// at that path then, which a rebuild may have replaced.
static char exe_path[PATH_MAX];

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
        ui_add_notice(ui, BLOCK_ERROR, line, length);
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

// ---- Work ---------------------------------------------------------------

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
    ui_on_event_line(context, line, length);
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
            ui_clear_response(ui);
        }
    }
}

static void restart(Ui *ui, bool automatic);

static bool allow_agent_restart(Ui *ui, const char *id)
{
    if (!ui->has_chat || strcmp(id, ui->chat.id) || ui->temporary || ui->chat.temporary ||
        ui->editor.text.length || ui->image_count || ui->shell.session || ui->board.open || ui->extensions.open ||
        ui->selecting_rows || ui->chord_length || ui->keys.in_paste || runner_has_queued(id)) {
        ui_add_notice_str(ui, BLOCK_NOTICE, "automatic restart skipped to keep your session intact; use /restart when ready");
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
    ui_refresh_chat(ui);
    bool working = state.working && state.started_ms > 0;
    if (working) {
        long long started_ms = monotonic_ms() - (wall_time_ms() - state.started_ms);
        if (!ui->turn.working) {
            ui_begin_turn(ui, started_ms);
        }
        ui->turn.started_ms = started_ms;
        ui->turn.working = true;
        read_events(ui);
    } else if (ui->turn.working) {
        ui->turn.working = false;
        ui_clear_live(ui);
    }
    if (!state.working && runner_has_queued(ui->chat.id)) {
        if (!ui->turn.stranded) {
            ui_add_notice_str(ui, BLOCK_ERROR, "work is waiting without a runner; /resume runs it");
        }
        ui->turn.stranded = true;
    } else {
        ui->turn.stranded = false;
    }
    if (ui->turn.sent_token[0] != '\0') {
        const RunRecord *run = chat_find_run(&ui->chat, ui->turn.sent_token);
        bool ended = run != nullptr;
        bool done = ended && run->outcome == RUN_DONE;
        bool lost = !ended && !state.working;
        if (done && !working) {
            // A fast final response can finish between two passes of the UI.
            read_events(ui);
            ui_clear_live(ui);
        }
        if (ended || lost) {
            bool requested = done && !strcmp(ui->turn.restart_token, ui->turn.sent_token) &&
                             (!working || !strcmp(state.token, ui->turn.sent_token));
            ui->turn.sent_token[0] = '\0';
            ui->turn.restart_token[0] = '\0';
            if (requested && ui->build_pid < 0 && allow_agent_restart(ui, ui->chat.id)) {
                restart(ui, true);
                if (ui->build_pid > 0) {
                    snprintf(ui->restart_chat, sizeof ui->restart_chat, "%s", ui->chat.id);
                }
            }
        }
        if (lost && !ui->turn.stranded) {
            ui_add_notice_str(ui, BLOCK_ERROR, "runner stopped without a result");
        }
    }
    if (!ui_turn_running(ui)) {
        ui->turn.stops_sent = 0;
    }
    if (ui->submitted.token[0] && (ui->chat.count != ui->submitted.after_items || !state.working ||
                                   chat_find_run(&ui->chat, ui->submitted.token))) {
        ui_forget_submission(ui);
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
            ui_add_notice_str(ui, BLOCK_ERROR, "This mode only accepts typed text. Leave the mode first.");
            return false;
        }
        Buf error;
        buf_init(&error, max_notice_bytes);
        bool valid = !ext->mode_validate || ext->mode_validate(ui->mode.state, text, &error);
        if (!valid) ui_add_notice_str(ui, BLOCK_ERROR, error.data ? error.data : "Invalid message");
        buf_free(&error);
        if (!valid) return false;
        if (!buf_appendf(&payload, "%s\n%s\n%s", ext->command.name, ui->mode.state, text)) {
            buf_free(&payload);
            return false;
        }
        kind = WORK_EXTENSION;
    }
    Work work = {kind, payload.data ? payload.data : text, ui->model, ui->effort, images, image_count};
    bool behind = ui_turn_running(ui);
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
        ui_forget_submission(ui);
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
        // Sending follows the reply, but an automatic restart should return
        // to where the reader was before pressing Enter.
        ui->turn.before_send = ui_scroll_position(ui);
        snprintf(ui->turn.sent_token, sizeof ui->turn.sent_token, "%s", token);
    }
    if (kind == WORK_STEER) {
        refresh_steering(ui);
    } else if (behind) {
        ui_add_notice_str(ui, BLOCK_NOTICE, "queued: it goes when the work in hand is done");
    } else {
        ui_begin_turn(ui, monotonic_ms());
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
    ui_forget_submission(ui);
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
    ui_clear_live(ui);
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
    ui_welcome_again(ui);
    // A chat that has begun shows the welcome only if the theme keeps it.
    if (ui->chat.count > 0 && !ui->theme.welcome_keep) {
        ui->welcome_gone = true;
    }
    screen_invalidate(&ui->screen);
    bool marked = chat_mark_seen(id, (long long)ui->chat.file_bytes);
    (void)marked;
    return true;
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
    ui_add_notice_str(ui, BLOCK_NOTICE, text);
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
        ui_add_notice_str(ui, BLOCK_ERROR, message);
        return;
    }
    for (int i = 0; i < model->effort_count; i++) {
        if (strcmp(model->efforts[i], ui->effort) == 0) {
            return;
        }
    }
    snprintf(message, sizeof message, "%s does not list effort %s", ui->model, ui->effort);
    ui_add_notice_str(ui, BLOCK_ERROR, message);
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
        ui_add_notice_str(ui, BLOCK_ERROR, "that name is too long");
        return;
    }
    snprintf(setting, size, "%s", value);
    snprintf(message, sizeof message, "%s · %s", what, setting);
    confirm(ui, message);
    warn_unlisted(ui);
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
            ui_add_notice_str(ui, BLOCK_NOTICE, message.data);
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
    ui_forget_heights(ui);
    ui->expanded_count = 0;
    snprintf(ui->theme_name, sizeof ui->theme_name, "%s", name);
    bool chat_empty = !ui->has_chat || ui->chat.count == 0;
    ui_welcome_again(ui);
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
        ui_add_notice_str(ui, BLOCK_ERROR, video ? "usage: /video FILE" : "usage: /image FILE");
        return;
    }
    if (ui->image_count == max_prompt_images) {
        ui_add_notice_str(ui, BLOCK_ERROR, "no more attachments fit in one prompt");
        return;
    }
    char expanded[PATH_MAX];
    const char *home = getenv("HOME");
    if (video && !strncmp(path, "~/", 2) && home) {
        int n = snprintf(expanded, sizeof expanded, "%s%s", home, path + 1);
        if (n < 0 || (size_t)n >= sizeof expanded) {
            ui_add_notice_str(ui, BLOCK_ERROR, "that path is too long");
            return;
        }
        path = expanded;
    }
    if (!video && !chat_file_is_image(path)) {
        ui_add_notice_str(ui, BLOCK_ERROR, "that is not a PNG, JPEG, GIF or WebP image");
        return;
    }
    // The runner works elsewhere, so it gets the full path.
    char full[PATH_MAX];
    if (realpath(path, full) == nullptr) {
        char message[512];
        snprintf(message, sizeof message, "%.400s: %s", path, strerror(errno));
        ui_add_notice_str(ui, BLOCK_ERROR, message);
        return;
    }
    if ((video && !video_tag_path(full, sizeof full)) || strlen(full) >= sizeof ui->images[0]) {
        ui_add_notice_str(ui, BLOCK_ERROR, "that path is too long");
        return;
    }
    snprintf(ui->images[ui->image_count], sizeof ui->images[0], "%s", full);
    ui->image_count++;
}

static void copy_to_clipboard(Ui *ui, const char *text, size_t length)
{
    ui->confirmation_until_ms = 0;
    if (!clipboard_copy(text, length)) {
        ui_add_notice_str(ui, BLOCK_ERROR, "could not copy with wl-copy");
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
    ui_add_notice_str(ui, BLOCK_NOTICE, "no answer to copy yet");
}

static void branch_chat(Ui *ui, const char *argument)
{
    if (!ui->has_chat || ui->temporary) {
        ui_add_notice_str(ui, BLOCK_ERROR, "branch needs a saved chat");
        return;
    }
    size_t back = 0;
    if (*argument != '\0') {
        char *end;
        errno = 0;
        back = strtoul(argument, &end, 10);
        if (errno != 0 || *end != '\0' || *argument == '-') {
            ui_add_notice_str(ui, BLOCK_ERROR, "usage: /branch [number of prompts to go back]");
            return;
        }
    }
    if (ui_turn_running(ui) && back == 0) {
        ui_add_notice_str(ui, BLOCK_NOTICE, "still working; /branch 1 branches before the latest prompt");
        return;
    }
    char parent[32];
    snprintf(parent, sizeof parent, "%s", ui->chat.id);
    char id[32];
    if (chat_branch(&ui->chat, back, id) && switch_chat(ui, id)) {
        char line[128];
        snprintf(line, sizeof line, "branched from %s · %s", parent, id);
        ui_add_notice_str(ui, BLOCK_NOTICE, line);
    }
}

static void new_chat(Ui *ui)
{
    char left[32];
    left[0] = '\0';
    if (ui->has_chat && !ui->chat.temporary && ui_turn_running(ui)) {
        snprintf(left, sizeof left, "%s", ui->chat.id);
    }
    leave_chat(ui);
    ui_welcome_again(ui);
    if (left[0] != '\0') {
        char message[256];
        snprintf(message, sizeof message, "chat %s goes on in the background; /board shows it", left);
        ui_add_notice_str(ui, BLOCK_NOTICE, message);
    }
}

static void extensions_command(Ui *ui, const char *argument)
{
    ExtensionView *view = &ui->extensions;
    if (!extensions_list(&view->list, exe_path)) {
        ui_add_notice_str(ui, BLOCK_ERROR, "cannot read extensions or phi.config");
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
        ui_add_notice_str(ui, BLOCK_ERROR, "usage: /extensions [enable|disable|info NAME]");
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
            ui_add_notice_str(ui, BLOCK_ERROR, "extension source not found beside this binary");
        } else if (!extension_disable(entry, disable)) {
            ui_add_notice_str(ui, BLOCK_ERROR, "could not update phi.config");
        } else {
            char message[384];
            snprintf(message, sizeof message, "%s · %s", name, ui_extension_status(entry));
            ui_add_notice_str(ui, BLOCK_NOTICE, message);
        }
        return;
    }
    ui_add_notice_str(ui, BLOCK_ERROR, "unknown extension; /extensions lists installed extensions");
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
            ui_add_notice_str(ui, BLOCK_ERROR, "could not update phi.config");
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
            ui_add_notice(ui, kind, notice.data + at, end - at);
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
            ui_add_notice_str(ui, BLOCK_ERROR, "usage: /queue TEXT");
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
            ui_add_notice_str(ui, BLOCK_NOTICE, "there is nothing to compact yet");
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
            ui_add_notice_str(ui, BLOCK_ERROR, error);
        }
    } else if (command_is(text, "/board")) {
        if (ui->temporary) {
            ui_add_notice_str(ui, BLOCK_ERROR, "a temporary chat stays on its own; quitting ends it");
            return;
        }
        open_board(ui);
    } else if (command_is(text, "/restart")) {
        restart(ui, false);
    } else if (command_is(text, "/resume")) {
        if (!ui->has_chat || !runner_resume(ui->chat.id)) {
            ui_add_notice_str(ui, BLOCK_ERROR, "no pending work resumed");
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
            ui_add_notice_str(ui, ok ? BLOCK_NOTICE : BLOCK_ERROR, notice.data ? notice.data : "Extension command failed");
            buf_free(&notice);
            return;
        }
        ui_add_notice_str(ui, BLOCK_ERROR, "unknown command; /help lists them");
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
            ui_add_notice_str(ui, BLOCK_ERROR, "usage: /queue TEXT");
            return;
        }
    } else if (ui_turn_running(ui) && ui->image_count == 0 && ui->turn.stops_sent == 0) {
        kind = WORK_STEER;
    }
    if (start_turn(ui, kind, prompt, true)) {
        editor_clear(&ui->editor);
    }
}

// ---- Keys ---------------------------------------------------------------

static void scroll_by(Ui *ui, int rows)
{
    // Explicit scrolling after a send supersedes its saved position.
    ui->turn.before_send.scroll = 0;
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
    ui_clear_live(ui);
    editor_clear(&ui->editor);
    buf_free(&ui->editor.text);
    ui->editor.text = ui->submitted.text;
    ui->submitted.text = (Buf){};
    ui->editor.cursor = ui->submitted.cursor;
    ui->image_count = ui->submitted.image_count;
    memcpy(ui->images, ui->submitted.images, ui->image_count * sizeof ui->images[0]);
    ui_forget_submission(ui);
    ui->hover_only = false;
    update_completion(ui);
    return true;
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
    if (ui_word_is(ui, chosen->text)) {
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
        ui->extensions.open || ui->board.open || ui->shell.open || ui_menu_open(ui)) {
        return (ToolGroup){0};
    }
    return ui->tool_rows[index];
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
        ui_add_notice_str(ui, BLOCK_ERROR, "could not collect selected text");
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
            ui_end_drag(ui);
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
            ui_add_notice_str(ui, BLOCK_ERROR, "terminal input buffer full");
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
            ui_end_drag(ui);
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
            if (ui->select_from != ui->select_to && !ui_menu_open(ui)) {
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
            ui_end_drag(ui);
            return true;
        }
        ui_end_drag(ui);
        ui->hover_row = key->row;
        ToolGroup group = tool_at_row(ui, key->row);
        if (group.end == 0) {
            return true;
        }
        ui_forget_heights(ui);
        for (size_t i = 0; i < ui->expanded_count; i++) {
            if (ui->expanded[i].first == group.first) {
                ui->expanded_count--;
                ui->expanded[i] = ui->expanded[ui->expanded_count];
                return true;
            }
        }
        if (ui->expanded_count == sizeof ui->expanded / sizeof ui->expanded[0]) {
            ui_add_notice_str(ui, BLOCK_NOTICE, "close a group or use Ctrl-O to expand all");
        } else {
            ui->expanded[ui->expanded_count] = group;
            ui->expanded_count++;
        }
        return true;
    }
    if (key->kind == KEY_ESCAPE && ui->editor.mode == MODE_NORMAL && ui_turn_running(ui)) {
        stop_turn(ui);
        return true;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'o') {
        ui->expanded_count = 0;
        ui->theme.tool_compact = !ui->theme.tool_compact;
        ui_forget_heights(ui);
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
        if (ui_turn_running(ui)) {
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
    if (key->kind == KEY_UP && ui_can_edit_steering(ui) && !ui_menu_open(ui)) {
        edit_steering(ui);
        return true;
    }
    if (ui_menu_open(ui) && menu_key(ui, key)) {
        return true;
    }
    if (key->kind == KEY_CONTROL && key->letter == 'v' &&
        (ui->editor.mode == MODE_INSERT || ui->editor.mode == MODE_REPLACE)) {
        const char *error = clipboard_paste(&ui->editor);
        if (error != nullptr) {
            ui_add_notice_str(ui, BLOCK_ERROR, error);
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
        ui_end_drag(ui);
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
static void restart_now(Ui *ui, bool automatic)
{
    // Opened once, so the check and the restart run the same file even if
    // it is rebuilt again meanwhile.
    int exe = open(exe_path, O_RDONLY | O_CLOEXEC);
    if (exe < 0) {
        char message[PATH_MAX + 128];
        snprintf(message, sizeof message, "open %s: %s", exe_path, strerror(errno));
        ui_add_notice_str(ui, BLOCK_ERROR, message);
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
        ui_add_notice_str(ui, BLOCK_ERROR, "the Phi now built did not start (see above); staying on this one");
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
    if (!ui_save_scroll(ui, automatic)) {
        report("saving scroll position failed: %s", strerror(errno));
        close(exe);
        return;
    }
    if (!term_handoff()) {
        unsetenv("PHI_RESTART_VIEW");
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
        if (requested[0] && (!allow_agent_restart(ui, requested) || ui_turn_running(ui))) {
            return;
        }
        restart_now(ui, requested[0] != 0);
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
        ui_add_notice(ui, BLOCK_ERROR, output->data, output->length);
    }
    ui_add_notice_str(ui, BLOCK_ERROR, "the build failed (see above); staying on this Phi");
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
static void restart(Ui *ui, bool automatic)
{
    if (ui->temporary) {
        ui_add_notice_str(ui, BLOCK_ERROR, "a temporary chat cannot restart: it would be deleted");
        return;
    }
    if (exe_path[0] == '\0') {
        ui_add_notice_str(ui, BLOCK_ERROR, "Phi does not know which file it was started from");
        return;
    }
    if (ui->build_pid > 0) {
        ui_add_notice_str(ui, BLOCK_NOTICE, "Phi is already rebuilding");
        return;
    }
    char directory[PATH_MAX];
    snprintf(directory, sizeof directory, "%s", exe_path);
    char *slash = strrchr(directory, '/');
    if (slash == nullptr) {
        ui_add_notice_str(ui, BLOCK_ERROR, "Phi's own path has no folder");
        return;
    }
    *slash = '\0';
    char makefile[PATH_MAX + 16];
    snprintf(makefile, sizeof makefile, "%s/Makefile", directory);
    if (access(makefile, F_OK) != 0) {
        // Not a build folder (an installed Phi): only restart.
        restart_now(ui, automatic);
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
    ui_draw(ui);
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
        ui_draw(ui);
    }
    ToolGroup hover = {0};
    if (!ui->selecting_rows) {
        hover = tool_at_row(ui, ui->hover_row);
    }
    // On an idle screen only a change of highlighted tool group needs
    // a grid comparison. Most mouse motion stays within the same group.
    if (ui->hover_only && !ui->selecting_rows && hover.end == ui->rendered_hover_end) return true;
    ui->rendered_hover_end = hover.end;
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

static long long earlier(long long a, long long b)
{
    return a < b ? a : b;
}

// Absolute deadlines on the chat screen. LLONG_MAX means no timer.
static long long chat_deadline(const Ui *ui, long long now_ms)
{
    long long next = LLONG_MAX;
    bool dragging = dragging_rows(ui);
    if (ui_turn_running(ui)) {
        long long start = ui->turn.started_ms;
        next = start + spinner_next_ms(&ui->theme, now_ms - start);
    }
    if (ui->job_visible && !dragging) {
        next = earlier(next, now_ms + ui->theme.spinner_interval_ms);
    }
    if (ui->build_pid > 0) {
        long long start = ui->build_started_ms;
        next = earlier(next, start + spinner_next_ms(&ui->theme, now_ms - start));
    }
    if (ui->welcome_drawn) {
        if (ui->widget_interval_ms > 0 && !ui->extensions.open && !dragging) {
            next = earlier(next, now_ms + ui->widget_interval_ms);
        }
        if (!ui->theme.welcome_widget &&
            (ui->theme.blink_rows > 0 || ui->theme.gesture_count > 0 || ui->mascot.glint > 0)) {
            next = earlier(next, ui->mascot.next_ms);
        }
    }
    if (ui->welcome_leaving_ms > 0 || ui->welcome_slide_ms > 0) {
        next = earlier(next, now_ms + transition_frame_ms);
    }
    if (ui->done_until_ms && !dragging && !ui->extensions.open) {
        long long frame = ui->done_until_ms - done_fade_ms;
        if (frame <= now_ms) frame = earlier(now_ms + 40, ui->done_until_ms);
        next = earlier(next, frame);
    }
    if (!dragging && ui->confirmation_until_ms > 0) next = earlier(next, ui->confirmation_until_ms);
    if (ui->drag_direction) next = earlier(next, ui->drag_next_ms);
    return next;
}

// Convert the earliest deadline to a poll timeout. Chords apply on every screen.
static int wait_ms(const Ui *ui)
{
    if (keys_pending_escape(&ui->keys)) return escape_wait_ms;
    long long now_ms = monotonic_ms();
    long long next = LLONG_MAX;
    if (ui->board.open) {
        int delay = board_wait_ms(&ui->board, &ui->theme, now_ms);
        if (delay >= 0) next = now_ms + delay;
    } else if (!ui->shell.open) {
        next = chat_deadline(ui, now_ms);
    }
    if (ui->chord_length) next = earlier(next, ui->chord_deadline);
    if (next == LLONG_MAX) return -1;
    return next <= now_ms ? 0 : (int)(next - now_ms);
}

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

// ---- Setup and the loop -------------------------------------------------

// Sends Phi's own stderr into a pipe the UI reads, so messages appear in
// the chat instead of on top of the screen.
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

static bool ui_init(Ui *ui, const UiOptions *options)
{
    if (!ui_allocate(ui)) {
        return false;
    }
    ui->temporary = options->temporary;
    ui->has_server_models = models_load(&ui->models) && ui->models.count > 0;
    extensions_add_models(&ui->models);
    if (!bindings_load(&ui->bindings)) {
        ui_add_notice_str(ui, BLOCK_ERROR, "could not load bindings; check phi.config");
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
    ui_welcome_again(ui);
    // A chat that has begun shows the welcome only if the theme keeps it.
    if (ui->has_chat && ui->chat.count > 0 && !ui->theme.welcome_keep) {
        ui->welcome_gone = true;
    }
    if (options->check_only) {
        return true;
    }
    ui_restore_scroll(ui);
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

static bool resize(Ui *ui)
{
    ui->hover_row = -1;
    ui_end_drag(ui);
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
