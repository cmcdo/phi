#include "test.h"
#include "ui_internal.h"

// Drive the real event and layout path without a terminal or a runner.
void test_ui_frame(void)
{
    Ui *ui = malloc(sizeof *ui);
    CHECK(ui != nullptr);
    if (!ui) return;
    bool ready = ui_allocate(ui) && theme_builtin(&ui->theme) && screen_resize(&ui->screen, 24, 80);
    CHECK(ready);
    if (ready) {
        ui->welcome_gone = true;
        ui->theme.spinner_fragments = true;
        ui->theme.spinner_summaries = true;
        ui_begin_turn(ui, monotonic_ms());
        ui->turn.working = true;
        const char line[] = "{\"kind\":\"reasoning\",\"text\":\"**Checking routes**\",\"detail\":\"\","
                            "\"input\":0,\"cached\":0,\"output\":0}";
        ui_on_event_line(ui, line, strlen(line));
        CHECK(!strcmp(ui->fragment, "Checking routes"));
        ui_draw(ui);
        CHECK(ui->view_rows > 0 && ui->collected.count > 0);
        // A response boundary keeps the summary; a new turn clears it.
        ui_clear_response(ui);
        CHECK(!ui->stream_reasoning.length && !strcmp(ui->fragment, "Checking routes"));
        ui_begin_turn(ui, monotonic_ms());
        CHECK(!ui->fragment[0]);
        ui->turn.working = false;
        ui_draw(ui);
        CHECK(screen_render(&ui->screen, &ui->frame) && ui->frame.length);
        buf_clear(&ui->frame);
        ui_draw(ui);
        CHECK(screen_render(&ui->screen, &ui->frame) && !ui->frame.length);
    }
    if (ready && chat_create(&ui->chat, test_directory, "m", "low", "i", "[]", false)) {
        ui->has_chat = true;
        for (int i = 0; i < 40; i++) {
            add_item(&ui->chat, "{\"role\":\"assistant\",\"content\":\"line\"}");
        }
        ui_draw(ui);
        // The final answer sits one blank row above the prompt border.
        bool blank = true, answer = false;
        for (int x = 0; x < ui->collected.width; x++) {
            if (rows_at(&ui->collected, 0)[x].codepoint != ' ') blank = false;
            if (rows_at(&ui->collected, 1)[x].codepoint == 'l') answer = true;
        }
        CHECK(blank && answer);
        ui->scroll = 10;
        ui_draw(ui);
        size_t anchor = ui->anchor_item;
        int scroll = ui->scroll;
        CHECK(scroll == 10 && anchor > 0);
        // The rebuild spinner is present only on the outgoing side of exec.
        ui->build_pid = 1;
        ui->build_started_ms = monotonic_ms();
        ui_draw(ui);
        CHECK(ui->scroll > scroll && ui_save_scroll(ui, false));
        ui->build_pid = -1;
        ui->scroll = ui->anchor_rows = ui->keep_rows = 0;
        rows_clear(&ui->collected, 1);
        ui_restore_scroll(ui);
        ui_draw(ui);
        CHECK(ui->scroll == scroll && ui->anchor_item == anchor);
        // Sending resets scroll before the reply can request a restart.
        ui->turn.before_send = ui_scroll_position(ui);
        ui->scroll = 0;
        add_item(&ui->chat, "{\"role\":\"assistant\",\"content\":\"new reply\"}");
        ui_draw(ui);
        CHECK(ui_save_scroll(ui, true));
        ui_restore_scroll(ui);
        ui_draw(ui);
        CHECK(ui->anchor_item == anchor && ui->scroll > scroll);
        ui->scroll = 0;
        ui_restore_scroll(ui);
        CHECK(ui->scroll == 0);
    } else {
        CHECK(false);
    }
    ui_free(ui);
    free(ui);
}

