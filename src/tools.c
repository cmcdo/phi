#include "tools.h"

#include "chat.h"
#include "extensions.h"
#include "jobs.h"
#include "json.h"
#include "patch.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// What a tool may add to the context in one call. Output beyond this keeps
// its start and end and loses the middle, decided once when it is added.
constexpr size_t output_head_bytes = 16 * 1024;
constexpr size_t output_tail_bytes = 16 * 1024;
constexpr int default_timeout_s = 120;
constexpr int max_timeout_s = 600;
// After the command exits, how long to wait for output from children it
// left running in the background before giving up on the pipe.
constexpr int drain_after_exit_ms = 200;
constexpr size_t read_byte_cap = 32 * 1024;
constexpr long default_read_lines = 2000;
constexpr size_t max_edit_file_bytes = 16 * 1024 * 1024;
constexpr size_t max_argument_bytes = 16 * 1024 * 1024;

static const char definitions[] =
    "["
    "{\"type\":\"function\",\"name\":\"bash\","
    "\"description\":\"Run a command with bash -c in the working directory and wait for it. stdin is empty; "
    "stdout and stderr are combined. Long output keeps its first and last 16 KiB. Phi kills the command's "
    "process group on exit. Use job_start for servers and other things that should keep running.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"command\":{\"type\":\"string\",\"description\":\"The command to run.\"},"
    "\"timeout_s\":{\"type\":\"integer\",\"description\":\"Seconds before the command is killed. Default 120, "
    "range 1 to 600.\"}},"
    "\"required\":[\"command\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"read\","
    "\"description\":\"Read a text file. Lines are numbered from 1. At most 32 KiB is returned per call; use "
    "offset to continue. Images (PNG, JPEG, GIF, WebP, up to 20 MiB) are shown to you as images.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"File path, absolute or relative to the working "
    "directory.\"},"
    "\"offset\":{\"type\":\"integer\",\"description\":\"First line to return. Default 1.\"},"
    "\"limit\":{\"type\":\"integer\",\"description\":\"Most lines to return. Default 2000.\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"write\","
    "\"description\":\"Create or overwrite a file with the given content. Missing parent directories are "
    "created.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"File path, absolute or relative to the working "
    "directory.\"},"
    "\"content\":{\"type\":\"string\",\"description\":\"The whole new content of the file.\"}},"
    "\"required\":[\"path\",\"content\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"edit\","
    "\"description\":\"Replace one exact piece of text in a file. old_text must occur exactly once; include "
    "enough surrounding text to make it unique.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"path\":{\"type\":\"string\",\"description\":\"File path, absolute or relative to the working "
    "directory.\"},"
    "\"old_text\":{\"type\":\"string\",\"description\":\"The exact text to replace.\"},"
    "\"new_text\":{\"type\":\"string\",\"description\":\"The text to put in its place.\"}},"
    "\"required\":[\"path\",\"old_text\",\"new_text\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"apply_patch\","
    "\"description\":\"Edit, add, delete or rename files with one patch. The input is:\\n*** Begin Patch\\n"
    "[changes]\\n*** End Patch\\nwhere each change is one of:\\n*** Add File: PATH\\n(then every line of the "
    "new file, each starting with +)\\n*** Delete File: PATH\\n*** Update File: PATH\\n(then, to rename it, "
    "*** Move to: NEW_PATH, and then hunks)\\nA hunk starts with @@, optionally followed by a line to find "
    "first, such as the signature of the function the change is in. Its lines start with a space (unchanged "
    "context: give about 3 lines before and after each change), - (removed) or + (added). End a hunk with "
    "*** End of File if it is at the end of the file. Paths are relative to the working directory. The whole "
    "patch is checked before writing. Add File can overwrite an existing file. I/O errors can leave partial changes.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"input\":{\"type\":\"string\",\"description\":\"The patch, from *** Begin Patch to *** End "
    "Patch.\"}},"
    "\"required\":[\"input\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"job_start\","
    "\"description\":\"Start a command in the background, with bash -c in the working directory: for "
    "servers, watchers and long builds. It keeps running until it ends or job_stop stops it, and is not "
    "stopped when your turn ends. Returns the job's number and its output from the first second.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"command\":{\"type\":\"string\",\"description\":\"The command to run.\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"Short title for the user, e.g. Run benchmarks and tests.\"}},"
    "\"required\":[\"command\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"job_output\","
    "\"description\":\"The output of a background job since you last looked (its first and last 16 KiB if "
    "there is more), and whether it is still running. With job 0, lists the jobs.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"job\":{\"type\":\"integer\",\"description\":\"The job's number, or 0 to list them.\"},"
    "\"wait_s\":{\"type\":\"integer\",\"description\":\"Seconds to wait for the job to end first, "
    "returning sooner if it does. Default 0, at most 600.\"}},"
    "\"required\":[\"job\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"job_input\","
    "\"description\":\"Write text to a background job's standard input (add \\\\n to end a line), then "
    "return its new output.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"job\":{\"type\":\"integer\",\"description\":\"The job's number.\"},"
    "\"text\":{\"type\":\"string\",\"description\":\"What to write.\"}},"
    "\"required\":[\"job\",\"text\"],\"additionalProperties\":false}},"
    "{\"type\":\"function\",\"name\":\"job_stop\","
    "\"description\":\"Stop a background job's process group (SIGTERM, then SIGKILL after 3 "
    "seconds), and return its last output.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"job\":{\"type\":\"integer\",\"description\":\"The job's number.\"}},"
    "\"required\":[\"job\"],\"additionalProperties\":false}}"
    "]";

