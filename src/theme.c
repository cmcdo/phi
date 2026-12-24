#include "theme.h"
#include "rc.h"
#include "extensions.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

constexpr size_t max_theme_bytes = 64 * 1024;
constexpr size_t max_strings_bytes = 256 * 1024;
constexpr size_t max_name_bytes = 64;
// A glyph is a mark, not a sentence.
constexpr int max_glyph_columns = 4;

// The built-in theme, in the theme format.
static const char builtin_theme[] =
    "# Charcoal, warm paper, apricot and lilac.\n"
    "background       #161918\n"
    "text             #e6e7df\n"
    "muted            #a0a9a3\n"
    "faint            #717c77\n"
    "accent           #efad86\n"
    "panel            #282e2c\n"
    "user_text        #f2eee6\n"
    "user_glyph       #efad86\n"
    "reasoning        #94a098\n"
    "code             #c9bbef\n"
    "code_background  #1c211f\n"
    "tool             #c4cdc6\n"
    "tool_text        #99a69e\n"
    "success          #98d2a3\n"
    "error            #ff9189\n"
    "spinner          #efad86\n"
    "insert           #efad86\n"
    "normal           #a1ccbc\n"
    "visual           #c9bbef\n"
    "selection        #43544e\n"
    "art              #efad86\n"
    "\n"
    "# Glyphs\n"
    "glyph.prompt     ❯\n"
    "glyph.user       ❯\n"
    "glyph.reply      ●\n"
    "glyph.tool       •\n"
    "glyph.output     ↳\n"
    "glyph.bullet     •\n"
    "glyph.done       ✧\n"
    "glyph.notice     ·\n"
    "glyph.ok         \"\"\n"
    "glyph.fail       \"\"\n"
    "\n"
    "# Layout: a band for messages and rules around the editor.\n"
    "layout.anchor    bottom\n"
    "layout.margin    1\n"
    "layout.gap       1\n"
    "transcript.max_width 0\n"
    "user.padding 0\n"
    "user.padding_y 0\n"
    "answer.padding 0\n"
    "answer.padding_y 0\n"
    "tool.padding 0\n"
    "tool.padding_y 0\n"
    "prompt.padding 0\n"
    "prompt.padding_y 0\n"
    "scroll.lines 3\n"
    "prompt.min_rows 1\n"
    "prompt.max_percent 0\n"
    "prompt.border_style single\n"
    "header.left \"\"\n"
    "header.right \"\"\n"
    "welcome.position center\n"
    "board.padding 0\n"
    "board.gap 1\n"
    "board.new ●\n"
    "board.failed \"\"\n"
    "user.panel       on\n"
    "user.bold        off\n"
    "prompt.panel     off\n"
    "panel.edges      off\n"
    "panel.rail       off\n"
    "prompt.border    both\n"
    "prompt.max_rows  10\n"
    "\n"
    "# Status line\n"
    "footer.left      \"{mode}\"\n"
    "footer.right     \"{model} · {effort}\"\n"
    "footer.mode      plain\n"
    "footer.gap       0\n"
    "\n"
    "# Tools: the leading dot shows the outcome.\n"
    "tool.title       \"{Name}  {detail}\"\n"
    "tool.output_rows 1\n"
    "tool.compact     on\n"
    "thinking         off\n"
    "\n"
    "# The spinner: a frame and the time, no words.\n"
    "spinner.frames   ⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏\n"
    "spinner.interval 80\n"
    "spinner.rotate   0\n"
    "spinner.shimmer  on\n"
    "spinner.stats    on\n"
    "done.clock       off\n"
    "done.align       left\n"
    "\n"
    "# The welcome: a word, centred.\n"
    "welcome          on\n"
    "welcome.title    \"φ  phi\"\n"
    "welcome.line     \"{path}\"\n"
    "welcome.keep     off\n"
    "welcome.transition dissolve\n"
    "welcome.transition.ms 400\n";

// The default look, laid over the built-in theme when no file is named phi.
static const char default_theme[] =
#include "default_theme.inc"
    ;

// ---- Keys ---------------------------------------------------------------

typedef enum {
    VALUE_COLOR,
    VALUE_GLYPH,
    VALUE_TEMPLATE,
    VALUE_TOOL_TEMPLATE,
    VALUE_TEXT,
    VALUE_BOOL,
    VALUE_INT,
    VALUE_CHOICE,
    VALUE_LIST,
    VALUE_TEMPLATE_LIST,
    VALUE_WIDGET,
    VALUE_ART,
    VALUE_BLINK,
    VALUE_GESTURE,
    VALUE_FRAME,
    VALUE_ROW,
    VALUE_INTRO,
    VALUE_HIDE_OUTPUT,
} ValueKind;

static const char *const rule_choices[] = {"single", "heavy", "double", nullptr};
static const char *const position_choices[] = {"center", "top", "bottom", nullptr};
static const char *const anchor_choices[] = {"bottom", "top", nullptr};
static const char *const border_choices[] = {"none", "above", "both", nullptr};
static const char *const mode_choices[] = {"plain", "color", "badge", nullptr};
static const char *const align_choices[] = {"left", "right", nullptr};
static const char *const transition_choices[] = {"none", "slide", "dissolve", "collapse", nullptr};

typedef struct {
    const char *key;
    ValueKind kind;
    size_t offset;
    int min;
    int max;
    const char *const *choices;
} KeySpec;

#define FIELD(name) offsetof(Theme, name)

