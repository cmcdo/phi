#include "test.h"
#include "transcript.h"
#include "motion.h"

static bool text_equals(const Theme *theme, ThemeText text, const char *expected)
{
    const char *actual = theme_text(theme, text);
    if (strcmp(actual, expected) != 0) {
        fprintf(stderr, "  theme text is \"%s\"; expected \"%s\"\n", actual, expected);
        return false;
    }
    return true;
}

// A theme file that must be refused, with a reason that says expected.
static bool theme_refuses(const char *text, const char *expected)
{
    Theme theme = builtin_theme();
    Buf reason;
    buf_init(&reason, 1024);
    bool refused = !theme_parse(&theme, text, strlen(text), &reason);
    bool explained = contains(&reason, expected);
    if (!refused || !explained) {
        fprintf(stderr, "  theme \"%s\" gave \"%s\"\n", text, reason.data);
    }
    buf_free(&reason);
    theme_free(&theme);
    return refused && explained;
}

void test_theme(void)
{
    Theme theme = builtin_theme();
    CHECK(theme.accent == 0xefad86 && theme.background == 0x161918);
    CHECK(text_equals(&theme, theme.glyph_prompt, "❯"));
    CHECK(text_equals(&theme, theme.glyph_reply, "●"));
    CHECK(theme.margin == 1 && theme.gap == 1 && theme.anchor == ANCHOR_BOTTOM);
    CHECK(theme.prompt_border == BORDER_BOTH && theme.footer_mode == MODE_STYLE_PLAIN && theme.footer_gap == 0);
    CHECK(theme.user_panel && !theme.prompt_panel && !theme.panel_edges && !theme.panel_rail);
    CHECK(theme.done_align == ALIGN_LEFT && theme.done_words.count == 0 && !theme.thinking);
    CHECK(theme.spinner_words.count == 0 && theme.welcome && theme.art_rows == 0 && theme.blink_rows == 0);

    // A theme file changes only what it names; a list it names starts over.
    Buf reason;
    buf_init(&reason, 1024);
    const char mine[] = "# mine\n"
                        "\n"
                        "accent  #102030\n"
                        "  text default  \n"
                        "glyph.user \" > \"\n"
                        "welcome.title \"say \\\"hi\\\" \\\\\"\n"
                        "spinner.word Baking\n"
                        "spinner.word Brewing\n"
                        "tool.title.bash \"$ {detail}\"\n"
                        "tool.hide_output read\n"
                        "layout.anchor top\n"
                        "prompt.border both\n"
                        "footer.mode badge\n"
                        "thinking off\n";
    CHECK(theme_parse(&theme, mine, strlen(mine), &reason));
    CHECK(theme.accent == 0x102030 && theme.text == color_default && theme.error == 0xff9189);
    CHECK(text_equals(&theme, theme.glyph_user, " > "));
    CHECK(text_equals(&theme, theme.welcome_title, "say \"hi\" \\"));
    CHECK(theme.spinner_words.count == 2);
    CHECK(text_equals(&theme, theme.spinner_words.items[1], "Brewing"));
    CHECK(text_equals(&theme, theme_tool_title(&theme, "bash"), "$ {detail}"));
    CHECK(text_equals(&theme, theme_tool_title(&theme, "read"), "{Name}  {detail}"));
    CHECK(theme_hides_output(&theme, "read") && !theme_hides_output(&theme, "bash"));
    CHECK(theme.anchor == ANCHOR_TOP && theme.prompt_border == BORDER_BOTH);
    CHECK(theme.footer_mode == MODE_STYLE_BADGE && !theme.thinking);

    // Gestures: frames of rows, played at an interval.
    const char moving[] = "welcome.gesture 100\n"
                          "welcome.frame\n"
                          "welcome.row a\n"
                          "welcome.row b\n"
                          "welcome.frame\n"
                          "welcome.row c\n"
                          "welcome.intro 1\n";
    CHECK(theme_parse(&theme, moving, strlen(moving), &reason));
    CHECK(theme.gesture_count == 1 && theme.frame_count == 2 && theme.frame_row_count == 3);
    CHECK(theme.gestures[0].interval_ms == 100 && theme.gestures[0].frame_count == 2);
    CHECK(theme.frames[1].first_row == 2 && theme.frames[1].row_count == 1 && theme.intro_count == 1);
    buf_free(&reason);
    theme_free(&theme);

    CHECK(theme_refuses("accent #102030\nnope 1\n", "line 2: there is no setting named nope"));
    CHECK(theme_refuses("accent #102030\naccent #102030\n", "line 2: accent is set twice"));
    CHECK(theme_refuses("tool #12345\n", "line 1: #12345 is not #rrggbb, 0–255 or default"));
    CHECK(theme_refuses("tool #123456 #654321\n", "is not #rrggbb, 0–255 or default"));
    CHECK(theme_refuses("footer.left \"{mode} {colour}\"\n", "there is no {colour} here"));
    CHECK(theme_refuses("tool.title \"{model}\"\n", "there is no {model} here"));
    CHECK(theme_refuses("footer.left \"{mode\"\n", "a { has no closing }"));
    CHECK(theme_refuses("layout.gap 3\n", "layout.gap is a whole number from 0 to 2"));
    CHECK(theme_refuses("layout.anchor middle\n", "middle is not a choice for layout.anchor"));
    CHECK(theme_refuses("thinking yes\n", "thinking is on or off"));
    CHECK(theme_refuses("glyph.user \"abc\n", "the quote is not closed"));
    CHECK(theme_refuses("glyph.user abcde\n", "a glyph is at most 4 columns wide"));
    CHECK(theme_refuses("glyph.user \"a\tb\"\n", "control character"));
    CHECK(theme_refuses("welcome.row x\n", "welcome.row comes after a welcome.frame"));
    CHECK(theme_refuses("welcome.gesture 100\nwelcome.intro 2\nwelcome.frame\nwelcome.row x\n",
                        "welcome.intro names gesture 2, but there are 1"));
    CHECK(theme_refuses("welcome.gesture 100\n", "gesture 1 has no frames"));

    Buf expanded;
    buf_init(&expanded, 1024);
    TemplateVariable variables[] = {{"a", "1"}, {"b", "two"}};
    CHECK(template_expand("{a}-{b}-{zz}.", variables, 2, &expanded));
    CHECK(text_is(&expanded, "1-two-."));
    buf_free(&expanded);
}

