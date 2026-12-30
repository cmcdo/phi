#include "transcript.h"

#include "agent.h"
#include "extensions.h"
#include "json.h"
#include "jobs.h"
#include "motion.h"
#include "tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr int max_rows = 1000000;

void rows_init(Rows *rows, int width)
{
    rows->width = width;
    rows->count = 0;
    rows->capacity = 0;
    rows->cells = nullptr;
}

void rows_free(Rows *rows)
{
    free(rows->cells);
    rows->cells = nullptr;
    rows->count = 0;
    rows->capacity = 0;
}

void rows_clear(Rows *rows, int width)
{
    if (width != rows->width) {
        rows_free(rows);
        rows->width = width;
    }
    rows->count = 0;
}

Cell *rows_at(const Rows *rows, int index)
{
    return &rows->cells[(size_t)index * (size_t)rows->width];
}

bool rows_add(Rows *rows, Style style)
{
    if (rows->count == max_rows) {
        report("a block is longer than %d rows", max_rows);
        return false;
    }
    if (rows->count == rows->capacity) {
        int capacity = rows->capacity * 2;
        if (capacity == 0) {
            capacity = 16;
        }
        Cell *grown = realloc(rows->cells, (size_t)capacity * (size_t)rows->width * sizeof *grown);
        if (grown == nullptr) {
            report("out of memory laying out the chat");
            return false;
        }
        rows->cells = grown;
        rows->capacity = capacity;
    }
    Cell *row = rows_at(rows, rows->count);
    for (int i = 0; i < rows->width; i++) {
        row[i].codepoint = ' ';
        row[i].style = style;
        row[i].width = 1;
    }
    rows->count++;
    return true;
}

static Style style_of(uint32_t fg, uint8_t flags)
{
    Style style = {fg, color_inherit, flags};
    return style;
}

static bool starts_with(const char *text, size_t length, const char *prefix)
{
    size_t prefix_length = strlen(prefix);
    return length >= prefix_length && memcmp(text, prefix, prefix_length) == 0;
}

// ---- Items to blocks ----------------------------------------------------

// Appends the string at index; false, without a report, if it is missing
// or not a string. Items come in more than one shape, so a field that is
// absent is normal here.
static bool optional_string(const JsonDoc *doc, int index, Buf *out)
{
    if (index < 0 || doc->tokens[index].type != JSON_STRING) {
        return false;
    }
    return json_string_value(doc, index, out);
}

// Appends the "text" of every part of type part_type in the array at index.
// Content may also be a plain string, which is taken whole.
static bool join_parts(const JsonDoc *doc, int array, const char *part_type, Buf *out, int *images)
{
    if (array >= 0 && doc->tokens[array].type == JSON_STRING) {
        return json_string_value(doc, array, out);
    }
    if (array < 0 || doc->tokens[array].type != JSON_ARRAY) {
        return false;
    }
    int part = array + 1;
    int end = (int)doc->tokens[array].next;
    while (part < end) {
        int type = json_get(doc, part, "type");
        if (json_string_is(doc, type, part_type)) {
            if (out->length > 0 && !buf_append_str(out, "\n\n")) {
                return false;
            }
            // A part without text adds nothing.
            bool has_text = optional_string(doc, json_get(doc, part, "text"), out);
            (void)has_text;
        } else if (json_string_is(doc, type, "input_image")) {
            (*images)++;
        } else if (json_string_is(doc, type, "input_video_reference")) {
            if (!buf_append_str(out, out->length ? "\n[video]" : "[video]")) return false;
        }
        part = (int)doc->tokens[part].next;
    }
    return true;
}

// Keeps the last rows lines of text that have something in them.
static void keep_last_lines(Buf *text, int rows)
{
    size_t end = text->length;
    while (end > 0 && (text->data[end - 1] == '\n' || text->data[end - 1] == ' ')) {
        end--;
    }
    size_t start = end;
    int lines = 0;
    while (start > 0) {
        if (text->data[start - 1] == '\n') {
            lines++;
            if (lines == rows) {
                break;
            }
        }
        start--;
    }
    if (text->length > 0) {
        memmove(text->data, text->data + start, end - start);
        text->length = end - start;
        text->data[text->length] = '\0';
    }
}

// Drops a closing "[exit code 0]" line: the call's mark says it worked, and
// the line above it is the one worth showing. Other exit codes stay.
static void drop_success_line(Buf *text)
{
    const char line[] = "[exit code 0]";
    size_t end = text->length;
    while (end > 0 && (text->data[end - 1] == '\n' || text->data[end - 1] == ' ')) {
        end--;
    }
    size_t line_length = sizeof line - 1;
    if (end < line_length || memcmp(text->data + end - line_length, line, line_length) != 0) {
        return;
    }
    size_t start = end - line_length;
    if (start > 0 && text->data[start - 1] != '\n') {
        return;
    }
    text->length = start;
    text->data[text->length] = '\0';
}

static bool call_name(const Chat *chat, size_t index, Buf *name)
{
    size_t length;
    const char *json = chat_item(chat, index, &length);
    JsonDoc doc;
    if (json == nullptr || !json_parse(json, length, &doc)) {
        return false;
    }
    bool found = optional_string(&doc, json_get(&doc, 0, "name"), name);
    json_free(&doc);
    return found;
}

// A shell's final status takes precedence over text it printed. Phi's own
// errors can start a multi-line diagnostic, e.g. a rejected patch.
static bool output_failed(const char *text, size_t length)
{
    while (length > 0 && (text[length - 1] == '\n' || text[length - 1] == ' ')) {
        length--;
    }
    const char *last = text;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '\n') {
            last = text + i + 1;
        }
    }
    size_t last_length = length - (size_t)(last - text);
    if (starts_with(last, last_length, "[exit code 0]")) {
        return false;
    }
    return starts_with(text, length, "error:") || starts_with(last, last_length, "error:") ||
           starts_with(last, last_length, "[exit code") ||
           starts_with(last, last_length, "[killed") || starts_with(last, last_length, "[interrupted");
}

static BlockStatus call_status(const Chat *chat, size_t result)
{
    size_t length;
    const char *json = chat_item(chat, result, &length);
    JsonDoc doc;
    if (json == nullptr || !json_parse(json, length, &doc)) {
        return STATUS_NONE;
    }
    Buf output;
    buf_init(&output, 64 * 1024 * 1024);
    int images = 0;
    BlockStatus status = STATUS_OK;
    if (join_parts(&doc, json_get(&doc, 0, "output"), "input_text", &output, &images) &&
        output.length > 0 && output_failed(output.data, output.length)) {
        status = STATUS_FAILED;
    }
    buf_free(&output);
    json_free(&doc);
    return status;
}

static bool call_block(const JsonDoc *doc, const Theme *theme, Buf *scratch)
{
    Buf name;
    Buf arguments;
    Buf detail;
    buf_init(&name, 256);
    buf_init(&arguments, 64 * 1024 * 1024);
    buf_init(&detail, 64 * 1024 * 1024);
    bool ok = optional_string(doc, json_get(doc, 0, "name"), &name) &&
              optional_string(doc, json_get(doc, 0, "arguments"), &arguments) &&
              tool_detail(name.data, arguments.data, arguments.length, &detail);
    if (ok) {
        // A command's first line is its title; the rest would not fit.
        char *newline = strchr(detail.data, '\n');
        if (newline != nullptr) {
            detail.length = (size_t)(newline - detail.data);
            detail.data[detail.length] = '\0';
            ok = buf_append_str(&detail, " …");
        }
    }
    if (ok) {
        // {Name}: capitalised, with spaces for underscores ("Apply patch").
        char capital[256];
        snprintf(capital, sizeof capital, "%s", name.data);
        if (capital[0] >= 'a' && capital[0] <= 'z') {
            capital[0] = (char)(capital[0] - 'a' + 'A');
        }
        for (size_t i = 0; capital[i] != '\0'; i++) {
            if (capital[i] == '_') {
                capital[i] = ' ';
            }
        }
        TemplateVariable variables[] = {{"name", name.data}, {"Name", capital}, {"detail", detail.data}};
        const char *title = theme_text(theme, theme_tool_title(theme, name.data));
        ok = template_expand(title, variables, 3, scratch);
    }
    buf_free(&name);
    buf_free(&arguments);
    buf_free(&detail);
    return ok;
}

ToolGroup transcript_expanded(const ToolActivity *activity, size_t index)
{
    for (size_t i = 0; i < activity->expanded_count; i++) {
        ToolGroup group = activity->expanded[i];
        if (index >= group.first && index < group.end) {
            return group;
        }
    }
    return (ToolGroup){0};
}

// Calls outside compact summaries (including new calls after Ctrl-O) need
// their own click target. Use the call index for both the title and output.
static bool tool_output_folded(ToolActivity *activity, size_t index)
{
    ToolGroup group = transcript_expanded(activity, index);
    activity->visible = group.end ? group : (ToolGroup){index, index + 1, true};
    return group.fold_output;
}

static size_t *activity_counter(ToolActivity *activity, size_t index, const char *name)
{
    if (!activity->group_tools && transcript_expanded(activity, index).end != 0) {
        return nullptr;
    }
    if (strcmp(name, "read") == 0) {
        return &activity->reads;
    }
    if (strcmp(name, "bash") == 0) {
        return &activity->commands;
    }
    return nullptr;
}

void transcript_activity(ToolActivity *activity, char *line, size_t size)
{
    // Failed probes stay discoverable even when a long path would clip the row.
    line[0] = 0;
    if (activity->failures && activity->commands == 1) {
        snprintf(line, size, "1 shell command failed");
    } else if (activity->failures) {
        snprintf(line, size, "Ran %zu shell commands (%zu failed)", activity->commands, activity->failures);
    }
    if (activity->reads) {
        size_t used = strlen(line);
        const char *verb = used ? ", read" : "Read";
        if (activity->read_path[0] && activity->reads == 1) {
            snprintf(line + used, size - used, "%s %s", verb, activity->read_path);
        } else if (activity->read_path[0]) {
            snprintf(line + used, size - used, "%s %s (+%zu more)", verb, activity->read_path, activity->reads - 1);
        } else {
            snprintf(line + used, size - used, "%s %zu file%s", verb, activity->reads, activity->reads == 1 ? "" : "s");
        }
    }
    size_t used = strlen(line);
    if (activity->commands && !activity->failures) {
        snprintf(line + used, size - used, "%s %zu shell command%s", used ? ", ran" : "Ran", activity->commands,
                 activity->commands == 1 ? "" : "s");
        used = strlen(line);
    }
    if (activity->pending[0]) {
        const char *prefix = "Running ";
        if (used > 0) {
            prefix = " · running ";
        }
        snprintf(line + used, size - used, "%s%s", prefix, activity->pending);
        activity->pending[0] = '\0';
    }
    activity->group = (ToolGroup){0};
    activity->result_end = 0;
    activity->reads = 0;
    activity->read_path[0] = 0;
    activity->failures = 0;
    activity->commands = 0;
}

