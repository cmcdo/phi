#include "video.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static const char decoder[] =
#include "../build/video.inc"
;

bool video_tag_path(char *path, size_t capacity)
{
    size_t length = strlen(path);
    if (length + sizeof VIDEO_PATH > capacity) return false;
    memmove(path + sizeof VIDEO_PATH - 1, path, length + 1);
    memcpy(path, VIDEO_PATH, sizeof VIDEO_PATH - 1);
    return true;
}

// The ChatGPT Codex endpoint rejects the public Responses video tool.
bool video_native(const Chat *chat)
{
    return !strncmp(chat->model.data, "local:", 6);
}

bool video_supported(const Chat *chat)
{
    const char *model = chat->model.data;
    if (strncmp(model, "local:", 6) == 0) model += 6;
    return strcmp(model, "gpt-6.3-astra") == 0;
}

// Only a user attachment in the live prefix grants access. A call can't
// select a path, another chat's video, or one dropped by compaction.
static bool attached(const Chat *chat, const char *reference)
{
    for (size_t i = chat->context_start; i < chat->count; i++) {
        if (!chat->spans[i].has_image) continue;
        size_t n;
        const char *item = chat_item(chat, i, &n);
        const char prefix[] = "{\"type\":\"message\",\"role\":\"user\",\"content\":[";
        if (item && n >= sizeof prefix - 1 && !memcmp(item, prefix, sizeof prefix - 1) &&
            memmem(item, n, reference, strlen(reference))) return true;
    }
    return false;
}

bool video_active(const Chat *chat)
{
    return attached(chat, VIDEO_REF);
}

// Use anonymous files so no stream of untrusted call arguments can block
// the worker or become part of a command line. Only small JSON crosses here.
static bool decode(const Chat *chat, const char *path, const JsonDoc *call, bool frames, Buf *out)
{
    char media[32], audio[32];
    if (call) {
        size_t remaining, soundtrack;
        if (!chat_media_budget(chat, &remaining, &soundtrack)) return false;
        snprintf(media, sizeof media, "%zu", remaining);
        snprintf(audio, sizeof audio, "%zu", soundtrack);
    }
    FILE *in = tmpfile();
    FILE *result = tmpfile();
    bool ok = in && result;
    if (ok && call) {
        size_t length = call->tokens[0].end;
        ok = length <= 65536 && fwrite(call->text, 1, length, in) == length && fseek(in, 0, SEEK_SET) == 0;
    }
    pid_t parent = getpid();
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent ||
            dup2(fileno(in), STDIN_FILENO) < 0 || dup2(fileno(result), STDOUT_FILENO) < 0) _exit(126);
        if (close_range(3, ~0U, 0) != 0) _exit(126);
        alarm(100);
        execlp("python3", "python3", "-I", "-c", decoder, chat->images_dir,
               path ? "attach" : media, path ? path : audio, frames ? "frames" : "native", (char *)nullptr);
        _exit(127);
    }
    ok = pid > 0;
    if (ok) {
        int status;
        pid_t done;
        do {
            done = waitpid(pid, &status, 0);
        } while (done < 0 && errno == EINTR);
        ok = done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 && fseek(result, 0, SEEK_SET) == 0;
    }
    while (ok) {
        char bytes[4096];
        size_t n = fread(bytes, 1, sizeof bytes, result);
        if (!n) {
            ok = !ferror(result) && out->length > 1 && out->data[out->length - 1] == '\n';
            if (ok) out->data[--out->length] = 0;
            break;
        }
        ok = buf_append(out, bytes, n);
    }
    if (in) fclose(in);
    if (result) fclose(result);
    return ok;
}

bool video_attach(const Chat *chat, const char *path, Buf *parts)
{
    if (!video_supported(chat)) {
        report("video attachments require /model gpt-6.3-astra");
        return false;
    }
    Buf id;
    buf_init(&id, 256);
    bool ok = path[0] == '/' && make_directories(chat->images_dir, 0700) && decode(chat, path, nullptr, false, &id) &&
              id.length == 68 && strspn(id.data, "0123456789abcdef") == 64 && !strcmp(id.data + 64, ".vid") &&
              buf_appendf(parts, "," VIDEO_REF "%s\"}", id.data);
    if (!ok) report("cannot attach recording: check MP4/MOV/MKV/WebM file, Python 3, ffmpeg and ffprobe");
    buf_free(&id);
    return ok;
}

