#include "keys.h"

#include <string.h>

constexpr size_t max_paste_bytes = 16 * 1024 * 1024;
static const char paste_end[] = "\x1b[201~";

void keys_init(KeyDecoder *decoder)
{
    decoder->pending_length = 0;
    decoder->in_paste = false;
    decoder->dropping_paste = false;
    decoder->paste_end_bytes = 0;
    buf_init(&decoder->paste, max_paste_bytes + sizeof paste_end - 1);
}

void keys_free(KeyDecoder *decoder)
{
    buf_free(&decoder->paste);
}

typedef enum {
    DECODE_KEY,
    DECODE_INCOMPLETE,
    DECODE_SKIP,
    DECODE_PASTE_START,
} DecodeResult;

static Key simple_key(KeyKind kind)
{
    Key key = {.kind = kind};
    return key;
}

// Decodes one UTF-8 character. Returns its length, 0 if more bytes are
// needed, or 1 with U+FFFD for bytes that cannot start or form one.
static size_t decode_utf8(const unsigned char *bytes, size_t length, uint32_t *out)
{
    unsigned char first = bytes[0];
    size_t needed = 0;
    uint32_t value = 0;
    if (first < 0x80) {
        *out = first;
        return 1;
    }
    if (first >= 0xc2 && first <= 0xdf) {
        needed = 2;
        value = first & 0x1f;
    } else if (first >= 0xe0 && first <= 0xef) {
        needed = 3;
        value = first & 0x0f;
    } else if (first >= 0xf0 && first <= 0xf4) {
        needed = 4;
        value = first & 0x07;
    } else {
        *out = 0xfffd;
        return 1;
    }
    if (length < needed) {
        // Check what has arrived so far is plausible before waiting for more.
        for (size_t i = 1; i < length; i++) {
            if ((bytes[i] & 0xc0) != 0x80) {
                *out = 0xfffd;
                return 1;
            }
        }
        return 0;
    }
    for (size_t i = 1; i < needed; i++) {
        if ((bytes[i] & 0xc0) != 0x80) {
            *out = 0xfffd;
            return 1;
        }
        value = (value << 6) | (bytes[i] & 0x3f);
    }
    bool overlong = (needed == 3 && value < 0x800) || (needed == 4 && value < 0x10000);
    if (overlong || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
        *out = 0xfffd;
        return needed;
    }
    *out = value;
    return needed;
}

// Decodes an SGR mouse report "ESC [ < button ; column ; row M", where m
// ends a release. Keep left clicks, motion and the wheel (buttons 64 and 65).
static DecodeResult decode_mouse(const unsigned char *bytes, size_t end, unsigned char final, Key *key)
{
    if (final != 'M' && final != 'm') {
        return DECODE_SKIP;
    }
    long button = 0;
    size_t position = 3;
    while (position < end && bytes[position] >= '0' && bytes[position] <= '9' && button < 1000) {
        button = button * 10 + (bytes[position] - '0');
        position++;
    }
    if (position == 3 || position >= end || bytes[position] != ';') {
        return DECODE_SKIP;
    }
    long without_modifiers = button & ~28L;
    // A modifier can change between the press and the release.
    if ((final == 'm' && without_modifiers == 0) || without_modifiers == 35) {
        button = without_modifiers;
    }
    if (button == 0 || button == 32 || button == 35) {
        position++;
        int column = 0;
        while (position < end && bytes[position] >= '0' && bytes[position] <= '9' && column < 10000) {
            column = column * 10 + bytes[position] - '0';
            position++;
        }
        if (column == 0 || position == end || bytes[position] != ';') {
            return DECODE_SKIP;
        }
        position++;
        int row = 0;
        while (position < end && bytes[position] >= '0' && bytes[position] <= '9' && row < 10000) {
            row = row * 10 + bytes[position] - '0';
            position++;
        }
        if (position != end || row == 0) {
            return DECODE_SKIP;
        }
        *key = simple_key(KEY_CLICK);
        if (final == 'm') {
            key->kind = KEY_RELEASE;
        } else if (button == 32) {
            key->kind = KEY_DRAG;
        } else if (button == 35) {
            key->kind = KEY_HOVER;
        }
        key->row = row - 1;
        key->column = column - 1;
        return DECODE_KEY;
    }
    if (final == 'm') {
        return DECODE_SKIP;
    }
    if (without_modifiers == 64) {
        *key = simple_key(KEY_WHEEL_UP);
        return DECODE_KEY;
    }
    if (without_modifiers == 65) {
        *key = simple_key(KEY_WHEEL_DOWN);
        return DECODE_KEY;
    }
    return DECODE_SKIP;
}

