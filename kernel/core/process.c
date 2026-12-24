#include "core/process.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "board.h"
#include "core/arch.h"
#include "core/elf.h"
#include "core/fault.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/pmem.h"
#include "core/program.h"
#include "fs/procfs.h"
#include "core/signal.h"
#include "core/uaccess.h"
#include "tty/tty.h"

#define PID_MAX         32767
#define EXC_RETURN_TASK 0xfffffffdu
#define XPSR_THUMB      0x01000000u

void user_return(void) __attribute__((noreturn));

// What a file has to start with to be run by the program its first line gives.
#define SCRIPT_LINE_MAX 128

// A program loaded and ready for its first instruction.
struct image {
    uint8_t *block;
    size_t block_size;
    void *text_copy;
    size_t text_size;
    struct program *program;
    uint32_t brk;
    // the user and group the program is to act as, if its file has the bits that say so
    uint8_t set_uid, set_gid;
    uint32_t uid, gid;
    // where the exception frame that starts the program is
    uint32_t sp;
};

// Process 0 stands for the kernel: it is the parent of init and of whatever else a kernel
// task starts.
static struct process process0 = {
    .name = "kernel",
    .all = { &process0.all, &process0.all },
    .children = { &process0.children, &process0.children },
    .sibling = { &process0.sibling, &process0.sibling },
    .child_wait = WAITQ_INIT(process0.child_wait),
};
static struct list all_processes = { &all_processes, &all_processes };
static struct process *init_process;
static int last_pid;

void process_init(void)
{
    list_add_tail(&all_processes, &process0.all);
    process0.fs.umask = 022;
}

struct process *process_current(void)
{
    // before the first task runs, whatever the kernel does is done by process 0
    return current_task && current_task->proc ? current_task->proc : &process0;
}

const struct cred *cred_current(void)
{
    return &process_current()->cred;
}

int process_is_init(const struct process *p)
{
    return p == init_process;
}

void process_each(void (*fn)(struct process *p, void *arg), void *arg)
{
    struct list *at, *next;

    for (at = all_processes.next; at != &all_processes; at = next) {
        next = at->next;
        struct process *p = list_entry(at, struct process, all);

        if (p != &process0)
            fn(p, arg);
    }
}

struct session_check {
    int id;
    int found;
};

static void group_in_session(struct process *p, void *arg)
{
    struct session_check *c = arg;

    // c->id is a group here, and found is set to the session of one of its members; one that
    // has ended is a member until it has been waited for
    if (p->pgid == c->id)
        c->found = p->sid;
}

int process_group_session(int pgid)
{
    struct session_check c = { .id = pgid, .found = -1 };

    process_each(group_in_session, &c);
    return c.found;
}

struct terminal_gain {
    int sid;
    struct tty *tty;
};

static void gain_terminal(struct process *p, void *arg)
{
    struct terminal_gain *g = arg;

    if (p->sid == g->sid)
        p->ctty = g->tty;
}

void process_gain_terminal(struct tty *tty)
{
    struct process *self = process_current();
    struct terminal_gain g = { .sid = self->sid, .tty = tty };

    tty->session = self->sid;
    tty->pgrp = self->pgid;
    process_each(gain_terminal, &g);
}

int process_setpgid(int pid, int pgid)
{
    struct process *self = process_current(), *p = pid ? process_find(pid) : self;

    if (pgid < 0)
        return -EINVAL;
    if (!p || (p != self && p->parent != self))
        return -ESRCH;
    // a session's leader stays in the group it leads, and nothing moves between sessions
    if (p->sid == p->pid || p->sid != self->sid)
        return -EPERM;
    if (!pgid)
        pgid = p->pid;
    if (pgid != p->pid && process_group_session(pgid) != self->sid)
        return -EPERM;
    p->pgid = pgid;
    return 0;
}

int process_getpgid(int pid)
{
    struct process *p = pid ? process_find(pid) : process_current();

    return p ? p->pgid : -ESRCH;
}

static void group_exists(struct process *p, void *arg)
{
    struct session_check *c = arg;

    if (p->pgid == c->id && p->state == PROC_ALIVE)
        c->found = 1;
}

