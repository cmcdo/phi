#include "test.h"
#include "agent.h"
#include "events.h"
#include "runner.h"

#include <errno.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

void test_branch_and_steer(void)
{
    Chat parent;
    CHECK(chat_create(&parent, test_directory, "m", "low", "frozen\n", "[ {\"name\":\"old\"} ]", false));
    add_item(&parent, "{\"role\":\"user\",\"content\":\"one\"}");
    const char summary[] = "{\"role\":\"user\",\"content\":\"summary\"}";
    CHECK(chat_append_summary(&parent, summary, strlen(summary)));
    add_item(&parent, "{\"role\":\"user\",\"content\":\"two\"}");
    add_item(&parent, "{\"role\":\"assistant\",\"content\":\"answer\"}");
    char id[32];
    CHECK(chat_branch(&parent, 1, id));
    Chat branch;
    CHECK(chat_open(&branch, id));
    CHECK(branch.count == 2 && branch.context_start == 1);
    CHECK(text_is(&branch.instructions_json, parent.instructions_json.data));
    CHECK(text_is(&branch.tools_json, parent.tools_json.data));
    add_item(&branch, "{\"role\":\"user\",\"content\":\"different\"}");
    CHECK(chat_refresh(&parent) && parent.count == 4);
    chat_close(&branch);
    size_t saved_bytes = parent.file_bytes;
    size_t saved_limit = parent.items.limit_bytes;
    parent.items.limit_bytes = parent.items.length;
    CHECK(!chat_append_item(&parent, "{}", 2));
    struct stat info;
    CHECK(stat(parent.path, &info) == 0 && (size_t)info.st_size == saved_bytes);

    char path[4200];
    CHECK(chat_side_path(parent.id, ".queue", path, sizeof path));
    const char queue[] = "{\"text\":\"later\"}\n{\"kind\":\"steer\",\"text\":\"first\"}\n"
                         "{\"text\":\"last\"}\n{\"text\":\"second\\nline\",\"kind\":\"steer\"}\npartial";
    CHECK(write_test_file(path, (const unsigned char *)queue, strlen(queue)));
    Buf steering;
    buf_init(&steering, 4096);
    CHECK(!runner_commit_steering(&parent, nullptr, &steering));
    CHECK(!steering.length && parent.file_bytes == saved_bytes);
    CHECK(read_file(path, &steering, 4096));
    CHECK(steering.length == strlen(queue) - strlen("partial") && !memcmp(steering.data, queue, steering.length));
    parent.items.limit_bytes = saved_limit;
    CHECK(runner_commit_steering(&parent, nullptr, &steering) && parent.count == 5);
    CHECK(text_is(&steering, "first\n\nsecond\nline"));
    CHECK(runner_commit_steering(&parent, nullptr, &steering) && steering.length == 0);
    CHECK(read_file(path, &steering, 4096));
    CHECK(text_is(&steering, "{\"text\":\"later\"}\n{\"text\":\"last\"}\n"));
    // Preview is read-only. Up recalls just the displayed token, never a
    // /queue item, an earlier steer, or a message the worker already took.
    const char pending[] = "{\"kind\":\"steer\",\"token\":\"a\",\"text\":\"first\"}\n"
                           "{\"kind\":\"prompt\",\"token\":\"b\",\"text\":\"later\"}\n"
                           "{\"kind\":\"steer\",\"token\":\"c\",\"text\":\"second\\nline\"}\n";
    CHECK(write_test_file(path, (const unsigned char *)pending, strlen(pending)));
    Buf latest, draft;
    buf_init(&latest, 32);
    buf_init(&draft, 4);
    CHECK(runner_pending_steering(parent.id, &steering, &latest));
    CHECK(text_is(&steering, "first\n\nsecond\nline") && text_is(&latest, "c"));
    CHECK(!runner_recall_steering(parent.id, latest.data, &draft));
    buf_free(&draft);
    buf_init(&draft, 4096);
    CHECK(!runner_recall_steering(parent.id, "b", &draft));
    buf_clear(&steering);
    CHECK(read_file(path, &steering, 4096) && text_is(&steering, pending));
    CHECK(runner_recall_steering(parent.id, latest.data, &draft) && text_is(&draft, "second\nline"));
    CHECK(!runner_recall_steering(parent.id, latest.data, &draft) && !draft.length);
    CHECK(runner_pending_steering(parent.id, &steering, &latest));
    CHECK(text_is(&steering, "first") && text_is(&latest, "a"));
    CHECK(runner_commit_steering(&parent, nullptr, &steering) && text_is(&steering, "first"));
    CHECK(!runner_recall_steering(parent.id, latest.data, &draft) && !draft.length);
    CHECK(runner_pending_steering(parent.id, &steering, &latest) && !latest.length && !steering.length);
    CHECK(read_file(path, &steering, 4096));
    CHECK(text_is(&steering, "{\"kind\":\"prompt\",\"token\":\"b\",\"text\":\"later\"}\n"));

    // A standalone turn commits only the claimed steer.
    CHECK(write_file_atomic(path, pending, strlen(pending), 0600));
    CHECK(runner_commit_steering(&parent, "a", &steering) && text_is(&steering, "first"));
    CHECK(!runner_commit_steering(&parent, "a", &steering) && parent.count == 7);
    CHECK(runner_pending_steering(parent.id, &steering, &latest) && text_is(&latest, "c"));

    // Recreate both crash windows after the chat append: before the queue
    // rename, then after the rename but before removing the receipt.
    const char rest[] = "{\"kind\":\"prompt\",\"token\":\"b\",\"text\":\"later\"}\n";
    char journal[4200];
    CHECK(chat_side_path(parent.id, ".steering", journal, sizeof journal));
    const char tag[] = "steer-0123456789abcdef";
    Buf receipt;
    buf_init(&receipt, 4096);
    CHECK(buf_appendf(&receipt, "%zu %s\n%s", parent.count, tag, rest));
    CHECK(write_file_atomic(path, pending, strlen(pending), 0600));
    CHECK(chat_append_user(&parent, "first\n\nsecond\nline", nullptr, tag));
    for (int i = 0; i < 2; i++) {
        CHECK(write_file_atomic(journal, receipt.data, receipt.length, 0600));
        CHECK(!runner_recall_steering(parent.id, "a", &draft));
        CHECK(access(journal, F_OK) != 0 && errno == ENOENT);
        CHECK(runner_commit_steering(&parent, nullptr, &steering) && !steering.length && parent.count == 8);
        CHECK(read_file(path, &steering, 4096) && text_is(&steering, rest));
    }
    buf_free(&receipt);
    buf_free(&latest);
    buf_free(&draft);
    buf_free(&steering);
    // A progress message is not the numbered reply the user is referring to.
    Buf notes;
    buf_init(&notes, 32768);
    CHECK(chat_append_summary(&parent, summary, strlen(summary)));
    CHECK(agent_append_reply_context(&parent, &notes) && !notes.length);
    add_item(&parent, "{\"role\":\"assistant\",\"phase\":\"final_answer\",\"content\":["
                      "{\"type\":\"output_text\",\"text\":\"1. Review\\n\"},{\"type\":\"output_text\",\"text\":\"2. Merge\"}]}");
    add_item(&parent, "{\"role\":\"user\",\"content\":\"Do 1\"}");
    add_item(&parent, "{\"role\":\"assistant\",\"phase\":\"commentary\",\"content\":\"Earlier update\"}");
    add_item(&parent, "{\"role\":\"assistant\",\"phase\":\"commentary\",\"content\":\"Checking now\"}");
    add_item(&parent, "{\"type\":\"reasoning\",\"summary\":[]}");
    CHECK(agent_append_reply_context(&parent, &notes));
    CHECK(text_is(&notes, "\n\nYour last reply (before the latest user message):\n1. Review\n2. Merge"
                          "\n\nYour last progress update (after the latest user message):\nChecking now"));
    buf_clear(&notes);
    add_item(&parent, "{\"role\":\"assistant\",\"content\":\"Reviewed\"}");
    CHECK(agent_append_reply_context(&parent, &notes));
    CHECK(text_is(&notes, "\n\nYour last reply (after the latest user message):\nReviewed"));
    buf_free(&notes);
    chat_close(&parent);
}

