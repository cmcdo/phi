// Phi: a terminal coding agent.

#include "agent.h"
#include "video.h"
#include "auth.h"
#include "chat.h"
#include "events.h"
#include "extensions.h"
#include "jobs.h"
#include "models.h"
#include "runner.h"
#include "screen.h"
#include "term.h"
#include "ui.h"
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// How often `phi -p` looks at the chat and its events while it waits.
constexpr long poll_interval_ms = 40;
constexpr size_t max_listed_chats = 200;

static void print_usage(FILE *stream)
{
    fprintf(stream,
            "usage:\n"
            "  phi [options]                   open Phi in this directory\n"
            "  phi --resume ID [options]       open a chat again, working or not\n"
            "  phi --temp [options]            open a temporary chat, deleted on quitting\n"
            "  phi board                       choose a chat to open\n"
            "  phi -p PROMPT [options]         run one prompt without the UI and print the answer\n"
            "  phi --resume ID -p PROMPT       continue a chat without the UI\n"
            "  phi --bg PROMPT [options]       start a chat in the background and print its id\n"
            "  phi send ID PROMPT [--image F]  give a chat its next prompt (queued while it works)\n"
            "  phi stop ID                     stop what a chat is doing\n"
            "  phi ls                          list the chats\n"
            "  phi login                       sign in with a ChatGPT account\n"
            "  phi models                      fetch and list the models and their effort levels\n"
            "  phi preview [--help]            draw a PNG offline (requires make preview)\n"
            "  phi check [--resume ID]         start as far as drawing, then exit (/restart uses it)\n"
            "\n"
            "options:\n"
            "  --image FILE  attach a PNG, JPEG, GIF or WebP image to the prompt (repeatable)\n"
            "  --video FILE  attach a local recording (gpt-6.3-astra)\n"
            "  --model M     default %s\n"
            "  --effort E    default %s\n",
            default_model, default_effort);
}

typedef struct {
    const char *prompt;
    // The prompt is for the background (--bg) rather than printed (-p).
    bool background;
    bool temporary;
    const char *resume_id;
    const char *model;
    const char *effort;
    const char *images[max_prompt_images];
    bool video[max_prompt_images];
    size_t image_count;
} Options;

static bool parse_options(int argc, char **argv, int index, Options *options)
{
    while (index < argc) {
        const char *option = argv[index];
        if (strcmp(option, "--temp") == 0) {
            options->temporary = true;
            index++;
            continue;
        }
        if (index + 1 >= argc) {
            report("%s needs a value", option);
            return false;
        }
        const char *value = argv[index + 1];
        if (strcmp(option, "-p") == 0 || strcmp(option, "--bg") == 0) {
            if (options->prompt != nullptr) {
                report("one prompt at a time: -p or --bg, once");
                return false;
            }
            options->prompt = value;
            options->background = strcmp(option, "--bg") == 0;
        } else if (strcmp(option, "--resume") == 0) {
            options->resume_id = value;
        } else if (strcmp(option, "--model") == 0) {
            options->model = value;
        } else if (strcmp(option, "--effort") == 0) {
            options->effort = value;
        } else if (strcmp(option, "--image") == 0 || strcmp(option, "--video") == 0) {
            if (options->image_count == max_prompt_images) {
                report("at most %zu attachments can go with one prompt", max_prompt_images);
                return false;
            }
            options->video[options->image_count] = strcmp(option, "--video") == 0;
            options->images[options->image_count] = value;
            options->image_count++;
        } else {
            report("unknown option: %s", option);
            return false;
        }
        index += 2;
    }
    if (options->prompt == nullptr && options->image_count > 0) {
        report("attachments need a prompt; in Phi, use /image FILE or /video FILE");
        return false;
    }
    if (options->temporary && (options->prompt != nullptr || options->resume_id != nullptr)) {
        report("--temp is for a new chat in the terminal UI");
        return false;
    }
    if (options->background && options->resume_id != nullptr) {
        report("--bg starts a new chat; to continue one, use phi send ID PROMPT");
        return false;
    }
    return true;
}