int process_setsid(void)
{
    struct process *self = process_current();
    struct session_check c = { .id = self->pid, .found = 0 };

    // not for a process that leads a group already, others of which would be left behind
    if (self->pgid != self->pid)
        process_each(group_exists, &c);
    else
        c.found = 1;
    if (c.found || self->pid <= 0)
        return -EPERM;
    self->sid = self->pgid = self->pid;
    self->ctty = NULL;
    return self->sid;
}

int process_getsid(int pid)
{
    struct process *p = pid ? process_find(pid) : process_current();

    return p ? p->sid : -ESRCH;
}

static void forget_terminal(struct process *p, void *arg)
{
    if (p->ctty == arg)
        p->ctty = NULL;
}

void process_lose_terminal(struct tty *tty)
{
    int group = tty->pgrp;

    tty->session = 0;
    tty->pgrp = 0;
    process_each(forget_terminal, tty);
    // whatever was in the foreground is told that the terminal has gone
    if (group) {
        signal_send_group(group, PIMIX_SIGHUP);
        signal_send_group(group, PIMIX_SIGCONT);
    }
}

struct fs_context *fs_context(void)
{
    return &process_current()->fs;
}

struct process *process_find(int pid)
{
    struct list *at;

    for (at = all_processes.next; at != &all_processes; at = at->next) {
        struct process *p = list_entry(at, struct process, all);

        if (p->pid == pid)
            return p;
    }
    return NULL;
}

static int pid_alloc(void)
{
    do {
        last_pid = last_pid >= PID_MAX ? 1 : last_pid + 1;
    } while (process_find(last_pid));
    return last_pid;
}

static size_t vector_bytes(const char *const v[], unsigned *count)
{
    size_t bytes = 0;

    *count = 0;
    for (; v && v[*count]; (*count)++)
        bytes += strlen(v[*count]) + 1;
    return bytes;
}

// Copies the strings of v to *strings and their addresses, with a NULL after them, to *slots.
static void vector_copy(const char *const v[], unsigned count, uint32_t **slots, char **strings)
{
    for (unsigned i = 0; i < count; i++) {
        size_t n = strlen(v[i]) + 1;

        memcpy(*strings, v[i], n);
        *(*slots)++ = (uint32_t)*strings;
        *strings += n;
    }
    *(*slots)++ = 0;
}

static uint32_t whole_pages(size_t size)
{
    return (uint32_t)((size + PMEM_PAGE_SIZE - 1) & ~(size_t)(PMEM_PAGE_SIZE - 1));
}

static void image_free(struct image *im)
{
    pmem_free(im->block);
    pmem_free(im->text_copy);
    program_put(im->program);
}

#if PIMIX_MEASURE
#include <stdio.h>

#include "drivers/uart.h"

#define UNTOUCHED 0xa5c3a5c3u

static void measure_start(const struct image *im)
{
    for (uint32_t *at = (uint32_t *)im->brk; at < (uint32_t *)im->sp; at++)
        *at = UNTOUCHED;
}

// Reports, in bytes, a program's data, the most heap and stack it had (its arguments are at
// the top of its stack), and how much of its kernel stack was used.
static void measure_end(const struct process *p)
{
    const uint32_t *at = (const uint32_t *)((p->brk + 3) & ~3u), *end = (const uint32_t *)((uint32_t)p->block + p->block_size);
    char line[96];

    if (!p->task)
        return;
    while (at < end && *at == UNTOUCHED)
        at++;
    snprintf(line, sizeof line, "\x1e%s %u %u %u %u\x1f", p->name, (unsigned)(p->brk_min - (uint32_t)p->block),
             (unsigned)(p->brk - p->brk_min), (unsigned)((uint32_t)end - (uint32_t)at),
             (unsigned)(p->task->stack_size - task_stack_unused(p->task)));
    uart_console_note(line);
}

static void measure_process(struct process *p, void *arg)
{
    (void)arg;
    if (p->block && !p->lender)
        measure_end(p);
}

void process_measure_all(void)
{
    process_each(measure_process, NULL);
    sched_dump();
}
#endif

#define LEFT_FOR_OTHERS (32 * 1024)
#define ALLOWANCE_LEAST 1024

