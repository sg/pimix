// sftp-server: the files of whoever has logged in with ssh, for a client that speaks version 3 of
// the SFTP protocol, such as OpenSSH's sftp and scp. The ssh server starts it as that user, with
// the client at its standard input and output.
//
// The protocol is draft-ietf-secsh-filexfer-02, with those of OpenSSH's additions that clients use.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <pimix/abi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    INIT = 1, VERSION, OPEN, CLOSE, READ, WRITE, LSTAT, FSTAT, SETSTAT, FSETSTAT, OPENDIR, READDIR, REMOVE,
    MKDIR, RMDIR, REALPATH, STAT, RENAME, READLINK, SYMLINK,
    STATUS = 101, HANDLE, DATA, NAME, ATTRS, EXTENDED = 200, EXTENDED_REPLY,
    // those that EXTENDED has a name for instead of a number
    LIMITS = 256, POSIX_RENAME, HARD_LINK, SPACE, SYNC, SET_LINK
};
enum { OK, END, NO_SUCH_FILE, DENIED, FAILURE, BAD_MESSAGE, UNSUPPORTED = 8 };
enum { HAS_SIZE = 1, HAS_OWNER = 2, HAS_MODE = 4, HAS_TIMES = 8, HAS_MORE = 0x80000000 };
enum { TO_READ = 1, TO_WRITE = 2, TO_APPEND = 4, TO_CREATE = 8, TO_TRUNCATE = 16, TO_BE_NEW = 32 };

#define HANDLES 16
// The most that is written at once, which clients keep to whether they ask or not.
#define WRITE_MAX 32768
// the longest a client may make a message, more than any does
#define MESSAGE_MAX (256 * 1024)
// what comes before the data in the answer to READ
#define DATA_HEAD 13
// the most that one name of a directory takes in an answer: the name twice and what goes with it
#define ENTRY_MAX (2 * NAME_MAX + 128)

struct attributes {
    uint32_t flags, uid, gid, mode, atime, mtime;
    uint64_t size;
};

static struct handle {
    int fd;
    int append;
    int writing;
    DIR *dir;
    int used;
} handles[HANDLES];

// What each request has after its id: s for a path, h a handle, o an offset, n a number and
// a attributes.
static const char *const shapes[] = {
    [INIT] = "", [OPEN] = "sna", [CLOSE] = "h", [READ] = "hon", [WRITE] = "hon", [LSTAT] = "s", [FSTAT] = "h",
    [SETSTAT] = "sa", [FSETSTAT] = "ha", [OPENDIR] = "s", [READDIR] = "h", [REMOVE] = "s", [MKDIR] = "sa",
    [RMDIR] = "s", [REALPATH] = "s", [STAT] = "s", [RENAME] = "ss", [READLINK] = "s", [SYMLINK] = "ss"
};
static const struct {
    int type;
    const char *name, *version, *shape;
} extensions[] = {
    { LIMITS, "limits@openssh.com", "1", "" },
    { POSIX_RENAME, "posix-rename@openssh.com", "1", "ss" },
    { HARD_LINK, "hardlink@openssh.com", "1", "ss" },
    { SPACE, "statvfs@openssh.com", "2", "s" },
    { SYNC, "fsync@openssh.com", "1", "h" },
    { SET_LINK, "lsetstat@openssh.com", "1", "sa" }
};
#define EXTENSIONS (sizeof extensions / sizeof extensions[0])

// a request but for the data of WRITE: two paths are the most there is to one
static uint8_t request[2 * PATH_MAX + 128];
static uint8_t *in, *in_end;
// how much of the request has not been read yet
static uint32_t unread;
static int malformed;

// the answer being made, or what is on its way to a file
static uint8_t *out;
static size_t out_len, data_max;

static void read_all(void *buf, size_t n)
{
    for (uint8_t *p = buf; n;) {
        ssize_t got = read(0, p, n);

        if (got < 0 && errno == EINTR)
            continue;
        // the client has gone
        if (got <= 0)
            exit(got < 0);
        p += got;
        n -= (size_t)got;
    }
}

static uint32_t get32(void)
{
    uint32_t v;

    if (in_end - in < 4) {
        malformed = 1;
        return 0;
    }
    v = (uint32_t)in[0] << 24 | (uint32_t)in[1] << 16 | (uint32_t)in[2] << 8 | in[3];
    in += 4;
    return v;
}

static uint64_t get64(void)
{
    uint64_t high = get32();

    return high << 32 | get32();
}

