#include "ui_internal.h"
#include "composer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

constexpr long long done_hold_ms = 3000;
// How long the welcome takes to slide from the middle to its place.
constexpr long long welcome_slide_ms = 350;

// Empty cells: the theme's background.
static Style fill_style(const Ui *ui)
{
    Style style = {color_default, ui->theme.background, 0};
    return style;
}

// Formats a token count: 950, 12.3k, 1.2M.
static void format_tokens(long long tokens, char *out, size_t size)
{
    if (tokens < 1000) {
        snprintf(out, size, "%lld", tokens);
    } else if (tokens < 1000000) {
        snprintf(out, size, "%.1fk", (double)tokens / 1000.0);
    } else {
        snprintf(out, size, "%.1fM", (double)tokens / 1000000.0);
    }
}

// The values of {mode}, {model}, … for the footer and the welcome.
typedef struct {
    TemplateVariable list[7];
    char chat[64];
    char usage[128];
    char elapsed[32];
} Variables;

static void fill_variables(const Ui *ui, Variables *variables)
{
    const char *mode = "INSERT";
    switch (ui->editor.mode) {
    case MODE_INSERT:
        break;
    case MODE_REPLACE:
        mode = "REPLACE";
        break;
    case MODE_VISUAL_BLOCK:
        mode = "VISUAL BLOCK";
        break;
    case MODE_NORMAL:
        mode = "NORMAL";
        break;
    case MODE_VISUAL:
        mode = "VISUAL";
        break;
    case MODE_VISUAL_LINE:
        mode = "VISUAL LINE";
        break;
    }
    snprintf(variables->chat, sizeof variables->chat, "new chat");
    if (ui->has_chat) {
        snprintf(variables->chat, sizeof variables->chat, "%s", ui->chat.id);
    }
    variables->usage[0] = '\0';
    if (ui->input_tokens > 0) {
        char context[32];
        format_tokens(ui->input_tokens, context, sizeof context);
        long long percent = ui->cached_tokens * 100 / ui->input_tokens;
        snprintf(variables->usage, sizeof variables->usage, "%s context · %lld%% cached", context, percent);
    } else if (ui->has_chat && ui->chat.context_tokens > 0) {
        // Not seen live: what the chat recorded at its last response.
        char context[32];
        format_tokens(ui->chat.context_tokens, context, sizeof context);
        snprintf(variables->usage, sizeof variables->usage, "%s context", context);
    }
    variables->elapsed[0] = '\0';
    if (ui_turn_running(ui)) {
        format_duration(monotonic_ms() - ui->turn.started_ms, variables->elapsed, sizeof variables->elapsed);
    }
    variables->list[0] = (TemplateVariable){"mode", mode};
    variables->list[1] = (TemplateVariable){"model", ui->model};
    variables->list[2] = (TemplateVariable){"effort", ui->effort};
    variables->list[3] = (TemplateVariable){"path", ui->path};
    variables->list[4] = (TemplateVariable){"chat", variables->chat};
    variables->list[5] = (TemplateVariable){"usage", variables->usage};
    variables->list[6] = (TemplateVariable){"elapsed", variables->elapsed};
}

static bool welcome_shown(const Ui *ui)
{
    return ui->theme.welcome && !ui->welcome_gone;
}

// Passes one row, bottom first. It is kept, as a copy of cells (or blank
// if nullptr), only if it falls in the visible window.
static bool push_row(Ui *ui, const Cell *cells)
{
    int index = ui->seen_rows;
    ui->seen_rows++;
    if (index < ui->skip_rows || index >= ui->skip_rows + ui->keep_rows) {
        return true;
    }
    Rows *rows = &ui->collected;
    if (rows->count == rows->capacity) {
        int capacity = rows->capacity * 2;
        if (capacity == 0) {
            capacity = 64;
        }
        Cell *grown = realloc(rows->cells, (size_t)capacity * (size_t)rows->width * sizeof *grown);
        if (grown == nullptr) {
            report("out of memory drawing the chat");
            return false;
        }
        rows->cells = grown;
        rows->capacity = capacity;
    }
    Cell *row = rows_at(rows, rows->count);
    if (cells != nullptr) {
        memcpy(row, cells, (size_t)rows->width * sizeof *row);
    } else {
        for (int i = 0; i < rows->width; i++) {
            row[i].codepoint = ' ';
            row[i].style = fill_style(ui);
            row[i].width = 1;
        }
    }
    rows->count++;
    return true;
}

static bool window_full(const Ui *ui)
{
    return ui->seen_rows >= ui->skip_rows + ui->keep_rows;
}

// Adds the rows in ui->block_rows, a block of kind, bottom row first, with
// the theme's gap to the block below it (after, if have_after).
static bool push_block(Ui *ui, BlockKind kind, bool *have_after, BlockKind *after)
{
    if (ui->block_rows.count == 0) {
        return true;
    }
    int gap = 0;
    if (*have_after) {
        gap = transcript_gap(&ui->theme, kind, *after);
    } else if (kind == BLOCK_ANSWER && !ui->theme.prompt_panel && !ui->theme.answer_padding_y &&
               ui->theme.prompt_border != BORDER_NONE && ui->keep_rows > ui->theme.gap) {
        // No duration line or panel gap separates this answer from the composer rule.
        gap = ui->theme.gap;
    }
    for (int i = 0; i < gap; i++) {
        if (!push_row(ui, nullptr)) return false;
    }
    *have_after = true;
    *after = kind;
    ui->block_first_row = ui->collected.count;
    for (int i = ui->block_rows.count - 1; i >= 0; i--) {
        if (window_full(ui)) {
            // Still measuring to the anchor, but no more cells are visible.
            ui->seen_rows += i + 1;
            break;
        }
        if (!push_row(ui, rows_at(&ui->block_rows, i))) {
            return false;
        }
    }
    return true;
}

