#include "jobs.h"

#include "chat.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

constexpr size_t max_running_jobs = 8;
// Finished jobs beyond this many are removed, the oldest first.
constexpr size_t max_kept_jobs = 32;
// More job folders than this are not looked at.
constexpr size_t max_listed_jobs = 256;
constexpr size_t max_job_output_bytes = 4 * 1024 * 1024;
constexpr size_t max_command_bytes = 1024 * 1024;
// What one report shows of new output: its start and its end.
constexpr size_t shown_head_bytes = 16 * 1024;
constexpr size_t shown_tail_bytes = 16 * 1024;
constexpr long long start_timeout_ms = 3000;
constexpr long long first_output_ms = 1000;
constexpr long long after_input_ms = 500;
constexpr long long stop_grace_ms = 3000;
constexpr long long kill_wait_ms = 2000;
constexpr long long check_interval_ms = 50;
constexpr long long max_wait_s = 600;

// ---- Files ---------------------------------------------------------------

static bool jobs_directory(const char *chat_id, char *out, size_t size)
{
    return chat_side_path(chat_id, ".jobs", out, size);
}

static bool job_directory(const char *chat_id, long long job, char *out, size_t size)
{
    char jobs[4200];
    if (!jobs_directory(chat_id, jobs, sizeof jobs)) {
        return false;
    }
    int needed = snprintf(out, size, "%s/%lld", jobs, job);
    return needed > 0 && (size_t)needed < size;
}

static void pause_ms(long long ms)
{
    struct timespec pause = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000 * 1000};
    while (nanosleep(&pause, &pause) != 0 && errno == EINTR) {
    }
}

typedef struct {
    // The command's process group; 0 until it starts.
    long long group;
    // Bytes dropped from the start of the output.
    long long base;
    bool ended;
    // Ended by a signal (code is its number) rather than by exiting.
    bool signalled;
    int code;
} JobState;

static bool write_state(const char *directory, const JobState *state)
{
    char path[4300];
    if (!resolve_path(directory, "state", path, sizeof path)) {
        return false;
    }
    char text[128];
    const char *how = "running";
    if (state->ended && state->signalled) {
        how = "signal";
    } else if (state->ended) {
        how = "exit";
    }
    int length = snprintf(text, sizeof text, "%lld %lld %s %d\n", state->group, state->base, how, state->code);
    return write_file_atomic(path, text, (size_t)length, 0600);
}

// Reads the state; *exists is false before the watcher has written it.
static bool read_state(const char *directory, JobState *state, bool *exists)
{
    memset(state, 0, sizeof *state);
    *exists = false;
    char path[4300];
    if (!resolve_path(directory, "state", path, sizeof path)) {
        return false;
    }
    Buf text;
    buf_init(&text, 256);
    if (access(path, F_OK) != 0) {
        buf_free(&text);
        return true;
    }
    if (!read_file(path, &text, 256)) {
        buf_free(&text);
        return false;
    }
    char how[16];
    int matched = sscanf(text.data, "%lld %lld %15s %d", &state->group, &state->base, how, &state->code);
    buf_free(&text);
    bool known = matched == 4 && (strcmp(how, "running") == 0 || strcmp(how, "exit") == 0 ||
                                  strcmp(how, "signal") == 0);
    if (!known || state->group < 0 || state->base < 0) {
        report("%s is not a job state", path);
        return false;
    }
    state->ended = strcmp(how, "running") != 0;
    state->signalled = strcmp(how, "signal") == 0;
    *exists = true;
    return true;
}