void test_screen(void)
{
    Screen screen;
    screen_init(&screen);
    CHECK(screen_resize(&screen, 3, 10));
    Style plain = {color_default, color_default, 0};
    Style red = {0xff0000, color_default, STYLE_BOLD};
    Buf out;
    buf_init(&out, 1 << 20);
    CHECK(screen_text(&screen, 1, 2, 10, "hi", 2, red) == 4);
    CHECK(screen_render(&screen, &out));
    CHECK(!contains(&out, "\x1b[2J"));
    CHECK(contains(&out, "\x1b[1;1H") && contains(&out, "\x1b[3;1H"));
    CHECK(contains(&out, "\x1b[0;1;38;2;255;0;0;49mhi"));
    // Nothing changed: no cell is written again.
    buf_clear(&out);
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 1, 2, 10, "hi", 2, red) == 4);
    CHECK(screen_render(&screen, &out));
    CHECK(out.length == 0);
    // Cursor-only updates still reach the terminal, exactly once.
    screen_set_cursor(&screen, 1, 2, CURSOR_BAR);
    CHECK(screen_render(&screen, &out) && contains(&out, "\x1b[2;3H\x1b[6 q\x1b[?25h"));
    buf_clear(&out);
    CHECK(screen_render(&screen, &out) && !out.length);
    screen_set_cursor(&screen, 1, 3, CURSOR_BAR);
    CHECK(screen_render(&screen, &out) && contains(&out, "\x1b[2;4H"));
    buf_clear(&out);
    screen_set_cursor(&screen, 1, 3, CURSOR_BLOCK);
    CHECK(screen_render(&screen, &out) && contains(&out, "\x1b[2 q"));
    buf_clear(&out);
    screen_set_cursor(&screen, 1, 3, CURSOR_HIDDEN);
    CHECK(screen_render(&screen, &out) && contains(&out, "\x1b[?25l") && !contains(&out, "\x1b[?25h"));
    buf_clear(&out);
    screen_set_cursor(&screen, 0, 0, CURSOR_HIDDEN);
    CHECK(screen_render(&screen, &out) && !out.length);
    screen_invalidate(&screen);
    CHECK(screen_render(&screen, &out) && contains(&out, "hi"));
    // One cell changed: only that row is touched, from that cell.
    buf_clear(&out);
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 1, 2, 10, "ho", 2, red) == 4);
    CHECK(screen_render(&screen, &out));
    CHECK(contains(&out, "\x1b[2;4H") && contains(&out, "mo") && !contains(&out, "mh"));
    buf_clear(&out);
    Style indexed = {color_indexed + 255, color_indexed, 0};
    CHECK(screen_text(&screen, 0, 0, 10, "abc", 3, indexed) == 3);
    CHECK(screen_render(&screen, &out) && contains(&out, ";38;5;255;48;5;0mabc"));
    // A wide character never goes half off the end.
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 0, 8, 10, "\xe4\xbd\xa0\xe5\xa5\xbd", 6, plain) == 10);
    CHECK(screen_text(&screen, 0, 9, 10, "\xe4\xbd\xa0", 3, plain) == 9);
    // Recolour two glyphs without reprinting the untouched cells between them.
    screen_clear(&screen, plain);
    CHECK(screen_text(&screen, 0, 0, 10, "apersistz", 9, plain) == 9);
    buf_clear(&out);
    CHECK(screen_render(&screen, &out));
    CHECK(screen_text(&screen, 0, 0, 10, "a", 1, red) == 1);
    Style blue = red;
    blue.fg = 0x526dff;
    CHECK(screen_text(&screen, 0, 8, 10, "z", 1, blue) == 9);
    buf_clear(&out);
    CHECK(screen_render(&screen, &out));
    CHECK(!contains(&out, "persist") && contains(&out, "\x1b[1;9H\x1b[38;2;82;109;255mz"));
    buf_clear(&out);
    CHECK(screen_render(&screen, &out));
    CHECK(!contains(&out, ";1H"));
    buf_free(&out);
    screen_free(&screen);
}
