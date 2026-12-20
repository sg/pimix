#ifndef PIMIX_CORE_TASK_OFFSETS_H
#define PIMIX_CORE_TASK_OFFSETS_H

// Where the assembly code finds fields of struct task; sched.c checks them against the
// structure.
#define TASK_UREGS        112
#define TASK_KSTACK_TOP   216
#define TASK_KSTACK_LIMIT 220
#define TASK_USTACK_LIMIT 224
#define TASK_SIGNAL_DUE   228

#endif
