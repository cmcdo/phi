// Unit tests for Phi's parsers and helpers. Built with sanitizers by `make check`.

#include "chat.h"
#include "codex.h"
#include "agent.h"
#include "video.h"
#include "bindings.h"
#include "board.h"
#include "extensions.h"
#include "rc.h"
#include "complete.h"
#include "editor.h"
#include "models.h"
#include "events.h"
#include "theme.h"
#include "transcript.h"
#include "jobs.h"
#include "patch.h"
#include "keys.h"
#include "motion.h"
#include "runner.h"
#include "screen.h"
#include "http.h"
#include "json.h"
#include "sse.h"
#include "tls.h"
#include "tools.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/evp.h>

static int failures = 0;
static int checks = 0;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(condition)) {                                                                                            \
            failures++;                                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition);                              \
        }                                                                                                              \
    } while (0)

static bool text_is(const Buf *buffer, const char *expected)
{
    size_t length = strlen(expected);
    if (buffer->length != length) {
        return false;
    }
    if (length == 0) {
        return true;
    }
    return memcmp(buffer->data, expected, length) == 0;
}

// ---- util ---------------------------------------------------------------

static void test_base64url(void)
{
    // RFC 4648 test vectors, URL-safe alphabet, no padding.
    const char *plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    const char *encoded[] = {"", "Zg", "Zm8", "Zm9v", "Zm9vYg", "Zm9vYmE", "Zm9vYmFy"};
    for (size_t i = 0; i < 7; i++) {
        char out[32];
        CHECK(base64url_encode((const unsigned char *)plain[i], strlen(plain[i]), out, sizeof out));
        CHECK(strcmp(out, encoded[i]) == 0);
        Buf decoded;
        buf_init(&decoded, 64);
        CHECK(base64url_decode(encoded[i], strlen(encoded[i]), &decoded));
        CHECK(text_is(&decoded, plain[i]));
        buf_free(&decoded);
    }
    unsigned char bytes[] = {0xfb, 0xff, 0xfe};
    char out[8];
    CHECK(base64url_encode(bytes, sizeof bytes, out, sizeof out));
    CHECK(strcmp(out, "-__-") == 0);
    char small[4];
    CHECK(!base64url_encode(bytes, sizeof bytes, small, sizeof small));

    Buf decoded;
    buf_init(&decoded, 64);
    CHECK(base64url_decode("Zm9vYg==", 8, &decoded));
    CHECK(text_is(&decoded, "foob"));
    buf_clear(&decoded);
    CHECK(!base64url_decode("Zm9v!", 5, &decoded));
    CHECK(!base64url_decode("Z", 1, &decoded));
    buf_free(&decoded);
}

static void test_buf_limit(void)
{
    Buf buffer;
    buf_init(&buffer, 4);
    CHECK(buf_append(&buffer, "abcd", 4));
    CHECK(!buf_append(&buffer, "e", 1));
    CHECK(text_is(&buffer, "abcd"));
    CHECK(buffer.data[4] == '\0');
    buf_clear(&buffer);
    CHECK(buf_appendf(&buffer, "%d", 42));
    CHECK(text_is(&buffer, "42"));
    CHECK(!buf_appendf(&buffer, "%s", "xyz"));
    buf_free(&buffer);
}

static void collect_line(void *context, const char *line, size_t length)
{
    CHECK(buf_append(context, line, length));
    CHECK(buf_append_str(context, "|"));
}

static void test_partial_lines(void)
{
    Buf pending;
    Buf seen;
    buf_init(&pending, 64);
    buf_init(&seen, 64);
    take_lines(&pending, collect_line, &seen);
    CHECK(buf_append_str(&pending, "one\n\ntw"));
    take_lines(&pending, collect_line, &seen);
    CHECK(text_is(&seen, "one||") && text_is(&pending, "tw") && pending.data[2] == '\0');
    CHECK(buf_append_str(&pending, "o\n"));
    take_lines(&pending, collect_line, &seen);
    CHECK(text_is(&seen, "one||two|") && pending.length == 0 && pending.data[0] == '\0');
    buf_free(&pending);
    buf_free(&seen);
}

static void test_url_encode(void)
{
    Buf out;
    buf_init(&out, 256);
    CHECK(url_encode(&out, "a b&c=d/é~_.-"));
    CHECK(text_is(&out, "a%20b%26c%3Dd%2F%C3%A9~_.-"));
    buf_free(&out);
}

// ---- json ---------------------------------------------------------------

static void test_json_write(void)
{
    Buf out;
    buf_init(&out, 256);
    const char input[] = "q\"b\\n\nt\tc\x01 é";
    CHECK(json_append_string(&out, input, strlen(input)));
    CHECK(text_is(&out, "\"q\\\"b\\\\n\\nt\\tc\\u0001 é\""));
    buf_clear(&out);
    // Invalid UTF-8: a lone continuation byte, an overlong encoding, a
    // surrogate, and a sequence cut off at the end.
    const char bad[] = "a\x80" "b\xc0\xaf" "c\xed\xa0\x80" "d\xe2\x82";
    CHECK(json_append_string(&out, bad, strlen(bad)));
    CHECK(text_is(&out, "\"a\xef\xbf\xbd" "b\xef\xbf\xbd\xef\xbf\xbd" "c\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"
                        "d\xef\xbf\xbd\xef\xbf\xbd\""));
    buf_clear(&out);
    // A 4-byte character passes through unchanged.
    const char emoji[] = "\xf0\x9f\x98\x80";
    CHECK(json_append_string(&out, emoji, strlen(emoji)));
    CHECK(text_is(&out, "\"\xf0\x9f\x98\x80\""));
    buf_free(&out);
}

static bool parses(const char *text)
{
    JsonDoc doc;
    bool ok = json_parse(text, strlen(text), &doc);
    json_free(&doc);
    return ok;
}

static void test_json_parse(void)
{
    const char *good[] = {
        "{}", "[]", "0", "-0.5e+3", "\"\"", "true", "null", " {\"a\" : [1, 2, {\"b\": false}]} ",
        "\"\\u00e9\\n\\/\"",
    };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        CHECK(parses(good[i]));
    }
    // json_parse reports each failure to stderr; that output is expected here.
    fprintf(stderr, "(the next lines of invalid-JSON messages are expected)\n");
    const char *bad[] = {
        "", "{", "[1,]", "{\"a\":1,}", "01", "1.", "-", "tru", "\"a", "\"\\x\"", "\"\\u12g4\"", "{1:2}",
        "[1 2]", "\"tab\there\"", "{} {}", "nul",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!parses(bad[i]));
    }
    char deep[600];
    memset(deep, '[', 300);
    memset(deep + 300, ']', 300);
    deep[599] = '\0';
    deep[299] = '[';
    CHECK(!parses(deep));
    fprintf(stderr, "(end of expected messages)\n");
}

static void test_json_read(void)
{
    const char text[] = "{\"type\":\"response.completed\",\"skip\":{\"type\":\"inner\",\"x\":[1,[2]]},"
                        "\"n\":-42,\"big\":1.5,\"s\":\"\\ud83d\\ude00 \\ud800!\",\"t\\u0079pe2\":true}";
    JsonDoc doc;
    CHECK(json_parse(text, strlen(text), &doc));
    CHECK(json_string_is(&doc, json_get(&doc, 0, "type"), "response.completed"));
    CHECK(!json_string_is(&doc, json_get(&doc, 0, "type"), "response"));
    // Lookups must not descend into nested objects.
    int skip = json_get(&doc, 0, "skip");
    CHECK(json_string_is(&doc, json_get(&doc, skip, "type"), "inner"));
    long long number = 0;
    CHECK(json_integer_value(&doc, json_get(&doc, 0, "n"), &number));
    CHECK(number == -42);
    fprintf(stderr, "(an expected message about a non-integer follows)\n");
    CHECK(!json_integer_value(&doc, json_get(&doc, 0, "big"), &number));
    Buf value;
    buf_init(&value, 64);
    CHECK(json_string_value(&doc, json_get(&doc, 0, "s"), &value));
    CHECK(text_is(&value, "\xf0\x9f\x98\x80 \xef\xbf\xbd!"));
    CHECK(json_get(&doc, 0, "type2") >= 0);
    CHECK(json_get(&doc, 0, "missing") == -1);
    CHECK(json_get(&doc, -1, "type") == -1);
    CHECK(json_get(&doc, json_get(&doc, 0, "n"), "type") == -1);
    buf_free(&value);
    json_free(&doc);
}

// ---- http ---------------------------------------------------------------

static bool collect(void *context, int status, const char *data, size_t length)
{
    (void)status;
    return buf_append(context, data, length);
}

// Feeds the whole response at once, then byte by byte, and checks both give
// the same status and body. Returns false if either feed failed.
static bool http_parses(const char *response_text, int expected_status, const char *expected_body,
                        bool close_at_end)
{
    size_t length = strlen(response_text);
    bool all_ok = true;
    for (int pass = 0; pass < 2; pass++) {
        Buf body;
        buf_init(&body, 4096);
        HttpResponse response;
        http_response_init(&response, collect, &body);
        bool ok = true;
        if (pass == 0) {
            ok = http_response_feed(&response, response_text, length);
        } else {
            for (size_t i = 0; ok && i < length; i++) {
                ok = http_response_feed(&response, response_text + i, 1);
            }
        }
        if (ok && close_at_end) {
            ok = http_response_finish(&response);
        }
        if (ok) {
            ok = response.state == HTTP_DONE && response.status == expected_status && text_is(&body, expected_body);
        }
        if (!ok) {
            all_ok = false;
        }
        http_response_free(&response);
        buf_free(&body);
    }
    return all_ok;
}

static void test_http(void)
{
    CHECK(http_parses("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nX: y\r\n\r\n"
                      "5\r\nhello\r\n7;ext=1\r\n, world\r\n0\r\nTrailer: t\r\n\r\n",
                      200, "hello, world", false));
    CHECK(http_parses("HTTP/1.1 404 Not Found\r\ncontent-length: 4\r\n\r\nnope", 404, "nope", false));
    CHECK(http_parses("HTTP/1.1 200 OK\n\nuntil close", 200, "until close", true));
    CHECK(http_parses("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n", 204, "", false));
    CHECK(http_parses("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n", 200, "", false));

    fprintf(stderr, "(expected HTTP error messages follow)\n");
    CHECK(!http_parses("HTTP/2 200\r\n\r\n", 200, "", false));
    CHECK(!http_parses("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", 200, "", false));
    CHECK(!http_parses("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", 200, "", false));
    CHECK(!http_parses("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort", 200, "short", true));

    // Headers past the limit are refused rather than buffered forever.
    Buf huge;
    buf_init(&huge, 200000);
    CHECK(buf_append_str(&huge, "HTTP/1.1 200 OK\r\n"));
    for (int i = 0; i < 5000; i++) {
        CHECK(buf_append_str(&huge, "X-Filler: 0123456789\r\n"));
    }
    CHECK(buf_append_str(&huge, "\r\n"));
    Buf body;
    buf_init(&body, 16);
    HttpResponse response;
    http_response_init(&response, collect, &body);
    CHECK(!http_response_feed(&response, huge.data, huge.length));
    http_response_free(&response);
    buf_free(&body);
    buf_free(&huge);
    fprintf(stderr, "(end of expected messages)\n");
}

// ---- sse ----------------------------------------------------------------

static bool record_event(void *context, const char *event, const char *data, size_t length)
{
    Buf *log = context;
    return buf_appendf(log, "[%s|%.*s]", event, (int)length, data);
}

static void test_sse(void)
{
    const char stream[] = ": comment\r\n"
                          "event: one\r\ndata: first\r\n\r\n"
                          "data:no space\n"
                          "data:  two spaces\n\n"
                          "event: ignored\rretry: 5\rid: 9\r\r"
                          "data: x\n\n"
                          "data: no blank line at end";
    for (int pass = 0; pass < 2; pass++) {
        Buf log;
        buf_init(&log, 4096);
        SseParser parser;
        sse_init(&parser, 1024, record_event, &log);
        bool ok = true;
        if (pass == 0) {
            ok = sse_feed(&parser, stream, strlen(stream));
        } else {
            for (size_t i = 0; ok && i < strlen(stream); i++) {
                ok = sse_feed(&parser, stream + i, 1);
            }
        }
        CHECK(ok);
        CHECK(text_is(&log, "[one|first][|no space\n two spaces][|x]"));
        sse_free(&parser);
        buf_free(&log);
    }

    // An event larger than the limit is refused.
    Buf log;
    buf_init(&log, 4096);
    SseParser parser;
    sse_init(&parser, 16, record_event, &log);
    fprintf(stderr, "(an expected buffer-limit message follows)\n");
    CHECK(!sse_feed(&parser, "data: 0123456789abcdefghij\n\n", 28));
    sse_free(&parser);
    buf_free(&log);
}

// ---- tls ----------------------------------------------------------------

static void test_tls_groups(void)
{
    CHECK(tls_group_allowed("X25519MLKEM768"));
    CHECK(!tls_group_allowed("SecP256r1MLKEM768"));
    CHECK(!tls_group_allowed("SecP384r1MLKEM1024"));
    CHECK(!tls_group_allowed("X25519"));
    CHECK(!tls_group_allowed("secp256r1"));
    CHECK(!tls_group_allowed("MLKEM768"));
    CHECK(!tls_group_allowed("x25519mlkem768"));
    CHECK(!tls_group_allowed(""));
    CHECK(!tls_group_allowed(nullptr));
}

// ---- http request bodies -----------------------------------------------

static bool capture_send(void *context, const void *data, size_t length)
{
    return buf_append(context, data, length);
}

static void test_http_sink(void)
{
    Buf wire;
    buf_init(&wire, 1024 * 1024);
    CHECK(buf_append_str(&wire, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"));
    HttpSink *sink = malloc(sizeof *sink);
    CHECK(sink != nullptr);
    http_sink_init(sink, capture_send, &wire);
    Buf expected;
    buf_init(&expected, 1024 * 1024);
    for (int i = 0; i < 4000; i++) {
        char piece[16];
        int length = snprintf(piece, sizeof piece, "%d,", i);
        CHECK(http_sink_write(sink, piece, (size_t)length));
        CHECK(buf_append(&expected, piece, (size_t)length));
    }
    CHECK(http_sink_finish(sink));
    free(sink);
    // Phi's own response parser must decode exactly what was written.
    Buf body;
    buf_init(&body, 1024 * 1024);
    HttpResponse response;
    http_response_init(&response, collect, &body);
    CHECK(http_response_feed(&response, wire.data, wire.length));
    CHECK(response.state == HTTP_DONE);
    CHECK(body.length == expected.length && memcmp(body.data, expected.data, body.length) == 0);
    http_response_free(&response);
    buf_free(&body);
    buf_free(&expected);
    buf_free(&wire);
}

// ---- chat ---------------------------------------------------------------

static char test_directory[256];

static void make_test_directory(void)
{
    snprintf(test_directory, sizeof test_directory, "%s/build/unit-XXXXXX", getenv("PWD"));
    CHECK(mkdtemp(test_directory) != nullptr);
    char state[300];
    snprintf(state, sizeof state, "%s/state", test_directory);
    CHECK(setenv("XDG_STATE_HOME", state, 1) == 0);
    CHECK(setenv("HOME", test_directory, 1) == 0);
    char display[512];
    snprintf(display, sizeof display, "%s/file", test_directory);
    CHECK(abbreviate_home(display, strlen(display)) == 6 && strcmp(display, "~/file") == 0);
    snprintf(display, sizeof display, "%s-more/file", test_directory);
    size_t length = strlen(display);
    CHECK(abbreviate_home(display, length) == length && display[0] == '/');
    // Themes and settings come from here too, never from the real config.
    char config[300];
    snprintf(config, sizeof config, "%s/config", test_directory);
    CHECK(setenv("XDG_CONFIG_HOME", config, 1) == 0);
    char cache[300];
    snprintf(cache, sizeof cache, "%s/cache", test_directory);
    CHECK(setenv("XDG_CACHE_HOME", cache, 1) == 0);
}

static void test_chat(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work", "model-a", "low", "Say \"hi\".\nThen stop.", "[{\"type\":\"function\"}]", false));
    char id[32];
    char path[4096];
    snprintf(id, sizeof id, "%s", chat.id);
    snprintf(path, sizeof path, "%s", chat.path);
    const char *items[] = {"{\"a\":1}", "{\"b\":\"two\"}", "{\"c\":\n[3]}"};
    for (int i = 0; i < 3; i++) {
        CHECK(chat_append_item(&chat, items[i], strlen(items[i])));
    }
    chat_close(&chat);

    // A crash mid-write leaves half a line at the end.
    int fd = open(path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    CHECK(write(fd, "{\"item\":{\"half", 14) == 14);
    close(fd);

    // Opening only reads: the half line may be a writer at work.
    struct stat before;
    CHECK(stat(path, &before) == 0);
    CHECK(chat_open(&chat, id));
    CHECK(chat.count == 3);
    struct stat after;
    CHECK(stat(path, &after) == 0 && after.st_size == before.st_size);
    // The next writer drops it.
    fprintf(stderr, "(an expected message about an unfinished line follows)\n");
    CHECK(chat_drop_torn_tail(&chat));
    CHECK(stat(path, &after) == 0 && after.st_size == before.st_size - 14);
    size_t length = 0;
    const char *item = chat_item(&chat, 2, &length);
    CHECK(length == 10 && memcmp(item, "{\"c\": [3]}", 10) == 0);
    item = chat_item(&chat, 0, &length);
    CHECK(length == 7 && memcmp(item, "{\"a\":1}", 7) == 0);
    CHECK(text_is(&chat.instructions_json, "\"Say \\\"hi\\\".\\nThen stop.\""));
    CHECK(text_is(&chat.tools_json, "[{\"type\":\"function\"}]"));
    CHECK(text_is(&chat.cwd, "/work"));
    CHECK(chat_set_settings(&chat, "model-b", "high"));
    const char fourth[] = "{\"d\":4}";
    CHECK(chat_append_item(&chat, fourth, strlen(fourth)));
    chat_close(&chat);

    CHECK(chat_open(&chat, id));
    CHECK(chat.count == 4);
    CHECK(text_is(&chat.model, "model-b"));
    CHECK(text_is(&chat.effort, "high"));
    chat_close(&chat);

    fprintf(stderr, "(expected messages about bad chat ids follow)\n");
    CHECK(!chat_open(&chat, "../escape"));
    CHECK(!chat_open(&chat, "no-such-chat"));
}

// ---- tools --------------------------------------------------------------

static bool contains(const Buf *buffer, const char *text)
{
    if (buffer->data == nullptr) {
        return false;
    }
    return memmem(buffer->data, buffer->length, text, strlen(text)) != nullptr;
}

static bool run_tool(const char *name, const char *arguments, Buf *output)
{
    Buf attach;
    buf_init(&attach, 4096);
    bool ok = tool_run(name, arguments, strlen(arguments), test_directory, "tools-test", "[]", output, &attach, nullptr);
    buf_free(&attach);
    return ok;
}

// ---- apply_patch and jobs ---------------------------------------------------

static bool file_holds(const char *relative, const char *expected)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", test_directory, relative);
    Buf content;
    buf_init(&content, 1024 * 1024);
    bool same = read_file(path, &content, 1024 * 1024) && content.length == strlen(expected) &&
                (content.length == 0 || memcmp(content.data, expected, content.length) == 0);
    if (!same) {
        fprintf(stderr, "  %s holds \"%.*s\"; expected \"%s\"\n", relative, (int)content.length,
                content.data == nullptr ? "" : content.data, expected);
    }
    buf_free(&content);
    return same;
}

static bool file_exists(const char *relative)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", test_directory, relative);
    return access(path, F_OK) == 0;
}

static void put_file(const char *relative, const char *content)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", test_directory, relative);
    CHECK(make_parent_directories(path));
    char message[512];
    CHECK(overwrite_file(path, content, strlen(content), message, sizeof message) == nullptr);
}

static bool patch(const char *text, Buf *output)
{
    return patch_apply(text, strlen(text), test_directory, output, nullptr);
}

static void test_patch(void)
{
    Buf output;
    buf_init(&output, 1024 * 1024);

    // Adding a file, folders and all.
    CHECK(patch("*** Begin Patch\n*** Add File: p/new.txt\n+a\n+\n+b\n*** End Patch\n", &output));
    CHECK(contains(&output, "Success. Updated the following files:\nA p/new.txt"));
    CHECK(file_holds("p/new.txt", "a\n\nb\n"));

    // A hunk with context, then one found after an @@ line, then lines
    // only added, at the end.
    put_file("p/code.c", "int a;\nint b;\nint c;\nint d;\n");
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n@@\n int a;\n-int b;\n+int B;\n int c;\n"
                "@@ int c;\n int d;\n+int e;\n*** End Patch",
                &output));
    CHECK(contains(&output, "M p/code.c"));
    CHECK(file_holds("p/code.c", "int a;\nint B;\nint c;\nint d;\nint e;\n"));
    Buf preview;
    buf_init(&preview, max_diff_bytes);
    const char append[] = "*** Begin Patch\n*** Update File: p/code.c\n@@\n+int f;\n*** End Patch";
    CHECK(patch_apply(append, strlen(append), test_directory, &output, &preview));
    CHECK(text_is(&preview, "+1 -0\n 4 int d;\n 5 int e;\n+6 int f;\n"));
    buf_free(&preview);
    CHECK(file_holds("p/code.c", "int a;\nint B;\nint c;\nint d;\nint e;\nint f;\n"));
    // A first hunk may leave out its @@; numbers after @@ are ignored.
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n int a;\n-int B;\n+int b;\n@@ -5,2 +5,2 @@\n-int f;\n"
                "*** End Patch",
                &output));
    CHECK(file_holds("p/code.c", "int a;\nint b;\nint c;\nint d;\nint e;\n"));

    // Spaces at line ends do not stop a match; \r\n endings stay.
    put_file("p/spaces.txt", "x = 1;   \ny = 2;\n");
    CHECK(patch("*** Begin Patch\n*** Update File: p/spaces.txt\n-x = 1;\n+x = 3;\n y = 2;\n*** End Patch", &output));
    CHECK(file_holds("p/spaces.txt", "x = 3;\ny = 2;\n"));
    put_file("p/crlf.txt", "l1\r\nl2\r\n");
    CHECK(patch("*** Begin Patch\r\n*** Update File: p/crlf.txt\r\n l1\r\n-l2\r\n+L2\r\n*** End Patch\r\n", &output));
    CHECK(file_holds("p/crlf.txt", "l1\r\nL2\r\n"));

    // *** End of File ties a hunk to the end.
    put_file("p/twice.txt", "a\nb\na\nb\n");
    CHECK(patch("*** Begin Patch\n*** Update File: p/twice.txt\n a\n-b\n+c\n*** End of File\n*** End Patch", &output));
    CHECK(file_holds("p/twice.txt", "a\nb\na\nc\n"));

    // Any failure changes nothing.
    CHECK(patch("*** Begin Patch\n*** Add File: p/second.txt\n+x\n*** Update File: p/code.c\n@@\n-int zzz;\n"
                "+int y;\n*** End Patch",
                &output));
    CHECK(contains(&output, "error: p/code.c: the hunk at line 5 does not match the file"));
    CHECK(contains(&output, "int zzz;") && contains(&output, "Nothing was changed."));
    CHECK(!file_exists("p/second.txt"));
    CHECK(patch("*** Update File: p/code.c\n*** End Patch", &output) && contains(&output, "*** Begin Patch"));
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n-int a;\n", &output) && contains(&output, "*** End Patch"));
    CHECK(patch("*** Begin Patch\n*** Delete File: p/new.txt\n*** Delete File: p/new.txt\n*** End Patch", &output));
    CHECK(contains(&output, "appears twice") && file_exists("p/new.txt"));
    CHECK(patch("*** Begin Patch\n*** Delete File: p/none.txt\n*** End Patch", &output) &&
          contains(&output, "error: p/none.txt: No such file"));
    CHECK(patch("*** Begin Patch\n*** Frobnicate: x\n*** End Patch", &output) && contains(&output, "line 2: expected"));
    CHECK(patch("*** Begin Patch\n*** Add File: p/bad.txt\nno plus\n*** End Patch", &output) &&
          contains(&output, "every line starts with +") && !file_exists("p/bad.txt"));
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n@@ int nowhere;\n+x\n*** End Patch", &output) &&
          contains(&output, "cannot find the line \"int nowhere;\""));

    // Renaming with a change, and deleting, together.
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n*** Move to: p/sub/moved.c\n@@\n int e;\n+int z;\n"
                "*** Delete File: p/new.txt\n*** End Patch",
                &output));
    CHECK(contains(&output, "M p/sub/moved.c\nD p/new.txt"));
    CHECK(!file_exists("p/code.c") && !file_exists("p/new.txt"));
    CHECK(file_holds("p/sub/moved.c", "int a;\nint b;\nint c;\nint d;\nint e;\nint z;\n"));

    // Through the tool: shown by its files.
    const char call[] = "{\"input\":\"*** Begin Patch\\n*** Update File: p/twice.txt\\n-c\\n+d\\n"
                        "*** Add File: p/third.txt\\n+3\\n*** End Patch\"}";
    Buf summary;
    buf_init(&summary, 4096);
    CHECK(tool_describe("apply_patch", call, strlen(call), &summary));
    CHECK(strcmp(summary.data, "apply_patch p/twice.txt, p/third.txt") == 0);
    CHECK(run_tool("apply_patch", call, &output) && contains(&output, "Success."));
    CHECK(file_holds("p/twice.txt", "a\nb\na\nd\n") && file_holds("p/third.txt", "3\n"));
    buf_free(&summary);
    buf_free(&output);
}

