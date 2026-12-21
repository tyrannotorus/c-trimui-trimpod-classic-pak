/***************************************************************************
 * Trimpod: the Main Menu's entries -- which are shown, and their order.
 *
 * Most root-menu entries (Music, Playlists, Browse, ...) can be hidden or
 * shown, and moved, by the user in Settings -> Appearance -> Menus (UP/DOWN with
 * A held move a row).  Both are kept in ROCKBOX_DIR/mainmenu.txt, the order as
 * an "order=" line, saved as the page is left.  root_menu.c builds the Main
 * Menu from them; Settings, Exit and Now Playing come last.
 *
 * Audio and Video are groups, each of entries that are always the same.  One
 * that's on is a single Main Menu entry that opens the list of its entries;
 * the page has them nested under it, and they move with it.  Turned off, it
 * leaves them where they are, as entries of their own that can be moved
 * anywhere; turned on, it gathers them under it again.
 ****************************************************************************/
#ifndef _TRIMPOD_MAINMENU_H
#define _TRIMPOD_MAINMENU_H

#include <stdbool.h>

enum trimpod_mainmenu_id
{
    TRIMPOD_MM_MUSIC = 0,
    TRIMPOD_MM_PODCASTS,
    TRIMPOD_MM_AUDIOBOOKS,
    TRIMPOD_MM_ARTISTS,
    TRIMPOD_MM_ALBUMS,
    TRIMPOD_MM_SONGS,
    TRIMPOD_MM_PLAYLISTS,
    TRIMPOD_MM_BROWSE,
    TRIMPOD_MM_SHUFFLE,
    TRIMPOD_MM_MOVIES,
    TRIMPOD_MM_TELEVISION,
    TRIMPOD_MM_AUDIO,           /* the groups */
    TRIMPOD_MM_VIDEO,
    TRIMPOD_MM_COUNT,           /* the entries above can be hidden and moved */
    TRIMPOD_MM_SETTINGS = TRIMPOD_MM_COUNT,   /* always shown, after them */
    TRIMPOD_MM_EXIT,
    TRIMPOD_MM_NOWPLAYING,      /* Now Playing / Resume Playback, the same */
    TRIMPOD_MM_ITEMS,           /* every Main Menu entry */
};

/* True if the given root-menu entry should be shown (always, for the entries
 * that can't be hidden). */
bool trimpod_mainmenu_is_enabled(enum trimpod_mainmenu_id id);

/* The group an entry belongs to; the entry itself if it's in none. */
enum trimpod_mainmenu_id trimpod_mainmenu_group(enum trimpod_mainmenu_id id);

/* Every Main Menu entry, TRIMPOD_MM_ITEMS of them, in the user's order: a
 * group that's on is followed by its entries. */
const enum trimpod_mainmenu_id *trimpod_mainmenu_order(void);

/* Settings -> Appearance -> Menus page (MENUITEM_FUNCTION target). */
int trimpod_mainmenu_settings(void);

#endif /* _TRIMPOD_MAINMENU_H */
