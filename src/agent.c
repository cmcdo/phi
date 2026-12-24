#include "agent.h"
#include "video.h"

#include "codex.h"
#include "extensions.h"
#include "json.h"
#include "models.h"
#include "runner.h"
#include "tools.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// A guard against a model that never stops calling tools.
constexpr int max_rounds = 500;
constexpr size_t max_output_bytes = 64 * 1024;

// Adds the user's message: the text, then any media attached to it.
static bool append_user_message(Chat *chat, const char *text, const Buf *parts)
{
    Buf item;
    buf_init(&item, 64 * 1024 * 1024);
    bool ok = buf_append_str(&item, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                                    "\"text\":") &&
              json_append_string(&item, text, strlen(text)) && buf_append_str(&item, "}");
    if (parts && parts->length) ok = ok && buf_append(&item, parts->data, parts->length);
    ok = ok && buf_append_str(&item, "]}") && chat_append_item(chat, item.data, item.length);
    buf_free(&item);
    return ok;
}

// call_id is raw JSON (a quoted string) taken from the model's call. With
// an image, the output is a list: the text, then the image.
static bool append_tool_output(Chat *chat, const char *call_id, size_t call_id_length, const Buf *output,
                               const ImageRef *image, const Buf *diff)
{
    Buf item;
    buf_init(&item, 2 * max_output_bytes + 4096);
    const char *text = output->data;
    if (text == nullptr) {
        text = "";
    }
    bool ok = buf_append_str(&item, "{\"type\":\"function_call_output\",\"call_id\":") &&
              buf_append(&item, call_id, call_id_length) && buf_append_str(&item, ",\"output\":");
    if (image == nullptr) {
        ok = ok && json_append_string(&item, text, output->length);
    } else {
        ok = ok && buf_append_str(&item, "[{\"type\":\"input_text\",\"text\":") &&
             json_append_string(&item, text, output->length) && buf_append_str(&item, "},") &&
             chat_append_image_part(&item, image) && buf_append_str(&item, "]");
    }
    ok = ok && buf_append_str(&item, "}") && chat_append_result(chat, item.data, item.length, diff);
    buf_free(&item);
    return ok;
}

// The last line of a tool's output that has text in it.
static void last_line(const Buf *output, const char **line, size_t *length)
{
    *line = "";
    *length = 0;
    if (output->length == 0) {
        return;
    }
    size_t end = output->length;
    while (end > 0 && output->data[end - 1] == '\n') {
        end--;
    }
    size_t start = end;
    while (start > 0 && output->data[start - 1] != '\n') {
        start--;
    }
    *line = output->data + start;
    *length = end - start;
}

static bool send_tool_event(Events *events, EventKind kind, const Buf *summary, const Buf *output)
{
    Event event = event_make(kind);
    if (summary->data != nullptr) {
        event.text = summary->data;
        event.text_length = summary->length;
    }
    if (output != nullptr) {
        last_line(output, &event.detail, &event.detail_length);
    }
    return events_emit(events, &event);
}

static bool request_restart(Chat *chat, const Buf *arguments, Buf *output)
{
    buf_clear(output);
    if (!chat->can_restart) {
        return buf_append_str(output, "error: restart requires a foreground, non-temporary Phi chat");
    }
    JsonDoc doc;
    if (!json_parse(arguments->data, arguments->length, &doc)) {
        return buf_append_str(output, "error: expected {}");
    }
    bool empty = doc.tokens[0].type == JSON_OBJECT && doc.count == 1;
    json_free(&doc);
    if (!empty) {
        return buf_append_str(output, "error: restart takes no arguments");
    }
    chat->restart_requested = true;
    return buf_append_str(output, "Restart requested for after your final reply. It has not run yet.");
}