static void test_jobs(void)
{
    Buf output;
    buf_init(&output, 1024 * 1024);
    const char *id = "jobs-test";

    // A job that ends at once: its output and exit come back with it.
    CHECK(job_start(id, test_directory, "echo hello; echo oops >&2", &output));
    CHECK(contains(&output, "Started job 1.") && contains(&output, "hello\n") && contains(&output, "oops\n"));
    CHECK(contains(&output, "[job 1: exited with code 0]"));
    CHECK(job_output(id, 1, 0, &output) && contains(&output, "(no new output)"));

    // Input, then stopping.
    CHECK(job_start(id, test_directory, "cat", &output) && contains(&output, "[job 2: running]"));
    JobView view;
    CHECK(job_preview(id, 2, &view, nullptr) && view.running);
    CHECK(job_input(id, 2, "ping\n", 5, &output) && contains(&output, "ping\n"));
    CHECK(contains(&output, "[job 2: running]"));
    CHECK(job_stop(id, 2, &output) && contains(&output, "[job 2: killed by signal 15]"));
    CHECK(job_input(id, 2, "x", 1, &output) && contains(&output, "error: job 2 is not running"));

    // Waiting for the end.
    CHECK(job_start(id, test_directory, "sleep 1.5; echo late; exit 3", &output));
    CHECK(contains(&output, "[job 3: running]"));
    for (int i = 0; i < 200; i++) {
        bool available = job_preview(id, 3, &view, nullptr);
        if (!available || !view.running) {
            break;
        }
        usleep(20000);
    }
    Buf preview;
    buf_init(&preview, 4096);
    CHECK(job_preview(id, 3, &view, &preview) && !view.running && view.code == 3);
    CHECK(view.elapsed_ms >= 1000 && text_is(&preview, "late\n"));
    buf_free(&preview);
    CHECK(job_output(id, 3, 10, &output) && contains(&output, "late\n"));
    CHECK(contains(&output, "[job 3: exited with code 3]"));

    // Much output: the start and end of what is new, and only the last
    // 4 MiB is kept.
    Buf seen;
    buf_init(&seen, 1024 * 1024);
    CHECK(job_start(id, test_directory, "head -c 5000000 /dev/zero | tr '\\0' a; echo; echo END", &output));
    CHECK(buf_append(&seen, output.data, output.length));
    CHECK(job_output(id, 4, 10, &output) && buf_append(&seen, output.data, output.length));
    CHECK(contains(&seen, "earlier bytes were dropped") && contains(&seen, "bytes omitted"));
    CHECK(contains(&seen, "END\n") && contains(&seen, "[job 4: exited with code 0]"));
    CHECK(seen.length < 100 * 1024);
    buf_free(&seen);
    char path[600];
    snprintf(path, sizeof path, "%s/state/phi2/chats/jobs-test.jobs/4/output", test_directory);
    struct stat info;
    CHECK(stat(path, &info) == 0 && (size_t)info.st_size <= 4 * 1024 * 1024);

    // The list, and jobs that are not there.
    CHECK(job_output(id, 0, 0, &output));
    CHECK(contains(&output, "[job 1: exited with code 0]  echo hello; echo oops >&2\n"));
    CHECK(contains(&output, "[job 2: killed by signal 15]  cat\n"));
    CHECK(job_output(id, 99, 0, &output) && contains(&output, "error: there is no job 99"));
    CHECK(job_output(id, 1, 601, &output) && contains(&output, "error: wait_s"));

    // Shown by number.
    Buf summary;
    buf_init(&summary, 4096);
    const char call[] = "{\"job\":3,\"wait_s\":1}";
    CHECK(tool_describe("job_output", call, strlen(call), &summary) && strcmp(summary.data, "job_output job 3") == 0);
    buf_free(&summary);

    // Deleting the chat kills its jobs.
    CHECK(job_start(id, test_directory, "sleep 100", &output) && contains(&output, "[job 5: running]"));
    snprintf(path, sizeof path, "%s/state/phi2/chats/jobs-test.jobs/5/state", test_directory);
    Buf state;
    buf_init(&state, 256);
    long long group = 0;
    CHECK(read_file(path, &state, 256) && sscanf(state.data, "%lld", &group) == 1 && group > 1);
    buf_free(&state);
    CHECK(jobs_delete(id));
    snprintf(path, sizeof path, "%s/state/phi2/chats/jobs-test.jobs", test_directory);
    CHECK(access(path, F_OK) != 0);
    CHECK(kill(-(pid_t)group, 0) != 0 && errno == ESRCH);
    // The shell exits first. Its child holds the output pipe open.
    CHECK(job_start(id, test_directory, "sleep 60 & echo started", &output));
    CHECK(contains(&output, "children still running"));
    CHECK(job_stop(id, 1, &output));
    CHECK(!contains(&output, "still running") && contains(&output, "exited with code 0"));
    CHECK(job_start(id, test_directory, "sleep 60 & echo started", &output));
    CHECK(contains(&output, "children still running"));
    CHECK(jobs_delete(id));
    buf_free(&output);
}

static void test_tools(void)
{
    Buf output;
    buf_init(&output, 64 * 1024);

    CHECK(run_tool("bash", "{\"command\":\"echo hi; exit 3\"}", &output));
    CHECK(text_is(&output, "hi\n[exit code 3]"));

    // A command that closes its output and keeps running is still timed out.
    long long started_ms = monotonic_ms();
    CHECK(run_tool("bash", "{\"command\":\"exec >&- 2>&-; sleep 30\",\"timeout_s\":1}", &output));
    CHECK(contains(&output, "[killed after the 1 s timeout]"));
    CHECK(monotonic_ms() - started_ms < 3000);

    // A background job holding the pipe open does not keep the call waiting.
    started_ms = monotonic_ms();
    CHECK(run_tool("bash", "{\"command\":\"sleep 30 & echo started\"}", &output));
    CHECK(text_is(&output, "started\n[exit code 0]"));
    CHECK(monotonic_ms() - started_ms < 3000);

    // Long output keeps its first and last 16 KiB.
    CHECK(run_tool("bash", "{\"command\":\"head -c 100000 /dev/zero | tr '\\\\0' a; echo; echo END\"}", &output));
    CHECK(contains(&output, "bytes omitted"));
    CHECK(contains(&output, "END\n[exit code 0]"));
    CHECK(output.length < 33 * 1024);

    CHECK(run_tool("bash", "{\"command\":\"true\",\"timeout_s\":0}", &output));
    CHECK(contains(&output, "error: timeout_s"));

    CHECK(run_tool("write", "{\"path\":\"sub/f.txt\",\"content\":\"one\\ntwo\\nthree\\ntwo\\n\"}", &output));
    CHECK(contains(&output, "wrote 18 bytes"));
    CHECK(run_tool("read", "{\"path\":\"sub/f.txt\",\"offset\":2,\"limit\":2}", &output));
    CHECK(text_is(&output, "     2\ttwo\n     3\tthree\n"));
    CHECK(run_tool("read", "{\"path\":\"sub/f.txt\",\"offset\":9}", &output));
    CHECK(contains(&output, "the file has 4 lines"));

    CHECK(run_tool("edit", "{\"path\":\"sub/f.txt\",\"old_text\":\"two\",\"new_text\":\"2\"}", &output));
    CHECK(contains(&output, "occurs 2 times"));
    CHECK(run_tool("edit", "{\"path\":\"sub/f.txt\",\"old_text\":\"three\\ntwo\",\"new_text\":\"3\\n2\"}", &output));
    CHECK(contains(&output, "replaced 1 occurrence"));
    CHECK(run_tool("read", "{\"path\":\"sub/f.txt\"}", &output));
    CHECK(text_is(&output, "     1\tone\n     2\ttwo\n     3\t3\n     4\t2\n"));

    fprintf(stderr, "(expected messages from failing tool calls follow)\n");
    CHECK(run_tool("edit", "{\"path\":\"missing.txt\",\"old_text\":\"a\",\"new_text\":\"b\"}", &output));
    CHECK(contains(&output, "does not exist"));
    CHECK(run_tool("read", "{\"path\":\"missing.txt\"}", &output));
    CHECK(contains(&output, "error: cannot open"));
    CHECK(run_tool("read", "{\"offset\":1}", &output));
    CHECK(contains(&output, "missing argument path"));
    CHECK(run_tool("read", "not json", &output));
    CHECK(contains(&output, "not valid JSON"));
    CHECK(run_tool("dance", "{}", &output));
    CHECK(contains(&output, "no tool named dance"));
    const char *names[] = {"read", "write", "edit", "bash", "job_start", "apply_patch"};
    const char *keys[] = {"path", "path", "path", "command", "command", "input"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char args[128];
        snprintf(args, sizeof args, "{\"%s\":\"\"}", keys[i]);
        CHECK(run_tool(names[i], args, &output) && contains(&output, "must not be empty"));
        snprintf(args, sizeof args, "{\"%s\":\"a\\u0000b\"}", keys[i]);
        CHECK(run_tool(names[i], args, &output) && contains(&output, "null byte"));
    }
    CHECK(run_tool("write", "{\"path\":\"empty\",\"content\":\"\"}", &output));
    char empty_path[512];
    snprintf(empty_path, sizeof empty_path, "%s/empty", test_directory);
    Buf empty;
    buf_init(&empty, 16);
    CHECK(read_file(empty_path, &empty, 16) && empty.data != nullptr && empty.data[0] == '\0');
    buf_free(&empty);
    buf_free(&output);
}

// ---- images -------------------------------------------------------------

static bool write_test_file(const char *path, const unsigned char *data, size_t length)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }
    bool ok = write(fd, data, length) == (ssize_t)length;
    close(fd);
    return ok;
}

// Neither side of this fixture is generated by the current chat writer.
// Changing the expected bytes means changing what an existing chat sends.
static void test_saved_request(void)
{
    const char id[] = "saved-request";
    const char saved[] =
        "{\"phi_chat\":1,\"id\":\"saved-request\",\"created\":1,\"cwd\":\"/\",\"model\":\"m\",\"effort\":\"high\","
        "\"instructions\":\"a\\u0020b\",\"tools\":[ {\"name\":\"old\"} ]}\n"
        "{\"item\":{\"role\":\"user\",\"content\":\"before\"}}\n"
        "{\"compaction\":{\"role\":\"user\", \"content\":\"summary\"}}\n"
        "{\"item\":{\"role\":\"user\",\"content\":[{\"type\":\"input_image\",\"image_url\":\"phi-image:"
        "4c4b6a3be1314ab86138bef4314dde022e600960d8689a2c8f8631802d20dab6.png\"}]},\"diff\":\"UI only\"}\n";
    const char expected[] =
        "{\"model\":\"m\",\"instructions\":\"a\\u0020b\",\"input\":[{\"role\":\"user\", \"content\":\"summary\"},"
        "{\"role\":\"user\",\"content\":[{\"type\":\"input_image\",\"image_url\":\"data:image/png;base64,iVBORw0KGgo=\"}]}],"
        "\"tools\":[ {\"name\":\"old\"} ],\"tool_choice\":\"auto\",\"parallel_tool_calls\":true,"
        "\"reasoning\":{\"effort\":\"high\",\"summary\":\"auto\"},\"store\":false,\"stream\":true,"
        "\"include\":[\"reasoning.encrypted_content\"],\"prompt_cache_key\":\"saved-request\"}";
    char path[4200];
    CHECK(chat_side_path(id, ".jsonl", path, sizeof path));
    CHECK(write_test_file(path, (const unsigned char *)saved, strlen(saved)));
    Chat chat;
    CHECK(chat_open(&chat, id));
    CHECK(mkdir(chat.images_dir, 0700) == 0);
    snprintf(path, sizeof path, "%s/4c4b6a3be1314ab86138bef4314dde022e600960d8689a2c8f8631802d20dab6.png",
             chat.images_dir);
    const unsigned char png[] = "\x89PNG\r\n\x1a\n";
    CHECK(write_test_file(path, png, 8));
    HttpSink sink;
    Buf wire;
    buf_init(&wire, 4096);
    http_sink_init(&sink, capture_send, &wire);
    CHECK(codex_write_body(&chat, nullptr, &sink));
    CHECK(wire.length == 0 && sink.used == strlen(expected) && memcmp(sink.buffer, expected, sink.used) == 0);

    // A same-sized change must fail before even the data URL is emitted.
    CHECK(write_test_file(path, (const unsigned char *)"12345678", 8));
    http_sink_init(&sink, capture_send, &wire);
    CHECK(!codex_write_body(&chat, nullptr, &sink));
    CHECK(wire.length == 0 && memmem(sink.buffer, sink.used, "data:", 5) == nullptr);
    CHECK(truncate(path, (off_t)max_image_bytes + 1) == 0);
    CHECK(!chat_write_item(&chat, 2, nullptr));
    CHECK(unlink(path) == 0);
    CHECK(!chat_write_item(&chat, 2, nullptr));
    CHECK(chat_append_summary(&chat, "{}", 2));
    http_sink_init(&sink, capture_send, &wire);
    CHECK(codex_write_body(&chat, nullptr, &sink));
    buf_free(&wire);
    chat_close(&chat);
    CHECK(chat_delete(id));
}

