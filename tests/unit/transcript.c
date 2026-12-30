#include "test.h"
#include "agent.h"
#include "extensions.h"
#include "json.h"
#include "tools.h"
#include "transcript.h"
#include "jobs.h"

// The text of a laid-out row, trailing spaces dropped.
static void row_text(const Rows *rows, int index, char *out, size_t size)
{
    const Cell *cells = rows_at(rows, index);
    size_t length = 0;
    for (int column = 0; column < rows->width; column++) {
        if (cells[column].width == 0) {
            continue;
        }
        char bytes[4];
        size_t used = utf8_encode(cells[column].codepoint, bytes);
        if (length + used + 1 > size) {
            break;
        }
        memcpy(out + length, bytes, used);
        length += used;
    }
    while (length > 0 && out[length - 1] == ' ') {
        length--;
    }
    out[length] = '\0';
}

static bool row_is(const Rows *rows, int index, const char *expected)
{
    char text[512];
    row_text(rows, index, text, sizeof text);
    if (strcmp(text, expected) != 0) {
        fprintf(stderr, "  row %d is \"%s\"; expected \"%s\"\n", index, text, expected);
        return false;
    }
    return true;
}



// The look the layout tests below are written against, whatever the
// built-in theme becomes.
static const char layout_theme[] = "layout.margin 1\n"
                                   "glyph.reply \"\"\n"
                                   "glyph.output \"\"\n"
                                   "thinking on\n"
                                   "tool.title \"{name}  {detail}\"\n"
                                   "glyph.user \xe2\x9d\xaf\n"
                                   "glyph.tool \xe2\x80\xba\n"
                                   "glyph.done \xe2\x9c\xbb\n"
                                   "panel.edges off\n"
                                   "panel.rail off\n"
                                   "done.align left\n"
                                   "welcome.art \"\xe2\x94\x8f\xe2\x94\x81\xe2\x95\x8b\xe2\x94\x81\xe2\x94\x93\"\n";

void test_job_blocks(void)
{
    Theme theme = builtin_theme();
    ToolActivity activity = {0};
    Block block;
    Buf scratch;
    buf_init(&scratch, 1 << 20);
    Chat chat;
    CHECK(chat_create(&chat, test_directory, "m", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_start\",\"call_id\":\"a\","
                    "\"arguments\":\"{\\\"command\\\":\\\"make check\\\",\\\"description\\\":\\\"Run tests\\\"}\"}");
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_JOB && block.status == STATUS_RUNNING && contains(&scratch, "Run tests"));
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"a\",\"output\":\"Started job 7. Its output so far:\\nfirst\\n[job 7: running]\"}");
    add_item(&chat, "{\"role\":\"assistant\",\"content\":\"still here\"}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_output\",\"call_id\":\"b\",\"arguments\":\"{\\\"job\\\":7}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"b\",\"output\":\"last\\n[job 7: exited with code 3]\"}");
    CHECK(!transcript_block(&chat, 4, &theme, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, 3, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 2, &theme, &block, &scratch, &activity) && block.kind == BLOCK_ANSWER);
    CHECK(!transcript_block(&chat, 1, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.status == STATUS_FAILED && text_is(&scratch, "Run tests  #7\nexit 3\nlast"));
    ToolGroup group = activity.visible;
    CHECK(group.first == 0 && group.end == 1);
    activity.expanded = &group;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity) && contains(&scratch, "$ make check"));
    for (int width = 1; width <= 60; width++) {
        Rows rows;
        rows_init(&rows, width);
        CHECK(transcript_layout(&block, &theme, &rows));
        rows_free(&rows);
    }
    theme.tool_compact = false;
    CHECK(transcript_block(&chat, 3, &theme, &block, &scratch, &activity) && block.kind == BLOCK_CALL);
    CHECK(transcript_block(&chat, 4, &theme, &block, &scratch, &activity) && contains(&scratch, "[job 7:"));
    theme.tool_compact = true;
    activity = (ToolActivity){0};
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_output\",\"call_id\":\"c\",\"arguments\":\"{\\\"job\\\":7}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"c\",\"output\":\"error: no such job\"}");
    CHECK(transcript_block(&chat, 5, &theme, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    CHECK(transcript_block(&chat, 6, &theme, &block, &scratch, &activity) && contains(&scratch, "no such job"));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_output\",\"call_id\":\"d\",\"arguments\":\"{\\\"job\\\":0}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"d\",\"output\":\"[job 7: exited with code 3]  make check\\n\"}");
    CHECK(transcript_block(&chat, 7, &theme, &block, &scratch, &activity) && block.kind == BLOCK_CALL);
    CHECK(transcript_block(&chat, 8, &theme, &block, &scratch, &activity) && contains(&scratch, "make check"));
    // A new job in a branch can reuse a number from the saved transcript.
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"job_start\",\"call_id\":\"e\",\"arguments\":\"{\\\"command\\\":\\\"echo new\\\"}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"e\",\"output\":\"Started job 7. Its output so far:\\nnew\\n[job 7: exited with code 0]\"}");
    CHECK(transcript_block(&chat, 9, &theme, &block, &scratch, &activity) && block.status == STATUS_OK);
    CHECK(text_is(&scratch, "Background job #7\n\n"));
    group = activity.visible;
    activity.expanded = &group;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, 9, &theme, &block, &scratch, &activity));
    CHECK(contains(&scratch, "$ echo new\nnew"));
    activity = (ToolActivity){};
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    CHECK(contains(&scratch, "last") && !contains(&scratch, "new"));
    chat_close(&chat);
    buf_free(&scratch);
    theme_free(&theme);
}

