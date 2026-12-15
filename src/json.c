#include "json.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

constexpr int max_depth = 128;
constexpr size_t max_text_bytes = 0xffffffffu;

// ---- Writing ----------------------------------------------------------

// Returns the length of the valid UTF-8 sequence at text[0], or 0 if the
// bytes there are not valid UTF-8 (overlong, surrogate, out of range or cut off).
static size_t utf8_sequence_length(const unsigned char *text, size_t available)
{
    unsigned char first = text[0];
    if (first < 0x80) {
        return 1;
    }
    size_t length = 0;
    unsigned minimum = 0;
    unsigned value = 0;
    if (first >= 0xc2 && first <= 0xdf) {
        length = 2;
        minimum = 0x80;
        value = first & 0x1f;
    } else if (first >= 0xe0 && first <= 0xef) {
        length = 3;
        minimum = 0x800;
        value = first & 0x0f;
    } else if (first >= 0xf0 && first <= 0xf4) {
        length = 4;
        minimum = 0x10000;
        value = first & 0x07;
    } else {
        return 0;
    }
    if (available < length) {
        return 0;
    }
    for (size_t i = 1; i < length; i++) {
        if ((text[i] & 0xc0) != 0x80) {
            return 0;
        }
        value = (value << 6) | (text[i] & 0x3f);
    }
    if (value < minimum || value > 0x10ffff) {
        return 0;
    }
    if (value >= 0xd800 && value <= 0xdfff) {
        return 0;
    }
    return length;
}

bool json_append_string(Buf *out, const char *text, size_t length)
{
    static const char hex[] = "0123456789abcdef";
    static const char replacement[] = "\xef\xbf\xbd";
    if (!buf_append(out, "\"", 1)) {
        return false;
    }
    const unsigned char *bytes = (const unsigned char *)text;
    size_t i = 0;
    while (i < length) {
        unsigned char byte = bytes[i];
        if (byte == '"') {
            if (!buf_append(out, "\\\"", 2)) {
                return false;
            }
            i++;
            continue;
        }
        if (byte == '\\') {
            if (!buf_append(out, "\\\\", 2)) {
                return false;
            }
            i++;
            continue;
        }
        if (byte == '\n') {
            if (!buf_append(out, "\\n", 2)) {
                return false;
            }
            i++;
            continue;
        }
        if (byte == '\r') {
            if (!buf_append(out, "\\r", 2)) {
                return false;
            }
            i++;
            continue;
        }
        if (byte == '\t') {
            if (!buf_append(out, "\\t", 2)) {
                return false;
            }
            i++;
            continue;
        }
        if (byte < 0x20 || byte == 0x7f) {
            char escaped[6] = {'\\', 'u', '0', '0', hex[byte >> 4], hex[byte & 15]};
            if (!buf_append(out, escaped, sizeof escaped)) {
                return false;
            }
            i++;
            continue;
        }
        size_t sequence = utf8_sequence_length(bytes + i, length - i);
        if (sequence == 0) {
            if (!buf_append(out, replacement, 3)) {
                return false;
            }
            i++;
            continue;
        }
        if (!buf_append(out, bytes + i, sequence)) {
            return false;
        }
        i += sequence;
    }
    return buf_append(out, "\"", 1);
}

// ---- Parsing ----------------------------------------------------------

// The parser runs twice: once with tokens == nullptr to count them, then
// again to fill an array of exactly that size.
typedef struct {
    const char *text;
    size_t length;
    size_t position;
    JsonToken *tokens;
    unsigned count;
    int depth;
    const char *error;
} Parser;

static void skip_whitespace(Parser *parser)
{
    while (parser->position < parser->length) {
        char character = parser->text[parser->position];
        if (character != ' ' && character != '\t' && character != '\n' && character != '\r') {
            return;
        }
        parser->position++;
    }
}

static unsigned add_token(Parser *parser, JsonType type, size_t start)
{
    unsigned index = parser->count;
    if (parser->tokens != nullptr) {
        parser->tokens[index].type = type;
        parser->tokens[index].start = (unsigned)start;
        parser->tokens[index].end = (unsigned)start;
        parser->tokens[index].next = index + 1;
    }
    parser->count++;
    return index;
}

static void finish_token(Parser *parser, unsigned index, size_t end)
{
    if (parser->tokens != nullptr) {
        parser->tokens[index].end = (unsigned)end;
        parser->tokens[index].next = parser->count;
    }
}

static bool is_hex(char character)
{
    if (character >= '0' && character <= '9') {
        return true;
    }
    if (character >= 'a' && character <= 'f') {
        return true;
    }
    if (character >= 'A' && character <= 'F') {
        return true;
    }
    return false;
}

