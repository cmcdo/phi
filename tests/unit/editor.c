#include "test.h"
#include "editor.h"

// ---- editor -------------------------------------------------------------

// Feeds keys: \x1b is Esc, \r is Enter, \x12 is Ctrl-R, \n is Ctrl-J; other
// bytes are typed as UTF-8 characters. Returns the last result.
static EditorResult press(Editor *editor, const char *sequence)
{
    EditorResult result = EDIT_NONE;
    size_t length = strlen(sequence);
    size_t position = 0;
    while (position < length) {
        Key key = {.kind = KEY_CHARACTER};
        unsigned char byte = (unsigned char)sequence[position];
        size_t used = 1;
        if (byte == 0x1b) {
            key.kind = KEY_ESCAPE;
        } else if (byte == '\r') {
            key.kind = KEY_ENTER;
        } else if (byte == 0x12) {
            key.kind = KEY_CONTROL;
            key.letter = 'r';
        } else if (byte == '\n') {
            key.kind = KEY_CONTROL;
            key.letter = 'j';
        } else {
            used = utf8_decode(sequence + position, length - position, &key.codepoint);
        }
        position += used;
        result = editor_key(editor, &key);
    }
    return result;
}

// Starts from text with the cursor at byte cursor, in normal mode.
static void start_with(Editor *editor, const char *text, size_t cursor)
{
    editor_clear(editor);
    editor_paste(editor, text, strlen(text));
    press(editor, "\x1b");
    editor->cursor = cursor;
}

static bool editor_is(const Editor *editor, const char *text, size_t cursor)
{
    bool same = editor->text.length == strlen(text) && memcmp(editor->text.data, text, editor->text.length) == 0 &&
                editor->cursor == cursor;
    if (!same) {
        fprintf(stderr, "  editor holds \"%.*s\" cursor %zu; expected \"%s\" cursor %zu\n",
                (int)editor->text.length, editor->text.data, editor->cursor, text, cursor);
    }
    return same;
}

static bool yank_is(const Editor *editor, const char *text, bool linewise)
{
    bool same = editor->yank.length == strlen(text) && memcmp(editor->yank.data, text, editor->yank.length) == 0 &&
                editor->yank_linewise == linewise;
    if (!same) {
        fprintf(stderr, "  register holds \"%.*s\"%s; expected \"%s\"\n", (int)editor->yank.length, editor->yank.data,
                editor->yank_linewise ? " (lines)" : "", text);
    }
    return same;
}

void test_editor_block_and_replace(void)
{
    Editor editor;
    editor_init(&editor);
    Key block = {.kind = KEY_CONTROL, .letter = 'v'};
    Key back = {.kind = KEY_BACKSPACE};
    start_with(&editor, "aφc\ndef", 0);
    press(&editor, "RXY");
    CHECK(editor.mode == MODE_REPLACE && editor_is(&editor, "XYc\ndef", 2));
    CHECK(editor_key(&editor, &back) == EDIT_NONE && editor_is(&editor, "Xφc\ndef", 1));
    press(&editor, "Zab\x1b");
    CHECK(editor_is(&editor, "XZab\ndef", 3));
    press(&editor, "u");
    CHECK(editor_is(&editor, "aφc\ndef", 0));
    press(&editor, "Rβ\x1bl.");
    CHECK(editor_is(&editor, "ββc\ndef", 2));
    start_with(&editor, "φφφ\nnext", 0);
    press(&editor, "R");
    editor_paste(&editor, "ab", 2);
    CHECK(editor_is(&editor, "abφ\nnext", 2));
    CHECK(editor_key(&editor, &back) == EDIT_NONE && editor_is(&editor, "aφφ\nnext", 1));
    editor_paste(&editor, "123456", 6);
    CHECK(editor_is(&editor, "a123456\nnext", 7));
    press(&editor, "\x1bu");
    CHECK(editor_is(&editor, "φφφ\nnext", 0));

    start_with(&editor, "abc\ndφf\nghi", 1);
    CHECK(editor_key(&editor, &block) == EDIT_NONE && editor.mode == MODE_VISUAL_BLOCK);
    press(&editor, "2jld");
    CHECK(editor_is(&editor, "a\nd\ng", 0) && yank_is(&editor, "bc\nφf\nhi", false));
    press(&editor, "p");
    CHECK(editor_is(&editor, "abc\ndφf\nghi", 1));
    CHECK(editor_key(&editor, &block) == EDIT_NONE);
    press(&editor, "2jI!\x1b");
    CHECK(editor_is(&editor, "a!bc\nd!φf\ng!hi", 1));
    press(&editor, "u");
    CHECK(text_is(&editor.text, "abc\ndφf\nghi"));
    start_with(&editor, "abc\ndef\nghi", 10);
    CHECK(editor_key(&editor, &block) == EDIT_NONE);
    press(&editor, "2khcφ\x1b");
    CHECK(editor_is(&editor, "aφ\ndφ\ngφ", 1));
    start_with(&editor, "abc\n\ndef", 1);
    CHECK(editor_key(&editor, &block) == EDIT_NONE);
    press(&editor, "2jr!");
    CHECK(editor_is(&editor, "a!c\n\nd!f", 1));
    press(&editor, "gvA+\x1b");
    CHECK(editor_is(&editor, "a!+c\n  +\nd!+f", 2));
    editor_free(&editor);
}

