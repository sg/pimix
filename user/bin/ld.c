// ld: links object files and libraries into a Pimix program.
//
//   ld [-o FILE] [-e SYMBOL] [-L DIRECTORY]... [--memory BYTES] [--no-gc-sections] [--map]
//      FILE.o... FILE.a... -lNAME...
//
// The program has its code and constants in one segment, which runs wherever it lies, and
// everything that is written in another, which is reached through r9 and begins with the
// table of addresses (the GOT) that position-independent code looks things up in.

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// far enough from the text that the kernel can tell an address in one from one in the other
#define DATA_BASE 0x10000000u
#define TEXT_ALIGN 16

struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf_section {
    uint32_t name, type, flags, addr, offset, size, link, info, addralign, entsize;
};

struct elf_symbol {
    uint32_t name, value, size;
    uint8_t info, other;
    uint16_t shndx;
};

struct elf_rel {
    uint32_t offset, info;
};

struct elf_segment {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

enum {
    ET_REL = 1, ET_DYN = 3, EM_ARM = 40,
    SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_STRTAB = 3, SHT_RELA = 4, SHT_DYNAMIC = 6, SHT_NOBITS = 8,
    SHT_REL = 9, SHT_ARM_EXIDX = 0x70000001,
    SHF_WRITE = 1, SHF_ALLOC = 2, SHF_EXECINSTR = 4, SHF_TLS = 0x400,
    SHN_UNDEF = 0, SHN_ABS = 0xfff1, SHN_COMMON = 0xfff2,
    STB_LOCAL = 0, STB_GLOBAL = 1, STB_WEAK = 2, STT_FUNC = 2,
    PT_LOAD = 1, PT_DYNAMIC = 2, PT_GNU_STACK = 0x6474e551,
    DT_NULL = 0, DT_REL = 17, DT_RELSZ = 18, DT_RELENT = 19,
};

enum {
    R_ARM_NONE = 0, R_ARM_ABS32 = 2, R_ARM_REL32 = 3, R_ARM_THM_CALL = 10, R_ARM_RELATIVE = 23,
    R_ARM_GOTOFF32 = 24, R_ARM_BASE_PREL = 25, R_ARM_GOT_BREL = 26, R_ARM_THM_JUMP24 = 30,
    R_ARM_TARGET1 = 38, R_ARM_V4BX = 40, R_ARM_PREL31 = 42, R_ARM_THM_JUMP19 = 51,
    R_ARM_GOT_PREL = 96, R_ARM_THM_JUMP11 = 102, R_ARM_THM_JUMP8 = 103,
};

enum kind { K_SKIP, K_TEXT, K_RODATA, K_DATA, K_PREINIT, K_INIT, K_FINI, K_BSS, K_TLS };

struct object;

struct section {
    struct object *obj;
    const struct elf_section *sh;
    const char *name;
    const struct elf_rel *rel;
    uint32_t rel_count;
    uint32_t addr;
    uint8_t kind;
    uint8_t live;
    // a section of constants that must be in the data segment after all
    uint8_t in_ram;
};

enum state { S_UNDEF, S_DEFINED, S_ABSOLUTE, S_COMMON, S_LINKER };

struct symbol {
    struct symbol *next;
    struct symbol *queued;
    const char *name;
    struct section *sec;
    struct object *obj;
    uint32_t value, size, align;
    uint8_t state, weak, thumb, wanted, in_queue, used;
};

struct object {
    struct object *next;
    char *name;
    uint8_t *bytes;
    uint32_t size;
    unsigned shnum;
    const struct elf_symbol *syms;
    unsigned nsyms;
    const char *strtab;
    uint32_t strtab_size;
    struct section *sections;
    struct symbol **globals;
};

struct index_entry {
    const char *name;
    uint32_t offset;
};

struct archive {
    struct archive *next;
    const char *path;
    int fd;
    struct index_entry *index;
    unsigned count;
    char *long_names;
    uint32_t long_names_size;
    uint32_t *loaded;
    unsigned loaded_count;
};

// What a relocation refers to, in a form that is known before anything has an address.
struct target {
    struct section *sec;
    struct symbol *sym;
    uint32_t offset;
    uint8_t thumb;
};

struct got_slot {
    struct target target;
};

#define HASH_SIZE 1024

static struct symbol *symbols[HASH_SIZE];
static struct object *objects, **objects_end = &objects;
static struct archive *archives, **archives_end = &archives;
static struct symbol *queue, **queue_end = &queue;

static struct got_slot *got;
static unsigned got_count, got_room;
static uint32_t *moved;
static unsigned moved_count, moved_room;

static int collect = 1, map;
static uint32_t text_end, data_end, bss_end, text_align = TEXT_ALIGN;
static uint8_t *text_out, *data_out;

static _Noreturn void die(const char *format, ...)
{
    va_list args;

    fprintf(stderr, "ld: ");
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    exit(1);
}

static void *allocate(size_t size)
{
    void *p = calloc(1, size ? size : 1);

    if (!p)
        die("out of memory");
    return p;
}

static void *grow(void *p, size_t size)
{
    p = realloc(p, size);
    if (!p)
        die("out of memory");
    return p;
}

static uint32_t align_up(uint32_t value, uint32_t to)
{
    return to > 1 ? (value + to - 1) / to * to : value;
}

static int inside(uint32_t size, uint32_t offset, uint32_t length)
{
    return offset <= size && length <= size - offset;
}

static int starts(const char *s, const char *with)
{
    return strncmp(s, with, strlen(with)) == 0;
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static uint32_t get16(const uint8_t *p)
{
    return p[0] | p[1] << 8;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static struct symbol *symbol_get(const char *name)
{
    unsigned h = 5381;

    for (const char *c = name; *c; c++)
        h = h * 33 + (unsigned char)*c;
    for (struct symbol *s = symbols[h % HASH_SIZE]; s; s = s->next)
        if (strcmp(s->name, name) == 0)
            return s;

    struct symbol *s = allocate(sizeof *s);
    s->name = name;
    s->next = symbols[h % HASH_SIZE];
    symbols[h % HASH_SIZE] = s;
    return s;
}

// Asks for a symbol that something needs to be looked for in the libraries.
static void want(struct symbol *s)
{
    s->wanted = 1;
    if (s->state == S_UNDEF && !s->in_queue) {
        s->in_queue = 1;
        s->queued = NULL;
        *queue_end = s;
        queue_end = &s->queued;
    }
}

static int classify(const struct elf_section *sh, const char *name)
{
    if (!(sh->flags & SHF_ALLOC) || sh->type == SHT_ARM_EXIDX || starts(name, ".ARM.ex") || starts(name, ".note"))
        return K_SKIP;
    if (sh->flags & SHF_TLS)
        return K_TLS;
    if (sh->type == SHT_NOBITS)
        return K_BSS;
    if (starts(name, ".preinit_array"))
        return K_PREINIT;
    if (starts(name, ".init_array"))
        return K_INIT;
    if (starts(name, ".fini_array"))
        return K_FINI;
    if (sh->flags & SHF_EXECINSTR)
        return K_TEXT;
    return sh->flags & SHF_WRITE ? K_DATA : K_RODATA;
}

static void define(struct symbol *g, struct object *o, const struct elf_symbol *sym)
{
    int weak = sym->info >> 4 == STB_WEAK;

    if (g->state == S_DEFINED || g->state == S_ABSOLUTE) {
        if (!g->weak && !weak)
            die("%s is defined in both %s and %s", g->name, g->obj->name, o->name);
        if (weak)
            return;
    } else if (g->state == S_COMMON && weak) {
        return;
    }
    g->state = sym->shndx == SHN_ABS ? S_ABSOLUTE : S_DEFINED;
    g->sec = sym->shndx == SHN_ABS ? NULL : &o->sections[sym->shndx];
    g->obj = o;
    g->weak = weak;
    // the lowest bit of a function's value says that it is Thumb code, and is not part of
    // where it is
    g->thumb = (sym->info & 15) == STT_FUNC && (sym->value & 1);
    g->value = g->thumb ? sym->value & ~1u : sym->value;
}

static void object_add(char *name, uint8_t *bytes, uint32_t size)
{
    const struct elf_header *eh = (const struct elf_header *)bytes;
    struct object *o = allocate(sizeof *o);

    if (size < sizeof *eh || memcmp(eh->ident, "\177ELF\1\1", 6) != 0 || eh->type != ET_REL || eh->machine != EM_ARM)
        die("%s: not an object file for this processor", name);
    if (eh->shentsize != sizeof(struct elf_section) || eh->shoff % 4 || eh->shstrndx >= eh->shnum ||
        !inside(size, eh->shoff, eh->shnum * sizeof(struct elf_section)))
        die("%s: damaged (its table of sections)", name);

    const struct elf_section *sh = (const struct elf_section *)(bytes + eh->shoff);
    const struct elf_section *names = &sh[eh->shstrndx];

    o->name = name;
    o->bytes = bytes;
    o->size = size;
    o->shnum = eh->shnum;
    o->sections = allocate(eh->shnum * sizeof *o->sections);
    for (unsigned i = 0; i < eh->shnum; i++) {
        if (sh[i].type != SHT_NOBITS && !inside(size, sh[i].offset, sh[i].size))
            die("%s: damaged (section %u is not all in the file)", name, i);
    }
    if (names->size == 0 || bytes[names->offset + names->size - 1] != 0)
        die("%s: damaged (the names of its sections)", name);

    for (unsigned i = 0; i < eh->shnum; i++) {
        struct section *s = &o->sections[i];

        if (sh[i].name >= names->size)
            die("%s: damaged (the name of section %u)", name, i);
        s->obj = o;
        s->sh = &sh[i];
        s->name = (const char *)bytes + names->offset + sh[i].name;
        s->kind = classify(&sh[i], s->name);
        if (sh[i].addralign & (sh[i].addralign - 1))
            die("%s: damaged (the alignment of %s)", name, s->name);
    }

    for (unsigned i = 0; i < eh->shnum; i++) {
        if (sh[i].type == SHT_SYMTAB) {
            if (sh[i].link >= eh->shnum || sh[i].offset % 4 || o->syms)
                die("%s: damaged (its table of symbols)", name);
            o->syms = (const struct elf_symbol *)(bytes + sh[i].offset);
            o->nsyms = sh[i].size / sizeof(struct elf_symbol);
            o->strtab = (const char *)bytes + sh[sh[i].link].offset;
            o->strtab_size = sh[sh[i].link].size;
            if (o->strtab_size == 0 || o->strtab[o->strtab_size - 1] != 0)
                die("%s: damaged (the names of its symbols)", name);
        } else if (sh[i].type == SHT_REL || sh[i].type == SHT_RELA) {
            if (sh[i].info >= eh->shnum || sh[i].offset % 4)
                die("%s: damaged (the relocations in %s)", name, o->sections[i].name);
            struct section *of = &o->sections[sh[i].info];
            if (of->kind == K_SKIP)
                continue;
            if (sh[i].type == SHT_RELA || of->rel)
                die("%s: %s has relocations of a kind that is not handled", name, of->name);
            of->rel = (const struct elf_rel *)(bytes + sh[i].offset);
            of->rel_count = sh[i].size / sizeof(struct elf_rel);
        }
    }

    o->globals = allocate(o->nsyms * sizeof *o->globals);
    for (unsigned i = 1; i < o->nsyms; i++) {
        const struct elf_symbol *sym = &o->syms[i];
        unsigned binding = sym->info >> 4;

        if (sym->name >= o->strtab_size)
            die("%s: damaged (the name of symbol %u)", name, i);
        if (sym->shndx != SHN_UNDEF && sym->shndx < SHN_ABS && sym->shndx >= eh->shnum)
            die("%s: damaged (where symbol %u is)", name, i);
        if (binding == STB_LOCAL)
            continue;

        struct symbol *g = symbol_get(o->strtab + sym->name);
        o->globals[i] = g;
        if (sym->shndx == SHN_UNDEF) {
            if (binding == STB_GLOBAL)
                want(g);
        } else if (sym->shndx == SHN_COMMON) {
            if (g->state == S_UNDEF || (g->state == S_DEFINED && g->weak)) {
                g->state = S_COMMON;
                g->sec = NULL;
                g->obj = o;
                g->size = g->align = 0;
            }
            if (g->state == S_COMMON) {
                if (sym->size > g->size)
                    g->size = sym->size;
                if (sym->value > g->align)
                    g->align = sym->value;
            }
        } else {
            define(g, o, sym);
        }
    }

    *objects_end = o;
    objects_end = &o->next;
}

static void read_at(int fd, const char *path, uint32_t offset, void *to, uint32_t size)
{
    uint8_t *p = to;

    if (lseek(fd, offset, SEEK_SET) < 0)
        die("%s: %s", path, strerror(errno));
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            die("%s: %s", path, n ? strerror(errno) : "shorter than it says it is");
        p += n;
        size -= n;
    }
}

struct member {
    uint32_t data, size;
    char name[17];
};

// Reads the header of the member of an archive that begins at an offset.
static int member_at(struct archive *a, uint32_t at, uint32_t file_size, struct member *m)
{
    char header[60];

    if (!inside(file_size, at, sizeof header))
        return 0;
    read_at(a->fd, a->path, at, header, sizeof header);
    if (header[58] != '`' || header[59] != '\n')
        die("%s: not an archive that ar made", a->path);
    memcpy(m->name, header, 16);
    m->name[16] = 0;
    m->data = at + sizeof header;
    m->size = strtoul(header + 48, NULL, 10);
    if (!inside(file_size, m->data, m->size))
        die("%s: damaged (a member is not all in the file)", a->path);
    return 1;
}

static int by_name(const void *a, const void *b)
{
    const struct index_entry *x = a, *y = b;
    int order = strcmp(x->name, y->name);

    // of two members with one symbol the one that comes first in the archive is used
    return order ? order : (x->offset > y->offset) - (x->offset < y->offset);
}

static void archive_add(const char *path, int fd)
{
    struct archive *a = allocate(sizeof *a);
    uint32_t file_size = lseek(fd, 0, SEEK_END);
    struct member m;

    a->path = path;
    a->fd = fd;
    for (uint32_t at = 8; member_at(a, at, file_size, &m); at = align_up(m.data + m.size, 2)) {
        if (strcmp(m.name, "/               ") == 0 && !a->index) {
            uint8_t *raw = allocate(m.size + 1);

            read_at(fd, path, m.data, raw, m.size);
            a->count = m.size >= 4 ? raw[0] << 24 | raw[1] << 16 | raw[2] << 8 | raw[3] : 0;
            if (a->count > (m.size - 4) / 4)
                die("%s: damaged (its index)", path);
            a->index = allocate(a->count * sizeof *a->index);
            const char *name = (const char *)raw + 4 + 4 * a->count, *end = (const char *)raw + m.size;
            for (unsigned i = 0; i < a->count; i++) {
                const uint8_t *o = raw + 4 + 4 * i;

                if (name >= end)
                    die("%s: damaged (its index)", path);
                a->index[i].name = name;
                a->index[i].offset = o[0] << 24 | o[1] << 16 | o[2] << 8 | o[3];
                name += strlen(name) + 1;
            }
            qsort(a->index, a->count, sizeof *a->index, by_name);
        } else if (strcmp(m.name, "//              ") == 0) {
            a->long_names = allocate(m.size + 1);
            a->long_names_size = m.size;
            read_at(fd, path, m.data, a->long_names, m.size);
        } else {
            break;
        }
    }
    if (!a->index)
        die("%s: has no index of its symbols; make it with ar", path);
    *archives_end = a;
    archives_end = &a->next;
}

static void member_load(struct archive *a, uint32_t at)
{
    uint32_t file_size = lseek(a->fd, 0, SEEK_END);
    struct member m;
    char label[64];

    for (unsigned i = 0; i < a->loaded_count; i++)
        if (a->loaded[i] == at)
            return;
    a->loaded = grow(a->loaded, (a->loaded_count + 1) * sizeof *a->loaded);
    a->loaded[a->loaded_count++] = at;

    if (!member_at(a, at, file_size, &m))
        die("%s: damaged (its index)", a->path);
    if (m.name[0] == '/' && a->long_names && strtoul(m.name + 1, NULL, 10) < a->long_names_size) {
        const char *long_name = a->long_names + strtoul(m.name + 1, NULL, 10);
        snprintf(label, sizeof label, "%.*s", (int)strcspn(long_name, "/\n"), long_name);
    } else {
        snprintf(label, sizeof label, "%.*s", (int)strcspn(m.name, "/ "), m.name);
    }

    char *name = allocate(strlen(a->path) + strlen(label) + 3);
    sprintf(name, "%s(%s)", a->path, label);
    uint8_t *bytes = allocate(m.size);
    read_at(a->fd, a->path, m.data, bytes, m.size);
    object_add(name, bytes, m.size);
}

static void file_add(const char *path)
{
    int fd = open(path, O_RDONLY);
    char magic[8] = "";

    if (fd < 0)
        die("%s: %s", path, strerror(errno));
    off_t size = lseek(fd, 0, SEEK_END);
    if (size >= 8)
        read_at(fd, path, 0, magic, 8);
    if (memcmp(magic, "!<arch>\n", 8) == 0) {
        archive_add(path, fd);
        return;
    }
    uint8_t *bytes = allocate(size);
    read_at(fd, path, 0, bytes, size);
    close(fd);

    char *name = allocate(strlen(path) + 1);
    strcpy(name, path);
    object_add(name, bytes, size);
}

static const char *const provided[] = {
    "_GLOBAL_OFFSET_TABLE_", "__preinit_array_start", "__preinit_array_end", "__bothinit_array_start",
    "__bothinit_array_end", "__init_array_start", "__init_array_end", "__fini_array_start",
    "__fini_array_end", "_etext", "_edata", "__bss_start", "__bss_start__", "__bss_end__", "_end",
    "__end__", "end", NULL,
};

// Takes from the libraries the members that define what is still missing.
static void resolve_all(void)
{
    while (queue) {
        struct symbol *s = queue;

        queue = s->queued;
        if (!queue)
            queue_end = &queue;
        s->in_queue = 0;
        if (s->state != S_UNDEF)
            continue;
        for (unsigned i = 0; provided[i]; i++)
            if (strcmp(s->name, provided[i]) == 0)
                s->state = S_LINKER;

        // the first library that has the symbol gives it, whatever asked for it
        for (struct archive *a = archives; a && s->state == S_UNDEF; a = a->next) {
            unsigned low = 0, high = a->count;

            while (low < high) {
                unsigned middle = (low + high) / 2;
                if (strcmp(a->index[middle].name, s->name) < 0)
                    low = middle + 1;
                else
                    high = middle;
            }
            if (low < a->count && strcmp(a->index[low].name, s->name) == 0)
                member_load(a, a->index[low].offset);
        }
    }

    // picolibc refers to the bounds of the lists of functions to call only weakly
    for (unsigned i = 0; provided[i]; i++) {
        struct symbol *s = symbol_get(provided[i]);
        if (s->state == S_UNDEF)
            s->state = S_LINKER;
    }

    int missing = 0;
    for (unsigned h = 0; h < HASH_SIZE; h++) {
        for (struct symbol *s = symbols[h]; s; s = s->next) {
            if (s->state == S_UNDEF && s->wanted) {
                fprintf(stderr, "ld: %s is not defined anywhere\n", s->name);
                missing = 1;
            }
        }
    }
    if (missing)
        exit(1);
}

static struct target resolve(struct section *from, const struct elf_rel *r)
{
    struct object *o = from->obj;
    unsigned index = r->info >> 8;
    struct target t = { 0 };

    if (index >= o->nsyms)
        die("%s: damaged (a relocation in %s refers to symbol %u)", o->name, from->name, index);
    const struct elf_symbol *sym = &o->syms[index];

    if (sym->info >> 4 == STB_LOCAL) {
        t.thumb = (sym->info & 15) == STT_FUNC && (sym->value & 1);
        t.offset = t.thumb ? sym->value & ~1u : sym->value;
        if (sym->shndx != SHN_ABS && sym->shndx != SHN_UNDEF)
            t.sec = &o->sections[sym->shndx];
        return t;
    }

    struct symbol *g = o->globals[index];
    if (g->state == S_DEFINED) {
        t.sec = g->sec;
        t.offset = g->value;
        t.thumb = g->thumb;
    } else {
        t.sym = g;
    }
    return t;
}

static uint32_t address_of(const struct target *t)
{
    if (t->sec)
        return t->sec->addr + t->offset;
    return t->sym ? t->sym->value : t->offset;
}

// Whether the value is an address, which the kernel has to adjust to where the program is.
static int moves(const struct target *t)
{
    return t->sec || (t->sym && (t->sym->state == S_COMMON || t->sym->state == S_LINKER));
}

static int in_text(const struct section *s)
{
    return s->kind == K_TEXT || (s->kind == K_RODATA && !s->in_ram);
}

static int target_in_text(const struct target *t)
{
    return t->sec && in_text(t->sec);
}

static const char *describe(const struct target *t, struct section *from, const struct elf_rel *r)
{
    const struct elf_symbol *sym = &from->obj->syms[r->info >> 8];

    if (t->sym)
        return t->sym->name;
    return from->obj->strtab[sym->name] ? from->obj->strtab + sym->name : t->sec ? t->sec->name : "a constant";
}

static void mark(struct section *root)
{
    static struct section **stack;
    static unsigned depth, room;

    if (root->live || root->kind == K_SKIP)
        return;
    root->live = 1;
    for (struct section *s = root; s; s = depth ? stack[--depth] : NULL) {
        for (uint32_t i = 0; i < s->rel_count; i++) {
            struct target t = resolve(s, &s->rel[i]);

            if (!t.sec || t.sec->live || t.sec->kind == K_SKIP)
                continue;
            t.sec->live = 1;
            if (depth == room)
                stack = grow(stack, (room = room ? room * 2 : 64) * sizeof *stack);
            stack[depth++] = t.sec;
        }
    }
}

static unsigned got_index(const struct target *t)
{
    for (unsigned i = 0; i < got_count; i++) {
        const struct target *have = &got[i].target;
        if (have->sec == t->sec && have->sym == t->sym && have->offset == t->offset && have->thumb == t->thumb)
            return i;
    }
    if (got_count == got_room)
        got = grow(got, (got_room = got_room ? got_room * 2 : 64) * sizeof *got);
    got[got_count].target = *t;
    return got_count++;
}

// Finds what the relocations ask of the layout: slots in the GOT, and constants that have to
// be in the data segment because they hold addresses or are reached through r9.
static void scan(void)
{
    for (struct object *o = objects; o; o = o->next) {
        for (unsigned i = 0; i < o->shnum; i++) {
            struct section *s = &o->sections[i];

            if (!s->live)
                continue;
            if (s->kind == K_TLS)
                die("%s: %s is thread-local storage, which Pimix does not have", o->name, s->name);
            for (uint32_t n = 0; n < s->rel_count; n++) {
                struct target t = resolve(s, &s->rel[n]);
                unsigned type = s->rel[n].info & 255;

                if (t.sym)
                    t.sym->used = 1;
                if (type == R_ARM_GOT_BREL)
                    got_index(&t);
                else if (type == R_ARM_GOTOFF32 && t.sec && t.sec->kind == K_RODATA)
                    t.sec->in_ram = 1;
                else if ((type == R_ARM_ABS32 || type == R_ARM_TARGET1) && s->kind == K_RODATA && moves(&t))
                    s->in_ram = 1;
            }
        }
    }
}

struct ordered {
    struct section *sec;
    unsigned long priority;
    unsigned sequence;
};

static int by_priority(const void *a, const void *b)
{
    const struct ordered *x = a, *y = b;

    if (x->priority != y->priority)
        return x->priority < y->priority ? -1 : 1;
    return (x->sequence > y->sequence) - (x->sequence < y->sequence);
}

static uint32_t place(uint32_t at, struct section *s)
{
    s->addr = align_up(at, s->sh->addralign);
    if (map)
        printf("%08x %6u %s %s\n", (unsigned)s->addr, (unsigned)s->sh->size, s->name, s->obj->name);
    return s->addr + s->sh->size;
}

// Places the live sections that a test accepts, in the order the objects were given.
static uint32_t place_all(uint32_t at, int (*accept)(const struct section *))
{
    for (struct object *o = objects; o; o = o->next)
        for (unsigned i = 0; i < o->shnum; i++)
            if (o->sections[i].live && accept(&o->sections[i]))
                at = place(at, &o->sections[i]);
    return at;
}

// Places the sections of one list of functions to call, lowest priority number first.
static uint32_t place_array(uint32_t at, int kind, const char *prefix)
{
    struct ordered *list = NULL;
    unsigned count = 0;

    for (struct object *o = objects; o; o = o->next) {
        for (unsigned i = 0; i < o->shnum; i++) {
            struct section *s = &o->sections[i];
            const char *rest = s->name + strlen(prefix);

            if (!s->live || s->kind != kind)
                continue;
            list = grow(list, (count + 1) * sizeof *list);
            list[count].sec = s;
            list[count].sequence = count;
            list[count].priority = *rest == '.' ? strtoul(rest + 1, NULL, 10) : 65536 + (*rest != 0);
            count++;
        }
    }
    if (count)
        qsort(list, count, sizeof *list, by_priority);
    for (unsigned i = 0; i < count; i++)
        at = place(at, list[i].sec);
    free(list);
    return at;
}

static int is_start(const struct section *s) { return s->kind == K_TEXT && strcmp(s->name, ".text.start") == 0; }
static int is_code(const struct section *s) { return s->kind == K_TEXT && strcmp(s->name, ".text.start") != 0; }
static int is_constants(const struct section *s) { return s->kind == K_RODATA && !s->in_ram; }
static int is_kept_constants(const struct section *s) { return s->kind == K_RODATA && s->in_ram; }
static int is_data(const struct section *s) { return s->kind == K_DATA; }
static int is_bss(const struct section *s) { return s->kind == K_BSS; }

static void provide(const char *name, uint32_t value)
{
    struct symbol *s = symbol_get(name);

    if (s->state == S_LINKER)
        s->value = value;
}

static void layout(void)
{
    uint32_t at = place_all(0, is_start);

    at = place_all(at, is_code);
    at = place_all(at, is_constants);
    text_end = align_up(at, 4);
    provide("_etext", text_end);

    provide("_GLOBAL_OFFSET_TABLE_", DATA_BASE);
    at = DATA_BASE + 4 * got_count;
    at = place_all(at, is_kept_constants);
    at = align_up(place_all(at, is_data), 4);
    provide("__preinit_array_start", at);
    provide("__bothinit_array_start", at);
    at = place_array(at, K_PREINIT, ".preinit_array");
    provide("__preinit_array_end", at);
    provide("__init_array_start", at);
    at = place_array(at, K_INIT, ".init_array");
    provide("__init_array_end", at);
    provide("__bothinit_array_end", at);
    provide("__fini_array_start", at);
    at = place_array(at, K_FINI, ".fini_array");
    provide("__fini_array_end", at);
    data_end = align_up(at, 4);
    provide("_edata", data_end);

    provide("__bss_start", data_end);
    provide("__bss_start__", data_end);
    at = place_all(data_end, is_bss);
    for (unsigned h = 0; h < HASH_SIZE; h++) {
        for (struct symbol *s = symbols[h]; s; s = s->next) {
            if (s->state != S_COMMON || !s->used)
                continue;
            s->value = align_up(at, s->align);
            at = s->value + s->size;
        }
    }
    bss_end = align_up(at, 4);
    provide("__bss_end__", bss_end);
    provide("_end", bss_end);
    provide("__end__", bss_end);
    provide("end", bss_end);

    for (struct object *o = objects; o; o = o->next)
        for (unsigned i = 0; i < o->shnum; i++)
            if (o->sections[i].live && in_text(&o->sections[i]) && o->sections[i].sh->addralign > text_align)
                text_align = o->sections[i].sh->addralign;
}

static void moved_add(uint32_t address)
{
    if (moved_count == moved_room)
        moved = grow(moved, (moved_room = moved_room ? moved_room * 2 : 256) * sizeof *moved);
    moved[moved_count++] = address;
}

static int32_t sign_extend(uint32_t value, unsigned bits)
{
    uint32_t sign = 1u << (bits - 1);

    return (int32_t)((value ^ sign) - sign);
}

// A branch with a 24-bit offset (BL and B.W), whose two halves each hold part of it.
static void branch24(uint8_t *p, uint32_t place, uint32_t to, int to_nowhere, const char *what, const char *where)
{
    uint32_t upper = get16(p), lower = get16(p + 2);
    uint32_t s = upper >> 10 & 1, j1 = lower >> 13 & 1, j2 = lower >> 11 & 1;
    uint32_t raw = s << 24 | (~(j1 ^ s) & 1) << 23 | (~(j2 ^ s) & 1) << 22 | (upper & 0x3ff) << 12 | (lower & 0x7ff) << 1;
    // a call to a weak symbol that nothing defines goes on to the next instruction
    int32_t x = to_nowhere ? 0 : (int32_t)(to + (uint32_t)sign_extend(raw, 25) - place);

    if (x < -(1 << 24) || x >= (1 << 24))
        die("%s: the call to %s is too far to reach", where, what);
    s = (uint32_t)x >> 24 & 1;
    j1 = ~((uint32_t)x >> 23 ^ s) & 1;
    j2 = ~((uint32_t)x >> 22 ^ s) & 1;
    put16(p, (upper & 0xf800) | s << 10 | ((uint32_t)x >> 12 & 0x3ff));
    put16(p + 2, (lower & 0xd000) | j1 << 13 | j2 << 11 | ((uint32_t)x >> 1 & 0x7ff));
}

static void branch19(uint8_t *p, uint32_t place, uint32_t to, const char *what, const char *where)
{
    uint32_t upper = get16(p), lower = get16(p + 2);
    uint32_t raw = (upper >> 10 & 1) << 20 | (lower >> 11 & 1) << 19 | (lower >> 13 & 1) << 18 |
                   (upper & 0x3f) << 12 | (lower & 0x7ff) << 1;
    int32_t x = (int32_t)(to + (uint32_t)sign_extend(raw, 21) - place);

    if (x < -(1 << 20) || x >= (1 << 20))
        die("%s: the branch to %s is too far to reach", where, what);
    put16(p, (upper & 0xfbc0) | ((uint32_t)x >> 20 & 1) << 10 | ((uint32_t)x >> 12 & 0x3f));
    put16(p + 2, (lower & 0xd000) | ((uint32_t)x >> 18 & 1) << 13 | ((uint32_t)x >> 19 & 1) << 11 | ((uint32_t)x >> 1 & 0x7ff));
}

static void branch_short(uint8_t *p, unsigned bits, uint32_t place, uint32_t to, const char *what, const char *where)
{
    uint32_t insn = get16(p), mask = (1u << bits) - 1;
    int32_t x = (int32_t)(to + (uint32_t)sign_extend((insn & mask) << 1, bits + 1) - place);

    if (x < -(1 << bits) || x >= (1 << bits))
        die("%s: the branch to %s is too far to reach", where, what);
    put16(p, (insn & ~mask) | ((uint32_t)x >> 1 & mask));
}

static void relocate(struct section *s, uint8_t *bytes)
{
    const char *where = s->obj->name;
    int from_text = in_text(s);

    for (uint32_t n = 0; n < s->rel_count; n++) {
        const struct elf_rel *r = &s->rel[n];
        unsigned type = r->info & 255;
        struct target t = resolve(s, r);
        const char *what = describe(&t, s, r);
        uint32_t to = address_of(&t), place = s->addr + r->offset;
        uint8_t *p = bytes + r->offset;
        int nowhere = t.sym && t.sym->state == S_UNDEF;

        if (type == R_ARM_NONE || type == R_ARM_V4BX)
            continue;
        if (!inside(s->sh->size, r->offset, type == R_ARM_THM_JUMP11 || type == R_ARM_THM_JUMP8 ? 2 : 4))
            die("%s: damaged (a relocation in %s is outside it)", where, s->name);

        switch (type) {
        case R_ARM_ABS32:
        case R_ARM_TARGET1:
            if (from_text && moves(&t))
                die("%s: %s holds the address of %s in the text, which cannot be adjusted when the program "
                    "is loaded; was it compiled for Pimix?", where, s->name, what);
            put32(p, (to + get32(p)) | t.thumb);
            if (moves(&t))
                moved_add(place);
            break;
        case R_ARM_REL32:
            if (nowhere || !moves(&t) || target_in_text(&t) != from_text)
                die("%s: %s reaches %s by its distance, which is not fixed", where, s->name, what);
            put32(p, ((to + get32(p)) | t.thumb) - place);
            break;
        case R_ARM_PREL31:
            put32(p, (get32(p) & 0x80000000u) | ((to + (uint32_t)sign_extend(get32(p), 31) - place) & 0x7fffffffu));
            break;
        case R_ARM_GOT_BREL:
            put32(p, 4 * got_index(&t) + get32(p));
            break;
        case R_ARM_GOTOFF32:
            if (nowhere || !moves(&t) || target_in_text(&t))
                die("%s: %s reaches %s through r9, and it is not in the data", where, s->name, what);
            put32(p, ((to + get32(p)) | t.thumb) - DATA_BASE);
            break;
        case R_ARM_THM_CALL:
        case R_ARM_THM_JUMP24:
        case R_ARM_THM_JUMP19:
        case R_ARM_THM_JUMP11:
        case R_ARM_THM_JUMP8:
            if (!nowhere && (!target_in_text(&t) || !from_text))
                die("%s: %s branches to %s, which is not code", where, s->name, what);
            if (type == R_ARM_THM_CALL || type == R_ARM_THM_JUMP24)
                branch24(p, place, to, nowhere, what, where);
            else if (nowhere)
                die("%s: %s branches to %s, which is not defined", where, s->name, what);
            else if (type == R_ARM_THM_JUMP19)
                branch19(p, place, to, what, where);
            else
                branch_short(p, type == R_ARM_THM_JUMP11 ? 11 : 8, place, to, what, where);
            break;
        case R_ARM_GOT_PREL:
        case R_ARM_BASE_PREL:
            die("%s: %s finds the GOT by its distance from the code, which is not fixed on Pimix; "
                "it has to be compiled to find it through r9", where, s->name);
        default:
            die("%s: %s has a relocation of type %u, which is not handled", where, s->name, type);
        }
    }
}

static void apply(void)
{
    text_out = allocate(text_end);
    data_out = allocate(data_end - DATA_BASE);

    for (struct object *o = objects; o; o = o->next) {
        for (unsigned i = 0; i < o->shnum; i++) {
            struct section *s = &o->sections[i];

            if (!s->live || s->kind == K_BSS || s->kind == K_SKIP)
                continue;
            uint8_t *to = in_text(s) ? text_out + s->addr : data_out + (s->addr - DATA_BASE);
            memcpy(to, o->bytes + s->sh->offset, s->sh->size);
            relocate(s, to);
        }
    }
    for (unsigned i = 0; i < got_count; i++) {
        const struct target *t = &got[i].target;

        put32(data_out + 4 * i, address_of(t) | t->thumb);
        if (moves(t))
            moved_add(DATA_BASE + 4 * i);
    }
}

static void put(int fd, const char *path, const void *from, size_t size)
{
    const uint8_t *p = from;

    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            die("%s: %s", path, strerror(errno));
        p += n;
        size -= n;
    }
}

static void output(const char *path, const struct symbol *entry, uint32_t memory)
{
    static const uint8_t zeros[TEXT_ALIGN];
    struct elf_header eh = {
        .ident = { 127, 'E', 'L', 'F', 1, 1, 1 }, .type = ET_DYN, .machine = EM_ARM, .version = 1,
        // version 5 of the ABI, with numbers in the core registers
        .flags = 0x05000200, .phoff = sizeof eh, .ehsize = sizeof eh,
        .phentsize = sizeof(struct elf_segment), .phnum = 4, .shentsize = sizeof(struct elf_section),
    };
    struct elf_segment ph[4] = { 0 };
    uint32_t rel_at = text_end, dynamic_at = rel_at + 8 * moved_count, text_size = dynamic_at + 32;
    uint32_t text_offset = align_up(sizeof eh + sizeof ph, text_align);
    uint32_t data_offset = align_up(text_offset + text_size, TEXT_ALIGN);
    uint32_t dynamic[8] = { DT_REL, rel_at, DT_RELSZ, 8 * moved_count, DT_RELENT, 8, DT_NULL, 0 };
    // the kernel reads only the segments; the sections are for the tools that inspect a program
    static const char names[] = "\0.text\0.rel.dyn\0.dynamic\0.data\0.bss\0.shstrtab\0.symtab\0.strtab";
    // the one symbol says that the text is Thumb code, which a disassembler has to be told
    static const struct elf_symbol symtab[2] = { { 0 }, { 1, 0, 0, 0, 0, 1 } };
    static const char strtab[4] = "\0$t";
    uint32_t names_offset = data_offset + (data_end - DATA_BASE);
    uint32_t symtab_offset = align_up(names_offset + sizeof names, 4);
    struct elf_section sh[9] = {
        { 0 },
        { 1, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 0, text_offset, text_end, 0, 0, text_align, 0 },
        { 7, SHT_REL, SHF_ALLOC, rel_at, text_offset + rel_at, 8 * moved_count, 0, 0, 4, 8 },
        { 16, SHT_DYNAMIC, SHF_ALLOC, dynamic_at, text_offset + dynamic_at, 32, 0, 0, 4, 8 },
        { 25, SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, DATA_BASE, data_offset, data_end - DATA_BASE, 0, 0, TEXT_ALIGN, 0 },
        { 31, SHT_NOBITS, SHF_ALLOC | SHF_WRITE, data_end, names_offset, bss_end - data_end, 0, 0, TEXT_ALIGN, 0 },
        { 36, SHT_STRTAB, 0, 0, names_offset, sizeof names, 0, 0, 1, 0 },
        { 46, SHT_SYMTAB, 0, 0, symtab_offset, sizeof symtab, 8, 2, 4, sizeof symtab[0] },
        { 54, SHT_STRTAB, 0, 0, symtab_offset + sizeof symtab, sizeof strtab, 0, 0, 1, 0 },
    };

    eh.shoff = symtab_offset + sizeof symtab + sizeof strtab;
    eh.shnum = 9;
    eh.shstrndx = 6;
    eh.entry = entry->sec->addr + entry->value + entry->thumb;
    ph[0] = (struct elf_segment){ PT_LOAD, text_offset, 0, 0, text_size, text_size, 5, text_align };
    ph[1] = (struct elf_segment){ PT_LOAD, data_offset, DATA_BASE, DATA_BASE, data_end - DATA_BASE,
                                  bss_end - DATA_BASE, 6, TEXT_ALIGN };
    ph[2] = (struct elf_segment){ PT_DYNAMIC, text_offset + dynamic_at, dynamic_at, dynamic_at, 32, 32, 4, 4 };
    ph[3] = (struct elf_segment){ PT_GNU_STACK, 0, 0, 0, 0, memory, 6, 0 };

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
        die("%s: %s", path, strerror(errno));
    put(fd, path, &eh, sizeof eh);
    put(fd, path, ph, sizeof ph);
    for (uint32_t at = sizeof eh + sizeof ph; at < text_offset; at += sizeof zeros)
        put(fd, path, zeros, text_offset - at < sizeof zeros ? text_offset - at : sizeof zeros);
    put(fd, path, text_out, text_end);
    for (unsigned i = 0; i < moved_count; i++) {
        uint32_t rel[2] = { moved[i], R_ARM_RELATIVE };
        put(fd, path, rel, sizeof rel);
    }
    put(fd, path, dynamic, sizeof dynamic);
    put(fd, path, zeros, data_offset - (text_offset + text_size));
    put(fd, path, data_out, data_end - DATA_BASE);
    put(fd, path, names, sizeof names);
    put(fd, path, zeros, symtab_offset - (names_offset + sizeof names));
    put(fd, path, symtab, sizeof symtab);
    put(fd, path, strtab, sizeof strtab);
    put(fd, path, sh, sizeof sh);
    if (close(fd) != 0)
        die("%s: %s", path, strerror(errno));
}

static uint32_t memory_size(const char *text)
{
    char *end;
    unsigned long n = strtoul(text, &end, 0);

    if (*end == 'K' || *end == 'k')
        n *= 1024, end++;
    else if (*end == 'M' || *end == 'm')
        n *= 1024 * 1024, end++;
    if (end == text || *end || n > 0x1000000)
        die("%s is not an amount of memory a program can have", text);
    return n;
}

static void library_add(const char *name, const char *const *dirs, unsigned dir_count)
{
    for (unsigned i = 0; i < dir_count; i++) {
        char *path = allocate(strlen(dirs[i]) + strlen(name) + 8);

        sprintf(path, "%s/lib%s.a", dirs[i], name);
        if (access(path, R_OK) == 0) {
            file_add(path);
            return;
        }
        free(path);
    }
    die("there is no library %s (lib%s.a) in the directories given with -L", name, name);
}

int main(int argc, char **argv)
{
    const char *out = "a.out", *entry_name = "_start";
    const char **dirs = allocate((argc + 1) * sizeof *dirs);
    unsigned dir_count = 0;
    uint32_t memory = 0;

    // the directories are needed before the first -l, wherever they come on the line
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-L") == 0 && i + 1 < argc)
            dirs[dir_count++] = argv[i + 1];
        else if (starts(argv[i], "-L") && argv[i][2])
            dirs[dir_count++] = argv[i] + 2;
    }
#ifdef __pimix__
    dirs[dir_count++] = "/usr/lib";
#endif

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        int more = i + 1 < argc;

