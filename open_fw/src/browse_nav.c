/* Browser location transitions; no storage or rendering. SPDX-License-Identifier: MIT */
#include "openfw_browse_nav.h"

const char *browse_root_path(uint8_t library)
{
    if (library == OPENFW_LIB_BOOKS) return "/audiobooks";
    if (library == OPENFW_LIB_MUSIC) return "/music";
    return "";
}

/* The origin tile and the visible list are distinct when following a folder. */
static int visible_root(const browse_nav_t *nav)
{
    if (nav->loose_only) return -1;
    for (int lib = 0; lib < (int)OPENFW_LIB_COUNT; lib++) {
        if (openfw_browse_eq_ci(nav->dir, browse_root_path(lib))) return lib;
    }
    return -1;
}

int browse_at_root(const browse_nav_t *nav, uint8_t library)
{
    return nav->library == library && visible_root(nav) == library;
}

void browse_remember_root(browse_nav_t *nav, int selected, int scroll)
{
    int lib = visible_root(nav);
    if (lib >= 0) nav->saved[lib] = (browse_cursor_t){ selected, scroll };
}

browse_cursor_t browse_open_root(browse_nav_t *nav, uint8_t library)
{
    if (library >= OPENFW_LIB_COUNT) library = OPENFW_LIB_FILES;
    const char *path = browse_root_path(library);
    size_t len = openfw_browse_strlen(path);
    for (size_t i = 0; i <= len; i++) nav->dir[i] = path[i];
    nav->library = library;
    nav->loose_only = 0u;
    return nav->saved[library];
}

int browse_back(browse_nav_t *nav, browse_cursor_t *cursor)
{
    if (nav->loose_only) {
        *cursor = browse_open_root(nav, OPENFW_LIB_MUSIC);
    } else if (browse_at_root(nav, nav->library)) {
        return 0;
    } else if (nav->library != OPENFW_LIB_FILES) {
        /* Grouped Books/Music roots show all works, not intermediate directories. */
        *cursor = browse_open_root(nav, nav->library);
    } else {
        int slash = 0;
        for (int i = 0; nav->dir[i]; i++) {
            if (nav->dir[i] == '/') slash = i;
        }
        nav->dir[slash] = '\0';
        if (visible_root(nav) >= 0 || openfw_browse_eq_ci(nav->dir, "/record") ||
            openfw_browse_eq_ci(nav->dir, "/record-ns")) nav->dir[0] = '\0';
        *cursor = nav->dir[0] ? (browse_cursor_t){0} : nav->saved[OPENFW_LIB_FILES];
    }
    return 1;
}