static const KeySpec key_specs[] = {
    {"background", VALUE_COLOR, FIELD(background), 0, 0, nullptr},
    {"text", VALUE_COLOR, FIELD(text), 0, 0, nullptr},
    {"muted", VALUE_COLOR, FIELD(muted), 0, 0, nullptr},
    {"faint", VALUE_COLOR, FIELD(faint), 0, 0, nullptr},
    {"accent", VALUE_COLOR, FIELD(accent), 0, 0, nullptr},
    {"user_text", VALUE_COLOR, FIELD(user_text), 0, 0, nullptr},
    {"panel", VALUE_COLOR, FIELD(panel), 0, 0, nullptr},
    {"user_glyph", VALUE_COLOR, FIELD(user_glyph), 0, 0, nullptr},
    {"reasoning", VALUE_COLOR, FIELD(reasoning), 0, 0, nullptr},
    {"code", VALUE_COLOR, FIELD(code), 0, 0, nullptr},
    {"code_background", VALUE_COLOR, FIELD(code_background), 0, 0, nullptr},
    {"tool", VALUE_COLOR, FIELD(tool), 0, 0, nullptr},
    {"tool_text", VALUE_COLOR, FIELD(tool_text), 0, 0, nullptr},
    {"success", VALUE_COLOR, FIELD(success), 0, 0, nullptr},
    {"error", VALUE_COLOR, FIELD(error), 0, 0, nullptr},
    {"spinner", VALUE_COLOR, FIELD(spinner), 0, 0, nullptr},
    {"insert", VALUE_COLOR, FIELD(insert), 0, 0, nullptr},
    {"normal", VALUE_COLOR, FIELD(normal), 0, 0, nullptr},
    {"visual", VALUE_COLOR, FIELD(visual), 0, 0, nullptr},
    {"selection", VALUE_COLOR, FIELD(selection), 0, 0, nullptr},
    {"art", VALUE_COLOR, FIELD(art_color), 0, 0, nullptr},

    {"border", VALUE_COLOR, FIELD(border), 0, 0, nullptr},
    {"user_background", VALUE_COLOR, FIELD(user_background), 0, 0, nullptr},
    {"prompt_background", VALUE_COLOR, FIELD(prompt_background), 0, 0, nullptr},
    {"prompt_command", VALUE_COLOR, FIELD(prompt_command), 0, 0, nullptr},
    {"prompt_text", VALUE_COLOR, FIELD(prompt_text), 0, 0, nullptr},
    {"replace", VALUE_COLOR, FIELD(replace), 0, 0, nullptr},
    {"footer_text", VALUE_COLOR, FIELD(footer_text), 0, 0, nullptr},
    {"footer_background", VALUE_COLOR, FIELD(footer_background), 0, 0, nullptr},
    {"reply_glyph", VALUE_COLOR, FIELD(reply_glyph), 0, 0, nullptr},
    {"heading", VALUE_COLOR, FIELD(heading), 0, 0, nullptr},
    {"bullet", VALUE_COLOR, FIELD(bullet), 0, 0, nullptr},
    {"quote", VALUE_COLOR, FIELD(quote), 0, 0, nullptr},
    {"table_border", VALUE_COLOR, FIELD(table_border), 0, 0, nullptr},
    {"inline_code", VALUE_COLOR, FIELD(inline_code), 0, 0, nullptr},
    {"inline_code_background", VALUE_COLOR, FIELD(inline_code_background), 0, 0, nullptr},
    {"code_text", VALUE_COLOR, FIELD(code_text), 0, 0, nullptr},
    {"code_label", VALUE_COLOR, FIELD(code_label), 0, 0, nullptr},
    {"syntax_keyword", VALUE_COLOR, FIELD(syntax_keyword), 0, 0, nullptr},
    {"syntax_function", VALUE_COLOR, FIELD(syntax_function), 0, 0, nullptr},
    {"syntax_number", VALUE_COLOR, FIELD(syntax_number), 0, 0, nullptr},
    {"syntax_string", VALUE_COLOR, FIELD(syntax_string), 0, 0, nullptr},
    {"syntax_comment", VALUE_COLOR, FIELD(syntax_comment), 0, 0, nullptr},
    {"syntax_operator", VALUE_COLOR, FIELD(syntax_operator), 0, 0, nullptr},
    {"diff_added", VALUE_COLOR, FIELD(diff_added), 0, 0, nullptr},
    {"diff_removed", VALUE_COLOR, FIELD(diff_removed), 0, 0, nullptr},
    {"diff_context", VALUE_COLOR, FIELD(diff_context), 0, 0, nullptr},
    {"diff_added_background", VALUE_COLOR, FIELD(diff_added_background), 0, 0, nullptr},
    {"diff_removed_background", VALUE_COLOR, FIELD(diff_removed_background), 0, 0, nullptr},
    {"diff_context_background", VALUE_COLOR, FIELD(diff_context_background), 0, 0, nullptr},
    {"tool_heading", VALUE_COLOR, FIELD(tool_heading), 0, 0, nullptr},
    {"tool_background", VALUE_COLOR, FIELD(tool_background), 0, 0, nullptr},
    {"tool_success", VALUE_COLOR, FIELD(tool_success), 0, 0, nullptr},
    {"tool_error", VALUE_COLOR, FIELD(tool_error), 0, 0, nullptr},
    {"tool_rule", VALUE_COLOR, FIELD(tool_rule), 0, 0, nullptr},
    {"tool_summary", VALUE_COLOR, FIELD(tool_summary), 0, 0, nullptr},
    {"tool_hover", VALUE_COLOR, FIELD(tool_hover), 0, 0, nullptr},
    {"welcome_title_color", VALUE_COLOR, FIELD(welcome_title_color), 0, 0, nullptr},
    {"welcome_text", VALUE_COLOR, FIELD(welcome_text), 0, 0, nullptr},

    {"glyph.prompt", VALUE_GLYPH, FIELD(glyph_prompt), 0, 0, nullptr},
    {"glyph.user", VALUE_GLYPH, FIELD(glyph_user), 0, 0, nullptr},
    {"glyph.reply", VALUE_GLYPH, FIELD(glyph_reply), 0, 0, nullptr},
    {"glyph.tool", VALUE_GLYPH, FIELD(glyph_tool), 0, 0, nullptr},
    {"glyph.output", VALUE_GLYPH, FIELD(glyph_output), 0, 0, nullptr},
    {"glyph.bullet", VALUE_GLYPH, FIELD(glyph_bullet), 0, 0, nullptr},
    {"glyph.done", VALUE_GLYPH, FIELD(glyph_done), 0, 0, nullptr},
    {"glyph.notice", VALUE_GLYPH, FIELD(glyph_notice), 0, 0, nullptr},
    {"glyph.ok", VALUE_GLYPH, FIELD(glyph_ok), 0, 0, nullptr},
    {"glyph.fail", VALUE_GLYPH, FIELD(glyph_fail), 0, 0, nullptr},

    {"layout.anchor", VALUE_CHOICE, FIELD(anchor), 0, 0, anchor_choices},
    {"transcript.max_width", VALUE_INT, FIELD(transcript_max_width), 0, 2000, nullptr},
    {"user.padding", VALUE_INT, FIELD(user_padding), 0, 8, nullptr},
    {"user.padding_y", VALUE_INT, FIELD(user_padding_y), 0, 3, nullptr},
    {"answer.padding", VALUE_INT, FIELD(answer_padding), 0, 8, nullptr},
    {"answer.padding_y", VALUE_INT, FIELD(answer_padding_y), 0, 3, nullptr},
    {"tool.padding", VALUE_INT, FIELD(tool_padding), 0, 8, nullptr},
    {"tool.padding_y", VALUE_INT, FIELD(tool_padding_y), 0, 3, nullptr},
    {"prompt.padding", VALUE_INT, FIELD(prompt_padding), 0, 8, nullptr},
    {"prompt.padding_y", VALUE_INT, FIELD(prompt_padding_y), 0, 3, nullptr},
    {"tool.spacing", VALUE_INT, FIELD(tool_spacing), 0, 3, nullptr},
    {"scroll.lines", VALUE_INT, FIELD(scroll_lines), 1, 50, nullptr},
    {"prompt.min_rows", VALUE_INT, FIELD(prompt_min_rows), 1, 50, nullptr},
    {"prompt.max_percent", VALUE_INT, FIELD(prompt_max_percent), 0, 90, nullptr},
    {"prompt.border_style", VALUE_CHOICE, FIELD(prompt_border_style), 0, 0, rule_choices},
    {"header.left", VALUE_TEMPLATE, FIELD(header_left), 0, 0, nullptr},
    {"header.right", VALUE_TEMPLATE, FIELD(header_right), 0, 0, nullptr},
    {"welcome.position", VALUE_CHOICE, FIELD(welcome_position), 0, 0, position_choices},
    {"board.padding", VALUE_INT, FIELD(board_padding), 0, 8, nullptr},
    {"board.gap", VALUE_INT, FIELD(board_gap), 0, 2, nullptr},
    {"board.new", VALUE_GLYPH, FIELD(board_new), 0, 0, nullptr},
    {"board.failed", VALUE_GLYPH, FIELD(board_failed), 0, 0, nullptr},
    {"board_title", VALUE_COLOR, FIELD(board_title), 0, 0, nullptr},
    {"board_heading", VALUE_COLOR, FIELD(board_heading), 0, 0, nullptr},
    {"board_selected", VALUE_COLOR, FIELD(board_selected), 0, 0, nullptr},
    {"board_highlight", VALUE_COLOR, FIELD(board_highlight), 0, 0, nullptr},
    {"board_new_color", VALUE_COLOR, FIELD(board_new_color), 0, 0, nullptr},
    {"board_failed_color", VALUE_COLOR, FIELD(board_failed_color), 0, 0, nullptr},
    {"header_text", VALUE_COLOR, FIELD(header_text), 0, 0, nullptr},
    {"header_background", VALUE_COLOR, FIELD(header_background), 0, 0, nullptr},
    {"layout.margin", VALUE_INT, FIELD(margin), 0, 8, nullptr},
    {"layout.gap", VALUE_INT, FIELD(gap), 0, 2, nullptr},
    {"user.panel", VALUE_BOOL, FIELD(user_panel), 0, 0, nullptr},
    {"prompt.panel", VALUE_BOOL, FIELD(prompt_panel), 0, 0, nullptr},
    {"panel.edges", VALUE_BOOL, FIELD(panel_edges), 0, 0, nullptr},
    {"panel.rail", VALUE_BOOL, FIELD(panel_rail), 0, 0, nullptr},
    {"user.bold", VALUE_BOOL, FIELD(user_bold), 0, 0, nullptr},
    {"prompt.border", VALUE_CHOICE, FIELD(prompt_border), 0, 0, border_choices},
    {"prompt.max_rows", VALUE_INT, FIELD(prompt_max_rows), 1, 50, nullptr},

    {"footer.left", VALUE_TEMPLATE, FIELD(footer_left), 0, 0, nullptr},
    {"footer.right", VALUE_TEMPLATE, FIELD(footer_right), 0, 0, nullptr},
    {"footer.mode", VALUE_CHOICE, FIELD(footer_mode), 0, 0, mode_choices},
    {"footer.gap", VALUE_INT, FIELD(footer_gap), 0, 2, nullptr},

    {"tool.title", VALUE_TOOL_TEMPLATE, FIELD(tool_title), 0, 0, nullptr},
    {"tool.output_rows", VALUE_INT, FIELD(tool_output_rows), 0, 20, nullptr},
    {"tool.compact", VALUE_BOOL, FIELD(tool_compact), 0, 0, nullptr},
    {"tool.hide_output", VALUE_HIDE_OUTPUT, FIELD(hidden_outputs), 0, 0, nullptr},
    {"thinking", VALUE_BOOL, FIELD(thinking), 0, 0, nullptr},

    {"spinner.frames", VALUE_TEXT, FIELD(spinner_frames), 0, 0, nullptr},
    {"spinner.interval", VALUE_INT, FIELD(spinner_interval_ms), 16, 5000, nullptr},
    {"spinner.word", VALUE_LIST, FIELD(spinner_words), 0, 0, nullptr},
    {"spinner.rotate", VALUE_INT, FIELD(spinner_rotate_s), 0, 3600, nullptr},
    {"spinner.pulse", VALUE_COLOR, FIELD(spinner_pulse), 0, 0, nullptr},
    {"spinner.shimmer", VALUE_BOOL, FIELD(spinner_shimmer), 0, 0, nullptr},
    {"spinner.summaries", VALUE_BOOL, FIELD(spinner_summaries), 0, 0, nullptr},
    {"spinner.fragments", VALUE_BOOL, FIELD(spinner_fragments), 0, 0, nullptr},
    {"spinner.stats", VALUE_BOOL, FIELD(spinner_stats), 0, 0, nullptr},
    {"done.word", VALUE_LIST, FIELD(done_words), 0, 0, nullptr},
    {"done.rules", VALUE_BOOL, FIELD(done_rules), 0, 0, nullptr},
    {"done.fade", VALUE_BOOL, FIELD(done_fade), 0, 0, nullptr},
    {"done.clock", VALUE_BOOL, FIELD(done_clock), 0, 0, nullptr},
    {"done.align", VALUE_CHOICE, FIELD(done_align), 0, 0, align_choices},

    {"welcome", VALUE_BOOL, FIELD(welcome), 0, 0, nullptr},
    {"welcome.title", VALUE_TEMPLATE, FIELD(welcome_title), 0, 0, nullptr},
    {"welcome.line", VALUE_TEMPLATE_LIST, FIELD(welcome_lines), 0, 0, nullptr},
    {"welcome.art", VALUE_ART, 0, 0, 0, nullptr},
    {"welcome.blink", VALUE_BLINK, 0, 0, 0, nullptr},
    {"welcome.glint", VALUE_COLOR, FIELD(glint), 0, 0, nullptr},
    {"welcome.gesture", VALUE_GESTURE, 0, 16, 5000, nullptr},
    {"welcome.frame", VALUE_FRAME, 0, 0, 0, nullptr},
    {"welcome.row", VALUE_ROW, 0, 0, 0, nullptr},
    {"welcome.intro", VALUE_INTRO, 0, 1, theme_max_gestures, nullptr},
    {"welcome.keep", VALUE_BOOL, FIELD(welcome_keep), 0, 0, nullptr},
    {"welcome.renderer", VALUE_WIDGET, FIELD(welcome_widget), 0, 0, nullptr},
    {"welcome.transition", VALUE_CHOICE, FIELD(transition), 0, 0, transition_choices},
    {"welcome.transition.ms", VALUE_INT, FIELD(transition_ms), 50, 5000, nullptr},
};
constexpr int key_count = (int)(sizeof key_specs / sizeof key_specs[0]);

