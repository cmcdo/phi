#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/rand.h>

constexpr char phi_name[] = "phi2";

void report(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    fputs("phi: ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
}

void buf_init(Buf *buffer, size_t limit_bytes)
{
    buffer->data = nullptr;
    buffer->length = 0;
    buffer->capacity = 0;
    buffer->limit_bytes = limit_bytes;
}

void buf_free(Buf *buffer)
{
    free(buffer->data);
    buffer->data = nullptr;
    buffer->length = 0;
    buffer->capacity = 0;
}

void buf_clear(Buf *buffer)
{
    buffer->length = 0;
    if (buffer->data != nullptr) {
        buffer->data[0] = '\0';
    }
}

size_t buf_line_end(const Buf *text, size_t start)
{
    if (start < text->length) {
        const char *end = memchr(text->data + start, '\n', text->length - start);
        if (end != nullptr) {
            return (size_t)(end - text->data);
        }
    }
    return text->length;
}

void take_lines(Buf *pending, LineFn on_line, void *context)
{
    size_t start = 0;
    while (start < pending->length) {
        size_t end = buf_line_end(pending, start);
        if (end == pending->length) {
            break;
        }
        on_line(context, pending->data + start, end - start);
        start = end + 1;
    }
    if (start > 0) {
        pending->length -= start;
        memmove(pending->data, pending->data + start, pending->length + 1);
    }
}

// Makes room for `extra` more bytes plus the terminating zero.
static bool buf_reserve(Buf *buffer, size_t extra)
{
    if (extra > buffer->limit_bytes || buffer->length > buffer->limit_bytes - extra) {
        report("buffer would exceed its limit of %zu bytes", buffer->limit_bytes);
        return false;
    }
    size_t needed = buffer->length + extra + 1;
    if (needed <= buffer->capacity) {
        return true;
    }
    size_t capacity = buffer->capacity;
    if (capacity < 64) {
        capacity = 64;
    }
    while (capacity < needed) {
        capacity *= 2;
    }
    // The limit plus the zero byte is the most this buffer can ever need.
    if (capacity > buffer->limit_bytes + 1) {
        capacity = buffer->limit_bytes + 1;
    }
    char *grown = realloc(buffer->data, capacity);
    if (grown == nullptr) {
        report("out of memory growing a buffer to %zu bytes", capacity);
        return false;
    }
    buffer->data = grown;
    buffer->capacity = capacity;
    return true;
}

bool buf_append(Buf *buffer, const void *data, size_t length)
{
    if (!buf_reserve(buffer, length)) {
        return false;
    }
    if (length > 0) {
        memcpy(buffer->data + buffer->length, data, length);
    }
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

bool buf_append_str(Buf *buffer, const char *text)
{
    return buf_append(buffer, text, strlen(text));
}

bool buf_appendf(Buf *buffer, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    va_list measure;
    va_copy(measure, arguments);
    int length = vsnprintf(nullptr, 0, format, measure);
    va_end(measure);
    if (length < 0) {
        va_end(arguments);
        report("format failed: %s", format);
        return false;
    }
    if (!buf_reserve(buffer, (size_t)length)) {
        va_end(arguments);
        return false;
    }
    vsnprintf(buffer->data + buffer->length, (size_t)length + 1, format, arguments);
    va_end(arguments);
    buffer->length += (size_t)length;
    return true;
}

bool random_bytes(unsigned char *out, size_t length)
{
    if (length > 0x7fffffff) {
        report("random request of %zu bytes is too large", length);
        return false;
    }
    if (RAND_bytes(out, (int)length) != 1) {
        report("the system random number generator failed");
        return false;
    }
    return true;
}

static const char base64url_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

bool base64url_encode(const unsigned char *data, size_t length, char *out, size_t out_size)
{
    size_t needed = (length / 3) * 4;
    size_t remainder = length % 3;
    if (remainder == 1) {
        needed += 2;
    }
    if (remainder == 2) {
        needed += 3;
    }
    if (needed + 1 > out_size) {
        report("base64 output needs %zu bytes, have %zu", needed + 1, out_size);
        return false;
    }
    size_t position = 0;
    size_t i = 0;
    while (i + 3 <= length) {
        unsigned value = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8) | (unsigned)data[i + 2];
        out[position] = base64url_alphabet[(value >> 18) & 63];
        out[position + 1] = base64url_alphabet[(value >> 12) & 63];
        out[position + 2] = base64url_alphabet[(value >> 6) & 63];
        out[position + 3] = base64url_alphabet[value & 63];
        position += 4;
        i += 3;
    }
    if (remainder == 1) {
        unsigned value = (unsigned)data[i] << 16;
        out[position] = base64url_alphabet[(value >> 18) & 63];
        out[position + 1] = base64url_alphabet[(value >> 12) & 63];
        position += 2;
    }
    if (remainder == 2) {
        unsigned value = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8);
        out[position] = base64url_alphabet[(value >> 18) & 63];
        out[position + 1] = base64url_alphabet[(value >> 12) & 63];
        out[position + 2] = base64url_alphabet[(value >> 6) & 63];
        position += 3;
    }
    out[position] = '\0';
    return true;
}

