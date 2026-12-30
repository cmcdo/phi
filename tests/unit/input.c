#include "test.h"
#include "motion.h"
#include "transcript.h"
#include "bindings.h"
#include "board.h"
#include "complete.h"
#include "editor.h"
#include "extensions.h"
#include "keys.h"
#include "models.h"
#include "rc.h"
#include "tools.h"

#include <sys/stat.h>
#include <unistd.h>

// ---- keys ---------------------------------------------------------------

typedef struct {
    Key keys[32];
    int count;
    // Pasted text is only valid during the callback, so it is copied here.
    const KeyDecoder *decoder;
    char paste[64];
} KeyLog;

static bool log_key(void *context, const Key *key)
{
    KeyLog *log = context;
    if (key->kind == KEY_PASTE) {
        snprintf(log->paste, sizeof log->paste, "%s", log->decoder->paste.data);
    }
    if (log->count < 32) {
        log->keys[log->count] = *key;
        log->count++;
    }
    return true;
}

void test_keys(void)
{
    KeyDecoder decoder;
    keys_init(&decoder);
    KeyLog log = {0};
    log.decoder = &decoder;
    // Characters, Enter, Ctrl-letters, Backspace, and UTF-8 split in two.
    const char typed[] = "a\r\x03\x7f\xc3";
    CHECK(keys_feed(&decoder, typed, strlen(typed), log_key, &log));
    CHECK(log.count == 4);
    CHECK(log.keys[0].kind == KEY_CHARACTER && log.keys[0].codepoint == 'a');
    CHECK(log.keys[1].kind == KEY_ENTER);
    CHECK(log.keys[2].kind == KEY_CONTROL && log.keys[2].letter == 'c');
    CHECK(log.keys[3].kind == KEY_BACKSPACE);
    CHECK(keys_feed(&decoder, "\xa9", 1, log_key, &log));
    CHECK(log.count == 5 && log.keys[4].kind == KEY_CHARACTER && log.keys[4].codepoint == 0xe9);

    log.count = 0;
    const char modified[] = "\x1b[13;2u\x1b[27;2;13~\x1b[27u\x1b[99;5u\x1b[13u";
    CHECK(keys_feed(&decoder, modified, strlen(modified), log_key, &log));
    CHECK(log.count == 5);
    CHECK(log.keys[0].kind == KEY_CONTROL && log.keys[0].letter == 'j');
    CHECK(log.keys[1].kind == KEY_CONTROL && log.keys[1].letter == 'j');
    CHECK(log.keys[2].kind == KEY_ESCAPE);
    CHECK(log.keys[3].kind == KEY_CONTROL && log.keys[3].letter == 'c');
    CHECK(log.keys[4].kind == KEY_ENTER);

    // Shift-Space is a space even with Num Lock; Ctrl-Space stays distinct.
    log.count = 0;
    const char spaces[] = "\x1b[32;2u\x1b[32;130u\x1b[27;2;32~\x1b[32;5u";
    CHECK(keys_feed(&decoder, spaces, strlen(spaces), log_key, &log));
    CHECK(log.count == 3);
    for (size_t i = 0; i < 3; i++) {
        CHECK(log.keys[i].kind == KEY_CHARACTER && log.keys[i].codepoint == ' ');
    }

    // Arrows whole and split; a lone Esc waits, then is flushed.
    log.count = 0;
    const char arrows[] = "\x1b[A\x1b[1;3C\x1b[5~\x1bOB";
    CHECK(keys_feed(&decoder, arrows, strlen(arrows), log_key, &log));
    CHECK(log.count == 4);
    CHECK(log.keys[0].kind == KEY_UP && !log.keys[0].alt);
    CHECK(log.keys[1].kind == KEY_RIGHT && log.keys[1].alt);
    CHECK(log.keys[2].kind == KEY_PAGE_UP);
    CHECK(log.keys[3].kind == KEY_DOWN);
    // Wheel and left press, drag and release, split or whole.
    log.count = 0;
    const char mouse[] = "\x1b[<64;10;5M\x1b[<0;3;4M\x1b[<0;3;4m\x1b[<32;4;4M\x1b[<81;1;1M\x1b[<";
    CHECK(keys_feed(&decoder, mouse, strlen(mouse), log_key, &log));
    CHECK(keys_feed(&decoder, "65;2;2M", 7, log_key, &log));
    CHECK(log.count == 6);
    CHECK(log.keys[0].kind == KEY_WHEEL_UP && log.keys[1].kind == KEY_CLICK && log.keys[1].row == 3);
    CHECK(log.keys[2].kind == KEY_RELEASE && log.keys[2].column == 2);
    CHECK(log.keys[3].kind == KEY_DRAG && log.keys[3].column == 3);
    CHECK(log.keys[4].kind == KEY_WHEEL_DOWN && log.keys[5].kind == KEY_WHEEL_DOWN);
    const char hover[] = "\x1b[<35;12;7M";
    CHECK(keys_feed(&decoder, hover, strlen(hover), log_key, &log));
    CHECK(log.count == 7 && log.keys[6].kind == KEY_HOVER && log.keys[6].row == 6 && log.keys[6].column == 11);
    const char mouse_modified[] = "\x1b[<16;12;7m\x1b[<39;12;7M";
    CHECK(keys_feed(&decoder, mouse_modified, strlen(mouse_modified), log_key, &log));
    CHECK(log.count == 9 && log.keys[7].kind == KEY_RELEASE && log.keys[8].kind == KEY_HOVER);
    log.count = 0;
    CHECK(keys_feed(&decoder, "\x1b", 1, log_key, &log));
    CHECK(log.count == 0 && keys_pending_escape(&decoder));
    CHECK(keys_feed(&decoder, "[", 1, log_key, &log));
    CHECK(keys_feed(&decoder, "D", 1, log_key, &log));
    CHECK(log.count == 1 && log.keys[0].kind == KEY_LEFT);
    log.count = 0;
    CHECK(keys_feed(&decoder, "\x1b", 1, log_key, &log));
    CHECK(keys_flush_escape(&decoder, log_key, &log));
    CHECK(log.count == 1 && log.keys[0].kind == KEY_ESCAPE);

    // Esc then a key in one read is Esc, then the key (Vim), not Alt.
    log.count = 0;
    const char escape_then_k[] = "\x1bk\x1b\x15";
    CHECK(keys_feed(&decoder, escape_then_k, strlen(escape_then_k), log_key, &log));
    CHECK(log.count == 4);
    CHECK(log.keys[0].kind == KEY_ESCAPE && log.keys[1].kind == KEY_CHARACTER && log.keys[1].codepoint == 'k');
    CHECK(log.keys[2].kind == KEY_ESCAPE && log.keys[3].kind == KEY_CONTROL && log.keys[3].letter == 'u');

    // A bracketed paste arrives as one event, split anywhere, Esc and all.
    log.count = 0;
    const char paste[] = "\x1b[200~line one\r\x1b[Ax\x1b[201~z";
    size_t paste_length = strlen(paste);
    for (size_t i = 0; i < paste_length; i++) {
        CHECK(keys_feed(&decoder, paste + i, 1, log_key, &log));
    }
    CHECK(log.count == 2 && log.keys[0].kind == KEY_PASTE);
    CHECK(strcmp(log.paste, "line one\r\x1b[Ax") == 0);
    CHECK(log.keys[1].kind == KEY_CHARACTER && log.keys[1].codepoint == 'z');
    // Overflow, including Enter and a split delimiter, never escapes as keys.
    log.count = 0;
    decoder.paste.limit_bytes = 8;
    const char overflow[] = "\x1b[200~123456789\rquit\r\x1b[20";
    CHECK(keys_feed(&decoder, overflow, strlen(overflow), log_key, &log));
    CHECK(log.count == 0 && decoder.in_paste);
    CHECK(keys_feed(&decoder, "1~x", 3, log_key, &log));
    CHECK(log.count == 1 && log.keys[0].codepoint == 'x' && !decoder.in_paste);
    keys_free(&decoder);
}