static const char *const general_variables[] = {"mode", "model", "effort", "path", "chat", "usage", "elapsed",
                                                nullptr};
static const char *const tool_variables[] = {"name", "Name", "detail", nullptr};

// ---- Parsing ------------------------------------------------------------

typedef struct {
    Theme *theme;
    Buf *reason;
    size_t line_number;
    // Keys already set in this file, so each is set once.
    bool seen[key_count];
    // The gesture and frame that welcome.frame and welcome.row add to.
    bool in_gesture;
    bool in_frame;
} Parser;

[[gnu::format(printf, 2, 3)]] static bool fail(Parser *parser, const char *format, ...)
{
    char message[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(message, sizeof message, format, arguments);
    va_end(arguments);
    buf_clear(parser->reason);
    bool ok = buf_appendf(parser->reason, "line %zu: %s", parser->line_number, message);
    if (!ok) {
        report("line %zu: %s", parser->line_number, message);
    }
    return false;
}

static bool is_space(char character)
{
    return character == ' ' || character == '\t' || character == '\r';
}

static int hex_value(char character)
{
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

static bool parse_int(const char *text, size_t length, int *out)
{
    if (length == 0 || length > 6) {
        return false;
    }
    int value = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        value = value * 10 + (text[i] - '0');
    }
    *out = value;
    return true;
}

static bool parse_color(const char *text, size_t length, uint32_t *out)
{
    if (length == 7 && memcmp(text, "default", 7) == 0) {
        *out = color_default;
        return true;
    }
    int index;
    if (length <= 3 && parse_int(text, length, &index) && index <= 255) {
        *out = color_indexed + (uint32_t)index;
        return true;
    }
    if (length != 7 || text[0] != '#') {
        return false;
    }
    uint32_t value = 0;
    for (size_t i = 1; i < 7; i++) {
        int digit = hex_value(text[i]);
        if (digit < 0) {
            return false;
        }
        value = (value << 4) | (uint32_t)digit;
    }
    *out = value;
    return true;
}

static bool store_text(Parser *parser, const char *text, size_t length, ThemeText *out)
{
    Buf *strings = &parser->theme->strings;
    out->offset = (uint32_t)strings->length;
    out->length = (uint32_t)length;
    // Each piece ends in a zero byte so it can be used as a C string.
    if (!buf_append(strings, text, length) || !buf_append(strings, "", 1)) {
        return fail(parser, "the theme is too large");
    }
    return true;
}

// Text must be UTF-8 without control characters.
static bool check_text(Parser *parser, const char *text, size_t length)
{
    size_t position = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        size_t used = utf8_decode(text + position, length - position, &codepoint);
        if (codepoint == 0xfffd && !(used == 3 && memcmp(text + position, "\xef\xbf\xbd", 3) == 0)) {
            return fail(parser, "the value is not valid UTF-8");
        }
        if (codepoint < 0x20 || codepoint == 0x7f) {
            return fail(parser, "the value holds a control character");
        }
        position += used;
    }
    return true;
}

