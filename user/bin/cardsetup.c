// cardsetup: has the SD card keep /etc and /root, and its /etc keep up with the firmware's.
//
//   cardsetup       marks the card as Pimix's and copies to it what it lacks of the two
//   cardsetup -b    what /etc/rc runs before the card's /etc is mounted: asks first, and only about
//                   a card that is Pimix's
//
// /etc is still the firmware's when /etc/rc runs this, which is what makes it possible to tell
// what a newer firmware has changed.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>

#include "card.h"

#define AT      "/mnt/sd"
// /etc as the firmware last had it, to tell its changes from the user's
#define SHIPPED AT "/var/lib/pimix/etc"
// room for the longest name a file can have, in the deepest of the directories here
#define PATH    288
#define WAIT    30

static void complain(const char *what)
{
    fprintf(stderr, "cardsetup: %s: %s\n", what, strerror(errno));
}

static int card_is_in(void)
{
    FILE *f = fopen("/proc/mounts", "r");
    char line[256];
    int found = 0;

    while (f && !found && fgets(line, sizeof line, f))
        found = strstr(line, " " AT " ") != NULL;
    if (f)
        fclose(f);
    return found;
}

static int etc_is_the_cards(void)
{
    struct stat one, other;

    return stat("/etc", &one) == 0 && stat(AT "/etc", &other) == 0 && one.st_dev == other.st_dev && one.st_ino == other.st_ino;
}

// Copies a file by way of another beside it, so that losing power leaves the old one or the new.
// It gets the owner and mode of the file `like`. Returns 0, or -1 with errno set.
static int copy_file(const char *from, const char *to, const char *like)
{
    char beside[PATH + 8], piece[512];
    struct stat st;
    ssize_t n = -1;
    int in = open(from, O_RDONLY), out = -1, err;

    snprintf(beside, sizeof beside, "%s.part", to);
    if (in >= 0 && stat(like, &st) == 0)
        out = open(beside, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out >= 0) {
        while ((n = read(in, piece, sizeof piece)) > 0) {
            if (write(out, piece, (size_t)n) != n) {
                n = -1;
                break;
            }
        }
        if (n == 0 && (fchown(out, st.st_uid, st.st_gid) < 0 || fchmod(out, st.st_mode & 07777) < 0 || fsync(out) < 0))
            n = -1;
    }
    err = errno;
    if (in >= 0)
        close(in);
    if (out >= 0)
        close(out);
    if (n == 0 && rename(beside, to) == 0)
        return 0;
    if (n == 0)
        err = errno;
    if (out >= 0)
        unlink(beside);
    errno = err;
    return -1;
}

// Copies a directory and all in it. Paths are built in place, in the PATH bytes at each of the two.
static int copy_tree(char *from, char *to)
{
    size_t from_end = strlen(from), to_end = strlen(to);
    struct dirent *entry;
    struct stat st;
    DIR *dir = opendir(from);
    int err = 0;

    if (!dir)
        return -1;
    if (mkdir(to, 0700) < 0 && errno != EEXIST)
        err = -1;
    while (!err && (entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (from_end + strlen(entry->d_name) + 2 > PATH || to_end + strlen(entry->d_name) + 2 > PATH) {
            errno = ENAMETOOLONG;
            err = -1;
            break;
        }
        sprintf(from + from_end, "/%s", entry->d_name);
        sprintf(to + to_end, "/%s", entry->d_name);
        if (lstat(from, &st) < 0)
            err = -1;
        else if (S_ISDIR(st.st_mode))
            err = copy_tree(from, to);
        else if (S_ISREG(st.st_mode))
            err = copy_file(from, to, from);
        from[from_end] = to[to_end] = 0;
    }
    closedir(dir);
    if (!err && (stat(from, &st) < 0 || chown(to, st.st_uid, st.st_gid) < 0 || chmod(to, st.st_mode & 07777) < 0))
        err = -1;
    return err;
}

static void remove_tree(char *path)
{
    size_t end = strlen(path);
    struct dirent *entry;
    struct stat st;
    DIR *dir = opendir(path);

    while (dir && (entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") || end + strlen(entry->d_name) + 2 > PATH)
            continue;
        sprintf(path + end, "/%s", entry->d_name);
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode))
            remove_tree(path);
        else
            unlink(path);
        path[end] = 0;
    }
    if (dir)
        closedir(dir);
    rmdir(path);
}

static int on_card(int which)
{
    char path[32];

    snprintf(path, sizeof path, AT "/%s", card_directory[which]);
    return access(path, F_OK) == 0;
}

// Puts the firmware's directory on the card. It gets its name only once it is whole, so that a
// card taken out too soon is not left with half an /etc.
static int copy_directory(int which)
{
    char from[PATH], to[PATH], name[32];

    snprintf(from, sizeof from, "/%s", card_directory[which]);
    snprintf(to, sizeof to, AT "/%s.part", card_directory[which]);
    snprintf(name, sizeof name, AT "/%s", card_directory[which]);
    remove_tree(to);
    // nobody else may read root's files
    if (copy_tree(from, to) == 0 && (which != ROOT || chmod(to, 0700) == 0)) {
        sync();
        if (rename(to, name) == 0)
            return 0;
    }
    complain(name);
    remove_tree(to);
    return -1;
}