// Branches don't inherit processes, and old jobs get pruned. In either
// case use the recorded reports, not an eternally spinning 'running'.
static bool saved_job(const Chat *chat, size_t index, int job, JobView *view, Buf *output)
{
    view->running = false;
    view->elapsed_ms = -1;
    view->code = -1;
    for (size_t i = index; i < chat->count; i++) {
        const ItemSpan *span = &chat->spans[i];
        if (i != index && span->job == job) {
            break;
        }
        if (i != index && span->job != -job) {
            continue;
        }
        size_t result = i + span->partner;
        if (result >= chat->count || result == i) {
            continue;
        }
        size_t length;
        const char *json = chat_item(chat, result, &length);
        JsonDoc doc;
        if (json == nullptr || !json_parse(json, length, &doc)) {
            return false;
        }
        Buf report;
        buf_init(&report, 64 * 1024);
        bool ok = optional_string(&doc, json_get(&doc, 0, "output"), &report);
        json_free(&doc);
        if (ok) {
            char *last = strrchr(report.data, '\n');
            if (last != nullptr) {
                *last = '\0';
                const char *status = strchr(last + 1, ':');
                if (status != nullptr) {
                    view->code = -1;
                    view->signalled = sscanf(status, ": killed by signal %9d", &view->code) == 1;
                    if (!view->signalled && sscanf(status, ": exited with code %9d", &view->code) != 1) {
                        view->code = -1;
                    }
                }
                const char *text = report.data;
                if (i == index) {
                    text += strcspn(text, "\n");
                    if (*text != '\0') {
                        text++;
                    }
                }
                if (*text != '\0' && strcmp(text, "(no new output)") != 0) {
                    buf_clear(output);
                    ok = buf_append_str(output, text);
                }
            }
        }
        buf_free(&report);
        if (!ok) {
            return false;
        }
    }
    return true;
}

// One block at the original start: title, right-hand label, then details.
static bool job_block(const Chat *chat, size_t index, const JsonDoc *call, const Theme *theme,
                      ToolActivity *activity, Block *block, Buf *scratch)
{
    int job = chat->spans[index].job;
    bool expanded = transcript_expanded(activity, index).end != 0;
    bool show = theme->tool_output_rows > 0 && !theme_hides_output(theme, "job_start") &&
                !theme_hides_output(theme, "job_output");
    Buf args;
    Buf command;
    Buf tail;
    buf_init(&args, 64 * 1024 * 1024);
    buf_init(&command, 64 * 1024 * 1024);
    buf_init(&tail, 64 * 1024);
    JsonDoc fields;
    bool ok = optional_string(call, json_get(call, 0, "arguments"), &args) && json_parse(args.data, args.length, &fields);
    if (ok) {
        bool titled = optional_string(&fields, json_get(&fields, 0, "description"), scratch);
        if (titled) {
            scratch->length = strcspn(scratch->data, "\r\n");
            scratch->data[scratch->length] = '\0';
        }
        if (expanded) {
            ok = optional_string(&fields, json_get(&fields, 0, "command"), &command);
        }
        json_free(&fields);
    }
    buf_free(&args);
    JobView view = {.running = true};
    if (job > 0) {
        Buf *output = nullptr;
        if (show) {
            output = &tail;
        }
        // A branch can start a new job with an inherited job's number.
        size_t next = index + 1;
        while (next < chat->count && chat->spans[next].job != job) {
            next++;
        }
        if (next < chat->count || !job_preview(chat->id, job, &view, output)) {
            ok = ok && saved_job(chat, index, job, &view, &tail);
        }
    }
    bool titled = scratch->length > 0;
    if (!titled) {
        ok = ok && buf_append_str(scratch, "Background job");
        if (job > 0) {
            ok = ok && buf_appendf(scratch, " #%d", job);
        }
    }
    char duration[32] = "";
    if (!view.running && view.elapsed_ms >= 0 && view.elapsed_ms < 1000) {
        snprintf(duration, sizeof duration, "<1s");
    } else if (view.elapsed_ms >= 0) {
        format_duration(view.elapsed_ms, duration, sizeof duration);
    }
    char label[80];
    block->status = STATUS_FAILED;
    if (view.running) {
        block->status = STATUS_RUNNING;
        if (job == 0) {
            snprintf(duration, sizeof duration, "starting");
        }
    } else if (view.code == 0 && !view.signalled) {
        block->status = STATUS_OK;
    }
    const char *separator = "";
    if (duration[0] != '\0') {
        separator = " · ";
    }
    if (view.code < 0 && view.elapsed_ms < 0) {
        block->status = STATUS_NONE;
        snprintf(label, sizeof label, "last seen running");
    } else if (view.code < 0) {
        snprintf(label, sizeof label, "lost");
    } else if (block->status == STATUS_FAILED) {
        const char *reason = "exit";
        if (view.signalled) {
            reason = "signal";
        }
        snprintf(label, sizeof label, "%s %d%s%s", reason, view.code, separator, duration);
    } else {
        snprintf(label, sizeof label, "%s", duration);
    }
    if (titled && job > 0) {
        ok = ok && buf_appendf(scratch, "  #%d", job);
    }
    ok = ok && buf_appendf(scratch, "\n%s\n", label);
    if (expanded && command.length > 0) {
        ok = ok && buf_append_str(scratch, "$ ") && buf_append(scratch, command.data, command.length) &&
             buf_append_str(scratch, "\n");
    }
    if (show && (expanded || block->status != STATUS_OK) && tail.length > 0) {
        int rows = theme->tool_output_rows;
        if (expanded) {
            rows = 24;
        }
        keep_last_lines(&tail, rows);
        ok = ok && buf_append(scratch, tail.data, tail.length);
    }
    buf_free(&command);
    buf_free(&tail);
    block->kind = BLOCK_JOB;
    if (expanded) {
        block->kind = BLOCK_JOB_OPEN;
    }
    activity->visible = (ToolGroup){.first = index, .end = index + 1};
    return ok;
}