static bool wait_runner(const char *id, bool active, RunnerState *state)
{
    long long deadline = monotonic_ms() + 5000;
    do {
        if (!runner_state(id, state)) {
            return false;
        }
        if (state->working == active && (!active || state->started_ms > 0)) {
            return true;
        }
        usleep(10000);
    } while (monotonic_ms() < deadline);
    return false;
}

// A FIFO holds the worker at image open. No account or network is used.
void test_runner_lifetime(void)
{
    Chat chat;
    CHECK(chat_create(&chat, test_directory, "m", "", "i", "[]", false));
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    chat_close(&chat);
    CHECK(chat_open(&chat, id) && text_is(&chat.effort, ""));
    char fifo[512];
    snprintf(fifo, sizeof fifo, "%s/hold", test_directory);
    CHECK(mkfifo(fifo, 0600) == 0);
    const char *images[] = {fifo};
    Work work = {WORK_PROMPT, "blocked", "m", "low", images, 1};
    char token[32];
    RunnerState state;
    bool offered = false;
    // Retraction can win either before the claim or while the worker
    // is preparing attachments. Neither leaves a stopped run or settings.
    size_t before = chat.file_bytes;
    CHECK(runner_submit(id, &work, token, sizeof token, &offered) && offered);
    CHECK(runner_retract(id, token));
    CHECK(wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.file_bytes == before && chat.run_count == 0);
    CHECK(runner_submit(id, &work, token, sizeof token, &offered) && offered);
    CHECK(wait_runner(id, true, &state));
    CHECK(!runner_retract(id, "other-token"));
    CHECK(runner_retract(id, token));
    CHECK(!runner_retract(id, token));
    CHECK(wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.file_bytes == before && chat.run_count == 0);
    CHECK(runner_send_prompt(id, &work, false, token, sizeof token));
    CHECK(!runner_retract(id, token));
    CHECK(wait_runner(id, true, &state));
    CHECK(strcmp(state.token, token) == 0);
    Work correction = {WORK_PROMPT, "change course", "m", "low", nullptr, 0};
    char sent[32];
    CHECK(!runner_send_prompt(id, &work, false, sent, sizeof sent));
    CHECK(!runner_send_prompt(id, &correction, true, sent, sizeof sent));
    CHECK(runner_send_prompt(id, &correction, false, sent, sizeof sent));
    Buf pending, latest;
    buf_init(&pending, 4096);
    buf_init(&latest, 4096);
    CHECK(runner_pending_steering(id, &pending, &latest));
    CHECK(text_is(&pending, "change course") && text_is(&latest, sent));
    CHECK(runner_recall_steering(id, sent, &pending));
    CHECK(!runner_has_queued(id));
    buf_free(&pending);
    buf_free(&latest);
    CHECK(!runner_stop(id, "other-token"));
    CHECK(runner_state(id, &state) && state.working);
    CHECK(runner_stop(id, token));
    CHECK(wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.run_count == 1 && chat.runs[0].outcome == RUN_STOPPED);

    CHECK(runner_send(id, &work, token, sizeof token));
    CHECK(wait_runner(id, true, &state));
    Work later = {WORK_COMPACT, "", "m", "low", nullptr, 0};
    char queued[32];
    CHECK(runner_send(id, &later, queued, sizeof queued));
    CHECK(state.pid > 1 && kill(state.pid, SIGKILL) == 0);
    CHECK(wait_runner(id, false, &state));
    CHECK(runner_has_queued(id));
    CHECK(!runner_send(id, &later, token, sizeof token));
    CHECK(runner_resume(id));
    CHECK(wait_runner(id, false, &state));
    CHECK(!runner_has_queued(id));
    CHECK(chat_refresh(&chat) && chat.run_count == 3);
    CHECK(chat.run_count >= 2 && chat.runs[1].outcome == RUN_CRASHED);
    CHECK(chat.run_count > 0 && strcmp(chat.runs[chat.run_count - 1].work, queued) == 0);

    // A killed runner leaves the same claim on either side of the rename.
    // Before: the item is still queued. After: record one crash, never replay.
    char lock[4200];
    char queue[4200];
    CHECK(chat_side_path(id, ".lock", lock, sizeof lock));
    CHECK(chat_side_path(id, ".queue", queue, sizeof queue));
    const char compact[] = "{\"token\":\"held\",\"kind\":\"compact\",\"text\":\"\",\"model\":\"m\",\"effort\":\"low\",\"images\":[]}\n";
    CHECK(write_file_atomic(lock, "0 123 held\n", strlen("0 123 held\n"), 0600));
    CHECK(write_file_atomic(queue, compact, strlen(compact), 0600));
    CHECK(runner_resume(id) && wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.run_count == 4);
    CHECK(strcmp(chat.runs[3].work, "held") == 0 && chat.runs[3].outcome != RUN_CRASHED);
    CHECK(write_file_atomic(lock, "0 123 gone\n", strlen("0 123 gone\n"), 0600));
    CHECK(runner_send(id, &later, queued, sizeof queued) && wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.run_count == 6);
    CHECK(strcmp(chat.runs[4].work, "gone") == 0 && chat.runs[4].outcome == RUN_CRASHED);
    CHECK(strcmp(chat.runs[5].work, queued) == 0);
    // A complete but invalid line must not silently consume later work.
    const char damaged[] = "{}\n{\"token\":\"later\"}\n";
    CHECK(write_file_atomic(queue, damaged, strlen(damaged), 0600));
    CHECK(runner_resume(id) && wait_runner(id, false, &state));
    Buf remaining;
    buf_init(&remaining, 4096);
    CHECK(read_file(queue, &remaining, 4096) && text_is(&remaining, damaged));
    buf_free(&remaining);
    CHECK(unlink(queue) == 0);

    // Hold the worker on the image FIFO and simulate a reply in flight.
    CHECK(runner_send(id, &work, token, sizeof token));
    CHECK(wait_runner(id, true, &state));
    char path[4200];
    CHECK(chat_side_path(id, ".events", path, sizeof path));
    for (int i = 0; i < 200 && access(path, F_OK) != 0; i++) {
        usleep(10000);
    }
    CHECK(access(path, F_OK) == 0 && chat_refresh(&chat));
    Events events;
    CHECK(events_init_file(&events, path));
    CHECK(strlen(token) < sizeof events.token);
    memcpy(events.token, token, strlen(token) + 1);
    Event delta = event_make(EVENT_TEXT);
    delta.before_bytes = (long long)chat.file_bytes;
    delta.text = "Héllo ";
    delta.text_length = strlen(delta.text);
    CHECK(events_emit(&events, &delta));
    delta.before_bytes = 0;
    delta.kind = EVENT_REASONING;
    CHECK(events_emit(&events, &delta));
    delta.kind = EVENT_TEXT;
    delta.text = "**world**\n";
    delta.text_length = strlen(delta.text);
    CHECK(events_emit(&events, &delta));
    events_close(&events);
    CHECK(runner_stop(id, token) && wait_runner(id, false, &state));
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    CHECK(chat.run_count == 7 && chat.runs[6].outcome == RUN_STOPPED && chat.runs[6].after_items == 1);
    CHECK(text_is(&chat.items, "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":\"Héllo **world**\\n\"}]}"));
    // Delay a stop carrying A's generation until the same supervisor starts B.
    CHECK(runner_send(id, &work, token, sizeof token) && wait_runner(id, true, &state));
    RunnerState first = state;
    CHECK(runner_send(id, &work, queued, sizeof queued));
    CHECK(runner_stop(id, token));
    long long deadline = monotonic_ms() + 5000;
    do {
        CHECK(runner_state(id, &state));
        if (state.working && state.generation > 0 && !strcmp(state.token, queued)) break;
        usleep(10000);
    } while (monotonic_ms() < deadline);
    CHECK(state.pid == first.pid && state.generation != first.generation && !strcmp(state.token, queued));
    CHECK(sigqueue(state.pid, SIGINT, (union sigval){.sival_int = first.generation}) == 0);
    usleep(100000);
    CHECK(runner_state(id, &state) && state.working && !strcmp(state.token, queued));
    CHECK(runner_stop(id, queued) && wait_runner(id, false, &state));
    CHECK(chat_refresh(&chat) && chat.run_count == 9 && chat.runs[8].outcome == RUN_STOPPED);
    chat_close(&chat);
    CHECK(chat_delete(id));
}

