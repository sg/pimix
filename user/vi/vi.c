// vi: the screen editor, with the commands of POSIX's that are most used, and undo of any number
// of changes.
//
//   vi [-R] [-c COMMAND] [+COMMAND] [FILE...]
//   view [FILE...]
//
// -R, or being called view, is for reading a file without the danger of writing to it. A
// command that is given is run once the first file is read, as if typed after a colon; +N goes
// to a line and +/PATTERN to where a pattern is.
//
// The parts: text.c holds the text and undo, regex.c the patterns, screen.c the terminal,
// command.c the commands of one or a few keys, and ex.c those that begin with a colon.

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "vi.h"

int main(int argc, char **argv)
{
    const char *called = strrchr(argv[0], '/'), *commands[8];
    bool readonly;
    int ncommands = 0, c;

    called = called ? called + 1 : argv[0];
    readonly = strcmp(called, "view") == 0;
    // the + form, which getopt does not know, may come before any option or after
    for (int i = 1; i < argc;) {
        if (strcmp(argv[i], "--") == 0)
            break;
        if (argv[i][0] == '+' && ncommands < 8) {
            commands[ncommands++] = argv[i][1] ? argv[i] + 1 : "$";
            memmove(argv + i, argv + i + 1, (size_t)(argc - i) * sizeof *argv);
            argc--;
        } else {
            i++;
        }
    }
    while ((c = getopt(argc, argv, "Rc:")) != -1) {
        if (c == 'R') {
            readonly = true;
        } else if (c == 'c' && ncommands < 8) {
            commands[ncommands++] = optarg;
        } else {
            fprintf(stderr, "usage: vi [-R] [-c COMMAND] [+COMMAND] [FILE...]\n");
            return 2;
        }
    }
    // the screen's memory first, as the text takes all that is left
    if (!screen_start())
        return 1;
    if (!text_start()) {
        screen_stop();
        fprintf(stderr, "vi: not enough memory\n");
        return 1;
    }
    ex_start(argc - optind, argv + optind, readonly);
    ex_settings();
    // what is wrong with the settings is not to be hidden by the file's size
    if (failed) {
        screen_refresh();
        press_enter();
        screen_redraw();
        say("%s", "");
        failed = false;
    }
    ex_open_first();
    for (int i = 0; i < ncommands && !finished; i++) {
        undo_group(cursor);
        ex_line(commands[i]);
    }
    while (!finished)
        command_run();
    screen_stop();
    return 0;
}
