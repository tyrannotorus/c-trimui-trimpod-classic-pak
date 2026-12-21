/***************************************************************************
 * Trimpod: the Main Menu's entries (see trimpod_mainmenu.h).
 *
 * Settings -> Appearance -> Menus is a do_menu of inline value rows, one per
 * toggleable root-menu entry in the Main Menu's order, with a "[x]"/"[ ]" toggle shown
 * right-aligned through do_menu's value indicator.  A / LEFT / RIGHT flip the
 * highlighted row, UP/DOWN with A held move it (MENU_MOVABLE), B leaves.  The
 * entries of a group that's on are nested under it (MENU_NESTED_ROW).  The
 * toggles and the order persist in ROCKBOX_DIR/mainmenu.txt and are read by
 * root_menu.c.
 ****************************************************************************/
#include "config.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "string-extra.h"
#include "file.h"
#include "settings.h"
#include "lang.h"
#include "action.h"
#include "screens.h"
#include "gui/list.h"
#include "icon.h"
#include "misc.h"
#include "trimpod_mainmenu.h"
#include "trimpod_ui.h"   /* trimpod_toggle_str (shared [x]/[ ] glyph) */
#include "menu.h"

#define MAINMENU_FILE   ROCKBOX_DIR "/mainmenu.txt"

/* persisted key for each entry that can be hidden and moved */
static const char *const mm_keys[TRIMPOD_MM_COUNT] = {
    "music", "podcasts", "audiobooks", "artists", "albums", "songs",
    "playlists", "browse", "shuffle", "movies", "television",
    "audio", "video",
};

/* The order with no "order=" line saved: the Main Menu's before it could be
 * moved, each group before the first of its entries */
static const enum trimpod_mainmenu_id mm_default_order[TRIMPOD_MM_ITEMS] = {
    TRIMPOD_MM_AUDIO,
    TRIMPOD_MM_MUSIC, TRIMPOD_MM_PODCASTS, TRIMPOD_MM_AUDIOBOOKS,
    TRIMPOD_MM_VIDEO,
    TRIMPOD_MM_MOVIES, TRIMPOD_MM_TELEVISION,
    TRIMPOD_MM_ARTISTS, TRIMPOD_MM_ALBUMS, TRIMPOD_MM_SONGS,
    TRIMPOD_MM_PLAYLISTS, TRIMPOD_MM_BROWSE, TRIMPOD_MM_SHUFFLE,
    TRIMPOD_MM_SETTINGS, TRIMPOD_MM_EXIT, TRIMPOD_MM_NOWPLAYING,
};
static enum trimpod_mainmenu_id mm_order[TRIMPOD_MM_ITEMS];

/* Shipped default when there is no saved mainmenu.txt: Music + Playlists
 * (Podcasts / Audiobooks / Artists / Albums / Songs / Browse / Shuffle / Movies /
 * Television off), matching the pared-down music player.  The groups are off,
 * their entries in the Main Menu itself. */
static const bool mm_default[TRIMPOD_MM_COUNT] = {
    true, false, false, false, false, false, true, false, false, false, false,
    false, false,
};
static bool mm_enabled[TRIMPOD_MM_COUNT];
static bool mm_loaded;

enum trimpod_mainmenu_id trimpod_mainmenu_group(enum trimpod_mainmenu_id id)
{
    switch (id)
    {
        case TRIMPOD_MM_MUSIC:
        case TRIMPOD_MM_PODCASTS:
        case TRIMPOD_MM_AUDIOBOOKS:
        case TRIMPOD_MM_ARTISTS:
        case TRIMPOD_MM_ALBUMS:
        case TRIMPOD_MM_SONGS:
        case TRIMPOD_MM_PLAYLISTS:
        case TRIMPOD_MM_SHUFFLE:
            return TRIMPOD_MM_AUDIO;
        case TRIMPOD_MM_MOVIES:
        case TRIMPOD_MM_TELEVISION:
            return TRIMPOD_MM_VIDEO;
        default:
            return id;
    }
}