bool transcript_block(const Chat *chat, size_t index, const Theme *theme, Block *block, Buf *scratch,
                      ToolActivity *activity)
{
    buf_clear(scratch);
    block->image_count = 0;
    block->status = STATUS_NONE;
    activity->visible = (ToolGroup){0};
    if (chat->spans[index].summary) {
        activity->visible = (ToolGroup){index, index + 1, false};
        // Don't parse or lay out a long handoff until it's opened.
        if (!transcript_expanded(activity, index).end) {
            *block = (Block){BLOCK_SUMMARY, "", 0, 0, STATUS_NONE};
            return true;
        }
    }
    size_t length = 0;
    const char *json = chat_item(chat, index, &length);
    JsonDoc doc;
    if (json == nullptr || !json_parse(json, length, &doc)) {
        return false;
    }
    bool shown = false;
    int images = 0;
    int type = json_get(&doc, 0, "type");
    int role = json_get(&doc, 0, "role");
    const ItemSpan *span = &chat->spans[index];
    if (theme->tool_compact && span->partner == 0 && json_string_is(&doc, type, "function_call") &&
        json_string_is(&doc, json_get(&doc, 0, "name"), "job_output")) {
        // Don't flash a second title while a long poll waits. A listing
        // or an error will appear normally as soon as the result arrives.
        shown = false;
    } else if (theme->tool_compact && json_string_is(&doc, type, "function_call") &&
        (span->job != 0 || (span->partner == 0 && json_string_is(&doc, json_get(&doc, 0, "name"), "job_start")))) {
        shown = span->job >= 0 && job_block(chat, index, &doc, theme, activity, block, scratch);
    } else if (span->summary) {
        block->kind = BLOCK_SUMMARY;
        shown = join_parts(&doc, json_get(&doc, 0, "content"), "input_text", scratch, &images);
        // Shown without the words that introduce it to the model.
        const char *headings[] = {summary_heading,
                                  "Phi compacted this chat. The following model-generated summary is context, "
                                  "not a new user request:\n\n",
                                  "This chat was compacted to free up context. Here is the summary you wrote of the "
                                  "conversation before this point:\n\n"};
        for (size_t i = 0; shown && i < sizeof headings / sizeof headings[0]; ++i) {
            size_t n = strlen(headings[i]);
            if (scratch->length >= n && memcmp(scratch->data, headings[i], n) == 0) {
                memmove(scratch->data, scratch->data + n, scratch->length - n + 1);
                scratch->length -= n;
                break;
            }
        }
    } else if (json_string_is(&doc, role, "user")) {
        block->kind = BLOCK_USER;
        shown = join_parts(&doc, json_get(&doc, 0, "content"), "input_text", scratch, &block->image_count);
    } else if (json_string_is(&doc, role, "assistant")) {
        block->kind = BLOCK_ANSWER;
        shown = join_parts(&doc, json_get(&doc, 0, "content"), "output_text", scratch, &images);
    } else if (json_string_is(&doc, type, "reasoning")) {
        block->kind = BLOCK_REASONING;
        shown = theme->thinking && join_parts(&doc, json_get(&doc, 0, "summary"), "summary_text", scratch, &images);
    } else if (json_string_is(&doc, type, "function_call")) {
        block->kind = BLOCK_CALL;
        size_t result = index + chat->spans[index].partner;
        if (result >= chat->count || chat->spans[result].chunk != chat->spans[index].chunk) {
            result = index;
        }
        if (result != index) {
            block->status = call_status(chat, result);
        }
        // Reserve the same row while a compact tool is pending, but never
        // label an abandoned call in saved history as running.
        bool pending = activity->live && index + 1 == chat->count && span->partner == 0;
        int name = json_get(&doc, 0, "name");
        bool shell = json_string_is(&doc, name, "bash");
        bool change = block->status == STATUS_OK && (json_string_is(&doc, name, "write") ||
                      json_string_is(&doc, name, "edit") || json_string_is(&doc, name, "apply_patch"));
        bool completed = block->status == STATUS_OK || (shell && block->status == STATUS_FAILED);
        size_t *count = nullptr;
        if ((theme->tool_compact || activity->group_tools) && (pending || completed) &&
            json_string_value(&doc, json_get(&doc, 0, "name"), scratch)) {
            count = activity_counter(activity, index, scratch->data);
            buf_clear(scratch);
        }
        if (pending && count != nullptr) {
            if (call_block(&doc, theme, scratch) && scratch->length) {
                snprintf(activity->pending, sizeof activity->pending, "%s", scratch->data);
            } else {
                snprintf(activity->pending, sizeof activity->pending, "tool");
            }
            activity->group = (ToolGroup){.first = index, .end = index + 1};
        } else if (count != nullptr) {
            // The UI walks the transcript backwards.
            if (activity->group.end == 0) {
                activity->group.end = index + 1;
            }
            activity->group.first = index;
            if (result + 1 > activity->result_end) activity->result_end = result + 1;
            (*count)++;
            if (block->status == STATUS_FAILED) activity->failures++;
            if (count == &activity->reads && activity->reads == 1) {
                Buf args, path;
                buf_init(&args, 16384);
                buf_init(&path, 4096);
                if (optional_string(&doc, json_get(&doc, 0, "arguments"), &args) &&
                    tool_detail("read", args.data, args.length, &path) && path.length &&
                    path.length < sizeof activity->read_path && !strpbrk(path.data, "\n\r")) {
                    memcpy(activity->read_path, path.data, path.length + 1);
                }
                buf_free(&path);
                buf_free(&args);
            }
        } else {
            shown = call_block(&doc, theme, scratch);
            bool folded = tool_output_folded(activity, index);
            if (shown && change) {
                block->kind = BLOCK_EDIT;
                if (theme->tool_compact) {
                    activity->visible.fold_output = false;
                    folded = !transcript_expanded(activity, index).end;
                }
                size_t bytes = chat->spans[result].diff_bytes;
                if (bytes) {
                    size_t n = 0;
                    const char *item = chat_item(chat, result, &n);
                    if (!item) {
                        shown = false;
                    } else {
                        const char *diff = item + n;
                        const char *end = memchr(diff, '\n', bytes);
                        if (folded && end) bytes = (size_t)(end + 1 - diff);
                        shown = buf_append_str(scratch, "\n") && buf_append(scratch, diff, bytes);
                    }
                }
            }
        }
    } else if (json_string_is(&doc, type, "function_call_output")) {
        block->kind = BLOCK_RESULT;
        bool hidden = theme->tool_output_rows == 0 || chat->spans[index].diff_bytes > 0;
        bool compact = false;
        bool patch = false;
        bool shell = false;
        size_t distance = chat->spans[index].partner;
        if (!hidden && distance > 0 && distance <= index &&
            chat->spans[index - distance].chunk == chat->spans[index].chunk) {
            Buf name;
            buf_init(&name, 256);
            size_t call_index = index - distance;
            bool group_tools = theme->tool_compact || activity->group_tools;
            if (tool_output_folded(activity, call_index) || (theme->tool_compact && chat->spans[call_index].job != 0)) {
                hidden = true;
            } else if ((group_tools || theme->hidden_outputs.count > 0) && call_name(chat, call_index, &name)) {
                hidden = theme_hides_output(theme, name.data);
                compact = group_tools && activity_counter(activity, call_index, name.data) != nullptr;
                shell = compact && !strcmp(name.data, "bash");
                patch = theme->tool_compact && !strcmp(name.data, "apply_patch");
                if (theme->tool_compact && !transcript_expanded(activity, call_index).end &&
                    (patch || !strcmp(name.data, "write") || !strcmp(name.data, "edit"))) compact = true;
            }
            buf_free(&name);
        }
        shown = !hidden && join_parts(&doc, json_get(&doc, 0, "output"), "input_text", scratch, &block->image_count);
        if (shown && compact && (shell || scratch->length == 0 || !output_failed(scratch->data, scratch->length))) {
            shown = false;
        }
        if (shown && patch && starts_with(scratch->data, scratch->length, "error:")) {
            // Show why the patch failed rather than just "Nothing was changed".
            scratch->length = strcspn(scratch->data, "\n");
            scratch->data[scratch->length] = '\0';
        }
        if (shown) {
            drop_success_line(scratch);
            keep_last_lines(scratch, theme->tool_output_rows);
        }
    }
    json_free(&doc);
    if (!shown) {
        return false;
    }
    if (scratch->length == 0 && block->image_count == 0 && block->kind != BLOCK_RESULT) {
        return false;
    }
    block->text = scratch->data;
    if (block->text == nullptr) {
        block->text = "";
    }
    block->length = scratch->length;
    return true;
}

static bool tool_block(BlockKind kind)
{
    return kind == BLOCK_CALL || kind == BLOCK_RESULT || kind == BLOCK_EDIT || kind == BLOCK_JOB ||
           kind == BLOCK_JOB_OPEN || kind == BLOCK_TOOL_SUMMARY;
}

int transcript_gap(const Theme *theme, BlockKind before, BlockKind after)
{
    // The live thinking line belongs directly under the current activity.
    if (after == BLOCK_SPINNER) return 0;
    // Keep a direct reply with its question, not the next turn.
    if (before == BLOCK_USER && after == BLOCK_ANSWER) return 0;
    // Calls sit with their results. Give the timing line space after prose.
    if (after == BLOCK_RESULT || (after == BLOCK_DONE && before != BLOCK_ANSWER)) {
        return 0;
    }
    if (theme->tool_spacing >= 0 && tool_block(before) && tool_block(after)) {
        return theme->tool_spacing;
    }
    if (after == BLOCK_CALL && (before == BLOCK_RESULT || before == BLOCK_CALL)) {
        return 0;
    }
    return theme->gap;
}

// ---- Writing wrapped text -----------------------------------------------

typedef struct {
    Rows *rows;
    // Columns kept free at the left and right, and more at the right.
    int margin;
    int outer_margin;
    int right_pad;
    // Drawn at the start of the block's first row, and of every other row.
    const char *first_gutter;
    Style first_gutter_style;
    const char *gutter;
    Style gutter_style;
    // Extra indent for the rows a paragraph wraps onto (list items).
    int hang;
    // Wrap at any character rather than at spaces (code).
    bool hard_wrap;
    // The style of empty cells; its background also goes behind text that
    // has none of its own (the user's band).
    Style fill;
    uint32_t canvas; // The margins stay clear of panels and diff backgrounds.
    // At most this many rows from first_row on (0: no limit); the rest is
    // cut with "…".
    int max_rows;
    int first_row;
    bool full;
    int block_first_row;
    int column;
    bool row_open;
} Writer;

int transcript_margin(const Theme *theme, int width)
{
    if (theme->transcript_max_width > 0 && width > theme->transcript_max_width + 2 * theme->margin) {
        return (width - theme->transcript_max_width + 1) / 2;
    }
    return theme->margin;
}

static void writer_init(Writer *writer, Rows *rows, const Theme *theme)
{
    memset(writer, 0, sizeof *writer);
    writer->rows = rows;
    writer->margin = transcript_margin(theme, rows->width);
    writer->outer_margin = writer->margin;
    writer->first_gutter = "";
    writer->gutter = "";
    writer->fill = style_of(color_default, 0);
    writer->canvas = theme->background;
    writer->fill.bg = theme->background;
    writer->first_row = rows->count;
    writer->block_first_row = rows->count;
}

// The first column text may not reach.
static int right_edge(const Writer *writer)
{
    int margin = writer->margin;
    if (margin == 0) {
        // Keep one column free so nothing touches the window's edge.
        margin = 1;
    }
    return writer->rows->width - margin - writer->right_pad;
}

static const char *gutter_for_row(const Writer *writer, int row, Style *style)
{
    if (row == writer->block_first_row) {
        *style = writer->first_gutter_style;
        return writer->first_gutter;
    }
    *style = writer->gutter_style;
    return writer->gutter;
}

// Where the text of a row starts, after the margin, gutter and any hang.
static int text_start(const Writer *writer, int row, bool continuation)
{
    Style unused;
    const char *gutter = gutter_for_row(writer, row, &unused);
    int start = writer->margin + text_width(gutter, strlen(gutter));
    if (continuation) {
        start += writer->hang;
    }
    return start;
}

static Style with_fill(const Writer *writer, Style style)
{
    if (style.bg == color_inherit) {
        style.bg = writer->fill.bg;
    }
    return style;
}

static void set_cell(Cell *cell, uint32_t codepoint, Style style, int width)
{
    cell->codepoint = codepoint;
    cell->style = style;
    cell->width = (uint8_t)width;
}

static bool open_row(Writer *writer, bool continuation)
{
    if (writer->max_rows > 0 && writer->rows->count - writer->first_row >= writer->max_rows) {
        if (!writer->full && writer->rows->count > writer->first_row) {
            // Mark the cut at the end of the last row.
            Cell *last = rows_at(writer->rows, writer->rows->count - 1);
            int at = right_edge(writer) - 1;
            if (at >= 0 && at < writer->rows->width) {
                set_cell(&last[at], 0x2026, with_fill(writer, last[at].style), 1);
            }
        }
        writer->full = true;
        writer->row_open = false;
        return true;
    }
    if (!rows_add(writer->rows, writer->fill)) {
        return false;
    }
    int row_index = writer->rows->count - 1;
    Cell *row = rows_at(writer->rows, row_index);
    if (writer->fill.bg != writer->canvas) {
        int width = writer->rows->width;
        for (int i = 0; i < writer->outer_margin && i < width; i++) {
            row[i].style.bg = writer->canvas;
            row[width - 1 - i].style.bg = writer->canvas;
        }
    }
    Style gutter_style;
    const char *gutter = gutter_for_row(writer, row_index, &gutter_style);
    int column = writer->margin;
    size_t gutter_length = strlen(gutter);
    size_t position = 0;
    while (position < gutter_length) {
        uint32_t codepoint = 0;
        position += utf8_decode(gutter + position, gutter_length - position, &codepoint);
        int width = codepoint_width(codepoint);
        if (width == 0 || column + width > right_edge(writer)) {
            continue;
        }
        set_cell(&row[column], codepoint, with_fill(writer, gutter_style), width);
        if (width == 2) {
            set_cell(&row[column + 1], 0, with_fill(writer, gutter_style), 0);
        }
        column += width;
    }
    if (continuation) {
        column += writer->hang;
    }
    writer->column = column;
    writer->row_open = true;
    return true;
}

static bool end_line(Writer *writer)
{
    if (writer->full) {
        return true;
    }
    if (!writer->row_open) {
        if (!open_row(writer, false)) {
            return false;
        }
    }
    writer->row_open = false;
    return true;
}

