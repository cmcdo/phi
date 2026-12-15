#include "http.h"

#include "tls.h"

#include <errno.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

constexpr size_t max_line_bytes = 16 * 1024;
constexpr size_t max_header_bytes = 64 * 1024;
constexpr size_t read_chunk_bytes = 16 * 1024;

void http_response_init(HttpResponse *response, HttpBodyFn on_body, void *context)
{
    response->state = HTTP_STATUS_LINE;
    response->status = 0;
    response->chunked = false;
    response->has_length = false;
    response->remaining_bytes = 0;
    response->header_bytes = 0;
    buf_init(&response->line, max_line_bytes);
    response->on_body = on_body;
    response->context = context;
}

void http_response_free(HttpResponse *response)
{
    buf_free(&response->line);
}

static bool parse_status_line(HttpResponse *response, const char *line)
{
    // "HTTP/1.1 200 OK"
    if (strncmp(line, "HTTP/1.", 7) != 0 || line[7] == '\0' || line[8] != ' ') {
        report("malformed HTTP status line: %.80s", line);
        return false;
    }
    const char *code = line + 9;
    if (code[0] < '1' || code[0] > '5' || code[1] < '0' || code[1] > '9' || code[2] < '0' || code[2] > '9') {
        report("malformed HTTP status code: %.80s", line);
        return false;
    }
    response->status = (code[0] - '0') * 100 + (code[1] - '0') * 10 + (code[2] - '0');
    return true;
}

static bool header_is(const char *line, const char *name, const char **value_out)
{
    size_t name_length = strlen(name);
    if (strncasecmp(line, name, name_length) != 0 || line[name_length] != ':') {
        return false;
    }
    const char *value = line + name_length + 1;
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    *value_out = value;
    return true;
}

static bool parse_header(HttpResponse *response, const char *line)
{
    const char *value = nullptr;
    if (header_is(line, "Transfer-Encoding", &value)) {
        if (strcasecmp(value, "chunked") != 0) {
            report("unsupported transfer encoding: %.80s", value);
            return false;
        }
        response->chunked = true;
        return true;
    }
    if (header_is(line, "Content-Length", &value)) {
        char *end = nullptr;
        errno = 0;
        unsigned long long length = strtoull(value, &end, 10);
        if (errno != 0 || end == value || *end != '\0') {
            report("malformed Content-Length: %.80s", value);
            return false;
        }
        response->has_length = true;
        response->remaining_bytes = length;
        return true;
    }
    return true;
}

static void begin_body(HttpResponse *response)
{
    // 1xx, 204 and 304 responses never have a body.
    bool no_body = response->status < 200 || response->status == 204 || response->status == 304;
    if (no_body) {
        response->state = HTTP_DONE;
        return;
    }
    if (response->chunked) {
        response->state = HTTP_CHUNK_SIZE;
        return;
    }
    if (response->has_length) {
        if (response->remaining_bytes == 0) {
            response->state = HTTP_DONE;
        } else {
            response->state = HTTP_FIXED_BODY;
        }
        return;
    }
    response->state = HTTP_UNTIL_CLOSE;
}

static bool parse_chunk_size(HttpResponse *response, const char *line)
{
    char *end = nullptr;
    errno = 0;
    unsigned long long size = strtoull(line, &end, 16);
    // Chunk extensions after ';' are allowed and ignored.
    if (errno != 0 || end == line || (*end != '\0' && *end != ';' && *end != ' ')) {
        report("malformed chunk size: %.80s", line);
        return false;
    }
    if (size == 0) {
        response->state = HTTP_TRAILERS;
    } else {
        response->remaining_bytes = size;
        response->state = HTTP_CHUNK_DATA;
    }
    return true;
}

// Handles one complete line (without its line ending) in a line-based state.
static bool handle_line(HttpResponse *response, const char *line)
{
    switch (response->state) {
    case HTTP_STATUS_LINE:
        if (!parse_status_line(response, line)) {
            return false;
        }
        response->state = HTTP_HEADERS;
        return true;
    case HTTP_HEADERS:
        if (line[0] == '\0') {
            // A 100 Continue is followed by the real response.
            if (response->status == 100) {
                response->state = HTTP_STATUS_LINE;
                return true;
            }
            begin_body(response);
            return true;
        }
        return parse_header(response, line);
    case HTTP_CHUNK_SIZE:
        return parse_chunk_size(response, line);
    case HTTP_CHUNK_DATA_END:
        if (line[0] != '\0') {
            report("missing line ending after a chunk");
            return false;
        }
        response->state = HTTP_CHUNK_SIZE;
        return true;
    case HTTP_TRAILERS:
        if (line[0] == '\0') {
            response->state = HTTP_DONE;
        }
        return true;
    case HTTP_CHUNK_DATA:
    case HTTP_FIXED_BODY:
    case HTTP_UNTIL_CLOSE:
    case HTTP_DONE:
        break;
    }
    report("HTTP parser got a line in a body state");
    return false;
}

