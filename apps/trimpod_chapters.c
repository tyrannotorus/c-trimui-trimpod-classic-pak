/* Trimpod: the chapters a file carries in its own tags, read into the
 * stock cuesheet engine as a .cue file's tracks are: L2/R2 skip between them
 * and the skin shows their titles.  A .cue beside the file, or one embedded in
 * its tags, still comes first (audio_load_cuesheet).
 *
 *   MP4 (.m4a, .m4b, .mp4)   a QuickTime chapter track (audio trak -> tref/chap
 *                            -> text trak, the titles its samples); the Nero
 *                            chpl atom in moov/udta when there's none
 *   ID3v2 (.mp3, .aac)       CHAP frames (the ID3v2 Chapter Frame Addendum),
 *                            titled by their TIT2 sub-frames
 *   Vorbis comments          CHAPTERnnn=HH:MM:SS.mmm and CHAPTERnnnNAME= (Xiph's
 *   (.ogg, .opus, .flac)     chapter extension)
 *
 * Chapters are put in start order, as ffmpeg does for CHAP frames, whatever
 * order the tags list them in.  Read on the audio thread, whose stack is
 * small, so everything here is static. */

#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <ctype.h>
#include <inttypes.h>

#include "file.h"
#include "string-extra.h"
#include "rbunicode.h"
#include "metadata.h"
#include "metadata_common.h"   /* struct ogg_file */
#include "cuesheet.h"
#include "trimpod_chapters.h"

static struct cue_track_info found[MAX_TRACKS];   /* as read, in tag order */
static struct cuesheet cue;                       /* in start order */
static unsigned char raw[512];                    /* bytes being decoded */

#define BE32(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((b) << 16) | ((c) << 8) | (d))

#define ID_moov BE32('m','o','o','v')
#define ID_trak BE32('t','r','a','k')
#define ID_mdia BE32('m','d','i','a')
#define ID_minf BE32('m','i','n','f')
#define ID_stbl BE32('s','t','b','l')
#define ID_udta BE32('u','d','t','a')
#define ID_tref BE32('t','r','e','f')
#define ID_tkhd BE32('t','k','h','d')
#define ID_mdhd BE32('m','d','h','d')
#define ID_stts BE32('s','t','t','s')
#define ID_stsc BE32('s','t','s','c')
#define ID_stsz BE32('s','t','s','z')
#define ID_stco BE32('s','t','c','o')
#define ID_co64 BE32('c','o','6','4')
#define ID_chap BE32('c','h','a','p')
#define ID_chpl BE32('c','h','p','l')

#define MP4_MAX_TRAKS 6
#define MP4_MAX_REFS  4

struct mp4_trak
{
    uint32_t id;
    uint32_t timescale;
    uint64_t stts_off, stsc_off, stsz_off, stco_off;   /* atom body offsets */
    bool co64;
};

static struct mp4_ctx
{
    struct mp4_trak traks[MP4_MAX_TRAKS];
    int ntraks;
    uint32_t chap_ids[MP4_MAX_REFS];
    int nrefs;
    uint64_t chpl_off;
    /* per-chapter scratch for the title samples */
    uint64_t sample_off[MAX_TRACKS];
    uint32_t sample_size[MAX_TRACKS];
    uint64_t chunk_off[MAX_TRACKS];
    uint32_t stsc_first[MAX_TRACKS], stsc_spc[MAX_TRACKS];
} ctx;

static bool rd(int fd, void *buf, size_t n)
{
    return read(fd, buf, n) == (ssize_t)n;
}

static bool rd_u16(int fd, uint16_t *v)
{
    unsigned char b[2];
    if (!rd(fd, b, 2))
        return false;
    *v = (b[0] << 8) | b[1];
    return true;
}

static bool rd_u32(int fd, uint32_t *v)
{
    unsigned char b[4];
    if (!rd(fd, b, 4))
        return false;
    *v = BE32(b[0], b[1], b[2], b[3]);
    return true;
}

