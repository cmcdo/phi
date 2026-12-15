#pragma once

#include "editor.h"

// Null on success; otherwise a message for the caller to display.
[[nodiscard]] const char *clipboard_paste(Editor *editor);
[[nodiscard]] bool clipboard_copy(const char *text, size_t length);