void test_rc(void)
{
    char directory[4096], path[4200];
    CHECK(phi_directory(XDG_CONFIG, directory, sizeof directory));
    CHECK(make_directories(directory, 0700));
    snprintf(path, sizeof path, "%s/theme", directory);
    CHECK(write_file_atomic(path, "phi\n", 4, 0600));
    snprintf(path, sizeof path, "%s/bindings", directory);
    const char chord[] = "<C-e> /extensions\n";
    CHECK(write_file_atomic(path, chord, strlen(chord), 0600));
    Bindings bindings;
    CHECK(bindings_load(&bindings) && bindings.count == 1);
    snprintf(path, sizeof path, "%s/phi.config", directory);
    CHECK(access(path, F_OK) != 0);
    long long rounds;
    CHECK(rc_max_rounds(&rounds) && rounds == 0);
    ExtensionEntry entry = {.installed = true, .name = "notes"};
    CHECK(extension_disable(&entry, true) && entry.disabled);
    Buf file;
    buf_init(&file, 4096);
    CHECK(read_file(path, &file, 4096));
    CHECK(text_is(&file, "theme phi\nbind <C-e> /extensions\ndisable notes\n"));
    CHECK(rc_update("agent.max_rounds", nullptr, "500") && rc_max_rounds(&rounds) && rounds == 500);
    CHECK(rc_update("agent.max_rounds", nullptr, "0") && rc_max_rounds(&rounds) && rounds == 0);
    CHECK(rc_update("agent.max_rounds", nullptr, "-1") && !rc_max_rounds(&rounds));
    CHECK(rc_update("agent.max_rounds", nullptr, "3x") && !rc_max_rounds(&rounds));
    const char rc[] = "# keep me\nset accent #102030\n  disable notes\n\nbind <C-e> /extensions";
    CHECK(write_file_atomic(path, rc, strlen(rc), 0600));
    CHECK(extension_disable(&entry, false) && !entry.disabled);
    CHECK(theme_select("phi"));
    Theme theme;
    char name[64];
    CHECK(theme_load(&theme, name, sizeof name));
    CHECK(theme.accent == 0x102030 && strcmp(name, "phi") == 0);
    CHECK(theme.margin == 0 && theme.welcome && theme.welcome_widget == &inscription_widget);
    CHECK(!theme.glyph_prompt.length && !theme.glyph_user.length && !theme.glyph_reply.length);
    CHECK(theme.prompt_padding == theme.user_padding && theme.user_padding == theme.answer_padding);
    CHECK(theme.spinner_fragments && theme.spinner_summaries);
    CHECK(theme.prompt_command == 0x657cf2);
    CHECK(theme.done_rules && !theme.done_fade);
    char label[128];
    const char *summary = "Previous part\n\n**Checking the loop**\n\n";
    fragment_summary(label, 30, summary, strlen(summary));
    CHECK(strcmp(label, "Checking the loop") == 0);
    fragment_summary(label, 8, "Checking the loop", 17);
    CHECK(strcmp(label, "…loop") == 0);
    fragment_summary(label, 1, "abc", 3);
    CHECK(strcmp(label, "…") == 0);
    Cell cells[24] = {};
    fragment_draw(cells, 23, &theme, "", 240, 0);
    CHECK(cells[0].style.fg == theme.spinner && cells[1].style.fg == theme.spinner);
    CHECK(cells[0].codepoint && cells[1].codepoint && !cells[2].codepoint && !cells[3].codepoint);
    fragment_draw(cells, 23, &theme, "", 800, 0);
    const char *line = "Checking the loop";
    Cell incoming[24] = {};
    fragment_draw(incoming, 23, &theme, line, 0, 800);
    CHECK(incoming[0].codepoint == cells[0].codepoint && incoming[1].codepoint == cells[1].codepoint);
    CHECK(!incoming[2].codepoint);
    fragment_draw(incoming, 23, &theme, line, 40, 800);
    fragment_draw(cells, 23, &theme, "", 840, 0);
    CHECK(incoming[0].codepoint == 'C' && incoming[1].codepoint == cells[1].codepoint);
    CHECK(incoming[2].codepoint && !incoming[3].codepoint);
    fragment_draw(incoming, 23, &theme, line, 680, 800);
    CHECK(incoming[0].codepoint == 'C' && incoming[16].codepoint == 'p');
    fragment_draw(incoming, 23, &theme, line, 920, 800);
    CHECK(incoming[0].style.fg == theme.spinner_pulse && (incoming[0].style.flags & STYLE_BOLD));
    CHECK(incoming[0].codepoint == 'C' && incoming[1].codepoint == 'h');
    fragment_draw(incoming, 23, &theme, line, 1160, 800);
    CHECK(incoming[2].style.fg == theme.spinner_pulse);
    for (int i = 0; line[i]; i++) {
        CHECK(incoming[i].codepoint == (uint32_t)line[i]);
    }
    memset(cells, 0, sizeof cells);
    fragment_draw(cells, 23, &theme, line, 0, 0);
    CHECK(cells[0].codepoint == '0' && cells[1].codepoint == 'B' && !cells[2].codepoint);
    fragment_draw(cells, 23, &theme, line, 5465, 0);
    CHECK(cells[0].codepoint == 'C' && cells[16].codepoint == 'p' && !cells[17].codepoint);
    Rows still, sweep;
    rows_init(&still, 90);
    rows_init(&sweep, 90);
    int interval = 0;
    WelcomeFrame frame = {.centring = 1000, .available_rows = 22, .interval_ms = &interval};
    CHECK(transcript_welcome(&theme, nullptr, 0, "", nullptr, 0, frame, &still));
    CHECK(still.count == 15 && interval == 50);
    // The 68-column plate starts at 11, with four blank cells before the P.
    CHECK(rows_at(&still, 4)[14].codepoint == ' ' && rows_at(&still, 4)[15].codepoint == 0x28e0);
    frame.elapsed_ms = 1580;
    CHECK(transcript_welcome(&theme, nullptr, 0, "", nullptr, 0, frame, &sweep));
    CHECK(sweep.count == still.count);
    int changed = 0;
    for (int y = 0; y < still.count; y++) {
        for (int x = 0; x < 90; x++) {
            Cell a = rows_at(&still, y)[x];
            Cell b = rows_at(&sweep, y)[x];
            CHECK(a.codepoint == b.codepoint);
            if (a.style.fg != b.style.fg) changed++;
        }
    }
    CHECK(changed > 20);
    CHECK(rows_at(&still, 4)[15].style.fg == theme.accent);
    for (int ms = 4750; ms <= 9500; ms += 4750) {
        rows_clear(&sweep, 90);
        frame.elapsed_ms = ms;
        interval = 50;
        CHECK(transcript_welcome(&theme, nullptr, 0, "", nullptr, 0, frame, &sweep));
        CHECK(interval == 0 && rows_at(&sweep, 4)[15].style.fg == theme.art_color);
    }
    rows_free(&still);
    rows_free(&sweep);
    theme_free(&theme);
    Buf notice;
    buf_init(&notice, 4096);
    CHECK(bindings_command(&bindings, "<C-e>", true, &notice));
    buf_clear(&file);
    CHECK(read_file(path, &file, 4096) && text_is(&file, "# keep me\nset accent #102030\n\ntheme phi\n"));
    buf_free(&file);
    buf_free(&notice);
}

