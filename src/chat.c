#include "chat.h"
#include "video.h"

#include "jobs.h"
#include "json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>

#include <openssl/evp.h>

constexpr size_t max_items_bytes = 512 * 1024 * 1024;
constexpr size_t max_setting_bytes = 256;
constexpr size_t max_cwd_bytes = 4096;
constexpr size_t max_instructions_bytes = 256 * 1024;
constexpr size_t max_line_bytes = 64 * 1024 * 1024;
constexpr char image_marker[] = "\"image_url\":\"phi-image:";
constexpr char audio_marker[] = "\"audio_url\":\"phi-image:";
static_assert(sizeof image_marker == sizeof audio_marker);

static const char *next_media(const char *start, size_t length)
{
    const char *image = memmem(start, length, image_marker, sizeof image_marker - 1);
    const char *audio = memmem(start, image ? (size_t)(image - start) : length, audio_marker, sizeof audio_marker - 1);
    return audio ? audio : image;
}

// Base64 turns every 3 bytes into 4, so read a multiple of 3 at a time.
constexpr size_t image_read_bytes = 3 * 16 * 1024;
constexpr size_t image_copy_bytes = 64 * 1024;

static void chat_init(Chat *chat)
{
    chat->id[0] = '\0';
    chat->path[0] = '\0';
    chat->images_dir[0] = '\0';
    chat->fd = -1;
    chat->stage_fd = -1;
    chat->file_bytes = 0;
    chat->created_s = 0;
    buf_init(&chat->cwd, max_cwd_bytes);
    buf_init(&chat->model, max_setting_bytes);
    buf_init(&chat->effort, max_setting_bytes);
    buf_init(&chat->instructions_json, max_instructions_bytes);
    buf_init(&chat->tools_json, max_tools_bytes);
    buf_init(&chat->prompt_tools_json, max_tools_bytes);
    chat->can_restart = false;
    chat->restart_requested = false;
    buf_init(&chat->items, max_items_bytes);
    chat->history = nullptr;
    chat->history_count = 0;
    chat->spans = nullptr;
    chat->count = 0;
    chat->capacity = 0;
    chat->context_start = 0;
    chat->context_tokens = 0;
    chat->temporary = false;
    chat->runs = nullptr;
    chat->run_count = 0;
    chat->run_capacity = 0;
    buf_init(&chat->run_errors, max_items_bytes);
}

void chat_close(Chat *chat)
{
    if (chat->fd >= 0) {
        close(chat->fd);
        chat->fd = -1;
    }
    buf_free(&chat->cwd);
    buf_free(&chat->model);
    buf_free(&chat->effort);
    buf_free(&chat->instructions_json);
    buf_free(&chat->tools_json);
    buf_free(&chat->prompt_tools_json);
    buf_free(&chat->items);
    for (unsigned i = 0; i < chat->history_count; i++) {
        free(chat->history[i].data);
    }
    free(chat->history);
    chat->history = nullptr;
    chat->history_count = 0;
    free(chat->spans);
    chat->spans = nullptr;
    chat->count = 0;
    chat->capacity = 0;
    free(chat->runs);
    chat->runs = nullptr;
    chat->run_count = 0;
    chat->run_capacity = 0;
    buf_free(&chat->run_errors);
}

static bool chats_directory(char *out, size_t out_size)
{
    char state[4096];
    if (!phi_directory(XDG_STATE, state, sizeof state)) {
        return false;
    }
    int needed = snprintf(out, out_size, "%s/chats", state);
    if (needed < 0 || (size_t)needed >= out_size) {
        report("chats directory path is too long");
        return false;
    }
    return make_directories(out, 0700);
}

static bool valid_id(const char *id);

bool chat_directory(char *out, size_t size)
{
    return chats_directory(out, size);
}

bool chat_side_path(const char *id, const char *suffix, char *out, size_t size)
{
    if (!valid_id(id)) {
        report("not a chat id: %s", id);
        return false;
    }
    char directory[4096];
    if (!chats_directory(directory, sizeof directory)) {
        return false;
    }
    int needed = snprintf(out, size, "%s/%s%s", directory, id, suffix);
    if (needed < 0 || (size_t)needed >= size) {
        report("chat path is too long");
        return false;
    }
    return true;
}

// Sets the chat's file path and images folder from its id.
static bool set_paths(Chat *chat)
{
    char directory[4096];
    if (!chats_directory(directory, sizeof directory)) {
        return false;
    }
    int needed = snprintf(chat->path, sizeof chat->path, "%s/%s.jsonl", directory, chat->id);
    int images_needed = snprintf(chat->images_dir, sizeof chat->images_dir, "%s/%s.images", directory, chat->id);
    if (needed < 0 || (size_t)needed >= sizeof chat->path || images_needed < 0 ||
        (size_t)images_needed >= sizeof chat->images_dir) {
        report("chat path is too long");
        return false;
    }
    return true;
}