static bool mm_is_group(int id)
{
    return id == TRIMPOD_MM_AUDIO || id == TRIMPOD_MM_VIDEO;
}

/* ---- storage ---------------------------------------------------------- */

/* In a group that's on */
static bool mm_nested(enum trimpod_mainmenu_id id)
{
    enum trimpod_mainmenu_id group = trimpod_mainmenu_group(id);

    return group != id && mm_enabled[group];
}

/* The Main Menu's order from the moveable entries' order (TRIMPOD_MM_COUNT
 * of them), then Settings, Exit and Now Playing.  A group that's on gathers its
 * entries after it, in the order they have. */
static void order_fill(const enum trimpod_mainmenu_id *moved)
{
    int n = 0;

    for (int i = 0; i < TRIMPOD_MM_COUNT; i++)
    {
        if (mm_nested(moved[i]))
            continue;                   /* comes with its group */
        mm_order[n++] = moved[i];
        for (int j = 0; j < TRIMPOD_MM_COUNT; j++)
            if (mm_nested(moved[j]) && trimpod_mainmenu_group(moved[j]) == moved[i])
                mm_order[n++] = moved[j];
    }
    mm_order[n++] = TRIMPOD_MM_SETTINGS;
    mm_order[n++] = TRIMPOD_MM_EXIT;
    mm_order[n] = TRIMPOD_MM_NOWPLAYING;
}

/* "order=" line's value: the entries it names, in its order, then any it
 * doesn't name in the default order; but a group it doesn't name (saved before
 * there were groups) goes before the first of its entries.  The toggles are
 * read before it. */
static void order_parse(char *list)
{
    enum trimpod_mainmenu_id moved[TRIMPOD_MM_COUNT];
    bool placed[TRIMPOD_MM_COUNT] = { false };
    int n = 0;

    for (char *key = list, *comma; key && n < TRIMPOD_MM_COUNT; key = comma)
    {
        if ((comma = strchr(key, ',')))
            *comma++ = '\0';
        for (int id = 0; id < TRIMPOD_MM_COUNT; id++)
            if (!placed[id] && !strcmp(key, mm_keys[id]))
            {
                moved[n++] = id;
                placed[id] = true;
                break;
            }
    }
    for (int i = 0; i < TRIMPOD_MM_ITEMS; i++)
    {
        enum trimpod_mainmenu_id id = mm_default_order[i];
        if (id < TRIMPOD_MM_COUNT && !placed[id] && !mm_is_group(id))
            moved[n++] = id;
    }
    for (int id = 0; id < TRIMPOD_MM_COUNT; id++)
        if (!placed[id] && mm_is_group(id))
        {
            int at = 0;

            while (at < n && (int)trimpod_mainmenu_group(moved[at]) != id)
                at++;
            memmove(&moved[at + 1], &moved[at], (n - at) * sizeof moved[0]);
            moved[at] = id;
            n++;
        }
    order_fill(moved);
}

static void trimpod_mainmenu_load(void)
{
    /* no saved file: fall back to the shipped default-on set and order */
    for (int i = 0; i < TRIMPOD_MM_COUNT; i++)
        mm_enabled[i] = mm_default[i];
    memcpy(mm_order, mm_default_order, sizeof mm_order);
    mm_loaded = true;

    int fd = open(MAINMENU_FILE, O_RDONLY);
    if (fd < 0)
        return;                 /* first run: keep the all-on defaults */

    char rbuf[512];
    int len = read(fd, rbuf, sizeof(rbuf) - 1);
    close(fd);
    if (len <= 0)
        return;
    rbuf[len] = '\0';

    char *line = rbuf, *nl, *order = NULL;
    while (line && *line)
    {
        nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *eq = strchr(line, '=');
        if (eq)
        {
            *eq = '\0';
            if (!strcmp(line, "order"))
                order = eq + 1;
            for (int i = 0; i < TRIMPOD_MM_COUNT; i++)
                if (!strcmp(line, mm_keys[i]))
                    mm_enabled[i] = (eq[1] != '0');
        }
        line = nl ? nl + 1 : NULL;
    }
    if (order)
        order_parse(order);
    else
        order_fill(mm_default_order);
}

