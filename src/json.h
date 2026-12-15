// JSON without a tree.
//
// Writing: callers append structure ({, ", :, ,) to a Buf themselves and use
// json_append_string for every string, which escapes it and replaces invalid
// UTF-8 with U+FFFD so the server never rejects a request over bad bytes.
//
// Reading: json_parse checks the whole text strictly and produces a flat
// array of tokens in document order. Token 0 is the root. The first child of
// a container is the token right after it, and `next` skips a whole subtree,
// so walking siblings is cheap. Object children alternate key, value.
#pragma once

#include "util.h"

typedef enum {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUMBER,
    JSON_STRING,
    JSON_ARRAY,
    JSON_OBJECT,
} JsonType;

typedef struct {
    JsonType type;
    // For strings: the raw bytes between the quotes, still escaped.
    // For everything else: the whole value, brackets included.
    unsigned start;
    unsigned end;
    // Index of the first token after this value and everything inside it.
    unsigned next;
} JsonToken;

typedef struct {
    const char *text;
    JsonToken *tokens;
    unsigned count;
} JsonDoc;

// Appends text as a quoted, escaped JSON string.
[[nodiscard]] bool json_append_string(Buf *out, const char *text, size_t length);

// Parses text, which must stay alive and unchanged while doc is used. On
// failure, reports the position and leaves doc empty.
[[nodiscard]] bool json_parse(const char *text, size_t length, JsonDoc *doc);
void json_free(JsonDoc *doc);

// Returns the token index of key's value in the object at index, or -1 if
// the key is missing or index is not an object.
int json_get(const JsonDoc *doc, int object_index, const char *key);
// True if the token at index is a string equal to text.
bool json_string_is(const JsonDoc *doc, int index, const char *text);
// Appends the unescaped value of the string at index. Fails if it is not a string.
[[nodiscard]] bool json_string_value(const JsonDoc *doc, int index, Buf *out);
// Gives the exact source bytes of the value at index, quotes included for
// strings. Fails if index is out of range.
[[nodiscard]] bool json_raw(const JsonDoc *doc, int index, const char **out, size_t *out_length);
// Reads an integer number. Fails if it is not an integer that fits.
[[nodiscard]] bool json_integer_value(const JsonDoc *doc, int index, long long *out);