// Runs every function call among the chat's items from first onwards and
// appends their outputs. *called reports whether there were any.
static bool run_calls(Chat *chat, size_t first, Events *events, bool *called)
{
    *called = false;
    size_t end = chat->count;
    Buf arguments;
    Buf name;
    Buf output;
    Buf summary;
    Buf attach;
    Buf diff;
    buf_init(&diff, max_diff_bytes);
    Buf reason;
    buf_init(&attach, 4096);
    buf_init(&reason, 4096);
    buf_init(&arguments, 64 * 1024 * 1024);
    buf_init(&name, 256);
    buf_init(&output, max_output_bytes);
    buf_init(&summary, 64 * 1024 * 1024);
    bool ok = true;
    for (size_t i = first; ok && i < end; i++) {
        size_t length = 0;
        const char *json = chat_item(chat, i, &length);
        JsonDoc doc;
        if (!json_parse(json, length, &doc)) {
            ok = false;
            break;
        }
        const char *native = video_call(&doc);
        if (native) {
            *called = true;
            buf_clear(&summary);
            ok = buf_append_str(&summary, native) && send_tool_event(events, EVENT_TOOL_START, &summary, nullptr) &&
                 video_answer(chat, &doc, false) && send_tool_event(events, EVENT_TOOL_DONE, &summary, nullptr);
            json_free(&doc);
            continue;
        }
        if (!json_string_is(&doc, json_get(&doc, 0, "type"), "function_call")) {
            json_free(&doc);
            continue;
        }
        *called = true;
        const char *call_id = nullptr;
        size_t call_id_length = 0;
        buf_clear(&name);
        buf_clear(&arguments);
        ok = json_raw(&doc, json_get(&doc, 0, "call_id"), &call_id, &call_id_length) &&
             json_string_value(&doc, json_get(&doc, 0, "name"), &name) &&
             json_string_value(&doc, json_get(&doc, 0, "arguments"), &arguments);
        if (!ok) {
            report("the model sent a tool call without its id, name or arguments");
            json_free(&doc);
            break;
        }
        if (!strcmp(name.data, "video_frames") && !video_native(chat) && video_active(chat)) {
            ok = send_tool_event(events, EVENT_TOOL_START, &name, nullptr) &&
                 video_frames(chat, call_id, call_id_length, &arguments) &&
                 send_tool_event(events, EVENT_TOOL_DONE, &name, nullptr);
            json_free(&doc);
            continue;
        }
        ok = tool_describe(name.data, arguments.data, arguments.length, &summary) &&
             send_tool_event(events, EVENT_TOOL_START, &summary, nullptr);
        if (ok && !strcmp(name.data, "restart")) {
            buf_clear(&attach);
            ok = request_restart(chat, &arguments, &output);
        } else if (ok) {
            ok = tool_run(name.data, arguments.data, arguments.length, chat->cwd.data, chat->id,
                          chat_tools(chat)->data, &output, &attach, &diff);
        }
        ImageRef image;
        bool has_image = false;
        if (ok && attach.length > 0) {
            has_image = chat_add_image(chat, attach.data, &image, &reason);
            if (!has_image) {
                buf_clear(&output);
                ok = buf_appendf(&output, "error: %s", reason.data);
            }
        }
        if (ok) {
            // call_id points into the chat's memory, which appending may move.
            char id_copy[512];
            const ImageRef *attached = nullptr;
            if (has_image) {
                attached = &image;
            }
            if (call_id_length >= sizeof id_copy) {
                report("tool call id is too long");
                ok = false;
            } else {
                memcpy(id_copy, call_id, call_id_length);
                ok = append_tool_output(chat, id_copy, call_id_length, &output, attached, &diff) &&
                     send_tool_event(events, EVENT_TOOL_DONE, &summary, &output);
            }
        }
        json_free(&doc);
    }
    buf_free(&arguments);
    buf_free(&name);
    buf_free(&output);
    buf_free(&summary);
    buf_free(&attach);
    buf_free(&diff);
    buf_free(&reason);
    return ok;
}