// ---- Sending work -------------------------------------------------------

typedef struct {
    char paths[max_prompt_images][PATH_MAX];
    const char *list[max_prompt_images];
    size_t count;
} AbsolutePaths;

// The runner works elsewhere, so it gets the images' full paths.
static bool absolute_images(const Options *options, AbsolutePaths *out)
{
    out->count = 0;
    for (size_t i = 0; i < options->image_count; i++) {
        if (realpath(options->images[i], out->paths[i]) == nullptr) {
            report("%s: %s", options->images[i], strerror(errno));
            return false;
        }
        if (options->video[i] && !video_tag_path(out->paths[i], sizeof out->paths[i])) {
            report("video path too long");
            return false;
        }
        out->list[i] = out->paths[i];
        out->count++;
    }
    return true;
}

// Sends the prompt to chat id, with the model and effort given, else the
// chat's own.
static bool send_prompt(const char *id, const Options *options, char *token, size_t token_size)
{
    Chat chat;
    if (!chat_open(&chat, id)) {
        return false;
    }
    char model[256];
    char effort[256];
    snprintf(model, sizeof model, "%s", chat.model.data);
    snprintf(effort, sizeof effort, "%s", chat.effort.data);
    bool temporary = chat.temporary;
    chat_close(&chat);
    if (temporary) {
        report("%s is a temporary chat; only its own window can send to it", id);
        return false;
    }
    if (options->model != nullptr) {
        snprintf(model, sizeof model, "%s", options->model);
    }
    if (options->effort != nullptr) {
        snprintf(effort, sizeof effort, "%s", options->effort);
    }
    AbsolutePaths *images = malloc(sizeof *images);
    if (images == nullptr) {
        report("out of memory");
        return false;
    }
    bool ok = absolute_images(options, images);
    if (ok) {
        Work work = {WORK_PROMPT, options->prompt, model, effort, images->list, images->count};
        ok = runner_send(id, &work, token, token_size);
    }
    free(images);
    return ok;
}

static bool new_chat_id(const Options *options, char *id, size_t size)
{
    const char *model = default_model;
    const char *effort = default_effort;
    if (options->model != nullptr) {
        model = options->model;
    }
    if (options->effort != nullptr) {
        effort = options->effort;
    }
    Chat chat;
    if (!agent_new_chat(&chat, model, effort, false)) {
        return false;
    }
    snprintf(id, size, "%s", chat.id);
    chat_close(&chat);
    return true;
}

// ---- Waiting for work, for -p -------------------------------------------

static volatile sig_atomic_t interrupts = 0;

static void count_interrupt(int signal_number)
{
    (void)signal_number;
    interrupts++;
}

typedef struct {
    Events printer;
    Buf scratch;
    const char *token;
} Printing;

static void print_event_line(void *context, const char *line, size_t length)
{
    Printing *printing = context;
    Event event;
    if (events_decode(line, length, &event, &printing->scratch) && strcmp(event.token, printing->token) == 0) {
        bool printed = events_emit(&printing->printer, &event);
        // Output that cannot be written leaves nothing better to do.
        (void)printed;
    }
}

// Prints what has been added to the events since the last call.
static bool print_events(EventsTail *tail, Printing *printing)
{
    bool restarted = true;
    while (restarted) {
        if (!events_tail_read(tail, &restarted, print_event_line, printing)) {
            return false;
        }
    }
    return true;
}

static const RunRecord *find_run(const Chat *chat, const char *token)
{
    for (size_t i = chat->run_count; i > 0; i--) {
        if (strcmp(chat->runs[i - 1].work, token) == 0) {
            return &chat->runs[i - 1];
        }
    }
    return nullptr;
}