// Decodes a CSI sequence "ESC [ params final". *consumed is set whenever
// the result is not DECODE_INCOMPLETE.
static DecodeResult decode_csi(const unsigned char *bytes, size_t length, Key *key, size_t *consumed)
{
    size_t end = 2;
    while (end < length && bytes[end] >= 0x20 && bytes[end] <= 0x3f) {
        end++;
    }
    if (end == length) {
        if (length >= sizeof ((KeyDecoder *)nullptr)->pending) {
            // Too long to be anything Phi knows; drop it.
            *consumed = length;
            return DECODE_SKIP;
        }
        return DECODE_INCOMPLETE;
    }
    unsigned char final = bytes[end];
    *consumed = end + 1;
    if (bytes[2] == '<') {
        return decode_mouse(bytes, end, final, key);
    }
    // xterm modifyOtherKeys reports Shift-Space and Shift-Enter explicitly.
    if (final == '~' && end == 9 && memcmp(bytes + 2, "27;2;32", 7) == 0) {
        *key = simple_key(KEY_CHARACTER);
        key->codepoint = ' ';
        return DECODE_KEY;
    }
    if (final == '~' && end == 9 && memcmp(bytes + 2, "27;2;13", 7) == 0) {
        *key = simple_key(KEY_CONTROL);
        key->letter = 'j';
        return DECODE_KEY;
    }
    // Parameters: "n" or "n;modifier".
    long first = 0;
    long modifier = 1;
    size_t position = 2;
    while (position < end && bytes[position] >= '0' && bytes[position] <= '9') {
        if (first > 1000000) {
            return DECODE_SKIP;
        }
        first = first * 10 + (bytes[position] - '0');
        position++;
    }
    if (position < end && bytes[position] == ';') {
        position++;
        modifier = 0;
        while (position < end && bytes[position] >= '0' && bytes[position] <= '9') {
            if (modifier > 1000) {
                return DECODE_SKIP;
            }
            modifier = modifier * 10 + (bytes[position] - '0');
            position++;
        }
    }
    bool alt = modifier >= 2 && ((modifier - 1) & 2) != 0;
    KeyKind kind = KEY_NONE;
    if (final == 'u' && position == end) {
        // Kitty may include Caps Lock and Num Lock alongside Shift.
        if (first == 32 && modifier >= 1 && ((modifier - 1) & ~(64L | 128L)) <= 1) {
            *key = simple_key(KEY_CHARACTER);
            key->codepoint = ' ';
            return DECODE_KEY;
        }
        // CSI u also replaces legacy Esc and Ctrl-letter bytes.
        if (first == 13 && modifier == 2) {
            *key = simple_key(KEY_CONTROL);
            key->letter = 'j';
            return DECODE_KEY;
        }
        if (first == 92 && ((modifier - 1) & ~(64L | 128L)) == 4) {
            *key = simple_key(KEY_CONTROL);
            key->letter = '\\';
            return DECODE_KEY;
        }
        if (modifier == 5 && first >= 'a' && first <= 'z') {
            *key = simple_key(KEY_CONTROL);
            key->letter = (char)first;
            return DECODE_KEY;
        }
        if (first == 27) {
            kind = KEY_ESCAPE;
        } else if (first == 13) {
            kind = KEY_ENTER;
        } else if (first == 9) {
            kind = KEY_TAB;
        } else if (first == 127) {
            kind = KEY_BACKSPACE;
        }
    } else if (final == 'A') {
        kind = KEY_UP;
    } else if (final == 'B') {
        kind = KEY_DOWN;
    } else if (final == 'C') {
        kind = KEY_RIGHT;
    } else if (final == 'D') {
        kind = KEY_LEFT;
    } else if (final == 'H') {
        kind = KEY_HOME;
    } else if (final == 'F') {
        kind = KEY_END;
    } else if (final == '~') {
        if (first == 200) {
            return DECODE_PASTE_START;
        }
        if (first == 1 || first == 7) {
            kind = KEY_HOME;
        } else if (first == 4 || first == 8) {
            kind = KEY_END;
        } else if (first == 3) {
            kind = KEY_DELETE;
        } else if (first == 5) {
            kind = KEY_PAGE_UP;
        } else if (first == 6) {
            kind = KEY_PAGE_DOWN;
        }
    }
    if (kind == KEY_NONE) {
        return DECODE_SKIP;
    }
    *key = simple_key(kind);
    key->alt = alt;
    return DECODE_KEY;
}

