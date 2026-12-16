#pragma once

#include "editor.h"

// The first indices are EditorMode values. A chat binding never consumes
// ordinary board navigation or input intended for the shell.
constexpr unsigned bind_board = MODE_VISUAL_BLOCK + 1;
constexpr unsigned bind_term = bind_board + 1;
constexpr unsigned bind_chat_mask = (1u << bind_board) - 1;

constexpr size_t max_chord = 8;
constexpr size_t max_binding_bytes = 1024;
constexpr size_t max_bindings = 128;

typedef struct {
    char line[max_binding_bytes];
    size_t action;
    unsigned modes;
    Key chord[max_chord];
    size_t count;
} Binding;

typedef struct {
    Binding entries[max_bindings];
    size_t count;
} Bindings;

bool bindings_load(Bindings *bindings);
// A missing action inspects a binding; no arguments lists them all.
bool bindings_command(Bindings *bindings, const char *arguments, bool remove, Buf *notice);
// nullptr: not bound. Empty string: wait for more keys.
const char *bindings_match(const Bindings *bindings, unsigned mode, const Key *keys, size_t count);
// Read one key from a Vim-style macro and advance *text.
bool binding_key(const char **text, Key *key);
