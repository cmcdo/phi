// Private to the UI and offline fixtures. ui.c owns the terminal, input and
// polling. ui_state.c applies events and maintains the state ui_draw.c uses
// to lay out a frame. Neither needs a terminal loop to render a preview.
#pragma once

#include "agent.h"
#include "bindings.h"
#include "board.h"
#include "complete.h"
#include "editor.h"
#include "events.h"
#include "extensions.h"
#include "keys.h"
#include "models.h"
#include "motion.h"
#include "screen.h"
#include "shell.h"
#include "theme.h"
#include "transcript.h"
#include <time.h>

constexpr size_t max_notice_bytes = 4096;
constexpr long long done_fade_ms = 400;

typedef struct {
    // Shown after this many chat items.
    size_t after_items;
    BlockKind kind;
    char text[max_notice_bytes];
} Notice;

typedef struct {
    int scroll;
    size_t item;
    int rows;
    int keep;
    int width;
} ScrollPosition;

// The work on the chat shown, as seen from its runner's files.
typedef struct {
    // The runner is at a piece of work.
    bool working;
    // The last work sent from here, until its run record appears.
    char sent_token[32];
    char restart_token[32];
    ScrollPosition before_send;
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
    bool tool_action_shown;
    char fragment[4 * max_dimension + 1];
    char outgoing_fragment[4 * max_dimension + 1];
    long long fragment_rewind_ms;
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
    size_t rendered_hover_end;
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

[[nodiscard]] bool ui_allocate(Ui *ui);
void ui_free(Ui *ui);
ScrollPosition ui_scroll_position(const Ui *ui);
[[nodiscard]] bool ui_save_scroll(const Ui *ui, bool automatic);
void ui_restore_scroll(Ui *ui);
void ui_welcome_again(Ui *ui);
void ui_draw(Ui *ui);

void ui_begin_turn(Ui *ui, long long started_ms);
bool ui_turn_running(const Ui *ui);
void ui_on_event_line(Ui *ui, const char *line, size_t length);
void ui_update_fragment(Ui *ui, long long now_ms);
const char *ui_tool_action(const char *summary);
void ui_clear_response(Ui *ui);
void ui_clear_live(Ui *ui);
void ui_refresh_chat(Ui *ui);
void ui_forget_submission(Ui *ui);

void ui_forget_heights(Ui *ui);
void ui_add_notice(Ui *ui, BlockKind kind, const char *text, size_t length);
void ui_add_notice_str(Ui *ui, BlockKind kind, const char *text);
void ui_end_drag(Ui *ui);

const char *ui_extension_status(const ExtensionEntry *entry);
bool ui_can_edit_steering(const Ui *ui);
bool ui_word_is(const Ui *ui, const char *candidate);
bool ui_menu_open(const Ui *ui);
