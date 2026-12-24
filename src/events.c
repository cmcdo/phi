#include "events.h"

#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr size_t max_summary_columns = 120;

static const char *const kind_names[] = {
    [EVENT_TEXT] = "text",
    [EVENT_REASONING] = "reasoning",
    [EVENT_REASONING_BREAK] = "reasoning_break",
    [EVENT_STREAM_END] = "stream_end",
    [EVENT_TOOL_START] = "tool_start",
    [EVENT_TOOL_DONE] = "tool_done",
    [EVENT_NOTICE] = "notice",
    [EVENT_COMPACTING] = "compacting",
    [EVENT_RESTART] = "restart",
};
constexpr size_t kind_count = sizeof kind_names / sizeof kind_names[0];

void events_init_print(Events *events)
{
    events->publish = nullptr;
    events->mode = EVENTS_PRINT;
    events->fd = -1;
    events->last_printed = EVENT_NOTICE;
    events->printed_any = false;
    events->styled = isatty(STDERR_FILENO) == 1;
}

// Opens a new empty file beside path and moves it into place, so a reader
// holding the old one sees it was replaced.
static int create_replacement(const char *path)
{
    char temporary[4300];
    snprintf(temporary, sizeof temporary, "%s.new", path);
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        report("create %s: %s", temporary, strerror(errno));
        return -1;
    }
    if (rename(temporary, path) != 0) {
        report("rename %s: %s", temporary, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

bool events_init_file(Events *events, const char *path)
{
    events->publish = nullptr;
    events->mode = EVENTS_FILE;
    events->token[0] = '\0';
    events->last_printed = EVENT_NOTICE;
    events->printed_any = false;
    events->styled = false;
    int needed = snprintf(events->path, sizeof events->path, "%s", path);
    if (needed < 0 || (size_t)needed >= sizeof events->path) {
        report("the events path is too long");
        events->fd = -1;
        return false;
    }
    events->fd = create_replacement(path);
    return events->fd >= 0;
}

void events_close(Events *events)
{
    if (events->fd >= 0) {
        close(events->fd);
        events->fd = -1;
    }
}

bool events_begin_response(Events *events)
{
    switch (events->mode) {
    case EVENTS_PRINT:
        return true;
    case EVENTS_FILE: {
        int fd = create_replacement(events->path);
        if (fd < 0) {
            return false;
        }
        events_close(events);
        events->fd = fd;
        return true;
    }
    }
    return false;
}

Event event_make(EventKind kind)
{
    Event event;
    memset(&event, 0, sizeof event);
    event.kind = kind;
    event.text = "";
    event.detail = "";
    return event;
}

// ---- Printing -----------------------------------------------------------

static bool emit(FILE *stream, const char *text, size_t length)
{
    if (fwrite(text, 1, length, stream) != length || fflush(stream) != 0) {
        report("writing output failed");
        return false;
    }
    return true;
}

static bool emit_str(FILE *stream, const char *text)
{
    return emit(stream, text, strlen(text));
}

// Ends the reasoning or answer being printed, if any, before other output.
static bool finish_stream_output(Events *events)
{
    if (!events->printed_any) {
        return true;
    }
    events->printed_any = false;
    if (events->last_printed == EVENT_REASONING) {
        bool ok = true;
        if (events->styled) {
            ok = emit_str(stderr, "\x1b[0m");
        }
        return ok && emit_str(stderr, "\n\n");
    }
    return emit_str(stdout, "\n");
}

static bool print_stream(Events *events, const Event *event)
{
    if (events->printed_any && events->last_printed != event->kind) {
        if (!finish_stream_output(events)) {
            return false;
        }
    }
    if (!events->printed_any && event->kind == EVENT_REASONING && events->styled) {
        if (!emit_str(stderr, "\x1b[2m")) {
            return false;
        }
    }
    events->printed_any = true;
    events->last_printed = event->kind;
    FILE *target = stdout;
    if (event->kind == EVENT_REASONING) {
        target = stderr;
    }
    return emit(target, event->text, event->text_length);
}

// The first line of text, cut to max_summary_columns bytes.
static int first_line_length(const char *text, size_t length)
{
    const char *newline = memchr(text, '\n', length);
    if (newline != nullptr) {
        length = (size_t)(newline - text);
    }
    if (length > max_summary_columns) {
        length = max_summary_columns;
    }
    return (int)length;
}

static bool print_event(Events *events, const Event *event)
{
    const char *dim = "";
    const char *plain = "";
    if (events->styled) {
        dim = "\x1b[2m";
        plain = "\x1b[0m";
    }
    switch (event->kind) {
    case EVENT_TEXT:
    case EVENT_REASONING:
        return print_stream(events, event);
    case EVENT_REASONING_BREAK:
        if (events->printed_any && events->last_printed == EVENT_REASONING) {
            return emit_str(stderr, "\n\n");
        }
        return true;
    case EVENT_STREAM_END:
        if (!finish_stream_output(events)) {
            return false;
        }
        if (event->completed) {
            fprintf(stderr, "%s[%lld in, %lld cached, %lld out]%s\n", dim, event->input_tokens, event->cached_tokens,
                    event->output_tokens, plain);
        }
        return true;
    case EVENT_TOOL_START:
        return finish_stream_output(events);
    case EVENT_TOOL_DONE:
        fprintf(stderr, "› %.*s\n  %s%.*s%s\n", first_line_length(event->text, event->text_length), event->text, dim,
                first_line_length(event->detail, event->detail_length), event->detail, plain);
        return true;
    case EVENT_NOTICE:
        if (!finish_stream_output(events)) {
            return false;
        }
        fprintf(stderr, "%.*s\n", (int)event->text_length, event->text);
        return true;
    case EVENT_RESTART:
        return true;
    case EVENT_COMPACTING:
        if (!finish_stream_output(events)) {
            return false;
        }
        fprintf(stderr, "compacting the chat\n");
        return true;
    }
    return true;
}

// ---- The file -----------------------------------------------------------

static bool send_event(Events *events, const Event *event)
{
    const char *completed = "false";
    if (event->completed) {
        completed = "true";
    }
    Buf line;
    buf_init(&line, 128 * 1024 * 1024);
    bool ok = buf_append_str(&line, "{\"work\":") &&
              json_append_string(&line, events->token, strlen(events->token)) &&
              buf_append_str(&line, ",\"kind\":\"") && buf_append_str(&line, kind_names[event->kind]) &&
              buf_append_str(&line, "\",\"text\":") && json_append_string(&line, event->text, event->text_length) &&
              buf_append_str(&line, ",\"detail\":") &&
              json_append_string(&line, event->detail, event->detail_length);
    if (event->before_bytes > 0) {
        ok = ok && buf_appendf(&line, ",\"before\":%lld", event->before_bytes);
    }
    ok = ok && buf_appendf(&line, ",\"completed\":%s,\"input\":%lld,\"cached\":%lld,\"output\":%lld}\n",
                          completed, event->input_tokens, event->cached_tokens,
                          event->output_tokens);
    size_t done = 0;
    while (ok && done < line.length) {
        ssize_t written = write(events->fd, line.data + done, line.length - done);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            report("sending an event failed: %s", strerror(errno));
            ok = false;
            break;
        }
        done += (size_t)written;
    }
    buf_free(&line);
    return ok;
}

bool events_publish(Events *events)
{
    if (events->publish) {
        if (!events->publish(events->publish_context)) {
            return false;
        }
        events->publish = nullptr;
    }
    return true;
}

bool events_emit(Events *events, const Event *event)
{
    if ((event->kind == EVENT_TEXT || event->kind == EVENT_TOOL_START ||
         event->kind == EVENT_COMPACTING) && !events_publish(events)) {
        return false;
    }
    switch (events->mode) {
    case EVENTS_PRINT:
        return print_event(events, event);
    case EVENTS_FILE:
        return send_event(events, event);
    }
    return false;
}

static bool decode_integer(const JsonDoc *doc, const char *key, long long *out)
{
    *out = 0;
    return json_integer_value(doc, json_get(doc, 0, key), out);
}

bool events_decode(const char *line, size_t length, Event *event, Buf *scratch)
{
    JsonDoc doc;
    if (!json_parse(line, length, &doc)) {
        report("the turn sent an unreadable event");
        return false;
    }
    *event = event_make(EVENT_NOTICE);
    int work = json_get(&doc, 0, "work");
    if (work >= 0 && doc.tokens[work].type == JSON_STRING) {
        size_t n = doc.tokens[work].end - doc.tokens[work].start;
        if (n < sizeof event->token) {
            memcpy(event->token, line + doc.tokens[work].start, n);
        }
    }
    int kind = json_get(&doc, 0, "kind");
    bool known = false;
    for (size_t i = 0; i < kind_count; i++) {
        if (json_string_is(&doc, kind, kind_names[i])) {
            event->kind = (EventKind)i;
            known = true;
        }
    }
    buf_clear(scratch);
    bool ok = known && json_string_value(&doc, json_get(&doc, 0, "text"), scratch);
    size_t text_length = scratch->length;
    ok = ok && buf_append(scratch, "", 1) && json_string_value(&doc, json_get(&doc, 0, "detail"), scratch);
    ok = ok && decode_integer(&doc, "input", &event->input_tokens) &&
         decode_integer(&doc, "cached", &event->cached_tokens) && decode_integer(&doc, "output", &event->output_tokens);
    int completed = json_get(&doc, 0, "completed");
    int before = json_get(&doc, 0, "before");
    if (before >= 0) {
        ok = ok && json_integer_value(&doc, before, &event->before_bytes);
    }
    if (ok && completed >= 0 && doc.tokens[completed].type == JSON_BOOL) {
        // A bool token's text is either "true" or "false".
        event->completed = doc.text[doc.tokens[completed].start] == 't';
    }
    json_free(&doc);
    if (!ok) {
        report("the turn sent an event Phi does not know");
        return false;
    }
    // The text, a NUL, then the detail: both are NUL-terminated.
    event->text = scratch->data;
    event->text_length = text_length;
    event->detail = scratch->data + text_length + 1;
    event->detail_length = scratch->length - text_length - 1;
    return true;
}

// ---- Following the file -------------------------------------------------

void events_tail_init(EventsTail *tail, const char *path)
{
    snprintf(tail->path, sizeof tail->path, "%s", path);
    tail->fd = -1;
    tail->inode = 0;
    buf_init(&tail->partial, 128 * 1024 * 1024);
}

void events_tail_free(EventsTail *tail)
{
    if (tail->fd >= 0) {
        close(tail->fd);
        tail->fd = -1;
    }
    buf_free(&tail->partial);
}

// Opens the file now at the path if it is not the one held.
static bool read_to_end(EventsTail *tail, LineFn on_line, void *context);

// Moves to the file now at the path, if it is another. The writer is done
// with the old one by then, but may have written to it since it was last
// read, so it is read to its end first.
static bool follow_replacement(EventsTail *tail, bool *restarted, LineFn on_line, void *context)
{
    struct stat info;
    if (stat(tail->path, &info) != 0) {
        if (errno != ENOENT) {
            report("stat %s: %s", tail->path, strerror(errno));
            return false;
        }
        if (tail->fd >= 0) {
            bool ok = read_to_end(tail, on_line, context);
            close(tail->fd);
            tail->fd = -1;
            tail->inode = 0;
            *restarted = true;
            return ok;
        }
        return true;
    }
    if (tail->fd >= 0 && (unsigned long long)info.st_ino == tail->inode) {
        return true;
    }
    int fd = open(tail->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            // Replaced again between stat and open: next time.
            return true;
        }
        report("open %s: %s", tail->path, strerror(errno));
        return false;
    }
    struct stat opened;
    if (fstat(fd, &opened) != 0) {
        report("stat %s: %s", tail->path, strerror(errno));
        close(fd);
        return false;
    }
    if (tail->fd >= 0) {
        bool ok = read_to_end(tail, on_line, context);
        close(tail->fd);
        if (!ok) {
            close(fd);
            tail->fd = -1;
            tail->inode = 0;
            return false;
        }
    }
    tail->fd = fd;
    tail->inode = (unsigned long long)opened.st_ino;
    buf_clear(&tail->partial);
    *restarted = true;
    return true;
}

// Reads from fd to its end, passing on whole lines.
static bool read_to_end(EventsTail *tail, LineFn on_line, void *context)
{
    char bytes[64 * 1024];
    while (true) {
        ssize_t got = read(tail->fd, bytes, sizeof bytes);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            report("read %s: %s", tail->path, strerror(errno));
            return false;
        }
        if (got == 0) {
            return true;
        }
        if (!buf_append(&tail->partial, bytes, (size_t)got)) {
            // A line past the limit cannot be shown; start clean.
            buf_clear(&tail->partial);
            continue;
        }
        take_lines(&tail->partial, on_line, context);
    }
}

bool events_tail_read(EventsTail *tail, bool *restarted, LineFn on_line, void *context)
{
    *restarted = false;
    bool held_before = tail->fd >= 0;
    if (held_before && !read_to_end(tail, on_line, context)) {
        return false;
    }
    if (!follow_replacement(tail, restarted, on_line, context)) {
        return false;
    }
    // A new file is read on the next call, once the caller has let go of
    // what the old one said.
    return true;
}