// Returns the 6-bit value of a base64 character (either alphabet), or -1.
static int base64_value(char character)
{
    if (character >= 'A' && character <= 'Z') {
        return character - 'A';
    }
    if (character >= 'a' && character <= 'z') {
        return character - 'a' + 26;
    }
    if (character >= '0' && character <= '9') {
        return character - '0' + 52;
    }
    if (character == '-' || character == '+') {
        return 62;
    }
    if (character == '_' || character == '/') {
        return 63;
    }
    return -1;
}

bool base64url_decode(const char *text, size_t length, Buf *out)
{
    while (length > 0 && text[length - 1] == '=') {
        length--;
    }
    if (length % 4 == 1) {
        report("invalid base64 length");
        return false;
    }
    unsigned value = 0;
    int bits = 0;
    for (size_t i = 0; i < length; i++) {
        int digit = base64_value(text[i]);
        if (digit < 0) {
            report("invalid base64 character at position %zu", i);
            return false;
        }
        value = (value << 6) | (unsigned)digit;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            unsigned char byte = (unsigned char)((value >> bits) & 0xff);
            if (!buf_append(out, &byte, 1)) {
                return false;
            }
        }
    }
    return true;
}

bool url_encode(Buf *out, const char *text)
{
    static const char hex[] = "0123456789ABCDEF";
    for (const char *cursor = text; *cursor != '\0'; cursor++) {
        unsigned char byte = (unsigned char)*cursor;
        bool unreserved = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                          (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' || byte == '_' ||
                          byte == '~';
        if (unreserved) {
            if (!buf_append(out, cursor, 1)) {
                return false;
            }
            continue;
        }
        char escaped[3] = {'%', hex[byte >> 4], hex[byte & 15]};
        if (!buf_append(out, escaped, sizeof escaped)) {
            return false;
        }
    }
    return true;
}

bool read_file(const char *path, Buf *out, size_t limit_bytes)
{
    if (!buf_append(out, "", 0)) {
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        report("open %s: %s", path, strerror(errno));
        return false;
    }
    struct stat info;
    if (fstat(fd, &info) != 0) {
        report("stat %s: %s", path, strerror(errno));
        close(fd);
        return false;
    }
    if (info.st_size < 0 || (unsigned long long)info.st_size > limit_bytes) {
        report("%s is larger than the %zu byte limit", path, limit_bytes);
        close(fd);
        return false;
    }
    char chunk[16384];
    while (true) {
        ssize_t got = read(fd, chunk, sizeof chunk);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            report("read %s: %s", path, strerror(errno));
            close(fd);
            return false;
        }
        if (got == 0) {
            break;
        }
        if (out->length + (size_t)got > limit_bytes) {
            report("%s grew past the %zu byte limit while reading", path, limit_bytes);
            close(fd);
            return false;
        }
        if (!buf_append(out, chunk, (size_t)got)) {
            close(fd);
            return false;
        }
    }
    close(fd);
    return true;
}

static bool write_all_fd(int fd, const char *data, size_t length, const char *path)
{
    size_t done = 0;
    while (done < length) {
        ssize_t written = write(fd, data + done, length - done);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            report("write %s: %s", path, strerror(errno));
            return false;
        }
        done += (size_t)written;
    }
    return true;
}

