// fdisk: shows and changes the partition table in the first sector of a card.
//
//   fdisk -l [DEVICE]     lists the partitions; the device is /dev/sd0 if none is given
//   fdisk DEVICE          takes commands, of which m gives a list
//
// Only the four partitions of an MBR table are known: not the further ones inside an
// extended partition, and not GPT. Nothing is written before the command w.

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __pimix__
#include <pimix/abi.h>
#include <sys/ioctl.h>
#endif

#define SECTOR  512
#define ENTRIES 446
#define PARTS   4
// partitions start at a multiple of 1 MB unless another sector is asked for, which is what
// cards are made for and what other systems do
#define ALIGN   2048u

struct part {
    uint8_t boot, type;
    uint32_t start, count;
};

static const struct {
    uint8_t type;
    const char *text;
} types[] = {
    { 0x01, "FAT12" },           { 0x04, "FAT16 <32M" },      { 0x05, "Extended" },   { 0x06, "FAT16" },
    { 0x07, "HPFS/NTFS/exFAT" }, { 0x0b, "W95 FAT32" },       { 0x0c, "W95 FAT32 (LBA)" },
    { 0x0e, "W95 FAT16 (LBA)" }, { 0x0f, "W95 Ext'd (LBA)" }, { 0x82, "Linux swap" }, { 0x83, "Linux" },
    { 0xee, "GPT" },
};

static const char *device;
static int fd;
static uint8_t sector[SECTOR];
static struct part parts[PARTS];
static uint32_t total;
static char line[128];

static void fail(const char *what)
{
    fprintf(stderr, "fdisk: %s: %s\n", device, what);
    exit(1);
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static const char *type_text(uint8_t type)
{
    for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++) {
        if (types[i].type == type)
            return types[i].text;
    }
    return "unknown";
}

static uint32_t last_of(const struct part *p)
{
    return p->start + p->count - 1;
}

// A size as fdisk gives it: 1G or 58.5G in the list, 58.5 GiB for the whole device.
static const char *size_text(uint64_t sectors, int brief)
{
    static char text[24];
    static const char units[] = "BKMGT";
    uint64_t tenths = sectors * SECTOR * 10;
    int unit = 0;
    char *tail;

    while (tenths >= 10240 && units[unit + 1]) {
        tenths = (tenths + 512) / 1024;
        unit++;
    }
    if (tenths % 10)
        snprintf(text, sizeof text, "%u.%u", (unsigned)(tenths / 10), (unsigned)(tenths % 10));
    else
        snprintf(text, sizeof text, "%u", (unsigned)(tenths / 10));
    tail = text + strlen(text);
    if (brief)
        snprintf(tail, 8, "%c", units[unit]);
    else if (unit)
        snprintf(tail, 8, " %ciB", units[unit]);
    else
        snprintf(tail, 8, " bytes");
    return text;
}

static uint32_t new_identifier(void)
{
    return (uint32_t)time(NULL) ^ (uint32_t)getpid() << 16 ^ total;
}

static void empty_table(void)
{
    memset(sector, 0, SECTOR);
    memset(parts, 0, sizeof parts);
    put32(sector + 440, new_identifier());
    sector[510] = 0x55;
    sector[511] = 0xaa;
}

// Reads the first sector; 1 if it has a partition table, 0 if it has none, and -1 if what
// it has is the start of a FAT file system, which ends with the same two bytes as a table.
static int load(void)
{
    int found;

    if (pread(fd, sector, SECTOR, 0) != SECTOR)
        fail(errno ? strerror(errno) : "too small to have a partition table");
    found = sector[510] == 0x55 && sector[511] == 0xaa;
    if (found && (sector[0] == 0xeb || sector[0] == 0xe9) && sector[11] == 0 && sector[12] == 2 && sector[16] >= 1 &&
        sector[16] <= 2 && sector[21] >= 0xf0)
        found = -1;
    for (int i = 0; i < PARTS && found > 0; i++) {
        const uint8_t *e = sector + ENTRIES + 16 * i;

        if (e[0] & 0x7f)
            found = 0;
        parts[i].boot = e[0];
        parts[i].type = e[4];
        parts[i].start = get32(e + 8);
        parts[i].count = get32(e + 12);
        if (!parts[i].type || !parts[i].count)
            memset(&parts[i], 0, sizeof parts[i]);
    }
    if (found <= 0)
        memset(parts, 0, sizeof parts);
    return found;
}