const char *tools_definitions_json(void)
{
    return definitions;
}

// ---- Shared helpers -----------------------------------------------------

// Writes "error: <message>" as the result, for the model to read.
[[gnu::format(printf, 2, 3)]] static bool tool_error(Buf *output, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    char message[1024];
    vsnprintf(message, sizeof message, format, arguments);
    va_end(arguments);
    buf_clear(output);
    return buf_appendf(output, "error: %s", message);
}

// Reads a required string argument. On failure writes the error to output.
static bool string_argument(const JsonDoc *doc, const char *key, Buf *value, Buf *output, bool *phi_ok)
{
    int index = json_get(doc, 0, key);
    if (index < 0) {
        *phi_ok = tool_error(output, "missing argument %s", key);
        return false;
    }
    if (!json_string_value(doc, index, value)) {
        *phi_ok = tool_error(output, "argument %s must be a string", key);
        return false;
    }
    if (strcmp(key, "path") == 0 || strcmp(key, "command") == 0 || strcmp(key, "input") == 0) {
        if (value->length == 0 || memchr(value->data, '\0', value->length) != nullptr) {
            *phi_ok = tool_error(output, "%s must not be empty or contain a null byte", key);
            return false;
        }
    }
    return true;
}

// Reads an optional integer argument, leaving *value unchanged if absent.
static bool integer_argument(const JsonDoc *doc, const char *key, long long *value, Buf *output, bool *phi_ok)
{
    int index = json_get(doc, 0, key);
    if (index < 0) {
        return true;
    }
    if (!json_integer_value(doc, index, value)) {
        *phi_ok = tool_error(output, "argument %s must be an integer", key);
        return false;
    }
    return true;
}

// ---- bash ---------------------------------------------------------------

// Keeps the first head bytes and the last tail bytes of a stream.
typedef struct {
    Buf head;
    char tail[output_tail_bytes];
    size_t tail_start;
    size_t tail_used;
    size_t total;
} Capture;

static void capture_init(Capture *capture)
{
    buf_init(&capture->head, output_head_bytes);
    capture->tail_start = 0;
    capture->tail_used = 0;
    capture->total = 0;
}

static bool capture_add(Capture *capture, const char *data, size_t length)
{
    capture->total += length;
    size_t head_room = output_head_bytes - capture->head.length;
    size_t to_head = length;
    if (to_head > head_room) {
        to_head = head_room;
    }
    if (to_head > 0 && !buf_append(&capture->head, data, to_head)) {
        return false;
    }
    for (size_t i = to_head; i < length; i++) {
        size_t position = (capture->tail_start + capture->tail_used) % output_tail_bytes;
        capture->tail[position] = data[i];
        if (capture->tail_used < output_tail_bytes) {
            capture->tail_used++;
        } else {
            capture->tail_start = (capture->tail_start + 1) % output_tail_bytes;
        }
    }
    return true;
}