static void test_board_tool(void)
{
    Chat self, peer, hidden;
    CHECK(chat_create(&self, "/board-fixture", "m", "low", "i", "[]", false));
    CHECK(chat_create(&peer, "/board-fixture", "m", "low", "i", "[]", false));
    CHECK(chat_create(&hidden, "/board-fixture", "m", "low", "i", "[]", true));
    CHECK(chat_append_user(&peer, "private message", nullptr, nullptr));
    CHECK(chat_set_title(peer.id, "Parser \"agent\""));
    CHECK(chat_set_starred(peer.id, true));
    CHECK(chat_record_run(peer.id, "run", 1, 2, RUN_DONE, "", 0));
    Buf out, attach;
    buf_init(&out, 65536);
    buf_init(&attach, 1024);
    const char tools[] = "[{\"name\":\"board\"}]";
    const char *queries[] = {"{\"query\":\"BOARD-fixture\"}", "{\"query\":\"parser\",\"state\":\"new\"}"};
    for (size_t i = 0; i < 2; i++) {
        CHECK(tool_run("board", queries[i], strlen(queries[i]), ".", self.id, tools, &out, &attach, nullptr));
        CHECK(contains(&out, peer.id) && contains(&out, "\"total\":1") && contains(&out, "\"starred\":true"));
        CHECK(!contains(&out, self.id) && !contains(&out, hidden.id) && !contains(&out, "private message"));
        JsonDoc doc;
        CHECK(json_parse(out.data, out.length, &doc));
        json_free(&doc);
    }
    const char skip[] = "{\"query\":\"board-fixture\",\"offset\":1}";
    CHECK(tool_run("board", skip, strlen(skip), ".", self.id, tools, &out, &attach, nullptr));
    CHECK(text_is(&out, "{\"chats\":[],\"total\":1}"));
    const char bad[] = "{\"state\":\"invalid\"}";
    CHECK(tool_run("board", bad, strlen(bad), ".", self.id, tools, &out, &attach, nullptr));
    CHECK(contains(&out, "error:") && !contains(&out, peer.id));
    buf_free(&out);
    buf_free(&attach);
    chat_close(&self);
    chat_close(&peer);
    chat_close(&hidden);
}

