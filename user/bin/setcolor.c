// setcolor: the colours of ordinary and of bold text on the PicoCalc's screen.
//
//   setcolor                      prints them
//   setcolor [-b COLOR] [COLOR]   sets that of bold text, of ordinary text, or both
//   setcolor -d                   the ones the system starts with

#include <errno.h>
#include <pimix/abi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "screen.h"

#define BRIGHT "bright-"

// by their numbers; black is left out as it could not be read
static const char *const names[] = { NULL, "red", "green", "yellow", "blue", "magenta", "cyan", "white" };
#define NAMES (sizeof names / sizeof names[0])

static int usage(void)
{
    fprintf(stderr, "usage: setcolor [-b COLOR] [COLOR]\n       setcolor -d\n"
                    "COLOR is red, green, yellow, blue, magenta, cyan or\n"
                    "white, or one of them after \"" BRIGHT "\"\n");
    return 2;
}

// Returns 0 for what is not a colour.
static uint8_t number_of(const char *text)
{
    unsigned bright = strncmp(text, BRIGHT, strlen(BRIGHT)) == 0 ? 8 : 0;

    if (bright)
        text += strlen(BRIGHT);
    for (unsigned i = 1; i < NAMES; i++)
        if (strcmp(text, names[i]) == 0)
            return (uint8_t)(i | bright);
    return 0;
}

static void print(const char *what, uint8_t colour)
{
    printf("%s: %s%s\n", what, colour & 8 ? BRIGHT : "", names[colour & 7]);
}

int main(int argc, char *argv[])
{
    const char *text = NULL, *bold = NULL;
    int start = 0, opt;

    while ((opt = getopt(argc, argv, "b:d")) != -1) {
        if (opt == 'b')
            bold = optarg;
        else if (opt == 'd')
            start = 1;
        else
            return usage();
    }
    if (optind < argc)
        text = argv[optind++];
    if (optind < argc || (start && (text || bold)))
        return usage();

    // zeros are for the colours the system starts with
    struct pimix_vt_colours colours = { 0 };

    if (!start && screen_ioctl(PIMIX_VTGETCOLOURS, &colours) < 0)
        goto failed;
    if (!start && !text && !bold) {
        print("text", colours.text);
        print("bold", colours.bold);
        return 0;
    }
    if ((text && !(colours.text = number_of(text))) || (bold && !(colours.bold = number_of(bold))))
        return usage();
    if (screen_ioctl(PIMIX_VTSETCOLOURS, &colours) == 0)
        return 0;
failed:
    fprintf(stderr, "setcolor: %s\n", strerror(errno));
    return 1;
}