static bool capture_finish(Capture *capture, Buf *output)
{
    if (!buf_append(output, capture->head.data, capture->head.length)) {
        return false;
    }
    size_t kept = capture->head.length + capture->tail_used;
    if (capture->total > kept) {
        if (!buf_appendf(output, "\n[... %zu bytes omitted ...]\n", capture->total - kept)) {
            return false;
        }
    }
    for (size_t i = 0; i < capture->tail_used; i++) {
        char byte = capture->tail[(capture->tail_start + i) % output_tail_bytes];
        if (!buf_append(output, &byte, 1)) {
            return false;
        }
    }
    return true;
}

// The process group of the running command, for the Ctrl-C handler.
static volatile sig_atomic_t running_group = 0;

static void handle_interrupt(int signal_number)
{
    pid_t group = running_group;
    if (group > 0) {
        kill(-group, SIGKILL);
    }
    // Then exit the way an unhandled Ctrl-C would.
    signal(signal_number, SIG_DFL);
    raise(signal_number);
}

void tools_install_interrupt_handler(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = handle_interrupt;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, nullptr) != 0) {
        report("installing the Ctrl-C handler failed: %s", strerror(errno));
    }
}

static bool run_bash(const char *command, long long timeout_s, const char *cwd, Buf *output)
{
    int read_fd = -1;
    pid_t child = start_bash(command, cwd, -1, &read_fd);
    if (child < 0) {
        return tool_error(output, "could not start bash");
    }
    running_group = child;
    Capture *capture = malloc(sizeof *capture);
    if (capture == nullptr) {
        report("out of memory for command output");
        kill(-child, SIGKILL);
        waitpid(child, nullptr, 0);
        running_group = 0;
        close(read_fd);
        return false;
    }
    capture_init(capture);
    long long deadline_ms = monotonic_ms() + timeout_s * 1000;
    long long drain_until_ms = 0;
    bool exited = false;
    bool output_open = true;
    bool timed_out = false;
    bool phi_ok = true;
    int status = 0;
    char chunk[8192];
    while (true) {
        if (!exited) {
            pid_t waited = waitpid(child, &status, WNOHANG);
            if (waited == child) {
                exited = true;
                drain_until_ms = monotonic_ms() + drain_after_exit_ms;
            }
        }
        long long now_ms = monotonic_ms();
        if (exited && (!output_open || now_ms >= drain_until_ms)) {
            break;
        }
        if (!exited && now_ms >= deadline_ms) {
            timed_out = true;
            break;
        }
        if (!output_open) {
            // The command closed its output but is still running: keep
            // checking for its exit until the deadline.
            poll(nullptr, 0, 50);
            continue;
        }
        struct pollfd wait = {read_fd, POLLIN, 0};
        int ready = poll(&wait, 1, 50);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready < 0) {
            report("wait for command output: %s", strerror(errno));
            output_open = false;
            continue;
        }
        if (ready == 0) {
            continue;
        }
        ssize_t got = read(read_fd, chunk, sizeof chunk);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            report("read command output: %s", strerror(errno));
            output_open = false;
            continue;
        }
        if (got == 0) {
            output_open = false;
            continue;
        }
        if (!capture_add(capture, chunk, (size_t)got)) {
            phi_ok = false;
            break;
        }
    }
    // Stop anything still running in the group: the timed-out command, or
    // background children it left behind.
    kill(-child, SIGKILL);
    if (!exited) {
        waitpid(child, &status, 0);
    }
    running_group = 0;
    close(read_fd);

    buf_clear(output);
    if (phi_ok) {
        phi_ok = capture_finish(capture, output);
    }
    if (phi_ok && output->length > 0 && output->data[output->length - 1] != '\n') {
        phi_ok = buf_append_str(output, "\n");
    }
    if (phi_ok && timed_out) {
        phi_ok = buf_appendf(output, "[killed after the %lld s timeout]", timeout_s);
    } else if (phi_ok && WIFEXITED(status)) {
        phi_ok = buf_appendf(output, "[exit code %d]", WEXITSTATUS(status));
    } else if (phi_ok && WIFSIGNALED(status)) {
        phi_ok = buf_appendf(output, "[killed by signal %d]", WTERMSIG(status));
    }
    buf_free(&capture->head);
    free(capture);
    return phi_ok;
}