static void test_video_context(void)
{
    Chat chat;
    CHECK(chat_create(&chat, test_directory, "gpt-6.3-astra", "low", "i", "[]", false));
    char parent[32];
    snprintf(parent, sizeof parent, "%s", chat.id);
    const char user[] = "{\"type\":\"message\",\"role\":\"user\",\"content\":[" VIDEO_REF
                        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.vid\"}]}";
    const char call[] = "{\"type\":\"video_read_call\",\"execution\":\"client\",\"call_id\":\"c\"}";
    char path[4200];
    CHECK(mkdir(chat.images_dir, 0700) == 0);
    const char binding[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.vid";
    snprintf(path, sizeof path, "%s/%s", chat.images_dir, binding);
    CHECK(write_test_file(path, (const unsigned char *)"private", 7));
    CHECK(!video_active(&chat));
    CHECK(chat_append_item(&chat, user, strlen(user)));
    HttpSink remote;
    Buf body;
    buf_init(&body, 4096);
    http_sink_init(&remote, capture_send, &body);
    CHECK(codex_write_body(&chat, nullptr, &remote));
    CHECK(memmem(remote.buffer, remote.used, "video_frames", 12));
    CHECK(memmem(remote.buffer, remote.used, binding, strlen(binding)));
    CHECK(!memmem(remote.buffer, remote.used, "video_read", 10));
    CHECK(!memmem(remote.buffer, remote.used, "input_video_reference", 21));
    buf_free(&body);
    CHECK(chat_set_settings(&chat, "local:gpt-6.3-astra", "low"));
    CHECK(chat_append_item(&chat, call, strlen(call)));
    CHECK(agent_close_calls(&chat) && agent_close_calls(&chat) && chat.count == 3);
    char branch[32];
    CHECK(chat_branch(&chat, 0, branch));
    chat_close(&chat);
    CHECK(chat_delete(parent));
    CHECK(chat_open(&chat, branch) && video_active(&chat));
    snprintf(path, sizeof path, "%s/%s", chat.images_dir, binding);
    CHECK(access(path, F_OK) == 0);
    HttpSink sink;
    Buf wire;
    buf_init(&wire, 4096);
    http_sink_init(&sink, capture_send, &wire);
    CHECK(codex_write_body(&chat, nullptr, &sink));
    CHECK(memmem(sink.buffer, sink.used, "video_read_call_output", 22));
    CHECK(memmem(sink.buffer, sink.used, "\"tools\":[{\"type\":\"video_read\"", 29));
    CHECK(!memmem(sink.buffer, sink.used, "private", 7));
    CHECK(chat_append_summary(&chat, "{}", 2));
    CHECK(!video_active(&chat));
    http_sink_init(&sink, capture_send, &wire);
    CHECK(codex_write_body(&chat, nullptr, &sink));
    CHECK(!memmem(sink.buffer, sink.used, "video_read", 10));
    buf_free(&wire);
    chat_close(&chat);
    CHECK(chat_delete(branch));
}

static void test_local_replay(void)
{
    Chat chat;
    CHECK(chat_create(&chat, test_directory, "local:test", "low", "i", "[]", false));
    const char raw[] = "{\"type\":\"reasoning\",\"content\":[{\"type\":\"reasoning_text\",\"text\":\"sample\"}]}";
    CHECK(chat_append_item(&chat, raw, strlen(raw)));
    HttpSink sink;
    Buf wire;
    buf_init(&wire, 4096);
    http_sink_init(&sink, capture_send, &wire);
    CHECK(codex_write_body(&chat, nullptr, &sink));
    CHECK(memmem(sink.buffer, sink.used, raw, strlen(raw)));
    CHECK(chat_set_settings(&chat, "gpt-6.3-astra", "low"));
    http_sink_init(&sink, capture_send, &wire);
    CHECK(codex_write_body(&chat, "{}", &sink));
    CHECK(memmem(sink.buffer, sink.used, "\"input\":[{}]", 12));
    CHECK(chat.count == 1);
    buf_free(&wire);
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    chat_close(&chat);
    CHECK(chat_delete(id));
}

static void test_images(void)
{
    // A fake PNG: the right signature, then about 100 KB of varied bytes, so
    // the streamed base64 crosses several 48 KiB reads.
    size_t image_length = 100001;
    unsigned char *image = malloc(image_length);
    CHECK(image != nullptr);
    memcpy(image, "\x89PNG\r\n\x1a\n", 8);
    for (size_t i = 8; i < image_length; i++) {
        image[i] = (unsigned char)((i * 2654435761u) >> 13);
    }
    char png_path[400];
    char text_path[400];
    char big_path[400];
    snprintf(png_path, sizeof png_path, "%s/picture.png", test_directory);
    snprintf(text_path, sizeof text_path, "%s/notes.txt", test_directory);
    snprintf(big_path, sizeof big_path, "%s/huge.png", test_directory);
    CHECK(write_test_file(png_path, image, image_length));
    CHECK(write_test_file(text_path, (const unsigned char *)"plain text\n", 11));
    CHECK(write_test_file(big_path, image, 8));
    CHECK(truncate(big_path, (off_t)max_image_bytes + 1) == 0);
    CHECK(chat_file_is_image(png_path));
    CHECK(!chat_file_is_image(text_path));

    Chat chat;
    CHECK(chat_create(&chat, test_directory, "m", "low", "i", "[]", false));
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    ImageRef first;
    ImageRef second;
    Buf reason;
    buf_init(&reason, 4096);
    CHECK(chat_add_image(&chat, png_path, &first, &reason));
    CHECK(chat_add_image(&chat, png_path, &second, &reason));
    CHECK(strcmp(first.name, second.name) == 0);
    CHECK(strlen(first.name) == 68 && strcmp(first.name + 64, ".png") == 0);
    CHECK(!chat_add_image(&chat, text_path, &second, &reason));
    CHECK(contains(&reason, "not a PNG, JPEG, GIF or WebP image"));
    CHECK(!chat_add_image(&chat, big_path, &second, &reason));
    CHECK(contains(&reason, "images may be at most 20 MiB"));

    Buf item;
    buf_init(&item, 4096);
    CHECK(buf_append_str(&item, "{\"content\":[{\"type\":\"input_text\",\"text\":\"look\"},"));
    CHECK(chat_append_image_part(&item, &first));
    CHECK(buf_append_str(&item, ",") && chat_append_image_part(&item, &first) && buf_append_str(&item, "]}"));
    CHECK(chat_append_item(&chat, item.data, item.length));
    const char plain[] = "{\"plain\":true}";
    CHECK(chat_append_item(&chat, plain, strlen(plain)));
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    CHECK(chat.count == 2);

    // Deleting the parent must not change the branch's request bytes.
    char branch[32];
    CHECK(chat_branch(&chat, 0, branch));
    chat_close(&chat);
    CHECK(chat_delete(id));
    CHECK(chat_open(&chat, branch));
    CHECK(chat.count == 2);

    // The expected request bytes, with the image encoded in one go.
    unsigned char *encoded = malloc(image_length / 3 * 4 + 8);
    CHECK(encoded != nullptr);
    int encoded_length = EVP_EncodeBlock(encoded, image, (int)image_length);
    Buf expected;
    buf_init(&expected, 1024 * 1024);
    CHECK(buf_append_str(&expected, "{\"content\":[{\"type\":\"input_text\",\"text\":\"look\"},"));
    for (int copy = 0; copy < 2; copy++) {
        if (copy == 1) {
            CHECK(buf_append_str(&expected, ","));
        }
        CHECK(buf_append_str(&expected, "{\"type\":\"input_image\",\"image_url\":\"data:image/png;base64,"));
        CHECK(buf_append(&expected, encoded, (size_t)encoded_length));
        CHECK(buf_append_str(&expected, "\"}"));
    }
    CHECK(buf_append_str(&expected, "]}{\"plain\":true}"));

    Buf wire;
    buf_init(&wire, 1024 * 1024);
    HttpSink *sink = malloc(sizeof *sink);
    CHECK(sink != nullptr);
    http_sink_init(sink, capture_send, &wire);
    CHECK(chat_write_item(&chat, 0, sink));
    CHECK(chat_write_item(&chat, 1, sink));
    CHECK(http_sink_finish(sink));
    free(sink);
    Buf body;
    buf_init(&body, 1024 * 1024);
    HttpResponse response;
    http_response_init(&response, collect, &body);
    const char head[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    CHECK(http_response_feed(&response, head, strlen(head)));
    CHECK(http_response_feed(&response, wire.data, wire.length));
    CHECK(body.length == expected.length && memcmp(body.data, expected.data, body.length) == 0);
    http_response_free(&response);
    // Golden wire fixture: the image above, the exact frozen header fields,
    // and the fixed Codex request envelope. No display metadata belongs here.
    Buf golden;
    buf_init(&golden, 1024 * 1024);
    CHECK(buf_append_str(&golden, "{\"model\":\"m\",\"instructions\":\"i\",\"input\":["));
    CHECK(buf_append(&golden, expected.data, expected.length - strlen(plain)));
    CHECK(buf_append_str(&golden, ","));
    CHECK(buf_append_str(&golden, plain));
    CHECK(buf_appendf(&golden, "],\"tools\":[],\"tool_choice\":\"auto\",\"parallel_tool_calls\":true,"
                        "\"reasoning\":{\"effort\":\"low\",\"summary\":\"auto\"},\"store\":false,\"stream\":true,"
                        "\"include\":[\"reasoning.encrypted_content\"],\"prompt_cache_key\":\"%s\"}", chat.id));
    buf_clear(&wire);
    buf_clear(&body);
    sink = malloc(sizeof *sink);
    CHECK(sink != nullptr);
    http_sink_init(sink, capture_send, &wire);
    CHECK(codex_write_body(&chat, nullptr, sink));
    CHECK(http_sink_finish(sink));
    free(sink);
    http_response_init(&response, collect, &body);
    CHECK(http_response_feed(&response, head, strlen(head)));
    CHECK(http_response_feed(&response, wire.data, wire.length));
    CHECK(body.length == golden.length && memcmp(body.data, golden.data, golden.length) == 0);
    http_response_free(&response);
    buf_free(&golden);
    chat_close(&chat);

    // read hands an image back for attaching instead of reading it as text.
    Buf output;
    Buf summary;
    Buf attach;
    buf_init(&output, 64 * 1024);
    buf_init(&summary, 4096);
    buf_init(&attach, 4096);
    const char read_image[] = "{\"path\":\"picture.png\"}";
    CHECK(tool_run("read", read_image, strlen(read_image), test_directory, "tools-test", "[]", &output, &attach, nullptr));
    CHECK(strcmp(attach.data, png_path) == 0);
    CHECK(contains(&output, "image "));

    buf_free(&output);
    buf_free(&summary);
    buf_free(&attach);
    buf_free(&body);
    buf_free(&wire);
    buf_free(&expected);
    buf_free(&item);
    buf_free(&reason);
    free(encoded);
    free(image);
}

// ---- the terminal UI's parts -------------------------------------------

static Theme builtin_theme(void)
{
    Theme theme;
    bool loaded = theme_builtin(&theme);
    CHECK(loaded);
    return theme;
}

static bool text_equals(const Theme *theme, ThemeText text, const char *expected)
{
    const char *actual = theme_text(theme, text);
    if (strcmp(actual, expected) != 0) {
        fprintf(stderr, "  theme text is \"%s\"; expected \"%s\"\n", actual, expected);
        return false;
    }
    return true;
}

// A theme file that must be refused, with a reason that says expected.
static bool theme_refuses(const char *text, const char *expected)
{
    Theme theme = builtin_theme();
    Buf reason;
    buf_init(&reason, 1024);
    bool refused = !theme_parse(&theme, text, strlen(text), &reason);
    bool explained = contains(&reason, expected);
    if (!refused || !explained) {
        fprintf(stderr, "  theme \"%s\" gave \"%s\"\n", text, reason.data);
    }
    buf_free(&reason);
    theme_free(&theme);
    return refused && explained;
}

static void test_theme(void)
{
    Theme theme = builtin_theme();
    CHECK(theme.accent == 0xefad86 && theme.background == 0x161918);
    CHECK(text_equals(&theme, theme.glyph_prompt, "❯"));
    CHECK(text_equals(&theme, theme.glyph_reply, "●"));
    CHECK(theme.margin == 1 && theme.gap == 1 && theme.anchor == ANCHOR_BOTTOM);
    CHECK(theme.prompt_border == BORDER_BOTH && theme.footer_mode == MODE_STYLE_PLAIN && theme.footer_gap == 0);
    CHECK(theme.user_panel && !theme.prompt_panel && !theme.panel_edges && !theme.panel_rail);
    CHECK(theme.done_align == ALIGN_LEFT && theme.done_words.count == 0 && !theme.thinking);
    CHECK(theme.spinner_words.count == 0 && theme.welcome && theme.art_rows == 0 && theme.blink_rows == 0);

    // A theme file changes only what it names; a list it names starts over.
    Buf reason;
    buf_init(&reason, 1024);
    const char mine[] = "# mine\n"
                        "\n"
                        "accent  #102030\n"
                        "  text default  \n"
                        "glyph.user \" > \"\n"
                        "welcome.title \"say \\\"hi\\\" \\\\\"\n"
                        "spinner.word Baking\n"
                        "spinner.word Brewing\n"
                        "tool.title.bash \"$ {detail}\"\n"
                        "tool.hide_output read\n"
                        "layout.anchor top\n"
                        "prompt.border both\n"
                        "footer.mode badge\n"
                        "thinking off\n";
    CHECK(theme_parse(&theme, mine, strlen(mine), &reason));
    CHECK(theme.accent == 0x102030 && theme.text == color_default && theme.error == 0xff9189);
    CHECK(text_equals(&theme, theme.glyph_user, " > "));
    CHECK(text_equals(&theme, theme.welcome_title, "say \"hi\" \\"));
    CHECK(theme.spinner_words.count == 2);
    CHECK(text_equals(&theme, theme.spinner_words.items[1], "Brewing"));
    CHECK(text_equals(&theme, theme_tool_title(&theme, "bash"), "$ {detail}"));
    CHECK(text_equals(&theme, theme_tool_title(&theme, "read"), "{Name}  {detail}"));
    CHECK(theme_hides_output(&theme, "read") && !theme_hides_output(&theme, "bash"));
    CHECK(theme.anchor == ANCHOR_TOP && theme.prompt_border == BORDER_BOTH);
    CHECK(theme.footer_mode == MODE_STYLE_BADGE && !theme.thinking);

    // Gestures: frames of rows, played at an interval.
    const char moving[] = "welcome.gesture 100\n"
                          "welcome.frame\n"
                          "welcome.row a\n"
                          "welcome.row b\n"
                          "welcome.frame\n"
                          "welcome.row c\n"
                          "welcome.intro 1\n";
    CHECK(theme_parse(&theme, moving, strlen(moving), &reason));
    CHECK(theme.gesture_count == 1 && theme.frame_count == 2 && theme.frame_row_count == 3);
    CHECK(theme.gestures[0].interval_ms == 100 && theme.gestures[0].frame_count == 2);
    CHECK(theme.frames[1].first_row == 2 && theme.frames[1].row_count == 1 && theme.intro_count == 1);
    buf_free(&reason);
    theme_free(&theme);

    CHECK(theme_refuses("accent #102030\nnope 1\n", "line 2: there is no setting named nope"));
    CHECK(theme_refuses("accent #102030\naccent #102030\n", "line 2: accent is set twice"));
    CHECK(theme_refuses("tool #12345\n", "line 1: #12345 is not #rrggbb, 0–255 or default"));
    CHECK(theme_refuses("tool #123456 #654321\n", "is not #rrggbb, 0–255 or default"));
    CHECK(theme_refuses("footer.left \"{mode} {colour}\"\n", "there is no {colour} here"));
    CHECK(theme_refuses("tool.title \"{model}\"\n", "there is no {model} here"));
    CHECK(theme_refuses("footer.left \"{mode\"\n", "a { has no closing }"));
    CHECK(theme_refuses("layout.gap 3\n", "layout.gap is a whole number from 0 to 2"));
    CHECK(theme_refuses("layout.anchor middle\n", "middle is not a choice for layout.anchor"));
    CHECK(theme_refuses("thinking yes\n", "thinking is on or off"));
    CHECK(theme_refuses("glyph.user \"abc\n", "the quote is not closed"));
    CHECK(theme_refuses("glyph.user abcde\n", "a glyph is at most 4 columns wide"));
    CHECK(theme_refuses("glyph.user \"a\tb\"\n", "control character"));
    CHECK(theme_refuses("welcome.row x\n", "welcome.row comes after a welcome.frame"));
    CHECK(theme_refuses("welcome.gesture 100\nwelcome.intro 2\nwelcome.frame\nwelcome.row x\n",
                        "welcome.intro names gesture 2, but there are 1"));
    CHECK(theme_refuses("welcome.gesture 100\n", "gesture 1 has no frames"));

    Buf expanded;
    buf_init(&expanded, 1024);
    TemplateVariable variables[] = {{"a", "1"}, {"b", "two"}};
    CHECK(template_expand("{a}-{b}-{zz}.", variables, 2, &expanded));
    CHECK(text_is(&expanded, "1-two-."));
    buf_free(&expanded);
}

// Exercise optional motion effects independently of the selected theme.
static void test_theme_effects(void)
{
    Theme theme = builtin_theme();
    Buf reason;
    buf_init(&reason, 1024);
    const char effects[] = "spinner.interval 70\nspinner.pulse #fff4d5\n"
                           "welcome.glint #f6e3b8\n"
                           "welcome.art \"    x  \"\nwelcome.art \"  xxx  \"\nwelcome.art xxxxxxx\n"
                           "welcome.art \"  xxx  \"\nwelcome.art \"  x    \"\n"
                           "welcome.blink a\nwelcome.blink b\nwelcome.blink c\nwelcome.blink d\nwelcome.blink e\n";
    CHECK(theme_parse(&theme, effects, strlen(effects), &reason));
    buf_free(&reason);
    CHECK(strcmp(spinner_dots(0), ".  ") == 0);
    CHECK(strcmp(spinner_dots(140), ".. ") == 0);
    CHECK(strcmp(spinner_dots(280), "...") == 0);
    CHECK(strcmp(spinner_dots(420), ".  ") == 0);
    CHECK(strcmp(spinner_dots(-280), ".  ") == 0);
    // The bold crest crosses Thinking from left to right. Only the two
    // neighbours share it in the half-step between letters.
    Style ink = {.fg = theme.spinner};
    for (int i = 0; i < 8; i++) {
        int at = 140 + 70 * i;
        for (int j = 0; j < 8; j++) {
            Style letter = spinner_letter(&theme, at, 8, j, ink);
            CHECK((letter.flags == STYLE_BOLD) == (j == i));
            CHECK((letter.fg == theme.spinner_pulse) == (j == i));
            Style between = spinner_letter(&theme, at + 35, 8, j, ink);
            CHECK((between.flags == STYLE_BOLD) == (j == i || j == i + 1));
        }
    }
    CHECK(spinner_next_ms(&theme, 140) == 175);
    CHECK(spinner_letter(&theme, 140, 8, 1, ink).fg > ink.fg);
    CHECK(spinner_letter(&theme, 140, 8, 4, ink).fg == ink.fg);
    CHECK(theme.glint == 0xf6e3b8);
    Mascot mascot;
    mascot_start(&mascot, &theme, 0, 7);
    CHECK(!mascot_step(&mascot, &theme, 399) && !mascot_glint_row(&mascot));
    const int stem[] = {4, 3, 3, 3, 2};
    const char *art[theme_max_art_rows];
    Rows rows;
    rows_init(&rows, 40);
    for (int i = 0; i < 5; i++) {
        CHECK(mascot_step(&mascot, &theme, 400 + i * 80));
        CHECK(mascot_rows(&mascot, &theme, art, theme_max_art_rows) == 5);
        WelcomeFrame frame = {.glint_row = mascot_glint_row(&mascot)};
        rows_clear(&rows, 40);
        CHECK(transcript_welcome(&theme, art, 5, "", nullptr, 0, frame, &rows));
        for (int y = 0; y < 5; y++) {
            for (int x = 0; x < 7; x++) {
                bool lit = rows_at(&rows, y)[theme.margin + x].style.fg == theme.glint;
                CHECK(lit == (y == i && x == stem[i]));
            }
        }
    }
    rows_free(&rows);
    CHECK(mascot_step(&mascot, &theme, 800) && !mascot_glint_row(&mascot));
    for (int turn = 0; turn < 3; turn++) {
        CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
        CHECK(mascot.blinking || mascot.gesture >= 0);
        while (mascot.blinking || mascot.gesture >= 0) {
            CHECK(!mascot_glint_row(&mascot));
            CHECK(mascot_rows(&mascot, &theme, art, theme_max_art_rows) == 5);
            CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
        }
    }
    CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
    CHECK(mascot_glint_row(&mascot) == 1 && !mascot.blinking && mascot.gesture < 0);
    theme_free(&theme);
}

static void test_motion(void)
{
    Theme theme = builtin_theme();
    char frame[8];
    spinner_frame(&theme, 0, frame, sizeof frame);
    CHECK(strcmp(frame, "\xe2\xa0\x8b") == 0);
    spinner_frame(&theme, 85, frame, sizeof frame);
    CHECK(strcmp(frame, "\xe2\xa0\x99") == 0);
    // Ten frames of 80 ms: 800 ms is the first again.
    spinner_frame(&theme, 805, frame, sizeof frame);
    CHECK(strcmp(frame, "\xe2\xa0\x8b") == 0);
    CHECK(spinner_next_ms(&theme, 85) == 160);
    CHECK(spinner_next_ms(&theme, 990) == 1000);
    CHECK(spinner_shimmer_position(&theme, 0, 5) == -2);
    CHECK(spinner_letter(&theme, 1200, 8, 2, (Style){.fg = theme.spinner}).fg == theme.spinner);

    Buf reason;
    buf_init(&reason, 1024);
    const char words[] = "spinner.word A\nspinner.word B\nspinner.rotate 2\n";
    CHECK(theme_parse(&theme, words, strlen(words), &reason));
    CHECK(strcmp(spinner_word(&theme, 0, 0), "A") == 0);
    CHECK(strcmp(spinner_word(&theme, 2500, 0), "B") == 0);
    CHECK(strcmp(spinner_word(&theme, 2500, 1), "A") == 0);

    // The intro plays its gesture frame by frame, then the picture rests.
    const char moving[] = "welcome.art r\n"
                          "welcome.gesture 100\n"
                          "welcome.frame\n"
                          "welcome.row a\n"
                          "welcome.frame\n"
                          "welcome.row c\n"
                          "welcome.intro 1\n";
    CHECK(theme_parse(&theme, moving, strlen(moving), &reason));
    Mascot mascot;
    mascot_start(&mascot, &theme, 0, 7);
    const char *rows[theme_max_art_rows];
    CHECK(mascot_rows(&mascot, &theme, rows, theme_max_art_rows) == 1 && strcmp(rows[0], "a") == 0);
    CHECK(!mascot_step(&mascot, &theme, 50));
    CHECK(mascot_step(&mascot, &theme, 100));
    CHECK(mascot_rows(&mascot, &theme, rows, theme_max_art_rows) == 1 && strcmp(rows[0], "c") == 0);
    CHECK(mascot_step(&mascot, &theme, 200));
    CHECK(mascot_rows(&mascot, &theme, rows, theme_max_art_rows) == 1 && strcmp(rows[0], "r") == 0);
    CHECK(mascot.next_ms >= 200 + 2500);
    // After the rest, a blink or a gesture.
    CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
    CHECK(mascot.blinking || mascot.gesture == 0);
    buf_free(&reason);
    theme_free(&theme);

    bool in_range = true;
    for (int row = 0; row < 20; row++) {
        for (int column = 0; column < 80; column++) {
            int rank = dissolve_rank(row, column);
            in_range = in_range && rank >= 0 && rank < 1000;
        }
    }
    CHECK(in_range);
}

static void add_item(Chat *chat, const char *json)
{
    CHECK(chat_append_item(chat, json, strlen(json)));
}

static void test_branch_and_steer(void)
{
    Chat parent;
    CHECK(chat_create(&parent, test_directory, "m", "low", "frozen\n", "[ {\"name\":\"old\"} ]", false));
    add_item(&parent, "{\"role\":\"user\",\"content\":\"one\"}");
    const char summary[] = "{\"role\":\"user\",\"content\":\"summary\"}";
    CHECK(chat_append_summary(&parent, summary, strlen(summary)));
    add_item(&parent, "{\"role\":\"user\",\"content\":\"two\"}");
    add_item(&parent, "{\"role\":\"assistant\",\"content\":\"answer\"}");
    char id[32];
    CHECK(chat_branch(&parent, 1, id));
    Chat branch;
    CHECK(chat_open(&branch, id));
    CHECK(branch.count == 2 && branch.context_start == 1);
    CHECK(text_is(&branch.instructions_json, parent.instructions_json.data));
    CHECK(text_is(&branch.tools_json, parent.tools_json.data));
    add_item(&branch, "{\"role\":\"user\",\"content\":\"different\"}");
    CHECK(chat_refresh(&parent) && parent.count == 4);
    chat_close(&branch);
    size_t saved_bytes = parent.file_bytes;
    parent.items.limit_bytes = parent.items.length;
    CHECK(!chat_append_item(&parent, "{}", 2));
    struct stat info;
    CHECK(stat(parent.path, &info) == 0 && (size_t)info.st_size == saved_bytes);

    char path[4200];
    CHECK(chat_side_path(parent.id, ".queue", path, sizeof path));
    const char queue[] = "{\"text\":\"later\"}\n{\"kind\":\"steer\",\"text\":\"first\"}\n"
                         "{\"text\":\"last\"}\n{\"text\":\"second\\nline\",\"kind\":\"steer\"}\npartial";
    CHECK(write_test_file(path, (const unsigned char *)queue, strlen(queue)));
    Buf steering;
    buf_init(&steering, 4096);
    CHECK(runner_take_steering(parent.id, &steering));
    CHECK(text_is(&steering, "first\n\nsecond\nline"));
    CHECK(runner_take_steering(parent.id, &steering) && steering.length == 0);
    CHECK(read_file(path, &steering, 4096));
    CHECK(text_is(&steering, "{\"text\":\"later\"}\n{\"text\":\"last\"}\n"));
    // Preview is read-only. Up recalls just the displayed token, never a
    // /queue item, an earlier steer, or a message the worker already took.
    const char pending[] = "{\"kind\":\"steer\",\"token\":\"a\",\"text\":\"first\"}\n"
                           "{\"kind\":\"prompt\",\"token\":\"b\",\"text\":\"later\"}\n"
                           "{\"kind\":\"steer\",\"token\":\"c\",\"text\":\"second\\nline\"}\n";
    CHECK(write_test_file(path, (const unsigned char *)pending, strlen(pending)));
    Buf latest, draft;
    buf_init(&latest, 32);
    buf_init(&draft, 4);
    CHECK(runner_pending_steering(parent.id, &steering, &latest));
    CHECK(text_is(&steering, "first\n\nsecond\nline") && text_is(&latest, "c"));
    CHECK(!runner_recall_steering(parent.id, latest.data, &draft));
    buf_free(&draft);
    buf_init(&draft, 4096);
    CHECK(!runner_recall_steering(parent.id, "b", &draft));
    buf_clear(&steering);
    CHECK(read_file(path, &steering, 4096) && text_is(&steering, pending));
    CHECK(runner_recall_steering(parent.id, latest.data, &draft) && text_is(&draft, "second\nline"));
    CHECK(!runner_recall_steering(parent.id, latest.data, &draft) && !draft.length);
    CHECK(runner_pending_steering(parent.id, &steering, &latest));
    CHECK(text_is(&steering, "first") && text_is(&latest, "a"));
    CHECK(runner_take_steering(parent.id, &steering) && text_is(&steering, "first"));
    CHECK(!runner_recall_steering(parent.id, latest.data, &draft) && !draft.length);
    CHECK(runner_pending_steering(parent.id, &steering, &latest) && !latest.length && !steering.length);
    CHECK(read_file(path, &steering, 4096));
    CHECK(text_is(&steering, "{\"kind\":\"prompt\",\"token\":\"b\",\"text\":\"later\"}\n"));
    buf_free(&latest);
    buf_free(&draft);
    buf_free(&steering);
    chat_close(&parent);
}

static bool wait_runner(const char *id, bool active, RunnerState *state)
{
    long long deadline = monotonic_ms() + 5000;
    do {
        if (!runner_state(id, state)) {
            return false;
        }
        if (state->working == active && (!active || state->started_ms > 0)) {
            return true;
        }
        usleep(10000);
    } while (monotonic_ms() < deadline);
    return false;
}

// A FIFO holds the worker at image open. No account or network is used.
static void test_runner_lifetime(void)
{
    Chat chat;
    CHECK(chat_create(&chat, test_directory, "m", "", "i", "[]", false));
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    chat_close(&chat);
    CHECK(chat_open(&chat, id) && text_is(&chat.effort, ""));
    char fifo[512];
    snprintf(fifo, sizeof fifo, "%s/hold", test_directory);
    CHECK(mkfifo(fifo, 0600) == 0);
    const char *images[] = {fifo};
    Work work = {WORK_PROMPT, "blocked", "m", "low", images, 1};
    char token[32];
    RunnerState state;
    bool offered = false;
    // Retraction can win either before the claim or while the worker
    // is preparing attachments. Neither leaves a stopped run or settings.
    size_t before = chat.file_bytes;
    CHECK(runner_submit(id, &work, token, sizeof token, &offered) && offered);
    CHECK(runner_retract(id, token));
    CHECK(wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.file_bytes == before && chat.run_count == 0);
    CHECK(runner_submit(id, &work, token, sizeof token, &offered) && offered);
    CHECK(wait_runner(id, true, &state));
    CHECK(!runner_retract(id, "other-token"));
    CHECK(runner_retract(id, token));
    CHECK(!runner_retract(id, token));
    CHECK(wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.file_bytes == before && chat.run_count == 0);
    CHECK(runner_send(id, &work, token, sizeof token));
    CHECK(!runner_retract(id, token));
    CHECK(wait_runner(id, true, &state));
    CHECK(strcmp(state.token, token) == 0);
    CHECK(!runner_stop(id, "other-token"));
    CHECK(runner_state(id, &state) && state.working);
    CHECK(runner_stop(id, token));
    CHECK(wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.run_count == 1 && chat.runs[0].outcome == RUN_STOPPED);

    CHECK(runner_send(id, &work, token, sizeof token));
    CHECK(wait_runner(id, true, &state));
    Work later = {WORK_COMPACT, "", "m", "low", nullptr, 0};
    char queued[32];
    CHECK(runner_send(id, &later, queued, sizeof queued));
    CHECK(state.pid > 1 && kill(state.pid, SIGKILL) == 0);
    CHECK(wait_runner(id, false, &state));
    CHECK(runner_has_queued(id));
    CHECK(!runner_send(id, &later, token, sizeof token));
    CHECK(runner_resume(id));
    CHECK(wait_runner(id, false, &state));
    CHECK(!runner_has_queued(id));
    CHECK(chat_refresh(&chat) && chat.run_count == 3);
    CHECK(chat.run_count >= 2 && chat.runs[1].outcome == RUN_CRASHED);
    CHECK(chat.run_count > 0 && strcmp(chat.runs[chat.run_count - 1].work, queued) == 0);

    // A killed runner leaves the same claim on either side of the rename.
    // Before: the item is still queued. After: record one crash, never replay.
    char lock[4200];
    char queue[4200];
    CHECK(chat_side_path(id, ".lock", lock, sizeof lock));
    CHECK(chat_side_path(id, ".queue", queue, sizeof queue));
    const char compact[] = "{\"token\":\"held\",\"kind\":\"compact\",\"text\":\"\",\"model\":\"m\",\"effort\":\"low\",\"images\":[]}\n";
    CHECK(write_file_atomic(lock, "0 123 held\n", strlen("0 123 held\n"), 0600));
    CHECK(write_file_atomic(queue, compact, strlen(compact), 0600));
    CHECK(runner_resume(id) && wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.run_count == 4);
    CHECK(strcmp(chat.runs[3].work, "held") == 0 && chat.runs[3].outcome != RUN_CRASHED);
    CHECK(write_file_atomic(lock, "0 123 gone\n", strlen("0 123 gone\n"), 0600));
    CHECK(runner_send(id, &later, queued, sizeof queued) && wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.run_count == 6);
    CHECK(strcmp(chat.runs[4].work, "gone") == 0 && chat.runs[4].outcome == RUN_CRASHED);
    CHECK(strcmp(chat.runs[5].work, queued) == 0);
    // A complete but invalid line must not silently consume later work.
    const char damaged[] = "{}\n{\"token\":\"later\"}\n";
    CHECK(write_file_atomic(queue, damaged, strlen(damaged), 0600));
    CHECK(runner_resume(id) && wait_runner(id, false, &state));
    Buf remaining;
    buf_init(&remaining, 4096);
    CHECK(read_file(queue, &remaining, 4096) && text_is(&remaining, damaged));
    buf_free(&remaining);
    CHECK(unlink(queue) == 0);

    // Hold the worker on the image FIFO and simulate a reply in flight.
    CHECK(runner_send(id, &work, token, sizeof token));
    CHECK(wait_runner(id, true, &state));
    char path[4200];
    CHECK(chat_side_path(id, ".events", path, sizeof path));
    for (int i = 0; i < 200 && access(path, F_OK) != 0; i++) {
        usleep(10000);
    }
    CHECK(access(path, F_OK) == 0 && chat_refresh(&chat));
    Events events;
    CHECK(events_init_file(&events, path));
    CHECK(strlen(token) < sizeof events.token);
    memcpy(events.token, token, strlen(token) + 1);
    Event delta = event_make(EVENT_TEXT);
    delta.before_bytes = (long long)chat.file_bytes;
    delta.text = "Héllo ";
    delta.text_length = strlen(delta.text);
    CHECK(events_emit(&events, &delta));
    delta.before_bytes = 0;
    delta.kind = EVENT_REASONING;
    CHECK(events_emit(&events, &delta));
    delta.kind = EVENT_TEXT;
    delta.text = "**world**\n";
    delta.text_length = strlen(delta.text);
    CHECK(events_emit(&events, &delta));
    events_close(&events);
    CHECK(runner_stop(id, token) && wait_runner(id, false, &state));
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    CHECK(chat.run_count == 7 && chat.runs[6].outcome == RUN_STOPPED && chat.runs[6].after_items == 1);
    CHECK(text_is(&chat.items, "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":\"Héllo **world**\\n\"}]}"));
    chat_close(&chat);
    CHECK(chat_delete(id));
}

typedef struct {
    Event events[8];
    Buf texts[8];
    int count;
    Buf scratch;
} Received;

static void receive_line(void *context, const char *line, size_t length)
{
    Received *received = context;
    CHECK(received->count < 8);
    if (received->count == 8) {
        return;
    }
    Event *event = &received->events[received->count];
    CHECK(events_decode(line, length, event, &received->scratch));
    // Keep the text: scratch is reused by the next line.
    Buf *text = &received->texts[received->count];
    buf_clear(text);
    CHECK(buf_append(text, event->text, event->text_length) && buf_append(text, "", 1));
    event->text = text->data;
    event->detail = nullptr;
    received->count++;
}

// Reads until a read finds no replacement; counts the replacements.
static int read_all(EventsTail *tail, Received *received)
{
    int restarts = 0;
    bool restarted = true;
    while (restarted) {
        CHECK(events_tail_read(tail, &restarted, receive_line, received));
        if (restarted) {
            restarts++;
        }
    }
    return restarts;
}

static bool publish_test_prompt(void *context)
{
    return chat_publish_stage(context);
}

static void test_prompt_publication(void)
{
    Chat writer, reader;
    CHECK(chat_create(&writer, test_directory, "m", "low", "i", "[]", false));
    CHECK(chat_open(&reader, writer.id));
    char path[4200];
    CHECK(chat_side_path(writer.id, ".events", path, sizeof path));
    Events events;
    CHECK(events_init_file(&events, path));
    events.publish = publish_test_prompt;
    events.publish_context = &writer;
    int stage = memfd_create("test-prompt", MFD_CLOEXEC);
    CHECK(stage >= 0);
    writer.stage_fd = stage;
    const char prompt[] = "{\"type\":\"message\",\"role\":\"user\",\"content\":\"hello\"}";
    CHECK(chat_append_item(&writer, prompt, strlen(prompt)));
    CHECK(writer.count == 1 && chat_refresh(&reader) && reader.count == 0);
    Event thinking = event_make(EVENT_REASONING);
    CHECK(events_emit(&events, &thinking));
    CHECK(chat_refresh(&reader) && reader.count == 0);
    Event answer = event_make(EVENT_TEXT);
    answer.text = "Hi";
    answer.text_length = 2;
    CHECK(events_emit(&events, &answer));
    CHECK(events_emit(&events, &answer));
    CHECK(chat_refresh(&reader) && reader.count == 1 && reader.file_bytes == writer.file_bytes);
    CHECK(writer.stage_fd == -1 && events.publish == nullptr);
    CHECK(chat_set_context_tokens(&writer, 42));
    CHECK(chat_refresh(&reader) && reader.context_tokens == 42);
    close(stage);
    events_close(&events);
    chat_close(&writer);
    CHECK(chat_delete(reader.id));
    chat_close(&reader);
}

static void test_events(void)
{
    char path[600];
    snprintf(path, sizeof path, "%s/test.events", test_directory);
    Received *received = calloc(1, sizeof *received);
    CHECK(received != nullptr);
    buf_init(&received->scratch, 4096);
    for (int i = 0; i < 8; i++) {
        buf_init(&received->texts[i], 4096);
    }
    EventsTail tail;
    events_tail_init(&tail, path);
    // No file yet: nothing, and no error.
    CHECK(read_all(&tail, received) == 0 && received->count == 0);

    Events events;
    CHECK(events_init_file(&events, path));
    snprintf(events.token, sizeof events.token, "test-work");
    Event sent = event_make(EVENT_TOOL_DONE);
    const char text[] = "bash  echo \"hi\"\nmore";
    sent.text = text;
    sent.text_length = strlen(text);
    sent.detail = "[exit code 0]";
    sent.detail_length = strlen(sent.detail);
    CHECK(events_emit(&events, &sent));
    // The reader finds the file and reads it from the start.
    CHECK(read_all(&tail, received) == 1 && received->count == 1);
    CHECK(received->events[0].kind == EVENT_TOOL_DONE && strcmp(received->events[0].text, text) == 0);
    CHECK(strcmp(received->events[0].token, "test-work") == 0);

    Event end = event_make(EVENT_STREAM_END);
    end.completed = true;
    end.input_tokens = 1234;
    end.cached_tokens = 1024;
    end.output_tokens = 7;
    CHECK(events_emit(&events, &end));
    // A new response: what the old file got before it is still read, then
    // the reader starts again on the new one.
    CHECK(events_begin_response(&events));
    Event compacting = event_make(EVENT_COMPACTING);
    CHECK(events_emit(&events, &compacting));
    CHECK(read_all(&tail, received) == 1 && received->count == 3);
    CHECK(received->events[1].kind == EVENT_STREAM_END && received->events[1].completed &&
          received->events[1].input_tokens == 1234 && received->events[1].cached_tokens == 1024 &&
          received->events[1].output_tokens == 7);
    CHECK(received->events[2].kind == EVENT_COMPACTING);
    Event restart = event_make(EVENT_RESTART);
    CHECK(events_emit(&events, &restart));
    CHECK(read_all(&tail, received) == 0 && received->count == 4);
    CHECK(received->events[3].kind == EVENT_RESTART && !strcmp(received->events[3].token, "test-work"));
    // Nothing new: nothing read.
    CHECK(read_all(&tail, received) == 0 && received->count == 4);
    events_close(&events);
    // The file going away is a restart too.
    CHECK(unlink(path) == 0);
    CHECK(read_all(&tail, received) == 1 && received->count == 4);
    events_tail_free(&tail);

    fprintf(stderr, "(an expected message about an unknown event follows)\n");
    const char unknown[] = "{\"kind\":\"dance\",\"text\":\"\",\"detail\":\"\",\"completed\":false,"
                           "\"input\":0,\"cached\":0,\"output\":0}";
    Event event;
    CHECK(!events_decode(unknown, strlen(unknown), &event, &received->scratch));
    buf_free(&received->scratch);
    for (int i = 0; i < 8; i++) {
        buf_free(&received->texts[i]);
    }
    free(received);
}

// The summary of chat id, as the board would read it.
static bool find_summary(const char *id, ChatSummary *out)
{
    ChatSummary *list = calloc(64, sizeof *list);
    CHECK(list != nullptr);
    size_t count = 0;
    bool found = false;
    if (list != nullptr && chat_list(list, 64, &count)) {
        for (size_t i = 0; i < count; i++) {
            if (strcmp(list[i].id, id) == 0) {
                *out = list[i];
                found = true;
            }
        }
    }
    free(list);
    return found;
}

// Moves a chat's creation back an hour, as if it were made long ago.
static void age_chat(const Chat *chat)
{
    FILE *file = fopen(chat->path, "r+");
    CHECK(file != nullptr);
    if (file == nullptr) {
        return;
    }
    char header[4096];
    CHECK(fgets(header, sizeof header, file) != nullptr);
    char now[64];
    char then[64];
    snprintf(now, sizeof now, "\"created\":%lld,", chat->created_s);
    snprintf(then, sizeof then, "\"created\":%lld,", chat->created_s - 3600);
    // The same number of digits, so the header keeps its length.
    CHECK(strlen(now) == strlen(then));
    char *at = strstr(header, now);
    CHECK(at != nullptr);
    if (at != nullptr) {
        CHECK(fseek(file, at - header, SEEK_SET) == 0);
        CHECK(fwrite(then, 1, strlen(then), file) == strlen(then));
    }
    fclose(file);
}

static void test_chat_states(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work", "m", "low", "i", "[]", false));
    ChatSummary summary;
    ChatState state = CHAT_WORKING;
    // Never run: idle, seen or not.
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_IDLE);
    CHECK(strcmp(chat_state_name(state), "") == 0);
    CHECK(chat_record_run(chat.id, "t1", 1, 2, RUN_DONE, "", 0));
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_NEW);
    CHECK(chat_mark_seen(chat.id, summary.file_bytes));
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_IDLE);
    // Right after the mark, in the same clock tick: still noticed.
    CHECK(chat_record_run(chat.id, "t2", 3, 4, RUN_FAILED, "no", 2));
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_FAILED);
    CHECK(strcmp(chat_state_name(state), "failed") == 0);
    // Nothing runs it, and nothing is queued.
    RunnerState runner;
    CHECK(runner_state(chat.id, &runner) && !runner.working);
    CHECK(!runner_has_queued(chat.id));
    chat_close(&chat);

    // The sweep deletes only temporary chats that are old and unclaimed.
    Chat left;
    Chat held;
    Chat young;
    CHECK(chat_create(&left, "/work", "m", "low", "i", "[]", true));
    CHECK(chat_create(&held, "/work", "m", "low", "i", "[]", true));
    CHECK(chat_create(&young, "/work", "m", "low", "i", "[]", true));
    age_chat(&left);
    age_chat(&held);
    age_chat(&chat);
    int claim = chat_claim_temporary(held.id);
    CHECK(claim >= 0);
    // A second claim fails while the first holds.
    fprintf(stderr, "(an expected message about a claimed chat may follow)\n");
    int second = chat_claim_temporary(held.id);
    CHECK(second < 0);
    if (second >= 0) {
        close(second);
    }
    chat_sweep_temporary();
    CHECK(access(left.path, F_OK) != 0);
    CHECK(access(held.path, F_OK) == 0);
    CHECK(access(young.path, F_OK) == 0);
    CHECK(access(chat.path, F_OK) == 0);
    close(claim);
    CHECK(chat_delete(held.id) && chat_delete(young.id));
    chat_close(&left);
    chat_close(&held);
    chat_close(&young);
}

