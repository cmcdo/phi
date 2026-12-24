// What a running turn reports as it goes: streamed text, tool calls, token
// counts. If a turn is stopped, the runner can keep the text already
// shown as a partial reply before recording the stop in the chat.
//
// Events go one of two ways. For `phi -p` they are printed (answer to
// stdout, the rest to stderr). When a runner works on a chat (runner.h),
// each event is one JSON line in the chat's events file, which any number
// of terminal UIs follow with an EventsTail. The file starts afresh with
// each response, so it holds only what is not in the chat yet. Errors are
// not events: they go to stderr through report().
#pragma once

#include "util.h"

typedef enum {
    // A piece of the answer.
    EVENT_TEXT,
    // A piece of the reasoning summary.
    EVENT_REASONING,
    // A new paragraph of the reasoning summary begins.
    EVENT_REASONING_BREAK,
    // The response ended; if it completed, its items are now in the chat.
    // Carries the token counts (zero when it did not complete).
    EVENT_STREAM_END,
    // A tool started: text is its one-line summary.
    EVENT_TOOL_START,
    // A tool finished and its output is in the chat: text is the summary,
    // detail the last line of the output.
    EVENT_TOOL_DONE,
    // Something the user should know that is not an error ("retrying in 2 s").
    EVENT_NOTICE,
    // Compaction began: the model is writing a summary of the chat.
    EVENT_COMPACTING,
    // Only the UI that submitted this token may act on it, after RUN_DONE.
    EVENT_RESTART,
} EventKind;

typedef struct {
    EventKind kind;
    char token[24];
    // First answer delta only: chat size before committing this response.
    long long before_bytes;
    const char *text;
    size_t text_length;
    const char *detail;
    size_t detail_length;
    bool completed;
    long long input_tokens;
    long long cached_tokens;
    long long output_tokens;
} Event;

typedef enum {
    EVENTS_PRINT,
    EVENTS_FILE,
} EventsMode;

typedef struct {
    EventsMode mode;
    // Publish the staged prompt before the first visible output or action.
    bool (*publish)(void *context);
    void *publish_context;
    char token[24];
    // EVENTS_FILE: the file and its path.
    int fd;
    char path[4200];
    // EVENTS_PRINT: what was printed last, to separate reasoning from text.
    EventKind last_printed;
    bool printed_any;
    bool styled;
} Events;

void events_init_print(Events *events);
// Creates the events file at path, empty.
[[nodiscard]] bool events_init_file(Events *events, const char *path);
void events_close(Events *events);
// A new response begins: the file is replaced by an empty one, so readers
// start again from nothing. Printing needs nothing.
[[nodiscard]] bool events_begin_response(Events *events);

// An event with only kind set; fill in the rest.
Event event_make(EventKind kind);

[[nodiscard]] bool events_publish(Events *events);

// Prints or sends one event. Fails only if the output cannot be written.
[[nodiscard]] bool events_emit(Events *events, const Event *event);

// Decodes one JSON line of an events file. Text fields are copied into
// scratch, which the event points into until it is next used.
[[nodiscard]] bool events_decode(const char *line, size_t length, Event *event, Buf *scratch);

// Follows an events file from its start, through each replacement.
typedef struct {
    char path[4200];
    int fd;
    unsigned long long inode;
    // The start of a line not finished yet.
    Buf partial;
} EventsTail;

void events_tail_init(EventsTail *tail, const char *path);
void events_tail_free(EventsTail *tail);
// Calls on_line for each whole line added since the last read. When the
// file was replaced (or appeared, or went away) it sets *restarted and
// stops: what was read before no longer applies, and the next call reads
// the new file. A missing file is not an error.
[[nodiscard]] bool events_tail_read(EventsTail *tail, bool *restarted, LineFn on_line, void *context);
