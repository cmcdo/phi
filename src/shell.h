// One local shell per window. Hiding it leaves its PTY in the poll loop.
#pragma once

#include "keys.h"
#include "theme.h"
#include <poll.h>

typedef struct {
    bool open;
    struct ShellSession *session;
} Shell;

const char *shell_toggle(Shell *shell, const Screen *screen, const char *cwd);
void shell_close(Shell *shell);
struct pollfd shell_poll(const Shell *shell);
bool shell_pump(Shell *shell, short events);
bool shell_key(Shell *shell, const Key *key, const Buf *paste);
bool shell_draw(Shell *shell, Screen *screen, const Theme *theme);
