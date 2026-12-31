#include "runner.h"

#include "agent.h"
#include "chat.h"
#include "events.h"
#include "extensions.h"
#include "json.h"
#include "tools.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

constexpr size_t max_queue_bytes = 64 * 1024 * 1024;
// What the worker says on stderr is kept for the run record: the end of it.
constexpr size_t max_worker_errors_bytes = 64 * 1024;

// ---- Locks --------------------------------------------------------------

// An open file description lock on the whole file: held as long as any
// descriptor of it is open, gone when the process dies.
static bool set_lock(int fd, short type, bool wait)
{
    struct flock lock;
    memset(&lock, 0, sizeof lock);
    lock.l_type = type;
    lock.l_whence = SEEK_SET;
    int command = F_OFD_SETLK;
    if (wait) {
        command = F_OFD_SETLKW;
    }
    while (fcntl(fd, command, &lock) != 0) {
        if (errno != EINTR) {
            return false;
        }
    }
    return true;
}

static bool write_state(int fd, pid_t pid, long long started_ms, const char *token, int generation);

// The sender may hold the queue lock waiting for startup. Read the atomic
// snapshot without taking that lock; only the runner can remove its head.
static bool claim_pending(const char *id, const char *token, bool *pending)
{
    char path[4200];
    if (!chat_side_path(id, ".queue", path, sizeof path)) {
        return false;
    }
    *pending = false;
    if (access(path, F_OK) != 0 && errno == ENOENT) {
        return true;
    }
    Buf all;
    buf_init(&all, max_queue_bytes);
    bool ok = read_file(path, &all, max_queue_bytes);
    size_t end = buf_line_end(&all, 0);
    if (ok && end < all.length) {
        JsonDoc doc;
        ok = json_parse(all.data, end, &doc);
        if (ok) {
            *pending = json_string_is(&doc, json_get(&doc, 0, "token"), token);
            json_free(&doc);
        }
    }
    buf_free(&all);
    return ok;
}

// A dead supervisor may have left the last active token in the lock file.
// Do not replay it: a tool may already have changed the outside world.
static bool recover_run(const char *id, int fd)
{
    char text[64];
    ssize_t got = pread(fd, text, sizeof text - 1, 0);
    if (got < 0) {
        report("read runner state: %s", strerror(errno));
        return false;
    }
    text[got] = '\0';
    char token[24];
    long long started_ms;
    if (sscanf(text, "%*d %lld %23s", &started_ms, token) != 2 || started_ms <= 0) {
        return write_state(fd, getpid(), 0, "", 0);
    }
    // Never advertise a previous process's pid while recovering its chat.
    bool pending;
    if (!write_state(fd, 0, started_ms, token, 0) || !claim_pending(id, token, &pending)) {
        return false;
    }
    if (pending) {
        return write_state(fd, getpid(), 0, "", 0);
    }
    Chat chat;
    if (!chat_open(&chat, id)) {
        return false;
    }
    bool recorded = chat.run_count > 0 && strcmp(chat.runs[chat.run_count - 1].work, token) == 0;
    bool ok = recorded || (chat_drop_torn_tail(&chat) && agent_close_calls(&chat));
    chat_close(&chat);
    if (ok && !recorded) {
        const char message[] = "the previous runner stopped unexpectedly";
        ok = chat_record_run(id, token, started_ms, wall_time_ms(), RUN_CRASHED, message, sizeof message - 1);
    }
    return ok && write_state(fd, getpid(), 0, "", 0);
}

// Takes the chat's runner lock. Returns its descriptor, or -1 if another
// runner holds it (*failed false) or something went wrong (*failed true).
static int take_runner_lock(const char *id, bool *failed)
{
    *failed = false;
    char path[4200];
    if (!chat_side_path(id, ".lock", path, sizeof path)) {
        *failed = true;
        return -1;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        report("open %s: %s", path, strerror(errno));
        *failed = true;
        return -1;
    }
    if (!set_lock(fd, F_WRLCK, false)) {
        if (errno != EAGAIN && errno != EACCES) {
            report("lock %s: %s", path, strerror(errno));
            *failed = true;
        }
        close(fd);
        return -1;
    }
    if (!recover_run(id, fd)) {
        *failed = true;
        close(fd);
        return -1;
    }
    return fd;
}

static bool write_state(int fd, pid_t pid, long long started_ms, const char *token, int generation)
{
    char text[64];
    int length = generation > 0
        ? snprintf(text, sizeof text, "%d %lld %s %d\n", (int)pid, started_ms, token, generation)
        : snprintf(text, sizeof text, "%d %lld %s\n", (int)pid, started_ms, token);
    if (length < 0 || (size_t)length >= sizeof text ||
        pwrite(fd, text, (size_t)length, 0) != length || ftruncate(fd, length) != 0) {
        report("writing the runner's state failed: %s", strerror(errno));
        return false;
    }
    return true;
}

bool runner_state(const char *id, RunnerState *out)
{
    memset(out, 0, sizeof *out);
    char path[4200];
    if (!chat_side_path(id, ".lock", path, sizeof path)) {
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            return true;
        }
        report("open %s: %s", path, strerror(errno));
        return false;
    }
    // Asks whether a read lock could be taken, without taking it.
    struct flock lock;
    memset(&lock, 0, sizeof lock);
    lock.l_type = F_RDLCK;
    lock.l_whence = SEEK_SET;
    if (fcntl(fd, F_OFD_GETLK, &lock) != 0) {
        report("check %s: %s", path, strerror(errno));
        close(fd);
        return false;
    }
    out->working = lock.l_type != F_UNLCK;
    char text[64];
    ssize_t got = pread(fd, text, sizeof text - 1, 0);
    if (got < 0) {
        report("reading runner state: %s", strerror(errno));
        close(fd);
        return false;
    }
    close(fd);
    if (out->working && got > 0) {
        text[got] = '\0';
        int pid = 0;
        long long started_ms = 0;
        if (sscanf(text, "%d %lld %23s %d", &pid, &started_ms, out->token, &out->generation) >= 2 && pid > 0) {
            out->pid = (pid_t)pid;
            out->started_ms = started_ms;
        }
    }
    return true;
}

