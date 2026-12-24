// Themes: how Phi looks, from colours to glyphs, layout, the status line,
// the welcome picture and its animations, and the spinner.
//
// A theme is a plain text file, one setting per line:
//
//   # comment
//   accent          #d77757
//   glyph.prompt    ❯
//   footer.left     "  -- {mode} --"
//   spinner.word    Pondering…
//   spinner.word    Noodling…
//
// The value is the rest of the line. Put it in double quotes to keep
// spaces at either end (\" and \\ inside quotes); "" is empty. A key that
// takes a list (spinner.word, welcome.art, ...) is repeated, once per item.
//
// Phi's built-in theme "phi" is written in this same format (see theme.c).
// Other themes live in ~/.config/phi2/themes/NAME and change only what they
// set: a list they set replaces the built-in list. ~/.config/phi2/phi.config
// holds the name of the theme in use; /theme NAME changes it.
//
// An unknown key, a bad value, or a key set twice is an error that names
// the line. docs/themes.md lists every key.
#pragma once

#include "screen.h"
#include "util.h"

// Omitted semantic colours follow the base palette even after phi.config
// overrides. This differs from explicitly asking for the terminal default.
constexpr uint32_t color_inherit = 0x03000000u;

static inline uint32_t theme_color(uint32_t role, uint32_t base)
{
    if (role == color_inherit) {
        return base;
    }
    return role;
}

// A piece of text kept in the theme's string store.
typedef struct {
    uint32_t offset;
    uint32_t length;
} ThemeText;

typedef enum {
    ANCHOR_BOTTOM,
    ANCHOR_TOP,
} Anchor;

typedef enum {
    BORDER_NONE,
    BORDER_ABOVE,
    BORDER_BOTH,
} PromptBorder;

typedef enum {
    ALIGN_LEFT,
    ALIGN_RIGHT,
} DoneAlign;

typedef enum {
    MODE_STYLE_PLAIN,
    MODE_STYLE_COLOR,
    MODE_STYLE_BADGE,
} ModeStyle;

typedef enum {
    TRANSITION_NONE,
    TRANSITION_SLIDE,
    TRANSITION_DISSOLVE,
    TRANSITION_COLLAPSE,
} Transition;

constexpr int theme_max_list = 32;
constexpr int theme_max_art_rows = 16;
constexpr int theme_max_gestures = 16;
constexpr int theme_max_frames = 128;
constexpr int theme_max_frame_rows = 1024;
constexpr int theme_max_tool_titles = 16;

typedef struct {
    // The frames' rows are frame_rows[first_row .. first_row + row_count).
    int first_row;
    int row_count;
} ThemeFrame;

typedef struct {
    int interval_ms;
    int first_frame;
    int frame_count;
} ThemeGesture;

typedef struct {
    ThemeText name;
    ThemeText title;
} ThemeToolTitle;

typedef struct {
    ThemeText items[theme_max_list];
    int count;
} ThemeList;