// Ids are made of letters, digits and dashes, so they are safe in paths.
static bool valid_id(const char *id)
{
    size_t length = strlen(id);
    if (length == 0 || length >= sizeof ((Chat *)nullptr)->id) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        char character = id[i];
        bool allowed = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                       (character >= '0' && character <= '9') || character == '-';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

static bool make_id(char *out, size_t out_size)
{
    time_t now = time(nullptr);
    struct tm local;
    if (localtime_r(&now, &local) == nullptr) {
        report("reading the local time failed");
        return false;
    }
    unsigned char random[3];
    if (!random_bytes(random, sizeof random)) {
        return false;
    }
    int needed = snprintf(out, out_size, "%04d%02d%02d-%02d%02d%02d-%02x%02x%02x", local.tm_year + 1900,
                          local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec, random[0],
                          random[1], random[2]);
    if (needed < 0 || (size_t)needed >= out_size) {
        report("chat id does not fit");
        return false;
    }
    return true;
}

static bool append_line(Chat *chat, const Buf *line)
{
    int fd = chat->fd;
    if (chat->stage_fd >= 0) {
        fd = chat->stage_fd;
    }
    if (!write_all_fd(fd, line->data, line->length, chat->path)) {
        return false;
    }
    chat->file_bytes += line->length;
    return true;
}

bool chat_publish_stage(Chat *chat)
{
    struct stat info;
    if (fstat(chat->stage_fd, &info) != 0) {
        report("stat staged prompt: %s", strerror(errno));
        return false;
    }
    if (info.st_size > 0) {
        size_t length = (size_t)info.st_size;
        const char *data = mmap(nullptr, length, PROT_READ, MAP_PRIVATE, chat->stage_fd, 0);
        if (data == MAP_FAILED) {
            report("map staged prompt: %s", strerror(errno));
            return false;
        }
        // A killed worker can leave a torn final line. Never append a run
        // record to it. Live offsets already include the staged bytes.
        while (length && data[length - 1] != '\n') {
            length--;
        }
        bool ok = write_all_fd(chat->fd, data, length, chat->path);
        munmap((void *)data, (size_t)info.st_size);
        if (!ok) {
            return false;
        }
    }
    chat->stage_fd = -1;
    return true;
}

// Only fold a report with Phi's own status line and a matching start.
// Failed requests, listings (job 0) and unmatched calls stay visible.
static int reported_job(const Chat *chat, const JsonDoc *call, const JsonDoc *result)
{
    int name = json_get(call, 0, "name");
    bool start = json_string_is(call, name, "job_start");
    if (!start && !json_string_is(call, name, "job_output")) {
        return 0;
    }
    Buf text;
    buf_init(&text, 64 * 1024);
    int job = 0;
    int output = json_get(result, 0, "output");
    if (output >= 0 && result->tokens[output].type == JSON_STRING && json_string_value(result, output, &text)) {
        const char *last = strrchr(text.data, '\n');
        int number = 0;
        char colon = 0;
        if (last != nullptr && sscanf(last + 1, "[job %9d%c", &number, &colon) == 2 && number > 0 && colon == ':') {
            if (start) {
                job = number;
            } else {
                for (size_t i = chat->count; i > 0; i--) {
                    if (chat->spans[i - 1].job == number || chat->spans[i - 1].job == -number) {
                        job = -number;
                        break;
                    }
                }
            }
        }
    }
    buf_free(&text);
    return job;
}

// Pair once, on arrival. The nearest unmatched call with this id wins;
// the transcript never scans backwards or forwards to draw a frame.
static void pair_result(Chat *chat, const char *json, size_t length)
{
    constexpr size_t max_distance = 256;
    constexpr char marker[] = "\"function_call_output\"";
    if (memmem(json, length, marker, sizeof marker - 1) == nullptr) {
        return;
    }
    JsonDoc result;
    if (!json_parse(json, length, &result)) {
        return;
    }
    const char *id;
    size_t bytes;
    if (!json_string_is(&result, json_get(&result, 0, "type"), "function_call_output") ||
        !json_raw(&result, json_get(&result, 0, "call_id"), &id, &bytes)) {
        json_free(&result);
        return;
    }
    for (size_t distance = 1; distance <= chat->count - chat->context_start && distance <= max_distance; distance++) {
        ItemSpan *span = &chat->spans[chat->count - distance];
        const char *text = chat->items.data + span->offset;
        if (span->partner != 0 || memmem(text, span->length, id, bytes) == nullptr) {
            continue;
        }
        JsonDoc call;
        if (!json_parse(text, span->length, &call)) {
            break;
        }
        const char *candidate;
        size_t n;
        bool match = json_string_is(&call, json_get(&call, 0, "type"), "function_call") &&
                     json_raw(&call, json_get(&call, 0, "call_id"), &candidate, &n) && n == bytes &&
                     memcmp(candidate, id, n) == 0;
        if (match) {
            span->job = reported_job(chat, &call, &result);
        }
        json_free(&call);
        if (match) {
            span->partner = (unsigned short)distance;
            chat->spans[chat->count].partner = (unsigned short)distance;
            break;
        }
    }
    json_free(&result);
}

static bool finish_chunk(Chat *chat, size_t bytes)
{
    HistoryChunk *grown = reallocarray(chat->history, chat->history_count + 1, sizeof *grown);
    if (grown == nullptr) {
        report("out of memory indexing chat history");
        return false;
    }
    chat->history = grown;
    grown[chat->history_count] = (HistoryChunk){.first = chat->context_start, .end = chat->count, .bytes = bytes};
    chat->history_count++;
    chat->context_start = chat->count;
    return true;
}

static bool remember_item(Chat *chat, const char *json, size_t length, bool summary, const Buf *diff,
                          size_t line_start, size_t line_bytes, size_t prefix)
{
    if (chat->count == chat->capacity) {
        size_t capacity = chat->capacity * 2;
        if (capacity == 0) {
            capacity = 256;
        }
        ItemSpan *grown = realloc(chat->spans, capacity * sizeof *grown);
        if (grown == nullptr) {
            report("out of memory for %zu chat items", capacity);
            return false;
        }
        chat->spans = grown;
        chat->capacity = capacity;
    }
    if (summary && chat->count > chat->context_start) {
        if (!finish_chunk(chat, chat->items.length)) {
            return false;
        }
        buf_free(&chat->items);
    }
    size_t offset = chat->items.length;
    if (!buf_append(&chat->items, json, length) ||
        (diff != nullptr && !buf_append(&chat->items, diff->data, diff->length))) {
        return false;
    }
    ItemSpan *span = &chat->spans[chat->count];
    memset(span, 0, sizeof *span);
    span->chunk = chat->history_count;
    span->offset = (unsigned)offset;
    span->length = (unsigned)length;
    span->file_offset = line_start;
    span->line_bytes = (unsigned)line_bytes;
    span->prefix = (unsigned)prefix;
    // Only previews need the wrapper decoded again. Otherwise read raw JSON directly.
    if (diff != nullptr && diff->length > 0) {
        span->diff_bytes = (unsigned)diff->length;
    }
    span->has_image = next_media(json, length) != nullptr ||
                      memmem(json, length, VIDEO_REF, sizeof VIDEO_REF - 1) != nullptr;
    span->summary = summary;
    pair_result(chat, json, length);
    if (summary) {
        chat->context_start = chat->count;
        chat->context_tokens = 0;
    }
    chat->count++;
    return true;
}

static bool create_chat(Chat *chat, const char *cwd, const char *model, const char *effort,
                        const char *instructions_json, const char *tools_json, bool temporary)
{
    chat_init(chat);
    if (!make_id(chat->id, sizeof chat->id) || !set_paths(chat)) {
        chat_close(chat);
        return false;
    }
    chat->created_s = wall_time_s();
    chat->temporary = temporary;
    bool ok = buf_append_str(&chat->cwd, cwd) && buf_append_str(&chat->model, model) &&
              buf_append_str(&chat->effort, effort) &&
              buf_append_str(&chat->instructions_json, instructions_json) &&
              buf_append_str(&chat->tools_json, tools_json);
    if (!ok) {
        chat_close(chat);
        return false;
    }
    chat->fd = open(chat->path, O_RDWR | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0600);
    if (chat->fd < 0) {
        report("create %s: %s", chat->path, strerror(errno));
        chat_close(chat);
        return false;
    }
    Buf line;
    buf_init(&line, max_line_bytes);
    ok = buf_appendf(&line, "{\"phi_chat\":1,\"id\":\"%s\",\"created\":%lld,\"cwd\":", chat->id, chat->created_s) &&
         json_append_string(&line, cwd, strlen(cwd)) && buf_append_str(&line, ",\"model\":") &&
         json_append_string(&line, model, strlen(model)) && buf_append_str(&line, ",\"effort\":") &&
         json_append_string(&line, effort, strlen(effort)) && buf_append_str(&line, ",\"instructions\":") &&
         buf_append(&line, chat->instructions_json.data, chat->instructions_json.length) &&
         buf_append_str(&line, ",\"tools\":") && buf_append(&line, chat->tools_json.data, chat->tools_json.length);
    if (ok && temporary) {
        ok = buf_append_str(&line, ",\"temporary\":true");
    }
    ok = ok && buf_append_str(&line, "}\n");
    if (ok) {
        ok = append_line(chat, &line);
    }
    buf_free(&line);
    if (!ok) {
        chat_close(chat);
        return false;
    }
    return true;
}

bool chat_create(Chat *chat, const char *cwd, const char *model, const char *effort, const char *instructions,
                 const char *tools_json, bool temporary)
{
    Buf encoded;
    buf_init(&encoded, max_instructions_bytes);
    bool ok = json_append_string(&encoded, instructions, strlen(instructions)) &&
              create_chat(chat, cwd, model, effort, encoded.data, tools_json, temporary);
    buf_free(&encoded);
    return ok;
}

// Writes {"KEY":JSON} and remembers the item.
static bool append_item_line(Chat *chat, const char *key, const char *json, size_t length, bool summary,
                             const Buf *diff, const char *tag)
{
    size_t room = chat->items.limit_bytes - chat->items.length;
    if (summary) {
        room = chat->items.limit_bytes;
    }
    if (length > room || (diff != nullptr && (diff->length > max_diff_bytes || diff->length > room - length))) {
        report("chat storage limit reached; item not appended");
        return false;
    }
    Buf line;
    buf_init(&line, max_line_bytes);
    if (!buf_append_str(&line, "{") ||
        (tag && (!buf_append_str(&line, "\"tag\":") || !json_append_string(&line, tag, strlen(tag)) ||
                 !buf_append_str(&line, ","))) || !buf_appendf(&line, "\"%s\":", key)) {
        buf_free(&line);
        return false;
    }
    size_t item_start = line.length;
    bool built = buf_append(&line, json, length);
    if (diff != nullptr && diff->length > 0) {
        built = built && buf_append_str(&line, ",\"diff\":") && json_append_string(&line, diff->data, diff->length);
    }
    if (!built || !buf_append_str(&line, "}\n")) {
        buf_free(&line);
        return false;
    }
    // JSON strings cannot hold raw line breaks, so any here are whitespace
    // and can become spaces without changing the item's meaning.
    for (size_t i = item_start; i < item_start + length; i++) {
        if (line.data[i] == '\n' || line.data[i] == '\r') {
            line.data[i] = ' ';
        }
    }
    bool ok = append_line(chat, &line);
    if (ok) {
        ok = remember_item(chat, line.data + item_start, length, summary, diff,
                           chat->file_bytes - line.length, line.length, item_start);
    }
    buf_free(&line);
    return ok;
}

// Adds the user's message: the text, then any media attached to it.
bool chat_append_user(Chat *chat, const char *text, const Buf *parts, const char *tag)
{
    Buf item;
    buf_init(&item, max_line_bytes);
    bool ok = buf_append_str(&item, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                                    "\"text\":") &&
              json_append_string(&item, text, strlen(text)) && buf_append_str(&item, "}");
    if (parts && parts->length) ok = ok && buf_append(&item, parts->data, parts->length);
    ok = ok && buf_append_str(&item, "]}");
    if (ok && tag) {
        ok = chat_append_tagged(chat, item.data, item.length, tag);
    } else if (ok) {
        ok = chat_append_item(chat, item.data, item.length);
    }
    buf_free(&item);
    return ok;
}

bool chat_append_item(Chat *chat, const char *json, size_t length)
{
    return append_item_line(chat, "item", json, length, false, nullptr, nullptr);
}

bool chat_append_result(Chat *chat, const char *json, size_t length, const Buf *diff)
{
    return append_item_line(chat, "item", json, length, false, diff, nullptr);
}

bool chat_append_summary(Chat *chat, const char *json, size_t length)
{
    return append_item_line(chat, "compaction", json, length, true, nullptr, nullptr);
}

bool chat_set_context_tokens(Chat *chat, long long tokens)
{
    Buf line;
    buf_init(&line, 256);
    bool ok = buf_appendf(&line, "{\"usage\":{\"context_tokens\":%lld}}\n", tokens) && append_line(chat, &line);
    buf_free(&line);
    if (ok) {
        chat->context_tokens = tokens;
    }
    return ok;
}

bool chat_set_settings(Chat *chat, const char *model, const char *effort)
{
    bool same_model = strcmp(chat->model.data, model) == 0;
    bool same_effort = strcmp(chat->effort.data, effort) == 0;
    if (same_model && same_effort) {
        return true;
    }
    Buf line;
    buf_init(&line, 4096);
    bool ok = buf_append_str(&line, "{\"settings\":{\"model\":") && json_append_string(&line, model, strlen(model)) &&
              buf_append_str(&line, ",\"effort\":") && json_append_string(&line, effort, strlen(effort)) &&
              buf_append_str(&line, "}}\n");
    if (ok) {
        ok = append_line(chat, &line);
    }
    buf_free(&line);
    if (!ok) {
        return false;
    }
    buf_clear(&chat->model);
    buf_clear(&chat->effort);
    return buf_append_str(&chat->model, model) && buf_append_str(&chat->effort, effort);
}

void chat_trim_history(const Chat *chat, unsigned focus)
{
    for (unsigned i = 0; i < chat->history_count; i++) {
        if (chat->history[i].data != nullptr && (i + 1 < focus || i > focus + 1)) {
            free(chat->history[i].data);
            chat->history[i].data = nullptr;
        }
    }
}

static bool read_at(int fd, size_t offset, char *out, size_t bytes)
{
    while (bytes > 0) {
        ssize_t n = pread(fd, out, bytes, (off_t)offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        offset += (size_t)n;
        out += n;
        bytes -= (size_t)n;
    }
    return true;
}

bool chat_append_tagged(Chat *chat, const char *json, size_t length, const char *tag)
{
    return chat->stage_fd < 0 && strlen(tag) <= max_chat_tag &&
           append_item_line(chat, "item", json, length, false, nullptr, tag);
}

bool chat_item_tag(const Chat *chat, size_t index, Buf *tag)
{
    buf_clear(tag);
    if (index >= chat->count) return false;
    const ItemSpan *span = &chat->spans[index];
    // Ordinary items don't need any IO. Decode just the wrapper prefix,
    // completing its missing item with null, even for evicted history.
    char prefix[6 * max_chat_tag + 64];
    size_t n = span->prefix;
    if (n <= strlen("{\"item\":") || span->summary || n > sizeof prefix - 5) return true;
    if (!read_at(chat->fd, span->file_offset, prefix, n)) return false;
    if (memcmp(prefix, "{\"tag\":", 7)) return true;
    memcpy(prefix + n, "null}", 5);
    JsonDoc doc;
    if (!json_parse(prefix, n + 5, &doc)) return false;
    bool ok = json_string_value(&doc, json_get(&doc, 0, "tag"), tag);
    json_free(&doc);
    return ok;
}

static bool restore_preview(int fd, const ItemSpan *span, char *out)
{
    char *line = malloc(span->line_bytes);
    JsonDoc doc;
    if (line == nullptr || !read_at(fd, span->file_offset, line, span->line_bytes) ||
        !json_parse(line, span->line_bytes, &doc)) {
        free(line);
        return false;
    }
    Buf diff;
    buf_init(&diff, max_diff_bytes);
    const char *raw;
    size_t length;
    bool ok = json_raw(&doc, json_get(&doc, 0, "item"), &raw, &length) && length == span->length &&
              json_string_value(&doc, json_get(&doc, 0, "diff"), &diff) && diff.length == span->diff_bytes;
    if (ok) {
        memcpy(out, raw, length);
        memcpy(out + length, diff.data, diff.length);
    }
    buf_free(&diff);
    json_free(&doc);
    free(line);
    return ok;
}

static bool load_chunk(const Chat *chat, unsigned index)
{
    chat_trim_history(chat, index);
    HistoryChunk *chunk = &chat->history[index];
    char *data = malloc(chunk->bytes);
    if (data == nullptr) {
        report("out of memory loading chat history");
        return false;
    }
    for (size_t i = chunk->first; i < chunk->end; i++) {
        const ItemSpan *span = &chat->spans[i];
        char *out = data + span->offset;
        bool ok;
        if (span->diff_bytes > 0) {
            ok = restore_preview(chat->fd, span, out);
        } else {
            ok = read_at(chat->fd, span->file_offset + span->prefix, out, span->length);
        }
        if (!ok) {
            report("cannot reload item %zu of %s", i, chat->path);
            free(data);
            return false;
        }
    }
    chunk->data = data;
    return true;
}

const char *chat_item(const Chat *chat, size_t index, size_t *length_out)
{
    const ItemSpan *span = &chat->spans[index];
    const char *data = chat->items.data;
    if (span->chunk < chat->history_count) {
        HistoryChunk *chunk = &chat->history[span->chunk];
        if (chunk->data == nullptr && !load_chunk(chat, span->chunk)) {
            *length_out = 0;
            return nullptr;
        }
        data = chunk->data;
    }
    *length_out = span->length;
    return data + span->offset;
}

// ---- Images -------------------------------------------------------------

typedef enum {
    IMAGE_NONE,
    IMAGE_PNG,
    IMAGE_JPEG,
    IMAGE_GIF,
    IMAGE_WEBP,
} ImageKind;

static ImageKind image_kind(const unsigned char *header, size_t length)
{
    if (length >= 8 && memcmp(header, "\x89PNG\r\n\x1a\n", 8) == 0) {
        return IMAGE_PNG;
    }
    if (length >= 3 && header[0] == 0xff && header[1] == 0xd8 && header[2] == 0xff) {
        return IMAGE_JPEG;
    }
    if (length >= 6 && (memcmp(header, "GIF87a", 6) == 0 || memcmp(header, "GIF89a", 6) == 0)) {
        return IMAGE_GIF;
    }
    if (length >= 12 && memcmp(header, "RIFF", 4) == 0 && memcmp(header + 8, "WEBP", 4) == 0) {
        return IMAGE_WEBP;
    }
    return IMAGE_NONE;
}

static const char *image_extension(ImageKind kind)
{
    switch (kind) {
    case IMAGE_PNG:
        return "png";
    case IMAGE_JPEG:
        return "jpg";
    case IMAGE_GIF:
        return "gif";
    case IMAGE_WEBP:
        return "webp";
    case IMAGE_NONE:
        break;
    }
    return "";
}

// The MIME type for a stored image's name, or nullptr if it is not one of ours.
static const char *mime_for_name(const char *name, size_t length)
{
    if (length >= sizeof ((ImageRef *)nullptr)->name || length <= 64) {
        return nullptr;
    }
    for (size_t i = 0; i < 64; i++) {
        char c = name[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) {
            return nullptr;
        }
    }
    static const char *const extensions[] = {".png", ".jpg", ".gif", ".webp", ".wav"};
    static const char *const types[] = {"image/png", "image/jpeg", "image/gif", "image/webp", "audio/wav"};
    for (size_t i = 0; i < sizeof types / sizeof *types; i++) {
        size_t extension_length = strlen(extensions[i]);
        if (length == 64 + extension_length && memcmp(name + 64, extensions[i], extension_length) == 0) {
            return types[i];
        }
    }
    return nullptr;
}

// Stored images are immutable. Link only those referenced by the prefix;
// either chat can then be deleted without invalidating the other.
static bool branch_images(const Chat *source, const Chat *branch, const char *item, size_t length)
{
    if (!make_directories(branch->images_dir, 0700)) {
        return false;
    }
    const char *end = item + length;
    const char *p = item;
    while (p < end) {
        const char *video = memmem(p, (size_t)(end - p), VIDEO_REF, sizeof VIDEO_REF - 1);
        p = next_media(p, (size_t)(end - p));
        bool binding = video && (!p || video < p);
        if (binding) p = video;
        if (p == nullptr) break;
        const char *name = p + (binding ? sizeof VIDEO_REF : sizeof image_marker) - 1;
        p = memchr(name, '"', (size_t)(end - name));
        if (!p) return false;
        if (binding) {
            // A private path binding is linked on branch but never expanded on the wire.
            if (p - name != 68 || memcmp(name + 64, ".vid", 4) ||
                strspn(name, "0123456789abcdef") != 64) return false;
        } else if (mime_for_name(name, (size_t)(p - name)) == nullptr) {
            return false;
        }
        char from[4200];
        char to[4200];
        snprintf(from, sizeof from, "%s/%.*s", source->images_dir, (int)(p - name), name);
        snprintf(to, sizeof to, "%s/%.*s", branch->images_dir, (int)(p - name), name);
        if (link(from, to) != 0 && errno != EEXIST) {
            report("branch image %s: %s", from, strerror(errno));
            return false;
        }
    }
    return true;
}

bool chat_branch(const Chat *source, size_t back, char id[32])
{
    size_t count = source->count;
    while (back > 0 && count > 0) {
        size_t length;
        count--;
        const char *item = chat_item(source, count, &length);
        JsonDoc doc;
        if (item == nullptr || !json_parse(item, length, &doc)) {
            return false;
        }
        if (!source->spans[count].summary && json_string_is(&doc, json_get(&doc, 0, "role"), "user")) {
            back--;
        }
        json_free(&doc);
    }
    if (back > 0 || source->temporary) {
        report("cannot branch here: temporary chat or not enough prompts");
        return false;
    }
    Chat branch;
    if (!create_chat(&branch, source->cwd.data, source->model.data, source->effort.data,
                     source->instructions_json.data, source->tools_json.data, false)) {
        return false;
    }
    snprintf(id, 32, "%s", branch.id);
    bool ok = true;
    for (size_t i = 0; ok && i < count; i++) {
        size_t length;
        const char *item = chat_item(source, i, &length);
        const ItemSpan *span = &source->spans[i];
        if (item == nullptr || (span->has_image && !branch_images(source, &branch, item, length))) {
            ok = false;
            break;
        }
        if (span->summary) {
            ok = chat_append_summary(&branch, item, length);
        } else {
            Buf diff = {.data = (char *)item + length, .length = span->diff_bytes};
            ok = chat_append_result(&branch, item, length, &diff);
        }
        // Only writing the branch; don't retain a second copy of the chat.
        buf_clear(&branch.items);
        branch.count = 0;
    }
    if (ok && count == source->count && source->context_tokens > 0) {
        ok = chat_set_context_tokens(&branch, source->context_tokens);
    }
    chat_close(&branch);
    if (!ok) {
        bool removed = chat_delete(id);
        (void)removed;
    }
    return ok;
}

const char *chat_image_extension(int fd)
{
    unsigned char header[12];
    ssize_t length = pread(fd, header, sizeof header, 0);
    if (length <= 0) {
        return "";
    }
    return image_extension(image_kind(header, (size_t)length));
}

bool chat_file_is_image(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    bool image = *chat_image_extension(fd) != '\0';
    close(fd);
    return image;
}

bool chat_append_image_part(Buf *json, const ImageRef *image)
{
    return buf_appendf(json, "{\"type\":\"input_image\",\"image_url\":\"phi-image:%s\"}", image->name);
}

// Records why an image was refused, for the model or the user, and returns false.
[[gnu::format(printf, 2, 3)]] static bool refuse(Buf *reason, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    char message[1024];
    vsnprintf(message, sizeof message, format, arguments);
    va_end(arguments);
    buf_clear(reason);
    if (!buf_append_str(reason, message)) {
        report("%s", message);
    }
    return false;
}

static bool sha256_hex(EVP_MD_CTX *digest, char *out, size_t out_size)
{
    unsigned char hash[32];
    unsigned int hash_length = 0;
    if (EVP_DigestFinal_ex(digest, hash, &hash_length) != 1 || hash_length != sizeof hash || out_size < 65) {
        return false;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof hash; i++) {
        out[i * 2] = hex[hash[i] >> 4];
        out[i * 2 + 1] = hex[hash[i] & 15];
    }
    out[64] = '\0';
    return true;
}

// Copies fd (positioned at the start) to the open temporary file while
// hashing it. Fails if more than max_image_bytes arrive.
static bool copy_and_hash(int fd, int temporary, EVP_MD_CTX *digest, Buf *reason)
{
    unsigned char *chunk = malloc(image_copy_bytes);
    if (chunk == nullptr) {
        return refuse(reason, "out of memory");
    }
    size_t total = 0;
    bool ok = true;
    while (ok) {
        ssize_t got = read(fd, chunk, image_copy_bytes);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            ok = refuse(reason, "reading the image failed: %s", strerror(errno));
            break;
        }
        if (got == 0) {
            break;
        }
        total += (size_t)got;
        if (total > max_image_bytes) {
            ok = refuse(reason, "the image grew past %zu MiB while being copied", max_image_bytes >> 20);
            break;
        }
        if (EVP_DigestUpdate(digest, chunk, (size_t)got) != 1) {
            ok = refuse(reason, "hashing the image failed");
            break;
        }
        size_t done = 0;
        while (ok && done < (size_t)got) {
            ssize_t written = write(temporary, chunk + done, (size_t)got - done);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                ok = refuse(reason, "saving the image failed: %s", strerror(errno));
                break;
            }
            done += (size_t)written;
        }
    }
    free(chunk);
    return ok;
}

