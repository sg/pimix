// ps: lists the processes.
//
//   ps     every process: there are few enough that none are left out
//
// STAT is R for one that is running or waiting its turn, S for one that sleeps until
// something happens, T for one that was stopped, and Z for one that has ended and whose
// parent has not yet asked how.

#include <stdio.h>
#include <string.h>

int main(void)
{
    FILE *in = fopen("/proc/processes", "r");
    char line[128], tty[16], name[32];
    int pid, ppid, pgid, sid;
    unsigned kb, ticks;
    char state;

    if (!in || !fgets(line, sizeof line, in)) {
        perror("ps: /proc/processes");
        return 1;
    }
    printf("  PID  PPID  PGID STAT TTY       KB    TIME COMMAND\n");
    while (fgets(line, sizeof line, in)) {
        if (sscanf(line, "%d %d %d %d %c %15s %u %u %31s", &pid, &ppid, &pgid, &sid, &state, tty, &kb, &ticks, name) != 9)
            continue;
        // the kernel counts the time a process has run in hundredths of a second
        printf("%5d %5d %5d %-4c %-6s %5u %4u:%02u %s\n", pid, ppid, pgid, state, tty, kb, ticks / 6000, ticks / 100 % 60, name);
    }
    fclose(in);
    return 0;
}
