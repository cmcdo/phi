#include "motion.h"

#include <string.h>

// The resting picture holds for a while between moves.
constexpr long long rest_min_ms = 2500;
constexpr long long rest_spread_ms = 4500;
constexpr long long blink_ms = 120;
// The glint waits a beat, so it is seen, then takes this long on each row.
constexpr long long glint_delay_ms = 400;
constexpr long long glint_row_ms = 80;

// xorshift32: small, and good enough to vary the rests.
static uint32_t next_random(Mascot *mascot)
{
    uint32_t x = mascot->random_state;
    if (x == 0) {
        x = 0x9e3779b9u;
    }
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    mascot->random_state = x;
    return x;
}

static void rest(Mascot *mascot, long long now_ms)
{
    mascot->gesture = -1;
    mascot->frame = 0;
    mascot->blinking = false;
    mascot->next_ms = now_ms + rest_min_ms + (long long)(next_random(mascot) % (uint32_t)rest_spread_ms);
}

static void play(Mascot *mascot, const Theme *theme, int gesture, long long now_ms)
{
    mascot->gesture = gesture;
    mascot->frame = 0;
    mascot->blinking = false;
    mascot->next_ms = now_ms + theme->gestures[gesture].interval_ms;
}

// The first intro gesture, or a rest if there is none.
static void begin(Mascot *mascot, const Theme *theme, long long now_ms)
{
    if (theme->intro_count > 0 && mascot->intro_position == 0) {
        play(mascot, theme, theme->intro[0] - 1, now_ms);
        mascot->intro_position = 1;
        return;
    }
    rest(mascot, now_ms);
}

void mascot_start(Mascot *mascot, const Theme *theme, long long now_ms, uint32_t seed)
{
    memset(mascot, 0, sizeof *mascot);
    mascot->random_state = seed;
    if (theme->glint != color_inherit && theme->art_rows > 0) {
        mascot->gesture = -1;
        mascot->glint = 1;
        mascot->next_ms = now_ms + glint_delay_ms;
        return;
    }
    begin(mascot, theme, now_ms);
}

bool mascot_step(Mascot *mascot, const Theme *theme, long long now_ms)
{
    if (now_ms < mascot->next_ms) {
        return false;
    }
    if (mascot->glint > 0) {
        mascot->glint++;
        mascot->next_ms = now_ms + glint_row_ms;
        if (mascot_glint_row(mascot) > theme->art_rows) {
            mascot->glint = 0;
            begin(mascot, theme, now_ms);
        }
        return true;
    }
    if (mascot->gesture >= 0) {
        const ThemeGesture *gesture = &theme->gestures[mascot->gesture];
        if (mascot->frame + 1 < gesture->frame_count) {
            mascot->frame++;
            mascot->next_ms = now_ms + gesture->interval_ms;
            return true;
        }
        // The gesture is over: the next intro gesture, or a rest.
        if (mascot->intro_position < theme->intro_count) {
            play(mascot, theme, theme->intro[mascot->intro_position] - 1, now_ms);
            mascot->intro_position++;
            return true;
        }
        rest(mascot, now_ms);
        return true;
    }
    if (mascot->blinking) {
        rest(mascot, now_ms);
        return true;
    }
    // After a rest: two times in three a gesture, else a blink.
    bool has_blink = theme->blink_rows > 0;
    bool has_gestures = theme->gesture_count > 0;
    if (!has_blink && !has_gestures) {
        rest(mascot, now_ms);
        return false;
    }
    // Give the light its own quiet turn, never on top of moving art.
    if (theme->glint != color_inherit && theme->art_rows > 0) {
        mascot->idle_turns++;
        if (mascot->idle_turns == 4) {
            mascot->idle_turns = 0;
            mascot->glint = 2; // First row; the rest already supplied the delay.
            mascot->next_ms = now_ms + glint_row_ms;
            return true;
        }
    }
    uint32_t choice = next_random(mascot);
    bool gesture_now = has_gestures && (!has_blink || choice % 3 != 0);
    if (gesture_now) {
        play(mascot, theme, (int)((choice / 3) % (uint32_t)theme->gesture_count), now_ms);
        return true;
    }
    mascot->blinking = true;
    mascot->next_ms = now_ms + blink_ms;
    return true;
}