static int write_mark(const struct card *card)
{
    static const char *const words[] = { [FIRMWARE] = "firmware", [CARD] = "card" };
    FILE *f = fopen(AT CARD_MARK ".part", "w");
    int err;

    if (!f)
        return -1;
    fprintf(f, "format=%d\nversion=%s\n", CARD_FORMAT, card->version);
    if (card->created[0])
        fprintf(f, "created=%s\n", card->created);
    for (int i = 0; i < DIRECTORIES; i++) {
        if (card->whose[i] != NOT_ASKED)
            fprintf(f, "%s=%s\n", card_directory[i], words[card->whose[i]]);
    }
    err = ferror(f) | (fflush(f) != 0) | (fsync(fileno(f)) < 0);
    err |= fclose(f) != 0;
    if (err || rename(AT CARD_MARK ".part", AT CARD_MARK) < 0) {
        unlink(AT CARD_MARK ".part");
        return -1;
    }
    return 0;
}

// 1 if the two files have the same in them, 0 if not or if either is not there.
static int same(const char *one, const char *other)
{
    char a[256], b[256];
    FILE *f = fopen(one, "r"), *g = fopen(other, "r");
    int equal = f && g;

    while (equal) {
        size_t n = fread(a, 1, sizeof a, f), m = fread(b, 1, sizeof b, g);

        equal = n == m && !memcmp(a, b, n);
        if (!n)
            break;
    }
    if (f)
        fclose(f);
    if (g)
        fclose(g);
    return equal;
}

// Whether the file is one that nobody leaves as it came. A card that has no record of what the
// firmware had is told nothing about these.
static int is_personal(const char *name)
{
    return !strcmp(name, "passwd") || !strcmp(name, "shadow") || !strcmp(name, "group") || !strcmp(name, "hostname");
}

// Brings one file of the card's /etc up to the firmware's, unless the user has changed it.
static int update_file(const char *name)
{
    char new[PATH], now[PATH], shipped[PATH], beside[PATH + 8];
    int recorded, there, err = 0;

    snprintf(new, sizeof new, "/etc/%s", name);
    snprintf(now, sizeof now, AT "/etc/%s", name);
    snprintf(shipped, sizeof shipped, SHIPPED "/%s", name);
    if (same(new, shipped))
        return 0;
    recorded = access(shipped, F_OK) == 0;
    there = access(now, F_OK) == 0;
    if (!there) {
        // one that was there before has been removed by the user, who is not to get it back
        if (!recorded)
            err = copy_file(new, now, new);
    } else if (recorded && same(now, shipped)) {
        err = copy_file(new, now, now);
        if (!err)
            syslog(LOG_NOTICE, "/etc/%s is updated", name);
    } else if (!same(now, new) && (recorded || !is_personal(name))) {
        snprintf(beside, sizeof beside, "%s.new", now);
        err = copy_file(new, beside, new);
        if (!err)
            syslog(LOG_NOTICE, "/etc/%s is not from the current Pimix firmware. The current version will be saved as /etc/%s.new", name, name);
    }
    if (!err)
        err = copy_file(new, shipped, new);
    if (err)
        complain(now);
    return err;
}

static int update_etc(void)
{
    struct dirent *entry;
    struct stat st;
    char path[PATH];
    DIR *dir = opendir("/etc");
    int err = 0;

    mkdir(AT "/var", 0755);
    mkdir(AT "/var/lib", 0755);
    mkdir(AT "/var/lib/pimix", 0755);
    if (mkdir(SHIPPED, 0700) < 0 && errno != EEXIST) {
        // a card that can only be read is used as it is
        if (errno != EROFS)
            complain(SHIPPED);
        err = -1;
    }
    while (dir && !err && (entry = readdir(dir))) {
        snprintf(path, sizeof path, "/etc/%s", entry->d_name);
        if (lstat(path, &st) == 0 && S_ISREG(st.st_mode))
            err = update_file(entry->d_name);
    }
    if (dir)
        closedir(dir);
    return err;
}