bool agent_close_calls(Chat *chat)
{
    size_t start = chat->count;
    while (start > chat->context_start) {
        size_t length = 0;
        const char *json = chat_item(chat, start - 1, &length);
        JsonDoc doc;
        if (!json_parse(json, length, &doc)) {
            return false;
        }
        bool user_message = json_string_is(&doc, json_get(&doc, 0, "role"), "user");
        json_free(&doc);
        if (user_message) {
            break;
        }
        start--;
    }
    Buf answered;
    buf_init(&answered, 1024 * 1024);
    Buf note;
    buf_init(&note, 256);
    bool ok = buf_append_str(&note, "[interrupted: Phi stopped before this finished]");
    // First gather the ids that have outputs, one per line.
    for (size_t i = start; ok && i < chat->count; i++) {
        size_t length = 0;
        const char *json = chat_item(chat, i, &length);
        JsonDoc doc;
        if (!json_parse(json, length, &doc)) {
            ok = false;
            break;
        }
        const char *call_id = nullptr;
        size_t call_id_length = 0;
        int type = json_get(&doc, 0, "type");
        bool is_output = json_string_is(&doc, type, "function_call_output") ||
                         json_string_is(&doc, type, "video_read_call_output") ||
                         json_string_is(&doc, type, "video_metadata_call_output");
        if (is_output && json_raw(&doc, json_get(&doc, 0, "call_id"), &call_id, &call_id_length)) {
            ok = buf_append(&answered, call_id, call_id_length) && buf_append(&answered, "\n", 1);
        }
        json_free(&doc);
    }
    size_t end = chat->count;
    for (size_t i = start; ok && i < end; i++) {
        size_t length = 0;
        const char *json = chat_item(chat, i, &length);
        JsonDoc doc;
        if (!json_parse(json, length, &doc)) {
            ok = false;
            break;
        }
        const char *call_id = nullptr;
        size_t call_id_length = 0;
        bool native = video_call(&doc) != nullptr;
        bool is_call = native || json_string_is(&doc, json_get(&doc, 0, "type"), "function_call");
        if (is_call && json_raw(&doc, json_get(&doc, 0, "call_id"), &call_id, &call_id_length)) {
            bool found = false;
            size_t position = 0;
            while (position < answered.length) {
                size_t line_length = buf_line_end(&answered, position) - position;
                if (line_length == call_id_length && memcmp(answered.data + position, call_id, line_length) == 0) {
                    found = true;
                    break;
                }
                position += line_length + 1;
            }
            if (!found && native) {
                ok = video_answer(chat, &doc, true);
            } else if (!found) {
                char id_copy[512];
                if (call_id_length >= sizeof id_copy) {
                    report("tool call id is too long");
                    ok = false;
                } else {
                    memcpy(id_copy, call_id, call_id_length);
                    ok = append_tool_output(chat, id_copy, call_id_length, &note, nullptr, nullptr);
                }
            }
        }
        json_free(&doc);
    }
    buf_free(&answered);
    buf_free(&note);
    return ok;
}

// ---- Compaction ---------------------------------------------------------

static const char summary_request[] =
    "Stop the task here and write a summary of this chat so far. The messages and tool results above will be "
    "removed to free up context, and the summary is all of them that will be kept, so write it for yourself, "
    "to carry on the work from where it stands. Include:\n"
    "- what the user wants, with the user's last message (not this request, which is from Phi) quoted word for "
    "word;\n"
    "- their preferences and constraints;\n"
    "- what is done, what is in progress and what is blocked;\n"
    "- the decisions made, and why;\n"
    "- exact file paths, names, commands and error messages that still matter;\n"
    "- the next steps.\n"
    "Do not call any tools. Reply with the summary only.";

// A message from role ("user" or "developer") holding first and second.
static bool message_item(const char *role, const char *first, const char *second, Buf *item)
{
    Buf text;
    buf_init(&text, 4 * 1024 * 1024);
    bool ok = buf_append_str(&text, first) && buf_append_str(&text, second) &&
              buf_appendf(item, "{\"type\":\"message\",\"role\":\"%s\",\"content\":[{\"type\":\"input_text\","
                                "\"text\":",
                          role) &&
              json_append_string(item, text.data, text.length) && buf_append_str(item, "}]}");
    buf_free(&text);
    return ok;
}