static void test_runs_and_list(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work/place", "m", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                    "\"text\":\"\\n  fix the tests\\nplease\"}]}");
    CHECK(chat_record_run(chat.id, "t1", 1000, 13000, RUN_DONE, "", 0));
    const char errors[] = "the server answered 500\nretry later";
    CHECK(chat_record_run(chat.id, "t2", 14000, 15000, RUN_FAILED, errors, strlen(errors)));
    CHECK(chat_refresh(&chat));
    CHECK(chat.run_count == 2);
    CHECK(chat.runs[0].after_items == 1 && chat.runs[0].outcome == RUN_DONE && strcmp(chat.runs[0].work, "t1") == 0);
    CHECK(chat.runs[0].ended_ms - chat.runs[0].started_ms == 12000);
    const RunRecord *failed = &chat.runs[1];
    CHECK(failed->outcome == RUN_FAILED && failed->errors_length == strlen(errors));
    CHECK(memcmp(chat.run_errors.data + failed->errors_offset, errors, strlen(errors)) == 0);
    // Long errors keep their end.
    char *long_errors = malloc(2 * max_run_errors_bytes);
    CHECK(long_errors != nullptr);
    memset(long_errors, 'x', 2 * max_run_errors_bytes);
    long_errors[2 * max_run_errors_bytes - 1] = 'z';
    CHECK(chat_record_run(chat.id, "t3", 1, 2, RUN_CRASHED, long_errors, 2 * max_run_errors_bytes));
    free(long_errors);
    CHECK(chat_refresh(&chat) && chat.run_count == 3 && chat.runs[2].errors_length == max_run_errors_bytes);
    CHECK(chat.run_errors.data[chat.runs[2].errors_offset + max_run_errors_bytes - 1] == 'z');

    // A temporary chat says so.
    Chat temporary;
    CHECK(chat_create(&temporary, "/tmp", "m", "low", "i", "[]", true));
    CHECK(temporary.temporary);
    char temporary_id[32];
    snprintf(temporary_id, sizeof temporary_id, "%s", temporary.id);
    chat_close(&temporary);
    CHECK(chat_open(&temporary, temporary_id) && temporary.temporary);
    chat_close(&temporary);

    // The list: the first line of the first message, where, and the last
    // run's outcome, newest first; temporary chats marked.
    ChatSummary *list = calloc(64, sizeof *list);
    CHECK(list != nullptr);
    size_t count = 0;
    CHECK(chat_list(list, 64, &count));
    const ChatSummary *found = nullptr;
    const ChatSummary *found_temporary = nullptr;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(list[i].id, chat.id) == 0) {
            found = &list[i];
        }
        if (strcmp(list[i].id, temporary_id) == 0) {
            found_temporary = &list[i];
        }
    }
    CHECK(found != nullptr && found_temporary != nullptr);
    if (found != nullptr) {
        CHECK(strcmp(found->title, "fix the tests") == 0 && strcmp(found->cwd, "/work/place") == 0);
        CHECK(found->has_run && found->last_outcome == RUN_CRASHED && !found->temporary);
    }
    if (found_temporary != nullptr) {
        CHECK(found_temporary->temporary && !found_temporary->has_run && found_temporary->title[0] == '\0');
    }
    for (size_t i = 1; i < count; i++) {
        CHECK(list[i - 1].modified_ns >= list[i].modified_ns);
    }
    // A star beats the board cutoff without changing the chat's age or size.
    ChatSummary prior = {0};
    CHECK(find_summary(chat.id, &prior));
    CHECK(chat_set_title(chat.id, "Plan φ"));
    CHECK(!chat_set_title(chat.id, "bad\nname"));
    CHECK(chat_set_starred(chat.id, true));
    CHECK(chat_board_list(list, 1, &count) && count == 1);
    CHECK(list[0].starred && strcmp(list[0].id, chat.id) == 0);
    CHECK(list[0].modified_ns == prior.modified_ns && list[0].file_bytes == prior.file_bytes);
    CHECK(strcmp(list[0].title, "Plan φ") == 0);
    CHECK(chat_set_title(chat.id, ""));
    CHECK(find_summary(chat.id, list) && strcmp(list[0].title, prior.title) == 0);
    CHECK(chat_set_starred(chat.id, false));
    CHECK(chat_board_list(list, 64, &count));
    for (size_t i = 0; i < count; i++) {
        CHECK(!list[i].starred && !list[i].temporary);
    }
    free(list);

    // Deleting removes the chat and what is beside it.
    char seen[4200];
    CHECK(chat_side_path(temporary_id, ".seen", seen, sizeof seen));
    FILE *file = fopen(seen, "w");
    CHECK(file != nullptr);
    fclose(file);
    CHECK(chat_delete(temporary_id));
    CHECK(access(seen, F_OK) != 0);
    fprintf(stderr, "(an expected message about opening a deleted chat follows)\n");
    CHECK(!chat_open(&temporary, temporary_id));
    char bad[64];
    fprintf(stderr, "(an expected message about a bad chat id follows)\n");
    CHECK(!chat_side_path("../x", ".lock", bad, sizeof bad));
    chat_close(&chat);
    char star[4200];
    CHECK(chat_side_path(prior.id, ".star", star, sizeof star));
    CHECK(chat_set_starred(prior.id, true));
    char title_path[4200];
    CHECK(chat_side_path(prior.id, ".title", title_path, sizeof title_path));
    CHECK(chat_set_title(prior.id, "test"));
    CHECK(chat_delete(prior.id) && access(star, F_OK) != 0);
    CHECK(access(title_path, F_OK) != 0);
}

static void test_history_index(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work", "m", "low", "i", "[]", false));
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    char path[4200];
    CHECK(chat_side_path(id, ".index", path, sizeof path));
    Buf large;
    buf_init(&large, 200000);
    CHECK(buf_appendf(&large, "{\"long\":\"%0150000d\"}", 7));
    CHECK(chat_append_item(&chat, large.data, large.length));
    CHECK(chat_set_settings(&chat, "other", "high"));
    CHECK(chat_record_run(id, "before", 10, 11, RUN_FAILED, "oops", 4));
    CHECK(chat_refresh(&chat));
    CHECK(chat_append_summary(&chat, "{}", 2));
    add_item(&chat, "{\"live\":1}");
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    chat_close(&chat);
    struct stat first;
    CHECK(stat(path, &first) == 0 && first.st_size > 0 && first.st_size < 512);
    CHECK(chat_open(&chat, id));
    CHECK(chat.count == 3 && chat.context_start == 1 && chat.history_count == 1);
    CHECK(chat.history[0].data == nullptr && text_is(&chat.items, "{}{\"live\":1}"));
    CHECK(text_is(&chat.model, "other") && text_is(&chat.effort, "high"));
    CHECK(chat.run_count == 1 && chat.runs[0].after_items == 1 && text_is(&chat.run_errors, "oops"));
    size_t n;
    const char *raw = chat_item(&chat, 0, &n);
    CHECK(raw != nullptr && n == large.length && memcmp(raw, large.data, n) == 0);
    add_item(&chat, "{\"live\":2}");
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    struct stat grown;
    CHECK(chat.count == 4 && stat(path, &grown) == 0 && grown.st_ino == first.st_ino);
    CHECK(chat_append_summary(&chat, "{}", 2));
    CHECK(chat_set_context_tokens(&chat, 42));
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    CHECK(chat.context_start == 4 && chat.history_count == 2 && chat.context_tokens == 42);
    CHECK(stat(path, &grown) == 0 && grown.st_size > first.st_size);
    chat_close(&chat);
    // A flipped checksum, a short index and a missing index all rebuild.
    int fd = open(path, O_RDWR);
    unsigned char byte;
    CHECK(fd >= 0 && pread(fd, &byte, 1, grown.st_size - 1) == 1);
    byte ^= 1;
    CHECK(pwrite(fd, &byte, 1, grown.st_size - 1) == 1);
    close(fd);
    for (int i = 0; i < 3; i++) {
        if (i == 1) {
            CHECK(truncate(path, 3) == 0);
        } else if (i == 2) {
            CHECK(unlink(path) == 0);
        }
        CHECK(chat_open(&chat, id));
        CHECK(chat.count == 5 && chat.context_start == 4 && chat.context_tokens == 42);
        CHECK(stat(path, &first) == 0 && first.st_size == grown.st_size);
        if (i == 0) {
            CHECK(first.st_ino != grown.st_ino);
        }
        chat_close(&chat);
    }
    CHECK(chat_delete(id) && access(path, F_OK) != 0);
    buf_free(&large);
}

