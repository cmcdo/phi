// A chat: its settings, and the context items sent to the model, kept both
// in an append-only file. Only the live context stays pinned in memory.
//
// The context is append-only. Items are stored as the exact JSON bytes that
// are sent. Instructions and ordinary tools are frozen at creation for prefix
// caching. Prompt-scoped tools are a worker-only overlay, not part of the file.
//
// File: ~/.local/state/phi2/chats/<id>.jsonl, one JSON object per line:
//   {"phi_chat":1,"id":...,"created":...,"cwd":...,"model":...,"effort":...,
//    "instructions":"...","tools":[...]}      the first line; "temporary":true
//                                              marks a chat deleted on quitting
//   {"item":{...}}                             one context item
//   A tool result may have a sibling "diff" string for display only.
//   An extension may put a local "tag" before "item" on a message.
//   {"settings":{"model":...,"effort":...}}    a later change of model or effort
//   {"usage":{"context_tokens":N}}             how big the context was at the
//                                              last response
//   {"compaction":{...}}                       a summary of everything before
//                                              it: the context starts again here
//   {"run":{"work":TOKEN,"started":MS,"ended":MS,"outcome":"done"|"failed"|
//    "stopped"|"crashed","errors":"..."}}      how a piece of work ended
//                                              (wall-clock milliseconds)
// A line is written with one write() call. Only the process holding the
// chat's lock (see runner.h) writes to an existing chat; others only read.
// A torn last line (from a crash) is dropped by the next writer.
//
// Compaction changes which context items are sent.
// The file keeps every item, so the whole chat can still be shown, but a
// request sends only the latest summary and the items after it.
// <id>.index caches offsets before that summary, never the live context.
// It is disposable and rebuilt from the JSONL when absent or damaged.
//
// Images live beside the chat in <id>.images/, named by the SHA-256 of their
// bytes. An item refers to one as "image_url":"phi-image:NAME", and
// chat_write_item expands that into a base64 data URL while the request is
// written, streaming from a hash-verified temporary file. Images are never held in memory, and
// the expansion is the same every time, so caching is unaffected.
#pragma once

#include "http.h"
#include "util.h"

constexpr size_t max_tools_bytes = 256 * 1024;
constexpr size_t max_diff_bytes = 12 * 1024;

// The largest image Phi accepts. It is decided when the image is added
// and never changed afterwards.
constexpr size_t max_image_bytes = 20 * 1024 * 1024;

typedef struct {
    size_t file_offset;
    unsigned line_bytes; // Whole wrapper, including newline.
    unsigned prefix; // From file_offset to the raw JSON.
    unsigned chunk;
    unsigned offset;
    unsigned length;
    unsigned diff_bytes; // UI text following the JSON, outside its length
    // Distance to the matching tool call/result, or zero if not paired.
    unsigned short partner;
    // Includes video bindings and extracted JPEG/WAV blobs.
    unsigned char has_image;
    // A compaction summary: the context starts here.
    unsigned char summary;
    // On paired calls: the job number for a start, negative for a poll.
    int job;
} ItemSpan;

typedef struct {
    size_t first;
    size_t end;
    size_t bytes;
    char *data;
    // Layout of a complete offscreen chunk, retained after eviction.
    int rows;
    int below;
    int above;
} HistoryChunk;

typedef struct {
    // <sha256 hex>.<png|jpg|gif|webp>
    char name[80];
} ImageRef;

typedef enum {
    RUN_DONE,
    RUN_FAILED,
    RUN_STOPPED,
    RUN_CRASHED,
} RunOutcome;

// The most of a run's error messages kept with it.
constexpr size_t max_run_errors_bytes = 4096;

typedef struct {
    // Where it goes among the items: after this many.
    size_t after_items;
    long long started_ms;
    long long ended_ms;
    RunOutcome outcome;
    // The token runner_send gave the work.
    char work[24];
    // Its error messages, in the chat's run_errors.
    size_t errors_offset;
    size_t errors_length;
} RunRecord;

typedef struct {
    char id[32];
    char path[4096];
    char images_dir[4096];
    int fd;
    // Borrowed by the worker while a prompt is retractable.
    int stage_fd;
    // How much of the file has been read or written: whole lines only.
    size_t file_bytes;
    long long created_s;
    Buf cwd;
    Buf model;
    Buf effort;
    // Stored already encoded as JSON: a quoted string, and an array.
    Buf instructions_json;
    Buf tools_json;
    // Worker-only overlay. Never written to the log or inherited by branches.
    Buf prompt_tools_json;
    // Only a foreground submission can ask its own UI to restart.
    bool can_restart;
    bool restart_requested;
    // Live JSON and previews, plus an index of all items.
    Buf items;
    HistoryChunk *history;
    unsigned history_count;
    ItemSpan *spans;
    size_t count;
    size_t capacity;
    // The first item sent: the latest summary, or 0.
    size_t context_start;
    // The context's size in tokens at the last response; 0 if unknown
    // (before the first response, and after a compaction).
    long long context_tokens;
    bool temporary;
    RunRecord *runs;
    size_t run_count;
    size_t run_capacity;
    Buf run_errors;
} Chat;

// Model requests and tool dispatch must see exactly the same definitions.
static inline const Buf *chat_tools(const Chat *chat)
{
    return chat->prompt_tools_json.length ? &chat->prompt_tools_json : &chat->tools_json;
}