static bool rd_u64(int fd, uint64_t *v)
{
    uint32_t hi, lo;
    if (!rd_u32(fd, &hi) || !rd_u32(fd, &lo))
        return false;
    *v = ((uint64_t)hi << 32) | lo;
    return true;
}

/* ==== MP4 ================================================================ */

/* Walk the atoms in [pos, end), recording what the chapter loaders need.
 * Tolerant: on anything malformed it just stops that level. */
static void mp4_walk(int fd, uint64_t pos, uint64_t end, int depth)
{
    struct mp4_trak *t =
        ctx.ntraks > 0 ? &ctx.traks[ctx.ntraks - 1] : NULL;

    while (pos + 8 <= end && depth < 6)
    {
        lseek(fd, pos, SEEK_SET);
        uint32_t sz32, type;
        if (!rd_u32(fd, &sz32) || !rd_u32(fd, &type))
            return;
        uint64_t hdr = 8, size = sz32;
        if (sz32 == 1)
        {
            if (!rd_u64(fd, &size))
                return;
            hdr = 16;
        }
        else if (sz32 == 0)
            size = end - pos;
        if (size < hdr || pos + size > end)
            return;
        uint64_t body = pos + hdr;

        switch (type)
        {
        case ID_moov: case ID_mdia: case ID_minf:
        case ID_stbl: case ID_udta: case ID_tref:
            mp4_walk(fd, body, pos + size, depth + 1);
            break;

        case ID_trak:
            if (ctx.ntraks < MP4_MAX_TRAKS)
            {
                ctx.ntraks++;
                mp4_walk(fd, body, pos + size, depth + 1);
            }
            break;

        case ID_tkhd:
            if (t)
            {
                unsigned char ver;
                if (rd(fd, &ver, 1))
                {
                    /* ver/flags(4) + ctime/mtime (4+4 or 8+8) -> track id */
                    lseek(fd, body + (ver ? 20 : 12), SEEK_SET);
                    rd_u32(fd, &t->id);
                }
            }
            break;

        case ID_mdhd:
            if (t)
            {
                unsigned char ver;
                if (rd(fd, &ver, 1))
                {
                    lseek(fd, body + (ver ? 20 : 12), SEEK_SET);
                    rd_u32(fd, &t->timescale);
                }
            }
            break;

        case ID_stts: if (t) t->stts_off = body; break;
        case ID_stsc: if (t) t->stsc_off = body; break;
        case ID_stsz: if (t) t->stsz_off = body; break;
        case ID_stco: if (t) { t->stco_off = body; t->co64 = false; } break;
        case ID_co64: if (t) { t->stco_off = body; t->co64 = true; } break;

        case ID_chap:   /* inside tref: the referenced chapter track ids */
            for (uint64_t p = body; p + 4 <= pos + size
                                    && ctx.nrefs < MP4_MAX_REFS; p += 4)
            {
                uint32_t ref;
                lseek(fd, p, SEEK_SET);
                if (!rd_u32(fd, &ref))
                    break;
                ctx.chap_ids[ctx.nrefs++] = ref;
            }
            break;

        case ID_chpl:
            ctx.chpl_off = body;
            break;
        }

        pos += size;
    }
}

static struct mp4_trak *find_trak(uint32_t id)
{
    for (int i = 0; i < ctx.ntraks; i++)
        if (ctx.traks[i].id == id)
            return &ctx.traks[i];
    return NULL;
}