void test_board(void)
{
    test_board_tool();
    ChatSummary chats[] = {{.title = "One"}, {.title = "Two"}, {.title = "Three"}};
    ChatState states[] = {CHAT_WORKING, CHAT_WORKING, CHAT_IDLE};
    Board board = {.chats = chats, .states = states, .count = 3, .selected = 1};
    Key fold = {.kind = KEY_CHARACTER, .codepoint = ' '};
    Key enter = {.kind = KEY_ENTER};
    Key down = {.kind = KEY_DOWN};
    Key search = {.kind = KEY_CHARACTER, .codepoint = '/'};
    Key esc = {.kind = KEY_ESCAPE};
    CHECK(!board_input(&board, &fold, nullptr) && board.selected == 0 && board.folded[1]);
    CHECK(!board_input(&board, &down, nullptr) && board.selected == 2);
    CHECK(!board_input(&board, &search, nullptr) && board.mode == BOARD_SEARCH);
    Buf query = {.data = "tw", .length = 2};
    Key paste = {.kind = KEY_PASTE};
    CHECK(!board_input(&board, &paste, &query) && board.selected == 1);
    CHECK(!board_input(&board, &paste, &query) && board.selected == board.count);
    CHECK(!board_input(&board, &enter, nullptr) && board.mode == BOARD_BROWSE);
    CHECK(!board_input(&board, &enter, nullptr));
    CHECK(!board_input(&board, &esc, nullptr) && board.selected == 0 && board.folded[1]);
    CHECK(!board_input(&board, &enter, nullptr) && !board.folded[1]);
    CHECK(board_input(&board, &enter, nullptr));

    // A refresh inserts a row above the selection. Keep it under the
    // cursor, then allow an upward keypress without scrolling the list.
    ChatSummary list[16] = {};
    ChatState idle[16] = {};
    for (int i = 0; i < 16; i++) {
        snprintf(list[i].id, sizeof list[i].id, "chat-%d", i);
        idle[i] = CHAT_IDLE;
    }
    board = (Board){.chats = list + 1, .states = idle, .count = 15, .selected = 6};
    Theme theme = builtin_theme();
    Screen screen;
    screen_init(&screen);
    CHECK(screen_resize(&screen, 12, 80));
    board_draw(&board, &screen, &theme);
    size_t first = board.first_row;
    size_t cursor = board.cursor_row;
    CHECK(first > 0 && cursor > 0);
    board.chats = list;
    board.count++;
    board.selected++;
    board_draw(&board, &screen, &theme);
    CHECK(board.first_row == first + 1 && board.cursor_row == cursor);
    Key up = {.kind = KEY_UP};
    CHECK(!board_input(&board, &up, nullptr));
    board_draw(&board, &screen, &theme);
    CHECK(board.first_row == first + 1 && board.cursor_row == cursor - 1);
    screen_free(&screen);
    theme_free(&theme);
}