int mascot_rows(const Mascot *mascot, const Theme *theme, const char **rows, int max_rows)
{
    int count = 0;
    if (mascot->gesture >= 0) {
        const ThemeGesture *gesture = &theme->gestures[mascot->gesture];
        const ThemeFrame *frame = &theme->frames[gesture->first_frame + mascot->frame];
        for (int i = 0; i < frame->row_count && count < max_rows; i++) {
            rows[count] = theme_text(theme, theme->frame_rows[frame->first_row + i]);
            count++;
        }
        return count;
    }
    const ThemeText *source = theme->art;
    int source_count = theme->art_rows;
    if (mascot->blinking) {
        source = theme->blink;
        source_count = theme->blink_rows;
    }
    for (int i = 0; i < source_count && count < max_rows; i++) {
        rows[count] = theme_text(theme, source[i]);
        count++;
    }
    return count;
}

int mascot_glint_row(const Mascot *mascot)
{
    if (mascot->glint == 0) {
        return 0;
    }
    return mascot->glint - 1;
}

// Read back from the newest delta, not through the entire turn on every
// redraw. Keep the previous line visible across an empty part boundary.
void fragment_summary(char *out, int width, const char *text, size_t length)
{
    out[0] = '\0';
    if (width <= 0) return;
    while (length && (unsigned char)text[length - 1] <= ' ') length--;
    size_t end = length;
    while (length && text[length - 1] != '\n' && text[length - 1] != '\r' &&
           end - length < (size_t)width * 4 + 4) {
        length--;
    }
    bool clipped = length && text[length - 1] != '\n' && text[length - 1] != '\r';
    while (length < end && ((unsigned char)text[length] <= ' ' || (text[length] & 0xc0) == 0x80)) length++;
    if (end - length >= 2 && !memcmp(text + length, "**", 2)) length += 2;
    if (end - length >= 2 && !memcmp(text + end - 2, "**", 2)) end -= 2;
    int columns = text_width(text + length, end - length);
    if (clipped || columns > width) {
        while (length < end && (columns >= width || (length > 0 && text[length - 1] != ' ' && columns > width / 2))) {
            uint32_t cp;
            length += utf8_decode(text + length, end - length, &cp);
            columns -= codepoint_width(cp);
        }
        memcpy(out, "…", 3);
        out += 3;
    }
    for (size_t i = length; i < end;) {
        uint32_t cp;
        i += utf8_decode(text + i, end - i, &cp);
        if (codepoint_width(cp)) out += utf8_encode(cp, out);
    }
    *out = '\0';
}

static uint32_t hex_digit(int column, int phase)
{
    return (uint32_t)"0123456789ABCDEF"[(column * 11 + phase / 40 * 7) % 16];
}

// The first summary takes over the waiting line. Keep the same hex clock
// across the handoff; subsequent summary lines decode without a placeholder.
void fragment_draw(Cell *cells, int width, const Theme *theme, const char *label, long long elapsed_ms,
                   long long wait_ms)
{
    if (elapsed_ms < 0) elapsed_ms = 0;
    if (width <= 0) return;
    // The idle pair becomes the moving edge without resetting its digits.
    int clock_phase = (int)(((wait_ms + elapsed_ms) / 3) % 640);
    if (!label[0]) {
        for (int x = 0; x < width && x < 2; x++) {
            cells[x].style.fg = theme->spinner;
            cells[x].codepoint = hex_digit(x, clock_phase);
        }
        return;
    }
    size_t bytes = strlen(label);
    int columns = text_width(label, bytes);
    if (columns > width) columns = width;
    if (!columns) return;
    // Decode once. The pulse travels more slowly than the initial reveal.
    int reveal = columns * 40;
    if (reveal > 1600) reveal = 1600;
    int edge = columns;
    if (elapsed_ms < reveal) {
        edge = (int)(elapsed_ms * columns / reveal);
    }
    long long pulse_ms = (elapsed_ms - reveal) / 3;
    int x = 0;
    for (size_t i = 0; i < bytes && x < width;) {
        uint32_t cp;
        i += utf8_decode(label + i, bytes - i, &cp);
        int span = codepoint_width(cp);
        if (!span) continue;
        if (x + span > width) break;
        if (x >= edge + 2) break;
        if (x + span > edge) {
            for (int at = x; at < x + span && at < edge + 2; at++) {
                if (at < edge) continue;
                cells[at].codepoint = hex_digit(at, clock_phase);
                cells[at].style.fg = theme->spinner;
            }
            x += span;
            continue;
        }
        cells[x].codepoint = cp;
        cells[x].width = (uint8_t)span;
        cells[x].style.fg = theme->spinner;
        if (elapsed_ms >= reveal) {
            cells[x].style = spinner_letter(theme, pulse_ms, columns, x, cells[x].style);
        }
        if (span == 2) {
            cells[x + 1] = cells[x];
            cells[x + 1].width = 0;
            cells[x + 1].codepoint = 0;
        }
        x += span;
    }
}

