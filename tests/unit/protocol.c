#include "test.h"
#include "http.h"
#include "json.h"
#include "sse.h"
#include "tls.h"

// ---- util ---------------------------------------------------------------

void test_base64url(void)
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

void test_buf_limit(void)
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

void test_partial_lines(void)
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

void test_url_encode(void)
{
    Buf out;
    buf_init(&out, 256);
    CHECK(url_encode(&out, "a b&c=d/é~_.-"));
    CHECK(text_is(&out, "a%20b%26c%3Dd%2F%C3%A9~_.-"));
    buf_free(&out);
}

// ---- json ---------------------------------------------------------------

void test_json_write(void)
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

void test_json_parse(void)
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

void test_json_read(void)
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

void test_http(void)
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

void test_sse(void)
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

void test_tls_groups(void)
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

void test_http_sink(void)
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