// `memory`, unless it is 0, takes the place of the allowance in the file.
static int image_build(const uint8_t *file, size_t size, const char *const argv[], const char *const envp[],
                       uint32_t memory, struct image *im)
{
    struct elf_layout l;
    unsigned argc, envc;

    memset(im, 0, sizeof *im);
    if (elf_inspect(file, size, &l) != 0)
        return -ENOEXEC;

    if (memory) {
        l.allowance = memory;
        l.least = 0;
    }
    // with less, what the program starts from would not fit above its data
    if (l.allowance && l.allowance < ALLOWANCE_LEAST)
        l.allowance = ALLOWANCE_LEAST;
    if (l.least && l.least < ALLOWANCE_LEAST)
        l.least = ALLOWANCE_LEAST;

    size_t strings = vector_bytes(argv, &argc) + vector_bytes(envp, &envc);
    size_t args = ((strings + 3) & ~(size_t)3) + (argc + envc + 2) * sizeof(uint32_t);
    if (args > PROC_ARGS_MAX)
        return -E2BIG;

    uint32_t allowance = l.allowance ? l.allowance : BOARD_ALLOWANCE;
    uint32_t data_end = (l.data_memsz + 15) & ~15u;
    if (allowance > 0x1000000 || l.data_memsz > 0x1000000)
        return -ENOMEM;
    im->block_size = (data_end + allowance + args + PMEM_PAGE_SIZE - 1) & ~(size_t)(PMEM_PAGE_SIZE - 1);

    // text runs where it lies if that address suits the alignment it was linked for
    uintptr_t text = (uintptr_t)file + l.text_offset;
    if ((text - l.text_vaddr) % (l.text_align ? l.text_align : 1) != 0) {
        im->text_copy = pmem_alloc(l.text_size);
        if (!im->text_copy) {
            process_current()->refused = l.text_size;
            return -ENOMEM;
        }
        im->text_size = l.text_size;
        memcpy(im->text_copy, file + l.text_offset, l.text_size);
        text = (uintptr_t)im->text_copy;
    }

    im->block = pmem_alloc(im->block_size);
    if (l.least && l.least < allowance &&
        (!im->block || pmem_largest_free() * PMEM_PAGE_SIZE < LEFT_FOR_OTHERS)) {
        // a program whose need depends on what it is given to do gets what there is in one
        // piece, less some for whatever is to run beside it
        pmem_free(im->block);
        im->block = NULL;
        size_t wanted = im->block_size;
        size_t least = whole_pages(data_end + l.least + args), most = pmem_largest_free() * PMEM_PAGE_SIZE;

        im->block_size = most > least + LEFT_FOR_OTHERS ? most - LEFT_FOR_OTHERS : least;
        if (im->block_size > wanted)
            im->block_size = wanted;
        if (most >= least)
            im->block = pmem_alloc(im->block_size);
    }
    if (!im->block) {
        process_current()->refused = im->block_size;
        image_free(im);
        return -ENOMEM;
    }
    if (elf_load_data(file, &l, text, im->block) != 0) {
        image_free(im);
        return -ENOEXEC;
    }
    im->brk = (uint32_t)im->block + data_end;

    // from the top of the block down: the strings, the two arrays of pointers to them, and
    // the exception frame from which the program starts
    char *string_at = (char *)im->block + im->block_size - ((strings + 3) & ~(size_t)3);
    uint32_t *slots = (uint32_t *)string_at - (argc + envc + 2);
    uint32_t *frame = (uint32_t *)((uintptr_t)slots & ~(uintptr_t)7) - 8;
    uint32_t *user_argv = slots, *user_envp = slots + argc + 1;

    vector_copy(argv, argc, &slots, &string_at);
    vector_copy(envp, envc, &slots, &string_at);
    memset(frame, 0, 8 * sizeof *frame);
    frame[0] = argc;
    frame[1] = (uint32_t)user_argv;
    frame[2] = (uint32_t)user_envp;
    frame[6] = (text + (l.entry - l.text_vaddr)) & ~1u;
    frame[7] = XPSR_THUMB;
    im->sp = (uint32_t)frame;
#if PIMIX_MEASURE
    measure_start(im);
#endif
    return 0;
}

