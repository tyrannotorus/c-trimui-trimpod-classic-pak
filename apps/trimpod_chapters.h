/* Trimpod: the chapters a file carries in its own tags (MP4, ID3v2, Vorbis
 * comments), as a cuesheet.  See trimpod_chapters.c. */

#ifndef TRIMPOD_CHAPTERS_H
#define TRIMPOD_CHAPTERS_H

struct mp3entry;
struct cuesheet;

/* The track's chapters in start order, or NULL with fewer than two.  The
 * cuesheet is static: copy it before the next call. */
const struct cuesheet *trimpod_chapters_load(const struct mp3entry *id3);

#endif
