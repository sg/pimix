// ar: makes and reads libraries, the archives of object files that ld searches.
//
//   ar r[cs] ARCHIVE FILE...   adds the files, putting each in place of a member of its name
//   ar q[cs] ARCHIVE FILE...   the same
//   ar d ARCHIVE NAME...       removes members
//   ar t ARCHIVE [NAME...]     lists the members
//   ar x ARCHIVE [NAME...]     copies members out into files of their names
//   ar s ARCHIVE               only writes the index again
//
// Every archive written has an index of the symbols its members define, which is what ld
// reads; c and s are accepted and change nothing. v lists what is done.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct member {
    char *name;
    uint8_t *bytes;
    uint32_t size;
};

static struct member *members;
static unsigned count;
static int verbose;
static const char *archive;

static _Noreturn void die(const char *what, const char *why)
{
    fprintf(stderr, "ar: %s: %s\n", what, why);
    exit(1);
}

static void *allocate(size_t size)
{
    void *p = malloc(size ? size : 1);

    if (!p)
        die(archive, "out of memory");
    return p;
}

static uint8_t *slurp(const char *path, uint32_t *size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        die(path, strerror(errno));
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0 || end > 0x7fffffff || lseek(fd, 0, SEEK_SET) < 0)
        die(path, "cannot be read whole");

    uint8_t *bytes = allocate(end);
    for (off_t at = 0; at < end;) {
        ssize_t n = read(fd, bytes + at, end - at);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            die(path, n ? strerror(errno) : "shorter than it was");
        at += n;
    }
    close(fd);
    *size = end;
    return bytes;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash ? slash + 1 : path;
}

static void load(void)
{
    uint32_t size, at = 8;
    uint8_t *bytes;
    const char *long_names = NULL;
    uint32_t long_size = 0;

    if (access(archive, F_OK) != 0)
        return;
    bytes = slurp(archive, &size);
    if (size < 8 || memcmp(bytes, "!<arch>\n", 8) != 0)
        die(archive, "not an archive");
    while (at + 60 <= size) {
        const char *header = (const char *)bytes + at;
        char name[17];
        uint32_t length = strtoul(header + 48, NULL, 10);

        if (header[58] != '`' || header[59] != '\n' || length > size - at - 60)
            die(archive, "damaged");
        memcpy(name, header, 16);
        name[16] = 0;
        at += 60;
        if (strcmp(name, "/               ") == 0 || strncmp(name, "/SYM64/", 7) == 0) {
            // the index is made afresh whenever the archive is written
        } else if (strcmp(name, "//              ") == 0) {
            long_names = (const char *)bytes + at;
            long_size = length;
        } else {
            struct member *m;
            const char *from = name;
            size_t n;

            if (name[0] == '/' && long_names) {
                uint32_t offset = strtoul(name + 1, NULL, 10);
                if (offset >= long_size)
                    die(archive, "damaged (the name of a member)");
                from = long_names + offset;
                n = 0;
                while (offset + n < long_size && from[n] != '/' && from[n] != '\n')
                    n++;
            } else {
                n = strcspn(name, "/ ");
            }
            members = realloc(members, (count + 1) * sizeof *members);
            if (!members)
                die(archive, "out of memory");
            m = &members[count++];
            m->name = allocate(n + 1);
            memcpy(m->name, from, n);
            m->name[n] = 0;
            m->size = length;
            m->bytes = allocate(length);
            memcpy(m->bytes, bytes + at, length);
        }
        at += length + (length & 1);
    }
}

static int find(const char *name)
{
    for (unsigned i = 0; i < count; i++)
        if (strcmp(members[i].name, name) == 0)
            return i;
    return -1;
}

struct elf_section {
    uint32_t name, type, flags, addr, offset, size, link, info, addralign, entsize;
};

struct elf_symbol {
    uint32_t name, value, size;
    uint8_t info, other;
    uint16_t shndx;
};

