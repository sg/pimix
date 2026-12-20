// reboot, halt and poweroff, which are this one program under three names: they stop the
// machine by asking init to, which first tells every program to end.
//
//   reboot [-f] [-b]     start again; with -b, as the USB drive a new system is copied to
//   halt [-f]            stop, with the power left on
//   poweroff [-f]        switch the power off
//
// -f stops the machine at once, without init or the other programs being told.

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
    const char *name = strrchr(argv[0], '/');
    int force = 0, c;

    name = name ? name + 1 : argv[0];

    int how = strcmp(name, "halt") == 0 ? RB_HALT_SYSTEM : strcmp(name, "poweroff") == 0 ? RB_POWER_OFF : RB_AUTOBOOT;

    while ((c = getopt(argc, argv, how == RB_AUTOBOOT ? "fb" : "f")) != -1) {
        if (c == 'f') {
            force = 1;
        } else if (c == 'b') {
            how = RB_BOOTSEL;
        } else {
            fprintf(stderr, "usage: %s [-f]%s\n", name, how == RB_AUTOBOOT ? " [-b]" : "");
            return 2;
        }
    }

    if (force) {
        sync();
        reboot(how);
    } else {
        // the signals init takes each of these to be asked by
        int sig = how == RB_HALT_SYSTEM ? SIGUSR1 : how == RB_POWER_OFF ? SIGUSR2 : how == RB_BOOTSEL ? SIGQUIT : SIGTERM;

        if (kill(1, sig) == 0)
            return 0;
    }
    fprintf(stderr, "%s: %s\n", name, strerror(errno));
    return 1;
}
