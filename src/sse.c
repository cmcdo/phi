#include "sse.h"

#include <string.h>

void sse_init(SseParser *parser, size_t max_event_bytes, SseEventFn on_event, void *context)
{
    buf_init(&parser->line, max_event_bytes);
    buf_init(&parser->event, 256);
    buf_init(&parser->data, max_event_bytes);
    parser->skip_newline = false;
    parser->on_event = on_event;
    parser->context = context;
}

void sse_free(SseParser *parser)
{
    buf_free(&parser->line);
    buf_free(&parser->event);
    buf_free(&parser->data);
}

static bool dispatch(SseParser *parser)
{
    bool ok = true;
    if (parser->data.length > 0) {
        // Every data line added a newline; the last one is not part of the data.
        parser->data.length--;
        parser->data.data[parser->data.length] = '\0';
        const char *event = "";
        if (parser->event.length > 0) {
            event = parser->event.data;
        }
        ok = parser->on_event(parser->context, event, parser->data.data, parser->data.length);
    }
    buf_clear(&parser->event);
    buf_clear(&parser->data);
    return ok;
}

static bool handle_line(SseParser *parser, const char *line, size_t length)
{
    if (length == 0) {
        return dispatch(parser);
    }
    if (line[0] == ':') {
        return true;
    }
    const char *colon = memchr(line, ':', length);
    size_t name_length = length;
    const char *value = line + length;
    size_t value_length = 0;
    if (colon != nullptr) {
        name_length = (size_t)(colon - line);
        value = colon + 1;
        value_length = length - name_length - 1;
        if (value_length > 0 && value[0] == ' ') {
            value++;
            value_length--;
        }
    }
    if (name_length == 4 && memcmp(line, "data", 4) == 0) {
        if (!buf_append(&parser->data, value, value_length)) {
            return false;
        }
        return buf_append(&parser->data, "\n", 1);
    }
    if (name_length == 5 && memcmp(line, "event", 5) == 0) {
        buf_clear(&parser->event);
        return buf_append(&parser->event, value, value_length);
    }
    // id, retry and unknown fields do not matter to Phi.
    return true;
}

bool sse_feed(SseParser *parser, const char *bytes, size_t length)
{
    size_t position = 0;
    while (position < length) {
        if (parser->skip_newline) {
            parser->skip_newline = false;
            if (bytes[position] == '\n') {
                position++;
                continue;
            }
        }
        size_t end = position;
        while (end < length && bytes[end] != '\n' && bytes[end] != '\r') {
            end++;
        }
        if (!buf_append(&parser->line, bytes + position, end - position)) {
            return false;
        }
        if (end == length) {
            return true;
        }
        if (bytes[end] == '\r') {
            parser->skip_newline = true;
        }
        position = end + 1;
        const char *line = parser->line.data;
        if (line == nullptr) {
            line = "";
        }
        bool ok = handle_line(parser, line, parser->line.length);
        buf_clear(&parser->line);
        if (!ok) {
            return false;
        }
    }
    return true;
}