bool runner_stop(const char *id, const char *token)
{
    RunnerState state;
    if (!runner_state(id, &state)) {
        return false;
    }
    if (!state.working || state.pid <= 0 || state.started_ms == 0) {
        return true;
    }
    if (token != nullptr && *token != '\0' && strcmp(token, state.token) != 0) {
        report("another turn is running; not stopping it. Queued work remains queued");
        return false;
    }
    // Send the generation with the request; the same supervisor may now be
    // serving a different worker. Older supervisors have no generation.
    int sent = state.generation > 0
        ? sigqueue(state.pid, SIGINT, (union sigval){.sival_int = state.generation})
        : kill(state.pid, SIGINT);
    if (sent != 0 && errno != ESRCH) {
        report("stopping the runner failed: %s", strerror(errno));
        return false;
    }
    return true;
}

// ---- The queue ----------------------------------------------------------

// Under the queue lock, prepare the remaining queue before appending the
// message. The tagged, complete JSONL item is the commit point. Until the
// receipt is removed no other writer may change the queue, so installing
// the remainder again after an interrupted rename is harmless.
constexpr size_t receipt_limit = max_queue_bytes + 64;

static bool recover_steering(const char *id)
{
    char path[4200], queue[4200];
    if (!chat_side_path(id, ".steering", path, sizeof path)) return false;
    if (access(path, F_OK) != 0 && errno == ENOENT) return true;

    Buf receipt, tag;
    buf_init(&receipt, receipt_limit);
    buf_init(&tag, max_chat_tag);
    bool ok = read_file(path, &receipt, receipt_limit);
    size_t end = buf_line_end(&receipt, 0);
    size_t index;
    char expected[32];
    int used = 0;
    if (ok && (end >= receipt.length || end >= 64 ||
               sscanf(receipt.data, "%zu %31s%n", &index, expected, &used) != 2 || (size_t)used != end ||
               strncmp(expected, "steer-", 6) || strlen(expected) != 22 ||
               strspn(expected + 6, "0123456789abcdef") != 16)) {
        report("invalid steering receipt for %s", id);
        ok = false;
    }
    Chat chat;
    if (ok) {
        ok = chat_open(&chat, id);
        if (ok) {
            if (chat.count > index) ok = chat_item_tag(&chat, index, &tag);
            chat_close(&chat);
        }
    }
    if (ok && tag.length && !strcmp(tag.data, expected)) {
        ok = chat_side_path(id, ".queue", queue, sizeof queue) &&
             write_file_atomic(queue, receipt.data + end + 1, receipt.length - end - 1, 0600);
    }
    if (ok && unlink(path) != 0) {
        report("remove %s: %s", path, strerror(errno));
        ok = false;
    }
    buf_free(&tag);
    buf_free(&receipt);
    return ok;
}

