#include "codex.h"
#include "video.h"

#include "auth.h"
#include "extensions.h"
#include "events.h"
#include "http.h"
#include "json.h"
#include "sse.h"
#include "util.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

constexpr char codex_host[] = "chatgpt.com";
constexpr char codex_path[] = "/backend-api/codex/responses";
// Reasoning can keep the stream silent for a long time.
constexpr int stream_timeout_ms = 10 * 60 * 1000;
constexpr size_t max_event_bytes = 64 * 1024 * 1024;
constexpr size_t max_error_bytes = 64 * 1024;
constexpr size_t max_pending_bytes = 64 * 1024 * 1024;
constexpr int max_attempts = 3;
static const int retry_delay_s[max_attempts] = {0, 2, 8};

typedef struct {
    SseParser events;
    Buf error_body;
    Buf scratch;
    // The response's output items, one per line, appended to the chat only
    // when the response completes.
    Buf pending;
    // Where deltas and the end of the stream are reported.
    Events *out;
    // Whether the answer's text is reported as it comes (not for a question,
    // whose answer is for Phi, not for the screen).
    bool show_text;
    long long before_bytes;
    bool saw_event;
    bool completed;
    bool failed;
    long long input_tokens;
    long long cached_tokens;
    long long output_tokens;
} Stream;

// ---- Request body -------------------------------------------------------

typedef struct {
    const Chat *chat;
    // An item sent after the context, or nullptr.
    const char *question;
} BodyContext;

static bool write_json_string(HttpSink *sink, const char *text)
{
    Buf encoded;
    buf_init(&encoded, 4096);
    bool ok = json_append_string(&encoded, text, strlen(text)) && http_sink_write(sink, encoded.data, encoded.length);
    buf_free(&encoded);
    return ok;
}

// Streams the request straight from the chat: nothing is copied, and
// images are read from their files as they are written.
static bool write_body(void *context, HttpSink *sink)
{
    const BodyContext *body = context;
    return codex_write_body(body->chat, body->question, sink);
}

// Function definitions are fixed per prompt. The native tool follows the lifetime
// of input_video_reference in the live context, including resumed turns.
static bool write_tools(const Chat *chat, HttpSink *sink)
{
    const Buf *tools = chat_tools(chat);
    if (!video_active(chat)) return http_sink_write(sink, tools->data, tools->length);
    size_t end = tools->length;
    while (end && strchr(" \t\r\n", tools->data[end-1])) end--;
    if (!end || tools->data[--end] != ']') return false;
    bool empty = memchr(tools->data, '{', end) == nullptr;
    const char *tool = video_native(chat) ? "{\"type\":\"video_read\",\"execution\":\"client\"}]" :
        "{\"type\":\"function\",\"name\":\"video_frames\",\"strict\":false,"
        "\"description\":\"Read attached video metadata and JPEG frames (no audio). "
        "Omit start_seconds for metadata only. Otherwise request up to 16 frames over at most 300 seconds.\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"video_id\":{\"type\":\"string\"},"
        "\"start_seconds\":{\"type\":\"number\"},\"end_seconds\":{\"type\":\"number\"},"
        "\"fps\":{\"type\":\"number\"}},\"required\":[\"video_id\"],\"additionalProperties\":false}}]";
    return http_sink_write(sink, tools->data, end) && (empty || http_sink_write_str(sink, ",")) &&
           http_sink_write_str(sink, tool);
}