static bool collect_one(Ui *ui, const Block *block, ToolGroup group, bool *have_after, BlockKind *after)
{
    rows_clear(&ui->block_rows, ui->collected.width);
    if (!transcript_layout(block, &ui->theme, &ui->block_rows)) {
        return false;
    }
    if (!push_block(ui, block->kind, have_after, after)) {
        return false;
    }
    if (block->status == STATUS_RUNNING && ui->collected.count > ui->block_first_row) {
        ui->job_visible = true;
    }
    if (group.end > 0 && ui->block_rows.count > 0) {
        for (int i = ui->block_first_row; i < ui->collected.count; i++) {
            ui->tool_rows[i] = group;
        }
    }
    return true;
}

static bool collect_activity(Ui *ui, bool *have_after, BlockKind *after)
{
    char text[704];
    ToolGroup group = ui->activity.group;
    size_t end = ui->activity.result_end;
    transcript_activity(&ui->activity, text, sizeof text);
    if (text[0] == '\0') {
        return true;
    }
    // Expansion is keyed by the first call. Later calls join the same run,
    // even when the first call is already open or Ctrl-O expanded everything.
    ToolGroup override = transcript_expanded(&ui->activity, group.first);
    bool toggled = override.end && !override.fold_output;
    if (ui->theme.tool_compact != toggled) {
        Block block = {BLOCK_TOOL_SUMMARY, text, strlen(text), 0, STATUS_NONE};
        return collect_one(ui, &block, group, have_after, after);
    }

    // Replay just the group's calls and results. The block that ended the
    // run may still borrow ui->scratch, so don't overwrite it here.
    ToolActivity open = {.expanded = &group, .expanded_count = 1};
    Buf scratch;
    buf_init(&scratch, ui->scratch.limit_bytes);
    bool ok = true;
    if (end < group.end) end = group.end;
    for (size_t i = end; ok && i > group.first; i--) {
        Block block;
        if (transcript_block(&ui->chat, i - 1, &ui->theme, &block, &scratch, &open) &&
            open.visible.end == group.end && !open.visible.fold_output) {
            ok = collect_one(ui, &block, group, have_after, after);
        }
    }
    buf_free(&scratch);
    return ok;
}

static bool collect_block(Ui *ui, const Block *block, bool *have_after, BlockKind *after)
{
    return collect_activity(ui, have_after, after) && collect_one(ui, block, (ToolGroup){0}, have_after, after);
}

static bool collect_notices_after(Ui *ui, size_t items, bool *have_after, BlockKind *after)
{
    for (size_t i = ui->notice_count; i > 0; i--) {
        const Notice *notice = &ui->notices[i - 1];
        if (notice->after_items != items) {
            continue;
        }
        Block block = {notice->kind, notice->text, strlen(notice->text), 0, STATUS_NONE};
        if (!collect_block(ui, &block, have_after, after)) {
            return false;
        }
    }
    return true;
}

// The same ruled duration can be a history row or a transient completion.
static bool collect_completion(Ui *ui, const RunRecord *run, long long left, bool *have_after, BlockKind *after)
{
    char duration[64], line[96];
    format_duration(run->ended_ms - run->started_ms, duration, sizeof duration);
    snprintf(line, sizeof line, "── %s ──", duration);
    Rows *rows = &ui->block_rows;
    rows_clear(rows, ui->collected.width);
    Style ink = fill_style(ui);
    if (!rows_add(rows, ink)) return false;
    ink.fg = ui->theme.muted;
    if (left < done_fade_ms && ink.fg < color_default && ink.bg < color_default) {
        uint32_t color = 0;
        for (int shift = 0; shift < 24; shift += 8) {
            int fg = (ink.fg >> shift) & 255;
            int bg = (ink.bg >> shift) & 255;
            color |= (uint32_t)(bg + (fg - bg) * left / done_fade_ms) << shift;
        }
        ink.fg = color;
    }
    int column = transcript_margin(&ui->theme, rows->width) + ui->theme.tool_padding;
    if (column + text_width(line, strlen(line)) <= rows->width) {
        rows_put_text(rows, 0, column, line, ink);
    } else {
        rows_put_text(rows, 0, 0, duration, ink);
    }
    return push_block(ui, BLOCK_DONE, have_after, after);
}

// "Baked for 12s · 14:03", as the theme says, for work that ended well.
static void format_done_line(const Ui *ui, const RunRecord *run, char *line, size_t size)
{
    const ThemeList *words = &ui->theme.done_words;
    char duration[64];
    format_duration(run->ended_ms - run->started_ms, duration, sizeof duration);
    // With no words, the line is just the time.
    snprintf(line, size, "%s", duration);
    if (words->count > 0) {
        long long pick = run->ended_ms % words->count;
        if (pick < 0) {
            pick = -pick;
        }
        const char *word = theme_text(&ui->theme, words->items[pick]);
        snprintf(line, size, "%s for %s", word, duration);
    }
    if (ui->theme.done_clock) {
        time_t ended = (time_t)(run->ended_ms / 1000);
        struct tm local;
        char clock[32];
        if (localtime_r(&ended, &local) != nullptr && strftime(clock, sizeof clock, "%H:%M", &local) > 0) {
            size_t used = strlen(line);
            snprintf(line + used, size - used, " · %s", clock);
        }
    }
}

