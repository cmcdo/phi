// Shared fixtures and test entry points. tests/unit.c owns the run order.
#pragma once

#include "chat.h"
#include "theme.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int failures;
extern int checks;
extern char test_directory[256];

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(condition)) {                                                                                            \
            failures++;                                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition);                              \
        }                                                                                                              \
    } while (0)

bool text_is(const Buf *buffer, const char *expected);
bool contains(const Buf *buffer, const char *text);
bool collect(void *context, int status, const char *data, size_t length);
bool capture_send(void *context, const void *data, size_t length);
bool run_tool(const char *name, const char *arguments, Buf *output);
bool write_test_file(const char *path, const unsigned char *data, size_t length);
Theme builtin_theme(void);
void add_item(Chat *chat, const char *json);

// protocol.c
void test_base64url(void);
void test_buf_limit(void);
void test_partial_lines(void);
void test_url_encode(void);
void test_json_write(void);
void test_json_parse(void);
void test_json_read(void);
void test_http(void);
void test_sse(void);
void test_tls_groups(void);
void test_http_sink(void);

// chat.c
void test_chat(void);
void test_chat_states(void);
void test_runs_and_list(void);
void test_history_index(void);
void test_chat_refresh(void);

// tools.c
void test_patch(void);
void test_jobs(void);
void test_tools(void);

// media.c
void test_saved_request(void);
void test_legacy_attachment(void);
void test_local_replay(void);
void test_images(void);

// theme.c
void test_theme(void);
void test_theme_effects(void);
void test_motion(void);
void test_palette(void);
void test_layout_theme(void);

// runner.c
void test_branch_and_steer(void);
void test_runner_lifetime(void);
void test_prompt_publication(void);
void test_events(void);

// transcript.c
void test_job_blocks(void);
void test_transcript(void);

// screen.c
void test_ui_frame(void);
void test_screen(void);

// editor.c
void test_editor_block_and_replace(void);
void test_editor_visual(void);
void test_editor_objects(void);
void test_editor_repeat(void);
void test_editor(void);

// input.c
void test_keys(void);
void test_rc(void);
void test_board(void);
void test_bindings(void);
void test_models_list(void);
void test_complete(void);