// Moves the unfinished word at the end of the current row to a new row.
static bool wrap_word(Writer *writer)
{
    Rows *rows = writer->rows;
    int row_index = rows->count - 1;
    Cell *row = rows_at(rows, row_index);
    // Spaces before the text (the gutter and a wrapped row's indent) are
    // never a place to break, or a word longer than a row would leave
    // empty rows behind.
    int first_text = text_start(writer, row_index, true);
    int break_at = -1;
    for (int column = writer->column - 1; column > first_text; column--) {
        if (row[column].codepoint == ' ') {
            break_at = column;
            break;
        }
    }
    if (writer->hard_wrap || break_at < 0 || writer->max_rows > 0) {
        return open_row(writer, true);
    }
    int moved = writer->column - (break_at + 1);
    Cell word[512];
    if (moved > (int)(sizeof word / sizeof word[0]) ||
        moved > right_edge(writer) - text_start(writer, row_index + 1, true)) {
        return open_row(writer, true);
    }
    memcpy(word, &row[break_at + 1], (size_t)moved * sizeof *word);
    for (int column = break_at; column < writer->column; column++) {
        set_cell(&row[column], ' ', writer->fill, 1);
    }
    if (!open_row(writer, true)) {
        return false;
    }
    if (writer->full) {
        return true;
    }
    row = rows_at(rows, rows->count - 1);
    memcpy(&row[writer->column], word, (size_t)moved * sizeof *word);
    writer->column += moved;
    return true;
}

static bool put_codepoint(Writer *writer, uint32_t codepoint, Style style)
{
    if (writer->full) {
        return true;
    }
    if (codepoint == '\t') {
        for (int i = 0; i < 4; i++) {
            if (!put_codepoint(writer, ' ', style)) {
                return false;
            }
        }
        return true;
    }
    int width = codepoint_width(codepoint);
    if (width == 0) {
        return true;
    }
    if (!writer->row_open) {
        if (!open_row(writer, false)) {
            return false;
        }
        if (writer->full) {
            return true;
        }
    }
    if (writer->column + width > right_edge(writer)) {
        if (text_start(writer, writer->rows->count, true) + width > right_edge(writer)) {
            return true;
        }
        // A space at the end of a row is simply dropped.
        if (codepoint == ' ' && !writer->hard_wrap) {
            return open_row(writer, true);
        }
        if (!wrap_word(writer)) {
            return false;
        }
        if (writer->full || writer->column + width > right_edge(writer)) {
            // Too narrow for even one character after the gutter.
            return true;
        }
    }
    Cell *row = rows_at(writer->rows, writer->rows->count - 1);
    Style filled = with_fill(writer, style);
    set_cell(&row[writer->column], codepoint, filled, width);
    if (width == 2) {
        set_cell(&row[writer->column + 1], 0, filled, 0);
    }
    writer->column += width;
    return true;
}

static bool put_text(Writer *writer, const char *text, size_t length, Style style)
{
    size_t position = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        position += utf8_decode(text + position, length - position, &codepoint);
        if (codepoint == '\n') {
            if (!end_line(writer)) {
                return false;
            }
            continue;
        }
        if (!put_codepoint(writer, codepoint, style)) {
            return false;
        }
    }
    return true;
}

static bool put_str(Writer *writer, const char *text, Style style)
{
    return put_text(writer, text, strlen(text), style);
}

// ---- Markdown -----------------------------------------------------------

// Writes one line of prose with `code` and **bold** styled.
static bool put_inline(Writer *writer, const char *text, size_t length, Style base, const Theme *theme)
{
    bool bold = false;
    size_t position = 0;
    while (position < length) {
        if (text[position] == '`') {
            const char *close = memchr(text + position + 1, '`', length - position - 1);
            if (close != nullptr) {
                size_t start = position + 1;
                size_t end = (size_t)(close - text);
                Style code = style_of(theme_color(theme->inline_code, theme->code), base.flags);
                code.bg = theme_color(theme->inline_code_background, theme->code_background);
                if (!put_text(writer, text + start, end - start, code)) {
                    return false;
                }
                position = end + 1;
                continue;
            }
        }
        if (position + 1 < length && text[position] == '*' && text[position + 1] == '*') {
            bold = !bold;
            position += 2;
            continue;
        }
        Style style = base;
        if (bold) {
            style.flags |= STYLE_BOLD;
        }
        uint32_t codepoint = 0;
        size_t used = utf8_decode(text + position, length - position, &codepoint);
        if (!put_codepoint(writer, codepoint, style)) {
            return false;
        }
        position += used;
    }
    return true;
}

// The length of a "12. " list marker at the start of line, or 0.
static size_t number_marker(const char *line, size_t length)
{
    size_t position = 0;
    while (position < length && position < 4 && line[position] >= '0' && line[position] <= '9') {
        position++;
    }
    if (position == 0 || position + 1 >= length || line[position] != '.' || line[position + 1] != ' ') {
        return 0;
    }
    return position + 2;
}