void test_bindings(void)
{
    Bindings bindings;
    Buf notice;
    buf_init(&notice, 4096);
    CHECK(bindings_load(&bindings) && bindings.count == 0);
    CHECK(bindings_command(&bindings, "<C-b> /board", false, &notice));
    CHECK(bindings_command(&bindings, "normal <C-b> ggVG", false, &notice));
    CHECK(bindings_command(&bindings, "normal <Space>b /board", false, &notice));
    CHECK(!bindings_command(&bindings, "normal <Space> /copy", false, &notice));
    CHECK(!bindings_command(&bindings, "<Oops> /board", false, &notice));
    CHECK(!bindings_command(&bindings, "<C-b> <Oops>", false, &notice));
    CHECK(!bindings_command(&bindings, "<C-b> /bogus", false, &notice));
    CHECK(bindings_load(&bindings) && bindings.count == 3);
    Key key = {.kind = KEY_CONTROL, .letter = 'b'};
    CHECK(strcmp(bindings_match(&bindings, MODE_INSERT, &key, 1), "/board") == 0);
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, &key, 1), "ggVG") == 0);
    CHECK(!bindings_match(&bindings, bind_term, &key, 1));
    CHECK(!bindings_match(&bindings, bind_board, &key, 1));
    CHECK(bindings_command(&bindings, "board <C-b> <Esc>", false, &notice));
    CHECK(bindings_command(&bindings, "term <C-b> /term", false, &notice));
    CHECK(bindings_load(&bindings));
    CHECK(strcmp(bindings_match(&bindings, bind_board, &key, 1), "<Esc>") == 0);
    CHECK(strcmp(bindings_match(&bindings, bind_term, &key, 1), "/term") == 0);
    CHECK(bindings_command(&bindings, "board <C-b>", true, &notice));
    CHECK(bindings_command(&bindings, "term <C-b>", true, &notice));
    Key chord[] = {{.kind = KEY_CHARACTER, .codepoint = ' '}, {.kind = KEY_CHARACTER, .codepoint = 'b'}};
    CHECK(bindings_match(&bindings, MODE_INSERT, chord, 1) == nullptr);
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, chord, 1), "") == 0);
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, chord, 2), "/board") == 0);
    CHECK(bindings_command(&bindings, "normal <C-b>", true, &notice));
    CHECK(strcmp(bindings_match(&bindings, MODE_NORMAL, &key, 1), "/board") == 0);
    CHECK(bindings_command(&bindings, "<C-b> /copy", false, &notice));
    buf_clear(&notice);
    CHECK(bindings_command(&bindings, "<C-b>", false, &notice) && text_is(&notice, "<C-b> /copy"));
    CHECK(bindings_command(&bindings, "<C-b>", true, &notice));
    CHECK(bindings_command(&bindings, "normal <Space>b", true, &notice));
    CHECK(bindings_load(&bindings) && bindings.count == 0);
    const char *macro = "<Esc>iφ<Space><lt><C-j><CR>";
    CHECK(binding_key(&macro, &key) && key.kind == KEY_ESCAPE);
    CHECK(binding_key(&macro, &key) && key.codepoint == 'i');
    CHECK(binding_key(&macro, &key) && key.codepoint == 0x3c6);
    CHECK(binding_key(&macro, &key) && key.codepoint == ' ');
    CHECK(binding_key(&macro, &key) && key.codepoint == '<');
    CHECK(binding_key(&macro, &key) && key.kind == KEY_CONTROL && key.letter == 'j');
    CHECK(binding_key(&macro, &key) && key.kind == KEY_ENTER && !*macro);
    buf_free(&notice);
}