// Prints the work's events until its run record appears, and says how it
// ended. Ctrl-C asks the runner to stop it.
static bool follow_work(const char *id, const char *token)
{
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = count_interrupt;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, nullptr) != 0) {
        report("installing the Ctrl-C handler failed: %s", strerror(errno));
        return false;
    }
    Chat chat;
    if (!chat_open(&chat, id)) {
        return false;
    }
    char events_path[4200];
    if (!chat_side_path(id, ".events", events_path, sizeof events_path)) {
        chat_close(&chat);
        return false;
    }
    EventsTail tail;
    events_tail_init(&tail, events_path);
    Printing printing;
    printing.token = token;
    events_init_print(&printing.printer);
    buf_init(&printing.scratch, 128 * 1024 * 1024);
    int stops_sent = 0;
    const RunRecord *run = nullptr;
    bool ok = true;
    while (ok && run == nullptr) {
        if (interrupts >= 2) {
            report("interrupted");
            ok = false;
            break;
        }
        if (interrupts > stops_sent) {
            stops_sent++;
            ok = runner_stop(id, token);
        }
        RunnerState state;
        ok = ok && runner_state(id, &state) && chat_refresh(&chat);
        if (ok) {
            run = find_run(&chat, token);
            if (run == nullptr && !state.working) {
                report("runner for %s stopped without recording this work", id);
                ok = false;
            }
        }
        // Events are read after the chat, so once the run is there, all
        // of its events are too.
        ok = ok && print_events(&tail, &printing);
        if (ok && run == nullptr) {
            struct timespec pause = {0, poll_interval_ms * 1000000};
            nanosleep(&pause, nullptr);
        }
    }
    bool done = false;
    if (ok) {
        // The answer's last line, if it is still open, ends.
        Event end = event_make(EVENT_STREAM_END);
        bool printed = events_emit(&printing.printer, &end);
        (void)printed;
        if (run->errors_length > 0) {
            fprintf(stderr, "phi: %.*s\n", (int)run->errors_length, chat.run_errors.data + run->errors_offset);
        }
        switch (run->outcome) {
        case RUN_DONE:
            done = true;
            break;
        case RUN_FAILED:
            break;
        case RUN_STOPPED:
            fprintf(stderr, "stopped\n");
            break;
        case RUN_CRASHED:
            break;
        }
    }
    buf_free(&printing.scratch);
    events_tail_free(&tail);
    chat_close(&chat);
    return done;
}

// The chat was shown here as it now is; the board need not call it new.
// Failures are reported, and only cost that.
static void mark_seen(const char *id)
{
    char path[4200];
    if (!chat_side_path(id, ".jsonl", path, sizeof path)) {
        return;
    }
    struct stat info;
    if (stat(path, &info) != 0) {
        report("stat %s: %s", path, strerror(errno));
        return;
    }
    bool marked = chat_mark_seen(id, (long long)info.st_size);
    (void)marked;
}

static int run_prompt(const Options *options)
{
    char id[64];
    if (options->resume_id != nullptr) {
        snprintf(id, sizeof id, "%s", options->resume_id);
    } else if (!new_chat_id(options, id, sizeof id)) {
        return 1;
    }
    char token[32];
    if (!send_prompt(id, options, token, sizeof token)) {
        return 1;
    }
    if (options->background) {
        printf("%s\n", id);
        return 0;
    }
    bool done = follow_work(id, token);
    mark_seen(id);
    fprintf(stderr, "chat %s  (continue with: phi --resume %s -p ...)\n", id, id);
    if (!done) {
        return 1;
    }
    return 0;
}

// ---- Other commands -----------------------------------------------------

// Fetches the model list, keeps it for completion, and prints it.
static bool list_models(void)
{
    ModelList *list = malloc(sizeof *list);
    if (list == nullptr) {
        report("out of memory");
        return false;
    }
    bool ok = models_fetch(list) && models_save(list);
    if (!ok) list->count = 0;
    extensions_add_models(list);
    for (int i = 0; i < list->count; i++) {
        const Model *model = &list->items[i];
        printf("%-16s %7lld", model->slug, model->context_window);
        for (int j = 0; j < model->effort_count; j++) {
            printf(" %s", model->efforts[j]);
        }
        printf("\n");
    }
    free(list);
    return ok;
}