bool codex_write_body(const Chat *chat, const char *question, HttpSink *sink)
{
    const char *model = chat->model.data;
    bool local = strncmp(model, "local:", 6) == 0;
    if (local) model += 6;
    bool ok = http_sink_write_str(sink, "{\"model\":") && write_json_string(sink, model) &&
              http_sink_write_str(sink, ",\"instructions\":") &&
              http_sink_write(sink, chat->instructions_json.data, chat->instructions_json.length) &&
              http_sink_write_str(sink, ",\"input\":[");
    bool wrote = false;
    for (size_t i = chat->context_start; ok && i < chat->count; i++) {
        // Local reasoning may contain plaintext parts forbidden by the remote API.
        // Filter only on the wire; keep encrypted reasoning and saved history intact.
        if (!local) {
            size_t length;
            const char *item = chat_item(chat, i, &length);
            if (!item) return false;
            if (memmem(item, length, "\"reasoning\"", 11)) {
                JsonDoc doc;
                if (!json_parse(item, length, &doc)) return false;
                int c = json_get(&doc, 0, "content");
                bool skip = json_string_is(&doc, json_get(&doc, 0, "type"), "reasoning") &&
                            c >= 0 && doc.tokens[c].type == JSON_ARRAY &&
                            doc.tokens[c].next > (unsigned)c + 1;
                json_free(&doc);
                if (skip) continue;
            }
        }
        if (wrote) {
            ok = http_sink_write_str(sink, ",");
        }
        ok = ok && chat_write_item(chat, i, sink);
        wrote = true;
    }
    if (ok && question != nullptr) {
        if (wrote) {
            ok = http_sink_write_str(sink, ",");
        }
        ok = ok && http_sink_write_str(sink, question);
    }
    ok = ok && http_sink_write_str(sink, "],\"tools\":") &&
         write_tools(chat, sink) &&
         http_sink_write_str(sink, ",\"tool_choice\":\"auto\",\"parallel_tool_calls\":true") &&
         http_sink_write_str(sink, ",\"reasoning\":{\"effort\":") && write_json_string(sink, chat->effort.data) &&
         http_sink_write_str(sink, ",\"summary\":\"auto\"}") &&
         http_sink_write_str(sink, ",\"store\":false,\"stream\":true,\"include\":[\"reasoning.encrypted_content\"]") &&
         http_sink_write_str(sink, ",\"prompt_cache_key\":") && write_json_string(sink, chat->id) &&
         http_sink_write_str(sink, "}");
    return ok;
}

// ---- Showing the stream -------------------------------------------------

static bool send_delta(Stream *stream, const JsonDoc *doc, EventKind kind)
{
    buf_clear(&stream->scratch);
    if (!json_string_value(doc, json_get(doc, 0, "delta"), &stream->scratch)) {
        report("stream delta without text");
        return false;
    }
    Event event = event_make(kind);
    if (kind == EVENT_TEXT) {
        event.before_bytes = stream->before_bytes;
        stream->before_bytes = 0;
    }
    event.text = stream->scratch.data;
    event.text_length = stream->scratch.length;
    if (event.text == nullptr) {
        event.text = "";
    }
    return events_emit(stream->out, &event);
}

static void read_usage(Stream *stream, const JsonDoc *doc)
{
    int response = json_get(doc, 0, "response");
    int usage = json_get(doc, response, "usage");
    if (usage < 0) {
        return;
    }
    // Usage is informational: a missing or odd field leaves the count at zero.
    int input = json_get(doc, usage, "input_tokens");
    int output = json_get(doc, usage, "output_tokens");
    int details = json_get(doc, usage, "input_tokens_details");
    int cached = json_get(doc, details, "cached_tokens");
    if (input >= 0 && !json_integer_value(doc, input, &stream->input_tokens)) {
        stream->input_tokens = 0;
    }
    if (output >= 0 && !json_integer_value(doc, output, &stream->output_tokens)) {
        stream->output_tokens = 0;
    }
    if (cached >= 0 && !json_integer_value(doc, cached, &stream->cached_tokens)) {
        stream->cached_tokens = 0;
    }
}

static void report_server_error(Stream *stream, const JsonDoc *doc, int error_index, const char *fallback)
{
    buf_clear(&stream->scratch);
    int message = json_get(doc, error_index, "message");
    if (message >= 0 && json_string_value(doc, message, &stream->scratch) && stream->scratch.length > 0) {
        report("the model failed: %s", stream->scratch.data);
        return;
    }
    report("the model failed: %s", fallback);
}