static bool snapshot_image(int fd, int temporary, char hash[65], Buf *reason)
{
    EVP_MD_CTX *digest = EVP_MD_CTX_new();
    bool ok = digest != nullptr && EVP_DigestInit_ex(digest, EVP_sha256(), nullptr) == 1;
    if (!ok) {
        ok = refuse(reason, "SHA-256 is unavailable");
    }
    ok = ok && copy_and_hash(fd, temporary, digest, reason);
    if (ok && !sha256_hex(digest, hash, 65)) {
        ok = refuse(reason, "hashing the image failed");
    }
    EVP_MD_CTX_free(digest);
    return ok;
}

// Hash into a private copy. Rewinding the original would let a concurrent
// edit change bytes after verification, while the request is streaming.
static int verified_image(int source, const char *name, Buf *reason)
{
    int fd = open("/tmp", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        refuse(reason, "cannot stage image: %s", strerror(errno));
        return -1;
    }
    char hash[65];
    bool ok = snapshot_image(source, fd, hash, reason);
    if (ok && memcmp(hash, name, 64) != 0) {
        ok = refuse(reason, "SHA-256 mismatch; restore the original image");
    }
    if (ok && lseek(fd, 0, SEEK_SET) < 0) {
        ok = refuse(reason, "cannot rewind image: %s", strerror(errno));
    }
    if (!ok) {
        close(fd);
        return -1;
    }
    return fd;
}

