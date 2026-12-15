// Decodes terminal input bytes into key presses and pastes.
//
// Bytes may arrive split anywhere. A lone Esc cannot be told apart from the
// start of an escape sequence until more bytes come or time passes, so the
// caller asks keys_pending_escape and, after a short wait with no input,
// calls keys_flush_escape.
#pragma once

#include "util.h"

#include <stdint.h>

typedef enum {
    KEY_NONE,
    KEY_CHARACTER,
    KEY_ENTER,
    KEY_TAB,
    KEY_BACKSPACE,
    KEY_DELETE,
    KEY_ESCAPE,
    KEY_UP,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_HOME,
    KEY_END,
    KEY_PAGE_UP,
    KEY_PAGE_DOWN,
    // The mouse wheel, one notch.
    KEY_WHEEL_UP,
    KEY_WHEEL_DOWN,
    KEY_CLICK,
    KEY_HOVER,
    KEY_DRAG,
    KEY_RELEASE,
    // Ctrl with a letter: letter holds 'a'..'z'.
    KEY_CONTROL,
    // Bracketed paste: the text is in the decoder's paste buffer.
    KEY_PASTE,
} KeyKind;

typedef struct {
    KeyKind kind;
    uint32_t codepoint;
    char letter;
    // Alt with an arrow or other special key ("ESC [1;3A").
    bool alt;
    int row; // Mouse coordinates are zero-based.
    int column;
} Key;

typedef struct {
    unsigned char pending[64];
    size_t pending_length;
    bool in_paste;
    bool dropping_paste;
    size_t paste_end_bytes;
    Buf paste;
} KeyDecoder;

void keys_init(KeyDecoder *decoder);
void keys_free(KeyDecoder *decoder);

// Decodes as many keys as the bytes allow, up to max_keys, calling on_key
// for each. Bytes that do not yet form a whole key are kept for later.
typedef bool (*KeyFn)(void *context, const Key *key);
[[nodiscard]] bool keys_feed(KeyDecoder *decoder, const char *bytes, size_t length, KeyFn on_key, void *context);

// True if the decoder holds an Esc that may be a key on its own.
bool keys_pending_escape(const KeyDecoder *decoder);
// Delivers held bytes as keys: a lone Esc becomes KEY_ESCAPE.
[[nodiscard]] bool keys_flush_escape(KeyDecoder *decoder, KeyFn on_key, void *context);
