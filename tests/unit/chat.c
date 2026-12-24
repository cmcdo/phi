#include "test.h"
#include "runner.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

void test_chat(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work", "model-a", "low", "Say \"hi\".\nThen stop.", "[{\"type\":\"function\"}]", false));
    char id[32];
    char path[4096];
    snprintf(id, sizeof id, "%s", chat.id);
    snprintf(path, sizeof path, "%s", chat.path);
    const char *items[] = {"{\"a\":1}", "{\"b\":\"two\"}", "{\"c\":\n[3]}"};
    for (int i = 0; i < 3; i++) {
        CHECK(chat_append_item(&chat, items[i], strlen(items[i])));
    }
    chat_close(&chat);

    // A crash mid-write leaves half a line at the end.
    int fd = open(path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    CHECK(write(fd, "{\"item\":{\"half", 14) == 14);
    close(fd);

    // Opening only reads: the half line may be a writer at work.
    struct stat before;
    CHECK(stat(path, &before) == 0);
    CHECK(chat_open(&chat, id));
    CHECK(chat.count == 3);
    struct stat after;
    CHECK(stat(path, &after) == 0 && after.st_size == before.st_size);
    // The next writer drops it.
    fprintf(stderr, "(an expected message about an unfinished line follows)\n");
    CHECK(chat_drop_torn_tail(&chat));
    CHECK(stat(path, &after) == 0 && after.st_size == before.st_size - 14);
    size_t length = 0;
    const char *item = chat_item(&chat, 2, &length);
    CHECK(length == 10 && memcmp(item, "{\"c\": [3]}", 10) == 0);
    item = chat_item(&chat, 0, &length);
    CHECK(length == 7 && memcmp(item, "{\"a\":1}", 7) == 0);
    CHECK(text_is(&chat.instructions_json, "\"Say \\\"hi\\\".\\nThen stop.\""));
    CHECK(text_is(&chat.tools_json, "[{\"type\":\"function\"}]"));
    CHECK(text_is(&chat.cwd, "/work"));
    CHECK(chat_set_settings(&chat, "model-b", "high"));
    const char fourth[] = "{\"d\":4}";
    CHECK(chat_append_item(&chat, fourth, strlen(fourth)));
    chat_close(&chat);

    CHECK(chat_open(&chat, id));
    CHECK(chat.count == 4);
    CHECK(text_is(&chat.model, "model-b"));
    CHECK(text_is(&chat.effort, "high"));
    chat_close(&chat);

    fprintf(stderr, "(expected messages about bad chat ids follow)\n");
    CHECK(!chat_open(&chat, "../escape"));
    CHECK(!chat_open(&chat, "no-such-chat"));
}

// The summary of chat id, as the board would read it.
static bool find_summary(const char *id, ChatSummary *out)
{
    ChatSummary *list = calloc(64, sizeof *list);
    CHECK(list != nullptr);
    size_t count = 0;
    bool found = false;
    if (list != nullptr && chat_list(list, 64, &count)) {
        for (size_t i = 0; i < count; i++) {
            if (strcmp(list[i].id, id) == 0) {
                *out = list[i];
                found = true;
            }
        }
    }
    free(list);
    return found;
}

// Moves a chat's creation back an hour, as if it were made long ago.
static void age_chat(const Chat *chat)
{
    FILE *file = fopen(chat->path, "r+");
    CHECK(file != nullptr);
    if (file == nullptr) {
        return;
    }
    char header[4096];
    CHECK(fgets(header, sizeof header, file) != nullptr);
    char now[64];
    char then[64];
    snprintf(now, sizeof now, "\"created\":%lld,", chat->created_s);
    snprintf(then, sizeof then, "\"created\":%lld,", chat->created_s - 3600);
    // The same number of digits, so the header keeps its length.
    CHECK(strlen(now) == strlen(then));
    char *at = strstr(header, now);
    CHECK(at != nullptr);
    if (at != nullptr) {
        CHECK(fseek(file, at - header, SEEK_SET) == 0);
        CHECK(fwrite(then, 1, strlen(then), file) == strlen(then));
    }
    fclose(file);
}