// Sets which memory the task's program may touch: the process's own, or its parent's for as
// long as it runs in that. The processor is told at once if the task is the one running.
static void memory_protect(const struct process *p, struct task *t)
{
    const struct process *owner = p->lender ? p->lender : p;
    struct mem_span data = { 0, 0 }, text = { 0, 0 };

    if (owner->block)
        data = (struct mem_span){ (uint32_t)owner->block, (uint32_t)owner->block_size };
    if (owner->text_copy)
        text = (struct mem_span){ (uint32_t)owner->text_copy, whole_pages(owner->text_size) };
    else if (owner->program)
        text = (struct mem_span){ (uint32_t)owner->program->bytes, whole_pages(owner->program->size) };

    uint32_t state = irq_save();

    t->user_mem[0] = data;
    t->user_mem[1] = text;
    if (t == current_task)
        mpu_user(t->user_mem);
    irq_restore(state);
}

// Points the task at a program that has yet to run its first instruction.
static void image_install(struct process *p, struct task *t, const struct image *im)
{
    p->block = im->block;
    p->block_size = im->block_size;
    p->text_copy = im->text_copy;
    p->text_size = im->text_size;
    p->program = im->program;
    p->brk_min = p->brk = im->brk;
    if (im->set_uid)
        p->cred.euid = im->uid;
    if (im->set_gid)
        p->cred.egid = im->gid;
    // whoever the program before this one could have gone back to being, this one cannot
    p->cred.suid = p->cred.euid;
    p->cred.sgid = p->cred.egid;

    memset(&t->uregs, 0, sizeof t->uregs);
    // r9 holds the address of the program's data for as long as it runs
    t->uregs.r4_r11[5] = (uint32_t)im->block;
    t->uregs.psp = im->sp;
    t->uregs.exc_return = EXC_RETURN_TASK;
    t->ustack_limit = p->brk;
    memory_protect(p, t);
}

static void set_brk(struct process *p, uint32_t brk)
{
    p->brk = brk;
    // the processor faults the program if its stack pointer goes below this
    p->task->ustack_limit = (brk + 7) & ~7u;
}

// Gives up the memory a process runs in. Its own is freed; one made by vfork() hands its
// parent's back, with the heap as large as the child made it, and wakes the parent.
static void memory_release(struct process *p)
{
    struct process *lender = p->lender;

    if (lender) {
        if (p->brk > lender->brk)
            set_brk(lender, p->brk);
        p->lender = NULL;
        waitq_wake_all(&lender->child_wait);
    } else {
#if PIMIX_MEASURE
        if (p->block)
            measure_end(p);
#endif
        pmem_free(p->block);
        pmem_free(p->text_copy);
        program_put(p->program);
    }
    p->block = NULL;
    p->text_copy = NULL;
    p->program = NULL;
    if (p->task)
        memory_protect(p, p->task);
}

// A copy in kernel memory of the actions spawn() was given, with the paths they refer to
// after them, for the new process to carry out before its program starts.
struct spawn_plan {
    unsigned count;
    struct pimix_spawn_action action[];
};

static void process_start(void *arg)
{
    struct spawn_plan *plan = arg;
    int err = 0;

    preempt_disable();
    for (unsigned i = 0; plan && i < plan->count && !err; i++) {
        const struct pimix_spawn_action *a = &plan->action[i];

        if (a->op == PIMIX_SPAWN_CLOSE) {
            // closing a descriptor that is not open is not an error here
            vfs_close(a->fd);
        } else if (a->op == PIMIX_SPAWN_DUP2) {
            // a descriptor copied onto itself is one the new program is meant to keep
            long got = a->fd == a->newfd ? vfs_fcntl(a->fd, PIMIX_F_SETFD, 0) : vfs_dup2(a->fd, a->newfd);

            if (got < 0)
                err = (int)got;
        } else {
            int fd = vfs_open(a->path, a->oflag, a->mode);

            if (fd >= 0 && fd != a->fd) {
                err = vfs_dup2(fd, a->fd);
                vfs_close(fd);
            } else if (fd < 0) {
                err = fd;
            }
        }
    }
    kfree(plan);
    // only now, so that an action can make a copy of a file that is not otherwise passed on
    fs_context_exec(fs_context());
    if (err < 0)
        process_exit(STATUS_EXITED(127));
    // a signal sent before the program's first instruction is acted on before it too
    if (current_task->signal_due)
        signal_deliver((uint32_t *)current_task->uregs.psp, 0, 0);
    preempt_enable();
    user_return();
}