static void mm_save(void)
{
    int fd = open(MAINMENU_FILE, O_WRONLY|O_CREAT|O_TRUNC, 0666);
    if (fd < 0)
        return;
    for (int i = 0; i < TRIMPOD_MM_COUNT; i++)
    {
        char buf[32];
        int n = snprintf(buf, sizeof buf, "%s=%d\n", mm_keys[i],
                         mm_enabled[i] ? 1 : 0);
        write(fd, buf, n);
    }
    char order[256];
    int at = snprintf(order, sizeof order, "order=");
    bool first = true;
    for (int i = 0; i < TRIMPOD_MM_ITEMS && at < (int)sizeof order; i++)
        if (mm_order[i] < TRIMPOD_MM_COUNT)
        {
            at += snprintf(order + at, sizeof order - at, "%s%s",
                           first ? "" : ",", mm_keys[mm_order[i]]);
            first = false;
        }
    if (at < (int)sizeof order - 1)
    {
        order[at++] = '\n';
        write(fd, order, at);
    }
    close(fd);
}

bool trimpod_mainmenu_is_enabled(enum trimpod_mainmenu_id id)
{
    if (!mm_loaded)
        trimpod_mainmenu_load();
    if (id < 0 || id >= TRIMPOD_MM_COUNT)
        return true;
    return mm_enabled[id];
}

const enum trimpod_mainmenu_id *trimpod_mainmenu_order(void)
{
    if (!mm_loaded)
        trimpod_mainmenu_load();
    return mm_order;
}

/* ---- the page: a do_menu of inline toggle value-rows ------------------ */

/* The page's rows, in the order they have there, and the items they are: copies
 * of the ones below, by entry, marked nested or not */
static const struct menu_item_ex *mm_rows[TRIMPOD_MM_COUNT];
static struct menu_item_ex mm_items[TRIMPOD_MM_COUNT];

static void rows_fill(void);            /* from the Main Menu's order */

/* The rows as the user has them are the Main Menu's order */
static void rows_take(void)
{
    enum trimpod_mainmenu_id moved[TRIMPOD_MM_COUNT];

    for (int row = 0; row < TRIMPOD_MM_COUNT; row++)
        moved[row] = mm_rows[row] - mm_items;
    order_fill(moved);
}

/* Each row is a MENUITEM_VALUE bound to mm_enabled[i] via a menu_value_cb:
 * A / LEFT / RIGHT all flip it, and the "[x]"/"[ ]" state shows right-aligned
 * through do_menu's value indicator. */
