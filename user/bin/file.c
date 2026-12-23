// file: says what kinds of files its arguments are, going by what is in them.
//
//   file [-bhLs] FILE...
//
// What it knows is written out here rather than read from a file of rules, as that is larger than
// everything else on the system together. All it takes in is the first 4 KB of each file, and the
// few places further on that a header points to.

#define _GNU_SOURCE // for memmem()

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef major
#include <sys/sysmacros.h>
#endif
#include <unistd.h>

#define TAR_CHECKSUM 148
#define EXT2_SUPER 1024
#define EXT2_JOURNAL 0x4
#define EXT2_LATER 0x2c0            // extents, 64-bit and flexible groups, which only ext4 has
#define UF2_ABSOLUTE 0xe48bff57u    // the family of a block that only works round a fault of the RP2350

static uint8_t head[4096 + 1];      // what the file begins with, and a zero after it
static size_t got;
static off_t size;
static int fd;
static int big_endian;

// Some bytes of the file, or NULL if it does not go that far. Those that are not in head are only
// there until the next call.
static const uint8_t *bytes(off_t at, size_t n)
{
    static uint8_t part[64];

    if (at < 0 || n > sizeof part)
        return NULL;
    if ((uint64_t)at + n <= got)
        return head + at;
    return pread(fd, part, n, at) == (ssize_t)n ? part : NULL;
}

static uint32_t number(off_t at, unsigned n)
{
    const uint8_t *p = bytes(at, n);
    uint32_t value = 0;

    for (unsigned i = 0; p && i < n; i++)
        value |= (uint32_t)p[i] << 8 * (big_endian ? n - 1 - i : i);
    return value;
}

static uint32_t number_be(off_t at, unsigned n)
{
    int was = big_endian;
    uint32_t value;

    big_endian = 1;
    value = number(at, n);
    big_endian = was;
    return value;
}

static int has(off_t at, const char *text, size_t n)
{
    const uint8_t *p = bytes(at, n);

    return p && !memcmp(p, text, n);
}

#define HAS(at, text) has(at, text, sizeof(text) - 1)

// Prints text that came from a file, which is not to be able to give the terminal orders.
static void put_clean(const char *text, size_t most)
{
    for (; most && *text; text++, most--)
        putchar(iscntrl((unsigned char)*text) ? '?' : *text);
}

static int is_elf(void)
{
    static const struct { uint16_t number; const char *text; } machines[] = {
        { 3, "x86" }, { 8, "MIPS" }, { 20, "PowerPC" }, { 21, "64-bit PowerPC" }, { 40, "ARM" },
        { 62, "x86-64" }, { 94, "Xtensa" }, { 183, "ARM64" }, { 243, "RISC-V" },
    };
    static const char *const types[] = { "file", "object file", "program", "library", "memory dump" };
    const char *machine = "an unknown processor";

    if (!HAS(0, "\177ELF"))
        return 0;
    big_endian = head[5] == 2;

    int wide = head[4] == 2, texts = 0, datas = 0, dynamic = 0, interpreter = 0, symbols = 0;
    unsigned type = number(16, 2), arch = number(18, 2);
    off_t ph = number(wide ? 32 : 28, 4), sh = number(wide ? 40 : 32, 4);
    unsigned ph_size = number(wide ? 54 : 42, 2), ph_count = number(wide ? 56 : 44, 2);
    unsigned sh_size = number(wide ? 58 : 46, 2), sh_count = number(wide ? 60 : 48, 2);
    uint32_t allowance = 0, least = 0;

    for (size_t i = 0; i < sizeof machines / sizeof *machines; i++)
        if (machines[i].number == arch)
            machine = machines[i].text;
    for (unsigned i = 0; i < ph_count && i < 32; i++) {
        off_t at = ph + (off_t)i * ph_size;
        uint32_t kind = number(at, 4);

        if (kind == 1 && number(at + (wide ? 4 : 24), 4) & 2)
            datas++;
        else if (kind == 1)
            texts++;
        else if (kind == 2)
            dynamic = 1;
        else if (kind == 3)
            interpreter = 1;
        else if (kind == 0x6474e551 && !wide) {
            // where pimix-cc and chmem put how much memory a program is given
            allowance = number(at + 20, 4);
            least = number(at + 12, 4);
        }
    }
    for (unsigned i = 0; i < sh_count && i < 256 && !symbols; i++)
        symbols = number(sh + (off_t)i * sh_size + 4, 4) == 2;

    // what the kernel asks of a program that it is to run
    if (!wide && !big_endian && arch == 40 && type == 3 && texts == 1 && datas == 1 && dynamic && !interpreter) {
        printf("Pimix program (ARM ELF)");
        if (allowance)
            printf(", %u KB for heap and stack", (unsigned)(allowance + 1023) / 1024);
        if (least && least < allowance)
            printf(" or as little as %u KB", (unsigned)(least + 1023) / 1024);
    } else {
        printf("ELF %d-bit %s for %s", wide ? 64 : 32, types[type == 3 && interpreter ? 2 : type < 5 ? type : 0], machine);
    }
    if (type == 2 || type == 3)
        printf(symbols ? ", with symbols" : ", stripped");
    return 1;
}