static void test_chat_refresh(void)
{
    Chat writer;
    CHECK(chat_create(&writer, "/work", "m", "low", "i", "[]", false));
    Chat reader;
    CHECK(chat_open(&reader, writer.id));
    CHECK(reader.count == 0);
    const char first[] = "{\"n\":1}";
    CHECK(chat_append_item(&writer, first, strlen(first)));
    CHECK(chat_set_settings(&writer, "m2", "high"));
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 1 && strcmp(reader.model.data, "m2") == 0 && strcmp(reader.effort.data, "high") == 0);
    // Half a line is left until it is finished.
    int fd = open(writer.path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    const char half[] = "{\"item\":{\"n\":";
    CHECK(write(fd, half, strlen(half)) == (ssize_t)strlen(half));
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 1);
    const char rest[] = "2}}\n";
    CHECK(write(fd, rest, strlen(rest)) == (ssize_t)strlen(rest));
    close(fd);
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 2);
    size_t length = 0;
    const char *item = chat_item(&reader, 1, &length);
    CHECK(length == strlen("{\"n\":2}") && memcmp(item, "{\"n\":2}", length) == 0);

    // Usage and compaction lines: the context restarts at the summary, and
    // its size is unknown until the next response.
    CHECK(reader.context_start == 0 && reader.context_tokens == 0);
    CHECK(chat_set_context_tokens(&writer, 250000));
    CHECK(chat_refresh(&reader));
    CHECK(reader.context_tokens == 250000 && writer.context_tokens == 250000);
    const char summary[] = "{\"type\":\"message\",\"role\":\"user\",\"content\":\"s\"}";
    CHECK(chat_append_summary(&writer, summary, strlen(summary)));
    add_item(&writer, "{\"n\":4}");
    // The writer never saw the line written straight to the file above.
    CHECK(writer.context_start == 1 && writer.context_tokens == 0 && writer.spans[1].summary);
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 4 && reader.context_start == 2 && reader.context_tokens == 0);
    CHECK(reader.spans[2].summary && !reader.spans[3].summary && !reader.spans[1].summary);
    // Opened afresh, the chat says the same.
    Chat again;
    CHECK(chat_open(&again, writer.id));
    CHECK(again.count == 4 && again.context_start == 2 && again.spans[2].summary);
    CHECK(again.history_count == 1 && again.history[0].data == nullptr);
    CHECK(again.items.length == strlen(summary) + strlen(first));
    for (int i = 0; i < 4; i++) {
        CHECK(chat_append_summary(&again, summary, strlen(summary)));
    }
    CHECK(again.history_count == 5 && again.items.length == strlen(summary));
    for (size_t i = again.count; i > 0; i--) {
        item = chat_item(&again, i - 1, &length);
        CHECK(item != nullptr && length > 0);
        unsigned focus = again.spans[i - 1].chunk;
        for (unsigned j = focus + 2; j < again.history_count; j++) {
            CHECK(again.history[j].data == nullptr);
        }
    }
    CHECK(length == strlen(first) && memcmp(item, first, length) == 0);
    CHECK(again.history[0].data != nullptr && again.history[1].data != nullptr);
    chat_trim_history(&again, again.history_count);
    CHECK(again.history[0].data == nullptr);
    item = chat_item(&again, 0, &length);
    CHECK(length == strlen(first) && memcmp(item, first, length) == 0);
    chat_close(&again);
    // A damaged usage line is refused, naming the file.
    fd = open(writer.path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    const char bad[] = "{\"usage\":{\"context_tokens\":\"lots\"}}\n";
    CHECK(write(fd, bad, strlen(bad)) == (ssize_t)strlen(bad));
    close(fd);
    fprintf(stderr, "(an expected message about a damaged usage line follows)\n");
    CHECK(!chat_refresh(&reader));
    chat_close(&reader);
    chat_close(&writer);
}

// The text of a laid-out row, trailing spaces dropped.
static void row_text(const Rows *rows, int index, char *out, size_t size)
{
    const Cell *cells = rows_at(rows, index);
    size_t length = 0;
    for (int column = 0; column < rows->width; column++) {
        if (cells[column].width == 0) {
            continue;
        }
        char bytes[4];
        size_t used = utf8_encode(cells[column].codepoint, bytes);
        if (length + used + 1 > size) {
            break;
        }
        memcpy(out + length, bytes, used);
        length += used;
    }
    while (length > 0 && out[length - 1] == ' ') {
        length--;
    }
    out[length] = '\0';
}

static bool row_is(const Rows *rows, int index, const char *expected)
{
    char text[512];
    row_text(rows, index, text, sizeof text);
    if (strcmp(text, expected) != 0) {
        fprintf(stderr, "  row %d is \"%s\"; expected \"%s\"\n", index, text, expected);
        return false;
    }
    return true;
}



// The look the layout tests below are written against, whatever the
// built-in theme becomes.
static const char layout_theme[] = "layout.margin 1\n"
                                   "glyph.reply \"\"\n"
                                   "glyph.output \"\"\n"
                                   "thinking on\n"
                                   "tool.title \"{name}  {detail}\"\n"
                                   "glyph.user \xe2\x9d\xaf\n"
                                   "glyph.tool \xe2\x80\xba\n"
                                   "glyph.done \xe2\x9c\xbb\n"
                                   "panel.edges off\n"
                                   "panel.rail off\n"
                                   "done.align left\n"
                                   "welcome.art \"\xe2\x94\x8f\xe2\x94\x81\xe2\x95\x8b\xe2\x94\x81\xe2\x94\x93\"\n";

static void test_job_blocks(void)
{
    Theme theme = builtin_theme();
    ToolActivity activity = {0};
    Block block;
    Buf scratch;
    buf_init(&scratch, 1 << 20);
    Chat chat;
    CHECK(chat_create(&chat, test_directory, "m", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_start\",\"call_id\":\"a\","
                    "\"arguments\":\"{\\\"command\\\":\\\"make check\\\",\\\"description\\\":\\\"Run tests\\\"}\"}");
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_JOB && block.status == STATUS_RUNNING && contains(&scratch, "Run tests"));
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"a\",\"output\":\"Started job 7. Its output so far:\\nfirst\\n[job 7: running]\"}");
    add_item(&chat, "{\"role\":\"assistant\",\"content\":\"still here\"}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_output\",\"call_id\":\"b\",\"arguments\":\"{\\\"job\\\":7}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"b\",\"output\":\"last\\n[job 7: exited with code 3]\"}");
    CHECK(!transcript_block(&chat, 4, &theme, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, 3, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 2, &theme, &block, &scratch, &activity) && block.kind == BLOCK_ANSWER);
    CHECK(!transcript_block(&chat, 1, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.status == STATUS_FAILED && text_is(&scratch, "Run tests  #7\nexit 3\nlast"));
    ToolGroup group = activity.visible;
    CHECK(group.first == 0 && group.end == 1);
    activity.expanded = &group;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity) && contains(&scratch, "$ make check"));
    for (int width = 1; width <= 60; width++) {
        Rows rows;
        rows_init(&rows, width);
        CHECK(transcript_layout(&block, &theme, &rows));
        rows_free(&rows);
    }
    theme.tool_compact = false;
    CHECK(transcript_block(&chat, 3, &theme, &block, &scratch, &activity) && block.kind == BLOCK_CALL);
    CHECK(transcript_block(&chat, 4, &theme, &block, &scratch, &activity) && contains(&scratch, "[job 7:"));
    theme.tool_compact = true;
    activity = (ToolActivity){0};
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_output\",\"call_id\":\"c\",\"arguments\":\"{\\\"job\\\":7}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"c\",\"output\":\"error: no such job\"}");
    CHECK(transcript_block(&chat, 5, &theme, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    CHECK(transcript_block(&chat, 6, &theme, &block, &scratch, &activity) && contains(&scratch, "no such job"));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_output\",\"call_id\":\"d\",\"arguments\":\"{\\\"job\\\":0}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"d\",\"output\":\"[job 7: exited with code 3]  make check\\n\"}");
    CHECK(transcript_block(&chat, 7, &theme, &block, &scratch, &activity) && block.kind == BLOCK_CALL);
    CHECK(transcript_block(&chat, 8, &theme, &block, &scratch, &activity) && contains(&scratch, "make check"));
    // A new job in a branch can reuse a number from the saved transcript.
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_start\",\"call_id\":\"e\",\"arguments\":\"{\\\"command\\\":\\\"echo new\\\"}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"e\",\"output\":\"Started job 7. Its output so far:\\nnew\\n[job 7: exited with code 0]\"}");
    CHECK(transcript_block(&chat, 9, &theme, &block, &scratch, &activity) && block.status == STATUS_OK);
    CHECK(text_is(&scratch, "Background job #7\n\nnew"));
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    CHECK(contains(&scratch, "last") && !contains(&scratch, "new"));
    chat_close(&chat);
    buf_free(&scratch);
    theme_free(&theme);
}

