// Background jobs: commands that keep running after the tool call that
// started them, after the work, and after the runner, until they end, are
// stopped, or their chat is deleted. For servers, watchers and long builds.
//
// Each job lives in <chats>/<id>.jobs/<n>/, watched by a `phi job DIR`
// process of its own (job_main):
//   command, cwd  what it runs (with bash -c), and where
//   lock          held by the watcher for as long as it runs
//   state         the command's process group, how much output was dropped,
//                 and how it ended
//   output        stdout and stderr; at most 4 MiB is kept, the oldest
//                 dropped first
//   read          how far the model has read the output
//   stdin         a FIFO to the command's standard input
//
// The job functions write what to tell the model to output, and return
// false only when Phi itself fails.
#pragma once

#include "util.h"

typedef struct {
    bool running;
    bool signalled;
    int code; // -1 if the watcher was lost.
    long long elapsed_ms;
} JobView;

// Read-only snapshot for the UI. Does not advance the model's output cursor.
[[nodiscard]] bool job_preview(const char *chat_id, int job, JobView *view, Buf *tail);

// Starts command in the background, in cwd, and reports its first second.
[[nodiscard]] bool job_start(const char *chat_id, const char *cwd, const char *command, Buf *output);
// The output the model has not seen, and how the job is doing; first
// waiting up to wait_s seconds for it to end. A job of 0 lists the jobs.
[[nodiscard]] bool job_output(const char *chat_id, long long job, long long wait_s, Buf *output);
// Writes text to the job's standard input, then reports.
[[nodiscard]] bool job_input(const char *chat_id, long long job, const char *text, size_t length, Buf *output);
// Stops the job: SIGTERM to its process group, then SIGKILL if it stays.
[[nodiscard]] bool job_stop(const char *chat_id, long long job, Buf *output);

// Kills the chat's jobs and removes them, for deleting the chat.
[[nodiscard]] bool jobs_delete(const char *chat_id);

// The watcher: `phi job DIR`. Runs the command and keeps its output.
int job_main(const char *directory);
