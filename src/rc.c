#include "rc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

// Before the first explicit edit, also accept the two original files.
// Leave the originals untouched; an existing phi.config always wins.
static bool legacy(const char *directory, const char *name, const char *key, Buf *rc)
{
    char path[4200];
    snprintf(path, sizeof path, "%s/%s", directory, name);
    if (access(path, F_OK) != 0) {
        return errno == ENOENT;
    }
    Buf file;
    buf_init(&file, rc_limit);
    bool ok = read_file(path, &file, rc_limit);
    for (size_t at = 0; ok && at < file.length;) {
        size_t end = buf_line_end(&file, at);
        ok = buf_appendf(rc, "%s ", key) && buf_append(rc, file.data + at, end - at) && buf_append_str(rc, "\n");
        at = end + 1;
    }
    buf_free(&file);
    return ok;
}

static bool load(const char *directory, const char *path, Buf *rc)
{
    bool ok;
    if (access(path, F_OK) != 0 && errno == ENOENT) {
        ok = legacy(directory, "theme", "theme", rc) && legacy(directory, "bindings", "bind", rc);
    } else {
        ok = read_file(path, rc, rc_limit);
    }
    if (ok && rc->length && memchr(rc->data, '\0', rc->length) != nullptr) {
        report("NUL byte in configuration");
        return false;
    }
    return ok;
}

// Keep unrelated lines, including whitespace and comments, byte for byte.
static bool scan(const Buf *file, const char *key, Buf *values, const char *old, const char *value, Buf *out)
{
    size_t n = strlen(key);
    bool changed = false;
    for (size_t at = 0; at < file->length;) {
        size_t end = buf_line_end(file, at);
        size_t next = end;
        if (next < file->length) {
            next++;
        }
        const char *line = file->data + at;
        line += strspn(line, " \t");
        bool match = strncmp(line, key, n) == 0 && (line[n] == ' ' || line[n] == '\t');
        if (match) {
            const char *arg = line + n;
            arg += strspn(arg, " \t");
            const char *stop = file->data + end;
            while (stop > arg && strchr(" \t\r", stop[-1]) != nullptr) {
                stop--;
            }
            size_t length = (size_t)(stop - arg);
            if (values != nullptr && (!buf_append(values, arg, length) || !buf_append_str(values, "\n"))) {
                return false;
            }
            match = old == nullptr || (strlen(old) == length && memcmp(arg, old, length) == 0);
        }
        if (out != nullptr) {
            if (match) {
                if (!changed && value != nullptr && !buf_appendf(out, "%s %s\n", key, value)) {
                    return false;
                }
                changed = true;
            } else if (!buf_append(out, file->data + at, next - at)) {
                return false;
            }
        }
        at = next;
    }
    if (out != nullptr && !changed && value != nullptr) {
        if (out->length && out->data[out->length - 1] != '\n' && !buf_append_str(out, "\n")) {
            return false;
        }
        return buf_appendf(out, "%s %s\n", key, value);
    }
    return true;
}

static bool access_rc(const char *key, Buf *values, const char *old, const char *value)
{
    char directory[4096];
    if (!phi_directory(XDG_CONFIG, directory, sizeof directory)) {
        return false;
    }
    char path[4200];
    snprintf(path, sizeof path, "%s/phi.config", directory);
    int lock = -1;
    if (values == nullptr) {
        if (!make_directories(directory, 0700)) {
            return false;
        }
        lock = open(directory, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (lock < 0 || flock(lock, LOCK_EX) != 0) {
            if (lock >= 0) {
                close(lock);
            }
            return false;
        }
    }
    Buf file, out;
    buf_init(&file, rc_limit);
    buf_init(&out, rc_limit);
    bool ok = load(directory, path, &file);
    if (values != nullptr) {
        ok = ok && scan(&file, key, values, nullptr, nullptr, nullptr);
    } else {
        ok = ok && scan(&file, key, nullptr, old, value, &out) && write_file_atomic(path, out.data, out.length, 0600);
        close(lock);
    }
    buf_free(&out);
    buf_free(&file);
    return ok;
}

bool rc_values(const char *key, Buf *values)
{
    return access_rc(key, values, nullptr, nullptr);
}

bool rc_max_rounds(long long *limit)
{
    Buf value;
    buf_init(&value, rc_limit);
    *limit = 0;
    bool ok = rc_values("agent.max_rounds", &value);
    if (ok && value.length) {
        char *end;
        errno = 0;
        *limit = strtoll(value.data, &end, 10);
        ok = !errno && end != value.data && end == value.data + value.length - 1 && *limit >= 0;
    }
    buf_free(&value);
    if (!ok) report("check phi.config: expected one nonnegative integer for agent.max_rounds");
    return ok;
}

bool rc_update(const char *key, const char *old, const char *value)
{
    if (value != nullptr && strpbrk(value, "\r\n") != nullptr) {
        return false;
    }
    return access_rc(key, nullptr, old, value);
}
