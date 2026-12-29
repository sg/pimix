// fsck.fat: checks a FAT16 or FAT32 file system, and puts right what a power cut or a pulled card
// left wrong in it.
//
//   fsck.fat [-p|-y|-n] [-f] [-s] DEVICE
//
// -y repairs everything without asking, -n changes nothing, and -p makes only the repairs that
// take nothing away that a file still leads to. A file system marked clean is checked only with
// -f. -s keeps clusters that no file has as files FSCK0000.REC and on in the root directory. The
// exit status is fsck's: 0 for nothing wrong, 1 for errors put right, 4 for errors left, 8 for a
// check that could not be made and 16 for a wrong command line.
//
// The checks, in order:
//   1. the copies of the table of clusters (the FAT) against each other
//   2. every directory: its entries, and where their chains of clusters lead
//   3. clusters that two files have, and those that none has
//   4. chains that are longer than their files
//   5. the count of free clusters
//
// Memory: some 40 bytes for each directory and a bit for every cluster. With less room than that
// for the bits, step 3 is made for a part of the clusters at a time, and reads all directories
// again for each.

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define EXIT_FIXED  1
#define EXIT_LEFT   4
#define EXIT_FAILED 8
#define EXIT_USAGE  16

#define SECTOR 512u
#define SLOT   32u
#define PAGE   4096u
#define PAGES_MOST  32u
// smaller only where a test has it do with little memory
#ifndef BITS_MOST
#define BITS_MOST 0xffffffffu
#endif
#define PAGES_LEAST 4u

#define ATTR_LABEL 0x08
#define ATTR_DIR   0x10
#define ATTR_LONG  0x0f
#define SLOT_FREE  0xe5
#define LAST_LONG  0x40
#define LONG_UNITS 13u
#define LONG_PARTS 20u
// what a directory has room for: 65536 slots
#define DIR_BYTES_MOST (65536u * SLOT)

// what table_get() gives for a cluster that cannot be used and for the end of a chain
#define BAD 0x0ffffff7u
#define END 0x0fffffffu
#define UNKNOWN 0xffffffffu

#define NAMES 256u
#define PATH_SHOWN 300

enum { ASK, YES, NO };

struct dir {
    // the first cluster, 0 for the root of FAT16
    uint32_t first;
    uint32_t parent;
    // the next with the same hash, UNKNOWN after the last
    uint32_t next;
    char *name;
};

// A place in a directory. The slot there is in dbuf.
struct scan {
    uint32_t cluster;
    // the sector dbuf was read from, and how many follow it before the cluster ends
    uint32_t sector;
    uint32_t rest;
    uint32_t held;
    uint32_t slot;
    // how much of it has been gone through, as one whose clusters go in a circle has no end
    uint32_t bytes;
    int ended;
};

// The slots of a long name, before the slot of the file they are for.
struct pending {
    uint64_t at[LONG_PARTS];
    unsigned count;
    // the number the next part must have, 0 when all are there
    unsigned want;
    uint8_t sum;
    int whole;
};

struct entry {
    uint64_t at;
    uint8_t raw[SLOT];
    char name[LONG_PARTS * LONG_UNITS * 3 + 1];
};

static const char *device, *program = "fsck.fat";
static int fd, writable, answer = ASK, preen, salvage;
static unsigned fixed, left;
// a directory was damaged, or a file is left with clusters that lead nowhere, so clusters that no file has
// may be from there
static int damaged;
// contents that an entry should lead to were not found, so -p saves clusters that no file has: they may be those
static int missing;

static int fat32;
static uint32_t reserved, copies, table_start, table_sectors, root_start, root_sectors, data_start, per_cluster;
static uint32_t cluster_bytes, clusters, root_cluster, info_sector;
// the kind of medium, which the table's first entry repeats
static uint8_t medium;
// the copies of the table still differ, so each page is the better one of them
static int copies_differ;

static uint8_t *pages, *dbuf, *io;
// a bit for each page of the table that has something in it, so that the rest need not be read again
static uint8_t *filled;
static uint32_t page_count, page_of[PAGES_MOST];
static uint32_t dbuf_sector = UNKNOWN, dbuf_sectors;

static struct dir *dirs;
static uint32_t dir_count, dir_room, hashes[NAMES];
static uint32_t files, long_chains;
static int shared_left;

static uint8_t *used;
static uint32_t window_start, window_size, free_total, used_total, next_free;

static struct pending pending;
// whether strange slots are reported, which only the first pass over the directories does
static int reporting;
static uint16_t units[LONG_PARTS * LONG_UNITS];

static void failed(const char *fmt, ...)
{
    va_list ap;

    fflush(stdout);
    fprintf(stderr, "%s: %s: ", program, device);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(EXIT_FAILED);
}

static void *get_memory(size_t n)
{
    void *p = calloc(1, n);

    if (!p)
        failed("not enough memory to check a file system with so many directories");
    return p;
}

static void read_at(uint64_t offset, void *buf, size_t n)
{
    char *p = buf;

    while (n) {
        ssize_t got = pread(fd, p, n, (off_t)offset);

        if (got <= 0)
            failed("read at byte %llu: %s", (unsigned long long)offset, got < 0 ? strerror(errno) : "end of device");
        p += got;
        offset += (uint64_t)got;
        n -= (size_t)got;
    }
}

static void write_at(uint64_t offset, const void *buf, size_t n)
{
    const char *p = buf;

    if (!writable)
        return;
    while (n) {
        ssize_t put = pwrite(fd, p, n, (off_t)offset);

        if (put <= 0)
            failed("write at byte %llu: %s", (unsigned long long)offset, put < 0 ? strerror(errno) : "no room");
        p += put;
        offset += (uint64_t)put;
        n -= (size_t)put;
    }
}

static void sync_device(void)
{
    if (writable && fsync(fd) && errno != EINVAL)
        failed("write: %s", strerror(errno));
}