typedef struct {
    // Every ThemeText points into this.
    Buf strings;

    // Base palette: RGB, indexed or terminal default.
    uint32_t background;
    uint32_t text;
    uint32_t muted;
    uint32_t faint;
    uint32_t accent;
    uint32_t user_text;
    // The raised layer behind the prompt and your messages.
    uint32_t panel;
    uint32_t user_glyph;
    uint32_t reasoning;
    uint32_t code;
    uint32_t code_background;
    uint32_t tool;
    uint32_t tool_text;
    uint32_t success;
    uint32_t error;
    uint32_t spinner;
    uint32_t insert;
    uint32_t normal;
    uint32_t visual;
    uint32_t selection;
    // The welcome picture (key "art").
    uint32_t art_color;
    // A light that runs down the picture before the intro and at idle; unset
    // means none (key "welcome.glint").
    uint32_t glint;

    // Optional semantic colours.
    uint32_t border;
    uint32_t user_background;
    uint32_t prompt_background;
    uint32_t prompt_text;
    uint32_t prompt_command;
    uint32_t replace;
    uint32_t footer_text;
    uint32_t footer_background;
    uint32_t reply_glyph;
    uint32_t heading;
    uint32_t bullet;
    uint32_t quote;
    uint32_t table_border;
    uint32_t inline_code;
    uint32_t inline_code_background;
    uint32_t code_text;
    uint32_t code_label;
    uint32_t syntax_keyword;
    uint32_t syntax_function;
    uint32_t syntax_number;
    uint32_t syntax_string;
    uint32_t syntax_comment;
    uint32_t syntax_operator;
    uint32_t diff_added;
    uint32_t diff_removed;
    uint32_t diff_context;
    uint32_t diff_added_background;
    uint32_t diff_removed_background;
    uint32_t diff_context_background;
    uint32_t tool_heading;
    uint32_t tool_background;
    uint32_t tool_success;
    uint32_t tool_error;
    uint32_t tool_rule;
    uint32_t tool_summary;
    uint32_t tool_hover;
    uint32_t welcome_title_color;
    uint32_t welcome_text;

    // Glyphs; empty means none.
    ThemeText glyph_prompt;
    ThemeText glyph_user;
    ThemeText glyph_reply;
    ThemeText glyph_tool;
    ThemeText glyph_output;
    ThemeText glyph_bullet;
    ThemeText glyph_done;
    ThemeText glyph_notice;
    // After a tool call's title: it worked, or it failed.
    ThemeText glyph_ok;
    ThemeText glyph_fail;

    // Layout.
    Anchor anchor;
    int margin;
    int gap;
    int transcript_max_width;
    int user_padding;
    int user_padding_y;
    int answer_padding;
    int answer_padding_y;
    int tool_padding;
    int tool_padding_y;
    int prompt_padding;
    int prompt_padding_y;
    int tool_spacing;
    int scroll_lines;
    int prompt_min_rows;
    int prompt_max_percent;
    enum { RULE_SINGLE, RULE_HEAVY, RULE_DOUBLE } prompt_border_style;
    ThemeText header_left;
    ThemeText header_right;
    enum { WELCOME_CENTER, WELCOME_TOP, WELCOME_BOTTOM } welcome_position;
    int board_padding;
    int board_gap;
    ThemeText board_new;
    ThemeText board_failed;
    uint32_t board_title;
    uint32_t board_heading;
    uint32_t board_selected;
    uint32_t board_highlight;
    uint32_t board_new_color;
    uint32_t board_failed_color;
    uint32_t header_text;
    uint32_t header_background;
    // Your messages, and the prompt, sit on the panel.
    bool user_panel;
    bool prompt_panel;
    // Half-height rows of the panel's colour above and below it.
    bool panel_edges;
    // The user and prompt glyphs run down every row, not just the first.
    bool panel_rail;
    bool user_bold;
    PromptBorder prompt_border;
    int prompt_max_rows;

    // The status line.
    ThemeText footer_left;
    ThemeText footer_right;
    ModeStyle footer_mode;
    // Blank rows between the prompt and the status line.
    int footer_gap;

    // Tools.
    ThemeText tool_title;
    ThemeToolTitle tool_titles[theme_max_tool_titles];
    int tool_title_count;
    int tool_output_rows;
    bool tool_compact;
    ThemeList hidden_outputs;
    bool thinking;

    // The spinner, shown at the bottom of the chat while a turn runs.
    ThemeText spinner_frames;
    int spinner_interval_ms;
    ThemeList spinner_words;
    int spinner_rotate_s;
    uint32_t spinner_pulse; // Optional peak colour for the rolling highlight.
    bool spinner_shimmer;
    bool spinner_stats;
    bool spinner_fragments;
    bool spinner_summaries;

    // The line left after a turn: "✻ Baked for 12s · done 1:36 PM".
    ThemeList done_words;
    bool done_clock;
    bool done_fade;
    bool done_rules;
    DoneAlign done_align;

    // The welcome block, first in every chat.
    bool welcome;
    const struct ExtensionWidget *welcome_widget;
    ThemeText welcome_title;
    ThemeList welcome_lines;
    ThemeText art[theme_max_art_rows];
    int art_rows;
    ThemeText blink[theme_max_art_rows];
    int blink_rows;
    ThemeGesture gestures[theme_max_gestures];
    int gesture_count;
    ThemeFrame frames[theme_max_frames];
    int frame_count;
    ThemeText frame_rows[theme_max_frame_rows];
    int frame_row_count;
    // Gesture numbers (from 1) played once when Phi opens.
    int intro[theme_max_list];
    int intro_count;
    bool welcome_keep;
    Transition transition;
    int transition_ms;
} Theme;

void theme_free(Theme *theme);

// Shared base for theme files and the default Phi overlay.
[[nodiscard]] bool theme_builtin(Theme *theme);

// A standalone theme file over the built-in defaults, without phi.config.
[[nodiscard]] bool theme_load_file(Theme *theme, const char *path);

// The named theme over the built-in theme, then inline phi.config settings.
[[nodiscard]] bool theme_load_named(Theme *theme, const char *name);

// Loads the theme named in ~/.config/phi2/phi.config, or "phi".
[[nodiscard]] bool theme_load(Theme *theme, char *name_out, size_t name_size);

// Makes name the theme in use from now on (load it first).
[[nodiscard]] bool theme_select(const char *name);

// Appends the names of the available themes, one per line.
[[nodiscard]] bool theme_list(Buf *out);

// Parses theme text over *theme. On failure, reason names the line.
[[nodiscard]] bool theme_parse(Theme *theme, const char *text, size_t length, Buf *reason);

// The text of a ThemeText.
const char *theme_text(const Theme *theme, ThemeText text);

// The title template for a tool: its own, or tool.title.
ThemeText theme_tool_title(const Theme *theme, const char *tool_name);
// True if the tool's output is not shown.
bool theme_hides_output(const Theme *theme, const char *tool_name);

// Template variables: {name} becomes value.
typedef struct {
    const char *name;
    const char *value;
} TemplateVariable;

// Expands {name} in template from variables. Unknown names were refused
// when the theme was loaded, so they expand to nothing here.
[[nodiscard]] bool template_expand(const char *template_text, const TemplateVariable *variables, int count,
                                   Buf *out);