// Exercise optional motion effects independently of the selected theme.
void test_theme_effects(void)
{
    Theme theme = builtin_theme();
    Buf reason;
    buf_init(&reason, 1024);
    const char effects[] = "spinner.interval 70\nspinner.pulse #fff4d5\n"
                           "welcome.glint #f6e3b8\n"
                           "welcome.art \"    x  \"\nwelcome.art \"  xxx  \"\nwelcome.art xxxxxxx\n"
                           "welcome.art \"  xxx  \"\nwelcome.art \"  x    \"\n"
                           "welcome.blink a\nwelcome.blink b\nwelcome.blink c\nwelcome.blink d\nwelcome.blink e\n";
    CHECK(theme_parse(&theme, effects, strlen(effects), &reason));
    buf_free(&reason);
    CHECK(strcmp(spinner_dots(0), ".  ") == 0);
    CHECK(strcmp(spinner_dots(140), ".. ") == 0);
    CHECK(strcmp(spinner_dots(280), "...") == 0);
    CHECK(strcmp(spinner_dots(420), ".  ") == 0);
    CHECK(strcmp(spinner_dots(-280), ".  ") == 0);
    // The bold crest crosses Thinking from left to right. Only the two
    // neighbours share it in the half-step between letters.
    Style ink = {.fg = theme.spinner};
    for (int i = 0; i < 8; i++) {
        int at = 140 + 70 * i;
        for (int j = 0; j < 8; j++) {
            Style letter = spinner_letter(&theme, at, 8, j, ink);
            CHECK((letter.flags == STYLE_BOLD) == (j == i));
            CHECK((letter.fg == theme.spinner_pulse) == (j == i));
            Style between = spinner_letter(&theme, at + 35, 8, j, ink);
            CHECK((between.flags == STYLE_BOLD) == (j == i || j == i + 1));
        }
    }
    CHECK(spinner_next_ms(&theme, 140) == 175);
    CHECK(spinner_letter(&theme, 140, 8, 1, ink).fg > ink.fg);
    CHECK(spinner_letter(&theme, 140, 8, 4, ink).fg == ink.fg);
    CHECK(theme.glint == 0xf6e3b8);
    Mascot mascot;
    mascot_start(&mascot, &theme, 0, 7);
    CHECK(!mascot_step(&mascot, &theme, 399) && !mascot_glint_row(&mascot));
    const int stem[] = {4, 3, 3, 3, 2};
    const char *art[theme_max_art_rows];
    Rows rows;
    rows_init(&rows, 40);
    for (int i = 0; i < 5; i++) {
        CHECK(mascot_step(&mascot, &theme, 400 + i * 80));
        CHECK(mascot_rows(&mascot, &theme, art, theme_max_art_rows) == 5);
        WelcomeFrame frame = {.glint_row = mascot_glint_row(&mascot)};
        rows_clear(&rows, 40);
        CHECK(transcript_welcome(&theme, art, 5, "", nullptr, 0, frame, &rows));
        for (int y = 0; y < 5; y++) {
            for (int x = 0; x < 7; x++) {
                bool lit = rows_at(&rows, y)[theme.margin + x].style.fg == theme.glint;
                CHECK(lit == (y == i && x == stem[i]));
            }
        }
    }
    rows_free(&rows);
    CHECK(mascot_step(&mascot, &theme, 800) && !mascot_glint_row(&mascot));
    for (int turn = 0; turn < 3; turn++) {
        CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
        CHECK(mascot.blinking || mascot.gesture >= 0);
        while (mascot.blinking || mascot.gesture >= 0) {
            CHECK(!mascot_glint_row(&mascot));
            CHECK(mascot_rows(&mascot, &theme, art, theme_max_art_rows) == 5);
            CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
        }
    }
    CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
    CHECK(mascot_glint_row(&mascot) == 1 && !mascot.blinking && mascot.gesture < 0);
    theme_free(&theme);
}

