// HTTP/1.1 over TLS: one request per connection, response parsed as bytes
// arrive so a streamed body is handed on piece by piece.
#pragma once

#include "util.h"

// Receives body bytes as they arrive, with the response's status code.
// Return false to stop.
typedef bool (*HttpBodyFn)(void *context, int status, const char *data, size_t length);

typedef enum {
    HTTP_STATUS_LINE,
    HTTP_HEADERS,
    HTTP_CHUNK_SIZE,
    HTTP_CHUNK_DATA,
    HTTP_CHUNK_DATA_END,
    HTTP_TRAILERS,
    HTTP_FIXED_BODY,
    HTTP_UNTIL_CLOSE,
    HTTP_DONE,
} HttpState;

typedef struct {
    HttpState state;
    int status;
    bool chunked;
    bool has_length;
    unsigned long long remaining_bytes;
    size_t header_bytes;
    Buf line;
    HttpBodyFn on_body;
    void *context;
} HttpResponse;

void http_response_init(HttpResponse *response, HttpBodyFn on_body, void *context);
void http_response_free(HttpResponse *response);
// Feeds received bytes. Returns false on a malformed response or if the
// body callback asked to stop.
[[nodiscard]] bool http_response_feed(HttpResponse *response, const char *data, size_t length);
// Call when the connection closes. Returns false if the response was cut short.
[[nodiscard]] bool http_response_finish(HttpResponse *response);

// Request bodies are always sent with chunked transfer encoding, so a body
// can be streamed without knowing its size or holding it in memory. Bytes
// are gathered into chunks of a fixed size before being sent.
typedef bool (*HttpSendFn)(void *context, const void *data, size_t length);

typedef struct {
    char buffer[16 * 1024];
    size_t used;
    HttpSendFn send;
    void *context;
    bool failed;
} HttpSink;

void http_sink_init(HttpSink *sink, HttpSendFn send, void *context);
[[nodiscard]] bool http_sink_write(HttpSink *sink, const void *data, size_t length);
[[nodiscard]] bool http_sink_write_str(HttpSink *sink, const char *text);
// Sends the last chunk and the terminating empty chunk.
[[nodiscard]] bool http_sink_finish(HttpSink *sink);

// Writes the request body into sink. Return false to abandon the request.
typedef bool (*HttpBodyWriter)(void *context, HttpSink *sink);

typedef struct {
    const char *method;
    const char *host;
    const char *path;
    // Extra header lines without line endings, e.g. "Accept: text/event-stream".
    const char *const *headers;
    size_t header_count;
    // Null for a request without a body.
    HttpBodyWriter write_body;
    void *body_context;
    int timeout_ms;
    unsigned short loopback_port; // Nonzero: plaintext IPv4 loopback only, never resolve host.
} HttpRequest;

// Connects, sends the request and parses the response until the server
// closes the connection or the response ends. *status_out gets the status
// code, which may be set even when the call fails part way.
[[nodiscard]] bool http_exchange(const HttpRequest *request, HttpBodyFn on_body, void *context, int *status_out);
