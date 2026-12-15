#include "term.h"

#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

// Alternate screen, bracketed paste on, mouse reports on (SGR form; Phi
// uses hover, clicks and the wheel), line wrapping off. Ask supporting terminals to
// distinguish Shift-Enter from Enter (kitty keyboard protocol). Phi places the
// cursor itself and shows it only where text is being edited.
static const char enter_sequence[] =
    "\x1b[?1049h\x1b[>1u\x1b[?2004h\x1b[?1003h\x1b[?1006h\x1b[?7l\x1b[?25l";
static const char leave_sequence[] =
    "\x1b[0m\x1b[?1006l\x1b[?1003l\x1b[?2004l\x1b[?7h\x1b[?25h\x1b[ q\x1b[<u\x1b[?1049l";

static struct termios saved_mode;
static volatile sig_atomic_t terminal_is_raw = 0;
static volatile sig_atomic_t alternate_screen = 0;
static int resize_pipe[2] = {-1, -1};

// Async-signal-safe: only write and tcsetattr.
static void restore_terminal(void)
{
    if (alternate_screen) {
        alternate_screen = 0;
        ssize_t ignored = write(STDOUT_FILENO, leave_sequence, sizeof leave_sequence - 1);
        (void)ignored;
    }
    if (terminal_is_raw) {
        terminal_is_raw = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_mode);
    }
}

// Restore the shell's termios for the next binary to save, but leave the
// screen and keyboard protocol alone. Only exec preserves our pid.
bool term_handoff(void)
{
    char pid[32];
    snprintf(pid, sizeof pid, "%ld", (long)getpid());
    if (setenv("PHI_RESTART_PID", pid, 1) != 0 || tcsetattr(STDIN_FILENO, TCSANOW, &saved_mode) != 0) {
        report("handing off the terminal failed: %s", strerror(errno));
        return false;
    }
    terminal_is_raw = 0;
    return true;
}

bool term_inherit(void)
{
    const char *value = getenv("PHI_RESTART_PID");
    if (value == nullptr) {
        return true;
    }
    char pid[32];
    snprintf(pid, sizeof pid, "%ld", (long)getpid());
    alternate_screen = strcmp(value, pid) == 0;
    if (unsetenv("PHI_RESTART_PID") != 0 || (alternate_screen && atexit(restore_terminal) != 0)) {
        restore_terminal();
        report("could not inherit the terminal");
        return false;
    }
    return true;
}

static const int fatal_signals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGTERM, SIGHUP};
constexpr size_t fatal_signal_count = sizeof fatal_signals / sizeof fatal_signals[0];

static void handle_fatal_signal(int signal_number)
{
    restore_terminal();
    signal(signal_number, SIG_DFL);
    raise(signal_number);
}

static void handle_resize(int signal_number)
{
    (void)signal_number;
    int saved_errno = errno;
    char byte = 1;
    // If the pipe is full a resize is already pending; nothing is lost.
    ssize_t ignored = write(resize_pipe[1], &byte, 1);
    (void)ignored;
    errno = saved_errno;
}

static bool install_handler(int signal_number, void (*handler)(int))
{
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    if (sigaction(signal_number, &action, nullptr) != 0) {
        report("installing a signal handler failed: %s", strerror(errno));
        return false;
    }
    return true;
}

bool term_open(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        report("the terminal UI needs a terminal; use -p for scripts");
        return false;
    }
    if (tcgetattr(STDIN_FILENO, &saved_mode) != 0) {
        report("reading the terminal mode failed: %s", strerror(errno));
        return false;
    }
    if (pipe2(resize_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        report("creating the resize pipe failed: %s", strerror(errno));
        return false;
    }
    for (size_t i = 0; i < fatal_signal_count; i++) {
        if (!install_handler(fatal_signals[i], handle_fatal_signal)) {
            return false;
        }
    }
    if (!install_handler(SIGWINCH, handle_resize)) {
        return false;
    }
    struct termios raw = saved_mode;
    raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(tcflag_t)OPOST;
    raw.c_cflag |= CS8;
    raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        report("switching the terminal to raw mode failed: %s", strerror(errno));
        return false;
    }
    terminal_is_raw = 1;
    if (alternate_screen) {
        return true;
    }
    alternate_screen = 1;
    if (!term_write(enter_sequence, sizeof enter_sequence - 1)) {
        restore_terminal();
        return false;
    }
    return true;
}

void term_close(void)
{
    restore_terminal();
}

void term_forget_in_child(void)
{
    terminal_is_raw = 0;
    alternate_screen = 0;
    for (size_t i = 0; i < fatal_signal_count; i++) {
        signal(fatal_signals[i], SIG_DFL);
    }
    signal(SIGWINCH, SIG_DFL);
    close(resize_pipe[0]);
    close(resize_pipe[1]);
}

bool term_size(int *rows, int *columns)
{
    struct winsize size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) != 0 || size.ws_row == 0 || size.ws_col == 0) {
        report("reading the terminal size failed");
        return false;
    }
    *rows = size.ws_row;
    *columns = size.ws_col;
    return true;
}

int term_resize_fd(void)
{
    return resize_pipe[0];
}

bool term_write(const char *data, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t written = write(STDOUT_FILENO, data + done, length - done);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            report("writing to the terminal failed: %s", strerror(errno));
            return false;
        }
        done += (size_t)written;
    }
    return true;
}
