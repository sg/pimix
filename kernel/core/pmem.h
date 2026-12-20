#ifndef PIMIX_CORE_PMEM_H
#define PIMIX_CORE_PMEM_H

#include <stddef.h>
#include <stdint.h>

// PSRAM is handed out in whole pages, and the records of what is free are kept in SRAM so that
// allocating and freeing touch nothing in PSRAM.
#define PMEM_PAGE_SIZE 4096u
#define PMEM_MAX_PAGES 2048u

void pmem_init(uintptr_t base, size_t size);

// Returns page-aligned contiguous memory, not cleared, or NULL.
void *pmem_alloc(size_t size);
void pmem_free(void *p);

size_t pmem_free_pages(void);
size_t pmem_total_pages(void);
// The longest run of free pages, which is the largest allocation that can succeed.
size_t pmem_largest_free(void);

#endif
