#include "core/program.h"

#include <errno.h>

#include "core/kmem.h"
#include "core/pmem.h"
#include "core/process.h"
#include "fs/procfs.h"

#define PROGRAMS_MAX 16
// how much of what no process is running is kept for the next run
#define IDLE_MAX (1024u * 1024u)

static struct program *programs[PROGRAMS_MAX];
static uint32_t runs;
// counts the writes to any file, so that a read that slept can tell that there was one
static uint32_t changes;

static void unlist(unsigned i)
{
    struct program *p = programs[i];

    programs[i] = NULL;
    p->listed = 0;
    if (!p->users) {
        pmem_free(p->bytes);
        kfree(p);
    }
}

// The program that has gone longest without being run, of those no process is running, or
// -1 if every one is in use.
static int oldest_idle(void)
{
    int oldest = -1;

    for (unsigned i = 0; i < PROGRAMS_MAX; i++) {
        if (programs[i] && !programs[i]->users && (oldest < 0 || programs[i]->last < programs[oldest]->last))
            oldest = (int)i;
    }
    return oldest;
}

static int give_one_up(void)
{
    int oldest = oldest_idle();

    if (oldest < 0)
        return 0;
    unlist((unsigned)oldest);
    return 1;
}

static int find(uint32_t dev, uint32_t ino)
{
    for (unsigned i = 0; i < PROGRAMS_MAX; i++) {
        if (programs[i] && programs[i]->dev == dev && programs[i]->ino == ino)
            return (int)i;
    }
    return -1;
}

static int same_as_read(const struct program *p, const struct vnode *v)
{
    return p->size == v->size && p->mtime == v->mtime && p->ctime == v->ctime;
}

int program_get(struct vnode *v, struct program **out)
{
    int at = find(v->mount->dev, v->ino);
    uint32_t changes_before = changes;
    struct program *p;
    long got;

    if (at >= 0 && same_as_read(programs[at], v)) {
        p = programs[at];
        p->users++;
        p->last = ++runs;
        *out = p;
        return 0;
    }
    if (at >= 0)
        unlist((unsigned)at);

    p = kzalloc(sizeof *p);
    if (!p)
        return -ENOMEM;
    p->dev = v->mount->dev;
    p->ino = v->ino;
    p->size = (size_t)v->size;
    p->mtime = v->mtime;
    p->ctime = v->ctime;
    p->users = 1;
    p->bytes = pmem_alloc(p->size ? p->size : 1);
    if (!p->bytes)
        process_current()->refused = p->size;
    got = p->bytes ? vfs_read_whole(v, p->bytes, p->size) : -ENOMEM;
    if (got != (long)p->size) {
        pmem_free(p->bytes);
        kfree(p);
        return got < 0 ? (int)got : -EIO;
    }
    // The read slept: a file may have been written in that time, or this one read by another
    // process too, and in either case this copy is for this run alone.
    if (changes == changes_before && find(p->dev, p->ino) < 0) {
        for (int tries = 0; tries < 2 && !p->listed; tries++) {
            for (unsigned i = 0; i < PROGRAMS_MAX && !p->listed; i++) {
                if (!programs[i]) {
                    programs[i] = p;
                    p->listed = 1;
                    p->last = ++runs;
                }
            }
            if (!p->listed && !give_one_up())
                break;
        }
    }
    *out = p;
    return 0;
}

void program_put(struct program *p)
{
    size_t idle;

    if (!p || --p->users)
        return;
    if (!p->listed) {
        pmem_free(p->bytes);
        kfree(p);
        return;
    }
    idle = program_idle_bytes();
    while (idle > IDLE_MAX) {
        int oldest = oldest_idle();

        idle -= programs[oldest]->size;
        unlist((unsigned)oldest);
    }
}

size_t program_idle_bytes(void)
{
    size_t idle = 0;

    for (unsigned i = 0; i < PROGRAMS_MAX; i++) {
        if (programs[i] && !programs[i]->users)
            idle += programs[i]->size;
    }
    return idle;
}

void program_discard(struct program *p)
{
    int at = p ? find(p->dev, p->ino) : -1;

    if (at >= 0 && programs[at] == p) {
        programs[at] = NULL;
        p->listed = 0;
    }
    program_put(p);
}

// A file that is written is no longer what was read; processes running the old copy keep it.
static void file_changed(struct vnode *v)
{
    int at = find(v->mount->dev, v->ino);

    changes++;
    if (at >= 0)
        unlist((unsigned)at);
}

static void show_programs(struct proc_text *t)
{
    proc_printf(t, "device inode bytes processes\n");
    for (unsigned i = 0; i < PROGRAMS_MAX; i++) {
        const struct program *p = programs[i];

        if (p)
            proc_printf(t, "%u %u %u %u\n", (unsigned)p->dev, (unsigned)p->ino, (unsigned)p->size, p->users);
    }
}

// Nothing of a file system that is gone will be asked for again.
static void unmounted(uint32_t dev)
{
    for (unsigned i = 0; i < PROGRAMS_MAX; i++) {
        if (programs[i] && programs[i]->dev == dev)
            unlist(i);
    }
}

static const struct vfs_watcher watcher = { .changing = file_changed, .unmounted = unmounted };

void program_init(void)
{
    pmem_on_shortage(give_one_up);
    vfs_watch(&watcher);
    proc_add("programs", show_programs);
}