static bool parse_value(Parser *parser);

static bool parse_string(Parser *parser)
{
    // The caller has checked the opening quote.
    parser->position++;
    unsigned index = add_token(parser, JSON_STRING, parser->position);
    while (parser->position < parser->length) {
        unsigned char character = (unsigned char)parser->text[parser->position];
        if (character == '"') {
            finish_token(parser, index, parser->position);
            parser->position++;
            return true;
        }
        if (character < 0x20) {
            parser->error = "control character in string";
            return false;
        }
        if (character != '\\') {
            parser->position++;
            continue;
        }
        if (parser->position + 1 >= parser->length) {
            break;
        }
        char escape = parser->text[parser->position + 1];
        bool simple = escape == '"' || escape == '\\' || escape == '/' || escape == 'b' || escape == 'f' ||
                      escape == 'n' || escape == 'r' || escape == 't';
        if (simple) {
            parser->position += 2;
            continue;
        }
        if (escape != 'u') {
            parser->error = "invalid escape in string";
            return false;
        }
        if (parser->position + 6 > parser->length) {
            break;
        }
        for (size_t i = 2; i < 6; i++) {
            if (!is_hex(parser->text[parser->position + i])) {
                parser->error = "invalid \\u escape in string";
                return false;
            }
        }
        parser->position += 6;
    }
    parser->error = "unterminated string";
    return false;
}

static bool parse_digits(Parser *parser)
{
    size_t start = parser->position;
    while (parser->position < parser->length) {
        char character = parser->text[parser->position];
        if (character < '0' || character > '9') {
            break;
        }
        parser->position++;
    }
    return parser->position > start;
}

static bool parse_number(Parser *parser)
{
    size_t start = parser->position;
    unsigned index = add_token(parser, JSON_NUMBER, start);
    if (parser->text[parser->position] == '-') {
        parser->position++;
    }
    if (parser->position < parser->length && parser->text[parser->position] == '0') {
        parser->position++;
    } else if (!parse_digits(parser)) {
        parser->error = "invalid number";
        return false;
    }
    if (parser->position < parser->length && parser->text[parser->position] == '.') {
        parser->position++;
        if (!parse_digits(parser)) {
            parser->error = "invalid number fraction";
            return false;
        }
    }
    if (parser->position < parser->length &&
        (parser->text[parser->position] == 'e' || parser->text[parser->position] == 'E')) {
        parser->position++;
        if (parser->position < parser->length &&
            (parser->text[parser->position] == '+' || parser->text[parser->position] == '-')) {
            parser->position++;
        }
        if (!parse_digits(parser)) {
            parser->error = "invalid number exponent";
            return false;
        }
    }
    finish_token(parser, index, parser->position);
    return true;
}

static bool parse_literal(Parser *parser, const char *word, JsonType type)
{
    size_t word_length = strlen(word);
    if (parser->length - parser->position < word_length ||
        memcmp(parser->text + parser->position, word, word_length) != 0) {
        parser->error = "invalid literal";
        return false;
    }
    unsigned index = add_token(parser, type, parser->position);
    parser->position += word_length;
    finish_token(parser, index, parser->position);
    return true;
}

static bool parse_array(Parser *parser)
{
    unsigned index = add_token(parser, JSON_ARRAY, parser->position);
    parser->position++;
    skip_whitespace(parser);
    if (parser->position < parser->length && parser->text[parser->position] == ']') {
        parser->position++;
        finish_token(parser, index, parser->position);
        return true;
    }
    while (true) {
        if (!parse_value(parser)) {
            return false;
        }
        skip_whitespace(parser);
        if (parser->position >= parser->length) {
            parser->error = "unterminated array";
            return false;
        }
        char character = parser->text[parser->position];
        parser->position++;
        if (character == ']') {
            finish_token(parser, index, parser->position);
            return true;
        }
        if (character != ',') {
            parser->error = "expected , or ] in array";
            return false;
        }
    }
}

static bool parse_object(Parser *parser)
{
    unsigned index = add_token(parser, JSON_OBJECT, parser->position);
    parser->position++;
    skip_whitespace(parser);
    if (parser->position < parser->length && parser->text[parser->position] == '}') {
        parser->position++;
        finish_token(parser, index, parser->position);
        return true;
    }
    while (true) {
        skip_whitespace(parser);
        if (parser->position >= parser->length || parser->text[parser->position] != '"') {
            parser->error = "expected string key in object";
            return false;
        }
        if (!parse_string(parser)) {
            return false;
        }
        skip_whitespace(parser);
        if (parser->position >= parser->length || parser->text[parser->position] != ':') {
            parser->error = "expected : in object";
            return false;
        }
        parser->position++;
        if (!parse_value(parser)) {
            return false;
        }
        skip_whitespace(parser);
        if (parser->position >= parser->length) {
            parser->error = "unterminated object";
            return false;
        }
        char character = parser->text[parser->position];
        parser->position++;
        if (character == '}') {
            finish_token(parser, index, parser->position);
            return true;
        }
        if (character != ',') {
            parser->error = "expected , or } in object";
            return false;
        }
    }
}