void test_editor_visual(void)
{
    Editor editor;
    editor_init(&editor);
    size_t start = 0;
    size_t end = 0;

    // v selects from the cursor through the motion; d deletes it.
    start_with(&editor, "hello world", 0);
    CHECK(!editor_selection(&editor, &start, &end));
    press(&editor, "ve");
    CHECK(editor.mode == MODE_VISUAL);
    CHECK(editor_selection(&editor, &start, &end) && start == 0 && end == 5);
    press(&editor, "d");
    CHECK(editor.mode == MODE_NORMAL && editor_is(&editor, " world", 0) && yank_is(&editor, "hello", false));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello world", 0));

    // y keeps the text; the cursor goes to the start.
    start_with(&editor, "hello world", 8);
    press(&editor, "vby");
    CHECK(editor_is(&editor, "hello world", 6) && yank_is(&editor, "wor", false));

    // o swaps the ends; Esc leaves; gv selects again.
    start_with(&editor, "hello world", 0);
    press(&editor, "vllo");
    CHECK(editor.cursor == 0 && editor.anchor == 2);
    press(&editor, "\x1b");
    CHECK(editor.mode == MODE_NORMAL);
    press(&editor, "gvd");
    CHECK(editor_is(&editor, "lo world", 0));

    // V takes whole lines, its line break included.
    start_with(&editor, "one\ntwo\nthree", 4);
    press(&editor, "V");
    CHECK(editor.mode == MODE_VISUAL_LINE);
    CHECK(editor_selection(&editor, &start, &end) && start == 4 && end == 8);
    press(&editor, "d");
    CHECK(editor_is(&editor, "one\nthree", 4) && yank_is(&editor, "two\n", true));
    start_with(&editor, "one\ntwo\nthree", 0);
    press(&editor, "Vjd");
    CHECK(editor_is(&editor, "three", 0));
    // v and V switch between each other.
    start_with(&editor, "one\ntwo", 1);
    press(&editor, "vV");
    CHECK(editor.mode == MODE_VISUAL_LINE);
    press(&editor, "v");
    CHECK(editor.mode == MODE_VISUAL);
    press(&editor, "v");
    CHECK(editor.mode == MODE_NORMAL);
    // D in charwise visual mode takes the lines.
    start_with(&editor, "one\ntwo\nthree", 5);
    press(&editor, "vD");
    CHECK(editor_is(&editor, "one\nthree", 4));

    // c, case, r, J.
    start_with(&editor, "hello world", 0);
    press(&editor, "vecbye\x1b");
    CHECK(editor_is(&editor, "bye world", 2));
    start_with(&editor, "hello world", 0);
    press(&editor, "veU");
    CHECK(editor_is(&editor, "HELLO world", 0));
    press(&editor, "vlu");
    CHECK(editor_is(&editor, "heLLO world", 0));
    press(&editor, "v$~");
    CHECK(editor_is(&editor, "HEllo WORLD", 0));
    start_with(&editor, "hello world", 0);
    press(&editor, "verx");
    CHECK(editor_is(&editor, "xxxxx world", 0));
    start_with(&editor, "a\nb\nc", 0);
    press(&editor, "VjjJ");
    CHECK(editor.text.length == 5 && memcmp(editor.text.data, "a b c", 5) == 0);

    // p puts the register in place of the selection, which it then holds.
    start_with(&editor, "hello world", 6);
    press(&editor, "yiw");
    CHECK(yank_is(&editor, "world", false));
    press(&editor, "0vep");
    CHECK(editor_is(&editor, "world world", 4) && yank_is(&editor, "hello", false));
    start_with(&editor, "one\ntwo\nthree", 0);
    press(&editor, "yyjVp");
    CHECK(editor_is(&editor, "one\none\nthree", 4) && yank_is(&editor, "two\n", true));

    // I and A insert before and after the selection.
    start_with(&editor, "hello world", 6);
    press(&editor, "veA!\x1b");
    CHECK(editor_is(&editor, "hello world!", 11));
    press(&editor, "0veI<\x1b");
    CHECK(editor_is(&editor, "<hello world!", 0));

    // A text object becomes the selection.
    start_with(&editor, "say (hi there) now", 6);
    press(&editor, "vi(");
    CHECK(editor_selection(&editor, &start, &end) && start == 5 && end == 13);
    press(&editor, "a(");
    CHECK(editor_selection(&editor, &start, &end) && start == 4 && end == 14);
    press(&editor, "\x1b");

    // Ctrl-R does nothing in visual mode; Enter sends, leaving it.
    start_with(&editor, "abc", 0);
    press(&editor, "v\x12");
    CHECK(editor.mode == MODE_VISUAL && editor_is(&editor, "abc", 0));
    CHECK(press(&editor, "\r") == EDIT_SUBMIT && editor.mode == MODE_NORMAL);
    editor_free(&editor);
}