/* Decode one title sample (u16be byte count, then UTF-8 or BOM'd UTF-16). */
static void read_title(int fd, uint64_t off, uint32_t sample_size,
                       char *out, size_t outsz)
{
    uint16_t len = 0;
    out[0] = '\0';
    lseek(fd, off, SEEK_SET);
    if (rd_u16(fd, &len) && len > 0)
    {
        if (sample_size >= 2 && len > sample_size - 2)
            len = sample_size - 2;
        if (len > sizeof(raw))
            len = sizeof(raw);
        if (rd(fd, raw, len))
        {
            if (len >= 2 && ((raw[0] == 0xFE && raw[1] == 0xFF) ||
                             (raw[0] == 0xFF && raw[1] == 0xFE)))
            {
                bool le = (raw[0] == 0xFF);
                unsigned char *p = utf16decode(raw + 2,
                                               (unsigned char *)out,
                                               (len - 2) / 2, outsz - 1, le);
                *p = '\0';
            }
            else
            {
                size_t n = len < outsz - 1 ? len : outsz - 1;
                memcpy(out, raw, n);
                out[n] = '\0';
            }
        }
    }
}

/* QuickTime chapter track -> found[].  Returns the chapter count. */
static int load_qt_chapters(int fd, const struct mp4_trak *t)
{
    if (!t || !t->timescale || !t->stts_off || !t->stsc_off ||
        !t->stsz_off || !t->stco_off)
        return 0;

    /* chapter start times: running sum of the stts sample durations */
    uint32_t v, nent;
    lseek(fd, t->stts_off, SEEK_SET);
    if (!rd_u32(fd, &v) || !rd_u32(fd, &nent))
        return 0;
    int n = 0;
    uint64_t acc = 0;
    for (uint32_t i = 0; i < nent && n < MAX_TRACKS; i++)
    {
        uint32_t cnt, delta;
        if (!rd_u32(fd, &cnt) || !rd_u32(fd, &delta))
            return 0;
        for (uint32_t j = 0; j < cnt && n < MAX_TRACKS; j++)
        {
            found[n++].offset = acc * 1000 / t->timescale;
            acc += delta;
        }
    }
    if (n < 2)
        return 0;

    /* sample sizes */
    uint32_t uniform, cnt;
    lseek(fd, t->stsz_off, SEEK_SET);
    if (!rd_u32(fd, &v) || !rd_u32(fd, &uniform) || !rd_u32(fd, &cnt))
        return 0;
    if ((int)cnt < n)
        n = cnt;
    for (int i = 0; i < n; i++)
        if (uniform)
            ctx.sample_size[i] = uniform;
        else if (!rd_u32(fd, &ctx.sample_size[i]))
            return 0;

    /* chunk offsets */
    uint32_t nchunks;
    lseek(fd, t->stco_off, SEEK_SET);
    if (!rd_u32(fd, &v) || !rd_u32(fd, &nchunks))
        return 0;
    if (nchunks > MAX_TRACKS)
        nchunks = MAX_TRACKS;     /* n <= 99 samples never need more chunks */
    for (uint32_t i = 0; i < nchunks; i++)
    {
        if (t->co64)
        {
            if (!rd_u64(fd, &ctx.chunk_off[i]))
                return 0;
        }
        else
        {
            uint32_t o;
            if (!rd_u32(fd, &o))
                return 0;
            ctx.chunk_off[i] = o;
        }
    }

    /* sample-to-chunk map */
    uint32_t nstsc;
    lseek(fd, t->stsc_off, SEEK_SET);
    if (!rd_u32(fd, &v) || !rd_u32(fd, &nstsc))
        return 0;
    if (nstsc > MAX_TRACKS)
        nstsc = MAX_TRACKS;
    for (uint32_t i = 0; i < nstsc; i++)
    {
        uint32_t desc;
        if (!rd_u32(fd, &ctx.stsc_first[i]) ||
            !rd_u32(fd, &ctx.stsc_spc[i]) || !rd_u32(fd, &desc))
            return 0;
    }
    if (nstsc == 0)
        return 0;

    /* absolute file offset of each title sample */
    int sample = 0;
    uint32_t entry = 0;
    for (uint32_t c = 1; c <= nchunks && sample < n; c++)
    {
        while (entry + 1 < nstsc && c >= ctx.stsc_first[entry + 1])
            entry++;
        uint64_t off = ctx.chunk_off[c - 1];
        for (uint32_t s = 0; s < ctx.stsc_spc[entry] && sample < n; s++)
        {
            ctx.sample_off[sample] = off;
            off += ctx.sample_size[sample];
            sample++;
        }
    }
    n = sample;
    if (n < 2)
        return 0;

    for (int i = 0; i < n; i++)
        read_title(fd, ctx.sample_off[i], ctx.sample_size[i],
                   found[i].title, sizeof found[i].title);
    return n;
}