// Asks on the screen and the serial port at once, as nobody knows which is being looked at.
// Returns 1 for yes, 0 for no, and -1 if nobody answered.
static int ask(const char *question)
{
    static const char *const names[] = { "/dev/ttyS0", "/dev/tty0" };
    struct pollfd fds[2];
    struct termios was[2], keys;
    struct timespec t;
    int answer = -2;

    printf("%s [Y/n] ", question);
    fflush(stdout);
    for (int i = 0; i < 2; i++) {
        fds[i] = (struct pollfd){ .fd = open(names[i], O_RDWR | O_NOCTTY | O_NONBLOCK), .events = POLLIN };
        if (fds[i].fd < 0 || tcgetattr(fds[i].fd, &was[i]) < 0)
            continue;
        keys = was[i];
        keys.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
        keys.c_cc[VMIN] = 1;
        keys.c_cc[VTIME] = 0;
        tcsetattr(fds[i].fd, TCSAFLUSH, &keys);
    }
    clock_gettime(CLOCK_MONOTONIC, &t);

    time_t end = t.tv_sec + WAIT;

    while (answer == -2) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec >= end || poll(fds, 2, (int)(end - t.tv_sec) * 1000) <= 0) {
            answer = -1;
            break;
        }
        for (int i = 0; i < 2; i++) {
            char c;

            if (fds[i].fd < 0 || !(fds[i].revents & POLLIN) || read(fds[i].fd, &c, 1) != 1)
                continue;
            if (c == 'y' || c == 'Y' || c == '\r' || c == '\n')
                answer = 1;
            else if (c == 'n' || c == 'N')
                answer = 0;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (fds[i].fd >= 0) {
            tcsetattr(fds[i].fd, TCSAFLUSH, &was[i]);
            close(fds[i].fd);
        }
    }
    puts(answer == 1 ? "yes" : answer == 0 ? "no" : "(no answer)");
    return answer;
}

// Says what would be done with each of the two directories, and asks whether to.
static int asked_and_agreed(const int wanted[])
{
    // in lines that fit the PicoCalc's screen
    puts("\nPimix can keep /etc and /root on this SD card.\n"
         "Otherwise accounts, settings and root's files are\n"
         "lost at power off.");
    for (int i = 0; i < DIRECTORIES; i++) {
        if (wanted[i])
            printf("  /%-5s %s\n", card_directory[i], on_card(i) ? "is there already" : "will be copied to it");
    }
    return ask("Keep them on the card?");
}

int main(int argc, char **argv)
{
    int booting = 0, asking = 0, status = 0, opt;
    int wanted[DIRECTORIES] = { 0 };
    struct utsname system;
    struct card card, before;

    while ((opt = getopt(argc, argv, "b")) != -1) {
        if (opt != 'b')
            goto usage;
        booting = 1;
    }
    if (optind < argc) {
    usage:
        fprintf(stderr, "usage: cardsetup [-b]      -b is for /etc/rc, and asks before it does anything\n");
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "cardsetup: only root can set a card up\n");
        return 1;
    }
    // what is reported is for whoever is watching the start as well
    openlog("cardsetup", LOG_PERROR, LOG_DAEMON);
    if (!card_is_in()) {
        if (!booting)
            fprintf(stderr, "cardsetup: nothing is mounted at " AT ", which is where a card's second partition goes\n");
        return !booting;
    }
    card_read(AT, &card);
    if (booting && !card.marked && !card_familiar(AT))
        return 0;
    if (card.format > CARD_FORMAT) {
        fprintf(stderr, "cardsetup: a newer Pimix has set this card up; it is used as it is\n");
        return !booting;
    }
    before = card;
    uname(&system);

    for (int i = 0; i < DIRECTORIES; i++) {
        wanted[i] = card.whose[i] == NOT_ASKED || (card.whose[i] == CARD && !on_card(i)) || (!booting && card.whose[i] == FIRMWARE);
        asking |= wanted[i];
    }
    if (asking) {
        int answer = 1;

        // no question about what could not be done
        int fd = open(AT CARD_MARK ".part", O_WRONLY | O_CREAT, 0644);

        if (fd < 0) {
            if (!booting)
                complain(AT);
            return !booting;
        }
        close(fd);
        unlink(AT CARD_MARK ".part");
        if (booting)
            answer = asked_and_agreed(wanted);
        if (answer < 0) {
            puts("It is asked again at the next start.\n");
            return 0;
        }
        for (int i = 0; i < DIRECTORIES; i++) {
            if (!wanted[i])
                continue;
            if (!answer) {
                card.whose[i] = FIRMWARE;
            } else if (on_card(i) || copy_directory(i) == 0) {
                card.whose[i] = CARD;
            } else {
                status = 1;
            }
        }
        if (!answer)
            puts("It is not asked again; \"cardsetup\" does it at any time.\n");
    }

    // when it is run by hand /etc has the user's changes in it, which are not to be taken for the
    // firmware's: the next start sees to the rest
    if (booting && !status && card.whose[ETC] == CARD && update_etc() == 0)
        snprintf(card.version, sizeof card.version, "%s", system.release);
    if (!card.marked) {
        time_t t = time(NULL);

        snprintf(card.version, sizeof card.version, "%s", system.release);
        // the clock starts at the beginning of 2026 when nothing has set it
        if (t > 1767225600 + 86400) {
            const struct tm *day = gmtime(&t);

            snprintf(card.created, sizeof card.created, "%d-%02d-%02d", day->tm_year + 1900, day->tm_mon + 1, day->tm_mday);
        }
    }
    if ((!card.marked || memcmp(&card, &before, sizeof card)) && write_mark(&card) < 0) {
        complain(AT CARD_MARK);
        return 1;
    }
    if (!booting) {
        if (status)
            return 1;
        puts(etc_is_the_cards() ? "The card keeps /etc and /root."
                                : "The card has /etc and /root now, and they are used from the next start on.");
    }
    return status;
}