void test_motion(void)
{
    Theme theme = builtin_theme();
    char frame[8];
    spinner_frame(&theme, 0, frame, sizeof frame);
    CHECK(strcmp(frame, "\xe2\xa0\x8b") == 0);
    spinner_frame(&theme, 85, frame, sizeof frame);
    CHECK(strcmp(frame, "\xe2\xa0\x99") == 0);
    // Ten frames of 80 ms: 800 ms is the first again.
    spinner_frame(&theme, 805, frame, sizeof frame);
    CHECK(strcmp(frame, "\xe2\xa0\x8b") == 0);
    CHECK(spinner_next_ms(&theme, 85) == 160);
    CHECK(spinner_next_ms(&theme, 990) == 1000);
    CHECK(spinner_shimmer_position(&theme, 0, 5) == -2);
    CHECK(spinner_letter(&theme, 1200, 8, 2, (Style){.fg = theme.spinner}).fg == theme.spinner);

    Buf reason;
    buf_init(&reason, 1024);
    const char words[] = "spinner.word A\nspinner.word B\nspinner.rotate 2\n";
    CHECK(theme_parse(&theme, words, strlen(words), &reason));
    CHECK(strcmp(spinner_word(&theme, 0, 0), "A") == 0);
    CHECK(strcmp(spinner_word(&theme, 2500, 0), "B") == 0);
    CHECK(strcmp(spinner_word(&theme, 2500, 1), "A") == 0);

    // The intro plays its gesture frame by frame, then the picture rests.
    const char moving[] = "welcome.art r\n"
                          "welcome.gesture 100\n"
                          "welcome.frame\n"
                          "welcome.row a\n"
                          "welcome.frame\n"
                          "welcome.row c\n"
                          "welcome.intro 1\n";
    CHECK(theme_parse(&theme, moving, strlen(moving), &reason));
    Mascot mascot;
    mascot_start(&mascot, &theme, 0, 7);
    const char *rows[theme_max_art_rows];
    CHECK(mascot_rows(&mascot, &theme, rows, theme_max_art_rows) == 1 && strcmp(rows[0], "a") == 0);
    CHECK(!mascot_step(&mascot, &theme, 50));
    CHECK(mascot_step(&mascot, &theme, 100));
    CHECK(mascot_rows(&mascot, &theme, rows, theme_max_art_rows) == 1 && strcmp(rows[0], "c") == 0);
    CHECK(mascot_step(&mascot, &theme, 200));
    CHECK(mascot_rows(&mascot, &theme, rows, theme_max_art_rows) == 1 && strcmp(rows[0], "r") == 0);
    CHECK(mascot.next_ms >= 200 + 2500);
    // After the rest, a blink or a gesture.
    CHECK(mascot_step(&mascot, &theme, mascot.next_ms));
    CHECK(mascot.blinking || mascot.gesture == 0);
    buf_free(&reason);
    theme_free(&theme);

    bool in_range = true;
    for (int row = 0; row < 20; row++) {
        for (int column = 0; column < 80; column++) {
            int rank = dissolve_rank(row, column);
            in_range = in_range && rank >= 0 && rank < 1000;
        }
    }
    CHECK(in_range);
}

