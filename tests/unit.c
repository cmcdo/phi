// Unit harness and subprocess entry points for `make check`.
#include "unit/test.h"
#include "jobs.h"
#include "runner.h"
#include "tools.h"

#include <fcntl.h>
#include <unistd.h>

int failures;
int checks;
char test_directory[256];

bool text_is(const Buf *buffer, const char *expected)
{
    size_t length = strlen(expected);
    if (buffer->length != length) {
        return false;
    }
    if (length == 0) {
        return true;
    }
    return memcmp(buffer->data, expected, length) == 0;
}

bool contains(const Buf *buffer, const char *text)
{
    if (buffer->data == nullptr) {
        return false;
    }
    return memmem(buffer->data, buffer->length, text, strlen(text)) != nullptr;
}

bool collect(void *context, int status, const char *data, size_t length)
{
    (void)status;
    return buf_append(context, data, length);
}

bool capture_send(void *context, const void *data, size_t length)
{
    return buf_append(context, data, length);
}

bool run_tool(const char *name, const char *arguments, Buf *output)
{
    Buf attach;
    buf_init(&attach, 4096);
    bool ok = tool_run(name, arguments, strlen(arguments), test_directory, "tools-test", "[]", output, &attach, nullptr);
    buf_free(&attach);
    return ok;
}

bool write_test_file(const char *path, const unsigned char *data, size_t length)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }
    bool ok = write(fd, data, length) == (ssize_t)length;
    close(fd);
    return ok;
}

Theme builtin_theme(void)
{
    Theme theme;
    bool loaded = theme_builtin(&theme);
    CHECK(loaded);
    return theme;
}

void add_item(Chat *chat, const char *json)
{
    CHECK(chat_append_item(chat, json, strlen(json)));
}

static void make_test_directory(void)
{
    snprintf(test_directory, sizeof test_directory, "%s/build/unit-XXXXXX", getenv("PWD"));
    CHECK(mkdtemp(test_directory) != nullptr);
    char state[300];
    snprintf(state, sizeof state, "%s/state", test_directory);
    CHECK(setenv("XDG_STATE_HOME", state, 1) == 0);
    CHECK(setenv("HOME", test_directory, 1) == 0);
    char display[512];
    snprintf(display, sizeof display, "%s/file", test_directory);
    CHECK(abbreviate_home(display, strlen(display)) == 6 && strcmp(display, "~/file") == 0);
    snprintf(display, sizeof display, "%s-more/file", test_directory);
    size_t length = strlen(display);
    CHECK(abbreviate_home(display, length) == length && display[0] == '/');
    // Themes and settings come from here too, never from the real config.
    char config[300];
    snprintf(config, sizeof config, "%s/config", test_directory);
    CHECK(setenv("XDG_CONFIG_HOME", config, 1) == 0);
    char cache[300];
    snprintf(cache, sizeof cache, "%s/cache", test_directory);
    CHECK(setenv("XDG_CACHE_HOME", cache, 1) == 0);
}

int main(int argc, char **argv)
{
    // Background jobs start their watcher from this same program.
    if (argc == 3 && strcmp(argv[1], "job") == 0) {
        return job_main(argv[2]);
    }
    if (argc == 3 && strcmp(argv[1], "run") == 0) {
        return runner_main(argv[2]);
    }
    CHECK(screen_use_unicode_widths());
    test_base64url();
    test_buf_limit();
    test_partial_lines();
    test_url_encode();
    test_json_write();
    test_json_parse();
    test_json_read();
    test_http();
    test_sse();
    test_tls_groups();
    test_http_sink();
    make_test_directory();
    test_chat();
    test_branch_and_steer();
    test_runner_lifetime();
    test_tools();
    test_patch();
    test_jobs();
    test_local_replay();
    test_images();
    test_saved_request();
    test_legacy_attachment();
    test_theme();
    test_motion();
    test_theme_effects();
    test_prompt_publication();
    test_events();
    test_chat_refresh();
    test_history_index();
    test_runs_and_list();
    test_chat_states();
    test_transcript();
    test_job_blocks();
    test_screen();
    test_ui_frame();
    test_palette();
    test_layout_theme();
    test_keys();
    test_editor();
    test_rc();
    test_board();
    test_bindings();
    test_editor_block_and_replace();
    test_editor_visual();
    test_editor_objects();
    test_editor_repeat();
    test_models_list();
    test_complete();
    if (failures > 0) {
        fprintf(stderr, "%d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