// Calls back with each symbol an object file defines for others to use; anything that is
// not an ELF object file has none.
static void symbols_of(const struct member *m, void (*found)(const char *, void *), void *context)
{
    const uint8_t *b = m->bytes;

    if (m->size < 52 || memcmp(b, "\177ELF\1\1", 6) != 0 || (b[16] | b[17] << 8) != 1)
        return;
    uint32_t shoff = b[32] | b[33] << 8 | b[34] << 16 | (uint32_t)b[35] << 24;
    unsigned shnum = b[48] | b[49] << 8;
    if (shoff > m->size || shnum > (m->size - shoff) / sizeof(struct elf_section) || shoff % 4)
        return;

    const struct elf_section *sh = (const struct elf_section *)(b + shoff);
    for (unsigned i = 0; i < shnum; i++) {
        if (sh[i].type != 2 || sh[i].link >= shnum)
            continue;
        const struct elf_section *strings = &sh[sh[i].link];
        if (sh[i].offset > m->size || sh[i].size > m->size - sh[i].offset || sh[i].offset % 4 ||
            strings->offset > m->size || strings->size > m->size - strings->offset || strings->size == 0)
            return;
        const struct elf_symbol *sym = (const struct elf_symbol *)(b + sh[i].offset);
        const char *names = (const char *)b + strings->offset;
        for (unsigned n = 1; n < sh[i].size / sizeof *sym; n++) {
            unsigned binding = sym[n].info >> 4;
            if ((binding == 1 || binding == 2) && sym[n].shndx != 0 && sym[n].name < strings->size &&
                memchr(names + sym[n].name, 0, strings->size - sym[n].name))
                found(names + sym[n].name, context);
        }
    }
}

struct index {
    uint32_t count, bytes;
    uint32_t *member;
    const char **names;
    unsigned current;
};

static void counted(const char *name, void *context)
{
    struct index *x = context;

    x->count++;
    x->bytes += strlen(name) + 1;
}

static void listed(const char *name, void *context)
{
    struct index *x = context;

    x->member[x->count] = x->current;
    x->names[x->count++] = name;
}

// The date and owner are left out so that the same files make the same archive, as GNU ar's D
// option does; its index has no mode, and its table of long names none of the four.
static void header(FILE *f, const char *name, uint32_t size)
{
    if (strcmp(name, "//") == 0)
        fprintf(f, "%-48s%-10u`\n", name, (unsigned)size);
    else
        fprintf(f, "%-16s%-12s%-6s%-6s%-8s%-10u`\n", name, "0", "0", "0", strcmp(name, "/") ? "644" : "0",
                (unsigned)size);
}

static void put_be32(FILE *f, uint32_t v)
{
    putc(v >> 24, f);
    putc(v >> 16, f);
    putc(v >> 8, f);
    putc(v, f);
}

static void save(void)
{
    struct index x = { 0 };
    uint32_t long_size = 0, at;
    uint32_t *offsets = allocate((count + 1) * sizeof *offsets);
    char *temporary = allocate(strlen(archive) + 8);

    for (unsigned i = 0; i < count; i++) {
        symbols_of(&members[i], counted, &x);
        if (strlen(members[i].name) > 15)
            long_size += strlen(members[i].name) + 2;
    }
    uint32_t long_names_end = long_size;
    long_size = (long_size + 1) & ~1u;
    x.member = allocate((x.count + 1) * sizeof *x.member);
    x.names = allocate((x.count + 1) * sizeof *x.names);
    // GNU ar counts the byte that makes the index's length even as part of it
    uint32_t index_size = (4 + 4 * x.count + x.bytes + 1) & ~1u;

    at = 8 + 60 + index_size;
    if (long_size)
        at += 60 + long_size;
    for (unsigned i = 0; i < count; i++) {
        offsets[i] = at;
        at += 60 + members[i].size + (members[i].size & 1);
    }
    x.count = 0;
    for (unsigned i = 0; i < count; i++) {
        x.current = i;
        symbols_of(&members[i], listed, &x);
    }

    sprintf(temporary, "%s.new", archive);
    FILE *f = fopen(temporary, "wb");
    if (!f)
        die(temporary, strerror(errno));
    fputs("!<arch>\n", f);
    header(f, "/", index_size);
    put_be32(f, x.count);
    for (unsigned i = 0; i < x.count; i++)
        put_be32(f, offsets[x.member[i]]);
    for (unsigned i = 0; i < x.count; i++)
        fwrite(x.names[i], 1, strlen(x.names[i]) + 1, f);
    if ((4 + 4 * x.count + x.bytes) & 1)
        putc(0, f);

    if (long_size) {
        header(f, "//", long_size);
        for (unsigned i = 0; i < count; i++)
            if (strlen(members[i].name) > 15)
                fprintf(f, "%s/\n", members[i].name);
        if (long_names_end & 1)
            putc('\n', f);
    }

    uint32_t long_at = 0;
    for (unsigned i = 0; i < count; i++) {
        char name[20];

        if (strlen(members[i].name) > 15) {
            snprintf(name, sizeof name, "/%u", (unsigned)long_at);
            long_at += strlen(members[i].name) + 2;
        } else {
            snprintf(name, sizeof name, "%s/", members[i].name);
        }
        header(f, name, members[i].size);
        fwrite(members[i].bytes, 1, members[i].size, f);
        if (members[i].size & 1)
            putc('\n', f);
    }
    if (ferror(f) | fclose(f)) {
        unlink(temporary);
        die(temporary, strerror(errno));
    }
    if (rename(temporary, archive) != 0)
        die(archive, strerror(errno));
}