static bool tool_bash(const JsonDoc *doc, const char *cwd, Buf *output)
{
    bool phi_ok = true;
    Buf command;
    buf_init(&command, max_argument_bytes);
    long long timeout_s = default_timeout_s;
    bool valid = string_argument(doc, "command", &command, output, &phi_ok) &&
                 integer_argument(doc, "timeout_s", &timeout_s, output, &phi_ok);
    if (valid && (timeout_s < 1 || timeout_s > max_timeout_s)) {
        phi_ok = tool_error(output, "timeout_s must be between 1 and %d", max_timeout_s);
        valid = false;
    }
    if (valid && phi_ok) {
        phi_ok = run_bash(command.data, timeout_s, cwd, output);
    }
    buf_free(&command);
    return phi_ok;
}

// ---- read ---------------------------------------------------------------

static bool tool_read(const JsonDoc *doc, const char *cwd, Buf *output, Buf *attach)
{
    bool phi_ok = true;
    Buf path;
    buf_init(&path, 4096);
    long long offset = 1;
    long long limit = default_read_lines;
    bool valid = string_argument(doc, "path", &path, output, &phi_ok) &&
                 integer_argument(doc, "offset", &offset, output, &phi_ok) &&
                 integer_argument(doc, "limit", &limit, output, &phi_ok);
    if (valid && (offset < 1 || limit < 1)) {
        phi_ok = tool_error(output, "offset and limit must be at least 1");
        valid = false;
    }
    char full_path[4096];
    if (valid && !resolve_path(cwd, path.data, full_path, sizeof full_path)) {
        phi_ok = tool_error(output, "path is too long");
        valid = false;
    }
    buf_free(&path);
    if (!valid || !phi_ok) {
        return phi_ok;
    }

    if (chat_file_is_image(full_path)) {
        buf_clear(output);
        return buf_appendf(output, "image %s", full_path) && buf_append_str(attach, full_path);
    }
    FILE *file = fopen(full_path, "re");
    if (file == nullptr) {
        return tool_error(output, "cannot open %s: %s", full_path, strerror(errno));
    }
    buf_clear(output);
    char *line = nullptr;
    size_t line_capacity = 0;
    long long line_number = 0;
    long long shown = 0;
    bool stopped_at_cap = false;
    bool binary = false;
    int read_errno = 0;
    while (phi_ok && shown < limit) {
        errno = 0;
        ssize_t length = getline(&line, &line_capacity, file);
        if (length < 0) {
            read_errno = errno;
            break;
        }
        line_number++;
        if (memchr(line, '\0', (size_t)length) != nullptr) {
            binary = true;
            break;
        }
        if (line_number < offset) {
            continue;
        }
        if (output->length + (size_t)length + 16 > read_byte_cap) {
            stopped_at_cap = true;
            break;
        }
        phi_ok = buf_appendf(output, "%6lld\t", line_number) && buf_append(output, line, (size_t)length);
        shown++;
    }
    free(line);
    fclose(file);
    if (!phi_ok) {
        return false;
    }
    if (read_errno != 0) {
        return tool_error(output, "reading %s failed: %s", full_path, strerror(read_errno));
    }
    if (binary) {
        return tool_error(output, "%s looks like a binary file", full_path);
    }
    if (output->length > 0 && output->data[output->length - 1] != '\n') {
        phi_ok = buf_append_str(output, "\n");
    }
    if (phi_ok && stopped_at_cap) {
        phi_ok = buf_appendf(output, "[stopped at 32 KiB; continue with offset=%lld]", line_number);
    } else if (phi_ok && shown == 0) {
        phi_ok = buf_appendf(output, "[no lines at offset %lld; the file has %lld lines]", offset, line_number);
    }
    return phi_ok;
}

// ---- write and edit -----------------------------------------------------