static const char *mm_toggle_get(void *ctx, char *buf, int len)
{
    (void)buf; (void)len;
    return trimpod_toggle_str(*(bool *)ctx);
}
static void mm_toggle_cycle(void *ctx, int dir)
{
    (void)dir;
    bool *b = (bool *)ctx;
    *b = !*b;                           /* A/LEFT/RIGHT all toggle */
    rows_take();                        /* a group turned on gathers its entries, */
    rows_fill();                        /* one turned off lets them go */
    mm_save();
}
static const struct menu_value_cb mm_value[TRIMPOD_MM_COUNT] = {
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[0] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[1] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[2] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[3] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[4] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[5] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[6] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[7] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[8] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[9] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[10] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[11] },
    { mm_toggle_get, mm_toggle_cycle, &mm_enabled[12] },
};
MENUITEM_VALUE(mm_item_music,      ID2P(LANG_TRIMPOD_MUSIC),         &mm_value[0], Icon_NOICON);
MENUITEM_VALUE(mm_item_podcasts,   ID2P(LANG_TRIMPOD_PODCASTS),      &mm_value[1], Icon_NOICON);
MENUITEM_VALUE(mm_item_audiobooks, ID2P(LANG_TRIMPOD_AUDIOBOOKS),    &mm_value[2], Icon_NOICON);
MENUITEM_VALUE(mm_item_artists,    ID2P(LANG_TRIMPOD_ARTISTS),       &mm_value[3], Icon_NOICON);
MENUITEM_VALUE(mm_item_albums,     ID2P(LANG_TRIMPOD_ALBUMS),        &mm_value[4], Icon_NOICON);
MENUITEM_VALUE(mm_item_songs,      ID2P(LANG_TRIMPOD_SONGS),         &mm_value[5], Icon_NOICON);
MENUITEM_VALUE(mm_item_playlists,  ID2P(LANG_PLAYLISTS),             &mm_value[6], Icon_NOICON);
MENUITEM_VALUE(mm_item_browse,     ID2P(LANG_TRIMPOD_BROWSE),        &mm_value[7], Icon_NOICON);
MENUITEM_VALUE(mm_item_shuffle,    ID2P(LANG_TRIMPOD_SHUFFLE_ALL),   &mm_value[8], Icon_NOICON);
MENUITEM_VALUE(mm_item_movies,     ID2P(LANG_TRIMPOD_MOVIES),        &mm_value[9], Icon_NOICON);
MENUITEM_VALUE(mm_item_television, ID2P(LANG_TRIMPOD_TELEVISION),    &mm_value[10], Icon_NOICON);
MENUITEM_VALUE(mm_item_audio,      ID2P(LANG_TRIMPOD_AUDIO),         &mm_value[11], Icon_NOICON);
MENUITEM_VALUE(mm_item_video,      ID2P(LANG_TRIMPOD_VIDEO),         &mm_value[12], Icon_NOICON);
/* The items by entry */
static const struct menu_item_ex *const mm_row[TRIMPOD_MM_COUNT] = {
    [TRIMPOD_MM_MUSIC] = &mm_item_music,           [TRIMPOD_MM_PODCASTS] = &mm_item_podcasts,
    [TRIMPOD_MM_AUDIOBOOKS] = &mm_item_audiobooks, [TRIMPOD_MM_ARTISTS] = &mm_item_artists,
    [TRIMPOD_MM_ALBUMS] = &mm_item_albums,         [TRIMPOD_MM_SONGS] = &mm_item_songs,
    [TRIMPOD_MM_PLAYLISTS] = &mm_item_playlists,   [TRIMPOD_MM_BROWSE] = &mm_item_browse,
    [TRIMPOD_MM_SHUFFLE] = &mm_item_shuffle,       [TRIMPOD_MM_MOVIES] = &mm_item_movies,
    [TRIMPOD_MM_TELEVISION] = &mm_item_television, [TRIMPOD_MM_AUDIO] = &mm_item_audio,
    [TRIMPOD_MM_VIDEO] = &mm_item_video,
};
static const struct menu_callback_with_desc mm_menu_desc =
    { NULL, ID2P(LANG_TRIMPOD_MAINMENU), Icon_Submenu_Entered };
static struct menu_item_ex trimpod_mainmenu_menu;

static void rows_fill(void)
{
    for (int row = 0; row < TRIMPOD_MM_COUNT; row++)    /* then come Settings ... */
    {
        enum trimpod_mainmenu_id id = mm_order[row];

        mm_items[id] = *mm_row[id];
        if (mm_nested(id))
            mm_items[id].flags |= MENU_NESTED_ROW;
        mm_rows[row] = &mm_items[id];
    }
}

int trimpod_mainmenu_settings(void)
{
    trimpod_mainmenu_load();
    rows_fill();
    trimpod_mainmenu_menu.flags = MT_MENU | MENU_HAS_DESC | MENU_MOVABLE |
                                  MENU_ITEM_COUNT(TRIMPOD_MM_COUNT);
    trimpod_mainmenu_menu.submenus = mm_rows;
    trimpod_mainmenu_menu.callback_and_desc = &mm_menu_desc;
    do_menu(&trimpod_mainmenu_menu, NULL, NULL, false);

    rows_take();
    mm_save();                          /* persist on every exit path */
    return 0;
}