// The place of a sector as cylinder, head and sector, which nothing has used for decades
// but which the table has room for; a place too far in for that is given as the last one.
static void put_chs(uint8_t *p, uint32_t lba)
{
    uint32_t cylinder = lba / (255 * 63), head = lba / 63 % 255, sec = lba % 63 + 1;

    if (cylinder > 1023) {
        cylinder = 1023;
        head = 254;
        sec = 63;
    }
    p[0] = (uint8_t)head;
    p[1] = (uint8_t)(sec | cylinder >> 8 << 6);
    p[2] = (uint8_t)cylinder;
}

static void store(void)
{
    for (int i = 0; i < PARTS; i++) {
        uint8_t *e = sector + ENTRIES + 16 * i;

        memset(e, 0, 16);
        if (!parts[i].type)
            continue;
        e[0] = parts[i].boot;
        put_chs(e + 1, parts[i].start);
        e[4] = parts[i].type;
        put_chs(e + 5, last_of(&parts[i]));
        put32(e + 8, parts[i].start);
        put32(e + 12, parts[i].count);
    }
}

static void print(int found)
{
    size_t n = strlen(device);
    int width = (int)n + 2, any = 0;

    printf("Disk %s: %s, %llu bytes, %lu sectors\n", device, size_text(total, 0), (unsigned long long)total * SECTOR,
           (unsigned long)total);
    if (found <= 0) {
        printf(found ? "A FAT file system, and no partition table.\n" : "No partition table.\n");
        return;
    }
    printf("Disk identifier: 0x%08lx\n", (unsigned long)get32(sector + 440));
    for (int i = 0; i < PARTS; i++) {
        const struct part *p = &parts[i];
        int used;

        if (!p->type)
            continue;
        if (!any++)
            printf("\n%-*s Boot      Start        End    Sectors   Size Id Type\n", width, "Device");
        // as the kernel has them: sd0p1 is the first partition of sd0
        used = printf("%s%s%d", device, n && isdigit((unsigned char)device[n - 1]) ? "p" : "", i + 1);
        printf("%*s %-4s %10lu %10lu %10lu %6s %2x %s\n", used < width ? width - used : 0, "", p->boot ? "*" : "",
               (unsigned long)p->start, (unsigned long)last_of(p), (unsigned long)p->count, size_text(p->count, 1), p->type,
               type_text(p->type));
    }
    for (int i = 0; i < PARTS; i++) {
        if (parts[i].type && (parts[i].start >= total || parts[i].count > total - parts[i].start))
            printf("Partition %d reaches past the end of the device.\n", i + 1);
    }
    if (!any)
        printf("No partitions.\n");
}

// Asks for a line, which is left without the spaces around it; 0 when there is no more
// to read.
static int ask(const char *prompt)
{
    size_t n;
    char *from = line;

    fputs(prompt, stdout);
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin))
        return 0;
    n = strlen(line);
    if (n && line[n - 1] != '\n') {
        int c;

        // the rest of a line too long to be an answer is not the next answer
        while ((c = getchar()) != EOF && c != '\n') {
        }
    }
    while (n && isspace((unsigned char)line[n - 1]))
        line[--n] = 0;
    while (isspace((unsigned char)*from))
        from++;
    memmove(line, from, strlen(from) + 1);
    return 1;
}