// Makes the process that will run an image and its task, as a child of the caller.
// Whether what spawn() was asked to change in the new process, besides its files, can be done.
static int check_attr(const struct pimix_spawn_attr *attr)
{
    struct process *self = process_current();

    if ((attr->flags & PIMIX_SPAWN_SETPGROUP) && !(attr->flags & PIMIX_SPAWN_SETSID) && attr->pgroup) {
        if (attr->pgroup < 0)
            return -EINVAL;
        if (process_group_session(attr->pgroup) != self->sid)
            return -EPERM;
    }
    // only the terminal that controls the caller's session can be handed over
    if ((attr->flags & PIMIX_SPAWN_TCSETPGRP) && (!self->ctty || tty_of_fd(attr->tty_fd) != self->ctty))
        return -ENOTTY;
    return 0;
}

static void apply_attr(struct process *p, const struct pimix_spawn_attr *attr)
{
    if (attr->flags & PIMIX_SPAWN_SETSID) {
        p->sid = p->pgid = p->pid;
        p->ctty = NULL;
    } else if (attr->flags & PIMIX_SPAWN_SETPGROUP) {
        p->pgid = attr->pgroup ? attr->pgroup : p->pid;
    }
    if (attr->flags & PIMIX_SPAWN_SETSIGMASK)
        p->sig_blocked = attr->sigmask & ~SIG_FIXED;
    if (attr->flags & PIMIX_SPAWN_SETSIGDEF) {
        for (int sig = 1; sig < PIMIX_NSIG; sig++)
            if (attr->sigdefault & SIG_BIT(sig))
                p->sig_action[sig].handler = PIMIX_SIG_DFL;
    }
    if ((attr->flags & PIMIX_SPAWN_TCSETPGRP) && p->ctty)
        p->ctty->pgrp = p->pgid;
}

static int process_create(const char *name, struct image *im, struct spawn_plan *plan,
                          const struct pimix_spawn_attr *attr)
{
    struct process *p = kzalloc(sizeof *p);

    if (!p)
        return -ENOMEM;
    strncpy(p->name, name, sizeof p->name - 1);
    list_init(&p->children);
    list_init(&p->child_wait.tasks);

    // the new task must not run before it has been given its program
    preempt_disable();
    struct task *t = kthread_create(p->name, process_start, plan, PRIO_USER, KSTACK_SIZE);
    if (!t) {
        preempt_enable();
        kfree(p);
        return -ENOMEM;
    }
    p->cred = process_current()->cred;
    image_install(p, t, im);
    t->proc = p;
    p->task = t;
    p->parent = process_current();
    p->pid = pid_alloc();
    signal_inherit(p, p->parent);
    // a new program starts with the default for every signal its parent handled
    signal_exec(p);
    // what the kernel itself starts has no session to be part of, and leads one
    if (p->parent == &process0)
        p->sid = p->pgid = p->pid;
    fs_context_copy(&p->fs, &p->parent->fs);
    list_add_tail(&p->parent->children, &p->sibling);
    list_add_tail(&all_processes, &p->all);
    int pid = p->pid;
    if (attr)
        apply_attr(p, attr);
    preempt_enable();
    return pid;
}

int process_spawn_image(const char *name, const uint8_t *image, size_t size, const char *const argv[],
                        const char *const envp[])
{
    struct image im;
    int err = image_build(image, size, argv, envp, 0, &im);

    if (err)
        return err;
    int pid = process_create(name, &im, NULL, NULL);
    if (pid < 0)
        image_free(&im);
    return pid;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash ? slash + 1 : path;
}