static bool tool_write(const JsonDoc *doc, const char *cwd, Buf *output, Buf *diff)
{
    bool phi_ok = true;
    Buf path;
    Buf content;
    buf_init(&path, 4096);
    buf_init(&content, max_argument_bytes);
    bool valid = string_argument(doc, "path", &path, output, &phi_ok) &&
                 string_argument(doc, "content", &content, output, &phi_ok);
    char full_path[4096];
    if (valid && !resolve_path(cwd, path.data, full_path, sizeof full_path)) {
        phi_ok = tool_error(output, "path is too long");
        valid = false;
    }
    if (valid && phi_ok && !make_parent_directories(full_path)) {
        phi_ok = tool_error(output, "cannot create the directories for %s", full_path);
        valid = false;
    }
    if (valid && phi_ok) {
        char message[1024];
        struct stat info;
        bool creating = diff && lstat(full_path, &info) < 0 && errno == ENOENT;
        const char *failure = overwrite_file(full_path, content.data, content.length, message, sizeof message);
        buf_clear(output);
        if (failure != nullptr) {
            phi_ok = tool_error(output, "%s", failure);
        } else {
            phi_ok = buf_appendf(output, "wrote %zu bytes to %s", content.length, full_path);
            // Don't read an existing file (or duplicate its old contents in chat) for a write.
            if (creating && !edit_preview(diff, &(Buf){}, &content, 0, 0, content.length)) {
                buf_clear(diff);
            }
        }
    }
    buf_free(&path);
    buf_free(&content);
    return phi_ok;
}

// Counts non-overlapping occurrences of needle in haystack, noting the first.
static size_t count_occurrences(const Buf *haystack, const Buf *needle, size_t *first_out)
{
    size_t count = 0;
    size_t position = 0;
    while (position + needle->length <= haystack->length) {
        const char *found =
            memmem(haystack->data + position, haystack->length - position, needle->data, needle->length);
        if (found == nullptr) {
            break;
        }
        size_t at = (size_t)(found - haystack->data);
        if (count == 0) {
            *first_out = at;
        }
        count++;
        position = at + needle->length;
    }
    return count;
}

static bool tool_edit(const JsonDoc *doc, const char *cwd, Buf *output, Buf *diff)
{
    bool phi_ok = true;
    Buf path;
    Buf old_text;
    Buf new_text;
    buf_init(&path, 4096);
    buf_init(&old_text, max_argument_bytes);
    buf_init(&new_text, max_argument_bytes);
    bool valid = string_argument(doc, "path", &path, output, &phi_ok) &&
                 string_argument(doc, "old_text", &old_text, output, &phi_ok) &&
                 string_argument(doc, "new_text", &new_text, output, &phi_ok);
    char full_path[4096];
    if (valid && !resolve_path(cwd, path.data, full_path, sizeof full_path)) {
        phi_ok = tool_error(output, "path is too long");
        valid = false;
    }
    if (valid && old_text.length == 0) {
        phi_ok = tool_error(output, "old_text must not be empty");
        valid = false;
    }
    Buf content;
    buf_init(&content, max_edit_file_bytes);
    if (valid && phi_ok && access(full_path, F_OK) != 0) {
        phi_ok = tool_error(output, "%s does not exist", full_path);
        valid = false;
    }
    if (valid && phi_ok && !read_file(full_path, &content, max_edit_file_bytes)) {
        phi_ok = tool_error(output, "cannot read %s (files over 16 MiB cannot be edited)", full_path);
        valid = false;
    }
    size_t first = 0;
    size_t count = 0;
    if (valid && phi_ok) {
        count = count_occurrences(&content, &old_text, &first);
        if (count != 1) {
            phi_ok = tool_error(output, "old_text occurs %zu times in %s; it must occur exactly once", count,
                                full_path);
            valid = false;
        }
    }
    if (valid && phi_ok) {
        Buf edited;
        buf_init(&edited, max_edit_file_bytes + max_argument_bytes);
        phi_ok = buf_append(&edited, content.data, first) && buf_append(&edited, new_text.data, new_text.length) &&
                 buf_append(&edited, content.data + first + old_text.length,
                            content.length - first - old_text.length);
        if (phi_ok) {
            char message[1024];
            const char *failure = overwrite_file(full_path, edited.data, edited.length, message, sizeof message);
            buf_clear(output);
            if (failure != nullptr) {
                phi_ok = tool_error(output, "%s", failure);
            } else {
                phi_ok = buf_appendf(output, "replaced 1 occurrence in %s", full_path);
                if (diff != nullptr && !edit_preview(diff, &content, &edited, first, old_text.length, new_text.length)) {
                    buf_clear(diff);
                }
            }
        }
        buf_free(&edited);
    }
    buf_free(&content);
    buf_free(&path);
    buf_free(&old_text);
    buf_free(&new_text);
    return phi_ok;
}

