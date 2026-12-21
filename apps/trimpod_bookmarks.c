/* Trimpod: bookmarks.  Every file in the folders set for Podcasts or
 * Audiobooks (trimpod_folders.c) keeps its own place, so it starts where it
 * was left however it starts: picked, reached by a folder playing on, or
 * skipped to.
 *
 * A store (file -> elapsed ms + byte offset), persisted as
 * ROCKBOX_DIR "/.bookmarks" (tmp-write + rename, so the old file survives a
 * mid-write power loss).  A file's place is kept when it's paused
 * (audio_on_pause in playback.c) and when it stops playing
 * (audio_playlist_track_finish: skipped, played on from, stopped, and at app
 * shutdown, which stops audio the same way), and dropped when it plays to
 * the end.  It's applied where playback starts each track's
 * codec, when nothing else (Rockbox's own resume, a restart) gave the track a
 * start point: the spot stock Rockbox asked its tag database for autoresume
 * points.  Paths are canonicalised with realpath() so the tmpfs folder farm
 * and the card path name the same file. */

#include "config.h"

#include <stdlib.h>
#include <string.h>

#include "file.h"
#include "string-extra.h"
#include "rbpaths.h"       /* ROCKBOX_DIR */
#include "metadata.h"      /* struct mp3entry */
#include "trimpod_folders.h"
#include "trimpod_bookmarks.h"

/* libc realpath(); Rockbox does not wrap it and root paths map 1:1 to the OS
 * (app_root_realpath() == "/") -- same precedent as symlink() in
 * trimpod_folders.c. */
extern char *realpath(const char *path, char *resolved);

#define BM_FILE             ROCKBOX_DIR "/.bookmarks"
#define BM_TMP              BM_FILE ".tmp"
#define BM_OLD_FILE         ROCKBOX_DIR "/.m4b_positions"  /* to v1.1.3: .m4b only */
#define BM_MAX              256    /* as many as the video store keeps */
#define BM_DONE_WINDOW_MS   5000   /* stopping this close to the end = finished */

struct bookmark
{
    char path[MAX_PATH];
    unsigned long elapsed;   /* ms */
    unsigned long offset;    /* bytes; codec seek hint, as in .resume.cfg */
};

static struct bookmark marks[BM_MAX];   /* most recently kept first */
static int nmarks;

/* The file's one name (farm link or card path), if it's in a folder whose
 * files keep their place */
static bool bm_key(const char *path, char *key, size_t keysz)
{
    if (!path || !path[0])
        return false;
    char *rp = realpath(path, NULL);
    strmemccpy(key, rp ? rp : path, keysz);
    free(rp);
    return trimpod_folders_bookmarked(key);
}

static int bm_find(const char *key)
{
    for (int i = 0; i < nmarks; i++)
        if (!strcmp(marks[i].path, key))
            return i;
    return -1;
}

static void bm_save_file(void)
{
    int fd = open(BM_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return;
    for (int i = 0; i < nmarks; i++)
        fdprintf(fd, "%lu %lu %s\n", marks[i].elapsed, marks[i].offset,
                 marks[i].path);
    close(fd);
    rename(BM_TMP, BM_FILE);
}

/* insert/update at the front (the file doubles as an LRU list) */
static void bm_upsert(const char *key, unsigned long elapsed,
                      unsigned long offset)
{
    struct bookmark e;
    int i = bm_find(key);
    if (i < 0)
    {
        memset(&e, 0, sizeof e);
        strmemccpy(e.path, key, sizeof e.path);
        if (nmarks < BM_MAX)
            nmarks++;
        i = nmarks - 1;           /* evict the oldest when full */
    }
    else
        e = marks[i];
    e.elapsed = elapsed;
    e.offset = offset;
    memmove(marks + 1, marks, i * sizeof marks[0]);
    marks[0] = e;
}

static bool bm_remove(const char *key)
{
    int i = bm_find(key);
    if (i < 0)
        return false;
    memmove(marks + i, marks + i + 1, (nmarks - i - 1) * sizeof marks[0]);
    nmarks--;
    return true;
}

void trimpod_bookmarks_init(void)
{
    if (!file_exists(BM_FILE))
        rename(BM_OLD_FILE, BM_FILE);   /* .m4b books keep their places */
    int fd = open(BM_FILE, O_RDONLY);
    if (fd < 0)
        return;
    off_t size = filesize(fd);
    if (size <= 0 || size > (off_t)(BM_MAX * sizeof(struct bookmark)))
    {
        close(fd);
        return;
    }
    char *buf = malloc(size + 1);
    if (buf && read(fd, buf, size) == (ssize_t)size)
    {
        buf[size] = '\0';
        char *line = buf;
        while (line && *line && nmarks < BM_MAX)
        {
            char *nl = strchr(line, '\n');
            if (nl)
                *nl++ = '\0';
            char *sp1 = strchr(line, ' ');
            char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
            if (sp2 && sp2[1])
            {
                struct bookmark *e = &marks[nmarks];
                e->elapsed = strtoul(line, NULL, 10);
                e->offset = strtoul(sp1 + 1, NULL, 10);
                strmemccpy(e->path, sp2 + 1, sizeof e->path);
                nmarks++;
            }
            line = nl;
        }
    }
    free(buf);
    close(fd);
}

void trimpod_bookmarks_apply(struct mp3entry *id3)
{
    char key[MAX_PATH];
    if (!id3 || !bm_key(id3->path, key, sizeof key))
        return;
    int i = bm_find(key);
    if (i < 0)
        return;
    if ((id3->length && marks[i].elapsed >= id3->length) ||
        (id3->filesize && marks[i].offset >= (unsigned long)id3->filesize))
        return;                   /* the file changed since: from the top */
    id3->elapsed = marks[i].elapsed;
    id3->offset = marks[i].offset;
}

void trimpod_bookmarks_note(const struct mp3entry *id3)
{
    /* Still at its very start (stopped before it sounded): nothing new */
    char key[MAX_PATH];
    if (!id3 || !id3->elapsed || !bm_key(id3->path, key, sizeof key))
        return;

    bool dirty;
    if (id3->length > 0 && id3->elapsed + BM_DONE_WINDOW_MS >= id3->length)
        dirty = bm_remove(key);   /* finished: next start is from the top */
    else
    {
        bm_upsert(key, id3->elapsed, id3->offset);
        dirty = true;
    }
    if (dirty)
        bm_save_file();
}