bool agent_compact(Chat *chat, const char *focus, Events *events)
{
    if (chat->count == chat->context_start) {
        report("there is nothing to compact yet");
        return false;
    }
    Event compacting = event_make(EVENT_COMPACTING);
    if (!agent_close_calls(chat) || !events_begin_response(events) || !events_emit(events, &compacting)) {
        return false;
    }
    Buf focus_text;
    buf_init(&focus_text, 64 * 1024);
    bool ok = true;
    if (focus[0] != '\0') {
        ok = buf_appendf(&focus_text, "\n\nThe user asks the summary to attend most to: %s", focus);
    }
    Buf question;
    buf_init(&question, 1024 * 1024);
    Buf answer;
    buf_init(&answer, 4 * 1024 * 1024);
    Buf summary;
    buf_init(&summary, 8 * 1024 * 1024);
    const char *focus_data = focus_text.data;
    if (focus_data == nullptr) {
        focus_data = "";
    }
    // The request comes from Phi, not the user, so it is not taken for
    // the user's latest message.
    ok = ok && message_item("developer", summary_request, focus_data, &question) &&
         codex_ask(chat, question.data, events, &answer);
    if (ok && answer.length == 0) {
        report("the model answered without a summary; the chat is unchanged");
        ok = false;
    }
    ok = ok && message_item("user", summary_heading, answer.data, &summary) &&
         chat_append_summary(chat, summary.data, summary.length);
    buf_free(&focus_text);
    buf_free(&question);
    buf_free(&answer);
    buf_free(&summary);
    return ok;
}

// The context size, in tokens, past which a chat is compacted: a share of
// the model's window, from the model list. 0 when the model is not in the
// list, and then nothing is compacted on its own.
static long long compaction_limit(const Chat *chat)
{
    ModelList *models = malloc(sizeof *models);
    if (models == nullptr) {
        report("out of memory");
        return 0;
    }
    long long limit = 0;
    if (strncmp(chat->model.data, "local:", 6) == 0) {
        models->count = 0;
        extensions_add_models(models);
    } else if (!models_load(models)) {
        models->count = 0;
    }
    const Model *model = models_find(models, chat->model.data);
    if (model != nullptr) {
        limit = model->context_window * compact_percent / 100;
    }
    free(models);
    return limit;
}

static bool compact_if_full(Chat *chat, long long limit, Events *events)
{
    if (limit <= 0 || chat->context_tokens < limit) {
        return true;
    }
    return agent_compact(chat, "", events);
}

static bool prompt_extensions(Chat *chat, const char *text)
{
    Buf context, item;
    buf_init(&context, 64 * 1024);
    buf_init(&item, 512 * 1024);
    bool ok = extensions_prompt(chat, text, &context) &&
              (!context.length || (message_item("developer", context.data, "", &item) &&
                                   chat_append_item(chat, item.data, item.length)));
    buf_free(&context);
    buf_free(&item);
    return ok;
}

// Don't let a polite stop interrupt rewriting the locked queue or land
// between taking the correction and committing it to the chat.
static bool steer(Chat *chat)
{
    if (!runner_has_queued(chat->id)) {
        return true;
    }
    sigset_t stop;
    sigset_t previous;
    if (sigemptyset(&stop) != 0 || sigaddset(&stop, SIGINT) != 0 ||
        sigprocmask(SIG_BLOCK, &stop, &previous) != 0) {
        report("blocking interruption for steering failed: %s", strerror(errno));
        return false;
    }
    Buf steering;
    buf_init(&steering, 64 * 1024 * 1024);
    bool ok = runner_take_steering(chat->id, &steering) &&
              (steering.length == 0 || append_user_message(chat, steering.data, nullptr));
    if (sigprocmask(SIG_SETMASK, &previous, nullptr) != 0) {
        report("restoring interruption after steering failed: %s", strerror(errno));
        buf_free(&steering);
        return false;
    }
    ok = ok && (!steering.length || prompt_extensions(chat, steering.data));
    buf_free(&steering);
    return ok;
}