static bool list_chats(void)
{
    ChatSummary *chats = calloc(max_listed_chats, sizeof *chats);
    if (chats == nullptr) {
        report("out of memory");
        return false;
    }
    size_t count = 0;
    bool ok = chat_list(chats, max_listed_chats, &count);
    long long now_s = wall_time_s();
    for (size_t i = 0; ok && i < count; i++) {
        const ChatSummary *chat = &chats[i];
        if (chat->temporary) {
            continue;
        }
        ChatState state = CHAT_IDLE;
        ok = chat_state(chat, &state);
        char age[16];
        format_age(now_s - chat->modified_s, age, sizeof age);
        printf("%-24s %-8s %4s  %-24.24s  %s\n", chat->id, chat_state_name(state), age, chat->cwd, chat->title);
    }
    free(chats);
    return ok;
}

static int open_ui(const Options *options, bool board, bool check_only)
{
    // Without it the UI still works; the report says what is wrong.
    bool widths = screen_use_unicode_widths();
    (void)widths;
    UiOptions ui_options = {options->resume_id, options->model, options->effort, options->temporary, board,
                            check_only};
    if (!ui_run(&ui_options)) {
        return 1;
    }
    return 0;
}

// Only the optional helper links the graphics libraries. Never search the
// user's current project for an executable named preview.
static int preview(char **argv)
{
    char path[PATH_MAX + 32];
    ssize_t n = readlink("/proc/self/exe", path, PATH_MAX);
    if (n <= 0 || n >= PATH_MAX) {
        report("cannot locate Phi's executable");
        return 1;
    }
    path[n] = '\0';
    char *base = strrchr(path, '/');
    if (base == nullptr) {
        return 1;
    }
    strcpy(base, "/build/preview");
    execv(path, argv);
    report("cannot start %s: %s; run 'make preview' in Phi's source tree", path, strerror(errno));
    return 1;
}

int main(int argc, char **argv)
{
    if (!term_inherit()) {
        return 1;
    }
    if (argc >= 2 && strcmp(argv[1], "preview") == 0) {
        return preview(argv + 1);
    }
    if (argc == 2 && strcmp(argv[1], "login") == 0) {
        if (!auth_login()) {
            return 1;
        }
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "models") == 0) {
        if (!list_models()) {
            return 1;
        }
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "ls") == 0) {
        if (!list_chats()) {
            return 1;
        }
        return 0;
    }
    if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        print_usage(stdout);
        return 0;
    }
    // The runner, started by runner_send: not for people to type.
    if (argc == 3 && strcmp(argv[1], "run") == 0) {
        return runner_main(argv[2]);
    }
    // A background job's watcher, started by job_start: not for people.
    if (argc == 3 && strcmp(argv[1], "job") == 0) {
        return job_main(argv[2]);
    }
    if (argc == 3 && strcmp(argv[1], "stop") == 0) {
        if (!runner_stop(argv[2], nullptr)) {
            return 1;
        }
        return 0;
    }
    Options options;
    memset(&options, 0, sizeof options);
    if (argc >= 4 && strcmp(argv[1], "send") == 0) {
        options.resume_id = argv[2];
        options.prompt = argv[3];
        if (!parse_options(argc, argv, 4, &options)) {
            print_usage(stderr);
            return 2;
        }
        char token[32];
        if (!send_prompt(options.resume_id, &options, token, sizeof token)) {
            return 1;
        }
        return 0;
    }
    bool board = argc == 2 && strcmp(argv[1], "board") == 0;
    bool check_only = argc >= 2 && strcmp(argv[1], "check") == 0;
    int first_option = 1;
    if (board || check_only) {
        first_option = 2;
    }
    if (!parse_options(argc, argv, first_option, &options)) {
        print_usage(stderr);
        return 2;
    }
    if (options.prompt != nullptr) {
        if (check_only) {
            report("phi check takes no prompt");
            return 2;
        }
        return run_prompt(&options);
    }
    return open_ui(&options, board, check_only);
}