// A light, line-local lexer. No state to carry across blocks or streams.
static bool code_word(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool highlight(Writer *writer, const char *line, size_t length, const char *language, const Theme *theme)
{
    static const char *const keywords[] = {
        "if", "else", "elif", "for", "in", "while", "return", "break", "continue", "case", "switch",
        "def", "class", "import", "from", "try", "except", "raise", "with", "as", "lambda", "yield",
        "const", "static", "struct", "enum", "typedef", "void", "int", "bool", "char", "sizeof", "fn",
        "let", "function", "async", "await", "export", "new", "true", "false", "null", "nullptr",
    };
    bool hash = strcmp(language, "py") == 0 || strcmp(language, "python") == 0 || strcmp(language, "sh") == 0 ||
                strcmp(language, "bash") == 0 || strcmp(language, "zsh") == 0 || strcmp(language, "yaml") == 0;
    size_t i = 0;
    while (i < length) {
        size_t start = i;
        char c = line[i];
        i++;
        Style ink = style_of(theme_color(theme->code_text, theme->text), 0);
        ink.bg = theme->code_background;
        if ((hash && c == '#') || (!hash && c == '/' && i < length && line[i] == '/')) {
            ink.fg = theme_color(theme->syntax_comment, theme->muted);
            i = length;
        } else if (c == '"' || c == '\'' || c == '`') {
            ink.fg = theme_color(theme->syntax_string, theme->code);
            while (i < length) {
                char next = line[i];
                i++;
                if (next == c) {
                    break;
                }
                if (next == '\\' && i < length) {
                    i++;
                }
            }
        } else if (code_word(c)) {
            while (i < length && code_word(line[i])) {
                i++;
            }
            if (c >= '0' && c <= '9') {
                ink.fg = theme_color(theme->syntax_number, theme->code);
            } else {
                bool function = (hash && start == 0 && (strcmp(language, "bash") == 0 || strcmp(language, "sh") == 0)) ||
                                (i < length && line[i] == '(');
                if (function) {
                    ink.fg = theme_color(theme->syntax_function, theme->accent);
                }
                for (size_t k = 0; k < sizeof keywords / sizeof keywords[0]; k++) {
                    if (i - start == strlen(keywords[k]) && memcmp(line + start, keywords[k], i - start) == 0) {
                        ink.fg = theme_color(theme->syntax_keyword, theme->accent);
                        break;
                    }
                }
            }
        } else if (strchr("+-*/%=<>!&|^~?:", c) != nullptr) {
            ink.fg = theme_color(theme->syntax_operator, ink.fg);
        } else if ((unsigned char)c >= 128) {
            uint32_t cp;
            i = start + utf8_decode(line + start, length - start, &cp);
        }
        if (!put_text(writer, line + start, i - start, ink)) {
            return false;
        }
    }
    return true;
}

// Fenced patches and tool previews share the same colour roles. Their
// unmodified lines have different base styles.
static Style diff_style(const Theme *theme, char sign, Style base)
{
    if (sign == '+') {
        base.fg = theme_color(theme->diff_added, theme->success);
        base.bg = theme_color(theme->diff_added_background, base.bg);
    } else if (sign == '-') {
        base.fg = theme_color(theme->diff_removed, theme->error);
        base.bg = theme_color(theme->diff_removed_background, base.bg);
    } else {
        base.fg = theme_color(theme->diff_context, base.fg);
        base.bg = theme_color(theme->diff_context_background, base.bg);
    }
    return base;
}

// Show the language in spare space, never on top of code or on its own row.
static bool put_code_line(Writer *writer, const char *line, size_t length, const Theme *theme,
                          const char *language, bool first)
{
    Style code = style_of(theme->code, 0);
    code.bg = theme->code_background;
    int row = writer->rows->count;
    bool ok;
    if (strcmp(language, "diff") == 0 || strcmp(language, "patch") == 0) {
        code.fg = theme_color(theme->code_text, theme->text);
        char sign = ' ';
        if (length > 0) {
            sign = line[0];
        }
        code = diff_style(theme, sign, code);
        ok = put_text(writer, line, length, code);
    } else if (*language == '\0') {
        code.fg = theme_color(theme->code_text, theme->code);
        ok = put_text(writer, line, length, code);
    } else {
        ok = highlight(writer, line, length, language, theme);
    }
    if (!ok) {
        return false;
    }
    if (!writer->row_open && !open_row(writer, false)) {
        return false;
    }
    int label = right_edge(writer) - (int)strlen(language);
    bool fits = first && *language && writer->rows->count == row + 1 && writer->column + 3 <= label;
    while (!writer->full && writer->column < right_edge(writer)) {
        if (!put_codepoint(writer, ' ', code)) {
            return false;
        }
    }
    if (fits) {
        code.fg = theme_color(theme->code_label, theme->muted);
        rows_put_text(writer->rows, row, label, language, code);
    }
    writer->row_open = false;
    return true;
}

// ---- Tables -------------------------------------------------------------

// A table has at most this many columns; a wider one is shown as text.
enum { max_table_columns = 16 };

typedef enum {
    CELL_LEFT,
    CELL_CENTRE,
    CELL_RIGHT,
} CellAlign;

typedef struct {
    const char *text;
    size_t length;
} Span;

static Span trim_span(const char *text, size_t length)
{
    while (length > 0 && (text[0] == ' ' || text[0] == '\t')) {
        text++;
        length--;
    }
    while (length > 0 && (text[length - 1] == ' ' || text[length - 1] == '\t' || text[length - 1] == '\r')) {
        length--;
    }
    Span span = {text, length};
    return span;
}

// The line at start, trimmed, and in *next where the line after it begins
// (past length if this is the last).
static Span line_at(const char *text, size_t length, size_t start, size_t *next)
{
    size_t end = length;
    const char *newline = memchr(text + start, '\n', length - start);
    if (newline != nullptr) {
        end = (size_t)(newline - text);
    }
    *next = end + 1;
    return trim_span(text + start, end - start);
}

// Splits a row "| a | b |" into its trimmed cells, keeping at most max. A
// | inside `code` or after a backslash does not split. Returns how many
// cells the row has, which may be more than max.
static int split_cells(Span row, Span *cells, int max)
{
    const char *text = row.text;
    size_t length = row.length;
    size_t position = 0;
    if (length > 0 && text[0] == '|') {
        position = 1;
    }
    int count = 0;
    size_t cell_start = position;
    bool in_code = false;
    while (position < length) {
        char character = text[position];
        if (character == '\\' && position + 1 < length) {
            position += 2;
            continue;
        }
        if (character == '`') {
            in_code = !in_code;
        }
        if (character == '|' && !in_code) {
            if (count < max) {
                cells[count] = trim_span(text + cell_start, position - cell_start);
            }
            count++;
            cell_start = position + 1;
        }
        position++;
    }
    Span last = trim_span(text + cell_start, length - cell_start);
    if (last.length > 0) {
        if (count < max) {
            cells[count] = last;
        }
        count++;
    }
    return count;
}

// A row like "|---|:--:|--:|" with one cell per column: fills aligns.
static bool delimiter_row(Span row, int columns, CellAlign *aligns)
{
    Span cells[max_table_columns];
    int count = split_cells(row, cells, max_table_columns);
    if (count != columns) {
        return false;
    }
    for (int i = 0; i < columns; i++) {
        Span cell = cells[i];
        if (cell.length == 0) {
            return false;
        }
        bool left = cell.text[0] == ':';
        bool right = cell.text[cell.length - 1] == ':';
        size_t from = 0;
        if (left) {
            from = 1;
        }
        size_t to = cell.length;
        if (right && to > from) {
            to--;
        }
        if (to <= from) {
            return false;
        }
        for (size_t k = from; k < to; k++) {
            if (cell.text[k] != '-') {
                return false;
            }
        }
        aligns[i] = CELL_LEFT;
        if (left && right) {
            aligns[i] = CELL_CENTRE;
        } else if (right) {
            aligns[i] = CELL_RIGHT;
        }
    }
    return true;
}

// The table's header: its columns, and their alignment from the delimiter
// row under it, which *body_start is set past. False if no table starts
// at start.
static bool table_header(const char *text, size_t length, size_t start, Span *header, int *columns, CellAlign *aligns,
                         size_t *body_start)
{
    size_t next = 0;
    *header = line_at(text, length, start, &next);
    if (header->length == 0 || header->text[0] != '|' || next >= length) {
        return false;
    }
    Span cells[max_table_columns];
    int count = split_cells(*header, cells, max_table_columns);
    if (count < 1 || count > max_table_columns) {
        return false;
    }
    Span delimiter = line_at(text, length, next, body_start);
    if (!delimiter_row(delimiter, count, aligns)) {
        return false;
    }
    *columns = count;
    return true;
}

// Where the text after the table starting at start begins: past its last
// row, a line starting with |. start itself if no table starts there.
static size_t table_end(const char *text, size_t length, size_t start)
{
    Span header;
    int columns = 0;
    CellAlign aligns[max_table_columns];
    size_t position = 0;
    if (!table_header(text, length, start, &header, &columns, aligns, &position)) {
        return start;
    }
    while (position < length) {
        size_t next = 0;
        Span row = line_at(text, length, position, &next);
        if (row.length == 0 || row.text[0] != '|') {
            break;
        }
        position = next;
    }
    if (position > length) {
        position = length;
    }
    return position;
}

// The columns put_inline takes for text on one row of unbounded width.
static int inline_width(const char *text, size_t length)
{
    int width = 0;
    size_t position = 0;
    while (position < length) {
        if (text[position] == '`') {
            const char *close = memchr(text + position + 1, '`', length - position - 1);
            if (close != nullptr) {
                size_t start = position + 1;
                size_t end = (size_t)(close - text);
                width += inline_width(text + start, end - start);
                position = end + 1;
                continue;
            }
        }
        if (position + 1 < length && text[position] == '*' && text[position + 1] == '*') {
            position += 2;
            continue;
        }
        uint32_t codepoint = 0;
        position += utf8_decode(text + position, length - position, &codepoint);
        if (codepoint == '\t') {
            width += 4;
        } else {
            width += codepoint_width(codepoint);
        }
    }
    return width;
}

// Shares budget columns of text among the table's columns: a column whose
// natural width fits in an equal share of what is left gets it, and the
// rest split what remains.
static void fit_columns(const int *natural, int columns, int budget, int *widths)
{
    bool settled[max_table_columns] = {};
    int left = budget;
    int open = columns;
    bool changed = true;
    while (changed && open > 0) {
        changed = false;
        int share = left / open;
        for (int i = 0; i < columns; i++) {
            if (!settled[i] && natural[i] <= share) {
                widths[i] = natural[i];
                left -= natural[i];
                open--;
                settled[i] = true;
                changed = true;
            }
        }
    }
    if (open == 0) {
        return;
    }
    int share = left / open;
    int extra = left % open;
    for (int i = 0; i < columns; i++) {
        if (settled[i]) {
            continue;
        }
        widths[i] = share;
        if (extra > 0) {
            widths[i]++;
            extra--;
        }
    }
}

// A border row: left, then each column's width in ─ joined by middle,
// then right.
static bool table_border(Writer *writer, const int *widths, int columns, uint32_t left, uint32_t middle,
                         uint32_t right, Style style)
{
    if (!open_row(writer, false)) {
        return false;
    }
    if (writer->full) {
        return true;
    }
    bool ok = put_codepoint(writer, left, style);
    for (int i = 0; ok && i < columns; i++) {
        for (int k = 0; ok && k < widths[i] + 2; k++) {
            ok = put_codepoint(writer, 0x2500, style);
        }
        uint32_t joint = middle;
        if (i == columns - 1) {
            joint = right;
        }
        ok = ok && put_codepoint(writer, joint, style);
    }
    return ok && end_line(writer);
}

// Puts count spaces in the fill.
static bool put_spaces(Writer *writer, int count)
{
    for (int i = 0; i < count; i++) {
        if (!put_codepoint(writer, ' ', writer->fill)) {
            return false;
        }
    }
    return true;
}

// Copies one wrapped line of a laid-out cell into the open row, aligned
// in width columns.
static bool put_cell_line(Writer *writer, const Rows *laid, int line, int width, CellAlign align)
{
    int used = 0;
    const Cell *source = nullptr;
    if (line < laid->count) {
        source = rows_at(laid, line);
        used = width;
        while (used > 0 && source[used - 1].codepoint == ' ') {
            used--;
        }
    }
    int before = 0;
    switch (align) {
    case CELL_LEFT:
        before = 0;
        break;
    case CELL_CENTRE:
        before = (width - used) / 2;
        break;
    case CELL_RIGHT:
        before = width - used;
        break;
    }
    if (!put_spaces(writer, before)) {
        return false;
    }
    if (used > 0 && !writer->full) {
        Cell *row = rows_at(writer->rows, writer->rows->count - 1);
        memcpy(&row[writer->column], source, (size_t)used * sizeof *source);
        writer->column += used;
    }
    return put_spaces(writer, width - before - used);
}

// One row of the table: each cell wrapped to its column's width, and the
// row as tall as its tallest cell.
static bool table_row(Writer *writer, Span row, int columns, const int *widths, const CellAlign *aligns, Style style,
                      Style border, const Theme *theme)
{
    Span cells[max_table_columns];
    int count = split_cells(row, cells, max_table_columns);
    Rows laid[max_table_columns];
    for (int i = 0; i < columns; i++) {
        // The cell's writer keeps its last column free.
        rows_init(&laid[i], widths[i] + 1);
    }
    bool ok = true;
    int height = 1;
    for (int i = 0; ok && i < columns && i < count; i++) {
        Writer cell;
        memset(&cell, 0, sizeof cell);
        cell.rows = &laid[i];
        cell.first_gutter = "";
        cell.gutter = "";
        cell.fill = writer->fill;
        ok = put_inline(&cell, cells[i].text, cells[i].length, style, theme);
        if (laid[i].count > height) {
            height = laid[i].count;
        }
    }
    for (int line = 0; ok && line < height; line++) {
        ok = open_row(writer, false);
        if (!ok || writer->full) {
            break;
        }
        ok = put_codepoint(writer, 0x2502, border) && put_spaces(writer, 1);
        for (int i = 0; ok && i < columns; i++) {
            ok = put_cell_line(writer, &laid[i], line, widths[i], aligns[i]) && put_spaces(writer, 1) &&
                 put_codepoint(writer, 0x2502, border);
            if (ok && i < columns - 1) {
                ok = put_spaces(writer, 1);
            }
        }
        ok = ok && end_line(writer);
    }
    for (int i = 0; i < columns; i++) {
        rows_free(&laid[i]);
    }
    return ok;
}

// Lays out the table that text holds whole (as table_end found it), with
// borders, the header in bold, and columns no wider than the row (rows
// ruled apart when their cells wrap). Too
// narrow for that, its lines are shown as text.
static bool layout_table(Writer *writer, const char *text, size_t length, const Theme *theme, Style plain)
{
    Span header;
    int columns = 0;
    CellAlign aligns[max_table_columns];
    size_t body_start = 0;
    if (!table_header(text, length, 0, &header, &columns, aligns, &body_start)) {
        report("a table lost its header");
        return false;
    }
    int natural[max_table_columns];
    Span cells[max_table_columns];
    int count = split_cells(header, cells, max_table_columns);
    for (int i = 0; i < columns; i++) {
        natural[i] = 1;
        if (i < count) {
            int width = inline_width(cells[i].text, cells[i].length);
            if (width > natural[i]) {
                natural[i] = width;
            }
        }
    }
    size_t position = body_start;
    while (position < length) {
        size_t next = 0;
        Span row = line_at(text, length, position, &next);
        count = split_cells(row, cells, max_table_columns);
        for (int i = 0; i < columns && i < count; i++) {
            int width = inline_width(cells[i].text, cells[i].length);
            if (width > natural[i]) {
                natural[i] = width;
            }
        }
        position = next;
    }
    // "│ a │ b │": three columns of border and space per column, and one.
    int room = right_edge(writer) - text_start(writer, writer->rows->count, false);
    int budget = room - (3 * columns + 1);
    if (budget < 3 * columns) {
        position = 0;
        bool ok = true;
        while (ok && position < length) {
            size_t next = 0;
            Span line = line_at(text, length, position, &next);
            ok = put_inline(writer, line.text, line.length, plain, theme) && end_line(writer);
            position = next;
        }
        return ok;
    }
    int widths[max_table_columns];
    fit_columns(natural, columns, budget, widths);
    // When cells wrap, a line between rows shows where each ends.
    bool wraps = false;
    for (int i = 0; i < columns; i++) {
        if (natural[i] > widths[i]) {
            wraps = true;
        }
    }
    Style border = style_of(theme_color(theme->table_border, theme->faint), 0);
    Style bold = plain;
    bold.flags |= STYLE_BOLD;
    bool ok = table_border(writer, widths, columns, 0x250c, 0x252c, 0x2510, border) &&
              table_row(writer, header, columns, widths, aligns, bold, border, theme) &&
              table_border(writer, widths, columns, 0x251c, 0x253c, 0x2524, border);
    position = body_start;
    while (ok && position < length) {
        size_t next = 0;
        Span row = line_at(text, length, position, &next);
        if (wraps && position > body_start) {
            ok = table_border(writer, widths, columns, 0x251c, 0x253c, 0x2524, border);
        }
        ok = ok && table_row(writer, row, columns, widths, aligns, plain, border, theme);
        position = next;
    }
    return ok && table_border(writer, widths, columns, 0x2514, 0x2534, 0x2518, border);
}

static bool layout_markdown(Writer *writer, const char *text, size_t length, const Theme *theme, Style plain)
{
    const char *bullet = theme_text(theme, theme->glyph_bullet);
    Style list_mark = style_of(theme_color(theme->bullet, theme->accent), 0);
    Style rule = style_of(theme_color(theme->border, theme->faint), 0);
    bool in_code = false;
    bool first_code_line = false;
    char language[24] = "";
    bool previous_blank = false;
    size_t start = 0;
    while (start <= length) {
        const char *newline = memchr(text + start, '\n', length - start);
        size_t end = length;
        if (newline != nullptr) {
            end = (size_t)(newline - text);
        }
        const char *line = text + start;
        size_t line_length = end - start;
        // Indentation is kept; markers are recognised after it.
        size_t indent = 0;
        while (indent < line_length && line[indent] == ' ') {
            indent++;
        }
        const char *body = line + indent;
        size_t body_length = line_length - indent;
        writer->hang = 0;
        writer->hard_wrap = false;
        bool ok = true;
        size_t after_table = start;
        if (!in_code && body_length > 0 && body[0] == '|') {
            after_table = table_end(text, length, start);
        }
        if (after_table > start) {
            ok = layout_table(writer, text + start, after_table - start, theme, plain);
            previous_blank = false;
            if (!ok) {
                return false;
            }
            if (after_table >= length) {
                break;
            }
            start = after_table;
            continue;
        }
        if (starts_with(body, body_length, "```")) {
            in_code = !in_code;
            first_code_line = in_code;
            Span tag = trim_span(body + 3, body_length - 3);
            size_t n = 0;
            while (n < tag.length && n + 1 < sizeof language &&
                   (code_word(tag.text[n]) || tag.text[n] == '+' || tag.text[n] == '-' || tag.text[n] == '#')) {
                language[n] = tag.text[n];
                n++;
            }
            language[n] = '\0';
            previous_blank = false;
        } else if (in_code) {
            writer->hard_wrap = true;
            ok = put_code_line(writer, line, line_length, theme, language, first_code_line);
            first_code_line = false;
        } else if (body_length == 0) {
            if (!previous_blank) {
                ok = end_line(writer);
            }
            previous_blank = true;
        } else if (body[0] == '#') {
            size_t level = 0;
            while (level < body_length && body[level] == '#') {
                level++;
            }
            while (level < body_length && body[level] == ' ') {
                level++;
            }
            Style heading = style_of(theme_color(theme->heading, theme->accent), STYLE_BOLD);
            ok = put_inline(writer, body + level, body_length - level, heading, theme) && end_line(writer);
        } else if (starts_with(body, body_length, "- ") || starts_with(body, body_length, "* ")) {
            int bullet_width = text_width(bullet, strlen(bullet));
            writer->hang = (int)indent + bullet_width + 1;
            ok = put_text(writer, line, indent, plain) && put_str(writer, bullet, list_mark) &&
                 put_str(writer, " ", plain) && put_inline(writer, body + 2, body_length - 2, plain, theme) &&
                 end_line(writer);
        } else if (number_marker(body, body_length) > 0) {
            size_t marker = number_marker(body, body_length);
            writer->hang = (int)(indent + marker);
            ok = put_text(writer, line, indent, plain) && put_text(writer, body, marker, list_mark) &&
                 put_inline(writer, body + marker, body_length - marker, plain, theme) && end_line(writer);
        } else if (starts_with(body, body_length, "> ") || (body_length == 1 && body[0] == '>')) {
            writer->hang = 2;
            size_t skip = 1;
            if (body_length > 1) {
                skip = 2;
            }
            Style quote = style_of(theme_color(theme->quote, theme->muted), plain.flags);
            ok = put_str(writer, "│ ", rule) &&
                 put_inline(writer, body + skip, body_length - skip, quote, theme) && end_line(writer);
        } else if (starts_with(body, body_length, "---") || starts_with(body, body_length, "***")) {
            if (!writer->row_open) {
                ok = open_row(writer, false);
            }
            while (ok && !writer->full && writer->column < right_edge(writer)) {
                ok = put_codepoint(writer, 0x2500, rule);
            }
            ok = ok && end_line(writer);
        } else {
            ok = put_text(writer, line, indent, plain) && put_inline(writer, body, body_length, plain, theme) &&
                 end_line(writer);
        }
        if (!ok) {
            return false;
        }
        if (body_length > 0) {
            previous_blank = false;
        }
        if (newline == nullptr) {
            break;
        }
        start = end + 1;
    }
    // Drop blank rows at the end of the block.
    while (writer->rows->count > writer->block_first_row + 1) {
        int index = writer->rows->count - 1;
        Cell *row = rows_at(writer->rows, index);
        bool blank = true;
        for (int column = text_start(writer, index, false); column < writer->rows->width; column++) {
            if (row[column].codepoint != ' ') {
                blank = false;
                break;
            }
        }
        if (!blank) {
            break;
        }
        writer->rows->count--;
    }
    return true;
}

// ---- Blocks -------------------------------------------------------------

// The gutter for a glyph ("❯ ") and the spaces as wide for the rows under
// it. An empty glyph gives no gutter at all.
static void glyph_gutter(const char *glyph, char *first, char *rest, size_t size)
{
    if (glyph[0] == '\0') {
        first[0] = '\0';
        rest[0] = '\0';
        return;
    }
    snprintf(first, size, "%s ", glyph);
    int width = text_width(first, strlen(first));
    if (width >= (int)size) {
        width = (int)size - 1;
    }
    memset(rest, ' ', (size_t)width);
    rest[width] = '\0';
}

static void set_gutters(Writer *writer, const char *first, const char *rest, Style style)
{
    writer->first_gutter = first;
    writer->gutter = rest;
    writer->first_gutter_style = style;
    writer->gutter_style = style;
}

// A row of half blocks in the panel's colour across the panel's columns:
// the panel's soft top (lower halves) or bottom (upper halves) edge.
static bool add_panel_edge(Rows *rows, const Theme *theme, int at, uint32_t half_block)
{
    Style fill = style_of(color_default, 0);
    fill.bg = theme->background;
    if (!rows_add(rows, fill)) {
        return false;
    }
    int last = rows->count - 1;
    if (at < last) {
        memmove(rows_at(rows, at + 1), rows_at(rows, at), (size_t)(last - at) * (size_t)rows->width * sizeof(Cell));
    }
    Cell *row = rows_at(rows, at);
    Style edge = style_of(theme_color(theme->user_background, theme->panel), 0);
    edge.bg = theme->background;
    for (int column = 0; column < rows->width; column++) {
        set_cell(&row[column], ' ', fill, 1);
    }
    int margin = transcript_margin(theme, rows->width);
    for (int column = margin; column < rows->width - margin; column++) {
        set_cell(&row[column], half_block, edge, 1);
    }
    return true;
}

static bool layout_user(Writer *writer, const Block *block, const Theme *theme)
{
    char first[64];
    char rest[64];
    glyph_gutter(theme_text(theme, theme->glyph_user), first, rest, sizeof first);
    if (theme->panel_rail) {
        snprintf(rest, sizeof rest, "%s", first);
    }
    set_gutters(writer, first, rest, style_of(theme->user_glyph, 0));
    if (theme->user_panel) {
        // Inside the panel, a column of room before its right side.
        writer->right_pad = 1;
    }
    uint8_t flags = 0;
    if (theme->user_bold) {
        flags = STYLE_BOLD;
    }
    bool ok = layout_markdown(writer, block->text, block->length, theme, style_of(theme->user_text, flags));
    for (int i = 0; ok && i < block->image_count; i++) {
        ok = put_str(writer, "[image]", style_of(theme->muted, 0)) && end_line(writer);
    }
    return ok;
}

static bool layout_result(Writer *writer, const Block *block, const Theme *theme)
{
    // Under the call's title, then the output glyph.
    char tool_first[64];
    char tool_rest[64];
    glyph_gutter(theme_text(theme, theme->glyph_tool), tool_first, tool_rest, sizeof tool_first);
    const char *output_glyph = theme_text(theme, theme->glyph_output);
    char first[128];
    char rest[128];
    if (output_glyph[0] == '\0') {
        snprintf(first, sizeof first, "%s", tool_rest);
    } else {
        snprintf(first, sizeof first, "%s%s ", tool_rest, output_glyph);
    }
    int width = text_width(first, strlen(first));
    memset(rest, ' ', (size_t)width);
    rest[width] = '\0';
    set_gutters(writer, first, rest, style_of(theme_color(theme->tool_rule, theme->faint), 0));
    writer->hard_wrap = true;
    Style style = style_of(theme->tool_text, 0);
    const char *text = block->text;
    size_t length = block->length;
    if (block->kind == BLOCK_JOB_OPEN) {
        // Wrap long shell commands on expansion, but don't let a heredoc
        // or a single enormous log line allocate an unbounded screen.
        writer->max_rows = 48;
        if (!put_text(writer, text, length, style)) {
            return false;
        }
        return !writer->row_open || end_line(writer);
    }
    if (length == 0 && block->image_count == 0) {
        text = "(no output)";
        length = strlen(text);
    }
    // Each line keeps to one row.
    size_t start = 0;
    bool ok = true;
    while (ok && start < length) {
        const char *newline = memchr(text + start, '\n', length - start);
        size_t end = length;
        if (newline != nullptr) {
            end = (size_t)(newline - text);
        }
        writer->first_row = writer->rows->count;
        writer->max_rows = 1;
        writer->full = false;
        ok = put_text(writer, text + start, end - start, style) && end_line(writer);
        start = end + 1;
    }
    if (ok && block->image_count > 0) {
        writer->first_row = writer->rows->count;
        writer->full = false;
        ok = put_str(writer, "[image]", style_of(theme->muted, 0)) && end_line(writer);
    }
    return ok;
}

// Lengths shared by two lines, ending at UTF-8 character boundaries.
static void shared_edges(Span a, Span b, size_t *prefix, size_t *suffix)
{
    size_t left = 0;
    size_t right = 0;
    while (left < a.length && left < b.length && a.text[left] == b.text[left]) {
        left++;
    }
    while (left > 0 && left < a.length && (a.text[left] & 0xc0) == 0x80) {
        left--;
    }
    while (left + right < a.length && left + right < b.length &&
           a.text[a.length - 1 - right] == b.text[b.length - 1 - right]) {
        right++;
    }
    while (right > 0 && (a.text[a.length - right] & 0xc0) == 0x80) {
        right--;
    }
    *prefix = left;
    *suffix = right;
}

// The preview contains one header (+N -N), then sign, line number and
// text. Emphasise only the changed middle of a one-line replacement.
static bool layout_edit(Writer *writer, const Block *block, const Theme *theme)
{
    const char *title = block->text;
    const char *end = title + block->length;
    const char *header = memchr(title, '\n', block->length);
    if (header == nullptr) {
        Style style = style_of(theme_color(theme->tool_heading, theme->text), STYLE_BOLD);
        return put_text(writer, title, block->length, style) && end_line(writer);
    }
    header++;
    const char *body = memchr(header, '\n', (size_t)(end - header));
    if (body == nullptr) {
        return false;
    }
    const char *minus = memchr(header, '-', (size_t)(body - header));
    if (minus == nullptr) {
        return false;
    }
    Style muted = style_of(theme->muted, 0);
    Style removed = style_of(theme_color(theme->diff_removed, theme->error), 0);
    Style added = style_of(theme_color(theme->diff_added, theme->success), 0);
    uint32_t background = writer->fill.bg;
    size_t title_size = (size_t)(header - title - 1);
    size_t label = 0;
    while (label < title_size && title[label] != '(' && title[label] != ' ') {
        label++;
    }
    if (!put_text(writer, title, label, style_of(theme_color(theme->tool_heading, theme->text), STYLE_BOLD)) ||
        !put_text(writer, title + label, title_size - label, muted) || !put_str(writer, "  ", muted) ||
        !put_text(writer, header, (size_t)(minus - header), added) ||
        ((body - minus != 2 || minus[1] != '0') && !put_text(writer, minus, (size_t)(body - minus), removed)) ||
        !end_line(writer)) {
        return false;
    }
    bool pair = body - header == 5 && memcmp(header, "+1 -1", 5) == 0;
    size_t prefix = 0;
    size_t suffix = 0;
    writer->hard_wrap = true;
    for (const char *p = body + 1; p < end;) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (eol == nullptr || eol == p) {
            break;
        }
        const char *number = p + 1;
        const char *space = memchr(number, ' ', (size_t)(eol - number));
        writer->first_row = writer->rows->count;
        writer->max_rows = 1;
        writer->full = false;
        writer->fill.bg = background;
        if (space == nullptr) {
            if (!put_str(writer, "  …", muted) || !end_line(writer)) {
                return false;
            }
            p = eol + 1;
            continue;
        }
        Style ink = diff_style(theme, *p, muted);
        writer->fill.bg = theme_color(ink.bg, background);
        char gutter[40];
        snprintf(gutter, sizeof gutter, "%4.*s %c ", (int)(space - number), number, *p);
        const char *text = space + 1;
        size_t n = (size_t)(eol - text);
        if (pair && *p == '-' && eol + 1 < end && eol[1] == '+') {
            const char *next = memchr(eol + 2, '\n', (size_t)(end - eol - 2));
            if (next != nullptr) {
                const char *other = memchr(eol + 2, ' ', (size_t)(next - eol - 2));
                if (other != nullptr) {
                    Span a = {text, n};
                    Span b = {other + 1, (size_t)(next - other - 1)};
                    shared_edges(a, b, &prefix, &suffix);
                }
            }
        }
        size_t left = 0;
        size_t right = 0;
        Style emphasis = ink;
        if (pair && (*p == '-' || *p == '+') && prefix + suffix <= n) {
            left = prefix;
            right = suffix;
            emphasis.flags = STYLE_BOLD;
        }
        if (!put_str(writer, gutter, ink) || !put_text(writer, text, left, ink) ||
            !put_text(writer, text + left, n - left - right, emphasis) ||
            !put_text(writer, eol - right, right, ink) || !end_line(writer)) {
            return false;
        }
        p = eol + 1;
    }
    return true;
}