bool write_file_atomic(const char *path, const char *data, size_t length, mode_t mode)
{
    char temporary[4400];
    int needed = snprintf(temporary, sizeof temporary, "%s.XXXXXX", path);
    if (needed < 0 || (size_t)needed >= sizeof temporary) {
        report("path too long: %s", path);
        return false;
    }
    int fd = mkostemp(temporary, O_CLOEXEC);
    if (fd < 0) {
        report("create temporary file for %s: %s", path, strerror(errno));
        return false;
    }
    bool ok = true;
    if (fchmod(fd, mode) != 0) {
        report("set permissions on %s: %s", temporary, strerror(errno));
        ok = false;
    }
    if (ok) {
        ok = write_all_fd(fd, data, length, temporary);
    }
    if (ok && fsync(fd) != 0) {
        report("sync %s: %s", temporary, strerror(errno));
        ok = false;
    }
    if (close(fd) != 0 && ok) {
        report("close %s: %s", temporary, strerror(errno));
        ok = false;
    }
    if (ok && rename(temporary, path) != 0) {
        report("rename %s to %s: %s", temporary, path, strerror(errno));
        ok = false;
    }
    if (!ok) {
        // The temporary file is useless now; failing to remove it changes nothing.
        unlink(temporary);
    }
    return ok;
}

// Replaces the content of path, creating it (mode 0644) if needed. The file
// keeps its inode, mode and links. Returns an error message or nullptr.
const char *overwrite_file(const char *path, const char *data, size_t length, char *message, size_t message_size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(message, message_size, "cannot open %s: %s", path, strerror(errno));
        return message;
    }
    size_t done = 0;
    while (done < length) {
        ssize_t written = write(fd, data + done, length - done);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            snprintf(message, message_size, "writing %s failed: %s", path, strerror(errno));
            close(fd);
            return message;
        }
        done += (size_t)written;
    }
    if (close(fd) != 0) {
        snprintf(message, message_size, "closing %s failed: %s", path, strerror(errno));
        return message;
    }
    return nullptr;
}

size_t abbreviate_home(char *path, size_t length)
{
    const char *home = getenv("HOME");
    if (home == nullptr || home[0] != '/') {
        return length;
    }
    size_t n = strlen(home);
    while (n > 1 && home[n - 1] == '/') {
        n--;
    }
    if (n > 1 && length >= n && memcmp(path, home, n) == 0 && (length == n || path[n] == '/')) {
        memmove(path + 1, path + n, length - n + 1);
        path[0] = '~';
        return length - n + 1;
    }
    return length;
}

bool resolve_path(const char *cwd, const char *path, char *out, size_t out_size)
{
    int needed = 0;
    if (path[0] == '/') {
        needed = snprintf(out, out_size, "%s", path);
    } else {
        needed = snprintf(out, out_size, "%s/%s", cwd, path);
    }
    return needed >= 0 && (size_t)needed < out_size;
}

bool make_parent_directories(const char *path)
{
    char parent[4096];
    snprintf(parent, sizeof parent, "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash == nullptr || slash == parent) {
        return true;
    }
    *slash = '\0';
    return make_directories(parent, 0755);
}

bool make_directories(const char *path, mode_t mode)
{
    char partial[4096];
    size_t length = strlen(path);
    if (length == 0 || length >= sizeof partial) {
        report("bad directory path: %s", path);
        return false;
    }
    memcpy(partial, path, length + 1);
    for (size_t i = 1; i <= length; i++) {
        if (partial[i] != '/' && partial[i] != '\0') {
            continue;
        }
        char saved = partial[i];
        partial[i] = '\0';
        if (mkdir(partial, mode) != 0 && errno != EEXIST) {
            report("create directory %s: %s", partial, strerror(errno));
            return false;
        }
        partial[i] = saved;
    }
    return true;
}

bool phi_directory(XdgKind kind, char *out, size_t out_size)
{
    const char *variable = nullptr;
    const char *fallback = nullptr;
    switch (kind) {
    case XDG_CONFIG:
        variable = "XDG_CONFIG_HOME";
        fallback = ".config";
        break;
    case XDG_STATE:
        variable = "XDG_STATE_HOME";
        fallback = ".local/state";
        break;
    case XDG_CACHE:
        variable = "XDG_CACHE_HOME";
        fallback = ".cache";
        break;
    }
    const char *base = getenv(variable);
    int needed = 0;
    if (base != nullptr && base[0] == '/') {
        needed = snprintf(out, out_size, "%s/%s", base, phi_name);
    } else {
        const char *home = getenv("HOME");
        if (home == nullptr || home[0] != '/') {
            report("HOME is not set to an absolute path");
            return false;
        }
        needed = snprintf(out, out_size, "%s/%s/%s", home, fallback, phi_name);
    }
    if (needed < 0 || (size_t)needed >= out_size) {
        report("%s directory path is too long", variable);
        return false;
    }
    return true;
}