// Keeps a finished output item until the response completes.
static bool hold_item(Stream *stream, const JsonDoc *doc)
{
    int item = json_get(doc, 0, "item");
    if (item < 0 || doc->tokens[item].type != JSON_OBJECT) {
        report("the server sent a finished item without its content");
        return false;
    }
    const char *raw = nullptr;
    size_t length = 0;
    if (!json_raw(doc, item, &raw, &length)) {
        return false;
    }
    if (memchr(raw, '\n', length) != nullptr) {
        // SSE data lines cannot hold line breaks, so this cannot happen.
        report("an output item contained a line break");
        return false;
    }
    return buf_append(&stream->pending, raw, length) && buf_append(&stream->pending, "\n", 1);
}

static bool handle_event(void *context, const char *event_name, const char *data, size_t length)
{
    (void)event_name;
    Stream *stream = context;
    stream->saw_event = true;
    JsonDoc doc;
    if (!json_parse(data, length, &doc)) {
        report("the server sent an unreadable event");
        return false;
    }
    bool ok = true;
    int type = json_get(&doc, 0, "type");
    if (json_string_is(&doc, type, "response.output_text.delta")) {
        if (stream->show_text) {
            ok = send_delta(stream, &doc, EVENT_TEXT);
        }
    } else if (json_string_is(&doc, type, "response.reasoning_summary_text.delta")) {
        ok = send_delta(stream, &doc, EVENT_REASONING);
    } else if (json_string_is(&doc, type, "response.reasoning_summary_part.added")) {
        Event event = event_make(EVENT_REASONING_BREAK);
        ok = events_emit(stream->out, &event);
    } else if (json_string_is(&doc, type, "response.output_item.done")) {
        ok = hold_item(stream, &doc);
    } else if (json_string_is(&doc, type, "response.completed")) {
        read_usage(stream, &doc);
        stream->completed = true;
    } else if (json_string_is(&doc, type, "response.incomplete")) {
        read_usage(stream, &doc);
        report("the answer was cut short by the server");
        stream->failed = true;
    } else if (json_string_is(&doc, type, "response.failed")) {
        int response = json_get(&doc, 0, "response");
        report_server_error(stream, &doc, json_get(&doc, response, "error"), "no reason given");
        stream->failed = true;
    } else if (json_string_is(&doc, type, "error")) {
        report_server_error(stream, &doc, 0, "unknown error");
        stream->failed = true;
    }
    // Other events (item starts, argument deltas, text done and so on) carry
    // nothing that is shown or kept.
    json_free(&doc);
    return ok;
}

static bool handle_body(void *context, int status, const char *data, size_t length)
{
    Stream *stream = context;
    if (status != 200) {
        // Keep the start of an error page for the message; drop the rest.
        size_t room = max_error_bytes - stream->error_body.length;
        size_t take = length;
        if (take > room) {
            take = room;
        }
        return buf_append(&stream->error_body, data, take);
    }
    return sse_feed(&stream->events, data, length);
}

static void stream_init(Stream *stream, Events *events, bool show_text)
{
    stream->show_text = show_text;
    sse_init(&stream->events, max_event_bytes, handle_event, stream);
    buf_init(&stream->error_body, max_error_bytes);
    buf_init(&stream->scratch, max_event_bytes);
    buf_init(&stream->pending, max_pending_bytes);
    stream->out = events;
    stream->saw_event = false;
    stream->completed = false;
    stream->failed = false;
    stream->input_tokens = 0;
    stream->cached_tokens = 0;
    stream->output_tokens = 0;
}

static void stream_free(Stream *stream)
{
    sse_free(&stream->events);
    buf_free(&stream->error_body);
    buf_free(&stream->scratch);
    buf_free(&stream->pending);
}

// ---- One attempt --------------------------------------------------------

