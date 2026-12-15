#pragma once

#include "complete.h"
#include "editor.h"
#include "screen.h"
#include "theme.h"

typedef struct {
    int view_rows;
    int menu_bottom;
    int notice_row;
} Composer;

uint32_t mode_colour(const Editor *editor, const Theme *theme);
Composer composer_draw(Screen *screen, const Editor *editor, const Theme *theme);
void composer_menu(Screen *screen, const Theme *theme, const Completion *completion, int selected, int bottom);