        if (strcmp(arg, "-o") == 0 && more)
            out = argv[++i];
        else if (strcmp(arg, "-e") == 0 && more)
            entry_name = argv[++i];
        else if (strcmp(arg, "-L") == 0 && more)
            i++;
        else if (starts(arg, "-L"))
            ;
        else if (strcmp(arg, "--memory") == 0 && more)
            memory = memory_size(argv[++i]);
        else if (starts(arg, "--memory="))
            memory = memory_size(arg + 9);
        else if (strcmp(arg, "--no-gc-sections") == 0)
            collect = 0;
        else if (strcmp(arg, "--gc-sections") == 0)
            collect = 1;
        else if (strcmp(arg, "--map") == 0)
            map = 1;
        else if (strcmp(arg, "-l") == 0 && more)
            library_add(argv[++i], dirs, dir_count);
        else if (starts(arg, "-l") && arg[2])
            library_add(arg + 2, dirs, dir_count);
        else if (arg[0] == '-')
            die("%s is not an option; usage: ld [-o FILE] [-e SYMBOL] [-L DIRECTORY] [--memory BYTES] "
                "[--no-gc-sections] [--map] FILE... -lNAME...", arg);
        else
            file_add(arg);
    }
    if (!objects)
        die("no object files were given");

    struct symbol *entry = symbol_get(entry_name);
    want(entry);
    resolve_all();
    if (entry->state != S_DEFINED || !entry->sec || entry->sec->kind != K_TEXT)
        die("%s, where the program starts, is not a function", entry_name);

    mark(entry->sec);
    for (struct object *o = objects; o; o = o->next) {
        for (unsigned i = 0; i < o->shnum; i++) {
            struct section *s = &o->sections[i];
            if (!collect || s->kind == K_PREINIT || s->kind == K_INIT || s->kind == K_FINI ||
                strcmp(s->name, ".text.start") == 0)
                mark(s);
        }
    }

    scan();
    layout();
    apply();
    output(out, entry, memory);
    return 0;
}