void test_palette(void)
{
    Theme theme = builtin_theme();
    Buf reason;
    buf_init(&reason, 1024);
    const char palette[] = "glyph.reply \"\"\n"
                           "syntax_keyword 0\nsyntax_function 255\nsyntax_number #112233\n"
                           "syntax_string #abcdef\nsyntax_operator 42\nsyntax_comment 246\n"
                           "inline_code default\ninline_code_background default\n"
                           "diff_added 10\ndiff_removed 9\ndiff_context 7\n"
                           "diff_added_background #123456\ndiff_removed_background #654321\n"
                           "tool_summary 13\ntool_background 17\nuser_background #282e2c\n";
    CHECK(theme_parse(&theme, palette, strlen(palette), &reason));
    // An explicit colour, even one identical to the original panel, stays
    // pinned. Unset roles follow subsequent phi.config overrides.
    const char overlay[] = "panel #f0f0f0\nmuted #777777\n";
    CHECK(theme_parse(&theme, overlay, strlen(overlay), &reason));
    CHECK(theme_color(theme.user_background, theme.panel) == 0x282e2c);
    CHECK(theme_color(theme.prompt_background, theme.panel) == 0xf0f0f0);
    CHECK(theme_color(theme.code_label, theme.muted) == 0x777777);
    CHECK(theme_refuses("syntax_number 256\n", "0–255"));
    CHECK(theme_refuses("tool_background -1\n", "0–255"));
    Rows rows;
    rows_init(&rows, 48);
    const char sample[] = "`x`\n```c\nif(f(2)==\"a\") // hi\n```\n```diff\n-old\n+new\n same\n```";
    Block answer = {BLOCK_ANSWER, sample, strlen(sample), 0, STATUS_NONE};
    CHECK(transcript_layout(&answer, &theme, &rows));
    CHECK(rows.count == 5);
    CHECK(rows_at(&rows, 0)[1].style.fg == color_default && rows_at(&rows, 0)[1].style.bg == color_default);
    Cell *line = rows_at(&rows, 1);
    CHECK(line[1].style.fg == color_indexed && line[4].style.fg == color_indexed + 255);
    CHECK(line[6].style.fg == 0x112233 && line[8].style.fg == color_indexed + 42);
    CHECK(line[10].style.fg == 0xabcdef && line[15].style.fg == color_indexed + 246);
    CHECK(rows_at(&rows, 2)[1].style.fg == color_indexed + 9 && rows_at(&rows, 2)[20].style.bg == 0x654321);
    CHECK(rows_at(&rows, 3)[1].style.fg == color_indexed + 10 && rows_at(&rows, 3)[20].style.bg == 0x123456);
    CHECK(rows_at(&rows, 4)[1].style.fg == color_indexed + 7);
    rows_clear(&rows, 32);
    const char edit[] = "Edit  demo\n+1 -1\n-2 old\n+2 new\n";
    Block changes = {BLOCK_EDIT, edit, strlen(edit), 0, STATUS_OK};
    CHECK(transcript_layout(&changes, &theme, &rows));
    CHECK(rows_at(&rows, 0)[1].style.bg == color_indexed + 17);
    CHECK(rows_at(&rows, 1)[30].style.bg == 0x654321 && rows_at(&rows, 2)[30].style.bg == 0x123456);
    CHECK(rows_at(&rows, 1)[0].style.bg == theme.background && rows_at(&rows, 2)[31].style.bg == theme.background);
    rows_clear(&rows, 32);
    Block group = {BLOCK_TOOL_SUMMARY, "Read 2 files", 12, 0, STATUS_NONE};
    CHECK(transcript_layout(&group, &theme, &rows));
    CHECK(rows_at(&rows, 0)[4].style.fg == color_indexed + 13 && rows_at(&rows, 0)[4].style.bg == color_indexed + 17);
    rows_free(&rows);
    buf_free(&reason);
    theme_free(&theme);
}

