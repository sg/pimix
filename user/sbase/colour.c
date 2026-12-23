// Whether ls and grep are to colour what they write.
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util.h"

// Takes what follows the first dash of --color, --color=always, --color=never or --color=auto,
// and gives -1 for anything else.
int colouring(const char *option)
{
    const char *term = getenv("TERM");

    if (!strcmp(option, "-color") || !strcmp(option, "-color=always"))
        return 1;
    if (!strcmp(option, "-color=never"))
        return 0;
    if (!strcmp(option, "-color=auto"))
        return isatty(1) && term && strcmp(term, "dumb") != 0;
    return -1;
}