void test_editor_objects(void)
{
    Editor editor;
    editor_init(&editor);

    // Words.
    start_with(&editor, "hello world", 7);
    press(&editor, "diw");
    CHECK(editor_is(&editor, "hello ", 5));
    start_with(&editor, "hello world", 1);
    press(&editor, "daw");
    CHECK(editor_is(&editor, "world", 0));
    // aw on the last word takes the space before it.
    start_with(&editor, "hello world", 8);
    press(&editor, "daw");
    CHECK(editor_is(&editor, "hello", 4));
    start_with(&editor, "a.b c", 0);
    press(&editor, "diW");
    CHECK(editor_is(&editor, " c", 0));
    start_with(&editor, "one two three", 0);
    press(&editor, "d3iw");
    CHECK(editor_is(&editor, " three", 0));
    start_with(&editor, "foo bar", 0);
    press(&editor, "ciwzz\x1b");
    CHECK(editor_is(&editor, "zz bar", 1));

    // Quotes: the pair around the cursor, or the first after it.
    start_with(&editor, "say \"hi there\" now", 6);
    press(&editor, "di\"");
    CHECK(editor_is(&editor, "say \"\" now", 5));
    start_with(&editor, "say \"hi there\" now", 6);
    press(&editor, "da\"");
    CHECK(editor_is(&editor, "say now", 4));
    start_with(&editor, "x = 'abc'", 0);
    press(&editor, "ci'Z\x1b");
    CHECK(editor_is(&editor, "x = 'Z'", 5));
    start_with(&editor, "a \"b\\\"c\" d", 3);
    press(&editor, "di\"");
    CHECK(editor_is(&editor, "a \"\" d", 3));
    start_with(&editor, "no quotes", 0);
    press(&editor, "di\"");
    CHECK(editor_is(&editor, "no quotes", 0));

    // Brackets, by either bracket or a letter, and nested with a count.
    start_with(&editor, "foo(bar, baz) end", 5);
    press(&editor, "di(");
    CHECK(editor_is(&editor, "foo() end", 4));
    start_with(&editor, "foo(bar, baz) end", 5);
    press(&editor, "da)");
    CHECK(editor_is(&editor, "foo end", 3));
    start_with(&editor, "foo(bar) x", 7);
    press(&editor, "cibx\x1b");
    CHECK(editor_is(&editor, "foo(x) x", 4));
    start_with(&editor, "(a (b) c)", 4);
    press(&editor, "d2i(");
    CHECK(editor_is(&editor, "()", 1));
    start_with(&editor, "x[1][2]", 5);
    press(&editor, "di]");
    CHECK(editor_is(&editor, "x[1][]", 5));
    start_with(&editor, "<a>", 1);
    press(&editor, "di>");
    CHECK(editor_is(&editor, "<>", 1));
    // A block on lines of its own keeps its bracket lines.
    start_with(&editor, "f {\n    a;\n    b;\n}", 9);
    press(&editor, "diB");
    CHECK(editor_is(&editor, "f {\n}", 4));
    start_with(&editor, "f {\n    a;\n}", 9);
    press(&editor, "ci{x\x1b");
    CHECK(editor_is(&editor, "f {\nx}", 4));

    // Paragraphs.
    start_with(&editor, "a\nb\n\nc", 0);
    press(&editor, "dap");
    CHECK(editor_is(&editor, "c", 0));
    start_with(&editor, "a\nb\n\nc", 2);
    press(&editor, "dip");
    CHECK(editor_is(&editor, "\nc", 0));
    // At the end, ap takes the blank lines before.
    start_with(&editor, "a\n\nc\nd", 4);
    press(&editor, "dap");
    CHECK(editor_is(&editor, "a", 0));

    // %, alone and with an operator.
    start_with(&editor, "if (a[1]) x", 0);
    press(&editor, "%");
    CHECK(editor.cursor == 8);
    press(&editor, "%");
    CHECK(editor.cursor == 3);
    press(&editor, "d%");
    CHECK(editor_is(&editor, "if  x", 3));
    start_with(&editor, "no brackets", 0);
    press(&editor, "%");
    CHECK(editor.cursor == 0);

    // gu gU g~, Y.
    start_with(&editor, "Hello World", 0);
    press(&editor, "gUiw");
    CHECK(editor_is(&editor, "HELLO World", 0));
    press(&editor, "guu");
    CHECK(editor_is(&editor, "hello world", 0));
    press(&editor, "wg~e");
    CHECK(editor_is(&editor, "hello WORLD", 6));
    press(&editor, "gUgU");
    CHECK(editor_is(&editor, "HELLO WORLD", 0));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello WORLD", 0));
    start_with(&editor, "hello world", 6);
    press(&editor, "Y");
    CHECK(editor_is(&editor, "hello world", 6) && yank_is(&editor, "world", false));
    editor_free(&editor);
}