// Decodes one key that does not start with Esc.
static DecodeResult decode_plain(const unsigned char *bytes, size_t length, Key *key, size_t *consumed)
{
    unsigned char byte = bytes[0];
    *consumed = 1;
    if (byte == '\r') {
        *key = simple_key(KEY_ENTER);
        return DECODE_KEY;
    }
    if (byte == '\t') {
        *key = simple_key(KEY_TAB);
        return DECODE_KEY;
    }
    if (byte == 0x7f || byte == 0x08) {
        *key = simple_key(KEY_BACKSPACE);
        return DECODE_KEY;
    }
    if (byte == 28) {
        *key = simple_key(KEY_CONTROL);
        key->letter = '\\';
        return DECODE_KEY;
    }
    if (byte >= 1 && byte <= 26) {
        // Includes Ctrl+J (a line feed), which Phi uses for a new line.
        *key = simple_key(KEY_CONTROL);
        key->letter = (char)('a' + byte - 1);
        return DECODE_KEY;
    }
    if (byte < 0x20) {
        return DECODE_SKIP;
    }
    uint32_t codepoint = 0;
    size_t used = decode_utf8(bytes, length, &codepoint);
    if (used == 0) {
        return DECODE_INCOMPLETE;
    }
    *consumed = used;
    *key = simple_key(KEY_CHARACTER);
    key->codepoint = codepoint;
    return DECODE_KEY;
}

static DecodeResult decode_one(const unsigned char *bytes, size_t length, Key *key, size_t *consumed)
{
    if (bytes[0] != 0x1b) {
        return decode_plain(bytes, length, key, consumed);
    }
    if (length == 1) {
        return DECODE_INCOMPLETE;
    }
    if (bytes[1] == '[') {
        return decode_csi(bytes, length, key, consumed);
    }
    if (bytes[1] == 'O') {
        if (length == 2) {
            return DECODE_INCOMPLETE;
        }
        *consumed = 3;
        KeyKind kind = KEY_NONE;
        if (bytes[2] == 'A') {
            kind = KEY_UP;
        } else if (bytes[2] == 'B') {
            kind = KEY_DOWN;
        } else if (bytes[2] == 'C') {
            kind = KEY_RIGHT;
        } else if (bytes[2] == 'D') {
            kind = KEY_LEFT;
        } else if (bytes[2] == 'H') {
            kind = KEY_HOME;
        } else if (bytes[2] == 'F') {
            kind = KEY_END;
        }
        if (kind == KEY_NONE) {
            return DECODE_SKIP;
        }
        *key = simple_key(kind);
        return DECODE_KEY;
    }
    // Esc then anything else is Esc, then that key: in Vim, Esc followed
    // quickly by k means normal mode and then k, not Alt-k.
    *consumed = 1;
    *key = simple_key(KEY_ESCAPE);
    return DECODE_KEY;
}

