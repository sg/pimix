#include "core/process.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "core/arch.h"
#include "core/elf.h"
#include "core/fault.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/pmem.h"
#include "core/uaccess.h"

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
    void *file_copy;
    uint32_t brk;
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

struct fs_context *fs_context(void)
{
    return &process_current()->fs;
}

static struct process *process_find(int pid)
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

static void image_free(struct image *im)
{
    pmem_free(im->block);
    pmem_free(im->text_copy);
    pmem_free(im->file_copy);
}

static int image_build(const uint8_t *file, size_t size, const char *const argv[], const char *const envp[],
                       struct image *im)
{
    struct elf_layout l;
    unsigned argc, envc;

    memset(im, 0, sizeof *im);
    if (elf_inspect(file, size, &l) != 0)
        return -ENOEXEC;

    size_t strings = vector_bytes(argv, &argc) + vector_bytes(envp, &envc);
    size_t args = ((strings + 3) & ~(size_t)3) + (argc + envc + 2) * sizeof(uint32_t);
    if (args > PROC_ARGS_MAX)
        return -E2BIG;

    uint32_t allowance = l.allowance ? l.allowance : PROC_ALLOWANCE;
    uint32_t data_end = (l.data_memsz + 15) & ~15u;
    if (allowance > 0x1000000 || l.data_memsz > 0x1000000)
        return -ENOMEM;
    im->block_size = (data_end + allowance + args + PMEM_PAGE_SIZE - 1) & ~(size_t)(PMEM_PAGE_SIZE - 1);

    // text runs where it lies if that address suits the alignment it was linked for
    uintptr_t text = (uintptr_t)file + l.text_offset;
    if ((text - l.text_vaddr) % (l.text_align ? l.text_align : 1) != 0) {
        im->text_copy = pmem_alloc(l.text_size);
        if (!im->text_copy)
            return -ENOMEM;
        memcpy(im->text_copy, file + l.text_offset, l.text_size);
        text = (uintptr_t)im->text_copy;
    }

    im->block = pmem_alloc(im->block_size);
    if (!im->block) {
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
    return 0;
}

// Points the task at a program that has yet to run its first instruction.
static void image_install(struct process *p, struct task *t, const struct image *im)
{
    p->block = im->block;
    p->block_size = im->block_size;
    p->text_copy = im->text_copy;
    p->file_copy = im->file_copy;
    p->brk_min = p->brk = im->brk;

    memset(&t->uregs, 0, sizeof t->uregs);
    // r9 holds the address of the program's data for as long as it runs
    t->uregs.r4_r11[5] = (uint32_t)im->block;
    t->uregs.psp = im->sp;
    t->uregs.exc_return = EXC_RETURN_TASK;
    t->ustack_limit = p->brk;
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
        pmem_free(p->block);
        pmem_free(p->text_copy);
        pmem_free(p->file_copy);
    }
    p->block = NULL;
    p->text_copy = NULL;
    p->file_copy = NULL;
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
    preempt_enable();
    if (err < 0)
        process_exit(STATUS_EXITED(127));
    user_return();
}

// Makes the process that will run an image and its task, as a child of the caller.
static int process_create(const char *name, struct image *im, struct spawn_plan *plan)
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
    image_install(p, t, im);
    t->proc = p;
    p->task = t;
    p->parent = process_current();
    p->pid = pid_alloc();
    p->sig_ignored = p->parent->sig_ignored;
    fs_context_copy(&p->fs, &p->parent->fs);
    list_add_tail(&p->parent->children, &p->sibling);
    list_add_tail(&all_processes, &p->all);
    int pid = p->pid;
    preempt_enable();
    return pid;
}

