// Work on a chat runs in a runner: a process of its own, started when work
// is sent and gone once the chat's queue is empty. Nothing else is needed
// to keep chats going in the background; a terminal UI, `phi -p` and
// `phi send` all hand work to the runner and watch the chat's files.
//
// Beside each chat (see chat.h), the runner keeps:
//   <id>.lock    held (an open file description lock) by the runner while
//                it works; holds "PID STARTED_MS TOKEN GENERATION", STARTED_MS being when the
//                current piece of work began, or 0 between pieces.
//                PID is zero during a queue claim or crash recovery.
//   <id>.queue   work waiting, one JSON object per line
//   <id>.steering   in-flight delivery receipt and remaining queue
//   <id>.pending     retractable token, prefixed with - if taken back
//   <id>.queue.lock   stable lock while the queue is atomically replaced
//   <id>.events  what the current response is doing (events.h); left
//                when a piece of work ends, removed as the next begins
//
// The runner (the supervisor) runs each piece of work in a worker process,
// so a stopped or crashed worker ends that piece of work, not the runner:
// it records how the work ended in the chat (a run line) and goes on with
// the queue. A first stop asks the worker to stop; a second kills it.
#pragma once

#include "chat.h"
#include "util.h"
#include <sys/types.h>

typedef enum {
    WORK_PROMPT,
    WORK_STEER,
    WORK_COMPACT,
    WORK_EXTENSION, // explicit window mode; never steering or an ordinary prompt
} WorkKind;

constexpr size_t max_work_images = 16;

typedef struct {
    WorkKind kind;
    // The prompt, or what a compaction's summary should attend to.
    const char *text;
    // The model and effort to use, recorded in the chat as it starts.
    // WORK_EXTENSION may pass two empty strings to inherit at delivery.
    const char *model;
    const char *effort;
    // Absolute paths.
    const char *const *images;
    size_t image_count;
} Work;

// Queues work for chat id and starts a runner if none is working. token
// gets the work's token. A steering message absorbed into an active turn
// shares that turn's run record instead of having a separate one.
[[nodiscard]] bool runner_send(const char *id, const Work *work, char *token, size_t token_size);

// CLI send: decide under the queue lock whether this prompt should steer.
[[nodiscard]] bool runner_send_prompt(const char *id, const Work *work, bool overrides, char *token, size_t token_size);

// Like runner_send, but offer retraction only if this starts an idle chat.
[[nodiscard]] bool runner_submit(const char *id, const Work *work, char *token, size_t token_size, bool *offered);
[[nodiscard]] bool runner_retract(const char *id, const char *token);

// Preview pending steering in submission order. Recall removes just the
// displayed token, and only if the editor can take its complete text.
[[nodiscard]] bool runner_pending_steering(const char *id, Buf *text, Buf *latest);
[[nodiscard]] bool runner_recall_steering(const char *id, const char *token, Buf *text);

// Worker only. Commit all steering between requests, or one specific
// queued steer starting its own turn. Ordinary follow-ups stay queued.
[[nodiscard]] bool runner_commit_steering(Chat *chat, const char *token, Buf *text);

typedef struct {
    bool working;
    pid_t pid;
    char token[24];
    int generation; // runner-local cancellation target; zero for legacy runners
    // When the current piece of work began (wall clock), or 0.
    long long started_ms;
} RunnerState;

[[nodiscard]] bool runner_state(const char *id, RunnerState *out);

// Asks the runner to stop the work in hand: a first time politely, then by
// force. Does nothing if no runner is working.
// A nonempty token targets only that piece, not unrelated active work.
[[nodiscard]] bool runner_stop(const char *id, const char *token);
[[nodiscard]] bool runner_resume(const char *id);

// Whether work is waiting in the queue.
bool runner_has_queued(const char *id);

// The runner process, `phi run ID`. Returns the exit status.
int runner_main(const char *id);

// ---- How chats stand, for the list and the board ----

typedef enum {
    CHAT_WORKING,
    // Work ended since the chat was last shown: done or stopped, or failed.
    CHAT_NEW,
    CHAT_FAILED,
    CHAT_IDLE,
} ChatState;

typedef struct ChatSummary ChatSummary;

[[nodiscard]] bool chat_state(const ChatSummary *chat, ChatState *out);
// "working", "new", "failed", or "" for idle.
const char *chat_state_name(ChatState state);
// Notes that the chat has been shown up to file_bytes of its file
// (<id>.seen); it is new again once its file is longer. Sizes, not times:
// a file's time moves only in clock ticks, so a change in the same tick as
// the mark would go unnoticed.
[[nodiscard]] bool chat_mark_seen(const char *id, long long file_bytes);

// A temporary chat belongs to the terminal UI that made it, which holds a
// lock on <id>.temp for as long as it runs. Returns the lock's descriptor,
// to close when the chat is deleted.
[[nodiscard]] int chat_claim_temporary(const char *id);
// Deletes temporary chats whose UI is gone (it crashed, or was killed).
void chat_sweep_temporary(void);