// A null sink checks availability and size without reading image contents.
static bool write_image(const Chat *chat, size_t index, const char *name, size_t name_length, HttpSink *sink)
{
    const char *mime = mime_for_name(name, name_length);
    if (mime == nullptr) {
        report("chat %s item %zu: invalid image name", chat->id, index + 1);
        return false;
    }
    char path[4200];
    snprintf(path, sizeof path, "%s/%.*s", chat->images_dir, (int)name_length, name);
    int source = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (source < 0) {
        report("chat %s item %zu: cannot open image %s: %s", chat->id, index + 1, path, strerror(errno));
        return false;
    }
    struct stat info;
    if (fstat(source, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        (unsigned long long)info.st_size > max_image_bytes) {
        close(source);
        report("chat %s item %zu: invalid image file or size: %s", chat->id, index + 1, path);
        return false;
    }
    if (sink == nullptr) {
        close(source);
        return true;
    }
    Buf reason;
    buf_init(&reason, 1024);
    int fd = verified_image(source, name, &reason);
    close(source);
    if (fd < 0) {
        report("chat %s item %zu: image %s: %.*s", chat->id, index + 1, path, (int)reason.length, reason.data);
    }
    buf_free(&reason);
    if (fd < 0) {
        return false;
    }
    unsigned char *raw = malloc(image_read_bytes);
    unsigned char *encoded = malloc(image_read_bytes / 3 * 4 + 1);
    bool ok = raw != nullptr && encoded != nullptr;
    if (!ok) {
        report("out of memory for image encoding");
    }
    ok = ok && http_sink_write_str(sink, "data:") && http_sink_write_str(sink, mime) &&
         http_sink_write_str(sink, ";base64,");
    while (ok) {
        // Fill the whole buffer before encoding, so padding only ever
        // appears at the very end of the image.
        size_t filled = 0;
        while (filled < image_read_bytes) {
            ssize_t got = read(fd, raw + filled, image_read_bytes - filled);
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got < 0) {
                report("read %s: %s", path, strerror(errno));
                ok = false;
                break;
            }
            if (got == 0) {
                break;
            }
            filled += (size_t)got;
        }
        if (!ok || filled == 0) {
            break;
        }
        int encoded_length = EVP_EncodeBlock(encoded, raw, (int)filled);
        ok = http_sink_write(sink, encoded, (size_t)encoded_length);
        if (filled < image_read_bytes) {
            break;
        }
    }
    free(raw);
    free(encoded);
    close(fd);
    return ok;
}

