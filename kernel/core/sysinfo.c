#include "core/sysinfo.h"

#include "block/bcache.h"
#include "core/banner.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/pmem.h"
#include "core/process.h"
#include "core/program.h"
#include "fs/procfs.h"

static void show_meminfo(struct proc_text *t)
{
    unsigned page_kb = PMEM_PAGE_SIZE / 1024;

    // the pool, which programs and files in memory are given in pages
    proc_printf(t, "MemTotal: %u kB\n", (unsigned)pmem_total_pages() * page_kb);
    proc_printf(t, "MemFree: %u kB\n", (unsigned)pmem_free_pages() * page_kb);
    proc_printf(t, "MemLargest: %u kB\n", (unsigned)pmem_largest_free() * page_kb);
    // what the process reading this was refused when it last tried to start a program
    if (process_current()->refused)
        proc_printf(t, "MemWanted: %u kB\n", (unsigned)(process_current()->refused + 1023) / 1024);
    // of what is in use: the cache of the SD card, and programs kept in case they are run again
    proc_printf(t, "Cached: %u kB\n", (unsigned)(BCACHE_PIECES * BCACHE_PIECE_SECTORS * 512u / 1024));
    proc_printf(t, "Programs: %u kB\n", (unsigned)(program_idle_bytes() / 1024));
    // SRAM, which the kernel keeps its own records in
    proc_printf(t, "KernelTotal: %u kB\n", (unsigned)(kmem_total() / 1024));
    proc_printf(t, "KernelFree: %u kB\n", (unsigned)(kmem_free() / 1024));
}

static void show_kmsg(struct proc_text *t)
{
    uint32_t pos = 0;
    char piece[128];
    size_t n;

    while ((n = klog_read(&pos, piece, sizeof piece)) > 0)
        proc_printf(t, "%.*s", (int)n, piece);
}

static void show_uptime(struct proc_text *t)
{
    uint64_t us = ktime_monotonic_us();

    proc_printf(t, "%u.%02u\n", (unsigned)(us / 1000000), (unsigned)(us / 10000 % 100));
}

static void show_version(struct proc_text *t)
{
    proc_printf(t, "Pimix %s %s\n", PIMIX_VERSION, __DATE__);
}

void sysinfo_init(void)
{
    proc_add("processes", process_show);
    proc_add("meminfo", show_meminfo);
    proc_add("kmsg", show_kmsg);
    proc_add("uptime", show_uptime);
    proc_add("version", show_version);
}