static void test_transcript(void)
{
    ToolActivity activity = {0};
    Theme theme = builtin_theme();
    Buf layout_reason;
    buf_init(&layout_reason, 1024);
    CHECK(theme_parse(&theme, layout_theme, strlen(layout_theme), &layout_reason));
    buf_free(&layout_reason);
    Buf scratch;
    buf_init(&scratch, 1 << 20);
    Chat chat;
    CHECK(chat_create(&chat, "/work", "m", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                    "\"text\":\"look at this\"},{\"type\":\"input_image\",\"image_url\":\"phi-image:x.png\"}]}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"make\\\\nmake "
                    "check\\\"}\",\"call_id\":\"c1\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"c1\",\"output\":\"cc x.c\\n[exit code 0]\\n\"}");
    add_item(&chat, "{\"type\":\"reasoning\",\"summary\":[],\"encrypted_content\":\"x\"}");
    add_item(&chat, "{\"type\":\"reasoning\",\"summary\":[{\"type\":\"summary_text\",\"text\":\"hmm\"}]}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"false\\\"}\","
                    "\"call_id\":\"c2\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"c2\",\"output\":\"[exit code 1]\\n\"}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"web_search\",\"arguments\":\"{\\\"query\\\":\\\"phi\\\"}\","
                    "\"call_id\":\"c3\"}");
    Block block;
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_USER && block.image_count == 1 && strcmp(block.text, "look at this") == 0);
    // A call shows the theme's title, with the first line of a command.
    theme.tool_compact = false;
    CHECK(transcript_block(&chat, 1, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_CALL && strcmp(block.text, "bash  make \xe2\x80\xa6") == 0);
    // A call knows how it went from its result; one still running does not.
    CHECK(block.status == STATUS_OK);
    CHECK(transcript_block(&chat, 5, &theme, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    // A tool Phi does not have shows its first string argument.
    CHECK(transcript_block(&chat, 7, &theme, &block, &scratch, &activity) && block.status == STATUS_NONE);
    CHECK(strcmp(block.text, "web_search  phi") == 0);
    CHECK(transcript_block(&chat, 2, &theme, &block, &scratch, &activity));
    // The mark says it worked, so the output's last real line shows.
    CHECK(block.kind == BLOCK_RESULT && strcmp(block.text, "cc x.c") == 0);
    CHECK(!transcript_block(&chat, 3, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 4, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_REASONING && strcmp(block.text, "hmm") == 0);
    // A compaction summary shows without the words that introduce it.
    Buf summary;
    buf_init(&summary, 4096);
    char summary_text[512];
    snprintf(summary_text, sizeof summary_text, "%s## Goal\nship it", summary_heading);
    CHECK(buf_append_str(&summary, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                                   "\"text\":") &&
          json_append_string(&summary, summary_text, strlen(summary_text)) && buf_append_str(&summary, "}]}"));
    CHECK(chat_append_summary(&chat, summary.data, summary.length));
    buf_free(&summary);
    CHECK(transcript_block(&chat, 8, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_SUMMARY && strcmp(block.text, "## Goal\nship it") == 0);
    Rows summary_rows;
    rows_init(&summary_rows, 80);
    CHECK(transcript_layout(&block, &theme, &summary_rows));
    CHECK(summary_rows.count == 4);
    CHECK(row_is(&summary_rows, 0, " \xc2\xb7 Compacted: the model now sees this summary instead of the chat above."));
    CHECK(row_is(&summary_rows, 1, ""));
    CHECK(row_is(&summary_rows, 2, "   Goal"));
    CHECK(row_is(&summary_rows, 3, "   ship it"));
    rows_free(&summary_rows);

    CHECK(transcript_gap(&theme, BLOCK_CALL, BLOCK_RESULT) == 0);
    CHECK(transcript_gap(&theme, BLOCK_RESULT, BLOCK_CALL) == 0);
    CHECK(transcript_gap(&theme, BLOCK_RESULT, BLOCK_ANSWER) == 1);
    CHECK(transcript_gap(&theme, BLOCK_ANSWER, BLOCK_DONE) == theme.gap);

    // The theme decides titles, which outputs show, how much, and thinking.
    Buf reason;
    buf_init(&reason, 1024);
    const char quiet[] = "tool.compact off\ntool.title.bash \"$ {detail}\"\n"
                         "tool.hide_output bash\n"
                         "thinking off\n";
    Theme other = builtin_theme();
    CHECK(other.tool_compact);
    CHECK(!transcript_block(&chat, 2, &other, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, 1, &other, &block, &scratch, &activity));
    CHECK(activity.commands == 1);
    ToolGroup opened = activity.group;
    CHECK(opened.first == 1 && opened.end == 2);
    CHECK(transcript_block(&chat, 6, &other, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 5, &other, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    activity.reads = 2;
    activity.writes = 1;
    char line[160];
    transcript_activity(&activity, line, sizeof line);
    CHECK(strcmp(line, "Read 2 files, wrote 1 file, ran 1 shell command") == 0);
    activity.expanded = &opened;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, 2, &other, &block, &scratch, &activity) && strcmp(block.text, "cc x.c") == 0);
    CHECK(activity.visible.end == opened.end);
    CHECK(transcript_block(&chat, 1, &other, &block, &scratch, &activity) && block.kind == BLOCK_CALL);
    CHECK(activity.visible.end == opened.end);
    size_t later = chat.count;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"bash\",\"arguments\":\"{}\",\"call_id\":\"later\"}");
    ToolActivity live = {.live = true};
    CHECK(!transcript_block(&chat, later, &other, &block, &scratch, &live));
    CHECK(live.group.first == later && live.group.end == later + 1);
    live.reads = 1;
    transcript_activity(&live, line, sizeof line);
    CHECK(strstr(line, "Read 1 file · running ") == line);
    Block compact = {BLOCK_TOOL_SUMMARY, line, strlen(line), 0, STATUS_NONE};
    rows_init(&summary_rows, 18);
    CHECK(transcript_layout(&compact, &other, &summary_rows) && summary_rows.count == 1);
    rows_free(&summary_rows);
    CHECK(!live.pending[0]);
    Block whitespace = {BLOCK_ANSWER, " \n\n\t", 4, 0, STATUS_NONE};
    rows_init(&summary_rows, 40);
    CHECK(transcript_layout(&whitespace, &other, &summary_rows) && !summary_rows.count);
    whitespace.kind = BLOCK_REASONING;
    CHECK(transcript_layout(&whitespace, &other, &summary_rows) && !summary_rows.count);
    rows_free(&summary_rows);
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"later\",\"output\":\"[exit code 0]\"}");
    CHECK(!transcript_block(&chat, later + 1, &other, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, later, &other, &block, &scratch, &activity));
    CHECK(activity.commands == 1 && activity.group.first == later);
    transcript_activity(&activity, line, sizeof line);
    activity.expanded_count = 0;
    transcript_activity(&activity, line, sizeof line);
    CHECK(line[0] == '\0');
    CHECK(theme_parse(&other, quiet, strlen(quiet), &reason));
    CHECK(transcript_block(&chat, 4, &other, &block, &scratch, &activity) == false);
    CHECK(transcript_block(&chat, 1, &other, &block, &scratch, &activity));
    CHECK(strcmp(block.text, "$ make \xe2\x80\xa6") == 0);
    CHECK(!transcript_block(&chat, 2, &other, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, 4, &other, &block, &scratch, &activity));
    theme_free(&other);
    other = builtin_theme();
    const char more[] = "tool.compact off\ntool.output_rows 2\n";
    CHECK(theme_parse(&other, more, strlen(more), &reason));
    CHECK(transcript_block(&chat, 2, &other, &block, &scratch, &activity));
    CHECK(strcmp(block.text, "cc x.c") == 0);
    // A failure keeps its exit code.
    CHECK(transcript_block(&chat, 6, &other, &block, &scratch, &activity) && strcmp(block.text, "[exit code 1]") == 0);
    other.tool_compact = true;
    size_t patch_index = chat.count;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"apply_patch\",\"call_id\":\"p\",\"arguments\":\"{}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"p\",\"output\":\"error: no match\\nNothing was changed.\"}");
    CHECK(transcript_block(&chat, patch_index, &other, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    CHECK(transcript_block(&chat, patch_index + 1, &other, &block, &scratch, &activity));
    CHECK(strcmp(block.text, "error: no match") == 0);
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"\\\"}\"}");
    CHECK(transcript_block(&chat, chat.count - 1, &other, &block, &scratch, &activity));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"\",\"arguments\":\"{}\"}");
    CHECK(transcript_block(&chat, chat.count - 1, &other, &block, &scratch, &activity));
    size_t patches = chat.count;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"apply_patch\",\"call_id\":\"a\",\"arguments\":\"{}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"a\",\"output\":\"M a.c\"}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"apply_patch\",\"call_id\":\"b\",\"arguments\":\"{}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"b\",\"output\":\"M b.c\"}");
    for (size_t i = chat.count; i > patches; i--) {
        CHECK(!transcript_block(&chat, i - 1, &other, &block, &scratch, &activity));
    }
    opened = activity.group;
    transcript_activity(&activity, line, sizeof line);
    CHECK(strcmp(line, "Applied 2 patches") == 0);
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, patches + 1, &other, &block, &scratch, &activity));
    CHECK(strcmp(block.text, "M a.c") == 0);
    activity.expanded_count = 0;
    theme_free(&other);
    buf_free(&reason);
    chat_close(&chat);

    // Capture a real edit; reopen after the file changes again. The
    // preview survives, but isn't a byte of the model's tool result.
    Buf preview;
    Buf output;
    Buf attach;
    buf_init(&preview, max_diff_bytes);
    buf_init(&output, 4096);
    buf_init(&attach, 4096);
    CHECK(run_tool("write", "{\"path\":\"preview\",\"content\":\"one\\ntwo\\nfoo = 1;\\nfour\\n\"}", &output));
    const char edit[] = "{\"path\":\"preview\",\"old_text\":\"1\",\"new_text\":\"42\"}";
    CHECK(tool_run("edit", edit, strlen(edit), test_directory, "test", "[]", &output, &attach, &preview));
    CHECK(text_is(&preview, "+1 -1\n 1 one\n 2 two\n-3 foo = 1;\n+3 foo = 42;\n 4 four\n"));
    CHECK(chat_create(&chat, test_directory, "test", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"edit\",\"arguments\":\"{\\\"path\\\":\\\"preview\\\"}\",\"call_id\":\"e\"}");
    const char result_json[] = "{\"type\":\"function_call_output\",\"call_id\":\"e\",\"output\":\"done\"}";
    CHECK(chat_append_result(&chat, result_json, strlen(result_json), &preview));
    CHECK(chat_append_summary(&chat, "{}", 2));
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    chat_close(&chat);
    CHECK(run_tool("write", "{\"path\":\"preview\",\"content\":\"different\"}", &output));
    CHECK(chat_open(&chat, id));
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    size_t bytes = 0;
    const char *raw = chat_item(&chat, 1, &bytes);
    CHECK(bytes == strlen(result_json) && memcmp(raw, result_json, bytes) == 0);
    CHECK(!transcript_block(&chat, 1, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_EDIT);
    Rows diff_rows;
    rows_init(&diff_rows, 56);
    CHECK(transcript_layout(&block, &theme, &diff_rows));
    CHECK(diff_rows.count == 6);
    CHECK(row_is(&diff_rows, 0, " edit  preview  +1 -1"));
    CHECK(row_is(&diff_rows, 3, "    3 - foo = 1;"));
    CHECK(row_is(&diff_rows, 4, "    3 + foo = 42;"));
    CHECK(rows_at(&diff_rows, 3)[14].style.fg == theme.error);
    CHECK(rows_at(&diff_rows, 4)[14].style.fg == theme.success);
    CHECK(rows_at(&diff_rows, 4)[14].style.flags == STYLE_BOLD);
    CHECK(rows_at(&diff_rows, 4)[16].style.flags == 0);
    rows_free(&diff_rows);
    chat_close(&chat);
    buf_free(&preview);
    buf_free(&output);
    buf_free(&attach);

    // Words wrap at spaces inside the margins.
    Rows rows;
    rows_init(&rows, 17);
    const char prose[] = "one two three four five";
    Block answer = {BLOCK_ANSWER, prose, strlen(prose), 0, STATUS_NONE};
    CHECK(transcript_layout(&answer, &theme, &rows));
    CHECK(rows.count == 2);
    CHECK(row_is(&rows, 0, " one two three"));
    CHECK(row_is(&rows, 1, " four five"));

    // Markdown: a heading loses its hashes, a list item hangs, `code` and
    // **bold** lose their marks, code blocks keep their text.
    rows_clear(&rows, 24);
    const char markdown[] = "## Title\n\n- a list item that wraps\n\nuse `x` **now**\n```\nint x;\n```\n";
    Block styled = {BLOCK_ANSWER, markdown, strlen(markdown), 0, STATUS_NONE};
    CHECK(transcript_layout(&styled, &theme, &rows));
    CHECK(rows.count == 7);
    CHECK(row_is(&rows, 0, " Title"));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.accent && (rows_at(&rows, 0)[1].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 1, ""));
    CHECK(row_is(&rows, 2, " \xe2\x80\xa2 a list item that"));
    CHECK(row_is(&rows, 3, "   wraps"));
    CHECK(row_is(&rows, 5, " use x now"));
    CHECK(rows_at(&rows, 5)[5].style.fg == theme.code);
    CHECK((rows_at(&rows, 5)[7].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 6, " int x;"));
    CHECK(rows_at(&rows, 6)[1].style.fg == theme.code);

    rows_clear(&rows, 28);
    const char snippet[] = "```python\nprint(42) # hi\n```";
    Block code = {BLOCK_ANSWER, snippet, strlen(snippet), 0, STATUS_NONE};
    CHECK(transcript_layout(&code, &theme, &rows));
    CHECK(row_is(&rows, 0, " print(42) # hi      python"));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.accent);
    CHECK(rows_at(&rows, 0)[7].style.fg == theme.code);
    CHECK(rows_at(&rows, 0)[11].style.fg == theme.muted);

    // Tables: boxed, columns as wide as their cells, the header bold and
    // the delimiter row's alignment kept; markup inside cells styled.
    rows_clear(&rows, 40);
    const char table[] = "Before\n| Name | n |\n|:--|--:|\n| `a` | 1 |\n| **bee** | 22 |\nAfter";
    Block boxed = {BLOCK_ANSWER, table, strlen(table), 0, STATUS_NONE};
    CHECK(transcript_layout(&boxed, &theme, &rows));
    CHECK(rows.count == 8);
    CHECK(row_is(&rows, 0, " Before"));
    CHECK(row_is(&rows, 1, " \u250c\u2500\u2500\u2500\u2500\u2500\u2500\u252c\u2500\u2500\u2500\u2500\u2510"));
    CHECK(row_is(&rows, 2, " \u2502 Name \u2502  n \u2502"));
    CHECK((rows_at(&rows, 2)[3].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 3, " \u251c\u2500\u2500\u2500\u2500\u2500\u2500\u253c\u2500\u2500\u2500\u2500\u2524"));
    CHECK(row_is(&rows, 4, " \u2502 a    \u2502  1 \u2502"));
    CHECK(rows_at(&rows, 4)[3].style.fg == theme.code);
    CHECK(row_is(&rows, 5, " \u2502 bee  \u2502 22 \u2502"));
    CHECK((rows_at(&rows, 5)[3].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 6, " \u2514\u2500\u2500\u2500\u2500\u2500\u2500\u2534\u2500\u2500\u2500\u2500\u2518"));
    CHECK(row_is(&rows, 7, " After"));
    // Too wide for the row: the widest column wraps its cells, and lines
    // part the rows.
    rows_clear(&rows, 17);
    const char wrapping[] = "| a | b |\n|---|---|\n| one two three | x |\n| y | z |";
    Block narrow = {BLOCK_ANSWER, wrapping, strlen(wrapping), 0, STATUS_NONE};
    CHECK(transcript_layout(&narrow, &theme, &rows));
    CHECK(rows.count == 8);
    CHECK(row_is(&rows, 1, " \u2502 a       \u2502 b \u2502"));
    CHECK(row_is(&rows, 3, " \u2502 one two \u2502 x \u2502"));
    CHECK(row_is(&rows, 4, " \u2502 three   \u2502   \u2502"));
    CHECK(row_is(&rows, 5, " \u251c\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u253c\u2500\u2500\u2500\u2524"));
    CHECK(row_is(&rows, 6, " \u2502 y       \u2502 z \u2502"));
    // Too narrow even for that, or not a table at all: the text as written.
    rows_clear(&rows, 12);
    CHECK(transcript_layout(&narrow, &theme, &rows));
    CHECK(row_is(&rows, 0, " | a | b |"));
    CHECK(row_is(&rows, 1, " |---|---|"));
    rows_clear(&rows, 40);
    const char lone[] = "| a | b |\nno delimiter";
    Block not_table = {BLOCK_ANSWER, lone, strlen(lone), 0, STATUS_NONE};
    CHECK(transcript_layout(&not_table, &theme, &rows));
    CHECK(rows.count == 2 && row_is(&rows, 0, " | a | b |"));

    // The user's message: the glyph, then the text on the panel, which
    // stops at the margins with a column of room inside its right side;
    // wide characters fit whole.
    rows_clear(&rows, 12);
    const char wide[] = "\xe4\xbd\xa0\xe5\xa5\xbd\xe4\xbd\xa0\xe5\xa5\xbd\xe4\xbd\xa0";
    Block mine = {BLOCK_USER, wide, strlen(wide), 0, STATUS_NONE};
    CHECK(transcript_layout(&mine, &theme, &rows));
    CHECK(rows.count == 2);
    CHECK(row_is(&rows, 0, " \xe2\x9d\xaf \xe4\xbd\xa0\xe5\xa5\xbd\xe4\xbd\xa0"));
    CHECK(row_is(&rows, 1, "   \xe5\xa5\xbd\xe4\xbd\xa0"));
    CHECK(rows_at(&rows, 1)[0].style.bg == theme.background && rows_at(&rows, 1)[1].style.bg == theme.panel);
    CHECK(rows_at(&rows, 1)[10].style.bg == theme.panel && rows_at(&rows, 1)[11].style.bg == theme.background);
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.user_glyph);

    // A word longer than a row is cut across rows, leaving no empty ones.
    rows_clear(&rows, 12);
    const char long_word[] = "x abcdefghijklmnopqrstuvwxyz";
    Block error = {BLOCK_ERROR, long_word, strlen(long_word), 0, STATUS_NONE};
    CHECK(transcript_layout(&error, &theme, &rows));
    CHECK(rows.count == 5);
    CHECK(row_is(&rows, 0, " ! x"));
    CHECK(row_is(&rows, 1, "   abcdefgh"));
    CHECK(row_is(&rows, 4, "   yz"));

    // A result keeps to one row, cut with an ellipsis, under the title.
    rows_clear(&rows, 12);
    const char long_result[] = "[exit code 1] and a long tail";
    Block result = {BLOCK_RESULT, long_result, strlen(long_result), 0, STATUS_NONE};
    CHECK(transcript_layout(&result, &theme, &rows));
    CHECK(rows.count == 1);
    CHECK(row_is(&rows, 0, "   [exit c\xe2\x80\xa6"));
    CHECK(rows_at(&rows, 0)[3].style.fg == theme.tool_text);

    // The done line, with its glyph.
    rows_clear(&rows, 30);
    const char done[] = "Worked for 3s";
    Block finished = {BLOCK_DONE, done, strlen(done), 0, STATUS_NONE};
    CHECK(transcript_layout(&finished, &theme, &rows));
    CHECK(row_is(&rows, 0, " \xe2\x9c\xbb Worked for 3s"));

    // The welcome: words beside the picture when they fit, else below.
    rows_clear(&rows, 30);
    const char *picture[] = {"ab", "cd"};
    const char *lines[] = {"x"};
    CHECK(transcript_welcome(&theme, picture, 2, "phi", lines, 1, (WelcomeFrame){.centring = 0}, &rows));
    CHECK(rows.count == 2);
    // The words stand clear of the widest picture, the five-column resting
    // one, so a narrower frame does not move them.
    CHECK(row_is(&rows, 0, " ab      phi"));
    CHECK(row_is(&rows, 1, " cd      x"));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.art_color && rows_at(&rows, 0)[9].style.fg == theme.accent);
    rows_clear(&rows, 8);
    const char *long_lines[] = {"a long line"};
    CHECK(transcript_welcome(&theme, picture, 2, "phi", long_lines, 1, (WelcomeFrame){.centring = 0}, &rows));
    CHECK(rows.count == 4);
    CHECK(row_is(&rows, 2, " phi"));
    CHECK(row_is(&rows, 3, " a long"));
    // Centred: the block of picture and words sits in the middle.
    rows_clear(&rows, 40);
    const char *mark[] = {"#"};
    CHECK(transcript_welcome(&theme, mark, 1, "", lines, 1, (WelcomeFrame){.centring = 1000}, &rows));
    CHECK(rows.count == 1);
    CHECK(row_is(&rows, 0, "               #       x"));
    // Halfway: halfway from the margin to the middle.
    rows_clear(&rows, 40);
    CHECK(transcript_welcome(&theme, mark, 1, "", lines, 1, (WelcomeFrame){.centring = 500}, &rows));
    CHECK(row_is(&rows, 0, "        #       x"));

    if (extensions_widget("blackhole", 9) != nullptr) {
        // The caption and disk keep their footprint until the last spark.
        theme.welcome_widget = extensions_widget("blackhole", 9);
        WelcomeFrame frame = {.centring = 1000, .available_rows = 24, .now_ms = 250};
        for (int width = 1; width <= 80; width++) {
            rows_clear(&rows, width);
            CHECK(transcript_welcome(&theme, nullptr, 0, "phi", lines, 1, frame, &rows));
            CHECK(rows.count <= frame.available_rows);
        }
        CHECK(rows.count == 19);
        frame.collapse = 920;
        rows_clear(&rows, 80);
        CHECK(transcript_welcome(&theme, nullptr, 0, "phi", lines, 1, frame, &rows));
        CHECK(rows.count == 19 && rows_at(&rows, 9)[36].codepoint == '*');
        theme.welcome_widget = nullptr;
    }

    // A custom look: your message on the panel, with soft edges and
    // the rail down every row; a mark after a call; the time at the right.
    Theme plain = builtin_theme();
    CHECK(plain.prompt_command == color_inherit);
    const char padded[] = "layout.margin 2\nglyph.user ┃\nglyph.tool \"\"\nglyph.ok ✓\nglyph.fail ✗\n"
                          "glyph.done \"\"\npanel.edges on\npanel.rail on\ndone.align right\n";
    Buf why;
    buf_init(&why, 1024);
    CHECK(theme_parse(&plain, padded, strlen(padded), &why));
    buf_free(&why);
    rows_clear(&rows, 12);
    const char hello[] = "hello there";
    Block yours = {BLOCK_USER, hello, strlen(hello), 0, STATUS_NONE};
    CHECK(transcript_layout(&yours, &plain, &rows));
    CHECK(rows.count == 4);
    CHECK(row_is(&rows, 0, "  \xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84"
                           "\xe2\x96\x84"));
    CHECK(row_is(&rows, 1, "  \xe2\x94\x83 hello"));
    CHECK(row_is(&rows, 2, "  \xe2\x94\x83 there"));
    CHECK(row_is(&rows, 3, "  \xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80"
                           "\xe2\x96\x80"));
    CHECK(rows_at(&rows, 1)[1].style.bg == plain.background && rows_at(&rows, 1)[2].style.bg == plain.panel);
    CHECK(rows_at(&rows, 1)[9].style.bg == plain.panel && rows_at(&rows, 1)[10].style.bg == plain.background);
    CHECK(rows_at(&rows, 0)[2].style.fg == plain.panel);

    rows_clear(&rows, 30);
    const char title[] = "bash  make";
    Block worked = {BLOCK_CALL, title, strlen(title), 0, STATUS_OK};
    CHECK(transcript_layout(&worked, &plain, &rows));
    CHECK(row_is(&rows, 0, "  bash  make               \xe2\x9c\x93"));
    CHECK(rows_at(&rows, 0)[27].style.fg == plain.success);
    rows_clear(&rows, 30);
    Block failed = {BLOCK_CALL, title, strlen(title), 0, STATUS_FAILED};
    CHECK(transcript_layout(&failed, &plain, &rows));
    CHECK(rows_at(&rows, 0)[27].codepoint == 0x2717 && rows_at(&rows, 0)[27].style.fg == plain.error);

    // A tool glyph takes the colour of how the call went.
    rows_clear(&rows, 30);
    CHECK(transcript_layout(&worked, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].codepoint == 0x203a && rows_at(&rows, 0)[1].style.fg == theme.success);
    rows_clear(&rows, 30);
    CHECK(transcript_layout(&failed, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.error);
    rows_clear(&rows, 30);
    Block running = {BLOCK_CALL, title, strlen(title), 0, STATUS_NONE};
    CHECK(transcript_layout(&running, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.tool);

    rows_clear(&rows, 20);
    const char took[] = "12s";
    Block timing = {BLOCK_DONE, took, strlen(took), 0, STATUS_NONE};
    CHECK(transcript_layout(&timing, &plain, &rows));
    CHECK(row_is(&rows, 0, "               12s"));
    plain.margin = 8;
    for (int width = 1; width <= 20; width++) {
        rows_clear(&rows, width);
        CHECK(transcript_layout(&worked, &plain, &rows));
        CHECK(transcript_layout(&result, &plain, &rows));
        CHECK(rows.count <= 3);
    }
    theme_free(&plain);

    rows_free(&rows);
    buf_free(&scratch);
    theme_free(&theme);
}

static void test_palette(void)
{
    Theme theme = builtin_theme();
    Buf reason;
    buf_init(&reason, 1024);
    const char palette[] = "glyph.reply \"\"\n"
                           "syntax_keyword 0\nsyntax_function 255\nsyntax_number #112233\n"
                           "syntax_string #abcdef\nsyntax_operator 42\nsyntax_comment 246\n"
                           "inline_code default\ninline_code_background default\n"
                           "diff_added 10\ndiff_removed 9\ndiff_context 7\n"
                           "diff_added_background #123456\ndiff_removed_background #654321\n"
                           "tool_summary 13\ntool_background 17\nuser_background #282e2c\n";
    CHECK(theme_parse(&theme, palette, strlen(palette), &reason));
    // An explicit colour, even one identical to the original panel, stays
    // pinned. Unset roles follow subsequent phi.config overrides.
    const char overlay[] = "panel #f0f0f0\nmuted #777777\n";
    CHECK(theme_parse(&theme, overlay, strlen(overlay), &reason));
    CHECK(theme_color(theme.user_background, theme.panel) == 0x282e2c);
    CHECK(theme_color(theme.prompt_background, theme.panel) == 0xf0f0f0);
    CHECK(theme_color(theme.code_label, theme.muted) == 0x777777);
    CHECK(theme_refuses("syntax_number 256\n", "0–255"));
    CHECK(theme_refuses("tool_background -1\n", "0–255"));
    Rows rows;
    rows_init(&rows, 48);
    const char sample[] = "`x`\n```c\nif(f(2)==\"a\") // hi\n```\n```diff\n-old\n+new\n same\n```";
    Block answer = {BLOCK_ANSWER, sample, strlen(sample), 0, STATUS_NONE};
    CHECK(transcript_layout(&answer, &theme, &rows));
    CHECK(rows.count == 5);
    CHECK(rows_at(&rows, 0)[1].style.fg == color_default && rows_at(&rows, 0)[1].style.bg == color_default);
    Cell *line = rows_at(&rows, 1);
    CHECK(line[1].style.fg == color_indexed && line[4].style.fg == color_indexed + 255);
    CHECK(line[6].style.fg == 0x112233 && line[8].style.fg == color_indexed + 42);
    CHECK(line[10].style.fg == 0xabcdef && line[15].style.fg == color_indexed + 246);
    CHECK(rows_at(&rows, 2)[1].style.fg == color_indexed + 9 && rows_at(&rows, 2)[20].style.bg == 0x654321);
    CHECK(rows_at(&rows, 3)[1].style.fg == color_indexed + 10 && rows_at(&rows, 3)[20].style.bg == 0x123456);
    CHECK(rows_at(&rows, 4)[1].style.fg == color_indexed + 7);
    rows_clear(&rows, 32);
    const char edit[] = "Edit  demo\n+1 -1\n-2 old\n+2 new\n";
    Block changes = {BLOCK_EDIT, edit, strlen(edit), 0, STATUS_OK};
    CHECK(transcript_layout(&changes, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].style.bg == color_indexed + 17);
    CHECK(rows_at(&rows, 1)[30].style.bg == 0x654321 && rows_at(&rows, 2)[30].style.bg == 0x123456);
    CHECK(rows_at(&rows, 1)[0].style.bg == theme.background && rows_at(&rows, 2)[31].style.bg == theme.background);
    rows_clear(&rows, 32);
    Block group = {BLOCK_TOOL_SUMMARY, "Read 2 files", 12, 0, STATUS_NONE};
    CHECK(transcript_layout(&group, &theme, &rows));
    CHECK(rows_at(&rows, 0)[4].style.fg == color_indexed + 13 && rows_at(&rows, 0)[4].style.bg == color_indexed + 17);
    rows_free(&rows);
    buf_free(&reason);
    theme_free(&theme);
}

static void test_layout_theme(void)
{
    Theme theme = builtin_theme();
    CHECK(theme.scroll_lines == 3 && theme.header_left.length == 0);
    CHECK(transcript_gap(&theme, BLOCK_TOOL_SUMMARY, BLOCK_EDIT) == theme.gap);
    Buf reason;
    buf_init(&reason, 1024);
    const char settings[] = "transcript.max_width 20\nuser.padding 2\nuser.padding_y 1\n"
                            "glyph.user \"\"\ntool.spacing 2\nscroll.lines 7\nheader.left {path}\n";
    CHECK(theme_parse(&theme, settings, strlen(settings), &reason));
    CHECK(theme.scroll_lines == 7 && text_equals(&theme, theme.header_left, "{path}"));
    CHECK(transcript_gap(&theme, BLOCK_TOOL_SUMMARY, BLOCK_EDIT) == 2);
    CHECK(transcript_gap(&theme, BLOCK_RESULT, BLOCK_CALL) == 2);
    CHECK(transcript_gap(&theme, BLOCK_CALL, BLOCK_RESULT) == 0);
    CHECK(transcript_margin(&theme, 40) == 10 && transcript_margin(&theme, 12) == theme.margin);
    Rows rows;
    rows_init(&rows, 40);
    Block user = {BLOCK_USER, "hi", 2, 0, STATUS_NONE};
    CHECK(transcript_layout(&user, &theme, &rows));
    CHECK(rows.count == 3);
    CHECK(rows_at(&rows, 1)[12].codepoint == 'h');
    for (int i = 0; i < rows.count; i++) {
        CHECK(rows_at(&rows, i)[9].style.bg == theme.background);
        CHECK(rows_at(&rows, i)[10].style.bg == theme.panel);
        CHECK(rows_at(&rows, i)[29].style.bg == theme.panel);
        CHECK(rows_at(&rows, i)[30].style.bg == theme.background);
    }
    rows_free(&rows);
    buf_free(&reason);
    theme_free(&theme);
    CHECK(theme_refuses("header.left {unknown}\n", "there is no {unknown}"));
    CHECK(theme_refuses("board.gap 3\n", "from 0 to 2"));
    CHECK(theme_refuses("prompt.max_percent 100\n", "from 0 to 90"));
}

static void test_screen(void)
{
    Screen screen;
    screen_init(&screen);
    CHECK(screen_resize(&screen, 3, 10));
    Style plain = {color_default, color_default, 0};
    Style red = {0xff0000, color_default, STYLE_BOLD};
    Buf out;
    buf_init(&out, 1 << 20);
    CHECK(screen_text(&screen, 1, 2, 10, "hi", 2, red) == 4);
    CHECK(screen_render(&screen, &out));
    CHECK(!contains(&out, "\x1b[2J"));
    CHECK(contains(&out, "\x1b[1;1H") && contains(&out, "\x1b[3;1H"));
    CHECK(contains(&out, "\x1b[0;1;38;2;255;0;0;49mhi"));
    // Nothing changed: no cell is written again.
    buf_clear(&out);
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 1, 2, 10, "hi", 2, red) == 4);
    CHECK(screen_render(&screen, &out));
    CHECK(!contains(&out, "hi") && !contains(&out, "\x1b[2;"));
    // One cell changed: only that row is touched, from that cell.
    buf_clear(&out);
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 1, 2, 10, "ho", 2, red) == 4);
    CHECK(screen_render(&screen, &out));
    CHECK(contains(&out, "\x1b[2;4H") && contains(&out, "mo") && !contains(&out, "mh"));
    buf_clear(&out);
    Style indexed = {color_indexed + 255, color_indexed, 0};
    CHECK(screen_text(&screen, 0, 0, 10, "abc", 3, indexed) == 3);
    CHECK(screen_render(&screen, &out) && contains(&out, ";38;5;255;48;5;0mabc"));
    // A wide character never goes half off the end.
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 0, 8, 10, "\xe4\xbd\xa0\xe5\xa5\xbd", 6, plain) == 10);
    CHECK(screen_text(&screen, 0, 9, 10, "\xe4\xbd\xa0", 3, plain) == 9);
    // Recolour two glyphs without reprinting the untouched cells between them.
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 0, 0, 10, "apersistz", 9, plain) == 9);
    buf_clear(&out);
    CHECK(screen_render(&screen, &out));
    CHECK(screen_text(&screen, 0, 0, 10, "a", 1, red) == 1);
    Style blue = red;
    blue.fg = 0x526dff;
    CHECK(screen_text(&screen, 0, 8, 10, "z", 1, blue) == 9);
    buf_clear(&out);
    CHECK(screen_render(&screen, &out));
    CHECK(!contains(&out, "persist") && contains(&out, "\x1b[1;9H\x1b[38;2;82;109;255mz"));
    buf_clear(&out);
    CHECK(screen_render(&screen, &out));
    CHECK(!contains(&out, ";1H"));
    buf_free(&out);
    screen_free(&screen);
}

// ---- keys ---------------------------------------------------------------

typedef struct {
    Key keys[32];
    int count;
    // Pasted text is only valid during the callback, so it is copied here.
    const KeyDecoder *decoder;
    char paste[64];
} KeyLog;

static bool log_key(void *context, const Key *key)
{
    KeyLog *log = context;
    if (key->kind == KEY_PASTE) {
        snprintf(log->paste, sizeof log->paste, "%s", log->decoder->paste.data);
    }
    if (log->count < 32) {
        log->keys[log->count] = *key;
        log->count++;
    }
    return true;
}

static void test_keys(void)
{
    KeyDecoder decoder;
    keys_init(&decoder);
    KeyLog log = {0};
    log.decoder = &decoder;
    // Characters, Enter, Ctrl-letters, Backspace, and UTF-8 split in two.
    const char typed[] = "a\r\x03\x7f\xc3";
    CHECK(keys_feed(&decoder, typed, strlen(typed), log_key, &log));
    CHECK(log.count == 4);
    CHECK(log.keys[0].kind == KEY_CHARACTER && log.keys[0].codepoint == 'a');
    CHECK(log.keys[1].kind == KEY_ENTER);
    CHECK(log.keys[2].kind == KEY_CONTROL && log.keys[2].letter == 'c');
    CHECK(log.keys[3].kind == KEY_BACKSPACE);
    CHECK(keys_feed(&decoder, "\xa9", 1, log_key, &log));
    CHECK(log.count == 5 && log.keys[4].kind == KEY_CHARACTER && log.keys[4].codepoint == 0xe9);

    log.count = 0;
    const char modified[] = "\x1b[13;2u\x1b[27;2;13~\x1b[27u\x1b[99;5u\x1b[13u";
    CHECK(keys_feed(&decoder, modified, strlen(modified), log_key, &log));
    CHECK(log.count == 5);
    CHECK(log.keys[0].kind == KEY_CONTROL && log.keys[0].letter == 'j');
    CHECK(log.keys[1].kind == KEY_CONTROL && log.keys[1].letter == 'j');
    CHECK(log.keys[2].kind == KEY_ESCAPE);
    CHECK(log.keys[3].kind == KEY_CONTROL && log.keys[3].letter == 'c');
    CHECK(log.keys[4].kind == KEY_ENTER);

    // Shift-Space is a space even with Num Lock; Ctrl-Space stays distinct.
    log.count = 0;
    const char spaces[] = "\x1b[32;2u\x1b[32;130u\x1b[27;2;32~\x1b[32;5u";
    CHECK(keys_feed(&decoder, spaces, strlen(spaces), log_key, &log));
    CHECK(log.count == 3);
    for (size_t i = 0; i < 3; i++) {
        CHECK(log.keys[i].kind == KEY_CHARACTER && log.keys[i].codepoint == ' ');
    }

    // Arrows whole and split; a lone Esc waits, then is flushed.
    log.count = 0;
    const char arrows[] = "\x1b[A\x1b[1;3C\x1b[5~\x1bOB";
    CHECK(keys_feed(&decoder, arrows, strlen(arrows), log_key, &log));
    CHECK(log.count == 4);
    CHECK(log.keys[0].kind == KEY_UP && !log.keys[0].alt);
    CHECK(log.keys[1].kind == KEY_RIGHT && log.keys[1].alt);
    CHECK(log.keys[2].kind == KEY_PAGE_UP);
    CHECK(log.keys[3].kind == KEY_DOWN);
    // Wheel and left press, drag and release, split or whole.
    log.count = 0;
    const char mouse[] = "\x1b[<64;10;5M\x1b[<0;3;4M\x1b[<0;3;4m\x1b[<32;4;4M\x1b[<81;1;1M\x1b[<";
    CHECK(keys_feed(&decoder, mouse, strlen(mouse), log_key, &log));
    CHECK(keys_feed(&decoder, "65;2;2M", 7, log_key, &log));
    CHECK(log.count == 6);
    CHECK(log.keys[0].kind == KEY_WHEEL_UP && log.keys[1].kind == KEY_CLICK && log.keys[1].row == 3);
    CHECK(log.keys[2].kind == KEY_RELEASE && log.keys[2].column == 2);
    CHECK(log.keys[3].kind == KEY_DRAG && log.keys[3].column == 3);
    CHECK(log.keys[4].kind == KEY_WHEEL_DOWN && log.keys[5].kind == KEY_WHEEL_DOWN);
    const char hover[] = "\x1b[<35;12;7M";
    CHECK(keys_feed(&decoder, hover, strlen(hover), log_key, &log));
    CHECK(log.count == 7 && log.keys[6].kind == KEY_HOVER && log.keys[6].row == 6 && log.keys[6].column == 11);
    const char mouse_modified[] = "\x1b[<16;12;7m\x1b[<39;12;7M";
    CHECK(keys_feed(&decoder, mouse_modified, strlen(mouse_modified), log_key, &log));
    CHECK(log.count == 9 && log.keys[7].kind == KEY_RELEASE && log.keys[8].kind == KEY_HOVER);
    log.count = 0;
    CHECK(keys_feed(&decoder, "\x1b", 1, log_key, &log));
    CHECK(log.count == 0 && keys_pending_escape(&decoder));
    CHECK(keys_feed(&decoder, "[", 1, log_key, &log));
    CHECK(keys_feed(&decoder, "D", 1, log_key, &log));
    CHECK(log.count == 1 && log.keys[0].kind == KEY_LEFT);
    log.count = 0;
    CHECK(keys_feed(&decoder, "\x1b", 1, log_key, &log));
    CHECK(keys_flush_escape(&decoder, log_key, &log));
    CHECK(log.count == 1 && log.keys[0].kind == KEY_ESCAPE);

    // Esc then a key in one read is Esc, then the key (Vim), not Alt.
    log.count = 0;
    const char escape_then_k[] = "\x1bk\x1b\x15";
    CHECK(keys_feed(&decoder, escape_then_k, strlen(escape_then_k), log_key, &log));
    CHECK(log.count == 4);
    CHECK(log.keys[0].kind == KEY_ESCAPE && log.keys[1].kind == KEY_CHARACTER && log.keys[1].codepoint == 'k');
    CHECK(log.keys[2].kind == KEY_ESCAPE && log.keys[3].kind == KEY_CONTROL && log.keys[3].letter == 'u');

    // A bracketed paste arrives as one event, split anywhere, Esc and all.
    log.count = 0;
    const char paste[] = "\x1b[200~line one\r\x1b[Ax\x1b[201~z";
    size_t paste_length = strlen(paste);
    for (size_t i = 0; i < paste_length; i++) {
        CHECK(keys_feed(&decoder, paste + i, 1, log_key, &log));
    }
    CHECK(log.count == 2 && log.keys[0].kind == KEY_PASTE);
    CHECK(strcmp(log.paste, "line one\r\x1b[Ax") == 0);
    CHECK(log.keys[1].kind == KEY_CHARACTER && log.keys[1].codepoint == 'z');
    // Overflow, including Enter and a split delimiter, never escapes as keys.
    log.count = 0;
    decoder.paste.limit_bytes = 8;
    const char overflow[] = "\x1b[200~123456789\rquit\r\x1b[20";
    CHECK(keys_feed(&decoder, overflow, strlen(overflow), log_key, &log));
    CHECK(log.count == 0 && decoder.in_paste);
    CHECK(keys_feed(&decoder, "1~x", 3, log_key, &log));
    CHECK(log.count == 1 && log.keys[0].codepoint == 'x' && !decoder.in_paste);
    keys_free(&decoder);
}

