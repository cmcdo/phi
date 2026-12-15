// Server-sent events: turns a byte stream into (event, data) pairs.
#pragma once

#include "util.h"

// Receives one complete event. event is "" if the server named none. Return
// false to stop.
typedef bool (*SseEventFn)(void *context, const char *event, const char *data, size_t length);

typedef struct {
    Buf line;
    Buf event;
    Buf data;
    bool skip_newline;
    SseEventFn on_event;
    void *context;
} SseParser;

// max_event_bytes bounds a single line and a single event's data.
void sse_init(SseParser *parser, size_t max_event_bytes, SseEventFn on_event, void *context);
void sse_free(SseParser *parser);
// Feeds bytes. Returns false if an event is too large or the callback stopped.
[[nodiscard]] bool sse_feed(SseParser *parser, const char *bytes, size_t length);
