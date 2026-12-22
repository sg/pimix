#include <stdint.h>

#include "check.h"
#include "core/pmem.h"

// No memory is touched by the allocator, so the region need not exist.
#define BASE  ((uintptr_t)0x11000000)
#define PAGES PMEM_MAX_PAGES

static void *spare;

static int give_spare(void)
{
    if (!spare)
        return 0;
    pmem_free(spare);
    spare = NULL;
    return 1;
}

int main(void)
{
    pmem_init(BASE, PAGES * PMEM_PAGE_SIZE);
    CHECK(pmem_free_pages() == PAGES && pmem_largest_free() == PAGES);

    CHECK(pmem_alloc(0) == NULL);
    CHECK(pmem_alloc((PAGES + 1) * PMEM_PAGE_SIZE) == NULL);

    // a size is rounded up to whole pages, and blocks follow one another from the start
    void *a = pmem_alloc(1), *b = pmem_alloc(PMEM_PAGE_SIZE + 1), *c = pmem_alloc(5 * PMEM_PAGE_SIZE);
    CHECK((uintptr_t)a == BASE);
    CHECK((uintptr_t)b == BASE + PMEM_PAGE_SIZE);
    CHECK((uintptr_t)c == BASE + 3 * PMEM_PAGE_SIZE);
    CHECK(pmem_free_pages() == PAGES - 8);

    // a hole is used again only by something that fits in it
    pmem_free(b);
    CHECK(pmem_free_pages() == PAGES - 6 && pmem_largest_free() == PAGES - 8);
    void *d = pmem_alloc(3 * PMEM_PAGE_SIZE);
    CHECK((uintptr_t)d == BASE + 8 * PMEM_PAGE_SIZE);
    void *e = pmem_alloc(2 * PMEM_PAGE_SIZE);
    CHECK(e == b);

    // an address that does not start a block frees nothing
    size_t before = pmem_free_pages();
    pmem_free((char *)c + PMEM_PAGE_SIZE);
    pmem_free((void *)(BASE - PMEM_PAGE_SIZE));
    pmem_free((void *)(BASE + (uintptr_t)PAGES * PMEM_PAGE_SIZE));
    pmem_free(NULL);
    CHECK(pmem_free_pages() == before);

    // a request for more than the largest run fails even though enough pages are free in all
    pmem_free(a);
    pmem_free(e);
    CHECK(pmem_largest_free() == PAGES - 11);
    CHECK(pmem_alloc((PAGES - 10) * PMEM_PAGE_SIZE) == NULL);
    void *rest = pmem_alloc((PAGES - 11) * PMEM_PAGE_SIZE);
    CHECK((uintptr_t)rest == BASE + 11 * PMEM_PAGE_SIZE);
    CHECK(pmem_largest_free() == 3);

    pmem_free(c);
    pmem_free(d);
    pmem_free(rest);
    CHECK(pmem_free_pages() == PAGES && pmem_largest_free() == PAGES);
    void *whole = pmem_alloc(PAGES * PMEM_PAGE_SIZE);
    CHECK((uintptr_t)whole == BASE && pmem_free_pages() == 0);
    CHECK(pmem_alloc(1) == NULL);
    pmem_free(whole);
    CHECK(pmem_free_pages() == PAGES);

    // from the far end: pages of files go there, clear of what programs are given
    a = pmem_alloc_far(PMEM_PAGE_SIZE, 0);
    b = pmem_alloc_far(2 * PMEM_PAGE_SIZE, 0);
    CHECK((uintptr_t)a == BASE + (PAGES - 1) * PMEM_PAGE_SIZE && (uintptr_t)b == BASE + (PAGES - 3) * PMEM_PAGE_SIZE);
    pmem_free(a);
    CHECK(pmem_alloc(1) == (void *)BASE && pmem_alloc_far(1, 0) == a);
    CHECK(pmem_largest_free() == PAGES - 4);
    pmem_free(a);
    pmem_free(b);
    pmem_free((void *)BASE);
    CHECK(pmem_free_pages() == PAGES);

    // some can be kept back, and what can be given up is, before that is a reason to fail
    spare = pmem_alloc(PMEM_PAGE_SIZE);
    pmem_on_shortage(give_spare);
    a = pmem_alloc_far(PMEM_PAGE_SIZE, PAGES - 1);
    CHECK(a != NULL && spare == NULL && pmem_free_pages() == PAGES - 1);
    CHECK(pmem_alloc_far(PMEM_PAGE_SIZE, PAGES - 1) == NULL);
    pmem_on_shortage(NULL);
    pmem_free(a);

    // a region larger than the allocator's table is cut down to what the table covers
    pmem_init(BASE, (size_t)(PMEM_MAX_PAGES + 10) * PMEM_PAGE_SIZE);
    CHECK(pmem_free_pages() == PMEM_MAX_PAGES);

    return check_result("pmem");
}
