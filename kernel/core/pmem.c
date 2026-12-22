#include "core/pmem.h"

#include <string.h>

#include "core/lock.h"

static uintptr_t region_base;
static size_t page_count, free_count;
static uint8_t used[(PMEM_MAX_PAGES + 7) / 8];
// the length in pages of the allocation that starts at each page, or 0
static uint16_t run_length[PMEM_MAX_PAGES];

static int is_used(size_t page)
{
    return used[page / 8] & (1u << (page % 8));
}

static void mark(size_t page, size_t count, int in_use)
{
    for (size_t i = page; i < page + count; i++) {
        if (in_use)
            used[i / 8] |= (uint8_t)(1u << (i % 8));
        else
            used[i / 8] &= (uint8_t)~(1u << (i % 8));
    }
}

void pmem_init(uintptr_t base, size_t size)
{
    region_base = base;
    page_count = size / PMEM_PAGE_SIZE;
    if (page_count > PMEM_MAX_PAGES)
        page_count = PMEM_MAX_PAGES;
    free_count = page_count;
    memset(used, 0, sizeof used);
    memset(run_length, 0, sizeof run_length);
}

static int (*shortage)(void);

void pmem_on_shortage(int (*give_up)(void))
{
    shortage = give_up;
}

static void *take(size_t need, int far)
{
    void *result = NULL;

    preempt_disable();
    size_t run = 0;
    for (size_t i = 0; i < page_count; i++) {
        size_t page = far ? page_count - 1 - i : i;

        run = is_used(page) ? 0 : run + 1;
        if (run == need) {
            size_t first = far ? page : page + 1 - need;

            mark(first, need, 1);
            run_length[first] = (uint16_t)need;
            free_count -= need;
            result = (void *)(region_base + first * PMEM_PAGE_SIZE);
            break;
        }
    }
    preempt_enable();
    return result;
}

static void *alloc(size_t size, int far, size_t kept)
{
    size_t need = (size + PMEM_PAGE_SIZE - 1) / PMEM_PAGE_SIZE;
    void *result = NULL;

    if (need == 0 || need > page_count)
        return NULL;
    // what is kept only to save time later is given up, a piece at a time, before the
    // caller is told there is no room
    while (!(free_count >= need + kept && (result = take(need, far))) && shortage && shortage())
        ;
    return result;
}

void *pmem_alloc(size_t size)
{
    return alloc(size, 0, 0);
}

void *pmem_alloc_far(size_t size, size_t kept)
{
    return alloc(size, 1, kept);
}

void pmem_free(void *p)
{
    if (!p)
        return;
    size_t first = ((uintptr_t)p - region_base) / PMEM_PAGE_SIZE;

    preempt_disable();
    // ignoring an address that does not start an allocation keeps a bad free from releasing
    // pages that belong to something else
    if ((uintptr_t)p >= region_base && first < page_count && run_length[first]) {
        mark(first, run_length[first], 0);
        free_count += run_length[first];
        run_length[first] = 0;
    }
    preempt_enable();
}

size_t pmem_free_pages(void)
{
    return free_count;
}

size_t pmem_total_pages(void)
{
    return page_count;
}

size_t pmem_largest_free(void)
{
    size_t run = 0, longest = 0;

    preempt_disable();
    for (size_t page = 0; page < page_count; page++) {
        run = is_used(page) ? 0 : run + 1;
        if (run > longest)
            longest = run;
    }
    preempt_enable();
    return longest;
}