bool chat_write_item(const Chat *chat, size_t index, HttpSink *sink)
{
    size_t length = 0;
    const char *json = chat_item(chat, index, &length);
    if (json == nullptr) {
        return false;
    }
    if (!chat->spans[index].has_image) {
        return sink == nullptr || http_sink_write(sink, json, length);
    }
    size_t marker_length = sizeof image_marker - 1;
    // What precedes "phi-image:" up to and including the opening quote.
    size_t keep_length = marker_length - strlen("phi-image:");
    size_t position = 0;
    while (position < length) {
        const char *marker = next_media(json + position, length - position);
        // Project saved video bindings as text only on the Codex wire. Never
        // change the stored message or expose the local recording path.
        if (sink && !video_native(chat)) {
            const char *ref = memmem(json + position, length - position, VIDEO_REF, sizeof VIDEO_REF - 1);
            if (ref && (!marker || ref < marker)) {
                const char *id = ref + sizeof VIDEO_REF - 1;
                if (json + length - id < 70 || memcmp(id + 64, ".vid\"}", 6) ||
                    strspn(id, "0123456789abcdef") != 64) return false;
                if (!http_sink_write(sink, json + position, (size_t)(ref - (json + position))) ||
                    !http_sink_write_str(sink, "{\"type\":\"input_text\",\"text\":\"Attached video_id: ") ||
                    !http_sink_write(sink, id, 70)) return false;
                position = (size_t)(id + 70 - json);
                continue;
            }
        }
        if (marker == nullptr) {
            return sink == nullptr || http_sink_write(sink, json + position, length - position);
        }
        size_t marker_at = (size_t)(marker - json);
        if (sink != nullptr && !http_sink_write(sink, json + position, marker_at + keep_length - position)) {
            return false;
        }
        const char *name = marker + marker_length;
        const char *name_end = memchr(name, '"', length - (size_t)(name - json));
        if (name_end == nullptr) {
            report("chat %s has an unterminated image reference", chat->id);
            return false;
        }
        if (!write_image(chat, index, name, (size_t)(name_end - name), sink)) {
            return false;
        }
        position = (size_t)(name_end - json);
    }
    return true;
}