void test_chat_states(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work", "m", "low", "i", "[]", false));
    ChatSummary summary;
    ChatState state = CHAT_WORKING;
    // Never run: idle, seen or not.
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_IDLE);
    CHECK(strcmp(chat_state_name(state), "") == 0);
    CHECK(chat_record_run(chat.id, "t1", 1, 2, RUN_DONE, "", 0));
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_NEW);
    CHECK(chat_mark_seen(chat.id, summary.file_bytes));
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_IDLE);
    // Right after the mark, in the same clock tick: still noticed.
    CHECK(chat_record_run(chat.id, "t2", 3, 4, RUN_FAILED, "no", 2));
    CHECK(find_summary(chat.id, &summary) && chat_state(&summary, &state) && state == CHAT_FAILED);
    CHECK(strcmp(chat_state_name(state), "failed") == 0);
    CHECK(chat_refresh(&chat) && chat.run_count == 2);
    CHECK(chat_find_run(&chat, "t1") == &chat.runs[0]);
    CHECK(chat_find_run(&chat, "t2") == &chat.runs[1]);
    CHECK(!chat_find_run(&chat, "missing"));
    // Nothing runs it, and nothing is queued.
    RunnerState runner;
    CHECK(runner_state(chat.id, &runner) && !runner.working);
    CHECK(!runner_has_queued(chat.id));
    chat_close(&chat);

    // The sweep deletes only temporary chats that are old and unclaimed.
    Chat left;
    Chat held;
    Chat young;
    CHECK(chat_create(&left, "/work", "m", "low", "i", "[]", true));
    CHECK(chat_create(&held, "/work", "m", "low", "i", "[]", true));
    CHECK(chat_create(&young, "/work", "m", "low", "i", "[]", true));
    age_chat(&left);
    age_chat(&held);
    age_chat(&chat);
    int claim = chat_claim_temporary(held.id);
    CHECK(claim >= 0);
    // A second claim fails while the first holds.
    fprintf(stderr, "(an expected message about a claimed chat may follow)\n");
    int second = chat_claim_temporary(held.id);
    CHECK(second < 0);
    if (second >= 0) {
        close(second);
    }
    chat_sweep_temporary();
    CHECK(access(left.path, F_OK) != 0);
    CHECK(access(held.path, F_OK) == 0);
    CHECK(access(young.path, F_OK) == 0);
    CHECK(access(chat.path, F_OK) == 0);
    close(claim);
    CHECK(chat_delete(held.id) && chat_delete(young.id));
    chat_close(&left);
    chat_close(&held);
    chat_close(&young);
}

