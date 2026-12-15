// Completion for the prompt's commands: the command names, then their
// arguments (theme names, models, effort levels, image paths). Also says
// which commands exist, for colouring them and for /help.
#pragma once

#include "models.h"

#include <stddef.h>

constexpr int max_candidates = 64;
// A path typed after /image is completed only up to this many bytes, so
// every completion (the folder, a 255-byte name and a slash) fits whole.
constexpr size_t max_completed_path = 760;

typedef struct {
    const char *name;
    // "NAME", or "" for none.
    const char *argument;
    const char *description;
} Command;

extern const Command commands[];
extern const int command_count;
const Command *command_at(size_t index);

typedef struct {
    // What replaces the word: "/theme ", "claude-code", "shots/".
    char text[1024];
    // Shown in the menu, and a short description beside it.
    char label[264];
    char detail[128];
    // Accepting it finishes the word (Enter may then send); a directory
    // does not, since there is more to choose inside it.
    bool final;
} Candidate;

typedef struct {
    // The word being completed: bytes from start to end of the prompt.
    size_t start;
    size_t end;
    Candidate items[max_candidates];
    int count;
} Completion;

// Complete slash commands or @paths at the end of the prompt.
// @paths use the chat's working directory. /model offers the models in models,
// and /effort the levels of the one named model; others can still be typed.
void complete(const char *text, size_t length, size_t cursor, const ModelList *models, const char *model,
              const char *cwd, Completion *completion);

// The length of the command name at the start of text ("/theme" in
// "/theme dusk"), if text starts with a known command followed by a space
// or the end; else 0.
size_t known_command_length(const char *text, size_t length);