static bool check_template(Parser *parser, const char *text, size_t length, const char *const *variables)
{
    size_t position = 0;
    while (position < length) {
        if (text[position] != '{') {
            position++;
            continue;
        }
        const char *close = memchr(text + position, '}', length - position);
        if (close == nullptr) {
            return fail(parser, "a { has no closing }");
        }
        size_t name_start = position + 1;
        size_t name_length = (size_t)(close - text) - name_start;
        bool known = false;
        for (size_t i = 0; variables[i] != nullptr; i++) {
            if (strlen(variables[i]) == name_length && memcmp(variables[i], text + name_start, name_length) == 0) {
                known = true;
            }
        }
        if (!known) {
            Buf names;
            buf_init(&names, 512);
            for (size_t i = 0; variables[i] != nullptr; i++) {
                // Only the message is cut short if this fails.
                bool ok = buf_appendf(&names, " {%s}", variables[i]);
                (void)ok;
            }
            bool result = fail(parser, "there is no {%.*s} here; these are:%s", (int)name_length, text + name_start,
                               names.data);
            buf_free(&names);
            return result;
        }
        position = (size_t)(close - text) + 1;
    }
    return true;
}

static bool add_to_list(Parser *parser, ThemeList *list, const char *text, size_t length)
{
    if (list->count == theme_max_list) {
        return fail(parser, "a list holds at most %d items", theme_max_list);
    }
    if (!store_text(parser, text, length, &list->items[list->count])) {
        return false;
    }
    list->count++;
    return true;
}

