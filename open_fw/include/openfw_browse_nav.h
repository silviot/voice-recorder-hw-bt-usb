/* Volatile browser navigation. Not a playback bookmark or persisted selection.
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_BROWSE_NAV_H
#define OPENFW_BROWSE_NAV_H

#include "openfw_browse_filter.h"

typedef struct {
    int selected, scroll;
} browse_cursor_t;

typedef struct {
    char dir[OPENFW_MENU_DIR_CAP]; /* empty = merged Recordings list */
    uint8_t library;               /* Home tile from which the user entered */
    uint8_t loose_only;            /* /music has both a grouped and a loose-track view */
    uint8_t books_level;
    uint8_t book_parent;          /* one-based author index owning the book cursor */
    browse_cursor_t books;
    browse_cursor_t saved[OPENFW_LIB_COUNT];
} browse_nav_t;

const char *browse_root_path(uint8_t library);
int browse_at_root(const browse_nav_t *nav, uint8_t library);
void browse_remember_root(browse_nav_t *nav, int selected, int scroll);
browse_cursor_t browse_open_root(browse_nav_t *nav, uint8_t library);
browse_cursor_t browse_enter_author(browse_nav_t *nav, int selected, int scroll, const ui_file_entry_t *author);
/* Returns 0 at the tile root (Back goes Home), 1 if the new list needs loading. */
int browse_back(browse_nav_t *nav, browse_cursor_t *cursor);

#endif