const char *video_call(const JsonDoc *doc)
{
    if (!json_string_is(doc, json_get(doc, 0, "execution"), "client")) return nullptr;
    int type = json_get(doc, 0, "type");
    if (json_string_is(doc, type, "video_metadata_call")) return "video_metadata";
    if (json_string_is(doc, type, "video_read_call")) return "video_read";
    return nullptr;
}

bool video_frames(Chat *chat, const char *id, size_t length, const Buf *arguments)
{
    Buf key, payload, item;
    buf_init(&key, sizeof VIDEO_REF + 72);
    buf_init(&payload, 32768);
    buf_init(&item, 65536);
    const char *output = "\"Unknown video. Use an attached video_id.\"";
    JsonDoc args;
    if (json_parse(arguments->data, arguments->length, &args)) {
        if (buf_append_str(&key, VIDEO_REF) && json_string_value(&args, json_get(&args, 0, "video_id"), &key) &&
            buf_append_str(&key, "\"}") && attached(chat, key.data)) {
            output = "\"Video decoder unavailable.\"";
            JsonDoc decoded;
            if (decode(chat, nullptr, &args, true, &payload) && json_parse(payload.data, payload.length, &decoded)) {
                if (decoded.tokens[0].type == JSON_ARRAY || decoded.tokens[0].type == JSON_STRING)
                    output = payload.data;
                json_free(&decoded);
            }
        }
        json_free(&args);
    }
    bool ok = buf_append_str(&item, "{\"type\":\"function_call_output\",\"call_id\":") &&
              buf_append(&item, id, length) && buf_append_str(&item, ",\"output\":") &&
              buf_append_str(&item, output) && buf_append_str(&item, "}") &&
              chat_append_item(chat, item.data, item.length);
    buf_free(&item);
    buf_free(&payload);
    buf_free(&key);
    return ok;
}

bool video_answer(Chat *chat, const JsonDoc *doc, bool interrupted)
{
    const char *name = video_call(doc);
    int id = json_get(doc, 0, "call_id");
    const char *raw;
    size_t length;
    if (!name || id < 0 || doc->tokens[id].type != JSON_STRING || !json_raw(doc, id, &raw, &length)) {
        report("invalid video call");
        return false;
    }
    Buf item, payload, key;
    buf_init(&item, 65536);
    buf_init(&payload, 32768);
    buf_init(&key, sizeof VIDEO_REF + 72);
    bool ok = buf_appendf(&item, "{\"type\":\"%s_call_output\",\"execution\":\"client\",\"call_id\":", name) &&
              buf_append(&item, raw, length) && (strcmp(name, "video_read") ||
              buf_append_str(&item, ",\"status\":\"completed\"")) && buf_append_str(&item, ",\"output\":");
    const char *output = "\"Video read interrupted.\"";
    if (ok && !interrupted) {
        output = "\"Unknown video. Use an attached video_id.\"";
        if (buf_append_str(&key, VIDEO_REF) && json_string_value(doc, json_get(doc, 0, "video_id"), &key) &&
            buf_append_str(&key, "\"}") && attached(chat, key.data)) {
            output = "\"Video decoder unavailable.\"";
            JsonDoc decoded;
            if (decode(chat, nullptr, doc, false, &payload) && json_parse(payload.data, payload.length, &decoded)) {
                if (decoded.tokens[0].type == JSON_OBJECT || decoded.tokens[0].type == JSON_STRING) {
                    output = payload.data;
                }
                json_free(&decoded);
            }
        }
    }
    ok = ok && buf_append_str(&item, output) && buf_append_str(&item, "}") &&
         chat_append_item(chat, item.data, item.length);
    buf_free(&item);
    buf_free(&payload);
    buf_free(&key);
    return ok;
}