static bool add_art_row(Parser *parser, ThemeText *rows, int *count, const char *text, size_t length)
{
    if (*count == theme_max_art_rows) {
        return fail(parser, "a picture has at most %d rows", theme_max_art_rows);
    }
    if (!store_text(parser, text, length, &rows[*count])) {
        return false;
    }
    (*count)++;
    return true;
}

static bool set_value(Parser *parser, int key_index, const char *value, size_t length)
{
    const KeySpec *spec = &key_specs[key_index];
    Theme *theme = parser->theme;
    char *field = (char *)theme + spec->offset;
    // Settings may be set once per file; lists and pictures are replaced by
    // the first item a file gives and then added to.
    bool first_time = !parser->seen[key_index];
    parser->seen[key_index] = true;
    bool is_list = spec->kind == VALUE_LIST || spec->kind == VALUE_TEMPLATE_LIST || spec->kind == VALUE_ART ||
                   spec->kind == VALUE_BLINK || spec->kind == VALUE_GESTURE || spec->kind == VALUE_FRAME ||
                   spec->kind == VALUE_ROW || spec->kind == VALUE_INTRO || spec->kind == VALUE_HIDE_OUTPUT;
    if (!first_time && !is_list) {
        return fail(parser, "%s is set twice", spec->key);
    }
    if (spec->kind != VALUE_COLOR && spec->kind != VALUE_INT && spec->kind != VALUE_GESTURE &&
        spec->kind != VALUE_INTRO && !check_text(parser, value, length)) {
        return false;
    }
    switch (spec->kind) {
    case VALUE_COLOR:
        if (!parse_color(value, length, (uint32_t *)field)) {
            return fail(parser, "%.*s is not #rrggbb, 0–255 or default", (int)length, value);
        }
        return true;
    case VALUE_WIDGET: {
        if (length == 0 || length > 255 || (value[0] >= '0' && value[0] <= '9')) {
            return fail(parser, "expected a widget name");
        }
        for (size_t i = 0; i < length; i++) {
            if (!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789", value[i])) {
                return fail(parser, "expected a widget name");
            }
        }
        // A disabled extension must not prevent startup or /extensions.
        theme->welcome_widget = nullptr;
        if (length == 11 && !memcmp(value, "inscription", 11)) {
            theme->welcome_widget = &inscription_widget;
        } else if (length != 3 || memcmp(value, "art", 3) != 0) {
            theme->welcome_widget = extensions_widget(value, length);
        }
        return true;
    }
    case VALUE_GLYPH:
        if (text_width(value, length) > max_glyph_columns) {
            return fail(parser, "a glyph is at most %d columns wide", max_glyph_columns);
        }
        return store_text(parser, value, length, (ThemeText *)field);
    case VALUE_TEMPLATE:
        return check_template(parser, value, length, general_variables) &&
               store_text(parser, value, length, (ThemeText *)field);
    case VALUE_TOOL_TEMPLATE:
        return check_template(parser, value, length, tool_variables) &&
               store_text(parser, value, length, (ThemeText *)field);
    case VALUE_TEXT:
        return store_text(parser, value, length, (ThemeText *)field);
    case VALUE_BOOL:
        if (length == 2 && memcmp(value, "on", 2) == 0) {
            *(bool *)field = true;
            return true;
        }
        if (length == 3 && memcmp(value, "off", 3) == 0) {
            *(bool *)field = false;
            return true;
        }
        return fail(parser, "%s is on or off", spec->key);
    case VALUE_INT: {
        int number = 0;
        if (!parse_int(value, length, &number) || number < spec->min || number > spec->max) {
            return fail(parser, "%s is a whole number from %d to %d", spec->key, spec->min, spec->max);
        }
        *(int *)field = number;
        return true;
    }
    case VALUE_CHOICE:
        for (int i = 0; spec->choices[i] != nullptr; i++) {
            if (strlen(spec->choices[i]) == length && memcmp(spec->choices[i], value, length) == 0) {
                *(int *)field = i;
                return true;
            }
        }
        return fail(parser, "%.*s is not a choice for %s", (int)length, value, spec->key);
    case VALUE_LIST:
    case VALUE_HIDE_OUTPUT:
        if (first_time) {
            ((ThemeList *)field)->count = 0;
        }
        return add_to_list(parser, (ThemeList *)field, value, length);
    case VALUE_TEMPLATE_LIST:
        if (first_time) {
            ((ThemeList *)field)->count = 0;
        }
        return check_template(parser, value, length, general_variables) &&
               add_to_list(parser, (ThemeList *)field, value, length);
    case VALUE_ART:
        if (first_time) {
            theme->art_rows = 0;
        }
        return add_art_row(parser, theme->art, &theme->art_rows, value, length);
    case VALUE_BLINK:
        if (first_time) {
            theme->blink_rows = 0;
        }
        return add_art_row(parser, theme->blink, &theme->blink_rows, value, length);
    case VALUE_GESTURE: {
        int interval = 0;
        if (!parse_int(value, length, &interval) || interval < spec->min || interval > spec->max) {
            return fail(parser, "welcome.gesture is the milliseconds per frame, from %d to %d", spec->min,
                        spec->max);
        }
        if (first_time) {
            theme->gesture_count = 0;
            theme->frame_count = 0;
            theme->frame_row_count = 0;
            theme->intro_count = 0;
        }
        if (theme->gesture_count == theme_max_gestures) {
            return fail(parser, "a theme has at most %d gestures", theme_max_gestures);
        }
        ThemeGesture *gesture = &theme->gestures[theme->gesture_count];
        gesture->interval_ms = interval;
        gesture->first_frame = theme->frame_count;
        gesture->frame_count = 0;
        theme->gesture_count++;
        parser->in_gesture = true;
        parser->in_frame = false;
        return true;
    }
    case VALUE_FRAME:
        if (!parser->in_gesture) {
            return fail(parser, "welcome.frame comes after a welcome.gesture");
        }
        if (length != 0) {
            return fail(parser, "welcome.frame takes no value; its rows follow as welcome.row");
        }
        if (theme->frame_count == theme_max_frames) {
            return fail(parser, "a theme has at most %d frames", theme_max_frames);
        }
        theme->frames[theme->frame_count].first_row = theme->frame_row_count;
        theme->frames[theme->frame_count].row_count = 0;
        theme->frame_count++;
        theme->gestures[theme->gesture_count - 1].frame_count++;
        parser->in_frame = true;
        return true;
    case VALUE_ROW:
        if (!parser->in_frame) {
            return fail(parser, "welcome.row comes after a welcome.frame");
        }
        if (theme->frame_row_count == theme_max_frame_rows) {
            return fail(parser, "a theme has at most %d frame rows", theme_max_frame_rows);
        }
        if (theme->frames[theme->frame_count - 1].row_count == theme_max_art_rows) {
            return fail(parser, "a frame has at most %d rows", theme_max_art_rows);
        }
        if (!store_text(parser, value, length, &theme->frame_rows[theme->frame_row_count])) {
            return false;
        }
        theme->frame_row_count++;
        theme->frames[theme->frame_count - 1].row_count++;
        return true;
    case VALUE_INTRO: {
        int number = 0;
        if (!parse_int(value, length, &number) || number < 1) {
            return fail(parser, "welcome.intro is a gesture number, counting from 1");
        }
        if (first_time) {
            theme->intro_count = 0;
        }
        if (theme->intro_count == theme_max_list) {
            return fail(parser, "welcome.intro holds at most %d gestures", theme_max_list);
        }
        theme->intro[theme->intro_count] = number;
        theme->intro_count++;
        return true;
    }
    }
    return fail(parser, "unhandled key %s", spec->key);
}

