// Ebb: blue drains from the fixed Gothic wordmark, leaving bone.
#include "extensions.h"
#include "motion.h"

#include <math.h>
#include <uchar.h>

constexpr int hold_ms = 400;
constexpr int drain_ms = 4350;

constexpr int columns = 68;
constexpr int rows = 15;

// 136 x 60 dots. Keep the plate immutable: redraws only change the ink.
static const char32_t plate[rows][columns + 1] = {
    U"                                                                    ",
    U"                                  ⡀                            ⢀⡠   ",
    U"                   ⢀⣤⣄⡀     ⢀⣠⢀⣠⣶⣾⡇                        ⣀⣀⡴⣶⡿    ",
    U"       ⣀⣤⣶  ⡠⢰⣦⣤⣶⣶⣿⣿⣾⣻⣿⣷⣦⡄⢠⣶⣟⣻⣛⣯⣿⣿⡇              ⢀⣠⣤⣤⣤⣶⣲⣖⢖⣻⢿⡿⠗⠃     ",
    U"    ⣠⣴⣾⣿⣿⠻⢴⣿⡿⣿⡟⠟⠛⠉⠁ ⢻⣿⣟⣚⣿⡂ ⠈⠋⠉⣿⣿⣾⣿⡃      ⣀⣀    ⠤⠾⠿⠷⣧⣻⣿⣿⣯⡟⠛⠋⠁        ",
    U"       ⠁  ⣿⣷⣿⡿⡃     ⠨⣿⣿⣾⣿⡀    ⢿⣿⣿⣿⡇  ⢀⣤⣴⣺⣿⣿⣿⡇      ⠈⣟⣫⣿⢿⡇           ",
    U"      ⣠⣶⣿⠃⣻⣿⣿⣿⡇     ⢀⣟⡿⣿⣿⠃ ⣠  ⣯⣿⣿⣿⣃⣴⣼⣟⠟⠛⣿⣿⣿⣿⡇   ⡄   ⣾⣿⣿⣿⡇           ",
    U"    ⢀⣾⣿⠛⠉ ⣾⣿⣯⣿⡇     ⢠⣿⣿⣻⡿⠂ ⢽⡇ ⣿⣿⢿⣿⡿⠟⠉⠁  ⣿⣻⣿⣿⠇  ⢬⣷ ⣀⣴⣿⣿⣿⣿⡇           ",
    U"    ⣼⣿ ⢀⣤⣴⡟⣿⣿⢿⣻⡟⣯⣶⣖⣶⣻⡿⡿⠋   ⠛  ⡻⣿⣻⣿⡇     ⣿⣿⣿⣾⡆  ⠈⠍ ⠈⠙⣿⢿⣿⡿⡅           ",
    U"    ⣯⡇   ⠉⣿⣷⣽⣿⡇  ⠉⠉⠛⠛⠋        ⣷⣟⣿⣿⡅     ⣽⣧⣿⣿⡇       ⣿⡿⣽⢾⡆           ",
    U"    ⢹⣇    ⣿⣿⢿⣿⡇               ⣽⣿⣿⣿⠇     ⢿⣿⣽⣗⡇       ⡿⢟⣿⣾⣣⣤⣀⣀⡤       ",
    U"     ⢽⡀   ⣿⣿⣿⣿⠃               ⠉⢿⣻⠟⠁    ⠠⣿⣿⣿⡿     ⢠⡶⣿⣿⣿⣿⣿⣿⡽⠧⠋⠁       ",
    U"     ⠈⢃   ⢻⢿⣿⠏                 ⠈⠁      ⣼⣷⣯⡟⠁    ⣼⠿⠟⠋⠉⠉              ",
    U"          ⠈⢽⡟                        ⢀⣼⣿⠛⠋     ⠘⠁                   ",
    U"           ⠘                         ⠊⠉                             ",
};

// Sample the dot grid, not whole letters, for smaller terminals.
static uint32_t glyph(int x, int y, int width, int height)
{
    if (width == columns && height == rows) {
        return plate[y][x];
    }
    static const unsigned dots[4][2] = {{1, 8}, {2, 16}, {4, 32}, {64, 128}};
    unsigned bits = 0;
    for (int j = 0; j < 4; j++) {
        int sy = ((4 * y + j) * rows + rows / 2) / height;
        for (int i = 0; i < 2; i++) {
            int sx = ((2 * x + i) * columns + columns / 2) / width;
            uint32_t c = plate[sy / 4][sx / 2];
            if (c != ' ' && (c & dots[sy % 4][sx % 2])) {
                bits |= dots[j][i];
            }
        }
    }
    if (!bits) return ' ';
    return 0x2800 + bits;
}

static uint32_t ink(uint32_t bone, uint32_t blue, int strength)
{
    if (bone >= color_default || blue >= color_default || strength <= 0) return bone;
    if (strength >= 100) return blue;
    uint32_t color = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        int a = (bone >> shift) & 255;
        int b = (blue >> shift) & 255;
        color |= (uint32_t)(a + (b - a) * strength / 100) << shift;
    }
    return color;
}

static void draw_inscription(const WidgetFrame *frame)
{
    bool settled = frame->elapsed_ms >= hold_ms + drain_ms;
    double t = frame->elapsed_ms / 1000.0;
    double p = fmin(1.0, fmax(0.0, (frame->elapsed_ms - hold_ms) / (double)drain_ms));
    double level = -0.85 + 20.0 * (p + 0.06 * sin(6.2831853 * p));
    double swell = sin(3.14159265 * p);
    for (int x = 0; x < frame->columns; x++) {
        double u = (x + 0.5) * columns / frame->columns;
        double surface = level + swell * (0.79 * sin(0.145 * u - 2.45 * t) +
                         0.41 * sin(0.32 * u + 3.1 * t) + 0.17 * sin(0.72 * u - 4.3 * t));
        double drop = dissolve_rank(63, x) / 1000.0;
        for (int y = 0; y < frame->rows; y++) {
            uint32_t c;
            if (frame->columns == 3) {
                c = "PHI"[x];
            } else {
                c = glyph(x, y, frame->columns, frame->rows);
            }
            if (c == ' ') continue;
            Cell *cell = &frame->cells[y * frame->stride + x];
            cell->codepoint = c;
            if (settled) {
                cell->style.fg = frame->theme->art_color;
                continue;
            }
            double v = (y + 0.5) * rows / frame->rows;
            double depth = v - surface;
            double fill = fmin(1.0, fmax(0.0, depth + 0.5));
            fill = fill * fill * (3 - 2 * fill);
            // Thin rivulets cling to a few strokes above the waterline.
            if (drop > 0.78) {
                double fall = v - level + 1.0 + 2.15 * (drop - 0.78) / 0.22;
                fill = fmax(fill, 0.82 * exp(-2.6 * fall * fall) * swell);
            }
            int strength = (int)(fill * 100 + 0.5);
            cell->style.fg = ink(frame->theme->art_color, frame->theme->accent, strength);
        }
    }
}

static const WidgetSize sizes[] = {{68, 15}, {54, 12}, {40, 9}, {28, 6}, {18, 4}, {3, 1}};
const ExtensionWidget inscription_widget = {
    .sizes = sizes,
    .size_count = sizeof sizes / sizeof sizes[0],
    .interval_ms = 50,
    .duration_ms = hold_ms + drain_ms,
    .draw = draw_inscription,
};