static bool parse_value(Parser *parser)
{
    skip_whitespace(parser);
    if (parser->position >= parser->length) {
        parser->error = "unexpected end of input";
        return false;
    }
    char character = parser->text[parser->position];
    if (character == '"') {
        return parse_string(parser);
    }
    if (character == '-' || (character >= '0' && character <= '9')) {
        return parse_number(parser);
    }
    if (character == 't') {
        return parse_literal(parser, "true", JSON_BOOL);
    }
    if (character == 'f') {
        return parse_literal(parser, "false", JSON_BOOL);
    }
    if (character == 'n') {
        return parse_literal(parser, "null", JSON_NULL);
    }
    if (character != '[' && character != '{') {
        parser->error = "unexpected character";
        return false;
    }
    if (parser->depth >= max_depth) {
        parser->error = "nested too deeply";
        return false;
    }
    parser->depth++;
    bool ok = false;
    if (character == '[') {
        ok = parse_array(parser);
    } else {
        ok = parse_object(parser);
    }
    parser->depth--;
    return ok;
}

static bool run_parser(Parser *parser)
{
    if (!parse_value(parser)) {
        return false;
    }
    skip_whitespace(parser);
    if (parser->position != parser->length) {
        parser->error = "unexpected text after the value";
        return false;
    }
    return true;
}

bool json_parse(const char *text, size_t length, JsonDoc *doc)
{
    doc->text = text;
    doc->tokens = nullptr;
    doc->count = 0;
    if (length > max_text_bytes) {
        report("JSON text of %zu bytes is too large", length);
        return false;
    }
    Parser counting = {text, length, 0, nullptr, 0, 0, nullptr};
    if (!run_parser(&counting)) {
        report("invalid JSON at byte %zu: %s", counting.position, counting.error);
        return false;
    }
    JsonToken *tokens = calloc(counting.count, sizeof *tokens);
    if (tokens == nullptr) {
        report("out of memory for %u JSON tokens", counting.count);
        return false;
    }
    Parser filling = {text, length, 0, tokens, 0, 0, nullptr};
    if (!run_parser(&filling) || filling.count != counting.count) {
        // Both passes read the same bytes, so this means a parser bug.
        report("JSON parser disagreed with itself");
        free(tokens);
        return false;
    }
    doc->tokens = tokens;
    doc->count = filling.count;
    return true;
}

void json_free(JsonDoc *doc)
{
    free(doc->tokens);
    doc->tokens = nullptr;
    doc->count = 0;
}

// ---- Reading values ---------------------------------------------------

static int hex_value(char character)
{
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    return character - 'A' + 10;
}

static unsigned read_hex4(const char *text)
{
    unsigned value = 0;
    for (int i = 0; i < 4; i++) {
        value = (value << 4) | (unsigned)hex_value(text[i]);
    }
    return value;
}