// How runs ended, after this many items: the done line, "stopped", or the
// errors, bottom first.
static bool collect_runs_after(Ui *ui, size_t items, bool *have_after, BlockKind *after)
{
    if (!ui->has_chat) {
        return true;
    }
    for (size_t i = ui->chat.run_count; i > 0; i--) {
        const RunRecord *run = &ui->chat.runs[i - 1];
        if (run->after_items != items) {
            continue;
        }
        bool ok = true;
        switch (run->outcome) {
        case RUN_DONE: {
            if (ui->theme.done_fade) break;
            if (ui->theme.done_rules) {
                if (run->ended_ms - run->started_ms < 60000) break;
                ok = collect_activity(ui, have_after, after) &&
                     collect_completion(ui, run, done_fade_ms, have_after, after);
                break;
            }
            char line[512];
            format_done_line(ui, run, line, sizeof line);
            Block block = {BLOCK_DONE, line, strlen(line), 0, STATUS_NONE};
            ok = collect_block(ui, &block, have_after, after);
            break;
        }
        case RUN_STOPPED: {
            const char stopped[] = "stopped";
            Block block = {BLOCK_NOTICE, stopped, strlen(stopped), 0, STATUS_NONE};
            ok = collect_block(ui, &block, have_after, after);
            break;
        }
        case RUN_FAILED:
        case RUN_CRASHED: {
            const char *errors = ui->chat.run_errors.data + run->errors_offset;
            size_t length = run->errors_length;
            if (length == 0) {
                errors = "the work failed";
                length = strlen(errors);
            }
            // One block per line, the last line first.
            size_t end = length;
            while (ok && end > 0) {
                size_t start = end;
                while (start > 0 && errors[start - 1] != '\n') {
                    start--;
                }
                if (end > start) {
                    Block block = {BLOCK_ERROR, errors + start, end - start, 0, STATUS_NONE};
                    ok = collect_block(ui, &block, have_after, after);
                }
                if (start == 0) {
                    break;
                }
                end = start - 1;
            }
            break;
        }
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

// Notices, then how runs ended, bottom first: so runs show above notices
// made after them.
static bool collect_after(Ui *ui, size_t items, bool *have_after, BlockKind *after)
{
    return collect_notices_after(ui, items, have_after, after) && collect_runs_after(ui, items, have_after, after);
}

// Halfway to white: the shimmer's bright spot.
static uint32_t lighten(uint32_t color)
{
    if (color >= color_default) {
        return color;
    }
    uint32_t red = (((color >> 16) & 0xff) + 0xff) / 2;
    uint32_t green = (((color >> 8) & 0xff) + 0xff) / 2;
    uint32_t blue = ((color & 0xff) + 0xff) / 2;
    return (red << 16) | (green << 8) | blue;
}

static bool spinner_ellipsis(const char *word, size_t length)
{
    return length >= 3 && (!memcmp(word + length - 3, "…", 3) || !memcmp(word + length - 3, "...", 3));
}

// A spinner row: the theme's frame, word shimmering, then inner (the time
// and so on) in brackets, or alone if there is no word.
static bool spinner_row(Ui *ui, BlockKind kind, long long elapsed_ms, const char *word, const char *inner, bool *have_after,
                        BlockKind *after)
{
    const Theme *theme = &ui->theme;
    Rows *rows = &ui->block_rows;
    rows_clear(rows, ui->collected.width);
    if (!rows_add(rows, fill_style(ui))) {
        return false;
    }
    Style spinner = fill_style(ui);
    spinner.fg = theme->spinner;
    Style muted = fill_style(ui);
    muted.fg = theme->muted;
    int column = transcript_margin(theme, rows->width);
    // Line up with tool summaries, including their narrow-window fallback.
    if (rows->width >= 2 * (column + theme->tool_padding) + 8) {
        column += theme->tool_padding;
    }
    if (theme->spinner_fragments) {
        int width = rows->width - column - 1;
        if (theme->spinner_stats && width >= 14) {
            char timer[40];
            snprintf(timer, sizeof timer, "(%.32s)", inner);
            int offset = width - (int)strlen(timer);
            if (offset >= 8) {
                rows_put_text(rows, 0, column + offset, timer, muted);
                width = offset - 1;
            }
        }
        if (width > 0) {
            char line[4 * max_dimension + 1];
            long long wait_ms = 0;
            if (word == ui->fragment) {
                wait_ms = ui->fragment_wait_ms;
                if (elapsed_ms < 0 && ui->fragment_rewind_ms) {
                    word = ui->outgoing_fragment;
                    // Reverse the edge, but keep the hex clock moving forward.
                    if (elapsed_ms < -ui->fragment_rewind_ms) elapsed_ms = -ui->fragment_rewind_ms;
                    long long rewind = -elapsed_ms * 4;
                    wait_ms += elapsed_ms - rewind;
                    elapsed_ms = rewind;
                }
            }
            fragment_summary(line, width, word, strlen(word));
            fragment_draw(rows_at(rows, 0) + column, width, theme, line, elapsed_ms, wait_ms);
        }
        return push_block(ui, kind, have_after, after);
    }
    // A pulsing word replaces the moving frame here, not on the board.
    bool pulse = word[0] && theme->spinner_pulse < color_default && theme->spinner < color_default;
    char frame[8] = "";
    if (pulse) {
        frame[0] = ' '; // Keep the word aligned with the transcript text.
    } else {
        spinner_frame(theme, elapsed_ms, frame, sizeof frame);
    }
    if (frame[0] != '\0') {
        column = rows_put_text(rows, 0, column, frame, spinner);
        column = rows_put_text(rows, 0, column, " ", spinner);
    }
    int word_start = column;
    // The word, one character at a time for the shimmer.
    size_t length = strlen(word);
    bool dots = pulse && spinner_ellipsis(word, length);
    if (dots) {
        length -= 3;
    }
    int characters = 0;
    size_t position = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        position += utf8_decode(word + position, length - position, &codepoint);
        characters++;
    }
    int bright = -1;
    if (!pulse) {
        bright = spinner_shimmer_position(theme, elapsed_ms, characters);
    }
    position = 0;
    int index = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        size_t used = utf8_decode(word + position, length - position, &codepoint);
        char character[8];
        memcpy(character, word + position, used);
        character[used] = '\0';
        Style style = spinner;
        if (pulse) {
            style = spinner_letter(theme, elapsed_ms, characters, index, style);
        } else if (bright >= 0 && (index == bright || index == bright + 1)) {
            style.fg = lighten(theme->spinner);
            style.flags = STYLE_BOLD;
        }
        column = rows_put_text(rows, 0, column, character, style);
        position += used;
        index++;
    }
    if (dots) {
        column = rows_put_text(rows, 0, column, spinner_dots(elapsed_ms), spinner);
    }
    if (theme->spinner_stats) {
        char stats[256];
        // After a word the numbers go in brackets; alone, they are the line.
        if (word[0] == '\0') {
            snprintf(stats, sizeof stats, "%s", inner);
        } else {
            snprintf(stats, sizeof stats, " (%s)", inner);
        }
        // Reserve the widest rotating word, in terminal cells. Prefer
        // the timer over padding on narrow screens.
        if (theme->spinner_rotate_s > 0 && word[0]) {
            int widest = 0;
            for (int i = 0; i < theme->spinner_words.count; i++) {
                const char *candidate = theme_text(theme, theme->spinner_words.items[i]);
                size_t bytes = strlen(candidate);
                int width = text_width(candidate, bytes);
                if (pulse && spinner_ellipsis(candidate, bytes)) {
                    width = text_width(candidate, bytes - 3) + 3;
                }
                if (width > widest) {
                    widest = width;
                }
            }
            int target = word_start + widest;
            if (target > column && target + text_width(stats, strlen(stats)) < rows->width) {
                column = target;
            }
        }
        rows_put_text(rows, 0, column, stats, muted);
    }
    return push_block(ui, kind, have_after, after);
}

// EVENT_TOOL_START begins with the tool name. Its arguments already
// appear in the transcript; the status line only needs the current action.
const char *ui_tool_action(const char *summary)
{
    static const struct { const char *name, *action; } actions[] = {
        {"bash", "Running command…"}, {"read", "Reading file…"},
        {"write", "Writing file…"}, {"edit", "Editing file…"},
        {"apply_patch", "Applying patch…"}, {"job_output", "Checking job…"},
        {"job_start", "Starting job…"}, {"board", "Finding chats…"},
    };
    size_t n = strcspn(summary, " ");
    for (size_t i = 0; i < sizeof actions / sizeof actions[0]; i++) {
        if (strlen(actions[i].name) == n && !memcmp(summary, actions[i].name, n)) return actions[i].action;
    }
    return "Running tool…";
}

// The work's spinner: its word, time, and the tool running.
static bool collect_spinner(Ui *ui, long long now_ms, bool *have_after, BlockKind *after)
{
    long long elapsed_ms = now_ms - ui->turn.started_ms;
    const char *word = spinner_word(&ui->theme, elapsed_ms, ui->turn.first_word);
    if (ui->turn.compacting) {
        word = "Compacting…";
    }
    if (ui->turn.stops_sent > 0) {
        word = "Stopping…";
    }
    char duration[32];
    format_duration(elapsed_ms, duration, sizeof duration);
    char inner[200];
    snprintf(inner, sizeof inner, "%s", duration);
    if (ui->theme.spinner_fragments) {
        long long age = now_ms - ui->fragment_started_ms;
        if (!ui->turn.compacting && !ui->turn.stops_sent) {
            word = ui->theme.spinner_summaries && !ui->stream_text.length ? ui->fragment : "";
            if (ui->stream_text.length) age = elapsed_ms;
            if (ui->theme.spinner_summaries && ui->running_tool.length) {
                word = ui_tool_action(ui->running_tool.data);
                ui->tool_action_shown = true;
                // Short calls should be legible without waiting for the reveal.
                age = now_ms - ui->tool_started_ms + 1600;
            }
        }
        return spinner_row(ui, BLOCK_SPINNER, age, word, duration, have_after, after);
    }
    if (ui->running_tool.length > 0 && ui->turn.stops_sent == 0) {
        const char *name = ui->running_tool.data;
        size_t name_length = strcspn(name, " ");
        char tool_duration[32];
        format_duration(now_ms - ui->tool_started_ms, tool_duration, sizeof tool_duration);
        snprintf(inner, sizeof inner, "%s · %.*s %s", duration, (int)name_length, name, tool_duration);
    }
    return spinner_row(ui, BLOCK_SPINNER, elapsed_ms, word, inner, have_after, after);
}

// /restart's build, while it runs.
static bool collect_build(Ui *ui, long long now_ms, bool *have_after, BlockKind *after)
{
    long long elapsed_ms = now_ms - ui->build_started_ms;
    char duration[32];
    format_duration(elapsed_ms, duration, sizeof duration);
    return spinner_row(ui, BLOCK_NOTICE, elapsed_ms, "Rebuilding Phi…", duration, have_after, after);
}

// Changes the welcome's rows as it goes: progress from 0 to 1000.
static void transition_rows(Ui *ui, int progress)
{
    Rows *rows = &ui->block_rows;
    switch (ui->theme.transition) {
    case TRANSITION_NONE:
        return;
    case TRANSITION_SLIDE: {
        // The rows leave from the top, and what is below moves up.
        int cut = rows->count * progress / 1000;
        int kept = rows->count - cut;
        memmove(rows_at(rows, 0), rows_at(rows, cut), (size_t)kept * (size_t)rows->width * sizeof(Cell));
        rows->count = kept;
        return;
    }
    case TRANSITION_COLLAPSE:
        if (ui->theme.welcome_widget != nullptr) {
            return;
        }
        [[fallthrough]];
    case TRANSITION_DISSOLVE:
        for (int row = 0; row < rows->count; row++) {
            Cell *cells = rows_at(rows, row);
            for (int column = 0; column < rows->width; column++) {
                if (dissolve_rank(row, column) < progress) {
                    cells[column].codepoint = ' ';
                    cells[column].width = 1;
                    cells[column].style = fill_style(ui);
                }
            }
        }
        // A wide character with half of it gone goes entirely.
        for (int row = 0; row < rows->count; row++) {
            Cell *cells = rows_at(rows, row);
            for (int column = 0; column + 1 < rows->width; column++) {
                bool orphan_left = cells[column].width == 2 && cells[column + 1].width != 0;
                bool orphan_right = cells[column + 1].width == 0 && cells[column].width != 2;
                if (orphan_left) {
                    cells[column].codepoint = ' ';
                    cells[column].width = 1;
                }
                if (orphan_right) {
                    cells[column + 1].codepoint = ' ';
                    cells[column + 1].width = 1;
                }
            }
        }
        return;
    }
}

// How far the welcome's slide has gone, from 0 to 1000, easing out.
static int welcome_slide_progress(const Ui *ui, long long now_ms)
{
    long long elapsed_ms = now_ms - ui->welcome_slide_ms;
    if (elapsed_ms >= welcome_slide_ms) {
        return 1000;
    }
    // 1 - (1 - t)^3: quick at first, settling gently.
    long long rest = 1000 - elapsed_ms * 1000 / welcome_slide_ms;
    return (int)(1000 - rest * rest / 1000 * rest / 1000);
}

// The welcome: the picture beside the title and lines, at the very top.
static bool prepare_welcome(Ui *ui, long long now_ms, int centring)
{
    const Theme *theme = &ui->theme;
    Variables variables;
    fill_variables(ui, &variables);
    Buf text;
    buf_init(&text, 256 * 1024);
    size_t starts[theme_max_list + 1];
    bool ok = template_expand(theme_text(theme, theme->welcome_title), variables.list, 7, &text) &&
              buf_append(&text, "", 1);
    for (int i = 0; ok && i < theme->welcome_lines.count; i++) {
        starts[i] = text.length;
        ok = template_expand(theme_text(theme, theme->welcome_lines.items[i]), variables.list, 7, &text) &&
             buf_append(&text, "", 1);
    }
    if (!ok) {
        buf_free(&text);
        return false;
    }
    const char *lines[theme_max_list];
    for (int i = 0; i < theme->welcome_lines.count; i++) {
        lines[i] = text.data + starts[i];
    }
    const char *picture[theme_max_art_rows];
    int picture_rows = mascot_rows(&ui->mascot, theme, picture, theme_max_art_rows);
    rows_clear(&ui->block_rows, ui->collected.width);
    WelcomeFrame frame = {
        .centring = centring,
        .available_rows = ui->keep_rows,
        .now_ms = now_ms,
        .interval_ms = &ui->widget_interval_ms,
        .elapsed_ms = now_ms - ui->welcome_open_ms,
        .glint_row = mascot_glint_row(&ui->mascot),
    };
    int progress = 0;
    if (ui->welcome_leaving_ms > 0) {
        if (theme->welcome_widget == &inscription_widget) {
            frame.elapsed_ms = ui->welcome_leaving_ms - ui->welcome_open_ms;
        }
        progress = (int)((now_ms - ui->welcome_leaving_ms) * 1000 / theme->transition_ms);
        if (theme->transition == TRANSITION_COLLAPSE && theme->welcome_widget != nullptr) {
            frame.collapse = progress;
        }
    }
    ok = transcript_welcome(theme, picture, picture_rows, text.data, lines, theme->welcome_lines.count, frame,
                            &ui->block_rows);
    buf_free(&text);
    if (!ok) {
        return false;
    }
    if (progress > 0) {
        transition_rows(ui, progress);
    }
    return true;
}

static bool fading_inscription(const Ui *ui)
{
    return ui->welcome_leaving_ms > 0 && ui->theme.welcome_widget == &inscription_widget &&
           ui->theme.transition == TRANSITION_DISSOLVE;
}

static bool collect_welcome(Ui *ui, long long now_ms, bool *have_after, BlockKind *after)
{
    // Alone on the screen, it sits in the middle; when the chat begins, it
    // slides to its place.
    ui->welcome_alone = !*have_after;
    if (ui->welcome_was_alone && !ui->welcome_alone && ui->scroll == 0) {
        ui->welcome_slide_ms = now_ms;
    }
    ui->welcome_was_alone = ui->welcome_alone;
    int centring = 0;
    if (ui->welcome_alone) {
        centring = 1000;
    } else if (ui->welcome_slide_ms > 0) {
        centring = 1000 - welcome_slide_progress(ui, now_ms);
    }
    if (!prepare_welcome(ui, now_ms, centring)) {
        return false;
    }
    int before = ui->seen_rows;
    if (!push_block(ui, BLOCK_NOTICE, have_after, after)) {
        return false;
    }
    ui->welcome_first_row = ui->block_first_row;
    ui->welcome_drawn = before < ui->skip_rows + ui->keep_rows && ui->seen_rows > ui->skip_rows;
    return true;
}

// Fills ui->collected, bottom row first, with the rows from skip to
// skip + keep counted from the bottom of the chat. Returns false if the
// chat ran out first, in which case seen_rows is its whole height.
static bool collect_rows(Ui *ui, int width, int skip, int keep, long long now_ms)
{
    if (width != ui->collected.width) {
        ui_forget_heights(ui);
    }
    bool seeking = skip > 0 && ui->anchor_rows > 0 && ui->collected.width == width;
    rows_clear(&ui->collected, width);
    ui->skip_rows = skip;
    int previous_height = ui->keep_rows;
    ui->keep_rows = keep;
    ui->seen_rows = 0;
    ui->activity = (ToolActivity){.live = ui_turn_running(ui), .group_tools = true,
                                  .expanded = ui->expanded, .expanded_count = ui->expanded_count};
    ui->job_visible = false;
    memset(ui->tool_rows, 0, sizeof ui->tool_rows);
    ui->welcome_drawn = false;
    ui->widget_interval_ms = 0;
    ui->welcome_alone = false;
    bool have_after = false;
    BlockKind after = BLOCK_NOTICE;
    bool ok = true;
    // Other widgets retain their full-screen exit.
    if (ui->welcome_leaving_ms > 0 && !fading_inscription(ui) && (ui->theme.transition == TRANSITION_COLLAPSE ||
        (ui->theme.welcome_widget != nullptr && ui->theme.transition == TRANSITION_DISSOLVE))) {
        ok = collect_welcome(ui, now_ms, &have_after, &after);
        return ok && window_full(ui);
    }
    // Collect bottom first: pending steering stays just above the composer.
    if (ui->steering.text.length) {
        const Buf *text = &ui->steering.text;
        Block pending = {BLOCK_NOTICE, text->data, text->length, 0, STATUS_NONE};
        ok = collect_block(ui, &pending, &have_after, &after);
        const char *label = "Steering · pending";
        if (ui_can_edit_steering(ui)) label = "Steering · ↑ edit latest";
        Block heading = {BLOCK_NOTICE, label, strlen(label), 0, STATUS_NONE};
        ok = ok && collect_block(ui, &heading, &have_after, &after);
    }
    if (ok && ui->build_pid > 0) {
        ok = collect_build(ui, now_ms, &have_after, &after);
    }
    if (ok && ui_turn_running(ui)) {
        ok = collect_spinner(ui, now_ms, &have_after, &after);
    } else if (ok && ui->done_until_ms > now_ms && ui->chat.run_count) {
        const RunRecord *run = &ui->chat.runs[ui->chat.run_count - 1];
        ok = collect_completion(ui, run, ui->done_until_ms - now_ms, &have_after, &after);
    }
    // What is streaming now, bottom first. A running tool's call is already
    // in the chat; the spinner says how long it has run.
    if (ok && ui->stream_text.length > 0) {
        Block block = {BLOCK_ANSWER, ui->stream_text.data, ui->stream_text.length, 0, STATUS_NONE};
        ok = collect_block(ui, &block, &have_after, &after);
    }
    if (ok && ui->theme.thinking && ui->stream_reasoning.length > 0) {
        Block block = {BLOCK_REASONING, ui->stream_reasoning.data, ui->stream_reasoning.length, 0, STATUS_NONE};
        ok = collect_block(ui, &block, &have_after, &after);
    }
    size_t count = 0;
    if (ui->has_chat) {
        count = ui->chat.count;
    }
    if (ok && ui->submitted.token[0] && count == ui->submitted.after_items) {
        const Buf *text = &ui->submitted.text;
        Block prompt = {BLOCK_USER, text->data + ui->submitted.offset, text->length - ui->submitted.offset,
                        0, STATUS_NONE};
        ok = collect_block(ui, &prompt, &have_after, &after);
    }
    ok = ok && collect_after(ui, count, &have_after, &after);
    size_t i = count;
    unsigned focus = 0;
    if (ui->has_chat) {
        focus = ui->chat.history_count;
    }
    HistoryChunk *measuring = nullptr;
    int start_rows = 0;
    int below = 0;
    size_t next_anchor = count;
    int next_height = 0;
    while (ok) {
        // Paging down can fill the view before we reach the old anchor.
        // Follow the viewport, not the furthest point ever visited.
        if (next_height == 0 && window_full(ui)) {
            next_anchor = i;
            next_height = ui->seen_rows;
        }
        if (seeking && i == ui->anchor_item) {
            seeking = false;
            // The scroll offset counts from the bottom, but the reader's
            // position is relative to the top. A taller draft hides rows
            // at the bottom just like new output arriving below the view.
            int growth = ui->seen_rows - ui->anchor_rows + previous_height - keep;
            if (growth != 0) {
                // Recollect once with the corrected offset.
                ui->anchor_rows = 0;
                ui->scroll += growth;
                if (ui->scroll < 0) {
                    ui->scroll = 0;
                }
                return false;
            }
        }
        if (i == 0 || (!seeking && window_full(ui))) {
            break;
        }
        // A summary separates tool groups. Jump over already measured
        // chunks below the viewport, but never jump past the scroll anchor.
        if (ui->chat.spans[i - 1].chunk < ui->chat.history_count) {
            unsigned index = ui->chat.spans[i - 1].chunk;
            HistoryChunk *chunk = &ui->chat.history[index];
            if (i == chunk->end && have_after && ui->activity.group.end == 0) {
                if (chunk->rows > 0 && chunk->below == (int)after && chunk->rows <= skip - ui->seen_rows &&
                    (!seeking || ui->anchor_item <= chunk->first)) {
                    ui->seen_rows += chunk->rows;
                    after = (BlockKind)chunk->above;
                    i = chunk->first;
                    continue;
                }
                measuring = chunk;
                start_rows = ui->seen_rows;
                below = (int)after;
            }
            if (next_height == 0) {
                focus = index;
            }
        }
        i--;
        Block block;
        if (transcript_block(&ui->chat, i, &ui->theme, &block, &ui->scratch, &ui->activity)) {
            ToolGroup group = ui->activity.visible;
            ok = collect_activity(ui, &have_after, &after) && collect_one(ui, &block, group, &have_after, &after);
        }
        ok = ok && collect_after(ui, i, &have_after, &after);
        if (ok && measuring != nullptr && i == measuring->first) {
            if (ui->activity.group.end == 0) {
                measuring->rows = ui->seen_rows - start_rows;
                measuring->below = below;
                measuring->above = (int)after;
            }
            measuring = nullptr;
        }
    }
    if (ui->has_chat) {
        chat_trim_history(&ui->chat, focus);
    }
    ui->anchor_item = i;
    ui->anchor_rows = 0;
    if (skip > 0) {
        ui->anchor_rows = ui->seen_rows;
        if (next_height > 0) {
            ui->anchor_item = next_anchor;
            ui->anchor_rows = next_height;
        }
    }
    ok = ok && collect_activity(ui, &have_after, &after);
    if (ok && welcome_shown(ui) && !fading_inscription(ui) && !window_full(ui)) {
        ok = collect_welcome(ui, now_ms, &have_after, &after);
    }
    return window_full(ui);
}

// Draws a header or footer template from column (or, if !draw, only measures it).
// {mode} is styled as the theme says; the rest is muted. Returns the
// column after it.
static int draw_template(Ui *ui, bool draw, int row, int column, const char *template_text,
                         const Variables *variables, Style muted)
{
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    size_t length = strlen(template_text);
    size_t position = 0;
    while (position < length) {
        const char *text = template_text + position;
        size_t text_length = 0;
        Style style = muted;
        char badge[32];
        const char *open = memchr(template_text + position, '{', length - position);
        if (open == template_text + position) {
            const char *close = memchr(open, '}', length - position);
            // The theme was checked when loaded, so every { is closed.
            size_t name_length = (size_t)(close - open) - 1;
            text = "";
            for (int i = 0; i < 7; i++) {
                const char *name = variables->list[i].name;
                if (strlen(name) == name_length && memcmp(name, open + 1, name_length) == 0) {
                    text = variables->list[i].value;
                }
            }
            if (name_length == 4 && memcmp(open + 1, "mode", 4) == 0) {
                uint32_t mode_color = mode_colour(&ui->editor, theme);
                switch (theme->footer_mode) {
                case MODE_STYLE_PLAIN:
                    break;
                case MODE_STYLE_COLOR:
                    style.fg = mode_color;
                    style.flags = STYLE_BOLD;
                    break;
                case MODE_STYLE_BADGE:
                    snprintf(badge, sizeof badge, " %s ", text);
                    text = badge;
                    style.fg = mode_color;
                    style.flags = STYLE_BOLD | STYLE_REVERSE;
                    break;
                }
            }
            text_length = strlen(text);
            position = (size_t)(close - template_text) + 1;
        } else {
            text_length = length - position;
            if (open != nullptr) {
                text_length = (size_t)(open - text);
            }
            position += text_length;
        }
        if (draw) {
            column = screen_text(screen, row, column, screen->columns, text, text_length, style);
        } else {
            column += text_width(text, text_length);
        }
    }
    return column;
}

static void draw_status(Ui *ui, int row, bool header)
{
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    Style base = fill_style(ui);
    base.fg = theme_color(theme->footer_text, theme->muted);
    base.bg = theme_color(theme->footer_background, theme->background);
    const char *left = theme_text(theme, theme->footer_left);
    const char *right = theme_text(theme, theme->footer_right);
    if (header) {
        base.fg = theme_color(theme->header_text, theme->muted);
        base.bg = theme_color(theme->header_background, theme->background);
        left = theme_text(theme, theme->header_left);
        right = theme_text(theme, theme->header_right);
    }
    screen_fill(screen, row, 0, screen->columns, base);
    Variables variables;
    fill_variables(ui, &variables);
    int column = theme->margin;
    if (!header && ui->mode_owner) {
        Style accent = {theme->accent, base.bg, STYLE_BOLD};
        column = screen_text(screen, row, column, screen->columns, ui->mode.label, strlen(ui->mode.label), accent);
        column += 2;
        right = ""; // The ordinary model and token count need not apply here.
    }
    if (!header && ui->confirmation_until_ms > monotonic_ms()) {
        Style mark = {theme->accent, base.bg, 0};
        column = screen_text(screen, row, column, screen->columns, "✓ ", strlen("✓ "), mark);
        column = screen_text(screen, row, column, screen->columns, ui->confirmation, strlen(ui->confirmation), base);
    } else {
        if (!header) {
            ui->confirmation_until_ms = 0;
        }
        column = draw_template(ui, true, row, column, left, &variables, base);
    }
    // The scroll position belongs to the footer, never over the answer.
    char more[64];
    if (!header && ui->scroll > 0) {
        snprintf(more, sizeof more, "↓ %d more", ui->scroll);
        right = more;
    }
    int right_width = draw_template(ui, false, row, 0, right, &variables, base);
    int right_start = screen->columns - theme->margin - right_width;
    if (theme->margin == 0) {
        right_start = screen->columns - 1 - right_width;
    }
    if (right_start > column + 1) {
        draw_template(ui, true, row, right_start, right, &variables, base);
    }
}

static void draw_extensions(Ui *ui)
{
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    const ExtensionView *view = &ui->extensions;
    Style base = fill_style(ui);
    base.fg = theme->text;
    Style title = {theme->accent, base.bg, STYLE_BOLD};
    Style muted = {theme->muted, base.bg, 0};
    screen_clear(screen, base);
    screen_set_cursor(screen, 0, 0, CURSOR_HIDDEN);
    int left = theme->margin + 1;
    int right = screen->columns - left;
    int bottom = screen->rows - 2;
    char line[1024];
    size_t enabled = 0;
    for (size_t i = 0; i < view->list.count; i++) {
        if (view->list.entries[i].active != nullptr) {
            enabled++;
        }
    }
    int col = screen_text(screen, 1, left, right, "Extensions", 10, title);
    snprintf(line, sizeof line, "   %zu linked · %zu total", enabled, view->list.count);
    screen_text(screen, 1, col, right, line, strlen(line), muted);
    const char *hint = "↑↓ move · Space toggle · Enter details · Esc back";
    if (!view->list.count) {
        const char *empty = "No extensions yet. Add C files in extensions/NAME/ and /restart.";
        screen_text(screen, 3, left, right, empty, strlen(empty), muted);
        hint = "Esc back";
    } else if (view->details) {
        hint = "Space toggle · Esc back";
        const ExtensionEntry *entry = &view->list.entries[view->selected];
        const Extension *ext = entry->active;
        snprintf(line, sizeof line, "%s   ·   %s", entry->name, ui_extension_status(entry));
        screen_text(screen, 3, left, right, line, strlen(line), title);
        snprintf(line, sizeof line, "extensions/%s/", entry->name);
        screen_text(screen, 4, left, right, line, strlen(line), muted);
        if (ext == nullptr) {
            const char *missing = "Not linked. Enable and /restart to see tools and instructions.";
            screen_text(screen, 6, left, right, missing, strlen(missing), muted);
        } else {
            if (ext->description != nullptr) {
                screen_text(screen, 5, left, right, ext->description, strlen(ext->description), base);
            }
            const char *instructions = "no instructions";
            if (ext->instructions != nullptr) {
                instructions = "adds instructions to new chats";
            }
            snprintf(line, sizeof line, "%zu tools · %s", ext->tool_count, instructions);
            screen_text(screen, 7, left, right, line, strlen(line), muted);
            int row = 9;
            for (size_t i = view->offset; ext->tools != nullptr && i < ext->tool_count && row < bottom; i++) {
                const ExtensionTool *tool = &ext->tools[i];
                if (tool->name != nullptr && tool->description != nullptr) {
                    col = screen_text(screen, row, left, right, tool->name, strlen(tool->name), base);
                    screen_text(screen, row, col + 2, right, tool->description, strlen(tool->description), muted);
                    row++;
                }
            }
        }
    } else {
        size_t first = 0;
        if (bottom > 3 && view->selected >= (size_t)(bottom - 3)) {
            first = view->selected - (size_t)(bottom - 3) + 1;
        }
        int row = 3;
        for (size_t i = first; i < view->list.count && row < bottom; i++) {
            const ExtensionEntry *entry = &view->list.entries[i];
            Style style = base;
            if (i == view->selected) {
                style = title;
                screen_text(screen, row, left, right, "❯", strlen("❯"), title);
            }
            const char *dot = "○";
            if (entry->active != nullptr) {
                dot = "●";
            }
            snprintf(line, sizeof line, "%s %s", dot, entry->name);
            col = screen_text(screen, row, left + 2, right, line, strlen(line), style);
            const char *status = ui_extension_status(entry);
            col = screen_text(screen, row, col + 2, right, status, strlen(status), muted);
            if (entry->active != nullptr && entry->active->description != nullptr) {
                const char *summary = entry->active->description;
                screen_text(screen, row, col + 3, right, summary, strlen(summary), muted);
            }
            row++;
        }
    }
    screen_text(screen, bottom, left, right, hint, strlen(hint), muted);
}

static int welcome_bottom(const Theme *theme, int view_rows, int height)
{
    switch (theme->welcome_position) {
    case WELCOME_TOP:
        return height - 1;
    case WELCOME_BOTTOM:
        return view_rows - 1;
    case WELCOME_CENTER:
        return (view_rows + height) / 2 - 1;
    }
    return height - 1;
}

void ui_draw(Ui *ui)
{
    if (ui->extensions.open) {
        draw_extensions(ui);
        return;
    }
    if (ui->board.open) {
        board_draw(&ui->board, &ui->screen, &ui->theme);
        return;
    }
    Screen *screen = &ui->screen;
    const Theme *theme = &ui->theme;
    long long now_ms = monotonic_ms();
    // A run record can arrive while the spinner still owns this row.
    // Give the duration its full hold starting with the first visible frame.
    if (ui->done_pending && !ui_turn_running(ui) && !ui->shell.open && !ui->scroll) {
        ui->done_pending = false;
        ui->done_until_ms = now_ms + done_hold_ms + done_fade_ms;
    }
    if (now_ms >= ui->done_until_ms) ui->done_until_ms = 0;
    if (ui->welcome_leaving_ms > 0 && now_ms - ui->welcome_leaving_ms >= theme->transition_ms) {
        ui->welcome_gone = true;
        ui->welcome_leaving_ms = 0;
    }
    screen_clear(screen, fill_style(ui));

    Composer composer = composer_draw(screen, &ui->editor, theme);
    int status_row = screen->rows - 1;
    ui->view_top = 0;
    if (composer.view_rows > 1 && (theme->header_left.length > 0 || theme->header_right.length > 0)) {
        ui->view_top = 1;
        draw_status(ui, 0, true);
    }
    int view_rows = composer.view_rows - ui->view_top;
    ui->view_rows = view_rows;

    bool filled = collect_rows(ui, screen->columns, ui->scroll, view_rows, now_ms);
    if (ui->skip_rows != ui->scroll) {
        filled = collect_rows(ui, screen->columns, ui->scroll, view_rows, now_ms);
    }
    if (!filled && ui->scroll > 0 && ui->scroll > ui->seen_rows - view_rows) {
        // Scrolled past the top: show the top, collected again.
        ui->scroll = ui->seen_rows - view_rows;
        if (ui->scroll < 0) {
            ui->scroll = 0;
        }
        filled = collect_rows(ui, screen->columns, ui->scroll, view_rows, now_ms);
    }
    // Keep the dissolving logo out of transcript layout. Live rows paint
    // over it immediately and stay put when the last dots disappear.
    if (fading_inscription(ui) && !filled && prepare_welcome(ui, now_ms, 1000)) {
        int height = ui->block_rows.count;
        int top = welcome_bottom(theme, view_rows, height) + 1 - height;
        for (int i = 0; i < height; i++) {
            if (top + i >= 0 && top + i < view_rows) {
                screen_put_cells(screen, ui->view_top + top + i, rows_at(&ui->block_rows, i), screen->columns);
            }
        }
    }
    int total = ui->collected.count;
    // The chat hangs from the top until it fills the view, if the theme
    // anchors it there.
    int bottom = view_rows - 1;
    if (!filled && theme->anchor == ANCHOR_TOP) {
        bottom = total - 1;
    }
    if (!filled && ui->welcome_alone) {
        bottom = welcome_bottom(theme, view_rows, total);
    }
    if (ui->welcome_slide_ms > 0 && now_ms - ui->welcome_slide_ms >= welcome_slide_ms) {
        ui->welcome_slide_ms = 0;
    }
    // While it slides, the whole chat moves as one piece: from where the
    // welcome stood in the middle to where everything now belongs. What
    // came below it slides up into view.
    int shift = 0;
    if (ui->welcome_slide_ms > 0 && ui->welcome_drawn && !filled) {
        int height = total - ui->welcome_first_row;
        int middle_bottom = welcome_bottom(theme, view_rows, height);
        int place_bottom = bottom - ui->welcome_first_row;
        int progress = welcome_slide_progress(ui, now_ms);
        int at = middle_bottom + (place_bottom - middle_bottom) * progress / 1000;
        shift = at - place_bottom;
    }
    ui->chat_bottom = ui->view_top + bottom + shift;
    for (int i = 0; i < total; i++) {
        int row = ui->chat_bottom - i;
        if (row >= ui->view_top && row < composer.view_rows) {
            screen_put_cells(screen, row, rows_at(&ui->collected, i), ui->collected.width);
            extensions_style_row(screen->back + row * screen->columns, screen->columns);
        }
    }
    if (ui_menu_open(ui)) {
        composer_menu(screen, theme, &ui->completion, ui->completion_selected, composer.menu_bottom);
    }
    draw_status(ui, status_row, false);
    if (ui->shell.open && !shell_draw(&ui->shell, screen, theme)) {
        shell_close(&ui->shell);
        ui_add_notice_str(ui, BLOCK_ERROR, "could not resize the shell");
    }
}