static int is_uf2(void)
{
    static const struct { uint32_t number; const char *text; } families[] = {
        { 0xe48bff56, "RP2040" }, { 0xe48bff58, "RP2350, data only" }, { 0xe48bff59, "RP2350, ARM" },
        { 0xe48bff5a, "RP2350, RISC-V" }, { 0xe48bff5b, "RP2350, ARM non-secure" }, { 0xada52840, "nRF52840" },
        { 0xc47e5767, "ESP32-S3" }, { 0xbfdd4eee, "ESP32-S2" },
    };
    off_t at = 0;
    uint32_t family;

    if (!HAS(0, "UF2\n\x57\x51\x5d\x9e"))
        return 0;
    if (number(28, 4) == UF2_ABSOLUTE && HAS(512, "UF2\n"))
        at = 512;
    family = number(at + 28, 4);
    printf("UF2 firmware");
    if (number(at + 8, 4) & 0x2000) {
        for (size_t i = 0; i < sizeof families / sizeof *families; i++)
            if (families[i].number == family)
                printf(" for %s", families[i].text);
    }
    printf(", %u KB", (unsigned)(((uint64_t)number(at + 24, 4) * number(at + 16, 4) + 1023) / 1024));
    return 1;
}

static int is_jpeg(void)
{
    off_t at = 2;

    if (!HAS(0, "\xff\xd8\xff"))
        return 0;
    printf("JPEG image");
    // the size is in the first of the start-of-frame segments, after any number of others
    for (int i = 0; i < 64 && number(at, 1) == 0xff; i++) {
        unsigned kind = number(at + 1, 1);

        if (kind >= 0xc0 && kind <= 0xcf && kind != 0xc4 && kind != 0xc8 && kind != 0xcc) {
            printf(", %u x %u", (unsigned)number_be(at + 7, 2), (unsigned)number_be(at + 5, 2));
            break;
        }
        at += 2 + number_be(at + 2, 2);
    }
    return 1;
}

static int is_image(void)
{
    if (HAS(0, "\x89PNG\r\n\x1a\n")) {
        unsigned kind = number(25, 1);

        printf("PNG image, %u x %u, %u-bit %s", (unsigned)number_be(16, 4), (unsigned)number_be(20, 4), (unsigned)number(24, 1),
               kind == 0 ? "grey" : kind == 3 ? "palette" : kind == 4 ? "grey with alpha" : kind == 6 ? "RGBA" : "RGB");
        return 1;
    }
    if (HAS(0, "GIF87a") || HAS(0, "GIF89a")) {
        printf("GIF image, %u x %u", (unsigned)number(6, 2), (unsigned)number(8, 2));
        return 1;
    }
    if (HAS(0, "BM") && number(14, 4) >= 40 && number(14, 4) <= 124 && number(26, 2) == 1) {
        int32_t height = (int32_t)number(22, 4);

        // rows that go from the top down are said by a height below zero
        printf("BMP image, %u x %u, %u-bit", (unsigned)number(18, 4), height < 0 ? 0u - (unsigned)height : (unsigned)height,
               (unsigned)number(28, 2));
        return 1;
    }
    return is_jpeg();
}