typedef struct {
    Event events[8];
    Buf texts[8];
    int count;
    Buf scratch;
} Received;

static void receive_line(void *context, const char *line, size_t length)
{
    Received *received = context;
    CHECK(received->count < 8);
    if (received->count == 8) {
        return;
    }
    Event *event = &received->events[received->count];
    CHECK(events_decode(line, length, event, &received->scratch));
    // Keep the text: scratch is reused by the next line.
    Buf *text = &received->texts[received->count];
    buf_clear(text);
    CHECK(buf_append(text, event->text, event->text_length) && buf_append(text, "", 1));
    event->text = text->data;
    event->detail = nullptr;
    received->count++;
}

// Reads until a read finds no replacement; counts the replacements.
static int read_all(EventsTail *tail, Received *received)
{
    int restarts = 0;
    bool restarted = true;
    while (restarted) {
        CHECK(events_tail_read(tail, &restarted, receive_line, received));
        if (restarted) {
            restarts++;
        }
    }
    return restarts;
}

static bool publish_test_prompt(void *context)
{
    return chat_publish_stage(context);
}

void test_prompt_publication(void)
{
    Chat writer, reader;
    CHECK(chat_create(&writer, test_directory, "m", "low", "i", "[]", false));
    CHECK(chat_open(&reader, writer.id));
    char path[4200];
    CHECK(chat_side_path(writer.id, ".events", path, sizeof path));
    Events events;
    CHECK(events_init_file(&events, path));
    events.publish = publish_test_prompt;
    events.publish_context = &writer;
    int stage = memfd_create("test-prompt", MFD_CLOEXEC);
    CHECK(stage >= 0);
    writer.stage_fd = stage;
    const char prompt[] = "{\"type\":\"message\",\"role\":\"user\",\"content\":\"hello\"}";
    CHECK(chat_append_item(&writer, prompt, strlen(prompt)));
    CHECK(writer.count == 1 && chat_refresh(&reader) && reader.count == 0);
    Event thinking = event_make(EVENT_REASONING);
    CHECK(events_emit(&events, &thinking));
    CHECK(chat_refresh(&reader) && reader.count == 0);
    Event answer = event_make(EVENT_TEXT);
    answer.text = "Hi";
    answer.text_length = 2;
    CHECK(events_emit(&events, &answer));
    CHECK(events_emit(&events, &answer));
    CHECK(chat_refresh(&reader) && reader.count == 1 && reader.file_bytes == writer.file_bytes);
    CHECK(writer.stage_fd == -1 && events.publish == nullptr);
    CHECK(chat_set_context_tokens(&writer, 42));
    CHECK(chat_refresh(&reader) && reader.context_tokens == 42);
    close(stage);
    events_close(&events);
    chat_close(&writer);
    CHECK(chat_delete(reader.id));
    chat_close(&reader);
}