bool agent_run(Chat *chat, const char *prompt, const char *const *image_paths, size_t image_count, Events *events)
{
    if (image_count > max_prompt_images) {
        report("at most %zu attachments can go with one prompt", max_prompt_images);
        return false;
    }
    // Prepare all attachments before appending the prompt.
    Buf parts, reason;
    buf_init(&parts, 65536);
    buf_init(&reason, 4096);
    bool ready = true;
    for (size_t i = 0; ready && i < image_count; i++) {
        const char *path = image_paths[i];
        if (!strncmp(path, VIDEO_PATH "/", sizeof VIDEO_PATH)) {
            ready = video_attach(chat, path + sizeof VIDEO_PATH - 1, &parts);
        } else {
            ImageRef image;
            ready = chat_add_image(chat, path, &image, &reason);
            if (!ready) report("%s", reason.data);
            ready = ready && buf_append_str(&parts, ",") && chat_append_image_part(&parts, &image);
        }
    }
    buf_free(&reason);
    long long limit = compaction_limit(chat);
    ready = ready && agent_close_calls(chat) && compact_if_full(chat, limit, events) &&
            append_user_message(chat, prompt, &parts);
    buf_free(&parts);
    if (!ready || !prompt_extensions(chat, prompt)) return false;
    for (int round = 0; round < max_rounds; round++) {
        // Only after all calls have results and any compaction has finished:
        // the correction stays verbatim at the tail of the next request.
        if (round > 0 && (!compact_if_full(chat, limit, events) || !steer(chat))) {
            return false;
        }
        if (!events_begin_response(events)) {
            return false;
        }
        size_t first_new = chat->count;
        if (!codex_turn(chat, events)) {
            return false;
        }
        extensions_response(chat, first_new);
        bool called = false;
        if (!run_calls(chat, first_new, events, &called)) {
            return false;
        }
        if (!called) {
            return true;
        }
    }
    report("stopping after %d rounds of tool calls", max_rounds);
    return false;
}

// The instructions are frozen into the chat when it starts, so they may
// mention the date and directory without ever changing mid-chat.
static bool build_instructions(const char *cwd, Buf *out)
{
    time_t now = time(nullptr);
    struct tm local;
    if (localtime_r(&now, &local) == nullptr) {
        report("reading the local time failed");
        return false;
    }
    char date[32];
    if (strftime(date, sizeof date, "%Y-%m-%d", &local) == 0) {
        report("formatting the date failed");
        return false;
    }
    return buf_appendf(out,
                       "You are Phi, a coding agent working in the user's terminal on Linux.\n"
                       "Working directory: %s\n"
                       "Date when this chat started: %s\n"
                       "\n"
                       "You can run commands and read, write and edit files with your tools. Read before you "
                       "edit, and check your work by running it. Be direct and concise in your replies.\n\n"
                       "When changing Phi itself or its extensions, read docs/agent.md in the Phi source tree. "
                       "See docs/extensions.md for an example and src/extensions.h for current callbacks. "
                       "Distinguish what an extension can implement from when core calls it.",
                       cwd, date);
}

bool agent_new_chat(Chat *chat, const char *model, const char *effort, bool temporary)
{
    char cwd[4096];
    if (getcwd(cwd, sizeof cwd) == nullptr) {
        report("reading the working directory failed: %s", strerror(errno));
        return false;
    }
    Buf instructions;
    buf_init(&instructions, 64 * 1024);
    Buf tools;
    buf_init(&tools, max_tools_bytes);
    bool ok = build_instructions(cwd, &instructions) && extensions_new_chat(cwd, &instructions, &tools) &&
              chat_create(chat, cwd, model, effort, instructions.data, tools.data, temporary);
    buf_free(&tools);
    buf_free(&instructions);
    return ok;
}