// tool.title.NAME: a title for one tool.
static bool set_tool_title(Parser *parser, const char *tool, size_t tool_length, const char *value, size_t length)
{
    Theme *theme = parser->theme;
    if (tool_length == 0) {
        return fail(parser, "tool.title. needs a tool name after it");
    }
    if (!check_template(parser, value, length, tool_variables)) {
        return false;
    }
    for (int i = 0; i < theme->tool_title_count; i++) {
        ThemeToolTitle *title = &theme->tool_titles[i];
        if (title->name.length == tool_length && memcmp(theme_text(theme, title->name), tool, tool_length) == 0) {
            return store_text(parser, value, length, &title->title);
        }
    }
    if (theme->tool_title_count == theme_max_tool_titles) {
        return fail(parser, "a theme has at most %d tool titles", theme_max_tool_titles);
    }
    ThemeToolTitle *title = &theme->tool_titles[theme->tool_title_count];
    if (!store_text(parser, tool, tool_length, &title->name) || !store_text(parser, value, length, &title->title)) {
        return false;
    }
    theme->tool_title_count++;
    return true;
}

// The value after the key: quoted (escapes \" and \\) or the trimmed rest.
static bool read_value(Parser *parser, const char *text, size_t length, Buf *out)
{
    buf_clear(out);
    if (length == 0 || text[0] != '"') {
        return buf_append(out, text, length);
    }
    size_t position = 1;
    while (position < length && text[position] != '"') {
        char character = text[position];
        if (character == '\\') {
            if (position + 1 >= length || (text[position + 1] != '"' && text[position + 1] != '\\')) {
                return fail(parser, "in quotes, \\ goes only before \" or \\");
            }
            position++;
            character = text[position];
        }
        if (!buf_append(out, &character, 1)) {
            return fail(parser, "the value is too long");
        }
        position++;
    }
    if (position >= length) {
        return fail(parser, "the quote is not closed");
    }
    if (position + 1 != length) {
        return fail(parser, "nothing may follow the closing quote");
    }
    return true;
}