void test_events(void)
{
    char path[600];
    snprintf(path, sizeof path, "%s/test.events", test_directory);
    Received *received = calloc(1, sizeof *received);
    CHECK(received != nullptr);
    buf_init(&received->scratch, 4096);
    for (int i = 0; i < 8; i++) {
        buf_init(&received->texts[i], 4096);
    }
    EventsTail tail;
    events_tail_init(&tail, path);
    // No file yet: nothing, and no error.
    CHECK(read_all(&tail, received) == 0 && received->count == 0);

    Events events;
    CHECK(events_init_file(&events, path));
    snprintf(events.token, sizeof events.token, "test-work");
    Event sent = event_make(EVENT_TOOL_DONE);
    const char text[] = "bash  echo \"hi\"\nmore";
    sent.text = text;
    sent.text_length = strlen(text);
    sent.detail = "[exit code 0]";
    sent.detail_length = strlen(sent.detail);
    CHECK(events_emit(&events, &sent));
    // The reader finds the file and reads it from the start.
    CHECK(read_all(&tail, received) == 1 && received->count == 1);
    CHECK(received->events[0].kind == EVENT_TOOL_DONE && strcmp(received->events[0].text, text) == 0);
    CHECK(strcmp(received->events[0].token, "test-work") == 0);

    Event end = event_make(EVENT_STREAM_END);
    end.completed = true;
    end.input_tokens = 1234;
    end.cached_tokens = 1024;
    end.output_tokens = 7;
    CHECK(events_emit(&events, &end));
    // A new response: what the old file got before it is still read, then
    // the reader starts again on the new one.
    CHECK(events_begin_response(&events));
    Event compacting = event_make(EVENT_COMPACTING);
    CHECK(events_emit(&events, &compacting));
    CHECK(read_all(&tail, received) == 1 && received->count == 3);
    CHECK(received->events[1].kind == EVENT_STREAM_END && received->events[1].completed &&
          received->events[1].input_tokens == 1234 && received->events[1].cached_tokens == 1024 &&
          received->events[1].output_tokens == 7);
    CHECK(received->events[2].kind == EVENT_COMPACTING);
    Event restart = event_make(EVENT_RESTART);
    CHECK(events_emit(&events, &restart));
    CHECK(read_all(&tail, received) == 0 && received->count == 4);
    CHECK(received->events[3].kind == EVENT_RESTART && !strcmp(received->events[3].token, "test-work"));
    // Nothing new: nothing read.
    CHECK(read_all(&tail, received) == 0 && received->count == 4);
    events_close(&events);
    // The file going away is a restart too.
    CHECK(unlink(path) == 0);
    CHECK(read_all(&tail, received) == 1 && received->count == 4);
    events_tail_free(&tail);

    fprintf(stderr, "(an expected message about an unknown event follows)\n");
    const char unknown[] = "{\"kind\":\"dance\",\"text\":\"\",\"detail\":\"\",\"completed\":false,"
                           "\"input\":0,\"cached\":0,\"output\":0}";
    Event event;
    CHECK(!events_decode(unknown, strlen(unknown), &event, &received->scratch));
    buf_free(&received->scratch);
    for (int i = 0; i < 8; i++) {
        buf_free(&received->texts[i]);
    }
    free(received);
}