int process_spawn_image(const char *name, const uint8_t *image, size_t size, const char *const argv[],
                        const char *const envp[])
{
    struct image im;
    int err = image_build(image, size, argv, envp, &im);

    if (err)
        return err;
    int pid = process_create(name, &im, NULL);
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
static int image_load(const char *path, const char *const argv[], const char *const envp[], struct image *im,
                      int depth)
{
    struct vnode *v;
    size_t size = 0;
    int err = vfs_lookup(path, 1, &v);

    if (err)
        return err;
    if (!S_ISREG(v->mode) || !(v->mode & 0111)) {
        err = S_ISDIR(v->mode) ? -EISDIR : -EACCES;
        vnode_put(v);
        return err;
    }

    // a file whose bytes are in flash is used where it lies; any other is read into PSRAM
    const uint8_t *file = v->ops->map ? v->ops->map(v, &size) : NULL;
    void *copy = NULL;
    if (!file) {
        size = (size_t)v->size;
        copy = pmem_alloc(size ? size : 1);
        long got = copy ? vfs_read_whole(v, copy, size) : -ENOMEM;

        if (got != (long)size) {
            pmem_free(copy);
            vnode_put(v);
            return got < 0 ? (int)got : -EIO;
        }
        file = copy;
    }
    vnode_put(v);

    if (size >= 2 && file[0] == '#' && file[1] == '!') {
        char line[SCRIPT_LINE_MAX];
        size_t n = size - 2 < sizeof line - 1 ? size - 2 : sizeof line - 1;
        unsigned argc = 0;

        memcpy(line, file + 2, n);
        line[n] = 0;
        pmem_free(copy);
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
        err = image_load(interp, args, envp, im, depth + 1);
        kfree(args);
        return err;
    }

    err = image_build(file, size, argv, envp, im);
    // the copy of the file is needed from here on only if the program's text runs inside it
    if (err || im->text_copy)
        pmem_free(copy);
    else
        im->file_copy = copy;
    return err;
}

int process_spawn(const char *path, const char *const argv[], const char *const envp[],
                  const struct pimix_spawn_action *actions, unsigned count)
{
    struct spawn_plan *plan = NULL;
    struct image im;

    if (count > PIMIX_SPAWN_ACTIONS_MAX)
        return -EINVAL;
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

    int err = image_load(path, argv, envp, &im, 0);
    if (!err) {
        err = process_create(base_name(path), &im, plan);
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
    p->parent = parent;
    p->pid = pid_alloc();
    p->sig_ignored = parent->sig_ignored;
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
    int err = image_load(path, argv, envp, &im, 0);

    if (err)
        return err;
    memset(p->name, 0, sizeof p->name);
    strncpy(p->name, base_name(path), sizeof p->name - 1);
    memory_release(p);
    image_install(p, t, &im);
    fs_context_exec(&p->fs);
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
        struct process *zombie = NULL;
        struct list *at;
        int candidates = 0;

        for (at = self->children.next; at != &self->children; at = at->next) {
            struct process *child = list_entry(at, struct process, sibling);

            if (pid > 0 && child->pid != pid)
                continue;
            candidates++;
            if (child->state == PROC_ZOMBIE) {
                zombie = child;
                break;
            }
        }
        if (zombie) {
            result = zombie->pid;
            if (status)
                *status = zombie->exit_status;
            self->child_ticks += zombie->ticks + zombie->child_ticks;
            list_del(&zombie->sibling);
            list_del(&zombie->all);
            kfree(zombie);
            break;
        }
        if (!candidates) {
            result = -ECHILD;
            break;
        }
        if (options & WNOHANG) {
            result = 0;
            break;
        }
        uint32_t state = irq_save();
        waitq_sleep(&self->child_wait, 0);
        irq_restore(state);
    }
    preempt_enable();
    return result;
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
    int sig = SIGILL;

    (void)frame;
    if (f->exception == 4 || (f->cfsr & (1u << 20)))
        sig = SIGSEGV;
    else if (f->exception == 5 || (f->cfsr & (1u << 24)))
        sig = SIGBUS;
    else if (f->cfsr & (1u << 25))
        sig = SIGFPE;

    kprintf("pid %d (%s) killed: ", p->pid, p->name);
    fault_print_cause(f->exception, f->cfsr);
    kprintf(", pc %08lx", (unsigned long)f->pc);
    if (f->has_address)
        kprintf(", address %08lx", (unsigned long)f->address);
    kprintf("\n");
    process_exit(STATUS_SIGNALED(sig));
}