// Says what is wrong and finds out whether it is to be put right. What is not safe takes something
// away that may be wanted, or guesses, and is left alone by -p.
static int fix(int safe, const char *fmt, ...)
{
    char line[32];
    va_list ap;
    int yes = answer == YES && (safe || !preen);

    printf("%s: ", device);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (answer == ASK) {
        printf(". Fix? (y, n, or a for this and all that follow) ");
        fflush(stdout);
        if (fgets(line, sizeof line, stdin)) {
            yes = line[0] == 'y' || line[0] == 'Y' || line[0] == 'a' || line[0] == 'A';
            if (line[0] == 'a' || line[0] == 'A')
                answer = YES;
        }
    } else {
        printf(yes ? ": fixed\n" : ": not fixed\n");
    }
    if (yes) {
        fixed++;
    } else {
        left++;
        if (!safe)
            damaged = 1;
    }
    return yes;
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static int valid(uint32_t cluster)
{
    return cluster >= 2 && cluster < clusters + 2;
}

static uint32_t cluster_sector(uint32_t cluster)
{
    return data_start + (cluster - 2) * per_cluster;
}

// ---- the table of clusters

static uint32_t value_at(const uint8_t *p)
{
    uint32_t v = fat32 ? get32(p) & 0x0fffffff : get16(p);

    if (!fat32 && v >= 0xfff7)
        v |= 0x0fff0000;
    return v > BAD ? END : v;
}

// The table's first entry, which is for no cluster.
static int first_entry_ok(const uint8_t *p)
{
    return fat32 ? (get32(p) & 0x0fffffff) == (0x0fffff00u | medium) : get16(p) == (0xff00u | medium);
}

// How many entries of a piece of the table cannot be right.
static unsigned wrong_entries(const uint8_t *piece, uint32_t first, uint32_t bytes)
{
    unsigned n = 0, size = fat32 ? 4 : 2;

    if (!first && !first_entry_ok(piece))
        n += bytes;
    for (uint32_t i = 0; i < bytes / size; i++) {
        uint32_t v = value_at(piece + i * size);

        if (first + i >= 2 && first + i < clusters + 2 && v && v < BAD && !valid(v))
            n++;
    }
    return n;
}

static uint32_t table_bytes(uint32_t page)
{
    uint32_t left_over = table_sectors * SECTOR - page * PAGE;

    return left_over < PAGE ? left_over : PAGE;
}

static uint64_t table_place(uint32_t page, unsigned copy)
{
    return ((uint64_t)table_start + (uint64_t)copy * table_sectors) * SECTOR + (uint64_t)page * PAGE;
}

// Reads a page of the table: for each of its sectors, the copy with the fewest entries that cannot be
// right, which is the first copy if they are equally good. Returns how many sectors differ.
static unsigned better_page(uint32_t page, uint8_t *to)
{
    uint32_t bytes = table_bytes(page), per_sector = SECTOR / (fat32 ? 4 : 2);
    unsigned differ = 0;

    read_at(table_place(page, 0), to, bytes);
    for (unsigned copy = 1; copy < copies; copy++) {
        read_at(table_place(page, copy), io, bytes);
        for (uint32_t at = 0; at < bytes; at += SECTOR) {
            uint32_t first = (page * (PAGE / SECTOR) + at / SECTOR) * per_sector;

            if (!memcmp(to + at, io + at, SECTOR))
                continue;
            differ++;
            if (wrong_entries(io + at, first, SECTOR) < wrong_entries(to + at, first, SECTOR))
                memcpy(to + at, io + at, SECTOR);
        }
    }
    return differ;
}

static uint8_t *table_entry(uint32_t cluster)
{
    uint32_t byte = cluster * (fat32 ? 4 : 2), page = byte / PAGE, at = page % page_count;

    if (page_of[at] != page) {
        page_of[at] = UNKNOWN;
        if (copies_differ)
            better_page(page, pages + at * PAGE);
        else
            read_at(table_place(page, 0), pages + at * PAGE, table_bytes(page));
        page_of[at] = page;
    }
    return pages + at * PAGE + byte % PAGE;
}

static uint32_t table_get(uint32_t cluster)
{
    return value_at(table_entry(cluster));
}

static void table_write(uint32_t cluster, const uint8_t *p)
{
    uint32_t byte = cluster * (fat32 ? 4 : 2);
    const uint8_t *sector = p - byte % SECTOR;

    for (unsigned copy = 0; copy < copies; copy++)
        write_at(table_place(0, copy) + byte / SECTOR * SECTOR, sector, SECTOR);
}

static void table_set(uint32_t cluster, uint32_t value)
{
    uint8_t *p = table_entry(cluster);
    uint32_t page = cluster * (fat32 ? 4 : 2) / PAGE;

    if (value)
        filled[page / 8] |= (uint8_t)(1u << (page % 8));
    // the top four bits of an entry of FAT32 are not part of the number and are kept
    if (fat32)
        put32(p, (get32(p) & 0xf0000000) | value);
    else
        put16(p, value);
    table_write(cluster, p);
}

// Whether a chain can go on to a cluster, which must be one there is, in use, and not marked bad.
static int leads_on(uint32_t cluster)
{
    uint32_t v;

    if (!valid(cluster))
        return 0;
    v = table_get(cluster);
    return v && v != BAD;
}

static void compare_copies(void)
{
    uint32_t count = (table_sectors * SECTOR + PAGE - 1) / PAGE;
    unsigned differ = 0;

    filled = get_memory(count / 8 + 1);
    for (uint32_t page = 0; page < count; page++) {
        unsigned more = better_page(page, pages), at = 0;

        differ += more;
        while (at < PAGE && !pages[at])
            at++;
        if (more || at < table_bytes(page))
            filled[page / 8] |= (uint8_t)(1u << (page % 8));
    }
    if (!differ)
        return;
    copies_differ = 1;
    if (!fix(1, "the copies of the FAT differ in %u sector%s", differ, differ == 1 ? "" : "s"))
        return;
    for (uint32_t page = 0; page < count; page++) {
        if (!better_page(page, pages))
            continue;
        for (unsigned copy = 0; copy < copies; copy++)
            write_at(table_place(page, copy), pages, table_bytes(page));
    }
    sync_device();
    copies_differ = 0;
}

// ---- directories

// Changes a slot where it lies, and in the piece of the directory in memory if it is in that.
static void slot_write(uint64_t at, const uint8_t *slot)
{
    uint8_t sector[SECTOR];
    uint64_t start = at / SECTOR;

    if (dbuf_sector != UNKNOWN && start >= dbuf_sector && start < (uint64_t)dbuf_sector + dbuf_sectors)
        memcpy(dbuf + (at - (uint64_t)dbuf_sector * SECTOR), slot, SLOT);
    read_at(start * SECTOR, sector, SECTOR);
    memcpy(sector + at % SECTOR, slot, SLOT);
    write_at(start * SECTOR, sector, SECTOR);
}

static void scan_load(struct scan *s)
{
    uint32_t n = s->rest < PAGE / SECTOR ? s->rest : PAGE / SECTOR;

    if (dbuf_sector != s->sector || dbuf_sectors != n) {
        dbuf_sector = UNKNOWN;
        read_at((uint64_t)s->sector * SECTOR, dbuf, n * SECTOR);
        dbuf_sector = s->sector;
        dbuf_sectors = n;
    }
    s->held = n;
}

static void scan_start(struct scan *s, uint32_t first)
{
    memset(s, 0, sizeof *s);
    s->cluster = first;
    s->sector = first ? cluster_sector(first) : root_start;
    s->rest = first ? per_cluster : root_sectors;
    s->ended = !s->rest;
}

static uint64_t scan_place(const struct scan *s)
{
    return (uint64_t)s->sector * SECTOR + s->slot * SLOT;
}

// The slot at the place, or NULL at the end of the directory.
static uint8_t *scan_slot(struct scan *s)
{
    if (s->ended)
        return NULL;
    scan_load(s);
    if (!dbuf[s->slot * SLOT])
        return NULL;
    return dbuf + s->slot * SLOT;
}

static void scan_next(struct scan *s)
{
    if (++s->slot < s->held * SECTOR / SLOT)
        return;
    s->slot = 0;
    s->sector += s->held;
    s->rest -= s->held;
    if (s->rest)
        return;
    uint32_t next = s->cluster ? table_get(s->cluster) : END;

    s->bytes += cluster_bytes;
    if (next == END || !leads_on(next) || s->bytes >= DIR_BYTES_MOST) {
        s->ended = 1;
        return;
    }
    s->cluster = next;
    s->sector = cluster_sector(next);
    s->rest = per_cluster;
}

static uint32_t first_of(const uint8_t *e)
{
    return get16(e + 26) | (fat32 ? (uint32_t)get16(e + 20) << 16 : 0);
}

static void set_first(uint8_t *e, uint32_t first)
{
    put16(e + 26, first);
    if (fat32)
        put16(e + 20, first >> 16);
}

static void path_add(char *path, size_t room, const char *name)
{
    size_t n = strlen(path);

    snprintf(path + n, room - n, "/%s", name);
}

static void path_up(char *path, size_t room, uint32_t dir)
{
    if (!dir)
        return;
    path_up(path, room, dirs[dir].parent);
    path_add(path, room, dirs[dir].name);
}

static const char *path_of(uint32_t dir, const char *name)
{
    static char path[PATH_SHOWN];

    path[0] = 0;
    // the depth is bounded by what one path can show, so that a long way down takes no more stack
    unsigned depth = 0;

    for (uint32_t up = dir; up; up = dirs[up].parent)
        depth++;
    if (depth > 40)
        snprintf(path, sizeof path, "...");
    else
        path_up(path, sizeof path, dir);
    if (name)
        path_add(path, sizeof path, name);
    return *path ? path : "/";
}

static size_t put_utf8(char *to, uint32_t c)
{
    if (c < 0x20 || c == 0x7f)
        c = '?';
    if (c < 0x80) {
        to[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        to[0] = (char)(0xc0 | c >> 6);
        to[1] = (char)(0x80 | (c & 63));
        return 2;
    }
    // half of a pair for a character past the first 65536
    if (c >= 0xd800 && c < 0xe000)
        c = 0xfffd;
    to[0] = (char)(0xe0 | c >> 12);
    to[1] = (char)(0x80 | (c >> 6 & 63));
    to[2] = (char)(0x80 | (c & 63));
    return 3;
}

static void short_name(const uint8_t *e, char *to)
{
    unsigned n = 0;

    for (unsigned i = 0; i < 11; i++) {
        if (e[i] == ' ')
            continue;
        if (i >= 8 && !strchr(to, '.'))
            to[n++] = '.';
        to[n++] = e[i] < 0x20 || e[i] >= 0x7f ? '?' : (char)e[i];
        to[n] = 0;
    }
    to[n] = 0;
}

static void entry_name(struct entry *e)
{
    size_t n = 0;

    memset(e->name, 0, 16);
    if (!pending.whole) {
        short_name(e->raw, e->name);
        return;
    }
    for (unsigned i = 0; i < pending.count * LONG_UNITS && units[i]; i++)
        n += put_utf8(e->name + n, units[i]);
    e->name[n] = 0;
}

static uint8_t short_sum(const uint8_t *name)
{
    uint8_t sum = 0;

    for (unsigned i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name[i]);
    return sum;
}

static void free_slot(uint64_t at)
{
    uint8_t slot[SLOT];

    read_at(at, slot, SLOT);
    slot[0] = SLOT_FREE;
    slot_write(at, slot);
}

static void drop_long(void)
{
    for (unsigned i = 0; i < pending.count; i++)
        free_slot(pending.at[i]);
    pending.count = 0;
    pending.whole = 0;
}

static void remove_entry(struct entry *e)
{
    drop_long();
    free_slot(e->at);
    e->raw[0] = SLOT_FREE;
}

// Parts of a long name that lead to no file.
static void stray_parts(uint32_t dir)
{
    if (pending.count && reporting && fix(1, "%s has part of a long name that is no file's", path_of(dir, NULL)))
        drop_long();
    pending.count = 0;
    pending.whole = 0;
}

static void long_part(uint32_t dir, const uint8_t *e, uint64_t at)
{
    static const uint8_t place[LONG_UNITS] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    unsigned number = e[0] & ~(unsigned)LAST_LONG;

    if (e[0] & LAST_LONG || pending.count == LONG_PARTS)
        stray_parts(dir);
    if (!pending.count) {
        pending.want = (e[0] & LAST_LONG) && number && number <= LONG_PARTS ? number : LONG_PARTS + 1;
        pending.sum = e[13];
    }
    pending.at[pending.count++] = at;
    if ((e[11] != ATTR_LONG || e[12] || get16(e + 26)) && reporting && fix(1, "%s has part of a long name with a wrong mark", path_of(dir, NULL))) {
        uint8_t slot[SLOT];

        memcpy(slot, e, SLOT);
        slot[11] = ATTR_LONG;
        slot[12] = 0;
        put16(slot + 26, 0);
        slot_write(at, slot);
    }
    if (number && number == pending.want && e[13] == pending.sum) {
        for (unsigned i = 0; i < LONG_UNITS; i++)
            units[(number - 1) * LONG_UNITS + i] = get16(e + place[i]);
        pending.want--;
    } else {
        pending.want = LONG_PARTS + 1;
    }
}

// Whether a short name has a character that names cannot have, though the entry makes sense.
static int bad_name(const uint8_t *e)
{
    for (unsigned i = 0; i < 11; i++)
        if (strchr("*?<>|\":/\\", e[i]))
            return 1;
    return 0;
}

// Whether the bytes of a name are all ones that can be printed, or are of another alphabet.
static int printable(const uint8_t *e)
{
    for (unsigned i = 0; i < 11; i++)
        if ((e[i] < 0x20 && !(i == 0 && e[i] == 0x05)) || e[i] == 0x7f)
            return 0;
    return 1;
}

static int is_label(const uint8_t *e)
{
    return (e[11] & (ATTR_LABEL | ATTR_DIR | 0xc0)) == ATTR_LABEL && (e[11] & 0x3f) != ATTR_LONG && !get16(e + 26) &&
           printable(e) && !bad_name(e);
}

// Whether a slot can be a file's or a directory's.
static int sensible(const uint8_t *e)
{
    return !(e[11] & (0xc0 | ATTR_LABEL)) && e[0] != ' ' && printable(e);
}

// Goes on to the next file or directory of a directory. With checks, strange slots on the way are
// reported; without, they are passed over as they were then.
static int next_entry(struct scan *s, uint32_t dir, struct entry *e, int check)
{
    uint8_t *slot;

    pending.count = 0;
    pending.whole = 0;
    reporting = check;
    while ((slot = scan_slot(s))) {
        uint64_t at = scan_place(s);

        if (slot[0] == SLOT_FREE || is_label(slot) || (slot[0] == '.' && !(slot[11] & ATTR_LABEL))) {
            stray_parts(dir);
        } else if ((slot[11] & 0x3f) == ATTR_LONG) {
            long_part(dir, slot, at);
        } else {
            e->at = at;
            memcpy(e->raw, slot, SLOT);
            if (pending.count && !pending.want && pending.sum == short_sum(slot))
                pending.whole = 1;
            else
                stray_parts(dir);
            entry_name(e);
            if (sensible(e->raw)) {
                scan_next(s);
                return 1;
            }
            if (check) {
                damaged = 1;
                if (fix(0, "%s has an entry that makes no sense, \"%s\"", path_of(dir, NULL), e->name))
                    remove_entry(e);
            }
            pending.count = 0;
            pending.whole = 0;
        }
        scan_next(s);
    }
    stray_parts(dir);
    return 0;
}

static void entry_changed(struct entry *e)
{
    slot_write(e->at, e->raw);
}

static uint32_t dir_find(uint32_t first)
{
    uint32_t i = hashes[first % NAMES];

    while (i != UNKNOWN && dirs[i].first != first)
        i = dirs[i].next;
    return i;
}

static void dir_add(uint32_t first, uint32_t parent, const char *name)
{
    if (dir_count == dir_room) {
        struct dir *more = realloc(dirs, (dir_room + 64) * sizeof *dirs);

        if (!more)
            failed("not enough memory to check a file system with so many directories");
        dirs = more;
        dir_room += 64;
    }
    struct dir *d = &dirs[dir_count];

    d->first = first;
    d->parent = parent;
    d->name = NULL;
    if (*name) {
        d->name = get_memory(strlen(name) + 1);
        strcpy(d->name, name);
    }
    d->next = hashes[first % NAMES];
    hashes[first % NAMES] = dir_count++;
}

// ---- step 2: what entries lead to

static uint64_t clusters_for(uint32_t size)
{
    return ((uint64_t)size + cluster_bytes - 1) / cluster_bytes;
}

// The cluster of a chain that leads back to one before it.
static uint32_t loop_end(uint32_t first)
{
    uint32_t slow = first, fast = first, last;

    do {
        slow = table_get(slow);
        fast = table_get(table_get(fast));
    } while (slow != fast);
    // two that start from the beginning and from where those met come to the loop together
    for (slow = first; slow != fast; slow = table_get(slow))
        fast = table_get(fast);
    last = fast;
    while (table_get(last) != slow)
        last = table_get(last);
    return last;
}

// Follows a chain to its end, for as many clusters as the file needs, and ends it where it leads to
// somewhere it cannot. Returns how many clusters there are, and in *over whether there are more
// than are needed, or -1 if where it leads was left as it is.
static uint64_t follow(uint32_t first, uint64_t need, const char *path, int is_dir, int *over)
{
    uint32_t c = first, mark = 0;
    uint64_t n = 0, turn = 1;

    *over = 0;
    for (;;) {
        uint32_t next = table_get(c);

        n++;
        if (next == END)
            return n;
        if (n == need) {
            *over = 1;
            return n;
        }
        if (!leads_on(next)) {
            // a cluster that is there but free is what a power cut leaves of a file that was growing
            if (is_dir && !(valid(next) && table_get(next) == 0))
                damaged = 1;
            if (fix(valid(next) && !table_get(next), "%s: its clusters lead to one that %s", path,
                    !valid(next) ? "does not exist" : table_get(next) ? "is marked bad" : "is free"))
                table_set(c, END);
            else
                *over = -1;
            return n;
        }
        if (next == mark) {
            uint32_t last = loop_end(first);

            damaged |= is_dir;
            if (fix(0, "%s: its clusters go round in a circle", path))
                table_set(last, END);
            else
                *over = -1;
            for (n = 1, c = first; c != last; c = table_get(c))
                n++;
            return n;
        }
        if (n == turn) {
            mark = next;
            turn *= 2;
        }
        c = next;
    }
}

static void check_file(uint32_t dir, struct entry *e)
{
    uint32_t first = first_of(e->raw), size = get32(e->raw + 28);
    uint64_t need = clusters_for(size), have;
    const char *path = path_of(dir, e->name);
    int over;

    files++;
    if (!first && !size)
        return;
    if (!first || !size) {
        missing = 1;
        if (fix(1, first ? "%s is empty but has clusters" : "%s has a size but no contents", path)) {
            set_first(e->raw, 0);
            put32(e->raw + 28, 0);
            entry_changed(e);
        }
        return;
    }
    if (!leads_on(first)) {
        missing = 1;
        if (valid(first) ? table_get(first) == BAD : 1)
            damaged = 1;
        if (fix(valid(first) && !table_get(first), "%s: its contents would be in a cluster that %s", path,
                !valid(first) ? "does not exist" : table_get(first) ? "is marked bad" : "is free")) {
            set_first(e->raw, 0);
            put32(e->raw + 28, 0);
            entry_changed(e);
        }
        return;
    }
    have = follow(first, need, path, 0, &over);
    if (over < 0)
        return;
    if (have < need) {
        missing = 1;
        if (fix(1, "%s should have %lu bytes, and only %lu are there", path, (unsigned long)size,
                (unsigned long)(have * cluster_bytes))) {
            put32(e->raw + 28, (uint32_t)(have * cluster_bytes));
            entry_changed(e);
        }
    } else if (over) {
        long_chains++;
    }
}

static int is_dots(const uint8_t *slot, unsigned dots)
{
    uint8_t name[11];

    memset(name, ' ', sizeof name);
    memset(name, '.', dots);
    return !memcmp(slot, name, sizeof name) && (slot[11] & ATTR_DIR) && !(slot[11] & ATTR_LABEL);
}

static void check_dir(uint32_t parent, struct entry *e)
{
    uint32_t first = first_of(e->raw), above = parent ? dirs[parent].first : 0;
    uint64_t start = (uint64_t)cluster_sector(first) * SECTOR;
    const char *path = path_of(parent, e->name);
    uint8_t slots[2 * SLOT];
    int over;

    if (!leads_on(first)) {
        missing = 1;
        if (!valid(first) || table_get(first) == BAD)
            damaged = 1;
        if (fix(valid(first) && !table_get(first), "the directory %s has lost what was in it", path))
            remove_entry(e);
        return;
    }
    if (dir_find(first) != UNKNOWN) {
        if (fix(1, "%s is the same directory as another", path))
            remove_entry(e);
        return;
    }
    read_at(start, slots, sizeof slots);
    if (!is_dots(slots, 1) && !is_dots(slots + SLOT, 2)) {
        damaged = 1;
        if (fix(0, "%s is said to be a directory, but holds something else", path))
            remove_entry(e);
        return;
    }
    for (unsigned dots = 1; dots <= 2; dots++) {
        uint8_t *slot = slots + (dots - 1) * SLOT;
        uint32_t is = dots == 1 ? first : above;

        if (!is_dots(slot, dots)) {
            if (fix(0, "%s has no entry for %s", path, dots == 1 ? "itself" : "the directory it is in")) {
                memcpy(slot, e->raw, SLOT);
                memset(slot, ' ', 11);
                memset(slot, '.', dots);
                slot[11] = ATTR_DIR;
                slot[12] = 0;
                set_first(slot, is);
                slot_write(start + (dots - 1) * SLOT, slot);
            }
        } else if (first_of(slot) != is &&
                   fix(1, "%s has the wrong entry for %s", path, dots == 1 ? "itself" : "the directory it is in")) {
            set_first(slot, is);
            slot_write(start + (dots - 1) * SLOT, slot);
        }
    }
    if (get32(e->raw + 28) && fix(1, "the directory %s has a size", path)) {
        put32(e->raw + 28, 0);
        entry_changed(e);
    }
    follow(first, UINT64_MAX, path, 1, &over);
    dir_add(first, parent, e->name);
}

// Looks in a directory for a short name, and returns 0 if there is none.
static int has_short(uint32_t dir, const uint8_t *name)
{
    struct scan s;
    uint8_t *slot;

    for (scan_start(&s, dirs[dir].first); (slot = scan_slot(&s)); scan_next(&s))
        if (!(slot[11] & ATTR_LABEL) && !memcmp(slot, name, 11))
            return 1;
    return 0;
}

// A short name FSCKnnnn that the directory does not have yet.
static int new_name(uint32_t dir, const char *ext, uint8_t *to)
{
    static unsigned number;
    char text[16];

    for (; number < 10000; number++) {
        snprintf(text, sizeof text, "FSCK%04u%s", number, ext);
        if (!has_short(dir, (const uint8_t *)text)) {
            memcpy(to, text, 11);
            number++;
            return 1;
        }
    }
    return 0;
}

// Whether a name was met in this directory before. *seen has a sum of each; a sum that comes twice has
// the names themselves compared.
static int name_repeats(uint32_t dir, const struct entry *e, uint32_t **seen, uint32_t *count, uint32_t *room)
{
    uint32_t sum = 2166136261u;
    struct scan s;
    uint8_t *slot;
    int again = 0;

    for (unsigned i = 0; i < 11; i++)
        sum = (sum ^ e->raw[i]) * 16777619u;
    for (uint32_t i = 0; i < *count && !again; i++)
        again = (*seen)[i] == sum;
    if (again) {
        for (scan_start(&s, dirs[dir].first); (slot = scan_slot(&s)) && scan_place(&s) != e->at; scan_next(&s))
            if (!(slot[11] & ATTR_LABEL) && !memcmp(slot, e->raw, 11))
                return 1;
    }
    if (*count == *room) {
        uint32_t *more = realloc(*seen, (*room + 128) * sizeof **seen);

        // with no room left the names that follow are not compared with each other
        if (!more)
            return 0;
        *seen = more;
        *room += 128;
    }
    (*seen)[(*count)++] = sum;
    return 0;
}

static void check_tree(void)
{
    static struct entry e;
    uint32_t *seen = NULL, room = 0;
    int over;

    for (unsigned i = 0; i < NAMES; i++)
        hashes[i] = UNKNOWN;
    if (fat32)
        follow(root_cluster, UINT64_MAX, "/", 1, &over);
    dir_add(root_cluster, 0, "");
    for (uint32_t d = 0; d < dir_count; d++) {
        struct scan s;
        uint32_t count = 0;

        scan_start(&s, dirs[d].first);
        while (next_entry(&s, d, &e, 1)) {
            int bad = bad_name(e.raw), again = name_repeats(d, &e, &seen, &count, &room);

            if ((bad || again) && fix(1, bad ? "%s has a character in its name that cannot be there" : "%s is there twice",
                                      path_of(d, e.name))) {
                uint8_t name[11];

                if (new_name(d, "REN", name)) {
                    drop_long();
                    memcpy(e.raw, name, 11);
                    // the marks for a name shown in small letters
                    e.raw[12] = 0;
                    entry_changed(&e);
                    short_name(e.raw, e.name);
                    printf("%s: it is now %s\n", device, path_of(d, e.name));
                }
            }
            if (e.raw[11] & ATTR_DIR)
                check_dir(d, &e);
            else
                check_file(d, &e);
        }
    }
    free(seen);
}

// ---- step 3: whose each cluster is

static int in_window(uint32_t cluster)
{
    return cluster >= window_start && cluster - window_start < window_size;
}

static int is_used(uint32_t cluster)
{
    uint32_t n = cluster - window_start;

    return in_window(cluster) && (used[n / 8] >> (n % 8) & 1);
}

// Notes that a cluster is taken, and returns whether it was before.
static int take(uint32_t cluster)
{
    uint32_t n = cluster - window_start;

    if (!in_window(cluster))
        return 0;
    if (used[n / 8] >> (n % 8) & 1)
        return 1;
    used[n / 8] |= (uint8_t)(1u << (n % 8));
    return 0;
}

static uint32_t find_free(void)
{
    for (uint32_t n = 0; n < clusters; n++) {
        uint32_t c = 2 + (next_free - 2 + n) % clusters;

        if (!table_get(c) && !is_used(c)) {
            next_free = c + 1;
            return c;
        }
    }
    return 0;
}

static void copy_cluster(uint32_t from, uint32_t to)
{
    for (uint32_t at = 0; at < cluster_bytes; at += PAGE) {
        uint32_t n = cluster_bytes - at < PAGE ? cluster_bytes - at : PAGE;

        read_at((uint64_t)cluster_sector(from) * SECTOR + at, io, n);
        write_at((uint64_t)cluster_sector(to) * SECTOR + at, io, n);
    }
}

// Whether another file begins at the same cluster and has the same size: one file under two names, as
// it is while it is being renamed.
static int renamed(const struct entry *e)
{
    static struct entry other;
    int found = 0;

    for (uint32_t d = 0; d < dir_count && !found; d++) {
        struct scan s;

        scan_start(&s, dirs[d].first);
        while (!found && next_entry(&s, d, &other, 0))
            found = other.at != e->at && !(other.raw[11] & ATTR_DIR) && first_of(other.raw) == first_of(e->raw) &&
                    get32(other.raw + 28) == get32(e->raw + 28);
    }
    return found;
}

// Gives a file its copy of the clusters from one on, `count` of them, which `before` leads to, or its
// entry if that is 0. Nothing leads to the copy until it is complete.
static int part_from(struct entry *e, uint32_t before, uint32_t from, uint64_t count)
{
    uint32_t start = 0, last = 0;

    for (uint64_t i = 0; i < count; i++) {
        uint32_t to = find_free();

        if (!to) {
            while (start) {
                uint32_t next = table_get(start);

                table_set(start, 0);
                start = next == END ? 0 : next;
            }
            return 0;
        }
        copy_cluster(from, to);
        table_set(to, END);
        if (last)
            table_set(last, to);
        else
            start = to;
        last = to;
        from = table_get(from);
        // the chain may lead to somewhere it cannot, and have been left like that
        if (!leads_on(from))
            break;
    }
    sync_device();
    for (uint32_t c = start; c != END; c = table_get(c))
        take(c);
    if (before) {
        table_set(before, start);
    } else {
        set_first(e->raw, start);
        entry_changed(e);
    }
    return 1;
}

static void claim_file(uint32_t dir, struct entry *e)
{
    uint32_t c = first_of(e->raw), before = 0;
    uint64_t need = clusters_for(get32(e->raw + 28));

    if (!need || !leads_on(c))
        return;
    for (uint64_t n = 0; n < need; n++) {
        if (take(c)) {
            int whole = window_size == clusters, same = whole && !before && renamed(e);
            const char *path = path_of(dir, e->name);

            if (!whole) {
                left++;
                printf("%s: %s has clusters that another file has too; there is too little memory here to put that right\n",
                       device, path);
            } else if (fix(same, same ? "%s is the same file as another, as in a rename; to be copied"
                                      : "%s has clusters that another file has too; to be copied", path)) {
                if (part_from(e, before, c, need - n))
                    return;
                fixed--;
                left++;
                printf("%s: there is no room for the copy\n", device);
            }
            shared_left = 1;
            return;
        }
        before = c;
        c = table_get(c);
        if (c == END || !leads_on(c))
            return;
    }
}

static void claim_dir(uint32_t dir)
{
    uint32_t c = dirs[dir].first, before = 0;

    while (c && c != END) {
        if (take(c)) {
            // the entries in the part that is shared were met already
            damaged = shared_left = 1;
            if (before && fix(0, "%s goes on into clusters that another directory has", path_of(dir, NULL)))
                table_set(before, END);
            else if (!before)
                left++;
            return;
        }
        before = c;
        c = table_get(c);
        if (c != END && !leads_on(c))
            return;
    }
}

// A slot for a new entry in the root directory, which on FAT32 can be given one more cluster.
static uint64_t root_slot(void)
{
    struct scan s;
    uint32_t last;

    scan_start(&s, root_cluster);
    for (; !s.ended; scan_next(&s)) {
        scan_load(&s);
        if (!dbuf[s.slot * SLOT] || dbuf[s.slot * SLOT] == SLOT_FREE) {
            uint64_t at = scan_place(&s);

            // what follows the end of the entries has to say so too
            if (!dbuf[s.slot * SLOT]) {
                scan_next(&s);
                if (!s.ended) {
                    uint8_t slot[SLOT] = { 0 };

                    slot_write(scan_place(&s), slot);
                }
            }
            return at;
        }
    }
    if (!fat32 || !(last = find_free()))
        return 0;
    memset(io, 0, PAGE);
    for (uint32_t at = 0; at < cluster_bytes; at += PAGE)
        write_at((uint64_t)cluster_sector(last) * SECTOR + at, io, cluster_bytes - at < PAGE ? cluster_bytes - at : PAGE);
    table_set(last, END);
    take(last);
    free_total--;
    used_total++;
    table_set(s.cluster, last);
    return (uint64_t)cluster_sector(last) * SECTOR;
}

// Makes a file of each chain of clusters that no file has. inside is zeros, a bit for each cluster.
static void save_lost(uint8_t *inside)
{
    for (uint32_t c = 2; c < clusters + 2; c++) {
        uint32_t next = is_used(c) ? 0 : table_get(c);

        if (next && next < BAD && valid(next))
            inside[(next - 2) / 8] |= (uint8_t)(1u << ((next - 2) % 8));
    }
    // chains with a beginning first; what is then left goes in circles
    for (int circles = 0; circles < 2; circles++) {
        for (uint32_t c = 2; c < clusters + 2; c++) {
            uint32_t v = is_used(c) ? 0 : table_get(c), at = c;
            uint64_t slot, bytes = 0;
            uint8_t e[SLOT] = { 0 };
            time_t now = time(NULL);
            struct tm *t = gmtime(&now);
            char name[16] = "";

            if (!v || v == BAD || (!circles && (inside[(c - 2) / 8] >> ((c - 2) % 8) & 1)))
                continue;
            slot = root_slot();
            if (!slot || !new_name(0, "REC", e)) {
                printf("%s: there is no room in the root directory to save the rest, which is left as it is\n", device);
                left += salvage;
                return;
            }
            // the chain ends where it comes to something that is taken
            while (!take(at)) {
                uint32_t next = table_get(at);

                bytes += cluster_bytes;
                if (next == END)
                    break;
                if (!leads_on(next) || is_used(next) || bytes + cluster_bytes > 0xffffffffull) {
                    table_set(at, END);
                    break;
                }
                at = next;
            }
            e[11] = 0x20;
            if (t && t->tm_year >= 80) {
                put16(e + 22, (uint32_t)(t->tm_hour << 11 | t->tm_min << 5 | t->tm_sec / 2));
                put16(e + 24, (uint32_t)((t->tm_year - 80) << 9 | (t->tm_mon + 1) << 5 | t->tm_mday));
            }
            set_first(e, c);
            put32(e + 28, (uint32_t)bytes);
            slot_write(slot, e);
            short_name(e, name);
            printf("%s: saved %lu bytes as /%s\n", device, (unsigned long)bytes, name);
        }
    }
}

// How many clusters from one on are in a page of the table that has nothing in it, up to the window's end.
static uint32_t free_run(uint32_t c)
{
    uint32_t size = fat32 ? 4 : 2, page = c * size / PAGE, per_page = PAGE / size, end = (page + 1) * per_page;

    if (c % per_page || (filled[page / 8] >> (page % 8) & 1) || end > clusters + 2 || !in_window(end - 1))
        return 0;
    return per_page;
}

static void check_window(uint32_t *lost)
{
    static struct entry e;

    memset(used, 0, (window_size + 7) / 8);
    // directories come first, so that it is a file that is copied if one shares clusters with them
    for (uint32_t d = 0; d < dir_count; d++)
        claim_dir(d);
    for (uint32_t d = 0; d < dir_count; d++) {
        struct scan s;

        scan_start(&s, dirs[d].first);
        while (next_entry(&s, d, &e, 0))
            if (!(e.raw[11] & ATTR_DIR))
                claim_file(d, &e);
    }
    for (uint32_t c = window_start; c < clusters + 2 && in_window(c); c++) {
        uint32_t none = free_run(c), v;

        if (none) {
            free_total += none;
            c += none - 1;
            continue;
        }
        v = table_get(c);
        if (!v)
            free_total++;
        else if (v != BAD && !is_used(c))
            (*lost)++;
        else
            used_total++;
    }
}

static void free_lost(void)
{
    uint32_t per_sector = SECTOR / (fat32 ? 4 : 2);
    int changed = 0;

    for (uint32_t c = window_start; c < clusters + 2 && in_window(c); c++) {
        uint32_t none = free_run(c), v;
        uint8_t *p;

        if (none) {
            c += none - 1;
            continue;
        }
        p = table_entry(c);
        v = value_at(p);

        if (v && v != BAD && !is_used(c)) {
            if (fat32)
                put32(p, get32(p) & 0xf0000000);
            else
                put16(p, 0);
            free_total++;
            changed = 1;
        }
        // a sector at a time, once all of its entries are done
        if (changed && (c % per_sector == per_sector - 1 || c == clusters + 1 || !in_window(c + 1))) {
            table_write(c, p);
            changed = 0;
        }
    }
}

static void check_clusters(void)
{
    uint32_t size = clusters, lost = 0;
    int asked = 0, yes = 0, save = 0;
    uint8_t *inside = NULL;

    // every bit is best, and half as many as often as it takes to have room for them
    while (size > BITS_MOST || !(used = malloc((size + 7) / 8))) {
        if (size <= 1024)
            failed("not enough memory");
        size = (size / 2 + 7) / 8 * 8;
    }
    window_size = size;
    for (window_start = 2; window_start < clusters + 2; window_start += size) {
        uint32_t here = 0;

        check_window(&here);
        lost += here;
        if (!here)
            continue;
        if (!asked) {
            // what follows a file's end is among these until step 4
            int safe = !damaged && !shared_left;
            const char *more = size == clusters ? "" : " or more";

            asked = 1;
            save = salvage || (preen && safe && missing);
            if (save && size == clusters)
                inside = calloc(clusters / 8 + 1, 1);
            if (save && !inside) {
                // nothing is wrong with the files, so without -s this does not count as a problem that is left
                printf("%s: clusters in use by no file: %lu%s; there is too little memory here to save them, so they are left\n",
                       device, (unsigned long)here, more);
                left += salvage;
                continue;
            }
            yes = save ? fix(1, "clusters in use by no file: %lu; to be saved", (unsigned long)here)
                          : fix(safe, "clusters in use by no file: %lu%s%s", (unsigned long)here, more,
                                safe ? "" : ", which may be from what is damaged");
        }
        if (yes && save) {
            save_lost(inside);
            used_total += here;
        } else if (yes) {
            free_lost();
        }
    }
    if (!yes)
        used_total += lost;
    free(inside);
    free(used);
    used = NULL;
}

// ---- step 4 and 5

// Ends the chains that go on after the end of their file. Clusters that two files have make this
// unsafe, as the end of one may be in the middle of the other.
static void cut_chains(void)
{
    static struct entry e;

    if (!long_chains || shared_left)
        return;
    if (!fix(1, "%lu file%s more clusters than %s size needs", (unsigned long)long_chains,
             long_chains == 1 ? " has" : "s have", long_chains == 1 ? "its" : "their"))
        return;
    for (uint32_t d = 0; d < dir_count; d++) {
        struct scan s;

        scan_start(&s, dirs[d].first);
        while (next_entry(&s, d, &e, 0)) {
            uint32_t c = first_of(e.raw);
            uint64_t need = clusters_for(get32(e.raw + 28));

            if ((e.raw[11] & ATTR_DIR) || !need || !valid(c))
                continue;
            while (--need && leads_on(table_get(c)))
                c = table_get(c);
            // one that ends before the file does was reported, and left as it is
            if (!need && table_get(c) != END)
                table_set(c, END);
        }
    }
}

static void check_count(void)
{
    uint8_t info[SECTOR];
    uint32_t count, next;

    if (!info_sector)
        return;
    read_at((uint64_t)info_sector * SECTOR, info, SECTOR);
    if (get32(info) != 0x41615252 || get32(info + 484) != 0x61417272 || get32(info + 508) != 0xaa550000) {
        if (!fix(0, "the sector with the count of free clusters is damaged"))
            return;
        memset(info, 0, SECTOR);
        put32(info, 0x41615252);
        put32(info + 484, 0x61417272);
        put32(info + 508, 0xaa550000);
        put32(info + 488, UNKNOWN);
        put32(info + 492, UNKNOWN);
    }
    count = get32(info + 488);
    next = get32(info + 492);
    if (count != free_total && count != UNKNOWN &&
        !fix(1, "the count of free clusters is %lu, and %lu are free", (unsigned long)count, (unsigned long)free_total))
        return;
    put32(info + 488, free_total);
    if (next != UNKNOWN && !valid(next))
        put32(info + 492, 2);
    write_at((uint64_t)info_sector * SECTOR, info, SECTOR);
}

// ---- the file system as a whole

// Reads how the file system is laid out from a boot sector; returns what is wrong with it, or NULL.
static const char *read_layout(const uint8_t *b)
{
    uint32_t total = get16(b + 19) ? get16(b + 19) : get32(b + 32), root_entries = get16(b + 17), flags;
    off_t length = lseek(fd, 0, SEEK_END);

    per_cluster = b[13];
    medium = b[21];
    reserved = get16(b + 14);
    copies = b[16];
    table_sectors = get16(b + 22) ? get16(b + 22) : get32(b + 36);
    fat32 = !get16(b + 22);
    if (b[510] != 0x55 || b[511] != 0xaa || (b[0] != 0xeb && b[0] != 0xe9) || (b[21] != 0xf0 && b[21] < 0xf8) ||
        !per_cluster || (per_cluster & (per_cluster - 1)) || !reserved || !copies || copies > 4 || !table_sectors || !total)
        return "not a FAT file system";
    if (get16(b + 11) != SECTOR)
        return "its sectors are not of 512 bytes";
    cluster_bytes = per_cluster * SECTOR;
    root_sectors = (root_entries * SLOT + SECTOR - 1) / SECTOR;
    if (table_sectors > total / copies || reserved + copies * table_sectors + root_sectors >= total)
        return "not a FAT file system";
    data_start = reserved + copies * table_sectors + root_sectors;
    clusters = (total - data_start) / per_cluster;
    if (!fat32 && clusters < 4085)
        return "FAT12 is not known";
    if ((!fat32 && clusters >= 65525) || fat32 != !root_entries || clusters >= 0x0ffffff5 ||
        (uint64_t)table_sectors * SECTOR / (fat32 ? 4 : 2) < (uint64_t)clusters + 2)
        return "not a FAT file system";
    if (length > 0 && (uint64_t)total * SECTOR > (uint64_t)length)
        return "the file system is larger than the device";
    table_start = reserved;
    root_start = reserved + copies * table_sectors;
    root_cluster = fat32 ? get32(b + 44) : 0;
    if (fat32 && (get16(b + 42) || !valid(root_cluster)))
        return "its version or its root directory is not known";
    info_sector = fat32 && get16(b + 48) < reserved ? get16(b + 48) : 0;
    // one copy of the table can be the one in use, with the rest not kept up
    flags = get16(b + 40);
    if (fat32 && (flags & 0x80) && (flags & 15) < copies) {
        table_start += (flags & 15) * table_sectors;
        copies = 1;
    }
    return NULL;
}

// The bits of the table's second entry that say that all was put away in good order, and without errors.
static uint32_t clean_bits(void)
{
    return fat32 ? 0x0c000000 : 0xc000;
}

static int marked_clean(const uint8_t *boot)
{
    const uint8_t *p = table_entry(1);
    uint32_t v = fat32 ? get32(p) : get16(p);

    // Linux has its mark in the boot sector
    return (v & clean_bits()) == clean_bits() && !(boot[fat32 ? 65 : 37] & 1);
}

static void mark_clean(uint8_t *boot)
{
    uint8_t *p = table_entry(1), *state = &boot[fat32 ? 65 : 37];

    if (fat32)
        put32(p, get32(p) | clean_bits());
    else
        put16(p, get16(p) | clean_bits());
    table_write(1, p);
    if (*state & 1) {
        *state &= (uint8_t)~1;
        write_at(0, boot, SECTOR);
    }
}

static void usage(void)
{
    fprintf(stderr, "usage: %s [-p|-y|-n] [-f] [-s] device\n", program);
    exit(EXIT_USAGE);
}

int main(int argc, char **argv)
{
    uint8_t boot[SECTOR], copy[SECTOR];
    const char *why;
    int force = 0, clean, opt;

    while ((opt = getopt(argc, argv, "apynfs")) != -1) {
        switch (opt) {
        // what fsck's wrappers on other systems give for -p
        case 'a':
        case 'p':
            preen = 1;
            answer = YES;
            break;
        case 'y':
            preen = 0;
            answer = YES;
            break;
        case 'n':
            answer = NO;
            break;
        case 'f':
            force = 1;
            break;
        case 's':
            salvage = 1;
            break;
        default:
            usage();
        }
    }
    if (argc - optind != 1)
        usage();
    device = argv[optind];
    // with nobody to ask, nothing is changed
    if (answer == ASK && !isatty(0))
        answer = NO;

    writable = answer != NO;
    fd = open(device, writable ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s%s\n", program, device, strerror(errno),
                errno == EBUSY ? " (it is mounted, and can be looked at with -n)" : "");
        exit(EXIT_FAILED);
    }
    read_at(0, boot, SECTOR);
    why = read_layout(boot);
    if (why) {
        // FAT32 has a copy of the boot sector, nearly always here
        read_at(6 * SECTOR, copy, SECTOR);
        if (read_layout(copy) || !fat32 || !fix(0, "the boot sector is damaged, and its copy is not"))
            failed("%s", why);
        memcpy(boot, copy, SECTOR);
        write_at(0, boot, SECTOR);
        force = 1;
    }

    page_count = PAGES_MOST;
    pages = malloc(page_count * PAGE);
    if (!pages) {
        page_count = PAGES_LEAST;
        pages = get_memory(page_count * PAGE);
    }
    memset(page_of, 0xff, sizeof page_of);
    dbuf = get_memory(PAGE);
    io = get_memory(PAGE);
    next_free = 2;

    clean = marked_clean(boot);
    if (clean && !force) {
        printf("%s: clean\n", device);
        return 0;
    }
    if (!clean) {
        printf("%s: was not unmounted cleanly; checking it\n", device);
        fflush(stdout);
    }

    compare_copies();
    memset(page_of, 0xff, sizeof page_of);
    if (!first_entry_ok(table_entry(0)) && fix(1, "the first entry of the FAT is wrong"))
        table_set(0, 0x0fffff00u | medium);
    check_tree();
    check_clusters();
    cut_chains();
    check_count();
    sync_device();
    if (!left) {
        mark_clean(boot);
        sync_device();
    }
    close(fd);

    printf("%s: %lu files, %lu directories, %lu/%lu clusters", device, (unsigned long)files, (unsigned long)dir_count,
           (unsigned long)used_total, (unsigned long)clusters);
    if (fixed)
        printf(", %u problem%s put right", fixed, fixed == 1 ? "" : "s");
    if (left)
        printf(", %u problem%s left", left, left == 1 ? "" : "s");
    printf("\n");
    return left ? EXIT_LEFT : fixed || !clean ? EXIT_FIXED : 0;
}