// ---- editor -------------------------------------------------------------

// Feeds keys: \x1b is Esc, \r is Enter, \x12 is Ctrl-R, \n is Ctrl-J; other
// bytes are typed as UTF-8 characters. Returns the last result.
static EditorResult press(Editor *editor, const char *sequence)
{
    EditorResult result = EDIT_NONE;
    size_t length = strlen(sequence);
    size_t position = 0;
    while (position < length) {
        Key key = {.kind = KEY_CHARACTER};
        unsigned char byte = (unsigned char)sequence[position];
        size_t used = 1;
        if (byte == 0x1b) {
            key.kind = KEY_ESCAPE;
        } else if (byte == '\r') {
            key.kind = KEY_ENTER;
        } else if (byte == 0x12) {
            key.kind = KEY_CONTROL;
            key.letter = 'r';
        } else if (byte == '\n') {
            key.kind = KEY_CONTROL;
            key.letter = 'j';
        } else {
            used = utf8_decode(sequence + position, length - position, &key.codepoint);
        }
        position += used;
        result = editor_key(editor, &key);
    }
    return result;
}

// Starts from text with the cursor at byte cursor, in normal mode.
static void start_with(Editor *editor, const char *text, size_t cursor)
{
    editor_clear(editor);
    editor_paste(editor, text, strlen(text));
    press(editor, "\x1b");
    editor->cursor = cursor;
}

static bool editor_is(const Editor *editor, const char *text, size_t cursor)
{
    bool same = editor->text.length == strlen(text) && memcmp(editor->text.data, text, editor->text.length) == 0 &&
                editor->cursor == cursor;
    if (!same) {
        fprintf(stderr, "  editor holds \"%.*s\" cursor %zu; expected \"%s\" cursor %zu\n",
                (int)editor->text.length, editor->text.data, editor->cursor, text, cursor);
    }
    return same;
}

static bool yank_is(const Editor *editor, const char *text, bool linewise)
{
    bool same = editor->yank.length == strlen(text) && memcmp(editor->yank.data, text, editor->yank.length) == 0 &&
                editor->yank_linewise == linewise;
    if (!same) {
        fprintf(stderr, "  register holds \"%.*s\"%s; expected \"%s\"\n", (int)editor->yank.length, editor->yank.data,
                editor->yank_linewise ? " (lines)" : "", text);
    }
    return same;
}

static void test_rc(void)
{
    char directory[4096], path[4200];
    CHECK(phi_directory(XDG_CONFIG, directory, sizeof directory));
    CHECK(make_directories(directory, 0700));
    snprintf(path, sizeof path, "%s/theme", directory);
    CHECK(write_file_atomic(path, "phi\n", 4, 0600));
    snprintf(path, sizeof path, "%s/bindings", directory);
    const char chord[] = "<C-e> /extensions\n";
    CHECK(write_file_atomic(path, chord, strlen(chord), 0600));
    Bindings bindings;
    CHECK(bindings_load(&bindings) && bindings.count == 1);
    snprintf(path, sizeof path, "%s/phi.config", directory);
    CHECK(access(path, F_OK) != 0);
    ExtensionEntry entry = {.installed = true, .name = "notes"};
    CHECK(extension_disable(&entry, true) && entry.disabled);
    Buf file;
    buf_init(&file, 4096);
    CHECK(read_file(path, &file, 4096));
    CHECK(text_is(&file, "theme phi\nbind <C-e> /extensions\ndisable notes\n"));
    const char rc[] = "# keep me\nset accent #102030\n  disable notes\n\nbind <C-e> /extensions";
    CHECK(write_file_atomic(path, rc, strlen(rc), 0600));
    CHECK(extension_disable(&entry, false) && !entry.disabled);
    CHECK(theme_select("phi"));
    Theme theme;
    char name[64];
    CHECK(theme_load(&theme, name, sizeof name));
    CHECK(theme.accent == 0x102030 && strcmp(name, "phi") == 0);
    CHECK(theme.margin == 0 && theme.welcome && theme.welcome_widget == &inscription_widget);
    CHECK(!theme.glyph_prompt.length && !theme.glyph_user.length && !theme.glyph_reply.length);
    CHECK(theme.prompt_padding == theme.user_padding && theme.user_padding == theme.answer_padding);
    CHECK(theme.spinner_fragments && theme.spinner_summaries);
    CHECK(theme.prompt_command == 0x657cf2);
    CHECK(theme.done_rules && !theme.done_fade);
    char label[128];
    const char *summary = "Previous part\n\n**Checking the loop**\n\n";
    fragment_summary(label, 30, summary, strlen(summary));
    CHECK(strcmp(label, "Checking the loop") == 0);
    fragment_summary(label, 8, "Checking the loop", 17);
    CHECK(strcmp(label, "…loop") == 0);
    fragment_summary(label, 1, "abc", 3);
    CHECK(strcmp(label, "…") == 0);
    Cell cells[24] = {};
    fragment_draw(cells, 23, &theme, "", 240, 0);
    CHECK(cells[0].style.fg == theme.spinner && cells[1].style.fg == theme.spinner);
    CHECK(cells[0].codepoint && cells[1].codepoint && !cells[2].codepoint && !cells[3].codepoint);
    fragment_draw(cells, 23, &theme, "", 800, 0);
    const char *line = "Checking the loop";
    Cell incoming[24] = {};
    fragment_draw(incoming, 23, &theme, line, 0, 800);
    CHECK(incoming[0].codepoint == cells[0].codepoint && incoming[1].codepoint == cells[1].codepoint);
    CHECK(!incoming[2].codepoint);
    fragment_draw(incoming, 23, &theme, line, 40, 800);
    fragment_draw(cells, 23, &theme, "", 840, 0);
    CHECK(incoming[0].codepoint == 'C' && incoming[1].codepoint == cells[1].codepoint);
    CHECK(incoming[2].codepoint && !incoming[3].codepoint);
    fragment_draw(incoming, 23, &theme, line, 680, 800);
    CHECK(incoming[0].codepoint == 'C' && incoming[16].codepoint == 'p');
    fragment_draw(incoming, 23, &theme, line, 920, 800);
    CHECK(incoming[0].style.fg == theme.spinner_pulse && (incoming[0].style.flags & STYLE_BOLD));
    CHECK(incoming[0].codepoint == 'C' && incoming[1].codepoint == 'h');
    fragment_draw(incoming, 23, &theme, line, 1160, 800);
    CHECK(incoming[2].style.fg == theme.spinner_pulse);
    for (int i = 0; line[i]; i++) {
        CHECK(incoming[i].codepoint == (uint32_t)line[i]);
    }
    memset(cells, 0, sizeof cells);
    fragment_draw(cells, 23, &theme, line, 0, 0);
    CHECK(cells[0].codepoint == '0' && cells[1].codepoint == 'B' && !cells[2].codepoint);
    fragment_draw(cells, 23, &theme, line, 5465, 0);
    CHECK(cells[0].codepoint == 'C' && cells[16].codepoint == 'p' && !cells[17].codepoint);
    Rows still, sweep;
    rows_init(&still, 90);
    rows_init(&sweep, 90);
    int interval = 0;
    WelcomeFrame frame = {.centring = 1000, .available_rows = 22, .interval_ms = &interval};
    CHECK(transcript_welcome(&theme, nullptr, 0, "", nullptr, 0, frame, &still));
    CHECK(still.count == 15 && interval == 50);
    // The 68-column plate starts at 11, with four blank cells before the P.
    CHECK(rows_at(&still, 4)[14].codepoint == ' ' && rows_at(&still, 4)[15].codepoint == 0x28e0);
    frame.elapsed_ms = 1580;
    CHECK(transcript_welcome(&theme, nullptr, 0, "", nullptr, 0, frame, &sweep));
    CHECK(sweep.count == still.count);
    int changed = 0;
    for (int y = 0; y < still.count; y++) {
        for (int x = 0; x < 90; x++) {
            Cell a = rows_at(&still, y)[x];
            Cell b = rows_at(&sweep, y)[x];
            CHECK(a.codepoint == b.codepoint);
            if (a.style.fg != b.style.fg) changed++;
        }
    }
    CHECK(changed > 20);
    CHECK(rows_at(&still, 4)[15].style.fg == theme.accent);
    for (int ms = 4750; ms <= 9500; ms += 4750) {
        rows_clear(&sweep, 90);
        frame.elapsed_ms = ms;
        interval = 50;
        CHECK(transcript_welcome(&theme, nullptr, 0, "", nullptr, 0, frame, &sweep));
        CHECK(interval == 0 && rows_at(&sweep, 4)[15].style.fg == theme.art_color);
    }
    rows_free(&still);
    rows_free(&sweep);
    theme_free(&theme);
    Buf notice;
    buf_init(&notice, 4096);
    CHECK(bindings_command(&bindings, "<C-e>", true, &notice));
    buf_clear(&file);
    CHECK(read_file(path, &file, 4096) && text_is(&file, "# keep me\nset accent #102030\n\ntheme phi\n"));
    buf_free(&file);
    buf_free(&notice);
}

static void test_board(void)
{
    ChatSummary chats[] = {{.title = "One"}, {.title = "Two"}, {.title = "Three"}};
    ChatState states[] = {CHAT_WORKING, CHAT_WORKING, CHAT_IDLE};
    Board board = {.chats = chats, .states = states, .count = 3, .selected = 1};
    Key fold = {.kind = KEY_CHARACTER, .codepoint = ' '};
    Key enter = {.kind = KEY_ENTER};
    Key down = {.kind = KEY_DOWN};
    Key search = {.kind = KEY_CHARACTER, .codepoint = '/'};
    Key esc = {.kind = KEY_ESCAPE};
    CHECK(!board_input(&board, &fold, nullptr) && board.selected == 0 && board.folded[1]);
    CHECK(!board_input(&board, &down, nullptr) && board.selected == 2);
    CHECK(!board_input(&board, &search, nullptr) && board.mode == BOARD_SEARCH);
    Buf query = {.data = "tw", .length = 2};
    Key paste = {.kind = KEY_PASTE};
    CHECK(!board_input(&board, &paste, &query) && board.selected == 1);
    CHECK(!board_input(&board, &paste, &query) && board.selected == board.count);
    CHECK(!board_input(&board, &enter, nullptr) && board.mode == BOARD_BROWSE);
    CHECK(!board_input(&board, &enter, nullptr));
    CHECK(!board_input(&board, &esc, nullptr) && board.selected == 0 && board.folded[1]);
    CHECK(!board_input(&board, &enter, nullptr) && !board.folded[1]);
    CHECK(board_input(&board, &enter, nullptr));

    // A refresh inserts a row above the selection. Keep it under the
    // cursor, then allow an upward keypress without scrolling the list.
    ChatSummary list[16] = {};
    ChatState idle[16] = {};
    for (int i = 0; i < 16; i++) {
        snprintf(list[i].id, sizeof list[i].id, "chat-%d", i);
        idle[i] = CHAT_IDLE;
    }
    board = (Board){.chats = list + 1, .states = idle, .count = 15, .selected = 6};
    Theme theme = builtin_theme();
    Screen screen;
    screen_init(&screen);
    CHECK(screen_resize(&screen, 12, 80));
    board_draw(&board, &screen, &theme);
    size_t first = board.first_row;
    size_t cursor = board.cursor_row;
    CHECK(first > 0 && cursor > 0);
    board.chats = list;
    board.count++;
    board.selected++;
    board_draw(&board, &screen, &theme);
    CHECK(board.first_row == first + 1 && board.cursor_row == cursor);
    Key up = {.kind = KEY_UP};
    CHECK(!board_input(&board, &up, nullptr));
    board_draw(&board, &screen, &theme);
    CHECK(board.first_row == first + 1 && board.cursor_row == cursor - 1);
    screen_free(&screen);
    theme_free(&theme);
}

static void test_bindings(void)
{
    Bindings bindings;
    Buf notice;
    buf_init(&notice, 4096);
    CHECK(bindings_load(&bindings) && bindings.count == 0);
    CHECK(bindings_command(&bindings, "<C-b> /board", false, &notice));
    CHECK(bindings_command(&bindings, "normal <C-b> ggVG", false, &notice));
    CHECK(bindings_command(&bindings, "normal <Space>b /board", false, &notice));
    CHECK(!bindings_command(&bindings, "normal <Space> /copy", false, &notice));
    CHECK(!bindings_command(&bindings, "<Oops> /board", false, &notice));
    CHECK(!bindings_command(&bindings, "<C-b> <Oops>", false, &notice));
    CHECK(!bindings_command(&bindings, "<C-b> /bogus", false, &notice));
    CHECK(bindings_load(&bindings) && bindings.count == 3);
    Key key = {.kind = KEY_CONTROL, .letter = 'b'};
    CHECK(strcmp(bindings_match(&bindings, MODE_INSERT, &key, 1), "/board") == 0);
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, &key, 1), "ggVG") == 0);
    CHECK(!bindings_match(&bindings, bind_term, &key, 1));
    CHECK(!bindings_match(&bindings, bind_board, &key, 1));
    CHECK(bindings_command(&bindings, "board <C-b> <Esc>", false, &notice));
    CHECK(bindings_command(&bindings, "term <C-b> /term", false, &notice));
    CHECK(bindings_load(&bindings));
    CHECK(strcmp(bindings_match(&bindings, bind_board, &key, 1), "<Esc>") == 0);
    CHECK(strcmp(bindings_match(&bindings, bind_term, &key, 1), "/term") == 0);
    CHECK(bindings_command(&bindings, "board <C-b>", true, &notice));
    CHECK(bindings_command(&bindings, "term <C-b>", true, &notice));
    Key chord[] = {{.kind = KEY_CHARACTER, .codepoint = ' '}, {.kind = KEY_CHARACTER, .codepoint = 'b'}};
    CHECK(bindings_match(&bindings, MODE_INSERT, chord, 1) == nullptr);
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, chord, 1), "") == 0);
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, chord, 2), "/board") == 0);
    CHECK(bindings_command(&bindings, "normal <C-b>", true, &notice));
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, &key, 1), "/board") == 0);
    CHECK(bindings_command(&bindings, "<C-b> /copy", false, &notice));
    buf_clear(&notice);
    CHECK(bindings_command(&bindings, "<C-b>", false, &notice) && text_is(&notice, "<C-b> /copy"));
    CHECK(bindings_command(&bindings, "<C-b>", true, &notice));
    CHECK(bindings_command(&bindings, "normal <Space>b", true, &notice));
    CHECK(bindings_load(&bindings) && bindings.count == 0);
    const char *macro = "<Esc>iφ<Space><lt><C-j><CR>";
    CHECK(binding_key(&macro, &key) && key.kind == KEY_ESCAPE);
    CHECK(binding_key(&macro, &key) && key.codepoint == 'i');
    CHECK(binding_key(&macro, &key) && key.codepoint == 0x3c6);
    CHECK(binding_key(&macro, &key) && key.codepoint == ' ');
    CHECK(binding_key(&macro, &key) && key.codepoint == '<');
    CHECK(binding_key(&macro, &key) && key.kind == KEY_CONTROL && key.letter == 'j');
    CHECK(binding_key(&macro, &key) && key.kind == KEY_ENTER && !*macro);
    buf_free(&notice);
}

static void test_editor_block_and_replace(void)
{
    Editor editor;
    editor_init(&editor);
    Key block = {.kind = KEY_CONTROL, .letter = 'v'};
    Key back = {.kind = KEY_BACKSPACE};
    start_with(&editor, "aφc\ndef", 0);
    press(&editor, "RXY");
    CHECK(editor.mode == MODE_REPLACE && editor_is(&editor, "XYc\ndef", 2));
    CHECK(editor_key(&editor, &back) == EDIT_NONE && editor_is(&editor, "Xφc\ndef", 1));
    press(&editor, "Zab\x1b");
    CHECK(editor_is(&editor, "XZab\ndef", 3));
    press(&editor, "u");
    CHECK(editor_is(&editor, "aφc\ndef", 0));
    press(&editor, "Rβ\x1bl.");
    CHECK(editor_is(&editor, "ββc\ndef", 2));
    start_with(&editor, "φφφ\nnext", 0);
    press(&editor, "R");
    editor_paste(&editor, "ab", 2);
    CHECK(editor_is(&editor, "abφ\nnext", 2));
    CHECK(editor_key(&editor, &back) == EDIT_NONE && editor_is(&editor, "aφφ\nnext", 1));
    editor_paste(&editor, "123456", 6);
    CHECK(editor_is(&editor, "a123456\nnext", 7));
    press(&editor, "\x1bu");
    CHECK(editor_is(&editor, "φφφ\nnext", 0));

    start_with(&editor, "abc\ndφf\nghi", 1);
    CHECK(editor_key(&editor, &block) == EDIT_NONE && editor.mode == MODE_VISUAL_BLOCK);
    press(&editor, "2jld");
    CHECK(editor_is(&editor, "a\nd\ng", 0) && yank_is(&editor, "bc\nφf\nhi", false));
    press(&editor, "p");
    CHECK(editor_is(&editor, "abc\ndφf\nghi", 1));
    CHECK(editor_key(&editor, &block) == EDIT_NONE);
    press(&editor, "2jI!\x1b");
    CHECK(editor_is(&editor, "a!bc\nd!φf\ng!hi", 1));
    press(&editor, "u");
    CHECK(text_is(&editor.text, "abc\ndφf\nghi"));
    start_with(&editor, "abc\ndef\nghi", 10);
    CHECK(editor_key(&editor, &block) == EDIT_NONE);
    press(&editor, "2khcφ\x1b");
    CHECK(editor_is(&editor, "aφ\ndφ\ngφ", 1));
    start_with(&editor, "abc\n\ndef", 1);
    CHECK(editor_key(&editor, &block) == EDIT_NONE);
    press(&editor, "2jr!");
    CHECK(editor_is(&editor, "a!c\n\nd!f", 1));
    press(&editor, "gvA+\x1b");
    CHECK(editor_is(&editor, "a!+c\n  +\nd!+f", 2));
    editor_free(&editor);
}

static void test_editor_visual(void)
{
    Editor editor;
    editor_init(&editor);
    size_t start = 0;
    size_t end = 0;

    // v selects from the cursor through the motion; d deletes it.
    start_with(&editor, "hello world", 0);
    CHECK(!editor_selection(&editor, &start, &end));
    press(&editor, "ve");
    CHECK(editor.mode == MODE_VISUAL);
    CHECK(editor_selection(&editor, &start, &end) && start == 0 && end == 5);
    press(&editor, "d");
    CHECK(editor.mode == MODE_NORMAL && editor_is(&editor, " world", 0) && yank_is(&editor, "hello", false));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello world", 0));

    // y keeps the text; the cursor goes to the start.
    start_with(&editor, "hello world", 8);
    press(&editor, "vby");
    CHECK(editor_is(&editor, "hello world", 6) && yank_is(&editor, "wor", false));

    // o swaps the ends; Esc leaves; gv selects again.
    start_with(&editor, "hello world", 0);
    press(&editor, "vllo");
    CHECK(editor.cursor == 0 && editor.anchor == 2);
    press(&editor, "\x1b");
    CHECK(editor.mode == MODE_NORMAL);
    press(&editor, "gvd");
    CHECK(editor_is(&editor, "lo world", 0));

    // V takes whole lines, its line break included.
    start_with(&editor, "one\ntwo\nthree", 4);
    press(&editor, "V");
    CHECK(editor.mode == MODE_VISUAL_LINE);
    CHECK(editor_selection(&editor, &start, &end) && start == 4 && end == 8);
    press(&editor, "d");
    CHECK(editor_is(&editor, "one\nthree", 4) && yank_is(&editor, "two\n", true));
    start_with(&editor, "one\ntwo\nthree", 0);
    press(&editor, "Vjd");
    CHECK(editor_is(&editor, "three", 0));
    // v and V switch between each other.
    start_with(&editor, "one\ntwo", 1);
    press(&editor, "vV");
    CHECK(editor.mode == MODE_VISUAL_LINE);
    press(&editor, "v");
    CHECK(editor.mode == MODE_VISUAL);
    press(&editor, "v");
    CHECK(editor.mode == MODE_NORMAL);
    // D in charwise visual mode takes the lines.
    start_with(&editor, "one\ntwo\nthree", 5);
    press(&editor, "vD");
    CHECK(editor_is(&editor, "one\nthree", 4));

    // c, case, r, J.
    start_with(&editor, "hello world", 0);
    press(&editor, "vecbye\x1b");
    CHECK(editor_is(&editor, "bye world", 2));
    start_with(&editor, "hello world", 0);
    press(&editor, "veU");
    CHECK(editor_is(&editor, "HELLO world", 0));
    press(&editor, "vlu");
    CHECK(editor_is(&editor, "heLLO world", 0));
    press(&editor, "v$~");
    CHECK(editor_is(&editor, "HEllo WORLD", 0));
    start_with(&editor, "hello world", 0);
    press(&editor, "verx");
    CHECK(editor_is(&editor, "xxxxx world", 0));
    start_with(&editor, "a\nb\nc", 0);
    press(&editor, "VjjJ");
    CHECK(editor.text.length == 5 && memcmp(editor.text.data, "a b c", 5) == 0);

    // p puts the register in place of the selection, which it then holds.
    start_with(&editor, "hello world", 6);
    press(&editor, "yiw");
    CHECK(yank_is(&editor, "world", false));
    press(&editor, "0vep");
    CHECK(editor_is(&editor, "world world", 4) && yank_is(&editor, "hello", false));
    start_with(&editor, "one\ntwo\nthree", 0);
    press(&editor, "yyjVp");
    CHECK(editor_is(&editor, "one\none\nthree", 4) && yank_is(&editor, "two\n", true));

    // I and A insert before and after the selection.
    start_with(&editor, "hello world", 6);
    press(&editor, "veA!\x1b");
    CHECK(editor_is(&editor, "hello world!", 11));
    press(&editor, "0veI<\x1b");
    CHECK(editor_is(&editor, "<hello world!", 0));

    // A text object becomes the selection.
    start_with(&editor, "say (hi there) now", 6);
    press(&editor, "vi(");
    CHECK(editor_selection(&editor, &start, &end) && start == 5 && end == 13);
    press(&editor, "a(");
    CHECK(editor_selection(&editor, &start, &end) && start == 4 && end == 14);
    press(&editor, "\x1b");

    // Ctrl-R does nothing in visual mode; Enter sends, leaving it.
    start_with(&editor, "abc", 0);
    press(&editor, "v\x12");
    CHECK(editor.mode == MODE_VISUAL && editor_is(&editor, "abc", 0));
    CHECK(press(&editor, "\r") == EDIT_SUBMIT && editor.mode == MODE_NORMAL);
    editor_free(&editor);
}