/* Nero chpl atom -> found[] (when there's no chapter track).  Layout as the
 * reader in lib/rbcodec/metadata/mp4.c has it: 8 bytes of version/flags and
 * reserved, a u8 count, then per chapter a u64be time in 100 ns units, a u8
 * length and the title. */
static int load_chpl_chapters(int fd)
{
    unsigned char count, len;
    lseek(fd, ctx.chpl_off + 8, SEEK_SET);
    if (!rd(fd, &count, 1))
        return 0;
    int n = count < MAX_TRACKS ? count : MAX_TRACKS;
    for (int i = 0; i < n; i++)
    {
        uint64_t ts;
        if (!rd_u64(fd, &ts) || !rd(fd, &len, 1))
            return 0;
        found[i].offset = ts / 10000;
        char *title = found[i].title;
        size_t want = len < sizeof found[i].title - 1 ? len
                                                      : sizeof found[i].title - 1;
        if (!rd(fd, title, want))
            return 0;
        title[want] = '\0';
        if (want < len)
            lseek(fd, len - want, SEEK_CUR);
    }
    return n;
}

static int mp4_chapters(int fd)
{
    memset(&ctx, 0, sizeof ctx);
    mp4_walk(fd, 0, filesize(fd), 0);

    int n = 0;
    for (int i = 0; i < ctx.nrefs && n < 2; i++)
        n = load_qt_chapters(fd, find_trak(ctx.chap_ids[i]));
    if (n < 2 && ctx.chpl_off)
        n = load_chpl_chapters(fd);
    return n;
}

/* ==== ID3v2 ============================================================== */

static uint32_t syncsafe(const unsigned char *b)
{
    return (b[0] & 0x7f) << 21 | (b[1] & 0x7f) << 14 | (b[2] & 0x7f) << 7
           | (b[3] & 0x7f);
}

struct id3_frame
{
    char id[4];
    unsigned char format;   /* 2nd flags byte: compressed, encrypted, ... */
    uint64_t body, end;
};

/* The frame at pos, if one fits before end; padding ends the frames.  An
 * ID3v2.4 frame's size is syncsafe, unless a top bit is set: some taggers
 * write it plain, as ID3v2.3 has it. */
static bool id3_frame(int fd, int ver, uint64_t pos, uint64_t end,
                      struct id3_frame *f)
{
    unsigned char b[10];
    if (pos + 10 > end || lseek(fd, pos, SEEK_SET) < 0 || !rd(fd, b, 10)
        || !b[0])
        return false;
    bool plain = ver == 3 || ((b[4] | b[5] | b[6] | b[7]) & 0x80);
    memcpy(f->id, b, 4);
    f->format = b[9];
    f->body = pos + 10;
    f->end = f->body + (plain ? BE32(b[4], b[5], b[6], b[7]) : syncsafe(b + 4));
    return f->end <= end;
}

/* The bytes before a nul, or all len */
static size_t text_len(const unsigned char *p, size_t len)
{
    const unsigned char *nul = memchr(p, 0, len);
    return nul ? (size_t)(nul - p) : len;
}