static bool line_state(HttpState state)
{
    switch (state) {
    case HTTP_STATUS_LINE:
    case HTTP_HEADERS:
    case HTTP_CHUNK_SIZE:
    case HTTP_CHUNK_DATA_END:
    case HTTP_TRAILERS:
        return true;
    case HTTP_CHUNK_DATA:
    case HTTP_FIXED_BODY:
    case HTTP_UNTIL_CLOSE:
    case HTTP_DONE:
        return false;
    }
    return false;
}

bool http_response_feed(HttpResponse *response, const char *data, size_t length)
{
    size_t position = 0;
    while (position < length) {
        if (response->state == HTTP_DONE) {
            // Bytes after the end of the response are ignored: one request per connection.
            return true;
        }
        if (line_state(response->state)) {
            const char *newline = memchr(data + position, '\n', length - position);
            size_t take = length - position;
            if (newline != nullptr) {
                take = (size_t)(newline - (data + position));
            }
            bool counts_toward_headers = response->state == HTTP_STATUS_LINE || response->state == HTTP_HEADERS;
            if (counts_toward_headers) {
                response->header_bytes += take + 1;
                if (response->header_bytes > max_header_bytes) {
                    report("HTTP headers exceed %zu bytes", max_header_bytes);
                    return false;
                }
            }
            if (!buf_append(&response->line, data + position, take)) {
                return false;
            }
            position += take;
            if (newline == nullptr) {
                return true;
            }
            position++;
            if (response->line.length > 0 && response->line.data[response->line.length - 1] == '\r') {
                response->line.length--;
                response->line.data[response->line.length] = '\0';
            }
            const char *line = response->line.data;
            if (line == nullptr) {
                line = "";
            }
            bool ok = handle_line(response, line);
            buf_clear(&response->line);
            if (!ok) {
                return false;
            }
            continue;
        }
        size_t available = length - position;
        size_t take = available;
        bool counted = response->state == HTTP_CHUNK_DATA || response->state == HTTP_FIXED_BODY;
        if (counted && response->remaining_bytes < take) {
            take = (size_t)response->remaining_bytes;
        }
        if (!response->on_body(response->context, response->status, data + position, take)) {
            return false;
        }
        position += take;
        if (counted) {
            response->remaining_bytes -= take;
            if (response->remaining_bytes == 0) {
                if (response->state == HTTP_CHUNK_DATA) {
                    response->state = HTTP_CHUNK_DATA_END;
                } else {
                    response->state = HTTP_DONE;
                }
            }
        }
    }
    return true;
}

bool http_response_finish(HttpResponse *response)
{
    switch (response->state) {
    case HTTP_DONE:
    case HTTP_UNTIL_CLOSE:
        response->state = HTTP_DONE;
        return true;
    case HTTP_STATUS_LINE:
    case HTTP_HEADERS:
    case HTTP_CHUNK_SIZE:
    case HTTP_CHUNK_DATA:
    case HTTP_CHUNK_DATA_END:
    case HTTP_TRAILERS:
    case HTTP_FIXED_BODY:
        break;
    }
    report("the server closed the connection before the response was complete");
    return false;
}

// ---- Request bodies -----------------------------------------------------

void http_sink_init(HttpSink *sink, HttpSendFn send, void *context)
{
    sink->used = 0;
    sink->send = send;
    sink->context = context;
    sink->failed = false;
}

// Sends the buffered bytes as one chunk: size in hex, CRLF, bytes, CRLF.
static bool flush_chunk(HttpSink *sink)
{
    if (sink->used == 0) {
        return true;
    }
    char size_line[32];
    int size_length = snprintf(size_line, sizeof size_line, "%zx\r\n", sink->used);
    if (size_length < 0 || (size_t)size_length >= sizeof size_line) {
        report("chunk size line failed");
        sink->failed = true;
        return false;
    }
    bool ok = sink->send(sink->context, size_line, (size_t)size_length) &&
              sink->send(sink->context, sink->buffer, sink->used) && sink->send(sink->context, "\r\n", 2);
    sink->used = 0;
    if (!ok) {
        sink->failed = true;
    }
    return ok;
}