static int is_riff(void)
{
    off_t at = 12;

    if (!HAS(0, "RIFF"))
        return 0;
    if (HAS(8, "WEBP")) {
        printf("WebP image");
    } else if (HAS(8, "AVI ")) {
        printf("AVI video");
    } else if (HAS(8, "WAVE")) {
        uint32_t rate = 0;

        printf("WAV sound");
        for (int i = 0; i < 32 && bytes(at, 8); i++) {
            uint32_t length = number(at + 4, 4);

            if (HAS(at, "fmt ")) {
                unsigned coding = number(at + 8, 2), channels = number(at + 10, 2);

                rate = number(at + 16, 4);
                if (coding != 1 && coding != 0xfffe)
                    printf(", compressed or not whole numbers (coding %u)", coding);
                printf(", %u-bit %s, %u Hz", (unsigned)number(at + 22, 2),
                       channels == 1 ? "mono" : channels == 2 ? "stereo" : "of several channels", (unsigned)number(at + 12, 4));
            } else if (HAS(at, "data")) {
                if (rate)
                    printf(", %u:%02u long", (unsigned)(length / rate / 60), (unsigned)(length / rate % 60));
                break;
            }
            at += 8 + (off_t)length + (length & 1);
        }
    } else {
        printf("RIFF data");
    }
    return 1;
}

static int is_tar(void)
{
    unsigned sum = 0, want = 0;
    size_t i;

    if (got < 512 || !head[0])
        return 0;
    for (i = 0; i < 512; i++)
        sum += i >= TAR_CHECKSUM && i < TAR_CHECKSUM + 8 ? ' ' : head[i];
    for (i = TAR_CHECKSUM; i < TAR_CHECKSUM + 8 && head[i] == ' '; i++)
        ;
    for (; i < TAR_CHECKSUM + 8 && head[i] >= '0' && head[i] <= '7'; i++)
        want = want * 8 + (head[i] - '0');
    if (sum != want)
        return 0;
    printf("tar archive");
    return 1;
}

// A font as setfont reads them has nothing to know it by but that its numbers agree with its length.
static int is_font(void)
{
    if (size <= 7 || got < 7 || (off_t)number(0, 2) != size || !head[2] || 7 + (off_t)head[2] * head[6] != size)
        return 0;
    printf("screen font, %u x %u, %u characters", head[4], head[5], head[2]);
    return 1;
}

static int is_file_system(void)
{
    if (number(EXT2_SUPER + 56, 2) == 0xef53) {
        uint32_t later = number(EXT2_SUPER + 96, 4);
        const uint8_t *label = bytes(EXT2_SUPER + 120, 16);
        uint32_t kb = number(EXT2_SUPER + 4, 4);
        unsigned shift = number(EXT2_SUPER + 24, 4);

        printf("%s file system", later & EXT2_LATER ? "ext4" : number(EXT2_SUPER + 92, 4) & EXT2_JOURNAL ? "ext3" : "ext2");
        if (shift <= 6)
            printf(", %llu KB", (unsigned long long)kb << shift);
        if (label && *label) {
            printf(", labelled ");
            put_clean((const char *)label, 16);
        }
        if (!(number(EXT2_SUPER + 58, 2) & 1))
            printf(", in use or not unmounted");
        return 1;
    }
    if (!HAS(510, "\x55\xaa"))
        return 0;
    if (HAS(82, "FAT32   ") || HAS(54, "FAT16   ") || HAS(54, "FAT12   ")) {
        const char *label = (const char *)head + (HAS(82, "FAT32   ") ? 71 : 43);
        size_t n = 11;

        printf("%.5s file system", HAS(82, "FAT32   ") ? "FAT32" : (const char *)head + 54);
        while (n && label[n - 1] == ' ')
            n--;
        if (n && strncmp(label, "NO NAME", 7)) {
            printf(", labelled ");
            put_clean(label, n);
        }
        return 1;
    }
    if (HAS(3, "EXFAT   ")) {
        printf("exFAT file system");
        return 1;
    }
    if (HAS(3, "NTFS    ")) {
        printf("NTFS file system");
        return 1;
    }

    unsigned used = 0;

    for (int i = 0; i < 4; i++) {
        unsigned active = number(446 + 16 * i, 1);

        if (active != 0 && active != 0x80)
            return 0;
        used += number(446 + 16 * i + 4, 1) != 0;
    }
    if (!used)
        return 0;
    printf("disk with %u partition%s", used, used == 1 ? "" : "s");
    return 1;
}