// The next string, moved to where its length was to make room for the zero after it.
static char *get_string(void)
{
    uint32_t len = get32();
    char *s = (char *)in - 4;

    if (malformed || len > (size_t)(in_end - in) || memchr(in, 0, len)) {
        malformed = 1;
        return "";
    }
    memmove(s, in, len);
    s[len] = 0;
    in += len;
    return s;
}

static struct attributes get_attributes(void)
{
    struct attributes a = { .flags = get32() };

    if (a.flags & HAS_SIZE)
        a.size = get64();
    if (a.flags & HAS_OWNER) {
        a.uid = get32();
        a.gid = get32();
    }
    if (a.flags & HAS_MODE)
        a.mode = get32();
    if (a.flags & HAS_TIMES) {
        a.atime = get32();
        a.mtime = get32();
    }
    return a;
}

static struct handle *get_handle(void)
{
    uint32_t len = get32(), i = get32();

    if (malformed || len != 4 || i >= HANDLES || !handles[i].used) {
        errno = EBADF;
        return NULL;
    }
    return &handles[i];
}

static void put32(uint32_t v)
{
    out[out_len++] = (uint8_t)(v >> 24);
    out[out_len++] = (uint8_t)(v >> 16);
    out[out_len++] = (uint8_t)(v >> 8);
    out[out_len++] = (uint8_t)v;
}

static void put64(uint64_t v)
{
    put32((uint32_t)(v >> 32));
    put32((uint32_t)v);
}

static void put_string(const char *s)
{
    size_t len = strlen(s);

    put32((uint32_t)len);
    memcpy(out + out_len, s, len);
    out_len += len;
}

static void put_attributes(const struct stat *st)
{
    put32(HAS_SIZE | HAS_OWNER | HAS_MODE | HAS_TIMES);
    put64((uint64_t)st->st_size);
    put32(st->st_uid);
    put32(st->st_gid);
    put32(st->st_mode);
    put32((uint32_t)st->st_atime);
    put32((uint32_t)st->st_mtime);
}

static void begin(int type, uint32_t id)
{
    // send() puts the length here
    out_len = 4;
    out[out_len++] = (uint8_t)type;
    put32(id);
}

static void send(void)
{
    size_t len = out_len;

    out_len = 0;
    put32((uint32_t)len - 4);
    for (size_t done = 0; done < len;) {
        ssize_t n = write(1, out + done, len - done);

        if (n < 0 && errno != EINTR)
            exit(1);
        if (n > 0)
            done += (size_t)n;
    }
}

static void send_status(uint32_t id, int status, const char *text)
{
    begin(STATUS, id);
    put32((uint32_t)status);
    put_string(text);
    put_string("en");
    send();
}

static int status_of(int err)
{
    switch (err) {
    case ENOENT:
    case ENOTDIR: return NO_SUCH_FILE;
    case EACCES:
    case EPERM: return DENIED;
    case ENOSYS:
    case EOPNOTSUPP: return UNSUPPORTED;
    default: return FAILURE;
    }
}

// Answers with how a call went that returns less than 0 and sets errno if it failed.
static void send_result(uint32_t id, int result)
{
    if (result < 0)
        send_status(id, status_of(errno), strerror(errno));
    else
        send_status(id, OK, "Done");
}

static void send_attributes(uint32_t id, int result, const struct stat *st)
{
    if (result < 0) {
        send_result(id, result);
        return;
    }
    begin(ATTRS, id);
    put_attributes(st);
    send();
}

static void send_name(uint32_t id, const char *name)
{
    begin(NAME, id);
    put32(1);
    put_string(name);
    put_string(name);
    put32(0);
    send();
}

static struct handle *free_handle(void)
{
    for (int i = 0; i < HANDLES; i++) {
        if (!handles[i].used)
            return &handles[i];
    }
    errno = EMFILE;
    return NULL;
}

static void send_handle(uint32_t id, struct handle *h)
{
    h->used = 1;
    begin(HANDLE, id);
    put32(4);
    put32((uint32_t)(h - handles));
    send();
}

static void open_file(uint32_t id, const char *path, uint32_t how, const struct attributes *a)
{
    struct handle *h = free_handle();
    int flags = !(how & TO_WRITE) ? O_RDONLY : how & TO_READ ? O_RDWR : O_WRONLY;

    if (how & TO_APPEND)
        flags |= O_APPEND;
    if (how & TO_CREATE)
        flags |= O_CREAT;
    if (how & TO_TRUNCATE)
        flags |= O_TRUNC;
    if (how & TO_BE_NEW)
        flags |= O_EXCL;
    if (h)
        h->fd = open(path, flags, a->flags & HAS_MODE ? a->mode & 07777 : 0666);
    if (!h || h->fd < 0) {
        send_result(id, -1);
        return;
    }
    h->append = (how & TO_APPEND) != 0;
    h->writing = (how & TO_WRITE) != 0;
    h->dir = NULL;
    send_handle(id, h);
}