// Lock a stable inode, not the queue we replace by rename.
static int lock_queue(const char *id)
{
    char path[4200];
    if (!chat_side_path(id, ".queue.lock", path, sizeof path)) {
        return -1;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        report("open %s: %s", path, strerror(errno));
        return -1;
    }
    if (!set_lock(fd, F_WRLCK, true)) {
        report("lock %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (!recover_steering(id)) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool make_token(char *token, size_t size)
{
    unsigned char random[8];
    if (!random_bytes(random, sizeof random)) {
        return false;
    }
    if (size < 2 * sizeof random + 1) {
        return false;
    }
    for (size_t i = 0; i < sizeof random; i++) {
        snprintf(token + 2 * i, 3, "%02x", random[i]);
    }
    return true;
}

static bool encode_work(const Work *work, const char *token, Buf *line)
{
    const char *kind = "prompt";
    switch (work->kind) {
    case WORK_PROMPT:
        break;
    case WORK_EXTENSION:
        kind = "extension";
        break;
    case WORK_COMPACT:
        kind = "compact";
        break;
    case WORK_STEER:
        kind = "steer";
        break;
    }
    bool ok = buf_appendf(line, "{\"token\":\"%s\",\"kind\":\"%s\",\"text\":", token, kind) &&
              json_append_string(line, work->text, strlen(work->text)) && buf_append_str(line, ",\"model\":") &&
              json_append_string(line, work->model, strlen(work->model)) && buf_append_str(line, ",\"effort\":") &&
              json_append_string(line, work->effort, strlen(work->effort)) && buf_append_str(line, ",\"images\":[");
    for (size_t i = 0; ok && i < work->image_count; i++) {
        if (i > 0) {
            ok = buf_append_str(line, ",");
        }
        ok = ok && json_append_string(line, work->images[i], strlen(work->images[i]));
    }
    return ok && buf_append_str(line, "]}\n");
}

// Called with the queue locked. A runner cannot take work until the
// sender has published the entire queue and released this lock.
static bool start_runner(const char *id)
{
    if (!spawn_detached("run", id)) {
        return false;
    }
    long long deadline_ms = monotonic_ms() + 3000;
    while (monotonic_ms() < deadline_ms) {
        RunnerState state;
        if (!runner_state(id, &state)) {
            return false;
        }
        if (state.working && state.pid > 0) {
            return true;
        }
        struct timespec pause = {0, 5000000};
        nanosleep(&pause, nullptr);
    }
    report("runner did not start for %s", id);
    return false;
}

bool runner_resume(const char *id)
{
    int fd = lock_queue(id);
    if (fd < 0) {
        return false;
    }
    bool ok = runner_has_queued(id);
    RunnerState state;
    if (!ok) {
        report("no queued work for %s", id);
    } else if (!runner_state(id, &state)) {
        ok = false;
    } else if (state.working) {
        report("a runner is already working on %s", id);
        ok = false;
    } else {
        ok = start_runner(id);
    }
    close(fd);
    return ok;
}

static bool load_queue(const char *path, Buf *all)
{
    if (access(path, F_OK) != 0 && errno == ENOENT) {
        return true;
    }
    if (!read_file(path, all, max_queue_bytes)) {
        return false;
    }
    // A partial final line must never eat the next send.
    if (all->length > 0 && all->data[all->length - 1] != '\n') {
        report("dropping an unfinished line from the queue");
        while (all->length > 0 && all->data[all->length - 1] != '\n') {
            all->length--;
        }
        all->data[all->length] = '\0';
        return write_file_atomic(path, all->data, all->length, 0600);
    }
    return true;
}

bool runner_send(const char *id, const Work *work, char *token, size_t token_size)
{
    return runner_submit(id, work, token, token_size, nullptr);
}

static bool submit(const char *id, const Work *work, char *token, size_t token_size, bool *offered,
                   bool steer_if_busy, bool overrides)
{
    if (offered) {
        *offered = false;
    }
    if (work->image_count > max_work_images || (work->kind == WORK_STEER && work->image_count != 0)) {
        report("invalid number of prompt images");
        return false;
    }
    char path[4200];
    if (!make_token(token, token_size) || !chat_side_path(id, ".queue", path, sizeof path)) {
        return false;
    }
    int fd = lock_queue(id);
    if (fd < 0) {
        return false;
    }
    Buf all;
    buf_init(&all, max_queue_bytes);
    RunnerState state;
    bool ok = load_queue(path, &all) && runner_state(id, &state);
    if (ok && !state.working && all.length > 0) {
        report("work is stranded in %s; use /resume to run it before sending more", path);
        ok = false;
    }
    Work delivery = *work;
    if (ok && state.working && steer_if_busy) {
        if (overrides || work->image_count || !work->text[0]) {
            report("busy chat: steering needs nonempty text only; use `phi queue` for a separate turn");
            ok = false;
        }
        delivery.kind = WORK_STEER;
    }
    ok = ok && encode_work(&delivery, token, &all);
    if (ok && !state.working) {
        ok = start_runner(id);
    }
    char marker[4200];
    if (ok && offered && !state.working && work->kind == WORK_PROMPT) {
        ok = chat_side_path(id, ".pending", marker, sizeof marker) &&
             write_file_atomic(marker, token, strlen(token), 0600);
        *offered = ok;
    }
    ok = ok && write_file_atomic(path, all.data, all.length, 0600);
    if (!ok && offered && *offered) {
        unlink(marker);
        *offered = false;
    }
    buf_free(&all);
    close(fd);
    return ok;
}

bool runner_submit(const char *id, const Work *work, char *token, size_t token_size, bool *offered)
{
    return submit(id, work, token, token_size, offered, false, false);
}

bool runner_send_prompt(const char *id, const Work *work, bool overrides, char *token, size_t token_size)
{
    return submit(id, work, token, token_size, nullptr, true, overrides);
}

bool runner_has_queued(const char *id)
{
    char path[4200];
    if (!chat_side_path(id, ".queue", path, sizeof path)) {
        return false;
    }
    struct stat info;
    return stat(path, &info) == 0 && info.st_size > 0;
}

// ---- The worker ---------------------------------------------------------

typedef struct {
    char token[24];
    long long started_ms;
    WorkKind kind;
    Buf text;
    Buf model;
    Buf effort;
    char images[max_work_images][4096];
    const char *image_list[max_work_images];
    size_t image_count;
} QueuedWork;

static bool decode_work(const char *line, size_t length, QueuedWork *work)
{
    JsonDoc doc;
    if (!json_parse(line, length, &doc)) {
        report("a damaged line in the queue");
        return false;
    }
    Buf token;
    buf_init(&token, sizeof work->token - 1);
    int kind = json_get(&doc, 0, "kind");
    bool ok = json_string_value(&doc, json_get(&doc, 0, "token"), &token) &&
              json_string_value(&doc, json_get(&doc, 0, "text"), &work->text) &&
              json_string_value(&doc, json_get(&doc, 0, "model"), &work->model) &&
              json_string_value(&doc, json_get(&doc, 0, "effort"), &work->effort);
    ok = ok && token.length > 0 && memchr(token.data, 0, token.length) == nullptr;
    if (ok) {
        memcpy(work->token, token.data, token.length);
        work->token[token.length] = '\0';
    }
    buf_free(&token);
    if (json_string_is(&doc, kind, "prompt")) {
        work->kind = WORK_PROMPT;
    } else if (json_string_is(&doc, kind, "steer")) {
        work->kind = WORK_STEER;
    } else if (json_string_is(&doc, kind, "compact")) {
        work->kind = WORK_COMPACT;
    } else if (json_string_is(&doc, kind, "extension")) {
        work->kind = WORK_EXTENSION;
    } else {
        ok = false;
    }
    int images = json_get(&doc, 0, "images");
    work->image_count = 0;
    if (ok && (images < 0 || doc.tokens[images].type != JSON_ARRAY)) {
        ok = false;
    }
    if (ok) {
        int image = images + 1;
        int end = (int)doc.tokens[images].next;
        Buf path;
        buf_init(&path, sizeof work->images[0] - 1);
        while (ok && image < end) {
            buf_clear(&path);
            ok = work->image_count < max_work_images && json_string_value(&doc, image, &path) &&
                 path.length > 0 && memchr(path.data, 0, path.length) == nullptr;
            if (ok) {
                memcpy(work->images[work->image_count], path.data, path.length);
                work->images[work->image_count][path.length] = '\0';
                work->image_list[work->image_count] = work->images[work->image_count];
                work->image_count++;
            }
            image = (int)doc.tokens[image].next;
        }
        buf_free(&path);
    }
    if (ok && work->kind == WORK_STEER && work->image_count) ok = false;
    json_free(&doc);
    if (!ok) {
        report("a damaged line in the queue");
    }
    return ok;
}

// A claim with pid zero is not yet stoppable. Write it before replacing
// the queue so a crash never loses both the prompt and its token.
static bool claim_work(const char *id, int *runner_fd, QueuedWork *work)
{
    char path[4200];
    if (!chat_side_path(id, ".queue", path, sizeof path)) {
        return false;
    }
    int fd = lock_queue(id);
    if (fd < 0) {
        return false;
    }
    Buf all;
    buf_init(&all, max_queue_bytes);
    bool ok = load_queue(path, &all);
    if (ok && all.length == 0) {
        // Release ownership before letting another sender through.
        close(*runner_fd);
        *runner_fd = -1;
    } else if (ok) {
        size_t end = buf_line_end(&all, 0);
        work->started_ms = wall_time_ms();
        ok = decode_work(all.data, end, work) && write_state(*runner_fd, 0, work->started_ms, work->token, 0);
        // Steering is removed only when the worker saves its user message.
        if (ok && work->kind != WORK_STEER) {
            ok = write_file_atomic(path, all.data + end + 1, all.length - end - 1, 0600);
        }
    }
    buf_free(&all);
    close(fd);
    return ok;
}

static bool commit_steering(Chat *chat, const char *text, const char *queue, const char *rest, size_t length)
{
    char path[4200], token[24], tag[32];
    if (chat->stage_fd >= 0 || !chat_side_path(chat->id, ".steering", path, sizeof path) ||
        !make_token(token, sizeof token)) return false;
    snprintf(tag, sizeof tag, "steer-%s", token);
    Buf receipt;
    buf_init(&receipt, receipt_limit);
    bool ok = buf_appendf(&receipt, "%zu %s\n", chat->count, tag) && buf_append(&receipt, rest, length) &&
              write_file_atomic(path, receipt.data, receipt.length, 0600);
    buf_free(&receipt);
    // On any failure leave the receipt for the next holder of the lock.
    if (!ok || !chat_append_user(chat, text, nullptr, tag) || !write_file_atomic(queue, rest, length, 0600)) {
        return false;
    }
    if (unlink(path) != 0) {
        report("remove %s: %s", path, strerror(errno));
        return false;
    }
    return true;
}

// Readers see an atomic snapshot. Both consumers use the same queue lock:
// the worker takes all steering, or the editor gets one exact token first.
typedef enum { STEER_PREVIEW, STEER_RECALL, STEER_TAKE } SteeringAction;

static bool steering_queue(const char *id, SteeringAction action, const char *token, Buf *out, Buf *latest, Chat *chat)
{
    buf_clear(out);
    char path[4200];
    if (!chat_side_path(id, ".queue", path, sizeof path)) {
        return false;
    }
    int fd = -1;
    if (action != STEER_PREVIEW) {
        fd = lock_queue(id);
        if (fd < 0) return false;
    }
    Buf all;
    buf_init(&all, max_queue_bytes);
    bool ok;
    if (action == STEER_PREVIEW) {
        ok = read_file(path, &all, max_queue_bytes);
    } else {
        ok = load_queue(path, &all);
    }
    size_t rest = 0;
    size_t pos = 0;
    while (ok && pos < all.length) {
        const char *line = all.data + pos;
        size_t length = buf_line_end(&all, pos) - pos;
        if (pos + length == all.length) break;
        JsonDoc doc;
        if (!json_parse(line, length, &doc)) {
            ok = false;
            break;
        }
        bool match = json_string_is(&doc, json_get(&doc, 0, "kind"), "steer");
        if (match && token) {
            match = json_string_is(&doc, json_get(&doc, 0, "token"), token);
        }
        if (match) {
            ok = (out->length == 0 || buf_append_str(out, "\n\n")) &&
                 json_string_value(&doc, json_get(&doc, 0, "text"), out);
            if (action == STEER_PREVIEW) {
                buf_clear(latest);
                ok = ok && json_string_value(&doc, json_get(&doc, 0, "token"), latest);
            }
        } else if (action != STEER_PREVIEW) {
            memmove(all.data + rest, line, length + 1);
            rest += length + 1;
        }
        json_free(&doc);
        pos += length + 1;
    }
    if (token && !out->length) ok = false;
    if (ok && rest != all.length && action == STEER_TAKE) {
        ok = out->length && commit_steering(chat, out->data, path, all.data, rest);
    } else if (ok && action == STEER_RECALL) {
        ok = write_file_atomic(path, all.data, rest, 0600);
    }
    buf_free(&all);
    if (fd >= 0) close(fd);
    if (!ok) buf_clear(out);
    return ok;
}

bool runner_pending_steering(const char *id, Buf *text, Buf *latest)
{
    buf_clear(latest);
    return steering_queue(id, STEER_PREVIEW, nullptr, text, latest, nullptr);
}

bool runner_recall_steering(const char *id, const char *token, Buf *text)
{
    return token[0] && steering_queue(id, STEER_RECALL, token, text, nullptr, nullptr);
}

bool runner_commit_steering(Chat *chat, const char *token, Buf *out)
{
    return steering_queue(chat->id, STEER_TAKE, token, out, nullptr, chat);
}

// The queue lock serializes the two possible decisions. A token, not a
// timestamp or PID, identifies the turn even before the worker has forked.
typedef enum { NOT_PENDING, PENDING, RETRACTED } PromptState;

static PromptState prompt_state(const char *path, const char *token)
{
    char value[32];
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return NOT_PENDING;
    }
    ssize_t n;
    do {
        n = read(fd, value, sizeof value);
    } while (n < 0 && errno == EINTR);
    close(fd);
    size_t len = strlen(token);
    if (n == (ssize_t)len && !memcmp(value, token, len)) {
        return PENDING;
    }
    if (n == (ssize_t)len + 1 && value[0] == '-' && !memcmp(value + 1, token, len)) {
        return RETRACTED;
    }
    return NOT_PENDING;
}

bool runner_retract(const char *id, const char *token)
{
    char path[4200], cancelled[32];
    int n = snprintf(cancelled, sizeof cancelled, "-%s", token);
    if (n < 2 || (size_t)n >= sizeof cancelled || !chat_side_path(id, ".pending", path, sizeof path)) {
        return false;
    }
    int fd = lock_queue(id);
    if (fd < 0) {
        return false;
    }
    bool won = prompt_state(path, token) == PENDING && write_file_atomic(path, cancelled, n, 0600);
    if (won) {
        bool stopped = runner_stop(id, token);
        (void)stopped; // Before fork, the worker itself checks the decision.
    }
    close(fd);
    return won;
}

typedef struct {
    Chat *chat;
    const char *token;
} Publication;

// The worker has already built its live context with the final offsets.
// Only its new lines are staged, never a copy of the existing history.
static bool publish_prompt(void *context)
{
    Publication *p = context;
    Chat *chat = p->chat;
    char path[4200];
    if (!chat_side_path(chat->id, ".pending", path, sizeof path)) {
        return false;
    }
    int fd = lock_queue(chat->id);
    if (fd < 0) {
        return false;
    }
    bool won = prompt_state(path, p->token) == PENDING && unlink(path) == 0;
    close(fd);
    return won && chat_publish_stage(chat);
}

// Runs in the worker process. Returns the exit status.
static int do_work(const char *id, const QueuedWork *work, int stage_fd)
{
    Chat chat;
    if (!chat_open(&chat, id)) {
        return 1;
    }
    chat.stage_fd = stage_fd;
    // Only runner_submit from an idle editor supplies a staging descriptor.
    chat.can_restart = stage_fd >= 0 && !chat.temporary;
    Publication publication = {&chat, work->token};
    char events_path[4200];
    Events events;
    // A notification addressed to an existing chat inherits *its* settings
    // at delivery time. Never overwrite a model change made while queued.
    bool inherit = work->kind == WORK_EXTENSION && !work->model.length && !work->effort.length;
    bool ok = chat_drop_torn_tail(&chat) &&
              (inherit || chat_set_settings(&chat, work->model.data, work->effort.data)) &&
              chat_side_path(id, ".events", events_path, sizeof events_path) &&
              events_init_file(&events, events_path);
    if (ok) {
        if (stage_fd >= 0) {
            events.publish = publish_prompt;
            events.publish_context = &publication;
        }
        snprintf(events.token, sizeof events.token, "%s", work->token);
        switch (work->kind) {
        case WORK_PROMPT:
            ok = agent_run(&chat, work->text.data, work->image_list, work->image_count, &events, nullptr);
            break;
        case WORK_STEER:
            ok = agent_run(&chat, work->text.data, nullptr, 0, &events, work->token);
            break;
        case WORK_EXTENSION:
            ok = !work->image_count && agent_close_calls(&chat) && extensions_work(&chat, work->text.data, &events);
            break;
        case WORK_COMPACT:
            ok = agent_compact(&chat, work->text.data, &events);
            break;
        }
        if (ok && chat.restart_requested) {
            Event request = event_make(EVENT_RESTART);
            ok = events_emit(&events, &request);
        }
        events_close(&events);
    }
    chat_close(&chat);
    if (!ok) {
        return 1;
    }
    return 0;
}

// The worker in hand, and how many times it was asked to stop, for the
// signal handler.
static volatile sig_atomic_t worker_pid = 0;
static volatile sig_atomic_t stop_requests = 0;
static volatile sig_atomic_t terminating = 0;
static volatile sig_atomic_t active_generation = 0;

static void handle_stop(int signal_number, siginfo_t *info, void *context)
{
    (void)context;
    if (signal_number == SIGINT && info && info->si_code == SI_QUEUE &&
        info->si_value.sival_int != active_generation) return;
    if (signal_number == SIGTERM) {
        terminating = 1;
    }
    pid_t worker = worker_pid;
    if (worker <= 0) {
        return;
    }
    stop_requests++;
    if (stop_requests == 1) {
        kill(worker, SIGINT);
    } else {
        kill(worker, SIGKILL);
    }
}

// Keeps the end of what the worker writes on stderr.
static bool collect_errors(int fd, Buf *errors)
{
    char bytes[4096];
    while (true) {
        ssize_t got = read(fd, bytes, sizeof bytes);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            return false;
        }
        if (got == 0) {
            return true;
        }
        if (errors->length + (size_t)got > max_worker_errors_bytes) {
            size_t drop = errors->length + (size_t)got - max_worker_errors_bytes;
            if (drop > errors->length) {
                drop = errors->length;
            }
            memmove(errors->data, errors->data + drop, errors->length - drop);
            errors->length -= drop;
        }
        if (!buf_append(errors, bytes, (size_t)got)) {
            return false;
        }
    }
}

// Error lines as kept: without the "phi: " each one starts with.
static void strip_prefixes(Buf *errors)
{
    Buf clean;
    buf_init(&clean, max_worker_errors_bytes + 1);
    size_t start = 0;
    while (start < errors->length) {
        size_t end = buf_line_end(errors, start);
        const char prefix[] = "phi: ";
        size_t from = start;
        if (end - start >= sizeof prefix - 1 && memcmp(errors->data + start, prefix, sizeof prefix - 1) == 0) {
            from += sizeof prefix - 1;
        }
        if (end > from) {
            bool ok = (clean.length == 0 || buf_append_str(&clean, "\n")) &&
                      buf_append(&clean, errors->data + from, end - from);
            if (!ok) {
                break;
            }
        }
        start = end + 1;
    }
    buf_clear(errors);
    if (clean.length > 0 && !buf_append(errors, clean.data, clean.length)) {
        buf_clear(errors);
    }
    buf_free(&clean);
}

typedef struct {
    const char *token;
    long long before_bytes;
    Buf scratch;
    Buf text;
    bool collecting;
    bool failed;
} PartialReply;

static void collect_reply(void *context, const char *line, size_t length)
{
    PartialReply *reply = context;
    Event event;
    if (reply->failed || !events_decode(line, length, &event, &reply->scratch)) {
        reply->failed = true;
        return;
    }
    if (strcmp(event.token, reply->token) != 0) {
        return;
    }
    if (event.kind == EVENT_STREAM_END) {
        reply->collecting = false;
        buf_clear(&reply->text);
    } else if (event.kind == EVENT_TEXT) {
        // A stop can land between writing the completed response and
        // reporting stream_end. Never append a second copy in that gap.
        if (event.before_bytes > 0) {
            reply->collecting = event.before_bytes == reply->before_bytes;
        }
        if (reply->collecting && !buf_append(&reply->text, event.text, event.text_length)) {
            reply->failed = true;
        }
    }
}

// The worker is gone and we still own the chat. Read only whole events
// from its last response; a torn final delta was never shown either.
static bool keep_reply(Chat *chat, const char *token)
{
    char path[4200];
    if (!chat_side_path(chat->id, ".events", path, sizeof path)) {
        return false;
    }
    PartialReply reply = {.token = token, .before_bytes = (long long)chat->file_bytes};
    buf_init(&reply.scratch, 128 * 1024 * 1024);
    buf_init(&reply.text, 64 * 1024 * 1024);
    EventsTail tail;
    events_tail_init(&tail, path);
    bool restarted = true;
    bool ok = true;
    while (ok && restarted) {
        ok = events_tail_read(&tail, &restarted, collect_reply, &reply);
    }
    events_tail_free(&tail);
    buf_free(&reply.scratch);
    ok = ok && !reply.failed;
    if (ok && reply.collecting && reply.text.length > 0) {
        Buf item;
        buf_init(&item, 64 * 1024 * 1024);
        ok = buf_append_str(&item, "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":") &&
             json_append_string(&item, reply.text.data, reply.text.length) && buf_append_str(&item, "}]}") &&
             chat_append_item(chat, item.data, item.length);
        buf_free(&item);
    }
    buf_free(&reply.text);
    return ok;
}

// Answers the calls work left open on ending badly, so the chat reads in
// order: the call, its "interrupted" output, then how the work ended.
static void close_calls(const char *id, const char *stopped_token)
{
    Chat chat;
    if (!chat_open(&chat, id)) {
        return;
    }
    if (chat_drop_torn_tail(&chat)) {
        if (stopped_token != nullptr && !keep_reply(&chat, stopped_token)) {
            report("could not save the interrupted reply");
        }
        bool closed = agent_close_calls(&chat);
        // Reported; the next work tries again.
        (void)closed;
    }
    chat_close(&chat);
}

static void run_work(const char *id, int lock_fd, const QueuedWork *work, int stage_fd)
{
    // The last work's events stay until the next begins (so a reader can
    // finish them); they must be gone before it is said to have begun.
    char events_path[4200] = "";
    if (chat_side_path(id, ".events", events_path, sizeof events_path) && unlink(events_path) != 0 &&
        errno != ENOENT) {
        report("remove %s: %s", events_path, strerror(errno));
    }
    long long started_ms = work->started_ms;
    pid_t parent = getpid();
    sigset_t stops;
    sigset_t previous;
    if (sigemptyset(&stops) != 0 || sigaddset(&stops, SIGINT) != 0 || sigaddset(&stops, SIGTERM) != 0 ||
        sigprocmask(SIG_BLOCK, &stops, &previous) != 0) {
        report("blocking stops before fork: %s", strerror(errno));
        terminating = 1;
        return;
    }
    Buf errors;
    buf_init(&errors, max_worker_errors_bytes + 1);
    RunOutcome outcome = RUN_FAILED;
    int error_pipe[2];
    pid_t worker = -1;
    active_generation = active_generation == INT_MAX ? 1 : active_generation + 1;
    if (terminating || !write_state(lock_fd, getpid(), started_ms, work->token, active_generation)) {
        outcome = RUN_STOPPED;
    } else if (pipe2(error_pipe, O_CLOEXEC) != 0) {
        bool noted = buf_appendf(&errors, "creating a pipe failed: %s", strerror(errno));
        (void)noted;
    } else {
        stop_requests = 0;
        worker = fork();
        if (worker < 0) {
            bool noted = buf_appendf(&errors, "starting the work failed: %s", strerror(errno));
            (void)noted;
            close(error_pipe[0]);
            close(error_pipe[1]);
        }
    }
    if (worker == 0) {
        // Keep the OFD lock until the worker is gone, even if its parent
        // dies. O_CLOEXEC keeps the lock out of external commands.
        if (signal(SIGTERM, SIG_DFL) == SIG_ERR || prctl(PR_SET_PDEATHSIG, SIGINT) != 0 || getppid() != parent) {
            _exit(3);
        }
        close(error_pipe[0]);
        if (dup2(error_pipe[1], STDERR_FILENO) < 0) {
            _exit(3);
        }
        tools_install_interrupt_handler();
        if (sigprocmask(SIG_SETMASK, &previous, nullptr) != 0) {
            _exit(3);
        }
        char marker[4200];
        if (stage_fd >= 0 && (!chat_side_path(id, ".pending", marker, sizeof marker) ||
                              prompt_state(marker, work->token) != PENDING)) {
            _exit(1);
        }
        _exit(do_work(id, work, stage_fd));
    }
    if (worker > 0) {
        worker_pid = worker;
    }
    if (sigprocmask(SIG_SETMASK, &previous, nullptr) != 0) {
        report("restoring stop signals failed: %s", strerror(errno));
        handle_stop(SIGTERM, nullptr, nullptr);
    }
    if (worker > 0) {
        close(error_pipe[1]);
        bool collected = collect_errors(error_pipe[0], &errors);
        (void)collected;
        close(error_pipe[0]);
        int status = 0;
        pid_t waited = waitpid(worker, &status, 0);
        while (waited < 0 && errno == EINTR) {
            waited = waitpid(worker, &status, 0);
        }
        worker_pid = 0;
        strip_prefixes(&errors);
        if (waited < 0) {
            outcome = RUN_FAILED;
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            outcome = RUN_DONE;
        } else if (WIFEXITED(status)) {
            outcome = RUN_FAILED;
        } else if (WIFSIGNALED(status) && stop_requests > 0 &&
                   (WTERMSIG(status) == SIGINT || WTERMSIG(status) == SIGKILL)) {
            outcome = RUN_STOPPED;
        } else if (WIFSIGNALED(status)) {
            outcome = RUN_CRASHED;
            const char *separator = "";
            if (errors.length > 0) {
                separator = "\n";
            }
            bool noted = buf_appendf(&errors, "%sthe work crashed (%s)", separator, strsignal(WTERMSIG(status)));
            (void)noted;
        }
    }
    // A normal stop or request failure still saves the original prompt.
    // The supervisor owns the same staging file even if the worker died.
    if (stage_fd >= 0) {
        char path[4200];
        if (!chat_side_path(id, ".pending", path, sizeof path)) {
            terminating = 1;
            buf_free(&errors);
            return;
        }
        if (prompt_state(path, work->token) == PENDING) {
            Chat chat;
            if (!chat_open(&chat, id)) {
                terminating = 1;
                buf_free(&errors);
                return;
            }
            chat.stage_fd = stage_fd;
            Publication publication = {&chat, work->token};
            bool saved = publish_prompt(&publication);
            chat_close(&chat);
            if (!saved && prompt_state(path, work->token) != RETRACTED) {
                terminating = 1;
                buf_free(&errors);
                return;
            }
        }
        if (prompt_state(path, work->token) == RETRACTED) {
            if (!write_state(lock_fd, getpid(), 0, "", 0)) {
                terminating = 1;
            }
            unlink(path);
            unlink(events_path);
            buf_free(&errors);
            return;
        }
    }
    const char *text = errors.data;
    if (text == nullptr) {
        text = "";
    }
    if (outcome == RUN_STOPPED) {
        close_calls(id, work->token);
    } else if (outcome != RUN_DONE) {
        close_calls(id, nullptr);
    }
    // Do not continually retry a steer that failed before it was committed.
    if (work->kind == WORK_STEER && outcome != RUN_DONE) {
        int fd = lock_queue(id);
        bool pending;
        if (fd < 0 || !claim_pending(id, work->token, &pending) || pending) terminating = 1;
        if (fd >= 0) close(fd);
    }
    bool recorded = chat_record_run(id, work->token, started_ms, wall_time_ms(), outcome, text, errors.length);
    buf_free(&errors);
    if (!recorded || !write_state(lock_fd, getpid(), 0, "", 0)) {
        terminating = 1;
    }
}

int runner_main(const char *id)
{
    struct sigaction stop;
    memset(&stop, 0, sizeof stop);
    stop.sa_sigaction = handle_stop;
    stop.sa_flags = SA_SIGINFO;
    sigemptyset(&stop.sa_mask);
    if (sigaction(SIGINT, &stop, nullptr) != 0 || sigaction(SIGTERM, &stop, nullptr) != 0) {
        report("installing the stop handler failed: %s", strerror(errno));
        return 1;
    }
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    bool failed = false;
    int lock_fd = take_runner_lock(id, &failed);
    if (lock_fd < 0) {
        // Another runner has the chat and will find the work.
        if (failed) {
            return 1;
        }
        return 0;
    }
    while (!terminating && !failed && lock_fd >= 0) {
        QueuedWork *work = calloc(1, sizeof *work);
        if (work == nullptr) {
            report("out of memory");
            failed = true;
            break;
        }
        buf_init(&work->text, max_queue_bytes);
        buf_init(&work->model, 256);
        buf_init(&work->effort, 256);
        failed = !claim_work(id, &lock_fd, work);
        if (!failed && lock_fd >= 0) {
            char marker[4200];
            int stage_fd = -1;
            if (chat_side_path(id, ".pending", marker, sizeof marker) && prompt_state(marker, work->token) != NOT_PENDING) {
                stage_fd = memfd_create("phi-prompt", MFD_CLOEXEC);
                failed = stage_fd < 0;
            }
            if (!failed) {
                run_work(id, lock_fd, work, stage_fd);
            }
            if (stage_fd >= 0) {
                close(stage_fd);
            }
        }
        buf_free(&work->text);
        buf_free(&work->model);
        buf_free(&work->effort);
        free(work);
    }
    if (lock_fd >= 0) {
        close(lock_fd);
    }
    if (failed) {
        return 1;
    }
    return 0;
}

// ---- How chats stand ----------------------------------------------------

// The size of the chat when it was last shown (<id>.seen), or -1 if it
// never was.
static bool read_seen_bytes(const char *id, long long *out)
{
    *out = -1;
    char path[4200];
    if (!chat_side_path(id, ".seen", path, sizeof path)) {
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            return true;
        }
        report("open %s: %s", path, strerror(errno));
        return false;
    }
    char text[32];
    ssize_t got = read(fd, text, sizeof text - 1);
    int read_errno = errno;
    close(fd);
    if (got < 0) {
        report("read %s: %s", path, strerror(read_errno));
        return false;
    }
    text[got] = '\0';
    char *end = nullptr;
    errno = 0;
    long long bytes = strtoll(text, &end, 10);
    // A file not made by chat_mark_seen counts as never seen.
    if (errno != 0 || end == text || bytes < 0) {
        return true;
    }
    *out = bytes;
    return true;
}

bool chat_state(const ChatSummary *chat, ChatState *out)
{
    *out = CHAT_IDLE;
    RunnerState runner;
    if (!runner_state(chat->id, &runner)) {
        return false;
    }
    if (runner.working) {
        *out = CHAT_WORKING;
        return true;
    }
    if (runner_has_queued(chat->id)) {
        *out = CHAT_FAILED;
        return true;
    }
    long long seen_bytes = -1;
    if (!read_seen_bytes(chat->id, &seen_bytes)) {
        return false;
    }
    bool unseen = chat->file_bytes > seen_bytes;
    if (!unseen || !chat->has_run) {
        return true;
    }
    switch (chat->last_outcome) {
    case RUN_DONE:
    case RUN_STOPPED:
        *out = CHAT_NEW;
        break;
    case RUN_FAILED:
    case RUN_CRASHED:
        *out = CHAT_FAILED;
        break;
    }
    return true;
}

const char *chat_state_name(ChatState state)
{
    switch (state) {
    case CHAT_WORKING:
        return "working";
    case CHAT_NEW:
        return "new";
    case CHAT_FAILED:
        return "failed";
    case CHAT_IDLE:
        return "";
    }
    return "";
}

bool chat_mark_seen(const char *id, long long file_bytes)
{
    char path[4200];
    if (!chat_side_path(id, ".seen", path, sizeof path)) {
        return false;
    }
    char text[32];
    int length = snprintf(text, sizeof text, "%lld\n", file_bytes);
    // Reports its own failures.
    return write_file_atomic(path, text, (size_t)length, 0600);
}

int chat_claim_temporary(const char *id)
{
    char path[4200];
    if (!chat_side_path(id, ".temp", path, sizeof path)) {
        return -1;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        report("open %s: %s", path, strerror(errno));
        return -1;
    }
    if (!set_lock(fd, F_WRLCK, false)) {
        report("lock %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

// Whether the UI that made temporary chat id still holds it.
static bool temporary_held(const char *id)
{
    char path[4200];
    if (!chat_side_path(id, ".temp", path, sizeof path)) {
        return true;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        // No claim: made and left before it was claimed, or a claim that
        // failed. Either way no window has it.
        return false;
    }
    struct flock lock;
    memset(&lock, 0, sizeof lock);
    lock.l_type = F_RDLCK;
    lock.l_whence = SEEK_SET;
    bool held = true;
    if (fcntl(fd, F_OFD_GETLK, &lock) == 0) {
        held = lock.l_type != F_UNLCK;
    }
    close(fd);
    return held;
}

void chat_sweep_temporary(void)
{
    constexpr size_t max_swept = 200;
    ChatSummary *chats = calloc(max_swept, sizeof *chats);
    if (chats == nullptr) {
        return;
    }
    size_t count = 0;
    if (chat_list(chats, max_swept, &count)) {
        long long now_s = wall_time_s();
        for (size_t i = 0; i < count; i++) {
            // A chat just made may not be claimed yet.
            bool settled = now_s - chats[i].created_s > 60;
            if (!chats[i].temporary || !settled || temporary_held(chats[i].id)) {
                continue;
            }
            RunnerState state;
            bool idle = runner_state(chats[i].id, &state) && !state.working;
            if (idle) {
                bool deleted = chat_delete(chats[i].id);
                // A failure is reported; the next sweep tries again.
                (void)deleted;
            }
        }
    }
    free(chats);
}