// ---- apply_patch and jobs ---------------------------------------------------

static bool tool_apply_patch(const JsonDoc *doc, const char *cwd, Buf *output, Buf *diff)
{
    bool phi_ok = true;
    Buf patch;
    buf_init(&patch, max_argument_bytes);
    if (string_argument(doc, "input", &patch, output, &phi_ok)) {
        phi_ok = patch_apply(patch.data, patch.length, cwd, output, diff);
    }
    buf_free(&patch);
    return phi_ok;
}

// Reads the required integer argument "job".
static bool job_argument(const JsonDoc *doc, long long *job, Buf *output, bool *phi_ok)
{
    if (json_get(doc, 0, "job") < 0) {
        *phi_ok = tool_error(output, "missing argument job");
        return false;
    }
    return integer_argument(doc, "job", job, output, phi_ok);
}

static bool tool_job_start(const JsonDoc *doc, const char *cwd, const char *chat_id, Buf *output)
{
    bool phi_ok = true;
    Buf command;
    buf_init(&command, max_argument_bytes);
    if (string_argument(doc, "command", &command, output, &phi_ok)) {
        phi_ok = job_start(chat_id, cwd, command.data, output);
    }
    buf_free(&command);
    return phi_ok;
}

static bool tool_job_output(const JsonDoc *doc, const char *chat_id, Buf *output)
{
    bool phi_ok = true;
    long long job = 0;
    long long wait_s = 0;
    if (job_argument(doc, &job, output, &phi_ok) && integer_argument(doc, "wait_s", &wait_s, output, &phi_ok)) {
        phi_ok = job_output(chat_id, job, wait_s, output);
    }
    return phi_ok;
}

static bool tool_job_input(const JsonDoc *doc, const char *chat_id, Buf *output)
{
    bool phi_ok = true;
    long long job = 0;
    Buf text;
    buf_init(&text, max_argument_bytes);
    if (job_argument(doc, &job, output, &phi_ok) && string_argument(doc, "text", &text, output, &phi_ok)) {
        phi_ok = job_input(chat_id, job, text.data, text.length, output);
    }
    buf_free(&text);
    return phi_ok;
}

static bool tool_job_stop(const JsonDoc *doc, const char *chat_id, Buf *output)
{
    bool phi_ok = true;
    long long job = 0;
    if (job_argument(doc, &job, output, &phi_ok)) {
        phi_ok = job_stop(chat_id, job, output);
    }
    return phi_ok;
}

// ---- Dispatch -----------------------------------------------------------

