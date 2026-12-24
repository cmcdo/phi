// Small helpers shared by every part of Phi: a bounded growable byte
// buffer, error reporting, encoding and files.
#pragma once

#include <stdarg.h>
#include <stddef.h>
#include <sys/types.h>

// A growable byte buffer that refuses to grow past its limit. The bytes are
// followed by a terminating zero byte (not counted in length) after a
// successful append, even of zero bytes. A fresh buffer has null data.
typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    size_t limit_bytes;
} Buf;

// Prints "phi: " and the message to stderr, followed by a newline.
[[gnu::format(printf, 1, 2)]] void report(const char *format, ...);

void buf_init(Buf *buffer, size_t limit_bytes);
void buf_free(Buf *buffer);
void buf_clear(Buf *buffer);
// Offset of the next newline, or length for an unterminated line.
size_t buf_line_end(const Buf *text, size_t start);
typedef void (*LineFn)(void *context, const char *line, size_t length);
// Deliver whole lines, retaining any unfinished tail.
void take_lines(Buf *pending, LineFn on_line, void *context);
[[nodiscard]] bool buf_append(Buf *buffer, const void *data, size_t length);
[[nodiscard]] bool buf_append_str(Buf *buffer, const char *text);
[[nodiscard]] [[gnu::format(printf, 2, 3)]] bool buf_appendf(Buf *buffer, const char *format, ...);

// Shorten a display path in place. Returns its new length.
size_t abbreviate_home(char *path, size_t length);
[[nodiscard]] bool random_bytes(unsigned char *out, size_t length);

// URL-safe base64 without padding. Returns false if out_size is too small.
[[nodiscard]] bool base64url_encode(const unsigned char *data, size_t length, char *out, size_t out_size);
// Accepts URL-safe base64 with or without padding.
[[nodiscard]] bool base64url_decode(const char *text, size_t length, Buf *out);

// Percent-encodes everything except unreserved characters (RFC 3986).
[[nodiscard]] bool url_encode(Buf *out, const char *text);

// Reads a whole file. Fails if it is larger than limit_bytes.
[[nodiscard]] bool read_file(const char *path, Buf *out, size_t limit_bytes);
// Retries interrupted and short writes. The path is for diagnostics.
[[nodiscard]] bool write_all_fd(int fd, const char *data, size_t length, const char *path);
// Writes a file by writing a temporary file beside it and renaming it into
// place, so readers never see a partial file.
[[nodiscard]] bool write_file_atomic(const char *path, const char *data, size_t length, mode_t mode);
// Creates a directory and its parents. Existing directories are accepted.
[[nodiscard]] bool make_directories(const char *path, mode_t mode);
// Resolves path against cwd. Returns false if the result does not fit.
[[nodiscard]] bool resolve_path(const char *cwd, const char *path, char *out, size_t out_size);
// Creates the directories above path.
[[nodiscard]] bool make_parent_directories(const char *path);
// Replaces the content of path, creating it (mode 0644) if needed. The file
// keeps its inode, mode and links. Returns nullptr, or a message (in
// message) saying what failed, for the model rather than for Phi's log.
const char *overwrite_file(const char *path, const char *data, size_t length, char *message, size_t message_size);

typedef enum {
    XDG_CONFIG,
    XDG_STATE,
    XDG_CACHE,
} XdgKind;

// Writes Phi's directory of the given kind, e.g. ~/.config/phi2, to out.
[[nodiscard]] bool phi_directory(XdgKind kind, char *out, size_t out_size);

// Monotonic time in milliseconds, and wall-clock time in seconds.
long long monotonic_ms(void);
// How long ago, briefly: "now", "5m", "3h", "2d".
void format_age(long long seconds, char *out, size_t size);
void format_duration(long long ms, char *out, size_t size);
long long wall_time_s(void);
long long wall_time_ms(void);

// Starts another copy of Phi in its own session. Waits for exec, not exit.
[[nodiscard]] bool spawn_detached(const char *command, const char *argument);
// Starts a bash process group with stdout and stderr on a single pipe.
[[nodiscard]] pid_t start_bash(const char *command, const char *cwd, int input_fd, int *read_fd);
