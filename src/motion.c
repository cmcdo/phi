#include "motion.h"

#include <string.h>

// The resting picture holds for a while between moves.
constexpr long long rest_min_ms = 2500;
constexpr long long rest_spread_ms = 4500;
constexpr long long blink_ms = 120;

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

void mascot_start(Mascot *mascot, const Theme *theme, long long now_ms, uint32_t seed)
{
    memset(mascot, 0, sizeof *mascot);
    mascot->random_state = seed;
    if (theme->intro_count > 0) {
        play(mascot, theme, theme->intro[0] - 1, now_ms);
        mascot->intro_position = 1;
        return;
    }
    mascot->intro_position = theme->intro_count;
    rest(mascot, now_ms);
}

bool mascot_step(Mascot *mascot, const Theme *theme, long long now_ms)
{
    if (now_ms < mascot->next_ms) {
        return false;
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
