#ifndef PIMIX_NET_NET_H
#define PIMIX_NET_NET_H

// The one lock that guards lwIP and the radio's driver. The task that holds it may take it
// again, and may sleep while it holds it.
void net_lock(void);
void net_unlock(void);
int net_locked(void);

// Starts lwIP and the task that brings the radio up.
void net_init(void);

#endif