void test_runs_and_list(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work/place", "m", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                    "\"text\":\"\\n  fix the tests\\nplease\"}]}");
    CHECK(chat_record_run(chat.id, "t1", 1000, 13000, RUN_DONE, "", 0));
    const char errors[] = "the server answered 500\nretry later";
    CHECK(chat_record_run(chat.id, "t2", 14000, 15000, RUN_FAILED, errors, strlen(errors)));
    CHECK(chat_refresh(&chat));
    CHECK(chat.run_count == 2);
    CHECK(chat.runs[0].after_items == 1 && chat.runs[0].outcome == RUN_DONE && strcmp(chat.runs[0].work, "t1") == 0);
    CHECK(chat.runs[0].ended_ms - chat.runs[0].started_ms == 12000);
    const RunRecord *failed = &chat.runs[1];
    CHECK(failed->outcome == RUN_FAILED && failed->errors_length == strlen(errors));
    CHECK(memcmp(chat.run_errors.data + failed->errors_offset, errors, strlen(errors)) == 0);
    // Long errors keep their end.
    char *long_errors = malloc(2 * max_run_errors_bytes);
    CHECK(long_errors != nullptr);
    memset(long_errors, 'x', 2 * max_run_errors_bytes);
    long_errors[2 * max_run_errors_bytes - 1] = 'z';
    CHECK(chat_record_run(chat.id, "t3", 1, 2, RUN_CRASHED, long_errors, 2 * max_run_errors_bytes));
    free(long_errors);
    CHECK(chat_refresh(&chat) && chat.run_count == 3 && chat.runs[2].errors_length == max_run_errors_bytes);
    CHECK(chat.run_errors.data[chat.runs[2].errors_offset + max_run_errors_bytes - 1] == 'z');

    // A temporary chat says so.
    Chat temporary;
    CHECK(chat_create(&temporary, "/tmp", "m", "low", "i", "[]", true));
    CHECK(temporary.temporary);
    char temporary_id[32];
    snprintf(temporary_id, sizeof temporary_id, "%s", temporary.id);
    chat_close(&temporary);
    CHECK(chat_open(&temporary, temporary_id) && temporary.temporary);
    chat_close(&temporary);

    // The list: the first line of the first message, where, and the last
    // run's outcome, newest first; temporary chats marked.
    ChatSummary *list = calloc(64, sizeof *list);
    CHECK(list != nullptr);
    size_t count = 0;
    CHECK(chat_list(list, 64, &count));
    const ChatSummary *found = nullptr;
    const ChatSummary *found_temporary = nullptr;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(list[i].id, chat.id) == 0) {
            found = &list[i];
        }
        if (strcmp(list[i].id, temporary_id) == 0) {
            found_temporary = &list[i];
        }
    }
    CHECK(found != nullptr && found_temporary != nullptr);
    if (found != nullptr) {
        CHECK(strcmp(found->title, "fix the tests") == 0 && strcmp(found->cwd, "/work/place") == 0);
        CHECK(found->has_run && found->last_outcome == RUN_CRASHED && !found->temporary);
    }
    if (found_temporary != nullptr) {
        CHECK(found_temporary->temporary && !found_temporary->has_run && found_temporary->title[0] == '\0');
    }
    for (size_t i = 1; i < count; i++) {
        CHECK(list[i - 1].modified_ns >= list[i].modified_ns);
    }
    // A star beats the board cutoff without changing the chat's age or size.
    ChatSummary prior = {0};
    CHECK(find_summary(chat.id, &prior));
    CHECK(chat_set_title(chat.id, "Plan φ"));
    CHECK(!chat_set_title(chat.id, "bad\nname"));
    CHECK(chat_set_starred(chat.id, true));
    CHECK(chat_board_list(list, 1, &count) && count == 1);
    CHECK(list[0].starred && strcmp(list[0].id, chat.id) == 0);
    CHECK(list[0].modified_ns == prior.modified_ns && list[0].file_bytes == prior.file_bytes);
    CHECK(strcmp(list[0].title, "Plan φ") == 0);
    CHECK(chat_set_title(chat.id, ""));
    CHECK(find_summary(chat.id, list) && strcmp(list[0].title, prior.title) == 0);
    CHECK(chat_set_starred(chat.id, false));
    CHECK(chat_board_list(list, 64, &count));
    for (size_t i = 0; i < count; i++) {
        CHECK(!list[i].starred && !list[i].temporary);
    }
    free(list);

    // Deleting removes the chat and what is beside it.
    char seen[4200];
    CHECK(chat_side_path(temporary_id, ".seen", seen, sizeof seen));
    FILE *file = fopen(seen, "w");
    CHECK(file != nullptr);
    fclose(file);
    CHECK(chat_delete(temporary_id));
    CHECK(access(seen, F_OK) != 0);
    fprintf(stderr, "(an expected message about opening a deleted chat follows)\n");
    CHECK(!chat_open(&temporary, temporary_id));
    char bad[64];
    fprintf(stderr, "(an expected message about a bad chat id follows)\n");
    CHECK(!chat_side_path("../x", ".lock", bad, sizeof bad));
    chat_close(&chat);
    char star[4200];
    CHECK(chat_side_path(prior.id, ".star", star, sizeof star));
    CHECK(chat_set_starred(prior.id, true));
    char title_path[4200];
    CHECK(chat_side_path(prior.id, ".title", title_path, sizeof title_path));
    CHECK(chat_set_title(prior.id, "test"));
    CHECK(chat_delete(prior.id) && access(star, F_OK) != 0);
    CHECK(access(title_path, F_OK) != 0);
}