static bool parse_line(Parser *parser, const char *line, size_t length, Buf *value)
{
    size_t start = 0;
    while (start < length && is_space(line[start])) {
        start++;
    }
    size_t end = length;
    while (end > start && is_space(line[end - 1])) {
        end--;
    }
    if (start == end || line[start] == '#') {
        return true;
    }
    size_t key_end = start;
    while (key_end < end && !is_space(line[key_end])) {
        key_end++;
    }
    size_t value_start = key_end;
    while (value_start < end && is_space(line[value_start])) {
        value_start++;
    }
    const char *key = line + start;
    size_t key_length = key_end - start;
    if (!read_value(parser, line + value_start, end - value_start, value)) {
        return false;
    }
    const char *data = value->data;
    if (data == nullptr) {
        data = "";
    }
    const char prefix[] = "tool.title.";
    size_t prefix_length = sizeof prefix - 1;
    if (key_length > prefix_length && memcmp(key, prefix, prefix_length) == 0) {
        return set_tool_title(parser, key + prefix_length, key_length - prefix_length, data, value->length);
    }
    for (int i = 0; i < key_count; i++) {
        if (strlen(key_specs[i].key) == key_length && memcmp(key_specs[i].key, key, key_length) == 0) {
            return set_value(parser, i, data, value->length);
        }
    }
    return fail(parser, "there is no setting named %.*s", (int)key_length, key);
}

bool theme_parse(Theme *theme, const char *text, size_t length, Buf *reason)
{
    Parser parser;
    memset(&parser, 0, sizeof parser);
    parser.theme = theme;
    parser.reason = reason;
    Buf value;
    buf_init(&value, max_theme_bytes);
    bool ok = true;
    size_t start = 0;
    while (ok && start < length) {
        parser.line_number++;
        const char *newline = memchr(text + start, '\n', length - start);
        size_t end = length;
        if (newline != nullptr) {
            end = (size_t)(newline - text);
        }
        ok = parse_line(&parser, text + start, end - start, &value);
        start = end + 1;
    }
    buf_free(&value);
    if (!ok) {
        return false;
    }
    for (int i = 0; i < theme->intro_count; i++) {
        if (theme->intro[i] > theme->gesture_count) {
            parser.line_number = 0;
            return fail(&parser, "welcome.intro names gesture %d, but there are %d", theme->intro[i],
                        theme->gesture_count);
        }
    }
    for (int i = 0; i < theme->gesture_count; i++) {
        if (theme->gestures[i].frame_count == 0) {
            parser.line_number = 0;
            return fail(&parser, "gesture %d has no frames", i + 1);
        }
    }
    return true;
}

// ---- Using a theme ------------------------------------------------------

const char *theme_text(const Theme *theme, ThemeText text)
{
    if (theme->strings.data == nullptr) {
        return "";
    }
    return theme->strings.data + text.offset;
}

ThemeText theme_tool_title(const Theme *theme, const char *tool_name)
{
    size_t length = strlen(tool_name);
    for (int i = 0; i < theme->tool_title_count; i++) {
        const ThemeToolTitle *title = &theme->tool_titles[i];
        if (title->name.length == length && memcmp(theme_text(theme, title->name), tool_name, length) == 0) {
            return title->title;
        }
    }
    return theme->tool_title;
}

bool theme_hides_output(const Theme *theme, const char *tool_name)
{
    for (int i = 0; i < theme->hidden_outputs.count; i++) {
        if (strcmp(theme_text(theme, theme->hidden_outputs.items[i]), tool_name) == 0) {
            return true;
        }
    }
    return false;
}

bool template_expand(const char *template_text, const TemplateVariable *variables, int count, Buf *out)
{
    size_t length = strlen(template_text);
    size_t position = 0;
    while (position < length) {
        const char *open = memchr(template_text + position, '{', length - position);
        if (open == nullptr) {
            return buf_append(out, template_text + position, length - position);
        }
        size_t open_at = (size_t)(open - template_text);
        if (!buf_append(out, template_text + position, open_at - position)) {
            return false;
        }
        const char *close = memchr(open, '}', length - open_at);
        if (close == nullptr) {
            return buf_append(out, open, length - open_at);
        }
        size_t name_length = (size_t)(close - open) - 1;
        for (int i = 0; i < count; i++) {
            if (strlen(variables[i].name) == name_length && memcmp(variables[i].name, open + 1, name_length) == 0) {
                if (!buf_append_str(out, variables[i].value)) {
                    return false;
                }
                break;
            }
        }
        position = (size_t)(close - template_text) + 1;
    }
    return true;
}