typedef enum {
    ATTEMPT_DONE,
    ATTEMPT_REJECTED,
    ATTEMPT_RETRYABLE,
    ATTEMPT_FAILED,
} AttemptResult;

static bool commit_items(Chat *chat, const Buf *pending)
{
    size_t start = 0;
    while (start < pending->length) {
        size_t end = buf_line_end(pending, start);
        if (!chat_append_item(chat, pending->data + start, end - start)) {
            return false;
        }
        start = end + 1;
    }
    return true;
}

// The text of the answer: the output_text parts of the message items.
static bool collect_answer(const Buf *pending, Buf *answer)
{
    size_t start = 0;
    while (start < pending->length) {
        size_t end = buf_line_end(pending, start);
        JsonDoc doc;
        if (!json_parse(pending->data + start, end - start, &doc)) {
            report("the server sent an unreadable item");
            return false;
        }
        bool ok = true;
        int content = json_get(&doc, 0, "content");
        if (json_string_is(&doc, json_get(&doc, 0, "type"), "message") && content >= 0 &&
            doc.tokens[content].type == JSON_ARRAY) {
            int part = content + 1;
            int content_end = (int)doc.tokens[content].next;
            while (ok && part < content_end) {
                int text = json_get(&doc, part, "text");
                if (json_string_is(&doc, json_get(&doc, part, "type"), "output_text") && text >= 0) {
                    ok = json_string_value(&doc, text, answer);
                }
                part = (int)doc.tokens[part].next;
            }
        }
        json_free(&doc);
        if (!ok) {
            return false;
        }
        start = end + 1;
    }
    return true;
}

// What a request is for: a turn (question nullptr) adds the output to the
// chat; a question gives back the answer's text.
typedef struct {
    const char *question;
    Buf *answer;
} Purpose;

static AttemptResult attempt(Chat *chat, const Credentials *credentials, unsigned short port, Events *events, const Purpose *purpose)
{
    char authorization[sizeof credentials->access_token + 32];
    char account[sizeof credentials->account_id + 32];
    char session[96];
    snprintf(authorization, sizeof authorization, "Authorization: Bearer %s", credentials->access_token);
    snprintf(account, sizeof account, "chatgpt-account-id: %s", credentials->account_id);
    snprintf(session, sizeof session, "session_id: %s", chat->id);
    const char *headers[] = {
        authorization,
        account,
        session,
        "Content-Type: application/json",
        "Accept: text/event-stream",
        "OpenAI-Beta: responses=experimental",
        "originator: phi",
    };
    BodyContext body = {chat, purpose->question};
    HttpRequest request = {
        .method = "POST",
        .host = codex_host,
        .path = codex_path,
        .headers = headers,
        .header_count = sizeof headers / sizeof headers[0],
        .write_body = write_body,
        .body_context = &body,
        .timeout_ms = stream_timeout_ms,
    };
    char host[32];
    const char *local_headers[] = {"Content-Type: application/json", "Accept: text/event-stream"};
    if (port) {
        snprintf(host, sizeof host, "127.0.0.1:%u", port);
        request.host = host;
        request.loopback_port = port;
        request.path = "/v1/responses";
        request.headers = local_headers;
        request.header_count = sizeof local_headers / sizeof local_headers[0];
    }
    Stream stream;
    stream_init(&stream, events, purpose->question == nullptr);
    stream.before_bytes = (long long)chat->file_bytes;
    int status = 0;
    bool exchanged = http_exchange(&request, handle_body, &stream, &status);
    AttemptResult result = ATTEMPT_FAILED;
    bool transient_status = status == 0 || status == 429 || (status >= 500 && status <= 599);
    if (status == 401) {
        result = ATTEMPT_REJECTED;
    } else if (status != 200 && status != 0) {
        const char *text = stream.error_body.data;
        if (text == nullptr) {
            text = "";
        }
        report("the server answered %d: %.500s", status, text);
        if (transient_status) {
            result = ATTEMPT_RETRYABLE;
        }
    } else if (exchanged && stream.completed && !stream.failed) {
        bool kept = false;
        if (purpose->question == nullptr) {
            long long context_tokens = stream.input_tokens + stream.output_tokens;
            // Tool-only responses can complete without a single text delta.
            kept = events_publish(events) && commit_items(chat, &stream.pending) &&
                   chat_set_context_tokens(chat, context_tokens);
        } else {
            buf_clear(purpose->answer);
            kept = collect_answer(&stream.pending, purpose->answer);
        }
        if (kept) {
            result = ATTEMPT_DONE;
        }
    } else {
        if (exchanged && !stream.failed) {
            report("the stream ended before the answer was complete");
        }
        // Retrying is safe only if nothing was shown yet.
        if (!stream.saw_event && transient_status) {
            result = ATTEMPT_RETRYABLE;
        }
    }
    // Sent after the items are in the chat, so whoever shows the stream can
    // swap it for the items without a gap.
    Event end = event_make(EVENT_STREAM_END);
    // A question's token counts are not the chat's, so it reports none.
    if (result == ATTEMPT_DONE && purpose->question == nullptr) {
        end.completed = true;
        end.input_tokens = stream.input_tokens;
        end.cached_tokens = stream.cached_tokens;
        end.output_tokens = stream.output_tokens;
    }
    if (!events_emit(events, &end)) {
        result = ATTEMPT_FAILED;
    }
    stream_free(&stream);
    return result;
}

