// The terminal: raw mode on the alternate screen, its size, and output.
//
// term_open switches to raw mode and the alternate screen with bracketed
// paste on; term_close undoes all of it. If Phi crashes (SIGSEGV, SIGABRT,
// SIGBUS, SIGFPE, SIGILL) or is told to stop (SIGTERM, SIGHUP), a signal
// handler restores the terminal before the process ends, so a crash never
// leaves the shell unusable.
#pragma once

#include <stddef.h>

[[nodiscard]] bool term_open(void);
// Across /restart keep the alternate screen until the next UI takes over.
[[nodiscard]] bool term_handoff(void);
[[nodiscard]] bool term_inherit(void);
void term_close(void);

// In a child forked while the terminal is open: forget it, so the child
// never restores or draws on it, and undo the signal handlers.
void term_forget_in_child(void);

// The terminal's size in character cells.
[[nodiscard]] bool term_size(int *rows, int *columns);

// A descriptor that becomes readable when the terminal is resized. Read
// and discard its bytes, then call term_size.
int term_resize_fd(void);

// Writes all bytes to the terminal.
[[nodiscard]] bool term_write(const char *data, size_t length);