/* A text frame's body: an encoding byte, then the text */
static void id3_text(const unsigned char *p, size_t len, char *out,
                     size_t outsz)
{
    unsigned char *o = (unsigned char *)out;
    if (len-- < 1)
        len = 0;
    switch (len ? *p++ : 0xff)
    {
    case 0:     /* ISO-8859-1, read in the default codepage as Rockbox
                   reads other tags */
        o = iso_decode_ex(p, o, -1, text_len(p, len), outsz - 1);
        break;
    case 1:     /* UTF-16 after a byte order mark */
    case 2:     /* UTF-16BE */
    {
        bool le = false;
        if (len >= 2 && ((p[0] == 0xFF && p[1] == 0xFE) ||
                         (p[0] == 0xFE && p[1] == 0xFF)))
        {
            le = p[0] == 0xFF;
            p += 2;
            len -= 2;
        }
        size_t units = 0;
        while (units * 2 + 1 < len && (p[units * 2] | p[units * 2 + 1]))
            units++;
        o = utf16decode(p, o, units, outsz - 1, le);
        break;
    }
    case 3:     /* UTF-8 */
    {
        size_t n = text_len(p, len);
        if (n > outsz - 1)
            n = outsz - 1;
        memcpy(o, p, n);
        o += n;
        break;
    }
    }
    *o = '\0';
}

/* A CHAP frame: an element ID to a nul; start and end times in ms; start and
 * end byte offsets; then sub-frames, TIT2 the title. */
static bool id3_chap(int fd, int ver, uint64_t body, uint64_t end,
                     struct cue_track_info *t)
{
    size_t len = end - body < sizeof raw ? end - body : sizeof raw;
    if (lseek(fd, body, SEEK_SET) < 0 || !rd(fd, raw, len))
        return false;
    unsigned char *nul = memchr(raw, 0, len);
    if (!nul || nul + 17 > raw + len)
        return false;
    t->offset = BE32(nul[1], nul[2], nul[3], nul[4]);
    t->title[0] = '\0';

    struct id3_frame f;
    for (uint64_t pos = body + (nul + 17 - raw);
         id3_frame(fd, ver, pos, end, &f); pos = f.end)
        if (!memcmp(f.id, "TIT2", 4) && !f.format)
        {
            len = f.end - f.body < sizeof raw ? f.end - f.body : sizeof raw;
            lseek(fd, f.body, SEEK_SET);
            if (rd(fd, raw, len))
                id3_text(raw, len, t->title, sizeof t->title);
            break;
        }
    return true;
}

/* The CHAP frames of an ID3v2.3 or 2.4 tag at the start of the file (CHAP
 * came with 2.3).  A tag unsynchronised throughout, or a frame compressed,
 * encrypted or otherwise transformed, is passed over. */
static int id3v2_chapters(int fd)
{
    unsigned char h[10];
    if (!rd(fd, h, 10) || memcmp(h, "ID3", 3) || (h[3] != 3 && h[3] != 4)
        || (h[5] & 0x80))
        return 0;
    int ver = h[3];
    uint64_t pos = 10, end = 10 + syncsafe(h + 6);
    if (h[5] & 0x40)            /* an extended header */
    {
        unsigned char b[4];
        if (!rd(fd, b, 4))
            return 0;
        pos += ver == 3 ? 4 + BE32(b[0], b[1], b[2], b[3]) : syncsafe(b);
    }

    int n = 0;
    struct id3_frame f;
    for (; n < MAX_TRACKS && id3_frame(fd, ver, pos, end, &f); pos = f.end)
        if (!memcmp(f.id, "CHAP", 4) && !f.format
            && id3_chap(fd, ver, f.body, f.end, &found[n]))
            n++;
    return n;
}

/* ==== Vorbis comments ===================================================== */

static struct
{
    unsigned long num[MAX_TRACKS];   /* the nnn of CHAPTERnnn */
    bool timed[MAX_TRACKS];
} vc;