// A partition's number, asked for unless only one will do. Those in use are asked for when
// `used`, and otherwise those that are free; 0 if there is none, or the answer is not one.
static int ask_part(int used)
{
    char prompt[64];
    int first = 0, count = 0, n;

    for (int i = PARTS; i-- > 0;) {
        if (!parts[i].type == !used) {
            first = i + 1;
            count++;
        }
    }
    if (!count) {
        printf(used ? "There are no partitions.\n" : "All four partitions are in use; delete one first.\n");
        return 0;
    }
    if (count == 1 && used) {
        printf("Partition %d.\n", first);
        return first;
    }
    snprintf(prompt, sizeof prompt, "Partition number (1-4, default %d): ", first);
    if (!ask(prompt))
        return 0;
    n = line[0] ? atoi(line) : first;
    if (n < 1 || n > PARTS || line[strspn(line, "0123456789")]) {
        printf("That is not a partition's number.\n");
        return 0;
    }
    if (!parts[n - 1].type != !used) {
        printf(used ? "Partition %d is not in use.\n" : "Partition %d is in use; delete it first.\n", n);
        return 0;
    }
    return n;
}

// The partition that a sector is inside, or NULL.
static const struct part *holder(uint32_t at)
{
    for (int i = 0; i < PARTS; i++) {
        if (parts[i].type && at >= parts[i].start && at <= last_of(&parts[i]))
            return &parts[i];
    }
    return NULL;
}

// The first sector that is a multiple of `align` and in no partition, or 0 if there is none.
static uint32_t first_free(uint32_t align)
{
    uint64_t at = align;
    const struct part *p;

    while (at < total && (p = holder((uint32_t)at)) != NULL)
        at = ((uint64_t)last_of(p) / align + 1) * align;
    return at < total ? (uint32_t)at : 0;
}

// The last sector a partition that starts at `first` can have: the one before the next
// partition, or the device's last.
static uint32_t room_after(uint32_t first)
{
    uint32_t limit = total - 1;

    for (int i = 0; i < PARTS; i++) {
        if (parts[i].type && parts[i].start > first && parts[i].start - 1 < limit)
            limit = parts[i].start - 1;
    }
    return limit;
}

static void new_part(void)
{
    char prompt[100];
    char *end;
    unsigned long long value;
    uint32_t first, limit, last;
    int n = ask_part(0);

    if (!n)
        return;
    first = first_free(ALIGN);
    if (!first)
        first = first_free(1);
    if (!first) {
        printf("There is no room left.\n");
        return;
    }
    snprintf(prompt, sizeof prompt, "First sector (1-%lu, default %lu): ", (unsigned long)total - 1, (unsigned long)first);
    if (!ask(prompt))
        return;
    if (line[0]) {
        value = strtoull(line, &end, 10);
        if (!isdigit((unsigned char)line[0]) || *end || !value || value >= total) {
            printf("That is not a sector the device has after its first.\n");
            return;
        }
        first = (uint32_t)value;
        if (holder(first)) {
            printf("That sector is inside a partition.\n");
            return;
        }
    }
    limit = room_after(first);
    snprintf(prompt, sizeof prompt, "Last sector, +SECTORS or +SIZE{K,M,G} (%lu-%lu, default %lu): ", (unsigned long)first,
             (unsigned long)limit, (unsigned long)limit);
    if (!ask(prompt))
        return;
    last = limit;
    if (line[0]) {
        int plus = line[0] == '+';
        unsigned shift;

        value = strtoull(line + plus, &end, 10);
        shift = toupper((unsigned char)*end) == 'K' ? 1 : toupper((unsigned char)*end) == 'M' ? 11 : 21;
        if (!isdigit((unsigned char)line[plus]) || value > 0xffffffffull || (*end && (!plus || end[1] || !strchr("KMGkmg", *end)))) {
            printf("That is neither a sector nor a size.\n");
            return;
        }
        if (*end)
            value <<= shift;
        if (plus)
            value = value ? first + value - 1 : 0;
        if (value < first || value > limit) {
            printf("That does not fit: the last sector can be %lu to %lu.\n", (unsigned long)first, (unsigned long)limit);
            return;
        }
        last = (uint32_t)value;
    }
    parts[n - 1] = (struct part){ .type = 0x83, .start = first, .count = last - first + 1 };
    printf("Partition %d is now sectors %lu to %lu, %s, of type 83 (Linux).\n", n, (unsigned long)first, (unsigned long)last,
           size_text(last - first + 1, 1));
}