// ---- Files --------------------------------------------------------------

void theme_free(Theme *theme)
{
    buf_free(&theme->strings);
}

bool theme_builtin(Theme *theme)
{
    memset(theme, 0, sizeof *theme);
    // Unset: expanded calls touch; standalone tool summaries use layout.gap.
    theme->tool_spacing = -1;
    for (int i = 0; i < key_count; i++) {
        if (key_specs[i].kind == VALUE_COLOR) {
            uint32_t *color = (uint32_t *)((char *)theme + key_specs[i].offset);
            *color = color_inherit;
        }
    }
    buf_init(&theme->strings, max_strings_bytes);
    Buf reason;
    buf_init(&reason, 1024);
    bool ok = theme_parse(theme, builtin_theme, sizeof builtin_theme - 1, &reason);
    if (!ok) {
        report("the built-in theme is broken: %s", reason.data);
        theme_free(theme);
    }
    buf_free(&reason);
    return ok;
}

static bool valid_name(const char *name)
{
    size_t length = strlen(name);
    if (length == 0 || length >= max_name_bytes) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        char character = name[i];
        bool allowed = (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') ||
                       character == '-' || character == '_';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

static bool config_path(const char *relative, char *out, size_t size)
{
    char directory[4096];
    if (!phi_directory(XDG_CONFIG, directory, sizeof directory)) {
        return false;
    }
    int needed = snprintf(out, size, "%s/%s", directory, relative);
    if (needed < 0 || (size_t)needed >= size) {
        report("the configuration path is too long");
        return false;
    }
    return true;
}

static bool load_default(Theme *theme)
{
    if (!theme_builtin(theme)) {
        return false;
    }
    Buf reason;
    buf_init(&reason, 1024);
    bool ok = theme_parse(theme, default_theme, sizeof default_theme - 1, &reason);
    if (!ok) {
        report("the default theme is broken: %s", reason.data);
        theme_free(theme);
    }
    buf_free(&reason);
    return ok;
}

static bool load_base(Theme *theme, const char *name)
{
    if (!valid_name(name)) {
        report("theme names use a-z, 0-9, - and _: %s", name);
        return false;
    }
    char relative[128];
    snprintf(relative, sizeof relative, "themes/%s", name);
    char path[4200];
    if (!config_path(relative, path, sizeof path)) {
        return false;
    }
    if (access(path, F_OK) != 0 && errno == ENOENT) {
        if (strcmp(name, "phi") == 0) {
            return load_default(theme);
        }
        report("there is no theme named %s (looked for %s)", name, path);
        return false;
    }
    return theme_load_file(theme, path);
}

bool theme_load_file(Theme *theme, const char *path)
{
    if (!theme_builtin(theme)) {
        return false;
    }
    Buf text;
    buf_init(&text, max_theme_bytes);
    if (!read_file(path, &text, max_theme_bytes)) {
        buf_free(&text);
        theme_free(theme);
        return false;
    }
    Buf reason;
    buf_init(&reason, 1024);
    bool ok = theme_parse(theme, text.data, text.length, &reason);
    if (!ok) {
        report("theme %s, %s", path, reason.data);
        theme_free(theme);
    }
    buf_free(&reason);
    buf_free(&text);
    return ok;
}

bool theme_load_named(Theme *theme, const char *name)
{
    if (!load_base(theme, name)) {
        return false;
    }
    Buf overrides, reason;
    buf_init(&overrides, max_theme_bytes);
    buf_init(&reason, 1024);
    bool ok = rc_values("set", &overrides);
    if (ok && overrides.length) {
        ok = theme_parse(theme, overrides.data, overrides.length, &reason);
        if (!ok) {
            report("phi.config theme overrides: %s", reason.data);
        }
    }
    if (!ok) {
        theme_free(theme);
    }
    buf_free(&overrides);
    buf_free(&reason);
    return ok;
}

bool theme_load(Theme *theme, char *name_out, size_t name_size)
{
    Buf names;
    buf_init(&names, max_name_bytes);
    bool ok = rc_values("theme", &names);
    const char *name = "phi";
    if (ok && names.length) {
        names.data[names.length - 1] = '\0';
        name = names.data;
        if (!valid_name(name)) {
            report("expected one theme name in phi.config");
            ok = false;
        }
    }
    if (ok) {
        snprintf(name_out, name_size, "%s", name);
        ok = theme_load_named(theme, name);
    }
    buf_free(&names);
    return ok;
}

bool theme_select(const char *name)
{
    return valid_name(name) && rc_update("theme", nullptr, name);
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

bool theme_list(Buf *out)
{
    bool ok = buf_append_str(out, "phi\n");
    char path[4200];
    if (!ok || !config_path("themes", path, sizeof path)) {
        return false;
    }
    DIR *directory = opendir(path);
    if (directory == nullptr) {
        // No themes folder: only the built-in theme exists.
        return errno == ENOENT;
    }
    char *names[256];
    int count = 0;
    while (count < 256) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == nullptr) {
            if (errno != 0) {
                report("reading directory: %s", strerror(errno));
                ok = false;
            }
            break;
        }
        if (valid_name(entry->d_name) && strcmp(entry->d_name, "phi") != 0) {
            names[count] = strdup(entry->d_name);
            if (names[count] == nullptr) {
                ok = false;
                break;
            }
            count++;
        }
    }
    closedir(directory);
    qsort(names, (size_t)count, sizeof names[0], compare_names);
    for (int i = 0; i < count; i++) {
        ok = ok && buf_append_str(out, names[i]) && buf_append_str(out, "\n");
        free(names[i]);
    }
    return ok;
}