static int is_known(void)
{
    // the longer ones first where one begins with another
    static const struct { uint16_t at; uint8_t n; const char *magic, *text; } kinds[] = {
#define KIND(at, magic, text) { at, sizeof(magic) - 1, magic, text }
        KIND(0, "!<arch>\ndebian", "Debian package"),
        KIND(0, "!<arch>\n", "ar archive"),
        KIND(0, "BZh", "bzip2 compressed data"),
        KIND(0, "\xfd""7zXZ", "xz compressed data"),
        KIND(0, "\x28\xb5\x2f\xfd", "zstd compressed data"),
        KIND(0, "\x04\x22\x4d\x18", "lz4 compressed data"),
        KIND(0, "\x1f\x9d", "compress'd data"),
        KIND(0, "PK\3\4", "zip archive"),
        KIND(0, "PK\5\6", "zip archive, empty"),
        KIND(0, "7z\xbc\xaf\x27\x1c", "7-zip archive"),
        KIND(0, "Rar!\x1a\7", "RAR archive"),
        KIND(0, "070701", "cpio archive"),
        KIND(0, "070707", "cpio archive"),
        KIND(0, "%PDF-", "PDF document"),
        KIND(0, "SQLite format 3", "SQLite 3 database"),
        KIND(0, "OggS", "Ogg sound or video"),
        KIND(0, "fLaC", "FLAC sound"),
        KIND(0, "ID3", "MP3 sound"),
        KIND(0, "MThd", "MIDI music"),
        KIND(4, "ftyp", "MP4 or QuickTime video"),
        KIND(0, "\x1bLua", "compiled Lua"),
        KIND(0, "\0asm", "WebAssembly"),
        KIND(0, "MZ", "DOS or Windows program"),
    };

    if (HAS(0, "\x1f\x8b\x08")) {
        printf("gzip compressed data");
        // the name comes first unless there is an extra field before it
        if ((number(3, 1) & 0xc) == 8 && got > 10) {
            printf(", was ");
            put_clean((const char *)head + 10, 64);
        }
        return 1;
    }
    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++) {
        if (has(kinds[i].at, kinds[i].magic, kinds[i].n)) {
            printf("%s", kinds[i].text);
            return 1;
        }
    }
    // the start of a frame of MPEG layer 3, with a bit rate and a sampling rate that there are
    if (got > 3 && head[0] == 0xff && (head[1] & 0xe6) == 0xe2 && (head[1] & 0x18) != 8 && head[2] >> 4 != 0 &&
        head[2] >> 4 != 15 && (head[2] & 0xc) != 0xc) {
        printf("MP3 sound");
        return 1;
    }
    return 0;
}

static int starts(const char *line, const char *with)
{
    return !strncmp(line, with, strlen(with));
}