void test_transcript(void)
{
    ToolActivity activity = {0};
    Theme theme = builtin_theme();
    Buf layout_reason;
    buf_init(&layout_reason, 1024);
    CHECK(theme_parse(&theme, layout_theme, strlen(layout_theme), &layout_reason));
    buf_free(&layout_reason);
    Buf scratch;
    buf_init(&scratch, 1 << 20);
    Chat chat;
    CHECK(chat_create(&chat, "/work", "m", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                    "\"text\":\"look at this\"},{\"type\":\"input_image\",\"image_url\":\"phi-image:x.png\"}]}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"make\\\\nmake "
                    "check\\\"}\",\"call_id\":\"c1\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"c1\",\"output\":\"cc x.c\\n[exit code 0]\\n\"}");
    add_item(&chat, "{\"type\":\"reasoning\",\"summary\":[],\"encrypted_content\":\"x\"}");
    add_item(&chat, "{\"type\":\"reasoning\",\"summary\":[{\"type\":\"summary_text\",\"text\":\"hmm\"}]}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"false\\\"}\","
                    "\"call_id\":\"c2\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"c2\",\"output\":\"[exit code 1]\\n\"}");
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"web_search\",\"arguments\":\"{\\\"query\\\":\\\"phi\\\"}\","
                    "\"call_id\":\"c3\"}");
    Block block;
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_USER && block.image_count == 1 && strcmp(block.text, "look at this") == 0);
    // A call shows the theme's title, with the first line of a command.
    theme.tool_compact = false;
    CHECK(transcript_block(&chat, 1, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_CALL && strcmp(block.text, "bash  make \xe2\x80\xa6") == 0);
    // A call knows how it went from its result; one still running does not.
    CHECK(block.status == STATUS_OK);
    CHECK(transcript_block(&chat, 5, &theme, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    // A tool Phi does not have shows its first string argument.
    CHECK(transcript_block(&chat, 7, &theme, &block, &scratch, &activity) && block.status == STATUS_NONE);
    CHECK(strcmp(block.text, "web_search  phi") == 0);
    CHECK(transcript_block(&chat, 2, &theme, &block, &scratch, &activity));
    // The mark says it worked, so the output's last real line shows.
    CHECK(block.kind == BLOCK_RESULT && strcmp(block.text, "cc x.c") == 0);
    CHECK(!transcript_block(&chat, 3, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 4, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_REASONING && strcmp(block.text, "hmm") == 0);
    // A compaction summary shows without the words that introduce it.
    Buf summary;
    buf_init(&summary, 4096);
    char summary_text[512];
    snprintf(summary_text, sizeof summary_text, "%s## Goal\nship it", summary_heading);
    CHECK(buf_append_str(&summary, "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                                   "\"text\":") &&
          json_append_string(&summary, summary_text, strlen(summary_text)) && buf_append_str(&summary, "}]}"));
    CHECK(chat_append_summary(&chat, summary.data, summary.length));
    buf_free(&summary);
    CHECK(transcript_block(&chat, 8, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_SUMMARY && !block.length);
    ToolGroup summary_group = activity.visible;
    CHECK(summary_group.first == 8 && summary_group.end == 9);
    Rows summary_rows;
    rows_init(&summary_rows, 80);
    CHECK(transcript_layout(&block, &theme, &summary_rows));
    CHECK(summary_rows.count == 1 && row_is(&summary_rows, 0, " · ▸ Compaction summary"));
    rows_clear(&summary_rows, 80);
    activity.expanded = &summary_group;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, 8, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_SUMMARY && strcmp(block.text, "## Goal\nship it") == 0);
    CHECK(transcript_layout(&block, &theme, &summary_rows));
    CHECK(summary_rows.count == 4);
    CHECK(row_is(&summary_rows, 0, " · ▾ Compaction summary"));
    CHECK(row_is(&summary_rows, 1, ""));
    CHECK(row_is(&summary_rows, 2, "   Goal"));
    CHECK(row_is(&summary_rows, 3, "   ship it"));
    rows_free(&summary_rows);

    const char legacy[] = "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
                          "\"text\":\"This chat was compacted to free up context. Here is the summary you wrote of the "
                          "conversation before this point:\\n\\nold summary\"}]}";
    CHECK(chat_append_summary(&chat, legacy, sizeof legacy - 1));
    CHECK(transcript_block(&chat, chat.count - 1, &theme, &block, &scratch, &activity) && !block.length);
    summary_group = activity.visible;
    CHECK(transcript_block(&chat, chat.count - 1, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_SUMMARY && strcmp(block.text, "old summary") == 0);
    activity.expanded_count = 0;
    CHECK(transcript_block(&chat, chat.count - 1, &theme, &block, &scratch, &activity) && !block.length);

    CHECK(transcript_gap(&theme, BLOCK_CALL, BLOCK_RESULT) == 0);
    CHECK(transcript_gap(&theme, BLOCK_RESULT, BLOCK_CALL) == 0);
    CHECK(transcript_gap(&theme, BLOCK_RESULT, BLOCK_ANSWER) == 1);
    CHECK(transcript_gap(&theme, BLOCK_USER, BLOCK_SPINNER) == 0);
    CHECK(transcript_gap(&theme, BLOCK_ANSWER, BLOCK_SPINNER) == 0);
    CHECK(transcript_gap(&theme, BLOCK_USER, BLOCK_NOTICE) == theme.gap);
    CHECK(transcript_gap(&theme, BLOCK_USER, BLOCK_ANSWER) == 0);
    CHECK(transcript_gap(&theme, BLOCK_ANSWER, BLOCK_USER) == theme.gap);
    CHECK(transcript_gap(&theme, BLOCK_ANSWER, BLOCK_DONE) == theme.gap);

    // The theme decides titles, which outputs show, how much, and thinking.
    Buf reason;
    buf_init(&reason, 1024);
    const char quiet[] = "tool.compact off\ntool.title.bash \"$ {detail}\"\n"
                         "tool.hide_output bash\n"
                         "thinking off\n";
    Theme other = builtin_theme();
    CHECK(other.tool_compact);
    CHECK(!transcript_block(&chat, 2, &other, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, 1, &other, &block, &scratch, &activity));
    CHECK(activity.commands == 1);
    ToolGroup opened = activity.group;
    CHECK(opened.first == 1 && opened.end == 2);
    CHECK(!transcript_block(&chat, 6, &other, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, 5, &other, &block, &scratch, &activity));
    CHECK(activity.failures == 1);
    char line[160];
    transcript_activity(&activity, line, sizeof line);
    CHECK(strcmp(line, "Ran 2 shell commands (1 failed)") == 0);
    activity.expanded = &opened;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, 2, &other, &block, &scratch, &activity) && strcmp(block.text, "cc x.c") == 0);
    CHECK(activity.visible.end == opened.end);
    CHECK(transcript_block(&chat, 1, &other, &block, &scratch, &activity) && block.kind == BLOCK_CALL);
    CHECK(activity.visible.end == opened.end);
    size_t later = chat.count;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"bash\",\"arguments\":\"{}\",\"call_id\":\"later\"}");
    ToolActivity live = {.live = true};
    CHECK(!transcript_block(&chat, later, &other, &block, &scratch, &live));
    CHECK(live.group.first == later && live.group.end == later + 1);
    live.reads = 1;
    transcript_activity(&live, line, sizeof line);
    CHECK(strstr(line, "Read 1 file · running ") == line);
    Block compact = {BLOCK_TOOL_SUMMARY, line, strlen(line), 0, STATUS_NONE};
    rows_init(&summary_rows, 18);
    CHECK(transcript_layout(&compact, &other, &summary_rows) && summary_rows.count == 1);
    rows_free(&summary_rows);
    CHECK(!live.pending[0]);
    Block whitespace = {BLOCK_ANSWER, " \n\n\t", 4, 0, STATUS_NONE};
    rows_init(&summary_rows, 40);
    CHECK(transcript_layout(&whitespace, &other, &summary_rows) && !summary_rows.count);
    whitespace.kind = BLOCK_REASONING;
    CHECK(transcript_layout(&whitespace, &other, &summary_rows) && !summary_rows.count);
    rows_free(&summary_rows);
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"later\",\"output\":\"[exit code 0]\"}");
    CHECK(!transcript_block(&chat, later + 1, &other, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, later, &other, &block, &scratch, &activity));
    CHECK(activity.commands == 1 && activity.group.first == later);
    transcript_activity(&activity, line, sizeof line);
    activity.expanded_count = 0;
    transcript_activity(&activity, line, sizeof line);
    CHECK(line[0] == '\0');
    CHECK(theme_parse(&other, quiet, strlen(quiet), &reason));
    CHECK(transcript_block(&chat, 4, &other, &block, &scratch, &activity) == false);
    CHECK(transcript_block(&chat, 1, &other, &block, &scratch, &activity));
    CHECK(strcmp(block.text, "$ make \xe2\x80\xa6") == 0);
    CHECK(!transcript_block(&chat, 2, &other, &block, &scratch, &activity));
    CHECK(!transcript_block(&chat, 4, &other, &block, &scratch, &activity));
    theme_free(&other);
    other = builtin_theme();
    const char more[] = "tool.compact off\ntool.output_rows 2\n";
    CHECK(theme_parse(&other, more, strlen(more), &reason));
    CHECK(transcript_block(&chat, 2, &other, &block, &scratch, &activity));
    CHECK(strcmp(block.text, "cc x.c") == 0);
    // A standalone call outside a group can hide its output separately.
    size_t fresh = chat.count;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"bash\",\"arguments\":\"{}\",\"call_id\":\"fresh\"}");
    CHECK(transcript_block(&chat, fresh, &other, &block, &scratch, &activity));
    opened = activity.visible;
    CHECK(opened.first == fresh && opened.end == fresh + 1 && opened.fold_output);
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"fresh\",\"output\":\"error: failed\"}");
    CHECK(transcript_block(&chat, fresh + 1, &other, &block, &scratch, &activity));
    CHECK(activity.visible.first == fresh && activity.visible.fold_output);
    activity.expanded_count = 1;
    CHECK(!transcript_block(&chat, fresh + 1, &other, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 2, &other, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, fresh, &other, &block, &scratch, &activity) && activity.visible.first == fresh);
    activity.expanded_count = 0;
    CHECK(transcript_block(&chat, fresh + 1, &other, &block, &scratch, &activity));
    // A failure keeps its exit code.
    CHECK(transcript_block(&chat, 6, &other, &block, &scratch, &activity) && strcmp(block.text, "[exit code 1]") == 0);
    other.tool_compact = true;
    size_t patch_index = chat.count;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"apply_patch\",\"call_id\":\"p\",\"arguments\":\"{}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"p\",\"output\":\"error: no match\\nNothing was changed.\"}");
    CHECK(transcript_block(&chat, patch_index, &other, &block, &scratch, &activity) && block.status == STATUS_FAILED);
    CHECK(transcript_block(&chat, patch_index + 1, &other, &block, &scratch, &activity));
    CHECK(strcmp(block.text, "error: no match") == 0);
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"\\\"}\"}");
    CHECK(transcript_block(&chat, chat.count - 1, &other, &block, &scratch, &activity));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"\",\"arguments\":\"{}\"}");
    CHECK(transcript_block(&chat, chat.count - 1, &other, &block, &scratch, &activity));
    size_t change = chat.count;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"apply_patch\",\"call_id\":\"a\","
                    "\"arguments\":\"{\\\"input\\\":\\\"*** Begin Patch\\\\n*** Add File: a.c\\\\n+test\\\\n*** End Patch\\\"}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"a\",\"output\":\"A a.c\"}");
    CHECK(!transcript_block(&chat, change + 1, &other, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, change, &other, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_EDIT && contains(&scratch, "a.c"));
    opened = activity.visible;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, change + 1, &other, &block, &scratch, &activity));
    CHECK(text_is(&scratch, "A a.c"));
    activity.expanded_count = 0;
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"read\",\"call_id\":\"b\",\"arguments\":\"{\\\"path\\\":\\\"src/foo.c\\\"}\"}");
    add_item(&chat, "{\"type\":\"function_call_output\",\"call_id\":\"b\",\"output\":\"ok\"}");
    CHECK(!transcript_block(&chat, change + 2, &other, &block, &scratch, &activity));
    transcript_activity(&activity, line, sizeof line);
    CHECK(text_is(&scratch, "") && !strcmp(line, "Read src/foo.c"));
    theme_free(&other);
    buf_free(&reason);
    chat_close(&chat);

    // Capture a real edit; reopen after the file changes again. The
    // preview survives, but isn't a byte of the model's tool result.
    Buf preview;
    Buf output;
    Buf attach;
    buf_init(&preview, max_diff_bytes);
    buf_init(&output, 4096);
    buf_init(&attach, 4096);
    const char write[] = "{\"path\":\"preview\",\"content\":\"one\\ntwo\\nfoo = 1;\\nfour\\n\"}";
    CHECK(tool_run("write", write, strlen(write), test_directory, "test", "[]", &output, &attach, &preview));
    CHECK(text_is(&preview, "+4 -0\n+1 one\n+2 two\n+3 foo = 1;\n+4 four\n"));
    CHECK(tool_run("write", write, strlen(write), test_directory, "test", "[]", &output, &attach, &preview));
    CHECK(!preview.length);
    const char edit[] = "{\"path\":\"preview\",\"old_text\":\"1\",\"new_text\":\"42\"}";
    CHECK(tool_run("edit", edit, strlen(edit), test_directory, "test", "[]", &output, &attach, &preview));
    CHECK(text_is(&preview, "+1 -1\n 1 one\n 2 two\n-3 foo = 1;\n+3 foo = 42;\n 4 four\n"));
    CHECK(chat_create(&chat, test_directory, "test", "low", "i", "[]", false));
    add_item(&chat, "{\"type\":\"function_call\",\"name\":\"edit\",\"arguments\":\"{\\\"path\\\":\\\"preview\\\"}\",\"call_id\":\"e\"}");
    const char result_json[] = "{\"type\":\"function_call_output\",\"call_id\":\"e\",\"output\":\"done\"}";
    CHECK(chat_append_result(&chat, result_json, strlen(result_json), &preview));
    CHECK(chat_append_summary(&chat, "{}", 2));
    char id[32];
    snprintf(id, sizeof id, "%s", chat.id);
    chat_close(&chat);
    CHECK(run_tool("write", "{\"path\":\"preview\",\"content\":\"different\"}", &output));
    CHECK(chat_open(&chat, id));
    chat_close(&chat);
    CHECK(chat_open(&chat, id));
    size_t bytes = 0;
    const char *raw = chat_item(&chat, 1, &bytes);
    CHECK(bytes == strlen(result_json) && memcmp(raw, result_json, bytes) == 0);
    CHECK(!transcript_block(&chat, 1, &theme, &block, &scratch, &activity));
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(block.kind == BLOCK_EDIT);
    theme.tool_compact = true;
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    CHECK(contains(&scratch, "+1 -1") && !contains(&scratch, "foo ="));
    opened = activity.visible;
    activity.expanded = &opened;
    activity.expanded_count = 1;
    CHECK(transcript_block(&chat, 0, &theme, &block, &scratch, &activity));
    Rows diff_rows;
    rows_init(&diff_rows, 56);
    CHECK(transcript_layout(&block, &theme, &diff_rows));
    CHECK(diff_rows.count == 6);
    CHECK(row_is(&diff_rows, 0, " edit  preview  +1 -1"));
    CHECK(row_is(&diff_rows, 3, "    3 - foo = 1;"));
    CHECK(row_is(&diff_rows, 4, "    3 + foo = 42;"));
    CHECK(rows_at(&diff_rows, 3)[14].style.fg == theme.error);
    CHECK(rows_at(&diff_rows, 4)[14].style.fg == theme.success);
    CHECK(rows_at(&diff_rows, 4)[14].style.flags == STYLE_BOLD);
    CHECK(rows_at(&diff_rows, 4)[16].style.flags == 0);
    rows_free(&diff_rows);
    chat_close(&chat);
    buf_free(&preview);
    buf_free(&output);
    buf_free(&attach);

    // Words wrap at spaces inside the margins.
    Rows rows;
    rows_init(&rows, 17);
    const char prose[] = "one two three four five";
    Block answer = {BLOCK_ANSWER, prose, strlen(prose), 0, STATUS_NONE};
    CHECK(transcript_layout(&answer, &theme, &rows));
    CHECK(rows.count == 2);
    CHECK(row_is(&rows, 0, " one two three"));
    CHECK(row_is(&rows, 1, " four five"));

    // Markdown: a heading loses its hashes, a list item hangs, `code` and
    // **bold** lose their marks, code blocks keep their text.
    rows_clear(&rows, 24);
    const char markdown[] = "## Title\n\n- a list item that wraps\n\nuse `x` **now**\n```\nint x;\n```\n";
    Block styled = {BLOCK_ANSWER, markdown, strlen(markdown), 0, STATUS_NONE};
    CHECK(transcript_layout(&styled, &theme, &rows));
    CHECK(rows.count == 7);
    CHECK(row_is(&rows, 0, " Title"));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.accent && (rows_at(&rows, 0)[1].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 1, ""));
    CHECK(row_is(&rows, 2, " \xe2\x80\xa2 a list item that"));
    CHECK(row_is(&rows, 3, "   wraps"));
    CHECK(row_is(&rows, 5, " use x now"));
    CHECK(rows_at(&rows, 5)[5].style.fg == theme.code);
    CHECK((rows_at(&rows, 5)[7].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 6, " int x;"));
    CHECK(rows_at(&rows, 6)[1].style.fg == theme.code);

    rows_clear(&rows, 28);
    const char snippet[] = "```python\nprint(42) # hi\n```";
    Block code = {BLOCK_ANSWER, snippet, strlen(snippet), 0, STATUS_NONE};
    CHECK(transcript_layout(&code, &theme, &rows));
    CHECK(row_is(&rows, 0, " print(42) # hi      python"));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.accent);
    CHECK(rows_at(&rows, 0)[7].style.fg == theme.code);
    CHECK(rows_at(&rows, 0)[11].style.fg == theme.muted);

    // Tables: boxed, columns as wide as their cells, the header bold and
    // the delimiter row's alignment kept; markup inside cells styled.
    rows_clear(&rows, 40);
    const char table[] = "Before\n| Name | n |\n|:--|--:|\n| `a` | 1 |\n| **bee** | 22 |\nAfter";
    Block boxed = {BLOCK_ANSWER, table, strlen(table), 0, STATUS_NONE};
    CHECK(transcript_layout(&boxed, &theme, &rows));
    CHECK(rows.count == 8);
    CHECK(row_is(&rows, 0, " Before"));
    CHECK(row_is(&rows, 1, " \u250c\u2500\u2500\u2500\u2500\u2500\u2500\u252c\u2500\u2500\u2500\u2500\u2510"));
    CHECK(row_is(&rows, 2, " \u2502 Name \u2502  n \u2502"));
    CHECK((rows_at(&rows, 2)[3].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 3, " \u251c\u2500\u2500\u2500\u2500\u2500\u2500\u253c\u2500\u2500\u2500\u2500\u2524"));
    CHECK(row_is(&rows, 4, " \u2502 a    \u2502  1 \u2502"));
    CHECK(rows_at(&rows, 4)[3].style.fg == theme.code);
    CHECK(row_is(&rows, 5, " \u2502 bee  \u2502 22 \u2502"));
    CHECK((rows_at(&rows, 5)[3].style.flags & STYLE_BOLD) != 0);
    CHECK(row_is(&rows, 6, " \u2514\u2500\u2500\u2500\u2500\u2500\u2500\u2534\u2500\u2500\u2500\u2500\u2518"));
    CHECK(row_is(&rows, 7, " After"));
    // Too wide for the row: the widest column wraps its cells, and lines
    // part the rows.
    rows_clear(&rows, 17);
    const char wrapping[] = "| a | b |\n|---|---|\n| one two three | x |\n| y | z |";
    Block narrow = {BLOCK_ANSWER, wrapping, strlen(wrapping), 0, STATUS_NONE};
    CHECK(transcript_layout(&narrow, &theme, &rows));
    CHECK(rows.count == 8);
    CHECK(row_is(&rows, 1, " \u2502 a       \u2502 b \u2502"));
    CHECK(row_is(&rows, 3, " \u2502 one two \u2502 x \u2502"));
    CHECK(row_is(&rows, 4, " \u2502 three   \u2502   \u2502"));
    CHECK(row_is(&rows, 5, " \u251c\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u253c\u2500\u2500\u2500\u2524"));
    CHECK(row_is(&rows, 6, " \u2502 y       \u2502 z \u2502"));
    // Too narrow even for that, or not a table at all: the text as written.
    rows_clear(&rows, 12);
    CHECK(transcript_layout(&narrow, &theme, &rows));
    CHECK(row_is(&rows, 0, " | a | b |"));
    CHECK(row_is(&rows, 1, " |---|---|"));
    rows_clear(&rows, 40);
    const char lone[] = "| a | b |\nno delimiter";
    Block not_table = {BLOCK_ANSWER, lone, strlen(lone), 0, STATUS_NONE};
    CHECK(transcript_layout(&not_table, &theme, &rows));
    CHECK(rows.count == 2 && row_is(&rows, 0, " | a | b |"));

    // The user's message: the glyph, then the text on the panel, which
    // stops at the margins with a column of room inside its right side;
    // wide characters fit whole.
    rows_clear(&rows, 12);
    const char wide[] = "\xe4\xbd\xa0\xe5\xa5\xbd\xe4\xbd\xa0\xe5\xa5\xbd\xe4\xbd\xa0";
    Block mine = {BLOCK_USER, wide, strlen(wide), 0, STATUS_NONE};
    CHECK(transcript_layout(&mine, &theme, &rows));
    CHECK(rows.count == 2);
    CHECK(row_is(&rows, 0, " \xe2\x9d\xaf \xe4\xbd\xa0\xe5\xa5\xbd\xe4\xbd\xa0"));
    CHECK(row_is(&rows, 1, "   \xe5\xa5\xbd\xe4\xbd\xa0"));
    CHECK(rows_at(&rows, 1)[0].style.bg == theme.background && rows_at(&rows, 1)[1].style.bg == theme.panel);
    CHECK(rows_at(&rows, 1)[10].style.bg == theme.panel && rows_at(&rows, 1)[11].style.bg == theme.background);
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.user_glyph);

    // A word longer than a row is cut across rows, leaving no empty ones.
    rows_clear(&rows, 12);
    const char long_word[] = "x abcdefghijklmnopqrstuvwxyz";
    Block error = {BLOCK_ERROR, long_word, strlen(long_word), 0, STATUS_NONE};
    CHECK(transcript_layout(&error, &theme, &rows));
    CHECK(rows.count == 5);
    CHECK(row_is(&rows, 0, " ! x"));
    CHECK(row_is(&rows, 1, "   abcdefgh"));
    CHECK(row_is(&rows, 4, "   yz"));

    // A result keeps to one row, cut with an ellipsis, under the title.
    rows_clear(&rows, 12);
    const char long_result[] = "[exit code 1] and a long tail";
    Block result = {BLOCK_RESULT, long_result, strlen(long_result), 0, STATUS_NONE};
    CHECK(transcript_layout(&result, &theme, &rows));
    CHECK(rows.count == 1);
    CHECK(row_is(&rows, 0, "   [exit c\xe2\x80\xa6"));
    CHECK(rows_at(&rows, 0)[3].style.fg == theme.tool_text);

    // The done line, with its glyph.
    rows_clear(&rows, 30);
    const char done[] = "Worked for 3s";
    Block finished = {BLOCK_DONE, done, strlen(done), 0, STATUS_NONE};
    CHECK(transcript_layout(&finished, &theme, &rows));
    CHECK(row_is(&rows, 0, " \xe2\x9c\xbb Worked for 3s"));

    // The welcome: words beside the picture when they fit, else below.
    rows_clear(&rows, 30);
    const char *picture[] = {"ab", "cd"};
    const char *lines[] = {"x"};
    CHECK(transcript_welcome(&theme, picture, 2, "phi", lines, 1, (WelcomeFrame){.centring = 0}, &rows));
    CHECK(rows.count == 2);
    // The words stand clear of the widest picture, the five-column resting
    // one, so a narrower frame does not move them.
    CHECK(row_is(&rows, 0, " ab      phi"));
    CHECK(row_is(&rows, 1, " cd      x"));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.art_color && rows_at(&rows, 0)[9].style.fg == theme.accent);
    rows_clear(&rows, 8);
    const char *long_lines[] = {"a long line"};
    CHECK(transcript_welcome(&theme, picture, 2, "phi", long_lines, 1, (WelcomeFrame){.centring = 0}, &rows));
    CHECK(rows.count == 4);
    CHECK(row_is(&rows, 2, " phi"));
    CHECK(row_is(&rows, 3, " a long"));
    // Centred: the block of picture and words sits in the middle.
    rows_clear(&rows, 40);
    const char *mark[] = {"#"};
    CHECK(transcript_welcome(&theme, mark, 1, "", lines, 1, (WelcomeFrame){.centring = 1000}, &rows));
    CHECK(rows.count == 1);
    CHECK(row_is(&rows, 0, "               #       x"));
    // Halfway: halfway from the margin to the middle.
    rows_clear(&rows, 40);
    CHECK(transcript_welcome(&theme, mark, 1, "", lines, 1, (WelcomeFrame){.centring = 500}, &rows));
    CHECK(row_is(&rows, 0, "        #       x"));

    if (extensions_widget("blackhole", 9) != nullptr) {
        // The caption and disk keep their footprint until the last spark.
        theme.welcome_widget = extensions_widget("blackhole", 9);
        WelcomeFrame frame = {.centring = 1000, .available_rows = 24, .now_ms = 250};
        for (int width = 1; width <= 80; width++) {
            rows_clear(&rows, width);
            CHECK(transcript_welcome(&theme, nullptr, 0, "phi", lines, 1, frame, &rows));
            CHECK(rows.count <= frame.available_rows);
        }
        CHECK(rows.count == 19);
        frame.collapse = 920;
        rows_clear(&rows, 80);
        CHECK(transcript_welcome(&theme, nullptr, 0, "phi", lines, 1, frame, &rows));
        CHECK(rows.count == 19 && rows_at(&rows, 9)[36].codepoint == '*');
        theme.welcome_widget = nullptr;
    }

    // A custom look: your message on the panel, with soft edges and
    // the rail down every row; a mark after a call; the time at the right.
    Theme plain = builtin_theme();
    CHECK(plain.prompt_command == color_inherit);
    const char padded[] = "layout.margin 2\nglyph.user ┃\nglyph.tool \"\"\nglyph.ok ✓\nglyph.fail ✗\n"
                          "glyph.done \"\"\npanel.edges on\npanel.rail on\ndone.align right\n";
    Buf why;
    buf_init(&why, 1024);
    CHECK(theme_parse(&plain, padded, strlen(padded), &why));
    buf_free(&why);
    rows_clear(&rows, 12);
    const char hello[] = "hello there";
    Block yours = {BLOCK_USER, hello, strlen(hello), 0, STATUS_NONE};
    CHECK(transcript_layout(&yours, &plain, &rows));
    CHECK(rows.count == 4);
    CHECK(row_is(&rows, 0, "  \xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84\xe2\x96\x84"
                           "\xe2\x96\x84"));
    CHECK(row_is(&rows, 1, "  \xe2\x94\x83 hello"));
    CHECK(row_is(&rows, 2, "  \xe2\x94\x83 there"));
    CHECK(row_is(&rows, 3, "  \xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80\xe2\x96\x80"
                           "\xe2\x96\x80"));
    CHECK(rows_at(&rows, 1)[1].style.bg == plain.background && rows_at(&rows, 1)[2].style.bg == plain.panel);
    CHECK(rows_at(&rows, 1)[9].style.bg == plain.panel && rows_at(&rows, 1)[10].style.bg == plain.background);
    CHECK(rows_at(&rows, 0)[2].style.fg == plain.panel);

    rows_clear(&rows, 30);
    const char title[] = "bash  make";
    Block worked = {BLOCK_CALL, title, strlen(title), 0, STATUS_OK};
    CHECK(transcript_layout(&worked, &plain, &rows));
    CHECK(row_is(&rows, 0, "  bash  make               \xe2\x9c\x93"));
    CHECK(rows_at(&rows, 0)[27].style.fg == plain.success);
    rows_clear(&rows, 30);
    Block failed = {BLOCK_CALL, title, strlen(title), 0, STATUS_FAILED};
    CHECK(transcript_layout(&failed, &plain, &rows));
    CHECK(rows_at(&rows, 0)[27].codepoint == 0x2717 && rows_at(&rows, 0)[27].style.fg == plain.error);

    // A tool glyph takes the colour of how the call went.
    rows_clear(&rows, 30);
    CHECK(transcript_layout(&worked, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].codepoint == 0x203a && rows_at(&rows, 0)[1].style.fg == theme.success);
    rows_clear(&rows, 30);
    CHECK(transcript_layout(&failed, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.error);
    rows_clear(&rows, 30);
    Block running = {BLOCK_CALL, title, strlen(title), 0, STATUS_NONE};
    CHECK(transcript_layout(&running, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].style.fg == theme.tool);

    rows_clear(&rows, 20);
    const char took[] = "12s";
    Block timing = {BLOCK_DONE, took, strlen(took), 0, STATUS_NONE};
    CHECK(transcript_layout(&timing, &plain, &rows));
    CHECK(row_is(&rows, 0, "               12s"));
    plain.margin = 8;
    for (int width = 1; width <= 20; width++) {
        rows_clear(&rows, width);
        CHECK(transcript_layout(&worked, &plain, &rows));
        CHECK(transcript_layout(&result, &plain, &rows));
        CHECK(rows.count <= 3);
    }
    theme_free(&plain);

    rows_free(&rows);
    buf_free(&scratch);
    theme_free(&theme);
}