void test_history_index(void)
{
    Chat chat;
    CHECK(chat_create(&chat, "/work", "m", "low", "i", "[]", false));
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    char path[4200];
    CHECK(chat_side_path(id, ".index", path, sizeof path));
    Buf large;
    buf_init(&large, 200000);
    CHECK(buf_appendf(&large, "{\"long\":\"%0150000d\"}", 7));
    CHECK(chat_append_item(&chat, large.data, large.length));
    CHECK(chat_set_settings(&chat, "other", "high"));
    CHECK(chat_record_run(id, "before", 10, 11, RUN_FAILED, "oops", 4));
    CHECK(chat_refresh(&chat));
    CHECK(chat_append_summary(&chat, "{}", 2));
    add_item(&chat, "{\"live\":1}");
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    chat_close(&chat);
    struct stat first;
    CHECK(stat(path, &first) == 0 && first.st_size > 0 && first.st_size < 512);
    CHECK(chat_open(&chat, id));
    CHECK(chat.count == 3 && chat.context_start == 1 && chat.history_count == 1);
    CHECK(chat.history[0].data == nullptr && text_is(&chat.items, "{}{\"live\":1}"));
    CHECK(text_is(&chat.model, "other") && text_is(&chat.effort, "high"));
    CHECK(chat.run_count == 1 && chat.runs[0].after_items == 1 && text_is(&chat.run_errors, "oops"));
    size_t n;
    const char *raw = chat_item(&chat, 0, &n);
    CHECK(raw != nullptr && n == large.length && memcmp(raw, large.data, n) == 0);
    add_item(&chat, "{\"live\":2}");
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    struct stat grown;
    CHECK(chat.count == 4 && stat(path, &grown) == 0 && grown.st_ino == first.st_ino);
    CHECK(chat_append_summary(&chat, "{}", 2));
    CHECK(chat_set_context_tokens(&chat, 42));
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    CHECK(chat.context_start == 4 && chat.history_count == 2 && chat.context_tokens == 42);
    CHECK(stat(path, &grown) == 0 && grown.st_size > first.st_size);
    chat_close(&chat);
    // A flipped checksum, a short index and a missing index all rebuild.
    int fd = open(path, O_RDWR);
    unsigned char byte;
    CHECK(fd >= 0 && pread(fd, &byte, 1, grown.st_size - 1) == 1);
    byte ^= 1;
    CHECK(pwrite(fd, &byte, 1, grown.st_size - 1) == 1);
    close(fd);
    for (int i = 0; i < 3; i++) {
        if (i == 1) {
            CHECK(truncate(path, 3) == 0);
        } else if (i == 2) {
            CHECK(unlink(path) == 0);
        }
        CHECK(chat_open(&chat, id));
        CHECK(chat.count == 5 && chat.context_start == 4 && chat.context_tokens == 42);
        CHECK(stat(path, &first) == 0 && first.st_size == grown.st_size);
        if (i == 0) {
            CHECK(first.st_ino != grown.st_ino);
        }
        chat_close(&chat);
    }
    CHECK(chat_delete(id) && access(path, F_OK) != 0);
    buf_free(&large);
}