bool tool_detail(const char *name, const char *arguments, size_t arguments_length, Buf *detail)
{
    buf_clear(detail);
    if (!strcmp(name, "board")) return buf_append_str(detail, "Find other chats");
    if (!strcmp(name, "restart")) {
        return buf_append_str(detail, "Phi after this turn");
    }
    // The argument shown: the command for bash and job_start, the files for
    // apply_patch, the job for the other job tools, the path for the rest.
    const char *key = "path";
    if (strcmp(name, "bash") == 0 || strcmp(name, "job_start") == 0) {
        key = "command";
    } else if (strcmp(name, "apply_patch") == 0) {
        key = "input";
    }
    JsonDoc doc;
    if (!json_parse(arguments, arguments_length, &doc)) {
        return buf_append_str(detail, "(unreadable arguments)");
    }
    bool job_tool = strcmp(name, "job_output") == 0 || strcmp(name, "job_input") == 0 || strcmp(name, "job_stop") == 0;
    if (job_tool) {
        long long job = 0;
        bool ok = true;
        if (!json_integer_value(&doc, json_get(&doc, 0, "job"), &job)) {
            ok = buf_append_str(detail, "(bad arguments)");
        } else if (job == 0) {
            ok = buf_append_str(detail, "all jobs");
        } else {
            ok = buf_appendf(detail, "job %lld", job);
        }
        json_free(&doc);
        return ok;
    }
    int field = json_get(&doc, 0, key);
    // A tool Phi does not have (an old chat's) shows its first string.
    if (field < 0 && doc.count > 0 && doc.tokens[0].type == JSON_OBJECT) {
        int member = 1;
        int end = (int)doc.tokens[0].next;
        while (member < end && field < 0) {
            int value = member + 1;
            if (value < end && doc.tokens[value].type == JSON_STRING) {
                field = value;
            }
            member = (int)doc.tokens[value].next;
        }
    }
    bool ok = true;
    // Checked first: a call without the field is shown, not reported.
    if (field >= 0 && doc.tokens[field].type == JSON_STRING && strcmp(name, "apply_patch") == 0) {
        Buf patch;
        buf_init(&patch, max_argument_bytes);
        ok = json_string_value(&doc, field, &patch) && patch_paths(patch.data, patch.length, detail);
        buf_free(&patch);
    } else if (field >= 0 && doc.tokens[field].type == JSON_STRING) {
        ok = json_string_value(&doc, field, detail);
        if (ok && strcmp(key, "path") == 0 && field == json_get(&doc, 0, "path")) {
            detail->length = abbreviate_home(detail->data, detail->length);
        }
    } else {
        ok = buf_append_str(detail, "(bad arguments)");
    }
    json_free(&doc);
    return ok;
}

bool tool_describe(const char *name, const char *arguments, size_t arguments_length, Buf *summary)
{
    buf_clear(summary);
    Buf detail;
    buf_init(&detail, max_argument_bytes);
    bool ok = tool_detail(name, arguments, arguments_length, &detail) &&
              buf_appendf(summary, "%-5s %s", name, detail.data);
    buf_free(&detail);
    return ok;
}

bool tool_run(const char *name, const char *arguments, size_t arguments_length, const char *cwd,
              const char *chat_id, const char *frozen_tools, Buf *output, Buf *attach, Buf *diff)
{
    buf_clear(output);
    buf_clear(attach);
    if (diff != nullptr) {
        buf_clear(diff);
    }
    JsonDoc doc;
    if (!json_parse(arguments, arguments_length, &doc)) {
        return tool_error(output, "the arguments are not valid JSON");
    }
    bool phi_ok = true;
    if (doc.tokens[0].type != JSON_OBJECT) {
        phi_ok = tool_error(output, "the arguments must be a JSON object");
    } else if (strcmp(name, "bash") == 0) {
        phi_ok = tool_bash(&doc, cwd, output);
    } else if (strcmp(name, "read") == 0) {
        phi_ok = tool_read(&doc, cwd, output, attach);
    } else if (strcmp(name, "write") == 0) {
        phi_ok = tool_write(&doc, cwd, output, diff);
    } else if (strcmp(name, "edit") == 0) {
        phi_ok = tool_edit(&doc, cwd, output, diff);
    } else if (strcmp(name, "apply_patch") == 0) {
        phi_ok = tool_apply_patch(&doc, cwd, output, diff);
    } else if (strcmp(name, "job_start") == 0) {
        phi_ok = tool_job_start(&doc, cwd, chat_id, output);
    } else if (strcmp(name, "job_output") == 0) {
        phi_ok = tool_job_output(&doc, chat_id, output);
    } else if (strcmp(name, "job_input") == 0) {
        phi_ok = tool_job_input(&doc, chat_id, output);
    } else if (strcmp(name, "job_stop") == 0) {
        phi_ok = tool_job_stop(&doc, chat_id, output);
    } else {
        phi_ok = extensions_run(name, &doc, cwd, chat_id, frozen_tools, output);
    }
    json_free(&doc);
    return phi_ok;
}