// A call: its title, and at the right a mark for how it went.
static bool layout_call(Writer *writer, const Block *block, const Theme *theme, const char *first, const char *rest)
{
    // The glyph before the title takes the colour of how the call went;
    // a call still running keeps the tool's colour.
    const char *mark = "";
    uint32_t mark_color = theme_color(theme->tool_success, theme->success);
    uint32_t glyph_color = theme->tool;
    if (block->status == STATUS_OK) {
        mark = theme_text(theme, theme->glyph_ok);
        glyph_color = mark_color;
    } else if (block->status == STATUS_FAILED) {
        mark = theme_text(theme, theme->glyph_fail);
        mark_color = theme_color(theme->tool_error, theme->error);
        glyph_color = mark_color;
    }
    char label[80];
    const char *details = nullptr;
    size_t title_bytes = block->length;
    if (block->kind == BLOCK_JOB || block->kind == BLOCK_JOB_OPEN) {
        const char *end = block->text + block->length;
        const char *line = memchr(block->text, '\n', block->length);
        if (line == nullptr) {
            return false;
        }
        title_bytes = (size_t)(line - block->text);
        line++;
        details = memchr(line, '\n', (size_t)(end - line));
        if (details == nullptr || (size_t)(details - line) >= sizeof label) {
            return false;
        }
        memcpy(label, line, (size_t)(details - line));
        label[details - line] = '\0';
        details++;
        mark = label;
        if (block->status != STATUS_FAILED) {
            mark_color = theme->muted;
        }
        if (block->status == STATUS_RUNNING) {
            glyph_color = theme->spinner;
        }
    }
    set_gutters(writer, first, rest, style_of(glyph_color, STYLE_BOLD));
    int mark_width = text_width(mark, strlen(mark));
    // Room for the mark, with a space before it, kept on every call so
    // titles do not move when it arrives.
    writer->right_pad = 2;
    writer->hard_wrap = true;
    writer->max_rows = 2;
    if (details != nullptr) {
        writer->max_rows = 1;
        if (right_edge(writer) - writer->margin > mark_width + 12) {
            writer->right_pad = mark_width + 2;
        } else {
            mark_width = 0;
        }
    }
    Rows *rows = writer->rows;
    int first_row = rows->count;
    Style heading = style_of(theme_color(theme->tool_heading, theme->tool), 0);
    bool ok = put_text(writer, block->text, title_bytes, heading) && end_line(writer);
    if (ok && mark_width > 0 && rows->count > first_row) {
        int column = rows->width - writer->margin - mark_width;
        if (writer->margin == 0) {
            column--;
        }
        Style style = with_fill(writer, style_of(mark_color, STYLE_BOLD));
        rows_put_text(rows, first_row, column, mark, style);
    }
    if (ok && details != nullptr && details < block->text + block->length) {
        int margin = writer->margin;
        writer_init(writer, rows, theme);
        writer->margin = margin;
        writer->fill.bg = theme_color(theme->tool_background, theme->background);
        Block output = {block->kind, details, (size_t)(block->text + block->length - details), 0, STATUS_NONE};
        ok = layout_result(writer, &output, theme);
    }
    return ok;
}