void test_layout_theme(void)
{
    Theme theme = builtin_theme();
    CHECK(theme.scroll_lines == 3 && theme.header_left.length == 0);
    CHECK(transcript_gap(&theme, BLOCK_TOOL_SUMMARY, BLOCK_EDIT) == theme.gap);
    Buf reason;
    buf_init(&reason, 1024);
    const char settings[] = "transcript.max_width 20\nuser.padding 2\nuser.padding_y 1\n"
                            "glyph.user \"\"\ntool.spacing 2\nscroll.lines 7\nheader.left {path}\n";
    CHECK(theme_parse(&theme, settings, strlen(settings), &reason));
    CHECK(theme.scroll_lines == 7 && text_equals(&theme, theme.header_left, "{path}"));
    CHECK(transcript_gap(&theme, BLOCK_TOOL_SUMMARY, BLOCK_EDIT) == 2);
    CHECK(transcript_gap(&theme, BLOCK_RESULT, BLOCK_CALL) == 2);
    CHECK(transcript_gap(&theme, BLOCK_CALL, BLOCK_RESULT) == 0);
    CHECK(transcript_margin(&theme, 40) == 10 && transcript_margin(&theme, 12) == theme.margin);
    Rows rows;
    rows_init(&rows, 40);
    Block user = {BLOCK_USER, "hi", 2, 0, STATUS_NONE};
    CHECK(transcript_layout(&user, &theme, &rows));
    CHECK(rows.count == 3);
    CHECK(rows_at(&rows, 1)[12].codepoint == 'h');
    for (int i = 0; i < rows.count; i++) {
        CHECK(rows_at(&rows, i)[9].style.bg == theme.background);
        CHECK(rows_at(&rows, i)[10].style.bg == theme.panel);
        CHECK(rows_at(&rows, i)[29].style.bg == theme.panel);
        CHECK(rows_at(&rows, i)[30].style.bg == theme.background);
    }
    rows_free(&rows);
    buf_free(&reason);
    theme_free(&theme);
    CHECK(theme_refuses("header.left {unknown}\n", "there is no {unknown}"));
    CHECK(theme_refuses("board.gap 3\n", "from 0 to 2"));
    CHECK(theme_refuses("prompt.max_percent 100\n", "from 0 to 90"));
}
