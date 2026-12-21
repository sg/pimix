#ifndef PIMIX_NET_ARCH_CC_H
#define PIMIX_NET_ARCH_CC_H

#include <stdint.h>
#include <sys/time.h>
#include "core/kprintf.h"

#define PACK_STRUCT_BEGIN
#define PACK_STRUCT_STRUCT __attribute__((__packed__))
#define PACK_STRUCT_END
#define PACK_STRUCT_FIELD(x) x

#define LWIP_PLATFORM_ASSERT(x) kpanic("lwip: %s", x)
#define LWIP_PLATFORM_DIAG(x)   do { kprintf x; } while (0)

uint32_t get_rand_32(void);
#define LWIP_RAND() get_rand_32()

void net_lock(void);
void net_unlock(void);
#define LOCK_TCPIP_CORE()   net_lock()
#define UNLOCK_TCPIP_CORE() net_unlock()

#endif