void test_editor_repeat(void)
{
    Editor editor;
    editor_init(&editor);

    // . repeats a change; a count takes the place of its count.
    start_with(&editor, "one two three four five", 0);
    press(&editor, "dw");
    press(&editor, ".");
    CHECK(editor_is(&editor, "three four five", 0));
    press(&editor, "2.");
    CHECK(editor_is(&editor, "five", 0));
    start_with(&editor, "a b c d e f", 0);
    press(&editor, "2dw.");
    CHECK(editor_is(&editor, "e f", 0));

    // An insert, with what was typed.
    start_with(&editor, "a\nb", 0);
    press(&editor, "A;\x1bj.");
    CHECK(editor_is(&editor, "a;\nb;", 4));
    start_with(&editor, "foo bar", 0);
    press(&editor, "ciwzz\x1bw.");
    CHECK(editor_is(&editor, "zz zz", 4));
    // A paste inside the insert is repeated too.
    start_with(&editor, "x", 0);
    press(&editor, "i");
    editor_paste(&editor, "AB", 2);
    press(&editor, "\x1b" "0.");
    CHECK(editor_is(&editor, "ABABx", 1));

    // Motions and undo are not changes; a visual change is not kept.
    start_with(&editor, "abcdef", 0);
    press(&editor, "xl.");
    CHECK(editor_is(&editor, "bdef", 1));
    press(&editor, "u.");
    CHECK(editor_is(&editor, "bdef", 1));
    press(&editor, "0vld.");
    CHECK(editor_is(&editor, "f", 0));
    // One . is one undo step.
    start_with(&editor, "one two three", 0);
    press(&editor, "cwX\x1bw.u");
    CHECK(editor_is(&editor, "X two three", 2));
    editor_free(&editor);
}