// Loads the program in the file at path. A file that starts with "#!" is a script, and what
// is loaded is the program its first line gives, with the path of the script as an argument.
static int image_load(const char *path, const char *const argv[], const char *const envp[],
                      uint32_t memory, struct image *im, int depth)
{
    struct vnode *v;
    size_t size = 0;

    process_current()->refused = 0;

    int err = vfs_lookup(path, 1, &v);

    if (err)
        return err;
    if (!S_ISREG(v->mode) || vfs_may(v, VFS_MAY_RUN)) {
        err = S_ISDIR(v->mode) ? -EISDIR : -EACCES;
        vnode_put(v);
        return err;
    }
    uint32_t file_mode = v->mode, file_uid = v->uid, file_gid = v->gid;

    // a file whose bytes are in flash is used where it lies; any other is read into the pool,
    // once for all the processes that run it
    const uint8_t *file = v->ops->map ? v->ops->map(v, &size) : NULL;
    struct program *program = NULL;
    if (!file) {
        err = program_get(v, &program);
        if (err) {
            vnode_put(v);
            return err;
        }
        file = program->bytes;
        size = program->size;
    }
    vnode_put(v);

    if (size >= 2 && file[0] == '#' && file[1] == '!') {
        char line[SCRIPT_LINE_MAX];
        size_t n = size - 2 < sizeof line - 1 ? size - 2 : sizeof line - 1;
        unsigned argc = 0;

        memcpy(line, file + 2, n);
        line[n] = 0;
        program_discard(program);
        if (depth || !strchr(line, '\n'))
            return -ENOEXEC;
        *strchr(line, '\n') = 0;

        // the line holds the interpreter and at most one argument for it
        char *interp = line + strspn(line, " \t");
        char *arg = interp + strcspn(interp, " \t");
        if (*arg) {
            *arg++ = 0;
            arg += strspn(arg, " \t");
            for (char *end = arg + strlen(arg); end > arg && (end[-1] == ' ' || end[-1] == '\t');)
                *--end = 0;
        }
        if (!*interp)
            return -ENOEXEC;

        while (argv && argv[argc])
            argc++;
        const char **args = kmalloc((argc + 4) * sizeof *args);
        unsigned at = 0;
        if (!args)
            return -ENOMEM;
        args[at++] = interp;
        if (*arg)
            args[at++] = arg;
        args[at++] = path;
        for (unsigned i = 1; i < argc; i++)
            args[at++] = argv[i];
        args[at] = NULL;
        err = image_load(interp, args, envp, memory, im, depth + 1);
        kfree(args);
        return err;
    }

    err = image_build(file, size, argv, envp, file_mode & (S_ISUID | S_ISGID) ? 0 : memory, im);
    // Neither a script nor the program that reads it gets its file's user: whoever runs a
    // script can make its reader do anything.
    if (!err && depth == 0) {
        im->set_uid = (file_mode & S_ISUID) != 0;
        im->set_gid = (file_mode & S_ISGID) != 0;
        im->uid = file_uid;
        im->gid = file_gid;
    }
    // the copy of the file is needed from here on only if the program's text runs inside it
    if (err || im->text_copy)
        program_put(program);
    else
        im->program = program;
    return err;
}

int process_spawn(const char *path, const char *const argv[], const char *const envp[],
                  const struct pimix_spawn_action *actions, unsigned count, const struct pimix_spawn_attr *attr)
{
    struct spawn_plan *plan = NULL;
    struct image im;

    if (count > PIMIX_SPAWN_ACTIONS_MAX)
        return -EINVAL;
    if (attr) {
        int err = check_attr(attr);

        if (err)
            return err;
    }
    if (count) {
        size_t paths = 0;

        for (unsigned i = 0; i < count; i++)
            if (actions[i].op == PIMIX_SPAWN_OPEN)
                paths += strlen(actions[i].path) + 1;
        plan = kmalloc(sizeof *plan + count * sizeof plan->action[0] + paths);
        if (!plan)
            return -ENOMEM;

        char *at = (char *)&plan->action[count];
        plan->count = count;
        for (unsigned i = 0; i < count; i++) {
            plan->action[i] = actions[i];
            if (actions[i].op == PIMIX_SPAWN_OPEN) {
                strcpy(at, actions[i].path);
                plan->action[i].path = at;
                at += strlen(at) + 1;
            }
        }
    }

    int err = image_load(path, argv, envp, attr && (attr->flags & PIMIX_SPAWN_MEMORY) ? attr->memory : 0, &im, 0);
    if (!err) {
        err = process_create(base_name(path), &im, plan, attr);
        if (err < 0)
            image_free(&im);
    }
    if (err < 0)
        kfree(plan);
    return err;
}

static void vfork_child_start(void *arg)
{
    (void)arg;
    user_return();
}

