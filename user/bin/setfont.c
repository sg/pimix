// setfont: gives the PicoCalc's screen another font.
//
//   setfont FILE     a font in a file, looked for in /usr/share/fonts and /lib/fonts as
//                    well, where the ".fnt" may be left off
//   setfont -d       the font the system starts with
//
// A font file is in the format PicoCalc Lua loads, which the monobit tool writes as "grasp":
// seven bytes that give the file's length (two bytes, low first), the number of glyphs, the
// character the first is for, a glyph's width, its height and its size in bytes; then the
// glyphs, each row a byte whose top bit is the leftmost pixel.

#include <errno.h>
#include <fcntl.h>
#include <pimix/abi.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SCREEN "/dev/tty0"
// the first is for fonts that are added, the second holds those the firmware comes with
static const char *const fonts[] = { "/usr/share/fonts", "/lib/fonts" };
#define HEADER 7

static int open_font(const char *name)
{
    char path[256];
    int fd = open(name, O_RDONLY);

    if (fd >= 0 || strchr(name, '/'))
        return fd;
    for (unsigned i = 0; i < sizeof fonts / sizeof fonts[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", fonts[i], name);
        fd = open(path, O_RDONLY);
        if (fd >= 0)
            return fd;
        snprintf(path, sizeof path, "%s/%s.fnt", fonts[i], name);
        fd = open(path, O_RDONLY);
        if (fd >= 0)
            return fd;
    }
    return -1;
}

int main(int argc, char *argv[])
{
    // the largest font the screen takes: 256 glyphs of 16 rows
    static unsigned char file[HEADER + 256 * 16 + 1];
    struct pimix_vt_font font = { 0 };

    if (argc != 2 || (argv[1][0] == '-' && strcmp(argv[1], "-d") != 0)) {
        fprintf(stderr, "usage: setfont FILE\n       setfont -d\n");
        return 2;
    }
    if (strcmp(argv[1], "-d") != 0) {
        int fd = open_font(argv[1]);
        ssize_t size = 0, n = -1;

        while (fd >= 0 && (n = read(fd, file + size, sizeof file - (size_t)size)) > 0)
            size += n;
        if (fd < 0 || n < 0) {
            fprintf(stderr, "setfont: %s: %s\n", argv[1], strerror(errno));
            return 1;
        }
        close(fd);

        font.count = file[2];
        font.first = file[3];
        font.width = file[4];
        font.height = file[5];
        font.rows = file + HEADER;
        if (size < HEADER || (file[0] | file[1] << 8) != size || (size_t)size != HEADER + font.count * file[6]) {
            fprintf(stderr, "setfont: %s is not a font\n", argv[1]);
            return 1;
        }
        // a glyph wider than a byte has rows of two, which the screen has no use for
        if (file[6] != font.height) {
            fprintf(stderr, "setfont: %s: only fonts up to 8 pixels wide can be used\n", argv[1]);
            return 1;
        }
    }

    // Every console shows the same font, so the one setfont is run from is used if it is one:
    // a user may open only the console they logged in on. From the serial port, the first.
    int done = -1;

    errno = ENOTTY;
    for (int fd = 0; fd <= 2 && done < 0 && (errno == ENOTTY || errno == EBADF); fd++)
        done = ioctl(fd, PIMIX_VTSETFONT, &font);
    if (done < 0 && (errno == ENOTTY || errno == EBADF)) {
        int screen = open(SCREEN, O_RDWR | O_NOCTTY);

        done = screen < 0 ? -1 : ioctl(screen, PIMIX_VTSETFONT, &font);
    }
    if (done < 0) {
        fprintf(stderr, "setfont: %s\n", errno == EINVAL ? "the screen cannot show glyphs of that size" : strerror(errno));
        return 1;
    }
    return 0;
}