void test_editor(void)
{
    Editor editor;
    editor_init(&editor);
    CHECK(editor.mode == MODE_INSERT);
    CHECK(press(&editor, "hello world") == EDIT_NONE);
    CHECK(editor_is(&editor, "hello world", 11));
    press(&editor, "\x1b");
    CHECK(editor.mode == MODE_NORMAL);
    CHECK(editor_is(&editor, "hello world", 10));
    press(&editor, "0dw");
    CHECK(editor_is(&editor, "world", 0));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello world", 0));
    press(&editor, "\x12");
    CHECK(editor_is(&editor, "world", 0));
    CHECK(press(&editor, "\r") == EDIT_SUBMIT);

    // cw changes to the end of the word; the insert is one undo step.
    start_with(&editor, "hello world", 0);
    press(&editor, "cwbye\x1b");
    CHECK(editor_is(&editor, "bye world", 2));
    press(&editor, "u");
    CHECK(editor_is(&editor, "hello world", 0));

    // dw on the last word of a line stops at the line break.
    start_with(&editor, "one two\nthree", 4);
    press(&editor, "dw");
    CHECK(editor_is(&editor, "one \nthree", 3));

    // Lines: dd, yyp, cc, and dd on the last line.
    start_with(&editor, "a\nb\nc", 2);
    press(&editor, "dd");
    CHECK(editor_is(&editor, "a\nc", 2));
    press(&editor, "yyp");
    CHECK(editor_is(&editor, "a\nc\nc", 4));
    press(&editor, "dd");
    CHECK(editor_is(&editor, "a\nc", 2));
    press(&editor, "kccx\x1b");
    CHECK(editor_is(&editor, "x\nc", 0));
    press(&editor, "2dd");
    CHECK(editor_is(&editor, "", 0));

    // f t ; , and an operator with t.
    start_with(&editor, "a,b,c", 0);
    press(&editor, "f,");
    CHECK(editor.cursor == 1);
    press(&editor, ";");
    CHECK(editor.cursor == 3);
    press(&editor, ",");
    CHECK(editor.cursor == 1);
    press(&editor, "0dt,");
    CHECK(editor_is(&editor, ",b,c", 0));
    press(&editor, "df,");
    CHECK(editor_is(&editor, "c", 0));
    // t right before its target does not move; ; then looks past it.
    start_with(&editor, "a,b,c", 0);
    press(&editor, "t,");
    CHECK(editor.cursor == 0);
    press(&editor, ";");
    CHECK(editor.cursor == 2);

    // x X D C r ~ J with counts.
    start_with(&editor, "abcdef", 1);
    press(&editor, "3x");
    CHECK(editor_is(&editor, "aef", 1));
    press(&editor, "X");
    CHECK(editor_is(&editor, "ef", 0));
    press(&editor, "D");
    CHECK(editor_is(&editor, "", 0));
    start_with(&editor, "abc def", 4);
    press(&editor, "Cxyz\x1b");
    CHECK(editor_is(&editor, "abc xyz", 6));
    press(&editor, "02rQ");
    CHECK(editor_is(&editor, "QQc xyz", 1));
    press(&editor, "0~~");
    CHECK(editor_is(&editor, "qqc xyz", 2));
    start_with(&editor, "one\n   two", 0);
    press(&editor, "J");
    CHECK(editor_is(&editor, "one two", 3));

    // Words with punctuation; e and b; W skips punctuation.
    start_with(&editor, "foo.bar baz", 0);
    press(&editor, "w");
    CHECK(editor.cursor == 3);
    press(&editor, "w");
    CHECK(editor.cursor == 4);
    press(&editor, "e");
    CHECK(editor.cursor == 6);
    press(&editor, "b");
    CHECK(editor.cursor == 4);
    press(&editor, "0W");
    CHECK(editor.cursor == 8);
    press(&editor, "$");
    CHECK(editor.cursor == 10);
    press(&editor, "^");
    CHECK(editor.cursor == 0);

    // j and k keep the column, even across a shorter line.
    start_with(&editor, "abcdef\nab\nabcdef", 4);
    press(&editor, "j");
    CHECK(editor.cursor == 8);
    press(&editor, "j");
    CHECK(editor.cursor == 14);
    press(&editor, "gg");
    CHECK(editor.cursor == 0);
    press(&editor, "G");
    CHECK(editor.cursor == 10);

    // o O a A I i and a new line with Ctrl-J.
    start_with(&editor, "mid", 1);
    press(&editor, "oend\x1bOtop\x1b");
    CHECK(editor_is(&editor, "mid\ntop\nend", 6));
    press(&editor, "ggA!\x1bI> \x1b");
    CHECK(editor_is(&editor, "> mid!\ntop\nend", 1));
    press(&editor, "a\nx\x1b");
    CHECK(editor_is(&editor, "> \nxmid!\ntop\nend", 3));

    // Multibyte characters move and delete whole.
    start_with(&editor, "h\xc3\xa9llo", 0);
    press(&editor, "lx");
    CHECK(editor_is(&editor, "hllo", 1));
    press(&editor, "i\xe2\x86\x92\x1b");
    CHECK(editor_is(&editor, "h\xe2\x86\x92llo", 1));

    // P puts before; p after; yw yanks without moving the text.
    start_with(&editor, "ab cd", 0);
    press(&editor, "ywwP");
    CHECK(editor_is(&editor, "ab ab cd", 5));
    press(&editor, "$p");
    CHECK(editor_is(&editor, "ab ab cdab ", 10));

    // Paste turns CR LF into LF; insert-mode Backspace and Ctrl-W.
    editor_clear(&editor);
    const char pasted[] = "x\r\ny\rz";
    editor_paste(&editor, pasted, strlen(pasted));
    CHECK(editor_is(&editor, "x\ny\nz", strlen("x\ny\nz")));
    press(&editor, " two words");
    Key control_w = {.kind = KEY_CONTROL, .letter = 'w'};
    CHECK(editor_key(&editor, &control_w) == EDIT_NONE);
    CHECK(editor_is(&editor, "x\ny\nz two ", strlen("x\ny\nz two ")));
    Key backspace = {.kind = KEY_BACKSPACE};
    CHECK(editor_key(&editor, &backspace) == EDIT_NONE);
    CHECK(editor_is(&editor, "x\ny\nz two", strlen("x\ny\nz two")));

    // Undo walks back through steps; redo walks forward.
    start_with(&editor, "abc", 0);
    press(&editor, "xxx");
    CHECK(editor_is(&editor, "", 0));
    press(&editor, "uu");
    CHECK(editor_is(&editor, "bc", 0));
    press(&editor, "\x12");
    CHECK(editor_is(&editor, "c", 0));

    // A completion replaces the word in one step, and undo takes it back.
    start_with(&editor, "/th", 0);
    press(&editor, "A");
    editor_replace(&editor, 0, strlen("/th"), "/theme ", strlen("/theme "));
    CHECK(editor_is(&editor, "/theme ", strlen("/theme ")));
    CHECK(editor.mode == MODE_INSERT);
    press(&editor, "\x1b" "u");
    CHECK(editor.text.length == strlen("/th") && memcmp(editor.text.data, "/th", strlen("/th")) == 0);

    editor_free(&editor);
}