int process_vfork(void)
{
    struct task *t = current_task;
    struct process *parent = t->proc;
    uint32_t *frame = (uint32_t *)t->uregs.psp;
    // with the registers of the FPU in it if the program has used that
    size_t frame_size = ((t->uregs.exc_return & 0x10) ? 8 : 26) * sizeof *frame;
    uint32_t saved[26];

    if (!user_writable(frame, frame_size))
        return -EFAULT;
    struct process *p = kzalloc(sizeof *p);
    if (!p)
        return -ENOMEM;
    memcpy(p->name, parent->name, sizeof p->name);
    list_init(&p->children);
    list_init(&p->child_wait.tasks);

    preempt_disable();
    struct task *child = kthread_create(p->name, vfork_child_start, NULL, PRIO_USER, KSTACK_SIZE);
    if (!child) {
        preempt_enable();
        kfree(p);
        return -ENOMEM;
    }
    // The child goes back to the program through the frame this system call left on the
    // stack and then uses the stack as its own, so the parent keeps a copy to put back.
    memcpy(saved, frame, frame_size);
    frame[0] = 0;
    child->uregs = t->uregs;
    child->ustack_limit = t->ustack_limit;
    child->proc = p;
    p->task = child;
    p->lender = parent;
    p->block = parent->block;
    p->block_size = parent->block_size;
    p->brk_min = parent->brk_min;
    p->brk = parent->brk;
    memory_protect(p, child);
    p->parent = parent;
    p->pid = pid_alloc();
    signal_inherit(p, parent);
    p->cred = parent->cred;
    fs_context_copy(&p->fs, &parent->fs);
    list_add_tail(&parent->children, &p->sibling);
    list_add_tail(&all_processes, &p->all);
    int pid = p->pid;

    // the child cannot be reaped by anyone else, so it is still there to look at
    uint32_t state = irq_save();
    while (p->lender)
        waitq_sleep(&parent->child_wait, 0);
    irq_restore(state);
    preempt_enable();

    memcpy(frame, saved, frame_size);
    return pid;
}

int process_exec(const char *path, const char *const argv[], const char *const envp[])
{
    struct task *t = current_task;
    struct process *p = t->proc;
    struct image im;
    // the arguments are in the memory about to be given up, so the new image is complete
    // before anything of the old one goes
    int err = image_load(path, argv, envp, 0, &im, 0);

    if (err)
        return err;
    memset(p->name, 0, sizeof p->name);
    strncpy(p->name, base_name(path), sizeof p->name - 1);
    memory_release(p);
    image_install(p, t, &im);
    fs_context_exec(&p->fs);
    signal_exec(p);
    return 0;
}

int process_make_init(int pid)
{
    struct process *p;

    preempt_disable();
    p = process_find(pid);
    if (p)
        init_process = p;
    preempt_enable();
    return p ? 0 : -ESRCH;
}

void process_exit(int status)
{
    struct task *t = current_task;
    struct process *p = t->proc;
    struct process *init = init_process;

    if (!p)
        kpanic("process_exit() in a task that has no process");
    if (p == init)
        kpanic("init ended with status %#x", (unsigned)status);

    preempt_disable();
    signal_release(p);
    // a session's terminal goes with the process that leads it
    if (p->ctty && p->sid == p->pid && p->ctty->session == p->sid)
        process_lose_terminal(p->ctty);
    fs_context_release(&p->fs);
    memory_release(p);

    // children that outlive their parent are waited for by init
    struct process *heir = init ? init : &process0;
    while (!list_empty(&p->children)) {
        struct process *child = list_entry(p->children.next, struct process, sibling);

        list_del(&child->sibling);
        child->parent = heir;
        list_add_tail(&heir->children, &child->sibling);
    }
    waitq_wake_all(&heir->child_wait);

    p->state = PROC_ZOMBIE;
    p->exit_status = status;
    p->ticks = t->run_ticks;
    p->task = NULL;
    waitq_wake_all(&p->parent->child_wait);
    signal_send(p->parent, PIMIX_SIGCHLD);

    // the process structure may be freed by the parent before this task is
    t->proc = NULL;
    t->name = "exited";
    kthread_exit();
}