/* "HH:MM:SS.mmm"; fewer fields, or fraction digits, are taken too */
static bool parse_time(const char *s, unsigned long *ms)
{
    unsigned long t = 0;
    for (int fields = 0; fields < 3; )
    {
        if (!isdigit((unsigned char)*s))
            return false;
        unsigned long v = 0;
        while (isdigit((unsigned char)*s))
            v = v * 10 + (*s++ - '0');
        t = t * 60 + v;
        if (++fields < 3 && *s == ':')
            s++;
        else
            break;
    }
    t *= 1000;
    if (*s == '.')
        for (unsigned long scale = 100; isdigit((unsigned char)*++s);
             scale /= 10)
            t += (*s - '0') * scale;
    *ms = t;
    return *s == '\0';
}

static bool ogg_u32(struct ogg_file *f, uint32_t *v)
{
    unsigned char b[4];
    if (ogg_file_read(f, b, 4) != 4)
        return false;
    *v = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
    return true;
}

/* The slot for CHAPTERnnn, taken if it's new; -1 once all are */
static int chapter_slot(unsigned long num, int *n)
{
    for (int k = 0; k < *n; k++)
        if (vc.num[k] == num)
            return k;
    if (*n == MAX_TRACKS)
        return -1;
    int k = (*n)++;
    vc.num[k] = num;
    vc.timed[k] = false;
    found[k].offset = 0;
    found[k].title[0] = '\0';
    return k;
}

/* The comments at f: a vendor string, a count, then "NAME=value" each */
static int vorbis_chapters(struct ogg_file *f)
{
    uint32_t len, count;
    if (!ogg_u32(f, &len) || ogg_file_read(f, NULL, len) < 0
        || !ogg_u32(f, &count))
        return 0;

    int n = 0;
    for (uint32_t i = 0; i < count && ogg_u32(f, &len); i++)
    {
        char name[32], time[24];
        size_t used = 0;
        char c = 0;
        while (used < len && ogg_file_read(f, &c, 1) == 1)
        {
            if (used < sizeof name)
                name[used] = c;
            used++;
            if (c == '=')
                break;
        }
        if (c != '=' || used > sizeof name)
            name[0] = '\0';          /* a name too long for any CHAPTER tag */
        else
            name[used - 1] = '\0';
        len -= used;

        char *suffix;
        unsigned long num;
        if (!strncasecmp(name, "CHAPTER", 7) && isdigit((unsigned char)name[7])
            && ((num = strtoul(name + 7, &suffix, 10)), true)
            && (!*suffix || !strcasecmp(suffix, "NAME")))
        {
            int k = chapter_slot(num, &n);
            char *dst = *suffix ? found[k < 0 ? 0 : k].title : time;
            size_t room = *suffix ? sizeof found[0].title : sizeof time;
            size_t want = len < room - 1 ? len : room - 1;
            if (k >= 0 && ogg_file_read(f, dst, want) == (ssize_t)want)
            {
                dst[want] = '\0';
                len -= want;
                if (!*suffix)
                    vc.timed[k] = parse_time(time, &found[k].offset);
            }
        }
        if (len && ogg_file_read(f, NULL, len) < 0)
            break;
    }

    int m = 0;     /* a name with no time is no chapter */
    for (int k = 0; k < n; k++)
        if (vc.timed[k])
        {
            if (m != k)
                found[m] = found[k];
            m++;
        }
    return m;
}

static int ogg_chapters(int fd)
{
    struct ogg_file f;
    int type = get_ogg_format_and_move_to_comments(fd, raw);
    if (type == AFMT_UNKNOWN || !ogg_file_init(&f, fd, type, 0))
        return 0;
    return vorbis_chapters(&f);
}

