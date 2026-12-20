#include "core/process.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>

#include "core/arch.h"
#include "core/elf.h"
#include "core/fault.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/pmem.h"

#define PID_MAX         32767
#define EXC_RETURN_TASK 0xfffffffdu
#define XPSR_THUMB      0x01000000u

void user_return(void) __attribute__((noreturn));

// A program loaded and ready for its first instruction.
struct image {
    uint8_t *block;
    size_t block_size;
    void *text_copy;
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
}

struct process *process_current(void)
{
    return current_task->proc ? current_task->proc : &process0;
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
    p->brk_min = p->brk = im->brk;

    memset(&t->uregs, 0, sizeof t->uregs);
    // r9 holds the address of the program's data for as long as it runs
    t->uregs.r4_r11[5] = (uint32_t)im->block;
    t->uregs.psp = im->sp;
    t->uregs.exc_return = EXC_RETURN_TASK;
    t->ustack_limit = p->brk;
}

static void process_start(void *arg)
{
    (void)arg;
    user_return();
}

int process_spawn_image(const char *name, const uint8_t *image, size_t size, const char *const argv[],
                        const char *const envp[])
{
    struct image im;
    int err = image_build(image, size, argv, envp, &im);

    if (err)
        return err;

    struct process *p = kzalloc(sizeof *p);
    if (!p) {
        image_free(&im);
        return -ENOMEM;
    }
    strncpy(p->name, name, sizeof p->name - 1);
    list_init(&p->children);
    list_init(&p->child_wait.tasks);

    // the new task must not run before it has been given its program
    preempt_disable();
    struct task *t = kthread_create(p->name, process_start, NULL, PRIO_USER, KSTACK_SIZE);
    if (!t) {
        preempt_enable();
        image_free(&im);
        kfree(p);
        return -ENOMEM;
    }
    image_install(p, t, &im);
    t->proc = p;
    p->task = t;
    p->parent = process_current();
    p->pid = pid_alloc();
    list_add_tail(&p->parent->children, &p->sibling);
    list_add_tail(&all_processes, &p->all);
    int pid = p->pid;
    preempt_enable();
    return pid;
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
    pmem_free(p->block);
    pmem_free(p->text_copy);
    p->block = NULL;
    p->text_copy = NULL;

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

uint32_t process_brk(uint32_t addr)
{
    struct task *t = current_task;
    struct process *p = t->proc;

    if (addr >= p->brk_min && addr <= t->uregs.psp && t->uregs.psp - addr >= PROC_STACK_GAP) {
        p->brk = addr;
        // the processor faults the program if its stack pointer goes below this
        t->ustack_limit = (addr + 7) & ~7u;
    }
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
