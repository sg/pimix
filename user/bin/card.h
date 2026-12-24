// What an SD card's ext2 partition says of itself in the file .pimix, which is lines of
// KEY=VALUE:
//
//   format=1         how to read the rest, and what else to expect on the card
//   version=TEXT     the Pimix that last put files of its own on the card
//   created=DATE     when the card was made
//   etc=WHOSE        whose /etc is used: "card" for the card's or "firmware" for the one in memory
//   root=WHOSE       the same for /root
//
// A line for etc or root that is missing means that nobody has been asked yet.

#ifndef PIMIX_CARD_H
#define PIMIX_CARD_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CARD_MARK   "/.pimix"
#define CARD_FORMAT 1

enum whose { NOT_ASKED, FIRMWARE, CARD };
// the directories that a card can have in place of the firmware's
enum { ETC, ROOT, DIRECTORIES };

static const char *const card_directory[DIRECTORIES] = { "etc", "root" };

struct card {
    int marked;
    int format;
    char version[65];
    char created[32];
    enum whose whose[DIRECTORIES];
};

// Whether the partition mounted at `at` has files that only Pimix puts there, as a card does that
// was made before cards were marked.
static inline int card_familiar(const char *at)
{
    static const char *const files[] = { "etc/ttys", "usr/share/man/man8/wifi.8", "usr/lib/tcc" };
    char path[160];

    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", at, files[i]);
        if (access(path, F_OK) == 0)
            return 1;
    }
    return 0;
}

static inline void card_read(const char *at, struct card *card)
{
    char path[160], line[128];

    memset(card, 0, sizeof *card);
    snprintf(path, sizeof path, "%s" CARD_MARK, at);

    FILE *f = fopen(path, "r");

    if (!f)
        return;
    card->marked = 1;
    card->format = CARD_FORMAT;
    while (fgets(line, sizeof line, f)) {
        char *value = strchr(line, '=');

        if (!value)
            continue;
        *value++ = 0;
        value[strcspn(value, "\r\n")] = 0;
        if (!strcmp(line, "format"))
            card->format = atoi(value);
        else if (!strcmp(line, "version"))
            snprintf(card->version, sizeof card->version, "%s", value);
        else if (!strcmp(line, "created"))
            snprintf(card->created, sizeof card->created, "%s", value);
        for (int i = 0; i < DIRECTORIES; i++) {
            if (!strcmp(line, card_directory[i]))
                card->whose[i] = !strcmp(value, "card") ? CARD : !strcmp(value, "firmware") ? FIRMWARE : NOT_ASKED;
        }
    }
    fclose(f);
}

#endif