/* FLAC's VORBIS_COMMENT block (type 4), after an ID3v2 tag if there is one */
static int flac_chapters(int fd)
{
    unsigned char b[10];
    if (!rd(fd, b, 10))
        return 0;
    off_t pos = memcmp(b, "ID3", 3) ? 0
              : 10 + syncsafe(b + 6) + (b[5] & 0x10 ? 10 : 0);
    if (lseek(fd, pos, SEEK_SET) < 0 || !rd(fd, b, 4) || memcmp(b, "fLaC", 4))
        return 0;
    while (rd(fd, b, 4))
    {
        uint32_t len = b[1] << 16 | b[2] << 8 | b[3];
        if ((b[0] & 0x7f) == 4)
        {
            struct ogg_file f;
            return ogg_file_init(&f, fd, AFMT_FLAC, len) ? vorbis_chapters(&f)
                                                         : 0;
        }
        if ((b[0] & 0x80) || lseek(fd, len, SEEK_CUR) < 0)   /* the last */
            break;
    }
    return 0;
}

/* ==== the cuesheet ======================================================== */

/* Chaptering tools often leave XML-escaped text in titles ("Quinn&apos;s
 * God"); decode the five predefined entities in place. */
static void unescape_entities(char *s)
{
    static const struct { const char *ent; char ch; } tab[] = {
        { "&amp;", '&' }, { "&apos;", '\'' }, { "&quot;", '"' },
        { "&lt;", '<' }, { "&gt;", '>' },
    };
    char *w = s;
    while (*s)
    {
        char c = *s;
        if (c == '&')
            for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++)
            {
                size_t n = strlen(tab[i].ent);
                if (!strncmp(s, tab[i].ent, n))
                {
                    c = tab[i].ch;
                    s += n - 1;
                    break;
                }
            }
        *w++ = c;
        s++;
    }
    *w = '\0';
}

/* found[0..n) -> cue in start order, a repeated start dropped (the one listed
 * first kept), the untitled named.  Two chapters or more, or there's nothing
 * to skip between. */
static const struct cuesheet *make_cuesheet(const char *path, int n)
{
    unsigned char order[MAX_TRACKS];
    for (int i = 0; i < n; i++)         /* a stable insertion sort */
    {
        int j = i;
        for (; j > 0 && found[order[j - 1]].offset > found[i].offset; j--)
            order[j] = order[j - 1];
        order[j] = i;
    }

    memset(&cue, 0, sizeof cue);
    int m = 0;
    for (int i = 0; i < n; i++)
        if (!m || found[order[i]].offset != cue.tracks[m - 1].offset)
            cue.tracks[m++] = found[order[i]];
    if (m < 2)
        return NULL;

    /* the engine counts what comes before the first chapter as in it, so
     * that's where the chapter starts */
    cue.tracks[0].offset = 0;
    for (int i = 0; i < m; i++)
    {
        char *title = cue.tracks[i].title;
        unescape_entities(title);
        if (!title[0])
            snprintf(title, sizeof cue.tracks[i].title, "Chapter %d", i + 1);
    }
    cue.track_count = m;
    strmemccpy(cue.path, path, sizeof cue.path);
    strmemccpy(cue.file, path, sizeof cue.file);
    cue.curr_track = cue.tracks;
    return &cue;
}

const struct cuesheet *trimpod_chapters_load(const struct mp3entry *id3)
{
    int fd = open(id3->path, O_RDONLY);
    if (fd < 0)
        return NULL;

    int n;
    switch (id3->codectype)
    {
    case AFMT_MP4_AAC:
    case AFMT_MP4_AAC_HE:
    case AFMT_MP4_ALAC:
        n = mp4_chapters(fd);
        break;
    case AFMT_OGG_VORBIS:
    case AFMT_OPUS:
    case AFMT_SPEEX:
        n = ogg_chapters(fd);
        break;
    case AFMT_FLAC:
        n = flac_chapters(fd);
        break;
    default:            /* MP3, AAC and the rest: an ID3v2 tag at the start */
        n = id3v2_chapters(fd);
        break;
    }
    close(fd);
    return make_cuesheet(id3->path, n);
}