static void set_type(void)
{
    char *end;
    unsigned long type;
    int n = ask_part(1);

    if (!n)
        return;
    for (;;) {
        if (!ask("Hex code (L lists the codes): "))
            return;
        if (toupper((unsigned char)line[0]) != 'L' || line[1])
            break;
        for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++)
            printf("%2x  %s\n", types[i].type, types[i].text);
    }
    type = strtoul(line, &end, 16);
    if (!isxdigit((unsigned char)line[0]) || *end || !type || type > 0xff) {
        printf("That is not a code: one is 1 to ff.\n");
        return;
    }
    parts[n - 1].type = (uint8_t)type;
    printf("Partition %d is now of type %lx (%s).\n", n, type, type_text((uint8_t)type));
}

// Writes the table, and has the kernel read it; the status fdisk is to end with.
static int write_table(void)
{
    store();
    if (pwrite(fd, sector, SECTOR, 0) != SECTOR || fsync(fd) < 0)
        fail(strerror(errno));
    printf("The partition table has been written.\n");
#ifdef __pimix__
    if (ioctl(fd, PIMIX_BLKRRPART, 0) < 0) {
        if (errno == EBUSY)
            printf("A partition of %s is mounted, so the system still goes by the old table.\n"
                   "Unmount it and then write the table again with fdisk, or restart.\n",
                   device);
        else
            printf("The system could not read it and still goes by the old table: %s.\n", strerror(errno));
        return 1;
    }
#endif
    return 0;
}

static void help(void)
{
    printf("  p   show the partition table\n"
           "  n   add a partition\n"
           "  d   delete a partition\n"
           "  t   change a partition's type\n"
           "  o   start a new, empty table\n"
           "  w   write the table to the device and leave\n"
           "  q   leave without writing anything\n"
           "  m   show this list\n");
}

int main(int argc, char *argv[])
{
    int list = argc > 1 && strcmp(argv[1], "-l") == 0, found, n;
    off_t bytes;

    if (argc < 2 || argc > 2 + list || (!list && argv[1][0] == '-')) {
        fprintf(stderr, "usage: fdisk -l [DEVICE]\n       fdisk DEVICE\n");
        return 2;
    }
    device = list ? (argc > 2 ? argv[2] : "/dev/sd0") : argv[1];
    fd = open(device, list ? O_RDONLY : O_RDWR);
    if (fd < 0)
        fail(strerror(errno));
    bytes = lseek(fd, 0, SEEK_END);
    if (bytes < 0)
        fail(strerror(errno));
    // the table has no way to give a sector past 2 TB
    total = bytes / SECTOR > 0xffffffffll ? 0xffffffffu : (uint32_t)(bytes / SECTOR);
    found = load();
    if (list) {
        print(found);
        return 0;
    }
    if (found <= 0) {
        printf(found ? "%s has a FAT file system and no partition table. A new, empty table has been started,\n"
                       "and writing it puts an end to the file system.\n"
                     : "%s has no partition table, so a new, empty one has been started.\n",
               device);
        empty_table();
    }
    while (ask("Command (m for help): ")) {
        switch (line[0]) {
        case 0:
            break;
        case 'p':
            print(1);
            break;
        case 'n':
            new_part();
            break;
        case 'd':
            n = ask_part(1);
            if (n) {
                memset(&parts[n - 1], 0, sizeof parts[0]);
                printf("Partition %d has been deleted.\n", n);
            }
            break;
        case 't':
            set_type();
            break;
        case 'o':
            empty_table();
            printf("A new, empty table has been started.\n");
            break;
        case 'w':
            return write_table();
        case 'q':
            return 0;
        case 'm':
            help();
            break;
        default:
            printf("%s is not a command; m lists them.\n", line);
        }
    }
    // the answers ran out before w
    printf("\nNothing has been written.\n");
    return 1;
}
