#pragma once

#include "util.h"

constexpr size_t rc_limit = 1024 * 1024;

// One argument per line. The rc file is data, never a script.
[[nodiscard]] bool rc_values(const char *key, Buf *values);
[[nodiscard]] bool rc_max_rounds(long long *limit);
// Replace one matching directive, or append it. A null old value matches
// any value (singleton settings); a null new value removes the directive.
[[nodiscard]] bool rc_update(const char *key, const char *old, const char *value);
