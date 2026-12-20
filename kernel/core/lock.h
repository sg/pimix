#ifndef PIMIX_CORE_LOCK_H
#define PIMIX_CORE_LOCK_H

// While a task has preemption disabled no other task runs until it enables preemption again or
// goes to sleep, though interrupts still do; the calls nest, and are declared here and not in
// sched.h so that the allocators can be built and tested on the host.
void preempt_disable(void);
void preempt_enable(void);

#endif