// What the chat list shows of a chat, read without loading all of it.
typedef struct ChatSummary {
    char id[32];
    char cwd[512];
    // The local display name, or the first line of the first message.
    char title[160];
    long long created_s;
    long long modified_s;
    long long modified_ns;
    // The file only grows, so its size marks how far it has got.
    long long file_bytes;
    bool temporary;
    bool starred;
    bool has_run;
    RunOutcome last_outcome;
} ChatSummary;

[[nodiscard]] bool chat_create(Chat *chat, const char *cwd, const char *model, const char *effort,
                               const char *instructions, const char *tools_json, bool temporary);
[[nodiscard]] bool chat_open(Chat *chat, const char *id);
// Read a fixed snapshot without writing even an index. Takes ownership of fd.
[[nodiscard]] bool chat_snapshot(Chat *chat, const char *id, int fd);
// Branch from the current snapshot, omitting the last back user turns.
[[nodiscard]] bool chat_branch(const Chat *source, size_t back, char id[32]);
// Reads lines another process has appended since the chat was opened or
// last refreshed. A line still being written is left for next time.
[[nodiscard]] bool chat_refresh(Chat *chat);
void chat_close(Chat *chat);
// For the lock's holder, after opening: drops a line a crash left unfinished.
[[nodiscard]] bool chat_drop_torn_tail(Chat *chat);

// The path of a file kept beside chat id: suffix ".lock" gives
// ~/.local/state/phi2/chats/<id>.lock. Refuses ids that are not chat ids.
[[nodiscard]] bool chat_side_path(const char *id, const char *suffix, char *out, size_t size);

// Most recent record for this work token, or nullptr if it hasn't finished.
const RunRecord *chat_find_run(const Chat *chat, const char *token);
// Appends a run record to chat id's file. For the lock's holder.
[[nodiscard]] bool chat_record_run(const char *id, const char *work, long long started_ms, long long ended_ms,
                                   RunOutcome outcome, const char *errors, size_t errors_length);
const char *run_outcome_name(RunOutcome outcome);

// The folder the chats are kept in (made if missing).
[[nodiscard]] bool chat_directory(char *out, size_t size);

// Summaries of the chats, most recently changed first: at most capacity,
// the newest. Temporary chats are included, marked.
[[nodiscard]] bool chat_list(ChatSummary *out, size_t capacity, size_t *count);
// The board puts starred chats before the recency cutoff.
[[nodiscard]] bool chat_board_list(ChatSummary *out, size_t capacity, size_t *count);
// Empty restores the automatic title; neither operation edits the JSONL.
[[nodiscard]] bool chat_set_title(const char *id, const char *title);
[[nodiscard]] bool chat_set_starred(const char *id, bool starred);

// Removes chat id and everything kept beside it.
[[nodiscard]] bool chat_delete(const char *id);

// Publish a worker's staged lines in order, then resume direct appends.
[[nodiscard]] bool chat_publish_stage(Chat *chat);

// User message with optional encoded attachments and a local delivery tag.
[[nodiscard]] bool chat_append_user(Chat *chat, const char *text, const Buf *parts, const char *tag);

// Appends one item (a JSON object) to the file and to memory. Line breaks
// in it, which JSON allows only as whitespace, become spaces first.
[[nodiscard]] bool chat_append_item(Chat *chat, const char *json, size_t length);
// Optional local label on the JSONL wrapper, never part of the model item.
// Only for committed messages. Not copied when branching.
constexpr size_t max_chat_tag = 1024;
[[nodiscard]] bool chat_append_tagged(Chat *chat, const char *json, size_t length, const char *tag);
[[nodiscard]] bool chat_item_tag(const Chat *chat, size_t index, Buf *tag);
[[nodiscard]] bool chat_append_result(Chat *chat, const char *json, size_t length, const Buf *diff);
// Appends a compaction summary (a JSON item): requests start from it.
[[nodiscard]] bool chat_append_summary(Chat *chat, const char *json, size_t length);
// Records the context's size in tokens, from a response's usage.
[[nodiscard]] bool chat_set_context_tokens(Chat *chat, long long tokens);
// Records a new model or effort if either differs from the current one.
[[nodiscard]] bool chat_set_settings(Chat *chat, const char *model, const char *effort);

// The JSON of item index, as stored (image references not expanded). Old
// items can fail to load (nullptr) and expire on access two chunks away.
const char *chat_item(const Chat *chat, size_t index, size_t *length_out);
void chat_trim_history(const Chat *chat, unsigned focus);

// Writes item index as sent to the model, with image references expanded.
[[nodiscard]] bool chat_write_item(const Chat *chat, size_t index, HttpSink *sink);
// Warn about inaccessible live attachments without preventing a resume.
void chat_check_images(const Chat *chat);
// Remaining inline URL bytes and decoded audio bytes, including replay.
[[nodiscard]] bool chat_media_budget(const Chat *chat, size_t *media, size_t *audio);

// Copies an image file into the chat's images folder. Accepts PNG, JPEG,
// GIF and WebP up to max_image_bytes. On failure, reason says why in words
// fit for the model or the user.
[[nodiscard]] bool chat_add_image(Chat *chat, const char *source_path, ImageRef *out, Buf *reason);

// File extension from the image header, or an empty string if unsupported.
const char *chat_image_extension(int fd);
// True if the file starts like a PNG, JPEG, GIF or WebP image.
bool chat_file_is_image(const char *path);

// Appends the JSON of an input_image part referring to image.
[[nodiscard]] bool chat_append_image_part(Buf *json, const ImageRef *image);