bool http_sink_write(HttpSink *sink, const void *data, size_t length)
{
    if (sink->failed) {
        return false;
    }
    const char *bytes = data;
    while (length > 0) {
        size_t room = sizeof sink->buffer - sink->used;
        size_t take = length;
        if (take > room) {
            take = room;
        }
        memcpy(sink->buffer + sink->used, bytes, take);
        sink->used += take;
        bytes += take;
        length -= take;
        if (sink->used == sizeof sink->buffer && !flush_chunk(sink)) {
            return false;
        }
    }
    return true;
}

bool http_sink_write_str(HttpSink *sink, const char *text)
{
    return http_sink_write(sink, text, strlen(text));
}

bool http_sink_finish(HttpSink *sink)
{
    if (sink->failed) {
        return false;
    }
    if (!flush_chunk(sink)) {
        return false;
    }
    if (!sink->send(sink->context, "0\r\n\r\n", 5)) {
        sink->failed = true;
        return false;
    }
    return true;
}

// ---- One exchange -------------------------------------------------------

static bool build_head(const HttpRequest *request, Buf *head)
{
    if (!buf_appendf(head, "%s %s HTTP/1.1\r\nHost: %s\r\n", request->method, request->path, request->host)) {
        return false;
    }
    for (size_t i = 0; i < request->header_count; i++) {
        const char *header = request->headers[i];
        if (strpbrk(header, "\r\n") != nullptr) {
            report("refusing a header with a line break");
            return false;
        }
        if (!buf_appendf(head, "%s\r\n", header)) {
            return false;
        }
    }
    const char *body_header = "Content-Length: 0\r\n";
    if (request->write_body != nullptr) {
        body_header = "Transfer-Encoding: chunked\r\n";
    }
    if (!buf_appendf(head, "%sConnection: close\r\n\r\n", body_header)) {
        return false;
    }
    return true;
}

static int connect_local(unsigned short port, int timeout_ms)
{
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port),
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0 &&
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0 &&
        connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0) return fd;
    report("cannot connect to local model at 127.0.0.1:%u: %s", port, strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}

static bool send_local(void *context, const void *data, size_t length)
{
    int fd = *(int *)context;
    const char *p = data;
    while (length) {
        ssize_t n = send(fd, p, length, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            report("local model write failed: %s", strerror(errno));
            return false;
        }
        length -= (size_t)n;
        p += n;
    }
    return true;
}

static bool send_tls(void *context, const void *data, size_t length)
{
    return tls_write_all(context, data, length);
}

bool http_exchange(const HttpRequest *request, HttpBodyFn on_body, void *context, int *status_out)
{
    *status_out = 0;
    Buf head;
    buf_init(&head, max_header_bytes);
    if (!build_head(request, &head)) {
        buf_free(&head);
        return false;
    }
    Tls connection;
    int fd = -1;
    bool local = request->loopback_port != 0;
    if (local) fd = connect_local(request->loopback_port, request->timeout_ms);
    if (local ? fd < 0 : !tls_connect(&connection, request->host, request->timeout_ms)) {
        buf_free(&head);
        return false;
    }
    HttpSendFn transmit = local ? send_local : send_tls;
    void *channel = local ? (void *)&fd : (void *)&connection;
    bool sent = transmit(channel, head.data, head.length);
    buf_free(&head);
    if (sent && request->write_body != nullptr) {
        HttpSink *sink = malloc(sizeof *sink);
        if (sink == nullptr) {
            report("out of memory for the request buffer");
            sent = false;
        } else {
            http_sink_init(sink, transmit, channel);
            sent = request->write_body(request->body_context, sink) && http_sink_finish(sink);
            free(sink);
        }
    }
    if (!sent) {
        if (local) close(fd); else tls_close(&connection);
        return false;
    }

    HttpResponse response;
    http_response_init(&response, on_body, context);
    char *chunk = malloc(read_chunk_bytes);
    if (chunk == nullptr) {
        report("out of memory for the receive buffer");
        http_response_free(&response);
        if (local) close(fd); else tls_close(&connection);
        return false;
    }
    bool ok = true;
    while (true) {
        ssize_t got = local ? read(fd, chunk, read_chunk_bytes) : tls_read(&connection, chunk, read_chunk_bytes);
        if (local && got < 0) {
            if (errno == EINTR) continue;
            report("local model read failed: %s", strerror(errno));
        }
        if (got < 0) {
            ok = false;
            break;
        }
        if (got == 0) {
            ok = http_response_finish(&response);
            break;
        }
        if (!http_response_feed(&response, chunk, (size_t)got)) {
            ok = false;
            break;
        }
        if (response.state == HTTP_DONE) {
            break;
        }
    }
    *status_out = response.status;
    free(chunk);
    http_response_free(&response);
    if (local) close(fd); else tls_close(&connection);
    return ok;
}