static void open_directory(uint32_t id, const char *path)
{
    struct handle *h = free_handle();

    if (h)
        h->dir = opendir(path);
    if (!h || !h->dir) {
        send_result(id, -1);
        return;
    }
    h->fd = dirfd(h->dir);
    send_handle(id, h);
}

static int close_handle(struct handle *h)
{
    int err = 0, reason;

    h->used = 0;
    if (h->dir)
        return closedir(h->dir);
    // a client takes a good answer to mean that the file has arrived, so it has to be on the card
    if (h->writing)
        err = fsync(h->fd);
    reason = errno;
    if (close(h->fd) < 0)
        return -1;
    errno = reason;
    return err;
}

static void read_file(uint32_t id, const struct handle *h, uint64_t offset, uint32_t len)
{
    ssize_t n;

    // a client asks again for what is missing from a short answer
    do
        n = pread(h->fd, out + DATA_HEAD, len < data_max ? len : data_max, (off_t)offset);
    while (n < 0 && errno == EINTR);
    if (n < 0) {
        send_result(id, -1);
    } else if (n == 0 && len) {
        send_status(id, END, "End of file");
    } else {
        begin(DATA, id);
        put32((uint32_t)n);
        out_len += (size_t)n;
        send();
    }
}

// Copies what follows the request into the file, all of which is read even if some cannot be written.
static void write_file(uint32_t id, const struct handle *h, uint64_t offset, uint32_t len)
{
    int err = 0;

    if (len != unread) {
        send_status(id, BAD_MESSAGE, "Its length is wrong");
        return;
    }
    while (unread) {
        size_t n = unread < data_max ? unread : data_max;

        read_all(out, n);
        unread -= n;
        for (size_t done = 0; !err && done < n;) {
            ssize_t put = h->append ? write(h->fd, out + done, n - done)
                                    : pwrite(h->fd, out + done, n - done, (off_t)offset);

            if (put < 0 && errno != EINTR)
                err = errno;
            if (put > 0) {
                done += (size_t)put;
                offset += (size_t)put;
            }
        }
    }
    errno = err;
    send_result(id, err ? -1 : 0);
}

// The name of a user or a group, or its number if it has none.
static const char *owner(uint32_t number, int group)
{
    // most files of a directory have the same owner, and each search reads a file
    static struct { char text[33]; uint32_t number; int known; } last[2];

    if (!last[group].known || last[group].number != number) {
        const struct passwd *pw = group ? NULL : getpwuid(number);
        const struct group *gr = group ? getgrgid(number) : NULL;

        if (pw || gr)
            snprintf(last[group].text, sizeof last[group].text, "%s", pw ? pw->pw_name : gr->gr_name);
        else
            snprintf(last[group].text, sizeof last[group].text, "%lu", (unsigned long)number);
        last[group].number = number;
        last[group].known = 1;
    }
    return last[group].text;
}

// A line like one of ls -l, which clients show to the user as it is.
static void describe(const char *name, const struct stat *st, char *line, size_t size)
{
    static const char kinds[] = "?pc?d?b?-?l?s???";
    char mode[] = "?---------", when[20];
    time_t now = time(NULL);

    mode[0] = kinds[(st->st_mode & S_IFMT) >> 12];
    for (int bit = 0; bit < 9; bit++) {
        if (st->st_mode & (0400 >> bit))
            mode[1 + bit] = "rwx"[bit % 3];
    }
    if (st->st_mode & S_ISUID)
        mode[3] = mode[3] == 'x' ? 's' : 'S';
    if (st->st_mode & S_ISGID)
        mode[6] = mode[6] == 'x' ? 's' : 'S';
    if (st->st_mode & S_ISVTX)
        mode[9] = mode[9] == 'x' ? 't' : 'T';
    strftime(when, sizeof when, now - st->st_mtime > 180 * 86400 || st->st_mtime > now ? "%b %d  %Y" : "%b %d %H:%M",
             localtime(&st->st_mtime));
    snprintf(line, size, "%s %3u %-8s %-8s %8llu %s %s", mode, (unsigned)st->st_nlink, owner(st->st_uid, 0),
             owner(st->st_gid, 1), (unsigned long long)st->st_size, when, name);
}