int process_wait(int pid, int *status, int options)
{
    struct process *self = process_current();
    int result;

    preempt_disable();
    for (;;) {
        struct process *found = NULL;
        struct list *at;
        int candidates = 0, report = 0;

        for (at = self->children.next; at != &self->children; at = at->next) {
            struct process *child = list_entry(at, struct process, sibling);

            // a process by its id, any at all, any of the caller's group, or any of a group
            if (pid > 0 ? child->pid != pid : pid == 0 ? child->pgid != self->pgid : pid < -1 && child->pgid != -pid)
                continue;
            candidates++;
            if (child->state == PROC_ZOMBIE) {
                report = child->exit_status;
            } else if (child->stopped && !child->stop_reported && (options & PIMIX_WUNTRACED)) {
                report = STATUS_STOPPED(child->stopped);
            } else if (child->continued && (options & PIMIX_WCONTINUED)) {
                report = STATUS_CONTINUED;
            } else {
                continue;
            }
            found = child;
            break;
        }
        if (found) {
            result = found->pid;
            if (status)
                *status = report;
            if (found->state == PROC_ZOMBIE) {
                self->child_ticks += found->ticks + found->child_ticks;
                list_del(&found->sibling);
                list_del(&found->all);
                kfree(found);
            } else if (report == STATUS_CONTINUED) {
                found->continued = 0;
            } else {
                found->stop_reported = 1;
            }
            break;
        }
        if (!candidates) {
            result = -ECHILD;
            break;
        }
        if (options & PIMIX_WNOHANG) {
            result = 0;
            break;
        }
        uint32_t state = irq_save();
        int woken = waitq_sleep_signal(&self->child_wait, 0);
        irq_restore(state);
        if (woken == -EINTR) {
            result = -EINTR;
            break;
        }
    }
    preempt_enable();
    return result;
}

void process_show(struct proc_text *t)
{
    struct list *at;

    proc_printf(t, "pid ppid pgid sid state tty kb ticks uid name\n");
    for (at = all_processes.next; at != &all_processes; at = at->next) {
        const struct process *p = list_entry(at, struct process, all);
        // a process that has borrowed its parent's memory has none of its own to show
        unsigned kb = p->lender ? 0 : (unsigned)(p->block_size / 1024);
        char state = p->state == PROC_ZOMBIE ? 'Z' : p->stopped ? 'T' : p->task && p->task->state == TASK_READY ? 'R' : 'S';

        if (p == &process0)
            continue;
        proc_printf(t, "%d %d %d %d %c %s %u %u %u %s\n", p->pid, p->parent ? p->parent->pid : 0, p->pgid, p->sid, state,
                    p->ctty && p->ctty->name[0] ? p->ctty->name : "-", kb,
                    (unsigned)(p->task ? p->task->run_ticks : p->ticks), (unsigned)p->cred.euid, p->name);
    }
}

void process_times(struct pimix_tms *tms)
{
    tms->self = current_task->run_ticks;
    tms->children = process_current()->child_ticks;
}

uint32_t process_brk(uint32_t addr)
{
    struct task *t = current_task;
    struct process *p = t->proc;

    if (addr >= p->brk_min && addr <= t->uregs.psp && t->uregs.psp - addr >= PROC_STACK_GAP)
        set_brk(p, addr);
    return p->brk;
}

// Runs in thread mode for a program that has just faulted; the handler left the details in
// the process.
void user_fault_entry(uint32_t *frame)
{
    struct process *p = current_task->proc;
    const struct fault_note *f = &p->fault;
    int sig = PIMIX_SIGILL;

    (void)frame;
    if (f->exception == 4 || (f->cfsr & (1u << 20)))
        sig = PIMIX_SIGSEGV;
    else if (f->exception == 5 || (f->cfsr & (1u << 24)))
        sig = PIMIX_SIGBUS;
    else if (f->cfsr & (1u << 25))
        sig = PIMIX_SIGFPE;

    preempt_disable();
    // a program that handles the signal is not reported; it gets to say what happened itself.
    // One whose stack is what failed has nowhere to run a handler.
    if (p->sig_action[sig].handler > PIMIX_SIG_IGN && !(p->sig_blocked & SIG_BIT(sig)) && !(f->cfsr & (1u << 20)) &&
        user_writable((void *)current_task->uregs.psp, 32)) {
        signal_fault(sig);
        preempt_enable();
        user_return();
    }
    kprintf("pid %d (%s) killed: ", p->pid, p->name);
    fault_print_cause(f->exception, f->cfsr);
    kprintf(", pc %08lx", (unsigned long)f->pc);
    if (f->has_address)
        kprintf(", address %08lx", (unsigned long)f->address);
    kprintf("\n");
    process_exit(STATUS_SIGNALED(sig));
}

// Runs in thread mode for a program that was about to go on when a signal was waiting.
void user_signal_entry(uint32_t *frame)
{
    preempt_disable();
    signal_deliver(frame, 0, 0);
    preempt_enable();
    user_return();
}