long long monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

long long wall_time_s(void)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (long long)now.tv_sec;
}

long long wall_time_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

void format_duration(long long ms, char *out, size_t size)
{
    long long seconds = ms / 1000;
    if (seconds < 60) {
        snprintf(out, size, "%llds", seconds);
    } else if (seconds < 3600) {
        snprintf(out, size, "%lldm %llds", seconds / 60, seconds % 60);
    } else {
        snprintf(out, size, "%lldh %lldm", seconds / 3600, seconds / 60 % 60);
    }
}

void format_age(long long seconds, char *out, size_t size)
{
    if (seconds < 60) {
        snprintf(out, size, "now");
    } else if (seconds < 3600) {
        snprintf(out, size, "%lldm", seconds / 60);
    } else if (seconds < 86400) {
        snprintf(out, size, "%lldh", seconds / 3600);
    } else {
        snprintf(out, size, "%lldd", seconds / 86400);
    }
}

// The pipe closes on successful exec. A failed grandchild must report
// back explicitly: the middle child can only vouch for its fork.
bool spawn_detached(const char *command, const char *argument)
{
    int pipe_fds[2];
    if (pipe2(pipe_fds, O_CLOEXEC) != 0) {
        report("start %s: pipe: %s", command, strerror(errno));
        return false;
    }
    pid_t child = fork();
    if (child == 0) {
        close(pipe_fds[0]);
        if (setsid() < 0) {
            _exit(1);
        }
        pid_t grandchild = fork();
        if (grandchild < 0) {
            _exit(1);
        }
        if (grandchild > 0) {
            _exit(0);
        }
        int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd >= 0 && dup2(fd, 0) >= 0 && dup2(fd, 1) >= 0 && dup2(fd, 2) >= 0 &&
            close_range(3, ~0U, CLOSE_RANGE_CLOEXEC) == 0) {
            execl("/proc/self/exe", "phi", command, argument, (char *)nullptr);
        }
        int failure = errno;
        ssize_t sent;
        do {
            sent = write(pipe_fds[1], &failure, sizeof failure);
        } while (sent < 0 && errno == EINTR);
        _exit(127);
    }
    close(pipe_fds[1]);
    if (child < 0) {
        report("fork %s: %s", command, strerror(errno));
        close(pipe_fds[0]);
        return false;
    }
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    int failure = EIO;
    ssize_t got;
    do {
        got = read(pipe_fds[0], &failure, sizeof failure);
    } while (got < 0 && errno == EINTR);
    close(pipe_fds[0]);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || got != 0) {
        report("starting phi %s failed: %s", command, strerror(failure));
        return false;
    }
    return true;
}

pid_t start_bash(const char *command, const char *cwd, int input_fd, int *read_fd)
{
    int pipe_fds[2];
    if (pipe2(pipe_fds, O_CLOEXEC) != 0) {
        report("create pipe: %s", strerror(errno));
        return -1;
    }
    pid_t child = fork();
    if (child < 0) {
        report("fork: %s", strerror(errno));
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return -1;
    }
    if (child == 0) {
        // In the child: only async-signal-safe calls until exec.
        if (input_fd < 0) {
            input_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        }
        if (setpgid(0, 0) != 0 || input_fd < 0 || dup2(input_fd, 0) < 0 || dup2(pipe_fds[1], 1) < 0 || dup2(pipe_fds[1], 2) < 0) {
            _exit(126);
        }
        if (chdir(cwd) != 0) {
            static const char message[] = "phi: cannot enter the working directory\n";
            ssize_t ignored = write(2, message, sizeof message - 1);
            (void)ignored;
            _exit(126);
        }
        if (signal(SIGINT, SIG_DFL) == SIG_ERR || signal(SIGPIPE, SIG_DFL) == SIG_ERR ||
            signal(SIGHUP, SIG_DFL) == SIG_ERR) {
            _exit(126);
        }
        execl("/bin/bash", "bash", "-c", command, (char *)nullptr);
        _exit(127);
    }
    // Also set the group from the parent, so it exists before any kill.
    if (setpgid(child, child) != 0 && errno != EACCES && errno != ESRCH) {
        report("set bash process group: %s", strerror(errno));
    }
    close(pipe_fds[1]);
    *read_fd = pipe_fds[0];
    return child;
}