static void read_directory(uint32_t id, const struct handle *h)
{
    const struct dirent *entry;
    uint32_t count = 0;

    if (!h->dir) {
        errno = ENOTDIR;
        send_result(id, -1);
        return;
    }
    begin(NAME, id);
    size_t count_at = out_len;
    put32(0);
    errno = 0;
    while (out_len + ENTRY_MAX <= DATA_HEAD + data_max && (entry = readdir(h->dir)) != NULL) {
        char line[NAME_MAX + 100];
        struct stat st;

        // one that has just been removed
        if (fstatat(dirfd(h->dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0)
            continue;
        describe(entry->d_name, &st, line, sizeof line);
        put_string(entry->d_name);
        put_string(line);
        put_attributes(&st);
        count++;
        errno = 0;
    }
    if (!count) {
        if (errno)
            send_result(id, -1);
        else
            send_status(id, END, "End of directory");
        return;
    }
    size_t len = out_len;
    out_len = count_at;
    put32(count);
    out_len = len;
    send();
}

// Changes what the client gave of the attributes of a path, or of fd if that is not AT_FDCWD.
static int set_attributes(int fd, const char *path, int flags, const struct attributes *a)
{
    off_t size = (off_t)a->size;
    int err = 0;

    if ((a->flags & HAS_SIZE) && (fd == AT_FDCWD ? truncate(path, size) : ftruncate(fd, size)) < 0)
        err = errno;
    // before the mode, as a change of owner takes the set-user-id bit away
    if ((a->flags & HAS_OWNER) && fchownat(fd, path, a->uid, a->gid, flags) < 0 && !err)
        err = errno;
    if ((a->flags & HAS_MODE) && fchmodat(fd, path, a->mode & 07777, flags) < 0 && !err)
        err = errno;
    if (a->flags & HAS_TIMES) {
        struct timespec times[2] = { { .tv_sec = a->atime }, { .tv_sec = a->mtime } };

        if (utimensat(fd, path, times, flags) < 0 && !err)
            err = errno;
    }
    errno = err;
    return err ? -1 : 0;
}

// Answers with the whole path of a file, the last part of which need not be there.
static void real_path(uint32_t id, char *path)
{
    char *found = realpath(*path ? path : ".", NULL), *slash = strrchr(path, '/');
    const char *last = slash ? slash + 1 : path;

    if (!found && errno == ENOENT && *last && strcmp(last, ".") && strcmp(last, "..")) {
        struct stat st;

        // a link that leads nowhere is itself what is there
        if (slash)
            *slash = 0;
        found = realpath(!slash ? "." : *path ? path : "/", NULL);
        if (found && (stat(found, &st) < 0 || !S_ISDIR(st.st_mode) || strlen(found) + strlen(last) + 2 > PATH_MAX)) {
            errno = ENOENT;
            free(found);
            found = NULL;
        }
        if (found) {
            char *whole = NULL;

            if (asprintf(&whole, "%s/%s", found[1] ? found : "", last) < 0)
                whole = NULL;
            free(found);
            found = whole;
        }
    }
    if (found)
        send_name(id, found);
    else
        send_result(id, -1);
    free(found);
}

static int rename_new(const char *from, const char *to)
{
    struct stat st;

    // this version of the protocol does not put a file in the place of another
    if (lstat(to, &st) == 0) {
        errno = EEXIST;
        return -1;
    }
    return rename(from, to);
}

static void send_space(uint32_t id, const char *path)
{
    struct statfs st;

    if (statfs(path, &st) < 0) {
        send_result(id, -1);
        return;
    }
    begin(EXTENDED_REPLY, id);
    put64(st.f_bsize);
    put64(st.f_bsize);
    put64(st.f_blocks);
    put64(st.f_bfree);
    put64(st.f_bavail);
    put64(st.f_files);
    put64(st.f_ffree);
    put64(st.f_ffree);
    put64(0);
    put64(st.f_flags & MS_RDONLY ? 1 : 0);
    put64(st.f_namelen);
    send();
}

static void send_link(uint32_t id, const char *path)
{
    char target[PATH_MAX];
    ssize_t n = readlink(path, target, sizeof target - 1);

    if (n < 0) {
        send_result(id, -1);
        return;
    }
    target[n] = 0;
    send_name(id, target);
}

static void send_limits(uint32_t id)
{
    begin(EXTENDED_REPLY, id);
    put64(WRITE_MAX + 1024);
    put64(data_max);
    put64(WRITE_MAX);
    put64(HANDLES);
    send();
}

static void send_version(void)
{
    begin(VERSION, 3);
    for (size_t i = 0; i < EXTENSIONS; i++) {
        put_string(extensions[i].name);
        put_string(extensions[i].version);
    }
    send();
}

static void answer(int type)
{
    // what INIT has here is the client's version, and this server has only one to offer
    uint32_t id = get32(), number = 0;
    const char *shape = type < (int)(sizeof shapes / sizeof shapes[0]) ? shapes[type] : NULL;
    char *path = NULL, *other = NULL;
    struct handle *h = NULL;
    struct attributes a = { 0 };
    uint64_t offset = 0;
    struct stat st;

    if (type == EXTENDED) {
        const char *name = get_string();

        for (size_t i = 0; i < EXTENSIONS; i++) {
            if (!strcmp(name, extensions[i].name)) {
                type = extensions[i].type;
                shape = extensions[i].shape;
            }
        }
    }
    for (const char *part = shape; part && *part; part++) {
        switch (*part) {
        case 's': *(path ? &other : &path) = get_string(); break;
        case 'h': h = get_handle(); break;
        case 'o': offset = get64(); break;
        case 'n': number = get32(); break;
        case 'a': a = get_attributes(); break;
        }
    }
    if (malformed) {
        send_status(id, BAD_MESSAGE, "The request makes no sense");
        return;
    }
    if (!shape) {
        send_status(id, UNSUPPORTED, "Not known here");
        return;
    }
    // one that is not open, for which get_handle() has set errno
    if (shape[0] == 'h' && !h) {
        send_result(id, -1);
        return;
    }

    switch (type) {
    case INIT: send_version(); break;
    case OPEN: open_file(id, path, number, &a); break;
    case CLOSE: send_result(id, close_handle(h)); break;
    case READ: read_file(id, h, offset, number); break;
    case WRITE: write_file(id, h, offset, number); break;
    case LSTAT: send_attributes(id, lstat(path, &st), &st); break;
    case STAT: send_attributes(id, stat(path, &st), &st); break;
    case FSTAT: send_attributes(id, fstat(h->fd, &st), &st); break;
    case SETSTAT: send_result(id, set_attributes(AT_FDCWD, path, 0, &a)); break;
    case FSETSTAT: send_result(id, set_attributes(h->fd, "", PIMIX_AT_EMPTY_PATH, &a)); break;
    case OPENDIR: open_directory(id, path); break;
    case READDIR: read_directory(id, h); break;
    case REMOVE: send_result(id, unlink(path)); break;
    case MKDIR: send_result(id, mkdir(path, a.flags & HAS_MODE ? a.mode & 07777 : 0777)); break;
    case RMDIR: send_result(id, rmdir(path)); break;
    case REALPATH: real_path(id, path); break;
    case RENAME: send_result(id, rename_new(path, other)); break;
    case READLINK: send_link(id, path); break;
    // the target comes first, as in OpenSSH and so in every client, though the draft says otherwise
    case SYMLINK: send_result(id, symlink(path, other)); break;
    case LIMITS: send_limits(id); break;
    case POSIX_RENAME: send_result(id, rename(path, other)); break;
    case HARD_LINK: send_result(id, link(path, other)); break;
    case SPACE: send_space(id, path); break;
    case SYNC: send_result(id, fsync(h->fd)); break;
    // a link has no size to set, and truncate() would change what it leads to
    case SET_LINK:
        a.flags &= ~(uint32_t)HAS_SIZE;
        send_result(id, set_attributes(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, &a));
        break;
    }
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1 || isatty(0)) {
        fprintf(stderr, "usage: sftp-server      which sshd starts for sftp and scp\n");
        return 2;
    }
    // more at a time is quicker, where there is memory for it
    data_max = WRITE_MAX;
    out = malloc(DATA_HEAD + data_max);
    if (!out) {
        data_max = 4096;
        out = malloc(DATA_HEAD + data_max);
    }
    if (!out) {
        perror("sftp-server");
        return 1;
    }
    for (;;) {
        uint8_t head[5];
        // what WRITE has before the data: its id, a handle, an offset and a length
        uint32_t want = 4 + 8 + 8 + 4;

        read_all(head, sizeof head);
        in = head;
        in_end = head + 4;
        unread = get32() - 1;
        if (unread >= MESSAGE_MAX) {
            fprintf(stderr, "sftp-server: what came is not SFTP\n");
            return 1;
        }
        if (head[4] != WRITE)
            want = sizeof request;
        if (want > unread)
            want = unread;
        read_all(request, want);
        unread -= want;
        in = request;
        in_end = request + want;
        malformed = 0;
        answer(head[4]);
        while (unread) {
            uint32_t n = unread < data_max ? unread : (uint32_t)data_max;

            read_all(out, n);
            unread -= n;
        }
    }
}