// Adds one byte to the paste, ending the paste at its terminator.
static bool paste_byte(KeyDecoder *decoder, unsigned char byte, KeyFn on_key, void *context)
{
    // Even on overflow the remainder is data, never keystrokes. Track the
    // delimiter independently so it can straddle the last stored byte.
    if (!decoder->dropping_paste && !buf_append(&decoder->paste, &byte, 1)) {
        decoder->dropping_paste = true;
        buf_clear(&decoder->paste);
        report("cannot store paste (limit %zu MiB); dropping it", max_paste_bytes >> 20);
    }
    size_t end_length = sizeof paste_end - 1;
    if (byte != paste_end[decoder->paste_end_bytes]) {
        decoder->paste_end_bytes = 0;
    }
    if (byte == paste_end[decoder->paste_end_bytes]) {
        decoder->paste_end_bytes++;
    }
    if (decoder->paste_end_bytes < end_length) {
        return true;
    }
    decoder->paste_end_bytes = 0;
    decoder->in_paste = false;
    if (decoder->dropping_paste) {
        decoder->dropping_paste = false;
        return true;
    }
    decoder->paste.length -= end_length;
    decoder->paste.data[decoder->paste.length] = '\0';
    Key key = simple_key(KEY_PASTE);
    bool ok = on_key(context, &key);
    buf_clear(&decoder->paste);
    return ok;
}

// Decodes whole keys from the start of the pending bytes.
static bool drain_pending(KeyDecoder *decoder, KeyFn on_key, void *context)
{
    while (decoder->pending_length > 0 && !decoder->in_paste) {
        Key key;
        size_t consumed = 0;
        DecodeResult result = decode_one(decoder->pending, decoder->pending_length, &key, &consumed);
        if (result == DECODE_INCOMPLETE) {
            return true;
        }
        memmove(decoder->pending, decoder->pending + consumed, decoder->pending_length - consumed);
        decoder->pending_length -= consumed;
        switch (result) {
        case DECODE_KEY:
            if (!on_key(context, &key)) {
                return false;
            }
            break;
        case DECODE_PASTE_START:
            decoder->in_paste = true;
            buf_clear(&decoder->paste);
            // Bytes already pending belong to the paste.
            for (size_t i = 0; i < decoder->pending_length; i++) {
                if (decoder->in_paste) {
                    if (!paste_byte(decoder, decoder->pending[i], on_key, context)) {
                        return false;
                    }
                } else {
                    // The paste ended inside the pending bytes; keep the rest.
                    memmove(decoder->pending, decoder->pending + i, decoder->pending_length - i);
                    decoder->pending_length -= i;
                    return drain_pending(decoder, on_key, context);
                }
            }
            decoder->pending_length = 0;
            break;
        case DECODE_SKIP:
        case DECODE_INCOMPLETE:
            break;
        }
    }
    return true;
}

bool keys_feed(KeyDecoder *decoder, const char *bytes, size_t length, KeyFn on_key, void *context)
{
    for (size_t i = 0; i < length; i++) {
        unsigned char byte = (unsigned char)bytes[i];
        if (decoder->in_paste) {
            if (!paste_byte(decoder, byte, on_key, context)) {
                return false;
            }
            continue;
        }
        if (decoder->pending_length == sizeof decoder->pending) {
            // Cannot happen: every sequence ends or is dropped before this.
            decoder->pending_length = 0;
        }
        decoder->pending[decoder->pending_length] = byte;
        decoder->pending_length++;
        if (!drain_pending(decoder, on_key, context)) {
            return false;
        }
    }
    return true;
}

bool keys_pending_escape(const KeyDecoder *decoder)
{
    return decoder->pending_length > 0 && !decoder->in_paste;
}

bool keys_flush_escape(KeyDecoder *decoder, KeyFn on_key, void *context)
{
    if (decoder->pending_length == 0 || decoder->in_paste) {
        return true;
    }
    if (decoder->pending[0] == 0x1b) {
        // An Esc with nothing complete after it in time: a real Esc key.
        memmove(decoder->pending, decoder->pending + 1, decoder->pending_length - 1);
        decoder->pending_length--;
        Key key = simple_key(KEY_ESCAPE);
        if (!on_key(context, &key)) {
            return false;
        }
        return drain_pending(decoder, on_key, context);
    }
    // A cut-off UTF-8 character that will never finish.
    decoder->pending_length = 0;
    Key key = simple_key(KEY_CHARACTER);
    key.codepoint = 0xfffd;
    return on_key(context, &key);
}