bool chat_media_budget(const Chat *chat, size_t *media, size_t *audio)
{
    *media = 512 * 1024 * 1024 - 1;
    *audio = 64 * 1024 * 1024 - 1;
    for (size_t i = chat->context_start; i < chat->count; i++) {
        if (!chat->spans[i].has_image) continue;
        size_t length;
        const char *start = chat_item(chat, i, &length);
        if (!start) return false;
        const char *end = start + length;
        const char *p = start;
        while ((p = next_media(p, (size_t)(end - p))) != nullptr) {
            const char *name = p + sizeof image_marker - 1;
            p = memchr(name, '"', (size_t)(end - name));
            if (!p) return false;
            const char *mime = mime_for_name(name, (size_t)(p - name));
            if (!mime) return false;
            char path[4200];
            snprintf(path, sizeof path, "%s/%.*s", chat->images_dir, (int)(p - name), name);
            struct stat st;
            if (lstat(path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
                (size_t)st.st_size > max_image_bytes) return false;
            size_t bytes = (size_t)st.st_size;
            size_t url = 32 + ((bytes + 2) / 3) * 4;
            if (url > *media) return false;
            *media -= url;
            if (!strcmp(mime, "audio/wav")) {
                if (bytes > *audio) return false;
                *audio -= bytes;
            }
        }
    }
    return true;
}

void chat_check_images(const Chat *chat)
{
    for (size_t i = chat->context_start; i < chat->count; i++) {
        if (chat->spans[i].has_image && !chat_write_item(chat, i, nullptr)) {
            break;
        }
    }
}

bool chat_add_image(Chat *chat, const char *source_path, ImageRef *out, Buf *reason)
{
    buf_clear(reason);
    int fd = open(source_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return refuse(reason, "cannot open %s: %s", source_path, strerror(errno));
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        return refuse(reason, "%s is not a regular file", source_path);
    }
    if ((unsigned long long)info.st_size > max_image_bytes) {
        close(fd);
        return refuse(reason, "%s is %lld bytes; images may be at most %zu MiB", source_path,
                      (long long)info.st_size, max_image_bytes >> 20);
    }
    const char *extension = chat_image_extension(fd);
    if (*extension == '\0') {
        close(fd);
        return refuse(reason, "%s is not a PNG, JPEG, GIF or WebP image", source_path);
    }
    if (!make_directories(chat->images_dir, 0700)) {
        close(fd);
        return refuse(reason, "cannot create the chat's images folder");
    }
    char temporary_path[4200];
    snprintf(temporary_path, sizeof temporary_path, "%s/.incoming-XXXXXX", chat->images_dir);
    int temporary = mkostemp(temporary_path, O_CLOEXEC);
    if (temporary < 0) {
        close(fd);
        return refuse(reason, "cannot save the image: %s", strerror(errno));
    }
    char hash[65];
    bool ok = snapshot_image(fd, temporary, hash, reason);
    close(fd);
    if (close(temporary) != 0 && ok) {
        ok = refuse(reason, "saving the image failed: %s", strerror(errno));
    }
    if (ok) {
        snprintf(out->name, sizeof out->name, "%s.%s", hash, extension);
        char final_path[4200];
        snprintf(final_path, sizeof final_path, "%s/%s", chat->images_dir, out->name);
        // The same name means the same bytes, so replacing an existing copy is harmless.
        if (rename(temporary_path, final_path) != 0) {
            ok = refuse(reason, "saving the image failed: %s", strerror(errno));
        }
    }
    if (!ok) {
        // A leftover temporary file wastes space but harms nothing.
        unlink(temporary_path);
    }
    return ok;
}

// ---- Opening ------------------------------------------------------------

static bool take_text(const JsonDoc *doc, int object, const char *key, Buf *out)
{
    buf_clear(out);
    if (!json_string_value(doc, json_get(doc, object, key), out)) {
        report("chat header has no %s", key);
        return false;
    }
    return true;
}

static bool take_raw(const JsonDoc *doc, int object, const char *key, Buf *out)
{
    const char *raw = nullptr;
    size_t length = 0;
    if (!json_raw(doc, json_get(doc, object, key), &raw, &length)) {
        report("chat header has no %s", key);
        return false;
    }
    buf_clear(out);
    return buf_append(out, raw, length);
}

static bool read_header(Chat *chat, const JsonDoc *doc)
{
    long long version = 0;
    if (!json_integer_value(doc, json_get(doc, 0, "phi_chat"), &version) || version != 1) {
        report("%s is not a Phi chat this version can read", chat->path);
        return false;
    }
    if (!json_integer_value(doc, json_get(doc, 0, "created"), &chat->created_s)) {
        report("chat header has no creation time");
        return false;
    }
    int temporary = json_get(doc, 0, "temporary");
    chat->temporary = temporary >= 0 && doc->tokens[temporary].type == JSON_BOOL &&
                      doc->text[doc->tokens[temporary].start] == 't';
    return take_text(doc, 0, "cwd", &chat->cwd) && take_text(doc, 0, "model", &chat->model) &&
           take_text(doc, 0, "effort", &chat->effort) && take_raw(doc, 0, "instructions", &chat->instructions_json) &&
           take_raw(doc, 0, "tools", &chat->tools_json);
}

// ---- Runs ---------------------------------------------------------------

static const char *const outcome_names[] = {
    [RUN_DONE] = "done",
    [RUN_FAILED] = "failed",
    [RUN_STOPPED] = "stopped",
    [RUN_CRASHED] = "crashed",
};
constexpr int outcome_count = (int)(sizeof outcome_names / sizeof outcome_names[0]);

const char *run_outcome_name(RunOutcome outcome)
{
    return outcome_names[outcome];
}

static bool parse_outcome(const JsonDoc *doc, int index, RunOutcome *out)
{
    for (int i = 0; i < outcome_count; i++) {
        if (json_string_is(doc, index, outcome_names[i])) {
            *out = (RunOutcome)i;
            return true;
        }
    }
    return false;
}

static bool read_run(Chat *chat, const JsonDoc *doc, int run)
{
    RunRecord record;
    memset(&record, 0, sizeof record);
    record.after_items = chat->count;
    bool ok = json_integer_value(doc, json_get(doc, run, "started"), &record.started_ms) &&
              json_integer_value(doc, json_get(doc, run, "ended"), &record.ended_ms) &&
              parse_outcome(doc, json_get(doc, run, "outcome"), &record.outcome);
    if (!ok) {
        return false;
    }
    Buf work;
    buf_init(&work, sizeof record.work - 1);
    ok = json_string_value(doc, json_get(doc, run, "work"), &work);
    if (ok && work.length > 0) {
        memcpy(record.work, work.data, work.length);
    }
    buf_free(&work);
    if (!ok) {
        return false;
    }
    record.errors_offset = chat->run_errors.length;
    int errors = json_get(doc, run, "errors");
    if (errors >= 0 && !json_string_value(doc, errors, &chat->run_errors)) {
        return false;
    }
    record.errors_length = chat->run_errors.length - record.errors_offset;
    if (chat->run_count == chat->run_capacity) {
        size_t capacity = chat->run_capacity * 2;
        if (capacity == 0) {
            capacity = 64;
        }
        RunRecord *grown = realloc(chat->runs, capacity * sizeof *grown);
        if (grown == nullptr) {
            report("out of memory for %zu runs", capacity);
            return false;
        }
        chat->runs = grown;
        chat->run_capacity = capacity;
    }
    chat->runs[chat->run_count] = record;
    chat->run_count++;
    return true;
}

const RunRecord *chat_find_run(const Chat *chat, const char *token)
{
    for (size_t i = chat->run_count; i > 0; i--) {
        if (strcmp(chat->runs[i - 1].work, token) == 0) {
            return &chat->runs[i - 1];
        }
    }
    return nullptr;
}

bool chat_record_run(const char *id, const char *work, long long started_ms, long long ended_ms,
                     RunOutcome outcome, const char *errors, size_t errors_length)
{
    char path[4200];
    if (!chat_side_path(id, ".jsonl", path, sizeof path)) {
        return false;
    }
    if (errors_length > max_run_errors_bytes) {
        // The last messages say most about how it ended.
        errors += errors_length - max_run_errors_bytes;
        errors_length = max_run_errors_bytes;
    }
    Buf line;
    buf_init(&line, 4 * max_run_errors_bytes + 256);
    bool ok = buf_append_str(&line, "{\"run\":{\"work\":") && json_append_string(&line, work, strlen(work)) &&
              buf_appendf(&line, ",\"started\":%lld,\"ended\":%lld,\"outcome\":\"%s\",\"errors\":", started_ms,
                          ended_ms, run_outcome_name(outcome)) &&
              json_append_string(&line, errors, errors_length) && buf_append_str(&line, "}}\n");
    int fd = -1;
    if (ok) {
        fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
        if (fd < 0) {
            report("open %s: %s", path, strerror(errno));
            ok = false;
        }
    }
    ok = ok && write_all_fd(fd, line.data, line.length, path);
    if (fd >= 0) {
        close(fd);
    }
    buf_free(&line);
    return ok;
}

static bool read_line(Chat *chat, const char *line, size_t length, bool metadata_only)
{
    JsonDoc doc;
    if (!json_parse(line, length, &doc)) {
        return false;
    }
    bool ok = true;
    if (chat->file_bytes == 0) {
        ok = read_header(chat, &doc);
        json_free(&doc);
        return ok;
    }
    int item = json_get(&doc, 0, "item");
    int summary = json_get(&doc, 0, "compaction");
    int settings = json_get(&doc, 0, "settings");
    int usage = json_get(&doc, 0, "usage");
    int run = json_get(&doc, 0, "run");
    if (run >= 0) {
        ok = read_run(chat, &doc, run);
        if (!ok) {
            report("a damaged run line in %s", chat->path);
        }
    } else if (item >= 0 || summary >= 0) {
        if (metadata_only) {
            json_free(&doc);
            return false;
        }
        int found = item;
        if (summary >= 0) {
            found = summary;
        }
        const char *raw = nullptr;
        size_t raw_length = 0;
        Buf diff;
        buf_init(&diff, max_diff_bytes);
        int preview = json_get(&doc, 0, "diff");
        if (preview >= 0 && !json_string_value(&doc, preview, &diff)) {
            buf_clear(&diff); // A bad preview cannot invalidate a chat.
        }
        ok = doc.tokens[found].type == JSON_OBJECT && json_raw(&doc, found, &raw, &raw_length) &&
             remember_item(chat, raw, raw_length, summary >= 0, &diff, chat->file_bytes, length + 1, (size_t)(raw - line));
        buf_free(&diff);
        if (!ok) {
            report("a damaged item in %s", chat->path);
        }
    } else if (usage >= 0) {
        long long tokens = 0;
        int count = json_get(&doc, usage, "context_tokens");
        ok = count >= 0 && json_integer_value(&doc, count, &tokens) && tokens >= 0;
        if (ok) {
            chat->context_tokens = tokens;
        } else {
            report("a damaged usage line in %s", chat->path);
        }
    } else if (settings >= 0) {
        ok = take_text(&doc, settings, "model", &chat->model) && take_text(&doc, settings, "effort", &chat->effort);
    } else {
        report("unknown line in %s", chat->path);
        ok = false;
    }
    json_free(&doc);
    return ok;
}

// Bound allocation while reading, not after getline has already taken
// an entire file without a newline. EOF can leave a partial last line.
static bool next_chat_line(FILE *file, Buf *line)
{
    buf_clear(line);
    char bytes[8192];
    size_t used = 0;
    while (true) {
        int c = getc_unlocked(file);
        if (c == EOF) {
            if (ferror(file)) {
                report("reading chat: %s", strerror(errno));
                return false;
            }
            break;
        }
        bytes[used] = (char)c;
        used++;
        if (c == '\n') {
            break;
        }
        if (used == sizeof bytes) {
            if (!buf_append(line, bytes, used)) {
                return false;
            }
            used = 0;
        }
    }
    return buf_append(line, bytes, used);
}

// Read up to a snapshot boundary, leaving any unfinished last line for
// the next refresh. Most lines fit in a single read and need no copy.
static bool read_to(Chat *chat, size_t limit, bool metadata_only)
{
    char block[64 * 1024];
    Buf partial;
    buf_init(&partial, max_line_bytes);
    size_t pos = chat->file_bytes;
    bool ok = true;
    while (ok && pos < limit) {
        size_t bytes = limit - pos;
        if (bytes > sizeof block) {
            bytes = sizeof block;
        }
        if (!read_at(chat->fd, pos, block, bytes)) {
            report("cannot read %s at byte %zu", chat->path, pos);
            ok = false;
            break;
        }
        pos += bytes;
        const char *p = block;
        const char *end = block + bytes;
        while (ok && p < end) {
            const char *newline = memchr(p, '\n', (size_t)(end - p));
            if (newline == nullptr) {
                ok = buf_append(&partial, p, (size_t)(end - p));
                break;
            }
            size_t n = (size_t)(newline - p) + 1;
            if (partial.length > 0) {
                ok = buf_append(&partial, p, n);
                p = partial.data;
                n = partial.length;
            }
            ok = ok && read_line(chat, p, n - 1, metadata_only);
            if (!ok) {
                report("%s is damaged at byte %zu", chat->path, chat->file_bytes);
                break;
            }
            chat->file_bytes += n;
            buf_clear(&partial);
            p = newline + 1;
        }
    }
    buf_free(&partial);
    return ok;
}

// Disposable, native-format index. Only spans BEFORE the latest summary
// are cached. Read the header, settings, usage, runs and live context from
// JSONL every time. Never use cached bytes to assemble a model request.
typedef struct {
    size_t version;
    dev_t device;
    ino_t inode;
    off_t size;
    struct timespec changed;
    size_t tail;
} IndexHeader;

constexpr size_t index_version = 2;
constexpr size_t max_index_bytes = 64 * 1024 * 1024;
// FNV-1a detects damaged cache files. It is not authentication; validate
// offsets and lengths independently before using them.
static unsigned long long index_checksum(const char *data, size_t length)
{
    unsigned long long hash = 14695981039346656037ULL;
    for (size_t i = 0; i < length; i++) {
        hash ^= (unsigned char)data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void save_index(const Chat *chat, const struct stat *info)
{
    char path[4200];
    unsigned long long checksum;
    size_t room = max_index_bytes - sizeof(IndexHeader) - sizeof checksum;
    if (chat->temporary || chat->context_start > room / sizeof(ItemSpan) ||
        !chat_side_path(chat->id, ".index", path, sizeof path)) {
        return;
    }
    IndexHeader header = {.version = index_version, .device = info->st_dev, .inode = info->st_ino,
                          .size = info->st_size, .changed = info->st_ctim,
                          .tail = chat->spans[chat->context_start].file_offset};
    Buf data;
    buf_init(&data, max_index_bytes);
    if (buf_append(&data, &header, sizeof header) &&
        buf_append(&data, chat->spans, chat->context_start * sizeof(ItemSpan))) {
        checksum = index_checksum(data.data, data.length);
        bool saved = buf_append(&data, &checksum, sizeof checksum) &&
                     write_file_atomic(path, data.data, data.length, 0600);
        (void)saved;
    }
    buf_free(&data);
}

static bool restore_spans(Chat *chat, size_t tail)
{
    size_t bytes = 0;
    for (size_t i = 0; i < chat->capacity; i++) {
        const ItemSpan *span = &chat->spans[i];
        if (span->file_offset < chat->file_bytes || span->file_offset >= tail ||
            span->line_bytes > tail - span->file_offset || span->line_bytes > max_line_bytes ||
            span->prefix >= span->line_bytes || span->length == 0 || span->length > span->line_bytes - span->prefix ||
            span->diff_bytes > max_diff_bytes || span->summary > 1 || span->has_image > 1) {
            return false;
        }
        // Gaps are non-item lines. Replay them at their original item count.
        if (chat->file_bytes != span->file_offset &&
            (!read_to(chat, span->file_offset, true) || chat->file_bytes != span->file_offset)) {
            return false;
        }
        if (span->summary && i > 0) {
            if (!finish_chunk(chat, bytes)) {
                return false;
            }
            bytes = 0;
        }
        if (span->chunk != chat->history_count || span->offset != bytes) {
            return false;
        }
        bytes += span->length + span->diff_bytes;
        if (bytes > max_items_bytes) {
            return false;
        }
        chat->count++;
        chat->file_bytes += span->line_bytes;
    }
    return chat->spans[0].file_offset > 0 && finish_chunk(chat, bytes) &&
           read_to(chat, tail, true) && chat->file_bytes == tail;
}

static bool load_index(Chat *chat, const struct stat *info)
{
    char path[4200];
    if (!chat_side_path(chat->id, ".index", path, sizeof path)) {
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return false;
    }
    struct stat file;
    IndexHeader header;
    unsigned long long checksum;
    bool ok = fstat(fd, &file) == 0 && S_ISREG(file.st_mode) && file.st_size > 0 &&
              (size_t)file.st_size <= max_index_bytes && (size_t)file.st_size > sizeof header + sizeof checksum &&
              read_at(fd, 0, (char *)&header, sizeof header);
    // Growth is normal: the indexed prefix is immutable. Reject replacement,
    // truncation and same-size edits, even if the chat id stayed the same.
    ok = ok && header.version == index_version && header.device == info->st_dev && header.inode == info->st_ino &&
         header.size > 0 && header.tail < (size_t)header.size && header.size <= info->st_size &&
         (header.size < info->st_size || (header.changed.tv_sec == info->st_ctim.tv_sec &&
                                         header.changed.tv_nsec == info->st_ctim.tv_nsec));
    if (!ok) {
        close(fd);
        return false;
    }
    size_t size = (size_t)file.st_size - sizeof checksum;
    size_t bytes = size - sizeof header;
    char *data = malloc((size_t)file.st_size);
    ok = bytes % sizeof(ItemSpan) == 0 && data != nullptr && read_at(fd, 0, data, (size_t)file.st_size);
    close(fd);
    if (ok) {
        memcpy(&checksum, data + size, sizeof checksum);
        ok = memcmp(data, &header, sizeof header) == 0 && index_checksum(data, size) == checksum;
    }
    if (!ok) {
        free(data);
        return false;
    }
    memmove(data, data + sizeof header, bytes);
    chat->spans = (ItemSpan *)data;
    chat->capacity = bytes / sizeof(ItemSpan);
    return restore_spans(chat, header.tail);
}

bool chat_snapshot(Chat *chat, const char *id, int fd)
{
    chat_init(chat);
    chat->fd = fd;
    snprintf(chat->id, sizeof chat->id, "%s", id);
    snprintf(chat->path, sizeof chat->path, "%s.jsonl", id);
    struct stat info;
    if (!valid_id(id) || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        !read_to(chat, (size_t)info.st_size, false) || !chat->file_bytes) {
        report("cannot read snapshot of %s", id);
        chat_close(chat);
        return false;
    }
    return true;
}

bool chat_open(Chat *chat, const char *id)
{
    chat_init(chat);
    if (!valid_id(id)) {
        report("not a chat id: %s", id);
        return false;
    }
    snprintf(chat->id, sizeof chat->id, "%s", id);
    if (!set_paths(chat)) {
        chat_close(chat);
        return false;
    }
    chat->fd = open(chat->path, O_RDWR | O_APPEND | O_CLOEXEC);
    if (chat->fd < 0) {
        report("open chat %s: %s", id, strerror(errno));
        chat_close(chat);
        return false;
    }
    struct stat info;
    if (fstat(chat->fd, &info) != 0) {
        report("stat %s: %s", chat->path, strerror(errno));
        chat_close(chat);
        return false;
    }
    // Borrow the descriptor for a trial load. On a miss the original
    // empty chat is still ready to scan the JSONL from scratch.
    Chat cached = *chat;
    bool hit = load_index(&cached, &info);
    size_t indexed = cached.count;
    if (hit && read_to(&cached, (size_t)info.st_size, false) && cached.count > indexed && cached.spans[indexed].summary) {
        *chat = cached;
        if (chat->context_start > indexed) {
            save_index(chat, &info);
        }
        return true;
    }
    cached.fd = -1;
    chat_close(&cached);
    bool ok = chat_refresh(chat);
    if (ok && chat->file_bytes == 0) {
        report("%s has no header", chat->path);
        ok = false;
    }
    if (!ok) {
        chat_close(chat);
        return false;
    }
    return true;
}

bool chat_drop_torn_tail(Chat *chat)
{
    if (!chat_refresh(chat)) {
        return false;
    }
    struct stat info;
    if (fstat(chat->fd, &info) != 0) {
        report("stat %s: %s", chat->path, strerror(errno));
        return false;
    }
    if ((unsigned long long)info.st_size == chat->file_bytes) {
        return true;
    }
    report("dropping an unfinished last line from %s", chat->path);
    if (ftruncate(chat->fd, (off_t)chat->file_bytes) != 0) {
        report("truncate %s: %s", chat->path, strerror(errno));
        return false;
    }
    return true;
}

bool chat_refresh(Chat *chat)
{
    struct stat info;
    if (fstat(chat->fd, &info) != 0) {
        report("stat %s: %s", chat->path, strerror(errno));
        return false;
    }
    if ((unsigned long long)info.st_size <= chat->file_bytes) {
        return true;
    }
    // Another process is appending; a line it has not finished is read later.
    size_t before = chat->context_start;
    bool ok = read_to(chat, (size_t)info.st_size, false);
    if (ok && chat->context_start > before) {
        save_index(chat, &info);
    }
    return ok;
}

// ---- The list of chats --------------------------------------------------

typedef struct {
    char id[32];
    long long modified_s;
    long long modified_ns;
    long long file_bytes;
    bool starred;
} ChatFile;

static int newest_first(const void *a, const void *b)
{
    const ChatFile *left = a;
    const ChatFile *right = b;
    if (left->starred != right->starred) {
        if (left->starred) {
            return -1;
        }
        return 1;
    }
    if (left->modified_ns > right->modified_ns) {
        return -1;
    }
    if (left->modified_ns < right->modified_ns) {
        return 1;
    }
    return strcmp(right->id, left->id);
}

// The first line of text, cut to fit out.
static void first_line(const char *text, size_t length, char *out, size_t size)
{
    size_t start = 0;
    while (start < length && (text[start] == ' ' || text[start] == '\n')) {
        start++;
    }
    size_t end = start;
    while (end < length && text[end] != '\n') {
        end++;
    }
    size_t used = end - start;
    if (used >= size) {
        used = size - 1;
        // Do not cut a character in half.
        while (used > 0 && ((unsigned char)text[start + used] & 0xc0) == 0x80) {
            used--;
        }
    }
    memcpy(out, text + start, used);
    out[used] = '\0';
}

// Reads the header and the first user message, from the start of the file.
static bool summarise_start(FILE *file, ChatSummary *summary)
{
    Buf line;
    buf_init(&line, max_line_bytes);
    bool ok = true;
    for (int number = 0; number < 64; number++) {
        ok = next_chat_line(file, &line);
        if (!ok) {
            break;
        }
        if (line.length == 0 || line.data[line.length - 1] != '\n') {
            ok = number > 0;
            break;
        }
        JsonDoc doc;
        if (!json_parse(line.data, line.length - 1, &doc)) {
            ok = false;
            break;
        }
        Buf text;
        buf_init(&text, 1024 * 1024);
        if (number == 0) {
            int cwd = json_get(&doc, 0, "cwd");
            int temporary = json_get(&doc, 0, "temporary");
            bool header = json_integer_value(&doc, json_get(&doc, 0, "created"), &summary->created_s) &&
                          json_string_value(&doc, cwd, &text);
            if (header) {
                first_line(text.data, text.length, summary->cwd, sizeof summary->cwd);
                summary->temporary = temporary >= 0 && doc.tokens[temporary].type == JSON_BOOL &&
                                     doc.text[doc.tokens[temporary].start] == 't';
            }
            ok = header;
        } else {
            int item = json_get(&doc, 0, "item");
            int content = json_get(&doc, item, "content");
            bool user = item >= 0 && json_string_is(&doc, json_get(&doc, item, "role"), "user");
            if (user && content >= 0 && doc.tokens[content].type == JSON_ARRAY && (int)doc.tokens[content].next > content + 1) {
                int part = content + 1;
                if (json_string_value(&doc, json_get(&doc, part, "text"), &text)) {
                    first_line(text.data, text.length, summary->title, sizeof summary->title);
                }
            }
        }
        buf_free(&text);
        json_free(&doc);
        if (!ok || summary->title[0] != '\0') {
            break;
        }
    }
    buf_free(&line);
    return ok;
}

// Finds the last run record in the end of the file.
static void summarise_end(int fd, long long size, ChatSummary *summary)
{
    constexpr long long tail_bytes = 64 * 1024;
    long long start = size - tail_bytes;
    if (start < 0) {
        start = 0;
    }
    size_t length = (size_t)(size - start);
    char *tail = malloc(length + 1);
    if (tail == nullptr) {
        return;
    }
    ssize_t got = pread(fd, tail, length, (off_t)start);
    if (got <= 0) {
        // Unreadable: the summary just has no run.
        free(tail);
        return;
    }
    tail[got] = '\0';
    const char marker[] = "\n{\"run\":";
    const char *last = nullptr;
    const char *found = memmem(tail, (size_t)got, marker, sizeof marker - 1);
    while (found != nullptr) {
        last = found;
        size_t from = (size_t)(found - tail) + 1;
        found = memmem(tail + from, (size_t)got - from, marker, sizeof marker - 1);
    }
    if (last != nullptr) {
        const char *line = last + 1;
        const char *end = memchr(line, '\n', (size_t)(tail + got - line));
        JsonDoc doc;
        if (end != nullptr && json_parse(line, (size_t)(end - line), &doc)) {
            int run = json_get(&doc, 0, "run");
            summary->has_run = parse_outcome(&doc, json_get(&doc, run, "outcome"), &summary->last_outcome);
            json_free(&doc);
        }
    }
    free(tail);
}

static bool valid_title(const char *title)
{
    for (size_t i = 0; title[i]; i++) {
        if ((unsigned char)title[i] < 32 || title[i] == 127) {
            return false;
        }
    }
    return true;
}

static bool summarise(const char *directory, const ChatFile *file, ChatSummary *summary)
{
    memset(summary, 0, sizeof *summary);
    snprintf(summary->id, sizeof summary->id, "%s", file->id);
    summary->modified_s = file->modified_s;
    summary->modified_ns = file->modified_ns;
    summary->file_bytes = file->file_bytes;
    summary->starred = file->starred;
    char path[4200];
    snprintf(path, sizeof path, "%s/%s.jsonl", directory, file->id);
    FILE *stream = fopen(path, "re");
    if (stream == nullptr) {
        // Deleted since the folder was read.
        return false;
    }
    bool ok = summarise_start(stream, summary);
    snprintf(path, sizeof path, "%s/%s.title", directory, file->id);
    int title_fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (title_fd >= 0) {
        char name[sizeof summary->title];
        ssize_t length = read(title_fd, name, sizeof name);
        close(title_fd);
        if (length > 0 && (size_t)length < sizeof name) {
            name[length] = '\0';
            if (strlen(name) == (size_t)length && valid_title(name)) {
                memcpy(summary->title, name, (size_t)length + 1);
            }
        }
    }
    struct stat info;
    if (ok && fstat(fileno(stream), &info) == 0) {
        summarise_end(fileno(stream), (long long)info.st_size, summary);
    }
    fclose(stream);
    return ok;
}

static bool list_chats(ChatSummary *out, size_t capacity, size_t *count, bool board)
{
    *count = 0;
    char directory[4096];
    if (!chats_directory(directory, sizeof directory)) {
        return false;
    }
    DIR *folder = opendir(directory);
    if (folder == nullptr) {
        report("open %s: %s", directory, strerror(errno));
        return false;
    }
    constexpr size_t max_files = 100000;
    ChatFile *files = nullptr;
    size_t file_count = 0;
    size_t file_capacity = 0;
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(folder);
        if (entry == nullptr) {
            if (errno != 0) {
                report("reading directory: %s", strerror(errno));
                ok = false;
            }
            break;
        }
        const char *name = entry->d_name;
        size_t length = strlen(name);
        const char suffix[] = ".jsonl";
        size_t suffix_length = sizeof suffix - 1;
        if (length <= suffix_length || strcmp(name + length - suffix_length, suffix) != 0 ||
            length - suffix_length >= sizeof files[0].id) {
            continue;
        }
        ChatFile file;
        memcpy(file.id, name, length - suffix_length);
        file.id[length - suffix_length] = '\0';
        char path[4400];
        snprintf(path, sizeof path, "%s/%s", directory, name);
        struct stat info;
        if (!valid_id(file.id) || stat(path, &info) != 0) {
            continue;
        }
        file.modified_s = (long long)info.st_mtim.tv_sec;
        file.modified_ns = (long long)info.st_mtim.tv_sec * 1000000000LL + (long long)info.st_mtim.tv_nsec;
        file.file_bytes = (long long)info.st_size;
        file.starred = false;
        if (board) {
            snprintf(path, sizeof path, "%s/%s.star", directory, file.id);
            file.starred = access(path, F_OK) == 0;
            if (!file.starred && errno != ENOENT) {
                report("check %s: %s", path, strerror(errno));
            }
        }
        if (file_count == max_files) {
            report("more than %zu chats; listing some of them", max_files);
            break;
        }
        if (file_count == file_capacity) {
            size_t grown_capacity = file_capacity * 2;
            if (grown_capacity == 0) {
                grown_capacity = 256;
            }
            ChatFile *grown = realloc(files, grown_capacity * sizeof *grown);
            if (grown == nullptr) {
                report("out of memory listing chats");
                ok = false;
                break;
            }
            files = grown;
            file_capacity = grown_capacity;
        }
        files[file_count] = file;
        file_count++;
    }
    closedir(folder);
    if (ok && file_count > 0) {
        qsort(files, file_count, sizeof files[0], newest_first);
    }
    for (size_t i = 0; ok && i < file_count && *count < capacity; i++) {
        ChatSummary *summary = &out[*count];
        if (summarise(directory, &files[i], summary) && !(board && summary->temporary)) {
            (*count)++;
        }
    }
    free(files);
    return ok;
}

bool chat_list(ChatSummary *out, size_t capacity, size_t *count)
{
    return list_chats(out, capacity, count, false);
}

bool chat_board_list(ChatSummary *out, size_t capacity, size_t *count)
{
    return list_chats(out, capacity, count, true);
}

// ---- Deleting -----------------------------------------------------------

static bool remove_path(const char *path)
{
    if (unlink(path) != 0 && errno != ENOENT) {
        report("remove %s: %s", path, strerror(errno));
        return false;
    }
    return true;
}

bool chat_set_title(const char *id, const char *title)
{
    char path[4200];
    if (!chat_side_path(id, ".title", path, sizeof path)) {
        return false;
    }
    if (!*title) {
        return remove_path(path);
    }
    size_t length = strlen(title);
    if (length >= sizeof ((ChatSummary *)nullptr)->title || !valid_title(title)) {
        return false;
    }
    return write_file_atomic(path, title, length, 0600);
}

bool chat_set_starred(const char *id, bool starred)
{
    char path[4200];
    if (!chat_side_path(id, ".star", path, sizeof path)) {
        return false;
    }
    if (!starred) {
        return remove_path(path);
    }
    return write_file_atomic(path, "", 0, 0600);
}

bool chat_delete(const char *id)
{
    // Its jobs first: they would write to the chat's folder.
    bool jobs_gone = jobs_delete(id);
    const char *suffixes[] = {".jsonl", ".index", ".lock", ".queue", ".queue.lock", ".steering", ".events", ".events.new", ".seen", ".temp", ".star", ".title", ".pending"};
    // Room for the images folder and a name in it.
    char path[4500];
    bool ok = jobs_gone;
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++) {
        ok = chat_side_path(id, suffixes[i], path, sizeof path) && remove_path(path) && ok;
    }
    char images[4200];
    if (!chat_side_path(id, ".images", images, sizeof images)) {
        return false;
    }
    DIR *folder = opendir(images);
    if (folder == nullptr) {
        if (errno == ENOENT) {
            return ok;
        }
        report("open %s: %s", images, strerror(errno));
        return false;
    }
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
        snprintf(path, sizeof path, "%s/%s", images, entry->d_name);
        ok = remove_path(path) && ok;
    }
    closedir(folder);
    if (rmdir(images) != 0) {
        report("remove %s: %s", images, strerror(errno));
        ok = false;
    }
    return ok;
}
