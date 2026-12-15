// The theme's animations, as pure functions of the clock: the welcome
// picture (intro, blinks and gestures), the spinner, and the welcome's
// transition away. Nothing here draws; the UI asks what to show now and
// when the next change is due, and sleeps until then.
#pragma once

#include "theme.h"

typedef struct {
    // A gesture (from 0) is playing, or the blink is showing, or neither.
    int gesture;
    int frame;
    bool blinking;
    // How far through theme->intro the opening has got.
    int intro_position;
    long long next_ms;
    uint32_t random_state;
} Mascot;

// Starts the picture at now_ms: the intro first, if the theme has one.
void mascot_start(Mascot *mascot, const Theme *theme, long long now_ms, uint32_t seed);
// Moves on if a change is due. Returns true if the picture changed.
bool mascot_step(Mascot *mascot, const Theme *theme, long long now_ms);
// The rows of the picture to show now, and how many.
int mascot_rows(const Mascot *mascot, const Theme *theme, const char **rows, int max_rows);

// The spinner frame (one character, as UTF-8) for elapsed_ms.
void spinner_frame(const Theme *theme, long long elapsed_ms, char *out, size_t size);
// The spinner word for elapsed_ms of a turn whose word list starts at first_word.
const char *spinner_word(const Theme *theme, long long elapsed_ms, int first_word);
// Where the shimmer's bright spot is in a word of length characters.
int spinner_shimmer_position(const Theme *theme, long long elapsed_ms, int length);
// When the spinner next changes, after elapsed_ms.
long long spinner_next_ms(const Theme *theme, long long elapsed_ms);

// A number from 0 to 999 for a cell, the same every frame, so a dissolve
// takes cells away in a fixed, scattered order.
int dissolve_rank(int row, int column);