static bool offers(const Completion *completion, const char *text)
{
    for (int i = 0; i < completion->count; i++) {
        if (strcmp(completion->items[i].text, text) == 0) {
            return true;
        }
    }
    return false;
}

static ModelList test_models;

static void complete_text(const char *text, Completion *completion)
{
    complete(text, strlen(text), strlen(text), &test_models, "gpt-6-luna", ".", completion);
}

void test_models_list(void)
{
    // Hidden models are left out; "none" is added and "ultra" dropped.
    const char *answer = "{\"models\":["
                         "{\"slug\":\"gpt-6-luna\",\"visibility\":\"list\",\"context_window\":272000,"
                         "\"supported_reasoning_levels\":"
                         "[{\"effort\":\"low\",\"description\":\"x\"},{\"effort\":\"high\"},{\"effort\":\"ultra\"}]},"
                         "{\"slug\":\"secret\",\"visibility\":\"hide\"},"
                         "{\"slug\":\"Bad Name\",\"visibility\":\"list\"},"
                         "{\"slug\":\"gpt-6.1-sol\",\"visibility\":\"list\",\"supported_reasoning_levels\":"
                         "[{\"effort\":\"medium\"},{\"effort\":\"max\"}]}]}";
    ModelList *list = malloc(sizeof *list);
    CHECK(list != nullptr);
    CHECK(models_parse(answer, strlen(answer), list));
    CHECK(list->count == 2);
    CHECK(strcmp(list->items[0].slug, "gpt-6-luna") == 0 && list->items[0].effort_count == 3);
    CHECK(strcmp(list->items[0].efforts[0], "none") == 0 && strcmp(list->items[0].efforts[2], "high") == 0);
    CHECK(strcmp(list->items[1].efforts[2], "max") == 0);
    CHECK(list->items[0].context_window == 272000 && list->items[1].context_window == 0);
    CHECK(models_find(list, "gpt-6.1-sol") == &list->items[1] && models_find(list, "gpt-7") == nullptr);
    const char *empty = "{\"error\":\"nope\"}";
    CHECK(!models_parse(empty, strlen(empty), list));

    // The cache: none at first, then what was saved, until it is a day old.
    ModelList *loaded = malloc(sizeof *loaded);
    CHECK(loaded != nullptr);
    CHECK(models_stale());
    CHECK(!models_load(loaded) && loaded->count == 0);
    CHECK(models_parse(answer, strlen(answer), list));
    CHECK(models_save(list));
    CHECK(!models_stale());
    CHECK(models_load(loaded) && loaded->count == 2);
    CHECK(memcmp(loaded, list, sizeof *list) == 0);
    test_models = *loaded;
    free(loaded);
    free(list);
}

