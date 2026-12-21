#ifndef PIMIX_NET_ARCH_SYS_ARCH_H
#define PIMIX_NET_ARCH_SYS_ARCH_H

#include <stdint.h>
#include "core/sched.h"

// What lwIP waits with, made from the kernel's own wait queues.

struct sys_sem {
    struct waitq wait;
    uint16_t count;
    uint8_t valid;
};
typedef struct sys_sem sys_sem_t;
#define sys_sem_valid(s)       ((s)->valid)
#define sys_sem_set_invalid(s) ((s)->valid = 0)

struct sys_mutex {
    struct mutex lock;
    uint8_t valid;
};
typedef struct sys_mutex sys_mutex_t;
#define sys_mutex_valid(m)       ((m)->valid)
#define sys_mutex_set_invalid(m) ((m)->valid = 0)

struct sys_mbox {
    struct waitq readers;
    struct waitq writers;
    void **slot;
    uint16_t size;
    uint16_t head;
    uint16_t used;
};
typedef struct sys_mbox sys_mbox_t;
#define sys_mbox_valid(m)       ((m)->slot != NULL)
#define sys_mbox_set_invalid(m) ((m)->slot = NULL)

typedef struct task *sys_thread_t;
typedef uint32_t sys_prot_t;

#endif