// A short line set against the right margin (the time a turn took).
static bool layout_right(Writer *writer, const Block *block, const Theme *theme)
{
    Rows *rows = writer->rows;
    Style fill = with_fill(writer, style_of(theme->faint, 0));
    if (!rows_add(rows, writer->fill)) {
        return false;
    }
    char line[512];
    const char *glyph = theme_text(theme, theme->glyph_done);
    if (glyph[0] == '\0') {
        snprintf(line, sizeof line, "%.*s", (int)block->length, block->text);
    } else {
        snprintf(line, sizeof line, "%s %.*s", glyph, (int)block->length, block->text);
    }
    int margin = writer->margin;
    if (margin == 0) {
        margin = 1;
    }
    int column = rows->width - margin - text_width(line, strlen(line));
    if (column < 0) {
        column = 0;
    }
    rows_put_text(rows, rows->count - 1, column, line, fill);
    return true;
}

static bool layout_content(const Block *block, const Theme *theme, Writer writer)
{
    char first[64];
    char rest[64];
    switch (block->kind) {
    case BLOCK_USER:
        return layout_user(&writer, block, theme);
    case BLOCK_ANSWER:
    case BLOCK_REASONING: {
        glyph_gutter(theme_text(theme, theme->glyph_reply), first, rest, sizeof first);
        Style plain = style_of(theme->text, 0);
        if (block->kind == BLOCK_REASONING) {
            // Thinking sits under the answer's indent, without the glyph.
            snprintf(first, sizeof first, "%s", rest);
            plain = style_of(theme->reasoning, STYLE_ITALIC);
        }
        set_gutters(&writer, first, rest, style_of(theme_color(theme->reply_glyph, theme->text), 0));
        return layout_markdown(&writer, block->text, block->length, theme, plain);
    }
    case BLOCK_JOB:
    case BLOCK_JOB_OPEN:
    case BLOCK_CALL: {
        char frame[8] = "";
        if (block->status == STATUS_RUNNING) {
            spinner_frame(theme, monotonic_ms(), frame, sizeof frame);
        } else if (block->status == STATUS_OK && block->kind != BLOCK_CALL) {
            strcpy(frame, "✓");
        }
        glyph_gutter(theme_text(theme, theme->glyph_tool), first, rest, sizeof first);
        if (frame[0] != '\0') {
            glyph_gutter(frame, first, rest, sizeof first);
        }
        return layout_call(&writer, block, theme, first, rest);
    }
    case BLOCK_EDIT:
        return layout_edit(&writer, block, theme);
    case BLOCK_RESULT:
        return layout_result(&writer, block, theme);
    case BLOCK_DONE:
        if (theme->done_align == ALIGN_RIGHT) {
            return layout_right(&writer, block, theme);
        }
        glyph_gutter(theme_text(theme, theme->glyph_done), first, rest, sizeof first);
        set_gutters(&writer, first, rest, style_of(theme->muted, 0));
        return put_text(&writer, block->text, block->length, style_of(theme->faint, 0)) && end_line(&writer);
    case BLOCK_TOOL_SUMMARY:
    case BLOCK_SPINNER:
    case BLOCK_NOTICE: {
        Style notice = style_of(theme->muted, 0);
        if (block->kind == BLOCK_TOOL_SUMMARY) {
            writer.max_rows = 1;
            notice.fg = theme_color(theme->tool_summary, theme->muted);
        }
        glyph_gutter(theme_text(theme, theme->glyph_notice), first, rest, sizeof first);
        set_gutters(&writer, first, rest, notice);
        return put_text(&writer, block->text, block->length, notice) && end_line(&writer);
    }
    case BLOCK_ERROR:
        set_gutters(&writer, "! ", "  ", style_of(theme->error, STYLE_BOLD));
        return put_text(&writer, block->text, block->length, style_of(theme->error, 0)) && end_line(&writer);
    case BLOCK_SUMMARY: {
        const char *heading = block->length ? "▾ Compaction summary" : "▸ Compaction summary";
        glyph_gutter(theme_text(theme, theme->glyph_notice), first, rest, sizeof first);
        set_gutters(&writer, first, rest, style_of(theme->muted, 0));
        if (!put_text(&writer, heading, strlen(heading), style_of(theme->muted, STYLE_BOLD)) || !end_line(&writer)) {
            return false;
        }
        if (!block->length) return true;
        set_gutters(&writer, rest, rest, style_of(theme->muted, 0));
        // An empty line between the heading and the summary.
        return end_line(&writer) && layout_markdown(&writer, block->text, block->length, theme,
                                                          style_of(theme->reasoning, 0));
    }
    }
    return true;
}