void test_chat_refresh(void)
{
    Chat writer;
    CHECK(chat_create(&writer, "/work", "m", "low", "i", "[]", false));
    Chat reader;
    CHECK(chat_open(&reader, writer.id));
    CHECK(reader.count == 0);
    const char first[] = "{\"n\":1}";
    CHECK(chat_append_item(&writer, first, strlen(first)));
    CHECK(chat_set_settings(&writer, "m2", "high"));
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 1 && strcmp(reader.model.data, "m2") == 0 && strcmp(reader.effort.data, "high") == 0);
    // Half a line is left until it is finished.
    int fd = open(writer.path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    const char half[] = "{\"item\":{\"n\":";
    CHECK(write(fd, half, strlen(half)) == (ssize_t)strlen(half));
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 1);
    const char rest[] = "2}}\n";
    CHECK(write(fd, rest, strlen(rest)) == (ssize_t)strlen(rest));
    close(fd);
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 2);
    size_t length = 0;
    const char *item = chat_item(&reader, 1, &length);
    CHECK(length == strlen("{\"n\":2}") && memcmp(item, "{\"n\":2}", length) == 0);

    // Usage and compaction lines: the context restarts at the summary, and
    // its size is unknown until the next response.
    CHECK(reader.context_start == 0 && reader.context_tokens == 0);
    CHECK(chat_set_context_tokens(&writer, 250000));
    CHECK(chat_refresh(&reader));
    CHECK(reader.context_tokens == 250000 && writer.context_tokens == 250000);
    const char summary[] = "{\"type\":\"message\",\"role\":\"user\",\"content\":\"s\"}";
    CHECK(chat_append_summary(&writer, summary, strlen(summary)));
    add_item(&writer, "{\"n\":4}");
    // The writer never saw the line written straight to the file above.
    CHECK(writer.context_start == 1 && writer.context_tokens == 0 && writer.spans[1].summary);
    CHECK(chat_refresh(&reader));
    CHECK(reader.count == 4 && reader.context_start == 2 && reader.context_tokens == 0);
    CHECK(reader.spans[2].summary && !reader.spans[3].summary && !reader.spans[1].summary);
    // Opened afresh, the chat says the same.
    Chat again;
    CHECK(chat_open(&again, writer.id));
    CHECK(again.count == 4 && again.context_start == 2 && again.spans[2].summary);
    CHECK(again.history_count == 1 && again.history[0].data == nullptr);
    CHECK(again.items.length == strlen(summary) + strlen(first));
    for (int i = 0; i < 4; i++) {
        CHECK(chat_append_summary(&again, summary, strlen(summary)));
    }
    CHECK(again.history_count == 5 && again.items.length == strlen(summary));
    for (size_t i = again.count; i > 0; i--) {
        item = chat_item(&again, i - 1, &length);
        CHECK(item != nullptr && length > 0);
        unsigned focus = again.spans[i - 1].chunk;
        for (unsigned j = focus + 2; j < again.history_count; j++) {
            CHECK(again.history[j].data == nullptr);
        }
    }
    CHECK(length == strlen(first) && memcmp(item, first, length) == 0);
    CHECK(again.history[0].data != nullptr && again.history[1].data != nullptr);
    chat_trim_history(&again, again.history_count);
    CHECK(again.history[0].data == nullptr);
    item = chat_item(&again, 0, &length);
    CHECK(length == strlen(first) && memcmp(item, first, length) == 0);
    chat_close(&again);
    // A damaged usage line is refused, naming the file.
    fd = open(writer.path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    const char bad[] = "{\"usage\":{\"context_tokens\":\"lots\"}}\n";
    CHECK(write(fd, bad, strlen(bad)) == (ssize_t)strlen(bad));
    close(fd);
    fprintf(stderr, "(an expected message about a damaged usage line follows)\n");
    CHECK(!chat_refresh(&reader));
    chat_close(&reader);
    chat_close(&writer);
}
