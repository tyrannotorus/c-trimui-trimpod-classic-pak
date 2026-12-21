/* Trimpod: every file in the folders set for Podcasts or Audiobooks keeps its
 * own place.  See trimpod_bookmarks.c. */

#ifndef TRIMPOD_BOOKMARKS_H
#define TRIMPOD_BOOKMARKS_H

struct mp3entry;

void trimpod_bookmarks_init(void);

/* A track whose codec is starting with no start point of its own: start it
 * at its file's place, if it has one */
void trimpod_bookmarks_apply(struct mp3entry *id3);

/* A track paused or stopped playing (skipped, played on from, stopped): keep
 * its file's place, or forget it once the file played to the end */
void trimpod_bookmarks_note(const struct mp3entry *id3);

#endif
