#include "core/banner.h"
#include "core/fault.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/memmap.h"
#include "core/pmem.h"
#include "core/sched.h"
#include "drivers/uart.h"
#include "hardware/psram.h"

int main(void)
{
    uart_console_init();
    fault_init();
    banner_print("");

    kmem_init();
    pmem_init(PSRAM_BASE, psram_get_size());
    kprintf("sram: %u KB for the kernel heap\n", (unsigned)(kmem_total() / 1024));

    sched_init();
    sched_start();
}