static bool request(Chat *chat, Events *events, const Purpose *purpose)
{
    if (video_active(chat)) {
        if (!video_supported(chat)) {
            report("this chat contains video; switch back to gpt-6.3-astra or start a new chat");
            return false;
        }
        size_t media, audio;
        if (!chat_media_budget(chat, &media, &audio)) {
            report("video context contains missing media or exceeds the inline media limit");
            return false;
        }
    }
    Credentials credentials = {0};
    if (strncmp(chat->model.data, "local:", 6) == 0) {
        unsigned short port = extensions_local_port(chat->model.data + 6);
        if (!port) {
            report("no enabled extension provides %s", chat->model.data);
            return false;
        }
        AttemptResult result = attempt(chat, &credentials, port, events, purpose);
        if (result == ATTEMPT_REJECTED) report("local model rejected unauthenticated request");
        return result == ATTEMPT_DONE;
    }
    if (!auth_load(&credentials)) {
        return false;
    }
    bool refreshed = false;
    int attempt_number = 0;
    while (attempt_number < max_attempts) {
        if (retry_delay_s[attempt_number] > 0) {
            char notice[64];
            snprintf(notice, sizeof notice, "retrying in %d s", retry_delay_s[attempt_number]);
            Event event = event_make(EVENT_NOTICE);
            event.text = notice;
            event.text_length = strlen(notice);
            if (!events_emit(events, &event)) {
                return false;
            }
            struct timespec delay = {retry_delay_s[attempt_number], 0};
            nanosleep(&delay, nullptr);
        }
        AttemptResult result = attempt(chat, &credentials, 0, events, purpose);
        switch (result) {
        case ATTEMPT_DONE:
            return true;
        case ATTEMPT_REJECTED:
            if (refreshed || !auth_refresh_rejected(&credentials)) {
                report("the server rejected the sign-in: run `phi login`");
                return false;
            }
            refreshed = true;
            // A rejected attempt does not count towards the retries.
            continue;
        case ATTEMPT_RETRYABLE:
            attempt_number++;
            continue;
        case ATTEMPT_FAILED:
            return false;
        }
    }
    report("giving up after %d attempts", max_attempts);
    return false;
}

bool codex_turn(Chat *chat, Events *events)
{
    Purpose purpose = {nullptr, nullptr};
    return request(chat, events, &purpose);
}

bool codex_ask(Chat *chat, const char *question, Events *events, Buf *answer)
{
    Purpose purpose = {question, answer};
    return request(chat, events, &purpose);
}