static void test_editor_objects(void)
{
    Editor editor;
    editor_init(&editor);

    // Words.
    start_with(&editor, "hello world", 7);
    press(&editor, "diw");
    CHECK(editor_is(&editor, "hello ", 5));
    start_with(&editor, "hello world", 1);
    press(&editor, "daw");
    CHECK(editor_is(&editor, "world", 0));
    // aw on the last word takes the space before it.
    start_with(&editor, "hello world", 8);
    press(&editor, "daw");
    CHECK(editor_is(&editor, "hello", 4));
    start_with(&editor, "a.b c", 0);
    press(&editor, "diW");
    CHECK(editor_is(&editor, " c", 0));
    start_with(&editor, "one two three", 0);
    press(&editor, "d3iw");
    CHECK(editor_is(&editor, " three", 0));
    start_with(&editor, "foo bar", 0);
    press(&editor, "ciwzz\x1b");
    CHECK(editor_is(&editor, "zz bar", 1));

    // Quotes: the pair around the cursor, or the first after it.
    start_with(&editor, "say \"hi there\" now", 6);
    press(&editor, "di\"");
    CHECK(editor_is(&editor, "say \"\" now", 5));
    start_with(&editor, "say \"hi there\" now", 6);
    press(&editor, "da\"");
    CHECK(editor_is(&editor, "say now", 4));
    start_with(&editor, "x = 'abc'", 0);
    press(&editor, "ci'Z\x1b");
    CHECK(editor_is(&editor, "x = 'Z'", 5));
    start_with(&editor, "a \"b\\\"c\" d", 3);
    press(&editor, "di\"");
    CHECK(editor_is(&editor, "a \"\" d", 3));
    start_with(&editor, "no quotes", 0);
    press(&editor, "di\"");
    CHECK(editor_is(&editor, "no quotes", 0));

    // Brackets, by either bracket or a letter, and nested with a count.
    start_with(&editor, "foo(bar, baz) end", 5);
    press(&editor, "di(");
    CHECK(editor_is(&editor, "foo() end", 4));
    start_with(&editor, "foo(bar, baz) end", 5);
    press(&editor, "da)");
    CHECK(editor_is(&editor, "foo end", 3));
    start_with(&editor, "foo(bar) x", 7);
    press(&editor, "cibx\x1b");
    CHECK(editor_is(&editor, "foo(x) x", 4));
    start_with(&editor, "(a (b) c)", 4);
    press(&editor, "d2i(");
    CHECK(editor_is(&editor, "()", 1));
    start_with(&editor, "x[1][2]", 5);
    press(&editor, "di]");
    CHECK(editor_is(&editor, "x[1][]", 5));
    start_with(&editor, "<a>", 1);
    press(&editor, "di>");
    CHECK(editor_is(&editor, "<>", 1));
    // A block on lines of its own keeps its bracket lines.
    start_with(&editor, "f {\n    a;\n    b;\n}", 9);
    press(&editor, "diB");
    CHECK(editor_is(&editor, "f {\n}", 4));
    start_with(&editor, "f {\n    a;\n}", 9);
    press(&editor, "ci{x\x1b");
    CHECK(editor_is(&editor, "f {\nx}", 4));

    // Paragraphs.
    start_with(&editor, "a\nb\n\nc", 0);
    press(&editor, "dap");
    CHECK(editor_is(&editor, "c", 0));
    start_with(&editor, "a\nb\n\nc", 2);
    press(&editor, "dip");
    CHECK(editor_is(&editor, "\nc", 0));
    // At the end, ap takes the blank lines before.
    start_with(&editor, "a\n\nc\nd", 4);
    press(&editor, "dap");
    CHECK(editor_is(&editor, "a", 0));

    // %, alone and with an operator.
    start_with(&editor, "if (a[1]) x", 0);
    press(&editor, "%");
    CHECK(editor.cursor == 8);
    press(&editor, "%");
    CHECK(editor.cursor == 3);
    press(&editor, "d%");
    CHECK(editor_is(&editor, "if  x", 3));
    start_with(&editor, "no brackets", 0);
    press(&editor, "%");
    CHECK(editor.cursor == 0);

    // gu gU g~, Y.
    start_with(&editor, "Hello World", 0);
    press(&editor, "gUiw");
    CHECK(editor_is(&editor, "HELLO World", 0));
    press(&editor, "guu");
    CHECK(editor_is(&editor, "hello world", 0));
    press(&editor, "wg~e");
    CHECK(editor_is(&editor, "hello WORLD", 6));
    press(&editor, "gUgU");
    CHECK(editor_is(&editor, "HELLO WORLD", 0));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello WORLD", 0));
    start_with(&editor, "hello world", 6);
    press(&editor, "Y");
    CHECK(editor_is(&editor, "hello world", 6) && yank_is(&editor, "world", false));
    editor_free(&editor);
}

static void test_editor_repeat(void)
{
    Editor editor;
    editor_init(&editor);

    // . repeats a change; a count takes the place of its count.
    start_with(&editor, "one two three four five", 0);
    press(&editor, "dw");
    press(&editor, ".");
    CHECK(editor_is(&editor, "three four five", 0));
    press(&editor, "2.");
    CHECK(editor_is(&editor, "five", 0));
    start_with(&editor, "a b c d e f", 0);
    press(&editor, "2dw.");
    CHECK(editor_is(&editor, "e f", 0));

    // An insert, with what was typed.
    start_with(&editor, "a\nb", 0);
    press(&editor, "A;\x1bj.");
    CHECK(editor_is(&editor, "a;\nb;", 4));
    start_with(&editor, "foo bar", 0);
    press(&editor, "ciwzz\x1bw.");
    CHECK(editor_is(&editor, "zz zz", 4));
    // A paste inside the insert is repeated too.
    start_with(&editor, "x", 0);
    press(&editor, "i");
    editor_paste(&editor, "AB", 2);
    press(&editor, "\x1b" "0.");
    CHECK(editor_is(&editor, "ABABx", 1));

    // Motions and undo are not changes; a visual change is not kept.
    start_with(&editor, "abcdef", 0);
    press(&editor, "xl.");
    CHECK(editor_is(&editor, "bdef", 1));
    press(&editor, "u.");
    CHECK(editor_is(&editor, "bdef", 1));
    press(&editor, "0vld.");
    CHECK(editor_is(&editor, "f", 0));
    // One . is one undo step.
    start_with(&editor, "one two three", 0);
    press(&editor, "cwX\x1bw.u");
    CHECK(editor_is(&editor, "X two three", 2));
    editor_free(&editor);
}

static void test_editor(void)
{
    Editor editor;
    editor_init(&editor);
    CHECK(editor.mode == MODE_INSERT);
    CHECK(press(&editor, "hello world") == EDIT_NONE);
    CHECK(editor_is(&editor, "hello world", 11));
    press(&editor, "\x1b");
    CHECK(editor.mode == MODE_NORMAL);
    CHECK(editor_is(&editor, "hello world", 10));
    press(&editor, "0dw");
    CHECK(editor_is(&editor, "world", 0));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello world", 0));
    press(&editor, "\x12");
    CHECK(editor_is(&editor, "world", 0));
    CHECK(press(&editor, "\r") == EDIT_SUBMIT);

    // cw changes to the end of the word; the insert is one undo step.
    start_with(&editor, "hello world", 0);
    press(&editor, "cwbye\x1b");
    CHECK(editor_is(&editor, "bye world", 2));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello world", 0));

    // dw on the last word of a line stops at the line break.
    start_with(&editor, "one two\nthree", 4);
    press(&editor, "dw");
    CHECK(editor_is(&editor, "one \nthree", 3));

    // Lines: dd, yyp, cc, and dd on the last line.
    start_with(&editor, "a\nb\nc", 2);
    press(&editor, "dd");
    CHECK(editor_is(&editor, "a\nc", 2));
    press(&editor, "yyp");
    CHECK(editor_is(&editor, "a\nc\nc", 4));
    press(&editor, "dd");
    CHECK(editor_is(&editor, "a\nc", 2));
    press(&editor, "kccx\x1b");
    CHECK(editor_is(&editor, "x\nc", 0));
    press(&editor, "2dd");
    CHECK(editor_is(&editor, "", 0));

    // f t ; , and an operator with t.
    start_with(&editor, "a,b,c", 0);
    press(&editor, "f,");
    CHECK(editor.cursor == 1);
    press(&editor, ";");
    CHECK(editor.cursor == 3);
    press(&editor, ",");
    CHECK(editor.cursor == 1);
    press(&editor, "0dt,");
    CHECK(editor_is(&editor, ",b,c", 0));
    press(&editor, "df,");
    CHECK(editor_is(&editor, "c", 0));
    // t right before its target does not move; ; then looks past it.
    start_with(&editor, "a,b,c", 0);
    press(&editor, "t,");
    CHECK(editor.cursor == 0);
    press(&editor, ";");
    CHECK(editor.cursor == 2);

    // x X D C r ~ J with counts.
    start_with(&editor, "abcdef", 1);
    press(&editor, "3x");
    CHECK(editor_is(&editor, "aef", 1));
    press(&editor, "X");
    CHECK(editor_is(&editor, "ef", 0));
    press(&editor, "D");
    CHECK(editor_is(&editor, "", 0));
    start_with(&editor, "abc def", 4);
    press(&editor, "Cxyz\x1b");
    CHECK(editor_is(&editor, "abc xyz", 6));
    press(&editor, "02rQ");
    CHECK(editor_is(&editor, "QQc xyz", 1));
    press(&editor, "0~~");
    CHECK(editor_is(&editor, "qqc xyz", 2));
    start_with(&editor, "one\n   two", 0);
    press(&editor, "J");
    CHECK(editor_is(&editor, "one two", 3));

    // Words with punctuation; e and b; W skips punctuation.
    start_with(&editor, "foo.bar baz", 0);
    press(&editor, "w");
    CHECK(editor.cursor == 3);
    press(&editor, "w");
    CHECK(editor.cursor == 4);
    press(&editor, "e");
    CHECK(editor.cursor == 6);
    press(&editor, "b");
    CHECK(editor.cursor == 4);
    press(&editor, "0W");
    CHECK(editor.cursor == 8);
    press(&editor, "$");
    CHECK(editor.cursor == 10);
    press(&editor, "^");
    CHECK(editor.cursor == 0);

    // j and k keep the column, even across a shorter line.
    start_with(&editor, "abcdef\nab\nabcdef", 4);
    press(&editor, "j");
    CHECK(editor.cursor == 8);
    press(&editor, "j");
    CHECK(editor.cursor == 14);
    press(&editor, "gg");
    CHECK(editor.cursor == 0);
    press(&editor, "G");
    CHECK(editor.cursor == 10);

    // o O a A I i and a new line with Ctrl-J.
    start_with(&editor, "mid", 1);
    press(&editor, "oend\x1bOtop\x1b");
    CHECK(editor_is(&editor, "mid\ntop\nend", 6));
    press(&editor, "ggA!\x1bI> \x1b");
    CHECK(editor_is(&editor, "> mid!\ntop\nend", 1));
    press(&editor, "a\nx\x1b");
    CHECK(editor_is(&editor, "> \nxmid!\ntop\nend", 3));

    // Multibyte characters move and delete whole.
    start_with(&editor, "h\xc3\xa9llo", 0);
    press(&editor, "lx");
    CHECK(editor_is(&editor, "hllo", 1));
    press(&editor, "i\xe2\x86\x92\x1b");
    CHECK(editor_is(&editor, "h\xe2\x86\x92llo", 1));

    // P puts before; p after; yw yanks without moving the text.
    start_with(&editor, "ab cd", 0);
    press(&editor, "ywwP");
    CHECK(editor_is(&editor, "ab ab cd", 5));
    press(&editor, "$p");
    CHECK(editor_is(&editor, "ab ab cdab ", 10));

    // Paste turns CR LF into LF; insert-mode Backspace and Ctrl-W.
    editor_clear(&editor);
    const char pasted[] = "x\r\ny\rz";
    editor_paste(&editor, pasted, strlen(pasted));
    CHECK(editor_is(&editor, "x\ny\nz", strlen("x\ny\nz")));
    press(&editor, " two words");
    Key control_w = {.kind = KEY_CONTROL, .letter = 'w'};
    CHECK(editor_key(&editor, &control_w) == EDIT_NONE);
    CHECK(editor_is(&editor, "x\ny\nz two ", strlen("x\ny\nz two ")));
    Key backspace = {.kind = KEY_BACKSPACE};
    CHECK(editor_key(&editor, &backspace) == EDIT_NONE);
    CHECK(editor_is(&editor, "x\ny\nz two", strlen("x\ny\nz two")));

    // Undo walks back through steps; redo walks forward.
    start_with(&editor, "abc", 0);
    press(&editor, "xxx");
    CHECK(editor_is(&editor, "", 0));
    press(&editor, "uu");
    CHECK(editor_is(&editor, "bc", 0));
    press(&editor, "\x12");
    CHECK(editor_is(&editor, "c", 0));

    // A completion replaces the word in one step, and undo takes it back.
    start_with(&editor, "/th", 0);
    press(&editor, "A");
    editor_replace(&editor, 0, strlen("/th"), "/theme ", strlen("/theme "));
    CHECK(editor_is(&editor, "/theme ", strlen("/theme ")));
    CHECK(editor.mode == MODE_INSERT);
    press(&editor, "\x1b" "u");
    CHECK(editor.text.length == strlen("/th") && memcmp(editor.text.data, "/th", strlen("/th")) == 0);

    editor_free(&editor);
}

static bool offers(const Completion *completion, const char *text)
{
    for (int i = 0; i < completion->count; i++) {
        if (strcmp(completion->items[i].text, text) == 0) {
            return true;
        }
    }
    return false;
}

static ModelList test_models;

static void complete_text(const char *text, Completion *completion)
{
    complete(text, strlen(text), strlen(text), &test_models, "gpt-6-luna", ".", completion);
}

static void test_models_list(void)
{
    // Hidden models are left out; "none" is added and "ultra" dropped.
    const char *answer = "{\"models\":["
                         "{\"slug\":\"gpt-6-luna\",\"visibility\":\"list\",\"context_window\":272000,"
                         "\"supported_reasoning_levels\":"
                         "[{\"effort\":\"low\",\"description\":\"x\"},{\"effort\":\"high\"},{\"effort\":\"ultra\"}]},"
                         "{\"slug\":\"secret\",\"visibility\":\"hide\"},"
                         "{\"slug\":\"Bad Name\",\"visibility\":\"list\"},"
                         "{\"slug\":\"gpt-6.1-sol\",\"visibility\":\"list\",\"supported_reasoning_levels\":"
                         "[{\"effort\":\"medium\"},{\"effort\":\"max\"}]}]}";
    ModelList *list = malloc(sizeof *list);
    CHECK(list != nullptr);
    CHECK(models_parse(answer, strlen(answer), list));
    CHECK(list->count == 2);
    CHECK(strcmp(list->items[0].slug, "gpt-6-luna") == 0 && list->items[0].effort_count == 3);
    CHECK(strcmp(list->items[0].efforts[0], "none") == 0 && strcmp(list->items[0].efforts[2], "high") == 0);
    CHECK(strcmp(list->items[1].efforts[2], "max") == 0);
    CHECK(list->items[0].context_window == 272000 && list->items[1].context_window == 0);
    CHECK(models_find(list, "gpt-6.1-sol") == &list->items[1] && models_find(list, "gpt-7") == nullptr);
    const char *empty = "{\"error\":\"nope\"}";
    CHECK(!models_parse(empty, strlen(empty), list));

    // The cache: none at first, then what was saved, until it is a day old.
    ModelList *loaded = malloc(sizeof *loaded);
    CHECK(loaded != nullptr);
    CHECK(models_stale());
    CHECK(!models_load(loaded) && loaded->count == 0);
    CHECK(models_parse(answer, strlen(answer), list));
    CHECK(models_save(list));
    CHECK(!models_stale());
    CHECK(models_load(loaded) && loaded->count == 2);
    CHECK(memcmp(loaded, list, sizeof *list) == 0);
    test_models = *loaded;
    free(loaded);
    free(list);
}

static void test_complete(void)
{
    Completion *completion = malloc(sizeof *completion);
    CHECK(completion != nullptr);
    // Commands: all of them for "/", those that fit a prefix after that.
    complete_text("/", completion);
    int total_commands = 0;
    while (total_commands < max_candidates && command_at((size_t)total_commands)) total_commands++;
    CHECK(completion->count == total_commands && completion->start == 0);
    complete_text("/th", completion);
    CHECK(completion->count == 1 && strcmp(completion->items[0].text, "/theme ") == 0);
    CHECK(strcmp(completion->items[0].label, "/theme NAME") == 0 && completion->items[0].final);
    complete_text("/qui", completion);
    CHECK(completion->count == 1 && strcmp(completion->items[0].text, "/quit") == 0);
    complete_text("/queue", completion);
    CHECK(completion->count == 1 && offers(completion, "/queue "));
    // Not a command, not at the end, or more than one line: nothing.
    complete_text("hello", completion);
    CHECK(completion->count == 0);
    complete("/th", 3, 1, &test_models, "gpt-6-luna", ".", completion);
    CHECK(completion->count == 0);
    complete_text("/theme\nx", completion);
    CHECK(completion->count == 0);

    // Arguments: themes, models, effort levels.
    complete_text("/theme ", completion);
    CHECK(completion->count == 1 && offers(completion, "phi") && completion->start == strlen("/theme "));
    // Effort levels are those of the model in use.
    complete_text("/effort ", completion);
    CHECK(completion->count == 3 && offers(completion, "none") && offers(completion, "high"));
    complete("/effort m", strlen("/effort m"), strlen("/effort m"), &test_models, "gpt-6.1-sol", ".", completion);
    CHECK(completion->count == 2 && offers(completion, "medium") && offers(completion, "max"));
    complete("/effort ", strlen("/effort "), strlen("/effort "), &test_models, "unknown", ".", completion);
    CHECK(completion->count == 0);
    complete_text("/model gpt-6", completion);
    CHECK(completion->count == 2 && offers(completion, "gpt-6.1-sol"));
    complete_text("/model nope", completion);
    CHECK(completion->count == 0);

    // Image paths: folders and images, sorted; other files are left out.
    char folder[600];
    snprintf(folder, sizeof folder, "%s/pictures", test_directory);
    CHECK(mkdir(folder, 0700) == 0);
    char path[700];
    snprintf(path, sizeof path, "%s/sub", folder);
    CHECK(mkdir(path, 0700) == 0);
    const char *files[] = {"b.PNG", "a.jpg", "notes.txt", ".hidden.png"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", folder, files[i]);
        FILE *file = fopen(path, "w");
        CHECK(file != nullptr);
        fclose(file);
    }
    char typed[800];
    snprintf(typed, sizeof typed, "/image %s/", folder);
    complete_text(typed, completion);
    CHECK(completion->count == 3);
    snprintf(path, sizeof path, "%s/a.jpg", folder);
    CHECK(strcmp(completion->items[0].text, path) == 0 && completion->items[0].final);
    snprintf(path, sizeof path, "%s/sub/", folder);
    CHECK(strcmp(completion->items[2].text, path) == 0 && !completion->items[2].final);
    CHECK(strcmp(completion->items[2].label, "sub/") == 0);
    snprintf(typed, sizeof typed, "/image %s/.", folder);
    complete_text(typed, completion);
    CHECK(completion->count == 1);
    const char mention[] = "please read\n@not";
    complete(mention, strlen(mention), strlen(mention), &test_models, "test", folder, completion);
    CHECK(completion->count == 1 && offers(completion, "notes.txt"));
    CHECK(completion->start == strlen("please read\n@"));
    complete_text("me@example.com", completion);
    CHECK(completion->count == 0);

    CHECK(known_command_length("/theme dusk", strlen("/theme dusk")) == strlen("/theme"));
    CHECK(known_command_length("/quit", strlen("/quit")) == strlen("/quit"));
    CHECK(known_command_length("/themes", strlen("/themes")) == 0);
    CHECK(known_command_length("/", 1) == 0);
    free(completion);
}

int main(int argc, char **argv)
{
    // Background jobs start their watcher from this same program.
    if (argc == 3 && strcmp(argv[1], "job") == 0) {
        return job_main(argv[2]);
    }
    if (argc == 3 && strcmp(argv[1], "run") == 0) {
        return runner_main(argv[2]);
    }
    CHECK(screen_use_unicode_widths());
    test_base64url();
    test_buf_limit();
    test_partial_lines();
    test_url_encode();
    test_json_write();
    test_json_parse();
    test_json_read();
    test_http();
    test_sse();
    test_tls_groups();
    test_http_sink();
    make_test_directory();
    test_chat();
    test_branch_and_steer();
    test_runner_lifetime();
    test_tools();
    test_patch();
    test_jobs();
    test_local_replay();
    test_images();
    test_saved_request();
    test_video_context();
    test_theme();
    test_motion();
    test_theme_effects();
    test_prompt_publication();
    test_events();
    test_chat_refresh();
    test_history_index();
    test_runs_and_list();
    test_chat_states();
    test_transcript();
    test_job_blocks();
    test_screen();
    test_palette();
    test_layout_theme();
    test_keys();
    test_editor();
    test_rc();
    test_board();
    test_bindings();
    test_editor_block_and_replace();
    test_editor_visual();
    test_editor_objects();
    test_editor_repeat();
    test_models_list();
    test_complete();
    if (failures > 0) {
        fprintf(stderr, "%d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