static int named(const char *name, int argc, char **argv)
{
    if (argc == 0)
        return 1;
    for (int i = 0; i < argc; i++)
        if (strcmp(base_name(argv[i]), name) == 0)
            return 1;
    return 0;
}

static void extract(const struct member *m)
{
    int fd = open(m->name, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd < 0 || write(fd, m->bytes, m->size) != (ssize_t)m->size || close(fd) != 0)
        die(m->name, strerror(errno));
    if (verbose)
        printf("x - %s\n", m->name);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: ar r|q|d|t|x|s[cv] ARCHIVE [FILE...]\n");
        return 2;
    }

    const char *key = argv[1][0] == '-' ? argv[1] + 1 : argv[1];
    char operation = 0;
    for (const char *c = key; *c; c++) {
        if (strchr("rqdtxs", *c) && (!operation || operation == 's'))
            operation = *c;
        else if (*c == 'v')
            verbose = 1;
        else if (*c != 'c' && *c != 's' && *c != 'u' && *c != 'D')
            die(argv[1], "not something ar can do");
    }
    if (!operation)
        die(argv[1], "says nothing to do");

    archive = argv[2];
    argc -= 3;
    argv += 3;
    load();

    switch (operation) {
    case 'r':
    case 'q':
        for (int i = 0; i < argc; i++) {
            struct member m;

            m.name = (char *)base_name(argv[i]);
            m.bytes = slurp(argv[i], &m.size);
            // q adds to the end without looking, so an archive may then hold a name twice
            int at = operation == 'r' ? find(m.name) : -1;
            if (at >= 0) {
                members[at] = m;
            } else {
                members = realloc(members, (count + 1) * sizeof *members);
                if (!members)
                    die(archive, "out of memory");
                members[count++] = m;
            }
            if (verbose)
                printf("%c - %s\n", at >= 0 ? 'r' : 'a', m.name);
        }
        save();
        break;
    case 'd':
        for (int i = 0; i < argc; i++) {
            int at = find(base_name(argv[i]));
            if (at < 0)
                die(argv[i], "is not in the archive");
            memmove(&members[at], &members[at + 1], (count - at - 1) * sizeof *members);
            count--;
            if (verbose)
                printf("d - %s\n", base_name(argv[i]));
        }
        save();
        break;
    case 's':
        save();
        break;
    case 't':
    case 'x':
        if (access(archive, F_OK) != 0)
            die(archive, strerror(ENOENT));
        for (unsigned i = 0; i < count; i++) {
            if (!named(members[i].name, argc, argv))
                continue;
            if (operation == 't')
                printf("%s\n", members[i].name);
            else
                extract(&members[i]);
        }
        break;
    }
    return 0;
}