static bool padding_rows(Rows *rows, const Writer *writer, int count)
{
    for (int i = 0; i < count; i++) {
        if (!rows_add(rows, writer->fill)) {
            return false;
        }
        Cell *row = rows_at(rows, rows->count - 1);
        for (int x = 0; x < writer->outer_margin && x < rows->width; x++) {
            row[x].style.bg = writer->canvas;
            row[rows->width - 1 - x].style.bg = writer->canvas;
        }
    }
    return true;
}

bool transcript_layout(const Block *block, const Theme *theme, Rows *rows)
{
    // A whitespace-only delta must not reserve a paragraph and its gaps.
    if (block->kind == BLOCK_ANSWER || block->kind == BLOCK_REASONING) {
        size_t i = 0;
        while (i < block->length && strchr(" \t\r\n", block->text[i])) {
            i++;
        }
        if (i == block->length) {
            return true;
        }
    }
    Writer writer;
    writer_init(&writer, rows, theme);
    int padding = 0;
    int vertical = 0;
    bool panel = block->kind == BLOCK_USER && theme->user_panel;
    if (block->kind == BLOCK_USER) {
        padding = theme->user_padding;
        vertical = theme->user_padding_y;
        if (panel) {
            writer.fill.bg = theme_color(theme->user_background, theme->panel);
        }
    } else if (block->kind == BLOCK_ANSWER || block->kind == BLOCK_REASONING) {
        padding = theme->answer_padding;
        vertical = theme->answer_padding_y;
    } else if (tool_block(block->kind)) {
        padding = theme->tool_padding;
        vertical = theme->tool_padding_y;
        writer.fill.bg = theme_color(theme->tool_background, theme->background);
    }
    if (rows->width >= 2 * (writer.margin + padding) + 8) {
        writer.margin += padding;
    }
    int start = rows->count;
    if (!padding_rows(rows, &writer, vertical)) {
        return false;
    }
    writer.first_row = rows->count;
    writer.block_first_row = rows->count;
    if (!layout_content(block, theme, writer) || !padding_rows(rows, &writer, vertical)) {
        return false;
    }
    if (panel && theme->panel_edges) {
        return add_panel_edge(rows, theme, start, 0x2584) && add_panel_edge(rows, theme, rows->count, 0x2580);
    }
    return true;
}

int rows_put_text(Rows *rows, int row_index, int column, const char *text, Style style)
{
    Cell *row = rows_at(rows, row_index);
    size_t length = strlen(text);
    size_t position = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        position += utf8_decode(text + position, length - position, &codepoint);
        int width = codepoint_width(codepoint);
        if (width == 0) {
            continue;
        }
        if (column < 0) {
            column += width;
            continue;
        }
        if (column > rows->width - 1 - width) {
            break;
        }
        set_cell(&row[column], codepoint, style, width);
        if (width == 2) {
            set_cell(&row[column + 1], 0, style, 0);
        }
        column += width;
    }
    return column;
}

// The column of the character nearest the centre, or -1 in a blank row: the
// glint follows it down the picture's stem, slants included.
static int stem_column(const char *text, int centre)
{
    size_t length = strlen(text);
    size_t position = 0;
    int column = 0;
    int nearest = -1;
    while (position < length) {
        uint32_t codepoint = 0;
        position += utf8_decode(text + position, length - position, &codepoint);
        // Columns only grow, so one past the centre must beat the last before it.
        if (codepoint != ' ' && (nearest < 0 || column - centre < centre - nearest)) {
            nearest = column;
        }
        column += codepoint_width(codepoint);
    }
    return nearest;
}

bool transcript_welcome(const Theme *theme, const char *const *picture, int picture_rows, const char *title,
                        const char *const *lines, int line_count, WelcomeFrame frame, Rows *rows)
{
    int centring = frame.centring;
    const ExtensionWidget *widget = theme->welcome_widget;
    if (frame.interval_ms != nullptr) {
        *frame.interval_ms = 0;
    }
    if (widget != nullptr) {
        picture_rows = 0;
    }
    int picture_width = 0;
    for (int i = 0; i < picture_rows; i++) {
        int width = text_width(picture[i], strlen(picture[i]));
        if (width > picture_width) {
            picture_width = width;
        }
    }
    // Measured with the resting picture too, so a gesture of another width
    // does not move the words.
    for (int i = 0; i < theme->art_rows && picture_rows > 0; i++) {
        const char *row = theme_text(theme, theme->art[i]);
        int width = text_width(row, strlen(row));
        if (width > picture_width) {
            picture_width = width;
        }
    }
    int widest_text = text_width(title, strlen(title));
    for (int i = 0; i < line_count; i++) {
        int width = text_width(lines[i], strlen(lines[i]));
        if (width > widest_text) {
            widest_text = width;
        }
    }
    bool has_title = title[0] != '\0';
    int text_rows = line_count;
    if (has_title) {
        text_rows++;
    }
    int left = theme->margin;
    // The words go beside the picture if they fit, else below it.
    int gap = 3;
    // A captionless picture is centred on its own, without a trailing gutter.
    if (widest_text == 0) {
        gap = 0;
    }
    if (widget != nullptr) {
        for (size_t i = 0; i < widget->size_count; i++) {
            int w = widget->sizes[i].columns;
            int h = widget->sizes[i].rows;
            if (w < 1 || w >= rows->width - left || h < 1 || h > frame.available_rows) {
                continue;
            }
            if (left + w + gap + widest_text >= rows->width && h + text_rows > frame.available_rows) {
                continue;
            }
            picture_rows = h;
            picture_width = w;
            break;
        }
    }
    bool beside = picture_rows > 0 && left + picture_width + gap + widest_text < rows->width;
    if (centring > 0) {
        int block_width = picture_width;
        if (beside) {
            block_width = picture_width + gap + widest_text;
        } else if (widest_text > block_width) {
            block_width = widest_text;
        }
        int centre_left = (rows->width - block_width) / 2;
        if (centre_left > left) {
            left += (centre_left - left) * centring / 1000;
        }
    }
    int text_column = left;
    int text_row = 0;
    if (beside) {
        text_column = left + picture_width + gap;
        // Centre the words against a taller picture.
        if (picture_rows > text_rows) {
            text_row = (picture_rows - text_rows) / 2;
        }
    } else {
        text_row = picture_rows;
    }
    int height = picture_rows;
    if (text_row + text_rows > height) {
        height = text_row + text_rows;
    }
    Style fill = style_of(color_default, 0);
    fill.bg = theme->background;
    int first = rows->count;
    for (int i = 0; i < height; i++) {
        if (!rows_add(rows, fill)) {
            return false;
        }
    }
    Style art = fill;
    art.fg = theme->art_color;
    Style heading = fill;
    heading.fg = theme_color(theme->welcome_title_color, theme->accent);
    heading.flags = STYLE_BOLD;
    Style muted = fill;
    muted.fg = theme_color(theme->welcome_text, theme->muted);
    if (widget != nullptr && picture_rows > 0) {
        WidgetFrame canvas = {
            .cells = rows_at(rows, first) + left,
            .stride = rows->width,
            .columns = picture_width,
            .rows = picture_rows,
            .theme = theme,
            .now_ms = frame.now_ms,
            .elapsed_ms = frame.elapsed_ms,
            .collapse = frame.collapse,
        };
        widget->draw(&canvas);
        if (frame.interval_ms != nullptr && (!widget->duration_ms || frame.elapsed_ms < widget->duration_ms)) {
            *frame.interval_ms = widget->interval_ms;
        }
    } else {
        for (int i = 0; i < picture_rows; i++) {
            rows_put_text(rows, first + i, left, picture[i], art);
        }
        if (frame.glint_row > 0 && frame.glint_row <= picture_rows) {
            int row = frame.glint_row - 1;
            int column = stem_column(picture[row], picture_width / 2);
            if (column >= 0 && left + column < rows->width) {
                rows_at(rows, first + row)[left + column].style.fg = theme->glint;
            }
        }
    }
    if (frame.collapse >= 250) {
        return true;
    }
    for (int i = 0; i < text_rows; i++) {
        int row = first + text_row + i;
        const char *text = nullptr;
        Style style = muted;
        if (has_title && i == 0) {
            text = title;
            style = heading;
        } else {
            int line_index = i;
            if (has_title) {
                line_index--;
            }
            text = lines[line_index];
        }
        int column = text_column;
        // Words alone, without a picture, are each centred on their own.
        if (picture_rows == 0 && centring > 0) {
            int centre_column = (rows->width - text_width(text, strlen(text))) / 2;
            if (centre_column > theme->margin) {
                column = theme->margin + (centre_column - theme->margin) * centring / 1000;
            }
        }
        rows_put_text(rows, row, column, text, style);
    }
    return true;
}