void test_complete(void)
{
    Completion *completion = malloc(sizeof *completion);
    CHECK(completion != nullptr);
    // Commands: all of them for "/", those that fit a prefix after that.
    complete_text("/", completion);
    int total_commands = 0;
    while (total_commands < max_candidates && command_at((size_t)total_commands)) total_commands++;
    CHECK(completion->count == total_commands && completion->start == 0);
    complete_text("/th", completion);
    CHECK(completion->count == 1 && strcmp(completion->items[0].text, "/theme ") == 0);
    CHECK(strcmp(completion->items[0].label, "/theme NAME") == 0 && completion->items[0].final);
    complete_text("/qui", completion);
    CHECK(completion->count == 1 && strcmp(completion->items[0].text, "/quit") == 0);
    complete_text("/queue", completion);
    CHECK(completion->count == 1 && offers(completion, "/queue "));
    // Not a command, not at the end, or more than one line: nothing.
    complete_text("hello", completion);
    CHECK(completion->count == 0);
    complete("/th", 3, 1, &test_models, "gpt-6-luna", ".", completion);
    CHECK(completion->count == 0);
    complete_text("/theme\nx", completion);
    CHECK(completion->count == 0);

    // Arguments: themes, models, effort levels.
    complete_text("/theme ", completion);
    CHECK(completion->count == 1 && offers(completion, "phi") && completion->start == strlen("/theme "));
    // Effort levels are those of the model in use.
    complete_text("/effort ", completion);
    CHECK(completion->count == 3 && offers(completion, "none") && offers(completion, "high"));
    complete("/effort m", strlen("/effort m"), strlen("/effort m"), &test_models, "gpt-6.1-sol", ".", completion);
    CHECK(completion->count == 2 && offers(completion, "medium") && offers(completion, "max"));
    complete("/effort ", strlen("/effort "), strlen("/effort "), &test_models, "unknown", ".", completion);
    CHECK(completion->count == 0);
    complete_text("/model gpt-6", completion);
    CHECK(completion->count == 2 && offers(completion, "gpt-6.1-sol"));
    complete_text("/model nope", completion);
    CHECK(completion->count == 0);

    CHECK(known_command_length("/image", 6) == 0);
    CHECK(known_command_length("/video", 6) == 0);
    // @paths include both images and ordinary files.
    char folder[600];
    snprintf(folder, sizeof folder, "%s/pictures", test_directory);
    CHECK(mkdir(folder, 0700) == 0);
    char path[700];
    snprintf(path, sizeof path, "%s/sub", folder);
    CHECK(mkdir(path, 0700) == 0);
    const char *files[] = {"b.PNG", "a.jpg", "notes.txt", ".hidden.png"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", folder, files[i]);
        FILE *file = fopen(path, "w");
        CHECK(file != nullptr);
        fclose(file);
    }
    char typed[800];
    snprintf(typed, sizeof typed, "@%s/", folder);
    complete_text(typed, completion);
    CHECK(completion->count == 4);
    snprintf(path, sizeof path, "%s/a.jpg", folder);
    CHECK(strcmp(completion->items[0].text, path) == 0 && completion->items[0].final);
    snprintf(path, sizeof path, "%s/sub/", folder);
    CHECK(strcmp(completion->items[3].text, path) == 0 && !completion->items[3].final);
    CHECK(strcmp(completion->items[3].label, "sub/") == 0);
    snprintf(typed, sizeof typed, "@%s/.", folder);
    complete_text(typed, completion);
    CHECK(completion->count == 1);
    const char mention[] = "please read\n@not";
    complete(mention, strlen(mention), strlen(mention), &test_models, "test", folder, completion);
    CHECK(completion->count == 1 && offers(completion, "notes.txt"));
    CHECK(completion->start == strlen("please read\n@"));
    complete_text("me@example.com", completion);
    CHECK(completion->count == 0);

    CHECK(known_command_length("/theme dusk", strlen("/theme dusk")) == strlen("/theme"));
    CHECK(known_command_length("/quit", strlen("/quit")) == strlen("/quit"));
    CHECK(known_command_length("/themes", strlen("/themes")) == 0);
    CHECK(known_command_length("/", 1) == 0);
    free(completion);
}