// The watcher is alive: it holds the lock.
static bool watcher_alive(const char *directory)
{
    char path[4300];
    if (!resolve_path(directory, "lock", path, sizeof path)) {
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct flock lock;
    memset(&lock, 0, sizeof lock);
    lock.l_type = F_RDLCK;
    lock.l_whence = SEEK_SET;
    bool alive = false;
    if (fcntl(fd, F_OFD_GETLK, &lock) != 0) {
        report("check %s: %s", path, strerror(errno));
    } else {
        alive = lock.l_type != F_UNLCK;
    }
    close(fd);
    return alive;
}

static bool read_number(const char *path, long long *out)
{
    *out = 0;
    Buf text;
    buf_init(&text, 64);
    if (access(path, F_OK) != 0) {
        buf_free(&text);
        return true;
    }
    bool ok = read_file(path, &text, 64);
    if (ok && (sscanf(text.data, "%lld", out) != 1 || *out < 0)) {
        report("%s does not hold a number", path);
        ok = false;
    }
    buf_free(&text);
    return ok;
}

static bool write_number(const char *path, long long value)
{
    char text[32];
    int length = snprintf(text, sizeof text, "%lld\n", value);
    return write_file_atomic(path, text, (size_t)length, 0600);
}

// The jobs of a chat, by number, oldest first.
static size_t list_jobs(const char *chat_id, long long *out, size_t capacity)
{
    char jobs[4200];
    if (!jobs_directory(chat_id, jobs, sizeof jobs)) {
        return 0;
    }
    DIR *folder = opendir(jobs);
    if (folder == nullptr) {
        if (errno != ENOENT) {
            report("open %s: %s", jobs, strerror(errno));
        }
        return 0;
    }
    size_t count = 0;
    while (count < capacity) {
        errno = 0;
        struct dirent *entry = readdir(folder);
        if (entry == nullptr) {
            if (errno != 0) {
                report("reading directory: %s", strerror(errno));
            }
            break;
        }
        char *end = nullptr;
        long long number = strtoll(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || number <= 0) {
            continue;
        }
        out[count] = number;
        count++;
    }
    closedir(folder);
    for (size_t i = 1; i < count; i++) {
        long long number = out[i];
        size_t j = i;
        while (j > 0 && out[j - 1] > number) {
            out[j] = out[j - 1];
            j--;
        }
        out[j] = number;
    }
    return count;
}

// Removes a job's folder and what is in it.
static bool remove_job(const char *directory)
{
    DIR *folder = opendir(directory);
    if (folder == nullptr) {
        if (errno == ENOENT) {
            return true;
        }
        report("open %s: %s", directory, strerror(errno));
        return false;
    }
    bool ok = true;
    while (true) {
        errno = 0;
        struct dirent *entry = readdir(folder);
        if (entry == nullptr) {
            if (errno != 0) {
                report("reading directory: %s", strerror(errno));
                ok = false;
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char path[4600];
        snprintf(path, sizeof path, "%s/%s", directory, entry->d_name);
        if (unlink(path) != 0 && errno != ENOENT) {
            report("remove %s: %s", path, strerror(errno));
            ok = false;
        }
    }
    closedir(folder);
    if (rmdir(directory) != 0 && errno != ENOENT) {
        report("remove %s: %s", directory, strerror(errno));
        ok = false;
    }
    return ok;
}

// ---- Reporting ------------------------------------------------------------

static bool describe_status(long long job, const JobState *state, bool exists, bool alive, Buf *output)
{
    if (!exists && alive) {
        return buf_appendf(output, "[job %lld: starting]", job);
    }
    if (state->ended && alive) {
        return buf_appendf(output, "[job %lld: shell exited, children still running]", job);
    }
    if (state->ended && state->signalled) {
        return buf_appendf(output, "[job %lld: killed by signal %d]", job, state->code);
    }
    if (state->ended) {
        return buf_appendf(output, "[job %lld: exited with code %d]", job, state->code);
    }
    if (alive) {
        return buf_appendf(output, "[job %lld: running]", job);
    }
    return buf_appendf(output, "[job %lld: lost; the process watching it stopped]", job);
}

static bool append_from(int fd, long long offset, size_t length, Buf *output)
{
    char chunk[8192];
    while (length > 0) {
        size_t want = length;
        if (want > sizeof chunk) {
            want = sizeof chunk;
        }
        ssize_t got = pread(fd, chunk, want, (off_t)offset);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            // The file is shorter than its size said: shown as it is.
            return true;
        }
        if (!buf_append(output, chunk, (size_t)got)) {
            return false;
        }
        offset += got;
        length -= (size_t)got;
    }
    return true;
}

// The command is written just before launch. The final state is written
// when the watcher finishes, including any time spent draining children.
bool job_preview(const char *chat_id, int job, JobView *view, Buf *tail)
{
    char directory[4300];
    char path[4400];
    struct stat command;
    struct stat state_file;
    JobState state;
    bool exists = false;
    if (!job_directory(chat_id, job, directory, sizeof directory) ||
        !resolve_path(directory, "command", path, sizeof path) || stat(path, &command) != 0) {
        return false;
    }
    // If the watcher exits between these reads, refresh again next frame.
    view->running = watcher_alive(directory);
    if (!read_state(directory, &state, &exists) || !exists ||
        !resolve_path(directory, "state", path, sizeof path) || stat(path, &state_file) != 0) {
        return false;
    }
    view->signalled = state.signalled;
    view->code = state.code;
    long long end = wall_time_ms();
    if (!view->running) {
        if (!state.ended) {
            view->code = -1;
        }
        end = state_file.st_mtim.tv_sec * 1000LL + state_file.st_mtim.tv_nsec / 1000000;
    }
    view->elapsed_ms = end - command.st_mtim.tv_sec * 1000LL - command.st_mtim.tv_nsec / 1000000;
    if (view->elapsed_ms < 0) {
        view->elapsed_ms = 0;
    }
    if (tail == nullptr || !resolve_path(directory, "output", path, sizeof path)) {
        return true;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd >= 0) {
        struct stat info;
        if (flock(fd, LOCK_SH | LOCK_NB) == 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
            size_t bytes = (size_t)info.st_size;
            if (bytes > tail->limit_bytes) {
                bytes = tail->limit_bytes;
            }
            bool read_ok = append_from(fd, info.st_size - (off_t)bytes, bytes, tail);
            (void)read_ok;
        }
        close(fd);
    }
    return true;
}

// The output the model has not seen yet, then the job's status.
static bool report_job(const char *directory, long long job, Buf *output)
{
    char path[4300];
    long long seen = 0;
    if (!resolve_path(directory, "read", path, sizeof path) || !read_number(path, &seen)) {
        seen = 0;
    }
    if (!resolve_path(directory, "output", path, sizeof path)) {
        return buf_append_str(output, "error: job path too long");
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    long long end = seen;
    bool ok = true;
    if (fd >= 0) {
        // The watcher drops old output under the same lock.
        if (flock(fd, LOCK_SH) != 0) {
            report("lock %s: %s", path, strerror(errno));
        }
        JobState state;
        bool exists = false;
        struct stat info;
        if (read_state(directory, &state, &exists) && fstat(fd, &info) == 0) {
            long long from = seen;
            if (from < state.base) {
                ok = buf_appendf(output, "[%lld earlier bytes were dropped: a job keeps its last 4 MiB]\n",
                                 state.base - seen);
                from = state.base;
            }
            end = state.base + (long long)info.st_size;
            if (end < from) {
                end = from;
            }
            size_t count = (size_t)(end - from);
            long long start = from - state.base;
            if (count <= shown_head_bytes + shown_tail_bytes) {
                ok = ok && append_from(fd, start, count, output);
            } else {
                size_t omitted = count - shown_head_bytes - shown_tail_bytes;
                ok = ok && append_from(fd, start, shown_head_bytes, output) &&
                     buf_appendf(output, "\n[... %zu bytes omitted ...]\n", omitted) &&
                     append_from(fd, start + (long long)(count - shown_tail_bytes), shown_tail_bytes, output);
            }
        }
        if (flock(fd, LOCK_UN) != 0) {
            report("unlock %s: %s", path, strerror(errno));
        }
        close(fd);
    }
    if (ok && end > seen) {
        bool written = resolve_path(directory, "read", path, sizeof path) && write_number(path, end);
        // If not, the same output is shown again next time.
        (void)written;
    }
    if (ok && output->length > 0 && output->data[output->length - 1] != '\n') {
        ok = buf_append_str(output, "\n");
    }
    if (ok && end <= seen) {
        ok = buf_append_str(output, "(no new output)\n");
    }
    JobState state;
    bool exists = false;
    if (!read_state(directory, &state, &exists)) {
        memset(&state, 0, sizeof state);
    }
    return ok && describe_status(job, &state, exists, watcher_alive(directory), output);
}

static bool job_ended(const char *directory)
{
    return !watcher_alive(directory);
}

// Waits up to wait_ms for the job to end.
static void wait_for_end(const char *directory, long long wait_ms)
{
    long long deadline_ms = monotonic_ms() + wait_ms;
    while (!job_ended(directory) && monotonic_ms() < deadline_ms) {
        pause_ms(check_interval_ms);
    }
}

// The folder of an existing job, or an error for the model.
static bool find_job(const char *chat_id, long long job, char *directory, size_t size, Buf *output)
{
    struct stat info;
    if (job <= 0 || !job_directory(chat_id, job, directory, size) || stat(directory, &info) != 0) {
        buf_clear(output);
        bool ok = buf_appendf(output, "error: there is no job %lld", job);
        (void)ok;
        return false;
    }
    return true;
}

// ---- Starting -------------------------------------------------------------

// Removes the oldest finished jobs while there are too many; counts the
// running ones.
static size_t tidy_jobs(const char *chat_id)
{
    long long *jobs = calloc(max_listed_jobs, sizeof *jobs);
    if (jobs == nullptr) {
        report("out of memory");
        return 0;
    }
    size_t count = list_jobs(chat_id, jobs, max_listed_jobs);
    size_t running = 0;
    size_t kept = count;
    for (size_t i = 0; i < count; i++) {
        char directory[4300];
        if (!job_directory(chat_id, jobs[i], directory, sizeof directory)) {
            continue;
        }
        if (!job_ended(directory)) {
            running++;
            continue;
        }
        if (kept >= max_kept_jobs && remove_job(directory)) {
            kept--;
        }
    }
    free(jobs);
    return running;
}

bool job_start(const char *chat_id, const char *cwd, const char *command, Buf *output)
{
    buf_clear(output);
    size_t command_length = strlen(command);
    if (command_length == 0 || command_length > max_command_bytes) {
        return buf_appendf(output, "error: the command must be 1 byte to 1 MiB long");
    }
    char jobs[4200];
    if (!jobs_directory(chat_id, jobs, sizeof jobs) || !make_directories(jobs, 0700)) {
        return buf_appendf(output, "error: Phi cannot make the folder for jobs");
    }
    if (tidy_jobs(chat_id) >= max_running_jobs) {
        return buf_appendf(output, "error: %zu jobs are running already; stop one first", max_running_jobs);
    }
    long long last[max_listed_jobs];
    size_t count = list_jobs(chat_id, last, max_listed_jobs);
    long long job = 1;
    if (count > 0) {
        job = last[count - 1] + 1;
    }
    char directory[4300];
    bool made = false;
    for (int attempt = 0; attempt < 100 && !made; attempt++) {
        if (!job_directory(chat_id, job, directory, sizeof directory)) {
            return buf_appendf(output, "error: Phi cannot name the job's folder");
        }
        if (mkdir(directory, 0700) == 0) {
            made = true;
        } else if (errno == EEXIST) {
            job++;
        } else {
            return buf_appendf(output, "error: making %s failed: %s", directory, strerror(errno));
        }
    }
    if (!made) {
        return buf_appendf(output, "error: Phi cannot find a free job number");
    }
    char path[4400];
    bool ok = resolve_path(directory, "command", path, sizeof path) &&
              write_file_atomic(path, command, command_length, 0600) &&
              resolve_path(directory, "cwd", path, sizeof path) && write_file_atomic(path, cwd, strlen(cwd), 0600) &&
              resolve_path(directory, "read", path, sizeof path) && write_number(path, 0) &&
              resolve_path(directory, "stdin", path, sizeof path);
    if (ok && mkfifo(path, 0600) != 0) {
        report("make %s: %s", path, strerror(errno));
        ok = false;
    }
    ok = ok && spawn_detached("job", directory);
    if (!ok) {
        bool removed = remove_job(directory);
        (void)removed;
        return buf_appendf(output, "error: Phi could not start the job (see its messages)");
    }
    // The watcher writes the state once the command runs.
    long long deadline_ms = monotonic_ms() + start_timeout_ms;
    bool started = false;
    while (!started && monotonic_ms() < deadline_ms) {
        JobState state;
        bool exists = false;
        started = read_state(directory, &state, &exists) && exists;
        if (!started) {
            pause_ms(check_interval_ms);
        }
    }
    if (!started) {
        return buf_appendf(output, "error: job %lld did not start", job);
    }
    wait_for_end(directory, first_output_ms);
    return buf_appendf(output, "Started job %lld. Its output so far:\n", job) && report_job(directory, job, output);
}

// ---- Using ----------------------------------------------------------------

static bool list_all(const char *chat_id, Buf *output)
{
    long long *jobs = calloc(max_listed_jobs, sizeof *jobs);
    if (jobs == nullptr) {
        report("out of memory");
        return false;
    }
    size_t count = list_jobs(chat_id, jobs, max_listed_jobs);
    bool ok = true;
    for (size_t i = 0; ok && i < count; i++) {
        char directory[4300];
        if (!job_directory(chat_id, jobs[i], directory, sizeof directory)) {
            continue;
        }
        char path[4400];
        Buf command;
        buf_init(&command, max_command_bytes);
        if (!resolve_path(directory, "command", path, sizeof path) || !read_file(path, &command, max_command_bytes)) {
            buf_clear(&command);
        }
        const char *text = command.data;
        if (text == nullptr) {
            text = "";
        }
        int shown = (int)strcspn(text, "\n");
        if (shown > 100) {
            shown = 100;
        }
        JobState state;
        bool exists = false;
        if (!read_state(directory, &state, &exists)) {
            memset(&state, 0, sizeof state);
        }
        ok = describe_status(jobs[i], &state, exists, watcher_alive(directory), output) &&
             buf_appendf(output, "  %.*s\n", shown, text);
        buf_free(&command);
    }
    free(jobs);
    if (ok && count == 0) {
        ok = buf_append_str(output, "There are no jobs.\n");
    }
    return ok;
}

bool job_output(const char *chat_id, long long job, long long wait_s, Buf *output)
{
    buf_clear(output);
    if (job == 0) {
        return list_all(chat_id, output);
    }
    if (wait_s < 0 || wait_s > max_wait_s) {
        return buf_appendf(output, "error: wait_s must be between 0 and %lld", max_wait_s);
    }
    char directory[4300];
    if (!find_job(chat_id, job, directory, sizeof directory, output)) {
        return true;
    }
    wait_for_end(directory, wait_s * 1000);
    return report_job(directory, job, output);
}

bool job_input(const char *chat_id, long long job, const char *text, size_t length, Buf *output)
{
    buf_clear(output);
    char directory[4300];
    if (!find_job(chat_id, job, directory, sizeof directory, output)) {
        return true;
    }
    if (job_ended(directory)) {
        return buf_appendf(output, "error: job %lld is not running", job);
    }
    char path[4400];
    if (!resolve_path(directory, "stdin", path, sizeof path)) {
        return buf_append_str(output, "error: job path too long");
    }
    // Without blocking: the watcher holds the other end open.
    int fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return buf_appendf(output, "error: job %lld takes no input now: %s", job, strerror(errno));
    }
    size_t written = 0;
    int write_errno = 0;
    while (written < length) {
        ssize_t done = write(fd, text + written, length - written);
        if (done < 0 && errno == EINTR) {
            continue;
        }
        if (done <= 0) {
            write_errno = errno;
            break;
        }
        written += (size_t)done;
    }
    close(fd);
    bool ok = true;
    if (written < length) {
        ok = buf_appendf(output, "[only %zu of %zu bytes went in: %s]\n", written, length, strerror(write_errno));
    }
    wait_for_end(directory, after_input_ms);
    return ok && report_job(directory, job, output);
}

bool job_stop(const char *chat_id, long long job, Buf *output)
{
    buf_clear(output);
    char directory[4300];
    if (!find_job(chat_id, job, directory, sizeof directory, output)) {
        return true;
    }
    JobState state;
    bool exists = false;
    bool running = read_state(directory, &state, &exists) && exists && watcher_alive(directory);
    // Never a group of 0 or 1: those would be Phi's own, or every process.
    if (running && state.group > 1) {
        if (kill(-(pid_t)state.group, SIGTERM) != 0 && errno != ESRCH) {
            report("stop job %lld: %s", job, strerror(errno));
        }
        wait_for_end(directory, stop_grace_ms);
        if (!job_ended(directory)) {
            if (kill(-(pid_t)state.group, SIGKILL) != 0 && errno != ESRCH) {
                report("kill job %lld: %s", job, strerror(errno));
            }
            wait_for_end(directory, kill_wait_ms);
        }
    }
    return report_job(directory, job, output);
}

bool jobs_delete(const char *chat_id)
{
    long long *jobs = calloc(max_listed_jobs, sizeof *jobs);
    if (jobs == nullptr) {
        report("out of memory");
        return false;
    }
    size_t count = list_jobs(chat_id, jobs, max_listed_jobs);
    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        char directory[4300];
        if (!job_directory(chat_id, jobs[i], directory, sizeof directory)) {
            ok = false;
            continue;
        }
        JobState state;
        bool exists = false;
        bool running = read_state(directory, &state, &exists) && exists && watcher_alive(directory);
        if (running && state.group > 1) {
            if (kill(-(pid_t)state.group, SIGKILL) != 0 && errno != ESRCH) {
                report("kill job %lld: %s", jobs[i], strerror(errno));
            }
        }
        // The watcher writes the end before it goes; then the folder is quiet.
        long long deadline_ms = monotonic_ms() + kill_wait_ms;
        while (watcher_alive(directory) && monotonic_ms() < deadline_ms) {
            pause_ms(check_interval_ms);
        }
        if (watcher_alive(directory)) {
            report("job %lld is still running", jobs[i]);
            ok = false;
            continue;
        }
        ok = remove_job(directory) && ok;
    }
    free(jobs);
    char folder[4200];
    if (!jobs_directory(chat_id, folder, sizeof folder)) {
        return false;
    }
    if (rmdir(folder) != 0 && errno != ENOENT) {
        report("remove %s: %s", folder, strerror(errno));
        ok = false;
    }
    return ok;
}

// ---- The watcher ----------------------------------------------------------

// Appends to the output, first dropping it all if it would pass the limit.
static bool keep_output(int output_fd, const char *directory, JobState *state, const char *data, size_t length)
{
    struct stat info;
    if (fstat(output_fd, &info) != 0) {
        return false;
    }
    if ((size_t)info.st_size + length > max_job_output_bytes) {
        // Readers hold the same lock while they read.
        if (flock(output_fd, LOCK_EX) != 0) {
            return false;
        }
        state->base += info.st_size;
        bool ok = ftruncate(output_fd, 0) == 0 && write_state(directory, state);
        if (flock(output_fd, LOCK_UN) != 0) {
            ok = false;
        }
        if (!ok) {
            return false;
        }
    }
    size_t done = 0;
    while (done < length) {
        ssize_t wrote = write(output_fd, data + done, length - done);
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        if (wrote <= 0) {
            return false;
        }
        done += (size_t)wrote;
    }
    return true;
}

int job_main(const char *directory)
{
    // No one is listening to this process: its errors go nowhere, and it
    // stops at the first one.
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    char path[4400];
    if (!resolve_path(directory, "lock", path, sizeof path)) {
        return 1;
    }
    int lock_fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    struct flock lock;
    memset(&lock, 0, sizeof lock);
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (lock_fd < 0 || fcntl(lock_fd, F_OFD_SETLK, &lock) != 0) {
        return 1;
    }
    Buf command;
    Buf cwd;
    buf_init(&command, max_command_bytes + 1);
    buf_init(&cwd, 4096);
    bool ok = resolve_path(directory, "command", path, sizeof path) && read_file(path, &command, max_command_bytes + 1) &&
              resolve_path(directory, "cwd", path, sizeof path) && read_file(path, &cwd, 4096);
    if (!ok || command.length == 0 || cwd.length == 0 || memchr(command.data, 0, command.length) != nullptr ||
        memchr(cwd.data, 0, cwd.length) != nullptr) {
        return 1;
    }
    if (!resolve_path(directory, "stdin", path, sizeof path)) {
        return 1;
    }
    // Read and write: the command never sees the end of its input.
    int input_fd = open(path, O_RDWR | O_CLOEXEC);
    if (!resolve_path(directory, "output", path, sizeof path)) {
        return 1;
    }
    int output_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (input_fd < 0 || output_fd < 0) {
        return 1;
    }
    int read_fd;
    pid_t child = start_bash(command.data, cwd.data, input_fd, &read_fd);
    if (child < 0) {
        return 1;
    }
    JobState state = {(long long)child, 0, false, false, 0};
    if (!write_state(directory, &state)) {
        kill(-child, SIGKILL);
        return 1;
    }
    // Until the command has ended and nothing (it left behind) still writes.
    bool output_open = true;
    bool exited = false;
    char chunk[8192];
    while (output_open || !exited) {
        if (!exited) {
            int status = 0;
            pid_t waited = waitpid(child, &status, WNOHANG);
            if (!output_open && waited == 0) {
                waited = waitpid(child, &status, 0);
            }
            if (waited == child) {
                exited = true;
                state.ended = true;
                state.signalled = WIFSIGNALED(status);
                state.code = WEXITSTATUS(status);
                if (state.signalled) {
                    state.code = WTERMSIG(status);
                }
                if (output_open) {
                    bool written = write_state(directory, &state);
                    (void)written;
                }
            } else if (waited < 0 && errno != EINTR) {
                return 1;
            }
        }
        if (!output_open) {
            continue;
        }
        struct pollfd wait = {read_fd, POLLIN, 0};
        int ready = poll(&wait, 1, 200);
        if (ready <= 0) {
            continue;
        }
        ssize_t got = read(read_fd, chunk, sizeof chunk);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            output_open = false;
            continue;
        }
        if (!keep_output(output_fd, directory, &state, chunk, (size_t)got)) {
            // The disk is full or the folder gone: keep reading, so the
            // command is not blocked, but keep nothing.
            continue;
        }
    }
    bool final_state = write_state(directory, &state);
    (void)final_state;
    close(read_fd);
    close(output_fd);
    close(input_fd);
    buf_free(&command);
    buf_free(&cwd);
    close(lock_fd);
    return 0;
}