// What language a text is in, judging by how its lines begin, or NULL if none is clear.
static const char *language(void)
{
    unsigned c = 0, lua = 0, python = 0, make = 0;
    const char *line = (const char *)head;

    while (isspace((unsigned char)*line))
        line++;
    if (!strncasecmp(line, "<!doctype html", 14) || !strncasecmp(line, "<html", 5))
        return "HTML";
    if (starts(line, "<svg"))
        return "SVG image";
    if (starts(line, "<?xml"))
        return strstr(line, "<svg") ? "SVG image" : "XML";
    if (starts(line, "-----BEGIN "))
        return strstr(line, "PRIVATE KEY-----") ? "private key" : "certificate or key";
    if (starts(line, "diff -") || (starts(line, "--- ") && strstr(line, "\n+++ ")))
        return "list of differences";
    if (*line == '{' || *line == '[') {
        const char *next = line + 1;

        while (isspace((unsigned char)*next))
            next++;
        if ((*line == '{' && *next == '"' && strchr(next, ':')) || (*line == '[' && (*next == '{' || *next == '"')))
            return "JSON";
    }
    for (line = (const char *)head; line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        size_t n = strcspn(line, "\r\n");
        const char *colon = memchr(line, ':', n);

        // comments come first in a manual page, and then what kind it is
        if (starts(line, ".Dd ") || starts(line, ".Dt "))
            return "manual page (mdoc)";
        if (starts(line, ".TH "))
            return "manual page (man)";
        if (starts(line, "#include ") || starts(line, "#include<") || starts(line, "#define ") || starts(line, "#ifndef ") ||
            starts(line, "#ifdef ") || starts(line, "#pragma ") || starts(line, "int main(") || starts(line, "typedef ") ||
            starts(line, "static ") || starts(line, "struct "))
            c++;
        if (starts(line, "local ") || starts(line, "function ") || starts(line, "--[["))
            lua++;
        if (n && ((starts(line, "def ") && line[n - 1] == ':') || (starts(line, "class ") && line[n - 1] == ':') ||
                  starts(line, "import ") || (starts(line, "from ") && memmem(line, n, " import ", 8))))
            python++;
        if (starts(line, ".PHONY:") || (colon && line[n] && line[n + 1] == '\t' && !memchr(line, ' ', colon - line)))
            make++;
    }
    // a word that begins one line can be chance in ordinary text
    if (c >= 2 && c > lua && c > python)
        return "C source";
    if (lua >= 2 && lua > python)
        return "Lua source";
    if (python >= 2)
        return "Python source";
    if (make >= 1 && !c)
        return "makefile";
    return NULL;
}

// The bytes of a UTF-8 character that starts here, 0 if there is none, or -1 if the end of what was
// read cuts it off.
static int utf8_length(const uint8_t *p, size_t left)
{
    int n = *p < 0xc2 ? 0 : *p < 0xe0 ? 2 : *p < 0xf0 ? 3 : *p < 0xf5 ? 4 : 0;

    for (int i = 1; i < n; i++) {
        if ((size_t)i >= left)
            return -1;
        if ((p[i] & 0xc0) != 0x80)
            return 0;
    }
    return n;
}

static int is_text(void)
{
    int utf8 = 1, wide = 0, escapes = 0;
    unsigned lf = 0, crlf = 0, cr = 0;
    size_t at = 0;
    const char *what;

    if (HAS(0, "\xff\xfe") || HAS(0, "\xfe\xff")) {
        printf("UTF-16 text");
        return 1;
    }
    for (size_t i = 0; i < got; i++) {
        uint8_t ch = head[i];

        if (ch == '\n')
            lf++;
        else if (ch == '\r' && head[i + 1] == '\n')
            crlf++;
        else if (ch == '\r')
            cr++;
        else if (ch == 033)
            escapes = 1;
        else if (ch == 0177 || (ch < ' ' && ch != '\t' && ch != '\f' && ch != '\b' && ch != '\a'))
            return 0;
        else if (ch >= 0x80)
            wide = 1;
    }
    while (wide && utf8 && at < got) {
        int n = head[at] < 0x80 ? 1 : utf8_length(head + at, got - at);

        if (n < 0 && got == sizeof head - 1)
            break;
        if (n <= 0)
            utf8 = 0;
        at += n > 0 ? n : 1;
    }
    // the older sets of 256 characters have no letters from 0x80 to 0x9f
    if (!utf8) {
        for (size_t i = 0; i < got; i++)
            if (head[i] >= 0x80 && head[i] < 0xa0)
                return 0;
    }

    if (HAS(0, "#!")) {
        const char *line = (const char *)head + 2;

        while (*line == ' ')
            line++;
        printf("script for ");
        put_clean(line, strcspn(line, "\r\n"));
        printf(", ");
    } else if ((what = language())) {
        printf("%s, ", what);
    }
    printf("%s text", !wide ? "ASCII" : utf8 ? "UTF-8" : "ISO-8859");
    if (crlf)
        printf(crlf == lf ? ", with CR LF line ends" : ", with some CR LF line ends");
    else if (cr && !lf)
        printf(", with CR line ends");
    if (escapes)
        printf(", with escape sequences");
    return 1;
}