// ---- The spinner --------------------------------------------------------

// The number of characters in the frames text.
static int frame_count(const char *frames)
{
    int count = 0;
    size_t length = strlen(frames);
    size_t position = 0;
    while (position < length) {
        uint32_t codepoint = 0;
        position += utf8_decode(frames + position, length - position, &codepoint);
        count++;
    }
    return count;
}

void spinner_frame(const Theme *theme, long long elapsed_ms, char *out, size_t size)
{
    out[0] = '\0';
    const char *frames = theme_text(theme, theme->spinner_frames);
    int count = frame_count(frames);
    if (count == 0 || size < 5) {
        return;
    }
    int wanted = (int)((elapsed_ms / theme->spinner_interval_ms) % count);
    size_t length = strlen(frames);
    size_t position = 0;
    for (int i = 0; i < wanted; i++) {
        uint32_t codepoint = 0;
        position += utf8_decode(frames + position, length - position, &codepoint);
    }
    uint32_t codepoint = 0;
    size_t used = utf8_decode(frames + position, length - position, &codepoint);
    memcpy(out, frames + position, used);
    out[used] = '\0';
}

const char *spinner_word(const Theme *theme, long long elapsed_ms, int first_word)
{
    int count = theme->spinner_words.count;
    if (count == 0) {
        return "";
    }
    int index = first_word;
    if (theme->spinner_rotate_s > 0) {
        index += (int)(elapsed_ms / (theme->spinner_rotate_s * 1000LL));
    }
    return theme_text(theme, theme->spinner_words.items[index % count]);
}

const char *spinner_dots(long long elapsed_ms)
{
    static const char *const dots[] = {".  ", ".. ", "..."};
    if (elapsed_ms < 0) {
        return dots[0];
    }
    return dots[(elapsed_ms / 140) % 3];
}

Style spinner_letter(const Theme *theme, long long elapsed_ms, int length, int index, Style style)
{
    if (elapsed_ms < 0 || theme->spinner_pulse >= color_default || style.fg >= color_default) {
        return style;
    }
    // Move half a letter at a time. The halo rolls in before the bold
    // centre reaches each letter, then rolls off the end before repeating.
    long long centre = (elapsed_ms * 2 / theme->spinner_interval_ms) % (2 * length + 8) - 4;
    long long distance = centre - 2 * index;
    if (distance < 0) {
        distance = -distance;
    }
    static const int weights[] = {100, 90, 60, 30, 10};
    if (distance >= 5) {
        return style;
    }
    if (distance <= 1) {
        style.flags |= STYLE_BOLD;
    }
    uint32_t color = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        int from = (style.fg >> shift) & 255;
        int to = (theme->spinner_pulse >> shift) & 255;
        color |= (uint32_t)(from + (to - from) * weights[distance] / 100) << shift;
    }
    style.fg = color;
    return style;
}

int spinner_shimmer_position(const Theme *theme, long long elapsed_ms, int length)
{
    if (!theme->spinner_shimmer || length <= 0) {
        return -1;
    }
    // The bright spot crosses the word and then rests just off its end
    // for a few steps before it starts again.
    int span = length + 6;
    return (int)((elapsed_ms / theme->spinner_interval_ms) % span) - 2;
}

long long spinner_next_ms(const Theme *theme, long long elapsed_ms)
{
    long long interval = theme->spinner_interval_ms;
    if (theme->spinner_pulse < color_default && interval >= 32) {
        interval /= 2;
    }
    long long next = (elapsed_ms / interval + 1) * interval;
    // The elapsed seconds are shown too.
    long long next_second = (elapsed_ms / 1000 + 1) * 1000;
    if (next_second < next) {
        next = next_second;
    }
    return next;
}

int dissolve_rank(int row, int column)
{
    uint32_t x = (uint32_t)row * 73856093u ^ (uint32_t)column * 19349663u;
    x ^= x >> 13;
    x *= 0x5bd1e995u;
    x ^= x >> 15;
    return (int)(x % 1000u);
}