static bool append_code_point(Buf *out, unsigned value)
{
    unsigned char bytes[4];
    size_t length = 0;
    if (value < 0x80) {
        bytes[0] = (unsigned char)value;
        length = 1;
    } else if (value < 0x800) {
        bytes[0] = (unsigned char)(0xc0 | (value >> 6));
        bytes[1] = (unsigned char)(0x80 | (value & 0x3f));
        length = 2;
    } else if (value < 0x10000) {
        bytes[0] = (unsigned char)(0xe0 | (value >> 12));
        bytes[1] = (unsigned char)(0x80 | ((value >> 6) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | (value & 0x3f));
        length = 3;
    } else {
        bytes[0] = (unsigned char)(0xf0 | (value >> 18));
        bytes[1] = (unsigned char)(0x80 | ((value >> 12) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | ((value >> 6) & 0x3f));
        bytes[3] = (unsigned char)(0x80 | (value & 0x3f));
        length = 4;
    }
    return buf_append(out, bytes, length);
}

// Unescapes raw string bytes the parser has already validated.
static bool unescape(const char *raw, size_t length, Buf *out)
{
    size_t i = 0;
    while (i < length) {
        if (raw[i] != '\\') {
            size_t run = i;
            while (run < length && raw[run] != '\\') {
                run++;
            }
            if (!buf_append(out, raw + i, run - i)) {
                return false;
            }
            i = run;
            continue;
        }
        char escape = raw[i + 1];
        char simple = '\0';
        switch (escape) {
        case '"':
            simple = '"';
            break;
        case '\\':
            simple = '\\';
            break;
        case '/':
            simple = '/';
            break;
        case 'b':
            simple = '\b';
            break;
        case 'f':
            simple = '\f';
            break;
        case 'n':
            simple = '\n';
            break;
        case 'r':
            simple = '\r';
            break;
        case 't':
            simple = '\t';
            break;
        default:
            break;
        }
        if (simple != '\0') {
            if (!buf_append(out, &simple, 1)) {
                return false;
            }
            i += 2;
            continue;
        }
        // A \u escape, possibly the first half of a surrogate pair.
        unsigned value = read_hex4(raw + i + 2);
        i += 6;
        bool high_surrogate = value >= 0xd800 && value <= 0xdbff;
        bool pair_follows = i + 6 <= length && raw[i] == '\\' && raw[i + 1] == 'u';
        if (high_surrogate && pair_follows) {
            unsigned low = read_hex4(raw + i + 2);
            if (low >= 0xdc00 && low <= 0xdfff) {
                value = 0x10000 + ((value - 0xd800) << 10) + (low - 0xdc00);
                i += 6;
            }
        }
        if (value >= 0xd800 && value <= 0xdfff) {
            // A lone surrogate cannot be UTF-8.
            value = 0xfffd;
        }
        if (!append_code_point(out, value)) {
            return false;
        }
    }
    return true;
}

int json_get(const JsonDoc *doc, int object_index, const char *key)
{
    if (object_index < 0 || (unsigned)object_index >= doc->count) {
        return -1;
    }
    const JsonToken *object = &doc->tokens[object_index];
    if (object->type != JSON_OBJECT) {
        return -1;
    }
    unsigned index = (unsigned)object_index + 1;
    while (index < object->next) {
        unsigned value_index = index + 1;
        if (json_string_is(doc, (int)index, key)) {
            return (int)value_index;
        }
        index = doc->tokens[value_index].next;
    }
    return -1;
}

bool json_string_is(const JsonDoc *doc, int index, const char *text)
{
    if (index < 0 || (unsigned)index >= doc->count) {
        return false;
    }
    const JsonToken *token = &doc->tokens[index];
    if (token->type != JSON_STRING) {
        return false;
    }
    const char *raw = doc->text + token->start;
    size_t raw_length = token->end - token->start;
    if (memchr(raw, '\\', raw_length) == nullptr) {
        size_t text_length = strlen(text);
        return raw_length == text_length && memcmp(raw, text, raw_length) == 0;
    }
    Buf decoded;
    buf_init(&decoded, raw_length);
    bool equal = false;
    if (unescape(raw, raw_length, &decoded)) {
        size_t text_length = strlen(text);
        equal = decoded.length == text_length && memcmp(decoded.data, text, text_length) == 0;
    }
    buf_free(&decoded);
    return equal;
}

bool json_string_value(const JsonDoc *doc, int index, Buf *out)
{
    if (index < 0 || (unsigned)index >= doc->count || doc->tokens[index].type != JSON_STRING) {
        report("expected a JSON string");
        return false;
    }
    const JsonToken *token = &doc->tokens[index];
    if (token->start == token->end) {
        return buf_append(out, "", 0);
    }
    return unescape(doc->text + token->start, token->end - token->start, out);
}

bool json_integer_value(const JsonDoc *doc, int index, long long *out)
{
    if (index < 0 || (unsigned)index >= doc->count || doc->tokens[index].type != JSON_NUMBER) {
        report("expected a JSON number");
        return false;
    }
    const JsonToken *token = &doc->tokens[index];
    char digits[32];
    size_t length = token->end - token->start;
    if (length >= sizeof digits) {
        report("JSON number is too long");
        return false;
    }
    memcpy(digits, doc->text + token->start, length);
    digits[length] = '\0';
    char *end = nullptr;
    errno = 0;
    long long value = strtoll(digits, &end, 10);
    if (errno != 0 || *end != '\0') {
        report("JSON number %s is not an integer that fits", digits);
        return false;
    }
    *out = value;
    return true;
}

bool json_raw(const JsonDoc *doc, int index, const char **out, size_t *out_length)
{
    if (index < 0 || (unsigned)index >= doc->count) {
        report("expected a JSON value");
        return false;
    }
    const JsonToken *token = &doc->tokens[index];
    size_t start = token->start;
    size_t end = token->end;
    if (token->type == JSON_STRING) {
        // String tokens exclude their quotes; the quotes are always there.
        start--;
        end++;
    }
    *out = doc->text + start;
    *out_length = end - start;
    return true;
}
