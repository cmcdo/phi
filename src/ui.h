// The terminal UI: the chat above, the prompt editor below, a status line;
// or the board, the list of chats.
//
// Work goes to the chat's runner (runner.h), which writes to the chat file
// and its events file; the UI watches both and redraws, so it can show a
// chat whether it started the work or not. Quitting leaves the work going
// in the background. Ctrl-C stops it. Phi's own error messages are shown
// in the chat as they happen, and the work's with how it ended.
#pragma once

typedef struct {
    // Continue this chat, or nullptr for a new one.
    const char *resume_id;
    // nullptr keeps the chat's (or the default) model and effort.
    const char *model;
    const char *effort;
    // New chats are temporary: deleted when Phi quits or moves on.
    bool temporary;
    // Open on the board.
    bool board;
    // Start as far as drawing, then stop (phi check, for /restart).
    bool check_only;
} UiOptions;

// Runs until the user quits. Returns false if the UI could not start.
[[nodiscard]] bool ui_run(const UiOptions *options);
