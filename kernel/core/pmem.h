#ifndef PIMIX_CORE_PMEM_H
#define PIMIX_CORE_PMEM_H

#include <stddef.h>
#include <stdint.h>

#include "board.h"

// The pool is handed out in whole pages, and the records of what is free are kept outside it so
// that allocating and freeing touch nothing in it, since it can be slow memory.
#define PMEM_PAGE_SIZE 4096u
#define PMEM_MAX_PAGES BOARD_POOL_PAGES

void pmem_init(uintptr_t base, size_t size);

// Returns page-aligned contiguous memory, not cleared, or NULL.
void *pmem_alloc(size_t size);
// The same, from the other end of the pool: for pages of files, which stay for longer than most
// programs run and would otherwise be left between them, with no large piece free.
// It fails if fewer than kept pages would be free afterwards.
void *pmem_alloc_far(size_t size, size_t kept);
// Sets what is called when an allocation finds no room: it frees something that can be done
// without and returns 1, or returns 0 when it has nothing more, and the allocation tries again.
void pmem_on_shortage(int (*give_up)(void));
void pmem_free(void *p);

size_t pmem_free_pages(void);
size_t pmem_total_pages(void);
// The longest run of free pages, which is the largest allocation that can succeed.
size_t pmem_largest_free(void);

#endif
