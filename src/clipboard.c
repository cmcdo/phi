#include "clipboard.h"
#include "chat.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

// Stream directly into a private file. The file-size limit also
// bounds a clipboard owner that won't stop sending; allow one excess byte
// so a short write can never turn an oversized image into a valid one.
static const char *read_clipboard(int fd, const char *type, bool *unavailable)
{
    *unavailable = false;
    pid_t child = fork();
    if (child < 0) {
        return "cannot start wl-paste";
    }
    if (child == 0) {
        struct rlimit limit = {max_image_bytes + 1, max_image_bytes + 1};
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd < 0 || dup2(null_fd, STDIN_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0 ||
            dup2(fd, STDOUT_FILENO) < 0 || setrlimit(RLIMIT_FSIZE, &limit) != 0) {
            _exit(126);
        }
        alarm(3);
        execlp("wl-paste", "wl-paste", "--no-newline", "--type", type, (char *)nullptr);
        _exit(127);
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            return "waiting for wl-paste failed";
        }
    }
    off_t size = lseek(fd, 0, SEEK_END);
    if (size < 0) {
        return "cannot read the clipboard";
    }
    if ((size_t)size > max_image_bytes) {
        return "clipboard exceeds 20 MiB";
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        return "Ctrl-V needs wl-paste (wl-clipboard)";
    }
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM) {
        return "reading the clipboard timed out";
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 1 && size == 0) {
        *unavailable = true;
        return "no text or image on the Wayland clipboard";
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return "could not read the Wayland clipboard";
    }
    return nullptr;
}

static const char *paste_image(Editor *editor)
{
    char directory[] = "/tmp/phi-clipboard-XXXXXX";
    if (mkdtemp(directory) == nullptr) {
        return "cannot create a clipboard directory";
    }
    char path[128];
    snprintf(path, sizeof path, "%s/image", directory);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        rmdir(directory);
        return "cannot create a temporary clipboard file";
    }
    bool unavailable;
    const char *error = read_clipboard(fd, "image", &unavailable);
    const char *extension = chat_image_extension(fd);
    if (close(fd) != 0 && error == nullptr) {
        error = "saving the clipboard image failed";
    }
    if (error == nullptr && *extension == '\0') {
        error = "clipboard image is not PNG, JPEG, GIF or WebP";
    }
    if (error == nullptr) {
        char final[128];
        snprintf(final, sizeof final, "%s/image.%s", directory, extension);
        if (rename(path, final) == 0) {
            // Leave the file for reuse. The path is ordinary editable text.
            editor_paste(editor, final, strlen(final));
            return nullptr;
        }
        error = "naming the clipboard image failed";
    }
    unlink(path);
    rmdir(directory);
    return error;
}

// Prefer text when both formats are offered. Never leave clipboard text
// in a named file, or send arbitrary binary data through the editor.
const char *clipboard_paste(Editor *editor)
{
    int fd = open("/tmp", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        return "cannot create a temporary clipboard file";
    }
    bool unavailable;
    const char *error = read_clipboard(fd, "text", &unavailable);
    if (unavailable) {
        close(fd);
        return paste_image(editor);
    }
    if (error == nullptr) {
        char path[64];
        snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
        Buf text;
        size_t room = editor->text.limit_bytes - editor->text.length;
        buf_init(&text, room);
        if (!read_file(path, &text, room)) {
            error = "could not fit clipboard text into the prompt";
        } else if (text.length > 0 && memchr(text.data, '\0', text.length) != nullptr) {
            error = "clipboard text contains a null byte";
        } else if (text.length > 0) {
            editor_paste(editor, text.data, text.length);
        }
        buf_free(&text);
    }
    close(fd);
    return error;
}

// An unnamed file avoids both a pipe deadlock and passing text on a command
// line. wl-copy forks its own clipboard owner before returning.
bool clipboard_copy(const char *text, size_t length)
{
    int fd = open("/tmp", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    while (length > 0) {
        ssize_t n = write(fd, text, length);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            close(fd);
            return false;
        }
        text += n;
        length -= (size_t)n;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return false;
    }
    pid_t child = fork();
    if (child == 0) {
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd < 0 || dup2(null_fd, STDOUT_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0 ||
            dup2(fd, STDIN_FILENO) < 0) {
            _exit(126);
        }
        alarm(3);
        execlp("wl-copy", "wl-copy", "--type", "text/plain;charset=utf-8", (char *)nullptr);
        _exit(127);
    }
    close(fd);
    if (child < 0) {
        return false;
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            return false;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