static void contents(void)
{
    ssize_t n;

    big_endian = 0;
    got = 0;
    // a pipe can give less at a time than is asked for
    while (got < sizeof head - 1 && (n = read(fd, head + got, sizeof head - 1 - got)) != 0) {
        if (n < 0) {
            if (errno == EINTR)
                continue;
            printf("cannot read: %s", strerror(errno));
            return;
        }
        got += n;
    }
    memset(head + got, 0, sizeof head - got);
    if (!got)
        printf("empty");
    else if (!is_elf() && !is_uf2() && !is_image() && !is_riff() && !is_known() && !is_font() && !is_tar() &&
             !is_file_system() && !is_text())
        printf("data");
}

static void describe(const char *path, int follow, int devices)
{
    struct stat st;
    int is_stdin = !strcmp(path, "-");

    if (is_stdin ? fstat(0, &st) : lstat(path, &st)) {
        printf("cannot open: %s", strerror(errno));
        return;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[1024];
        ssize_t n = readlink(path, target, sizeof target - 1);
        struct stat there;
        int broken = stat(path, &there) != 0;

        if (!follow || broken) {
            target[n > 0 ? n : 0] = 0;
            printf("%ssymbolic link to ", broken ? "broken " : "");
            put_clean(target, sizeof target);
            return;
        }
        st = there;
    }
    if (st.st_mode & S_ISUID)
        printf("setuid ");
    if (st.st_mode & S_ISGID)
        printf("setgid ");
    if (st.st_mode & S_ISVTX)
        printf("sticky ");
    if (S_ISDIR(st.st_mode)) {
        printf("directory");
    } else if (S_ISCHR(st.st_mode) || (S_ISBLK(st.st_mode) && !devices)) {
        printf("%s special (%u/%u)", S_ISCHR(st.st_mode) ? "character" : "block", (unsigned)major(st.st_rdev),
               (unsigned)minor(st.st_rdev));
    } else if (S_ISFIFO(st.st_mode) && !is_stdin) {
        printf("fifo (named pipe)");
    } else if (S_ISSOCK(st.st_mode)) {
        printf("socket");
    } else {
        fd = is_stdin ? 0 : open(path, O_RDONLY);
        if (fd < 0) {
            printf("cannot open: %s", strerror(errno));
            return;
        }
        size = S_ISREG(st.st_mode) ? st.st_size : 0;
        contents();
        if (!is_stdin)
            close(fd);
    }
}

int main(int argc, char **argv)
{
    int brief = 0, follow = 0, devices = 0, opt;
    size_t widest = 0;

    while ((opt = getopt(argc, argv, "bhLs")) != -1) {
        switch (opt) {
        case 'b':
            brief = 1;
            break;
        case 'h':
            follow = 0;
            break;
        case 'L':
            follow = 1;
            break;
        case 's':
            devices = 1;
            break;
        default:
            optind = argc;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: file [-bhLs] file ...\n");
        return 1;
    }
    for (int i = optind; i < argc; i++)
        if (strlen(argv[i]) > widest)
            widest = strlen(argv[i]);
    for (int i = optind; i < argc; i++) {
        if (!brief)
            printf("%s:%*s", argv[i], (int)(widest - strlen(argv[i]) + 1), "");
        describe(argv[i], follow, devices);
        putchar('\n');
        // each as it is known, since one on a slow card can take a moment
        fflush(stdout);
    }
    if (ferror(stdout)) {
        fprintf(stderr, "file: cannot write: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}
