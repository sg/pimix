// Puts Pimix's malloc through random calls against a heap of its size, and checks after them that
// blocks keep what is in them, do not overlap, and are all merged once they are free.

#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Alignas(4096) char room[1 << 20];
static size_t heap_end, limit;

static void *test_sbrk(ptrdiff_t by)
{
    void *old = room + heap_end;

    if (by > 0 && heap_end + (size_t)by > limit)
        return (void *)-1;
    heap_end += (size_t)by;
    return old;
}

#define sbrk test_sbrk
#define malloc pm_malloc
#define free pm_free
#define cfree pm_cfree
#define calloc pm_calloc
#define realloc pm_realloc
#define memalign pm_memalign
#define aligned_alloc pm_aligned_alloc
#define posix_memalign pm_posix_memalign
#define malloc_usable_size pm_malloc_usable_size
#include "../../lib/pimix/malloc.c"

#define CHECK(cond)                                                 \
    do {                                                            \
        if (!(cond)) {                                              \
            printf("FAIL: %s (line %d)\n", #cond, __LINE__);         \
            exit(1);                                                \
        }                                                           \
    } while (0)

#define SLOTS 300
static struct {
    unsigned char *p, value;
    size_t n;
} slots[SLOTS];
static size_t first; // where the heap's first block is

static void check_heap(void)
{
    size_t free_blocks = 0, listed = 0;
    bool used_before = true;

    if (!heap || !heap->last)
        return;
    for (struct block *b = (struct block *)(room + first); b != heap->last; b = after(b)) {
        bool used = b->head & USED;

        CHECK(b < heap->last && size_of(b) >= LEAST && size_of(b) % ALIGN == 0);
        CHECK(!!(b->head & USED_BEFORE) == used_before);
        CHECK(used || used_before); // two free ones in a row would have been merged
        CHECK(used || free_before(after(b)) == b);
        free_blocks += !used && size_of(b) >= LISTED;
        used_before = used;
    }
    CHECK(!!(heap->last->head & USED_BEFORE) == used_before && heap->last->head & USED && size_of(heap->last) == 0);
    for (int i = 0; i < LISTS; i++) {
        CHECK(!!(heap->filled >> i & 1) == !!heap->lists[i]);
        for (struct block *b = heap->lists[i]; b; b = b->next, listed++)
            CHECK(!(b->head & USED) && list_for(size_of(b)) == i && (!b->next || b->next->prev == b));
    }
    CHECK(listed == free_blocks);
}

static void check_slot(int i)
{
    for (size_t k = 0; k < slots[i].n; k++)
        CHECK(slots[i].p[k] == slots[i].value);
}

static size_t some_size(void)
{
    static const size_t most[] = { 8, 40, 40, 200, 1000, 20000 };

    return (size_t)rand() % (most[rand() % 6] + 1);
}

static void random_calls(unsigned seed, size_t size)
{
    srand(seed);
    memset(slots, 0, sizeof slots);
    memset(room, 0xa5, sizeof room);
    heap = NULL;
    heap_end = seed % 9;
    first = (((((uintptr_t)room + heap_end + WORD - 1) & ~(WORD - 1)) + sizeof *heap + WORD + ALIGN - 1) & ~(ALIGN - 1)) - WORD - (uintptr_t)room;
    limit = size;
    for (int step = 0; step < 6000; step++) {
        int i = rand() % SLOTS, what = rand() % 10;
        size_t n = some_size(), old = slots[i].n;
        unsigned char *p = slots[i].p;

        check_slot(i);
        if (what < 4 && p) {
            free(p);
            slots[i].p = NULL, slots[i].n = 0;
            continue;
        }
        errno = 0;
        if (p) {
            unsigned char *made = realloc(p, n ? n : 1);

            n = n ? n : 1;
            if (!made) {
                CHECK(errno == ENOMEM);
                check_slot(i);
                continue;
            }
            for (size_t k = 0; k < old && k < n; k++)
                CHECK(made[k] == slots[i].value);
            p = made;
        } else if (what == 9) {
            size_t align = (size_t)1 << rand() % 10;

            p = memalign(align, n);
            CHECK((uintptr_t)p % align == 0);
        } else if (what == 8) {
            p = calloc(n, 1);
            for (size_t k = 0; p && k < n; k++)
                CHECK(p[k] == 0);
        } else {
            p = malloc(n);
        }
        if (!p) {
            CHECK(errno == ENOMEM);
            continue;
        }
        CHECK((uintptr_t)p % ALIGN == 0 && malloc_usable_size(p) >= n);
        slots[i].p = p, slots[i].n = n, slots[i].value = (unsigned char)rand();
        memset(p, slots[i].value, n);
        if (step % 16 == 0)
            check_heap();
    }
    for (int i = 0; i < SLOTS; i++) {
        check_slot(i);
        free(slots[i].p);
    }
    check_heap();
    CHECK(heap->filled && (heap->filled & (heap->filled - 1)) == 0 && size_of((struct block *)(room + first)) == heap->size);
}

int main(void)
{
    for (unsigned seed = 0; seed < 150; seed++)
        random_calls(seed, seed % 3 == 0 ? 8 * 1024 : seed % 3 == 1 ? 100 * 1024 : sizeof room);
    CHECK(malloc(SIZE_MAX) == NULL && malloc(PTRDIFF_MAX) == NULL && calloc(SIZE_MAX / 2, 3) == NULL);

    // all of a heap can be had again in one piece, and to within the last few bytes of it
    size_t most = heap->size;
    void *all = malloc(most - WORD);
    CHECK(all && malloc_usable_size(all) == most - WORD);
    free(all);

    // memory that something else takes with sbrk is left alone
    limit = sizeof room;
    heap_end = 0, heap = NULL;
    char *a = malloc(100), *other = test_sbrk(50), *b = malloc(100);
    memset(other, 1, 50);
    memset(a, 2, 100);
    memset(b, 3, 100);
    CHECK((uintptr_t)b % ALIGN == 0 && b >= other + 50);
    a = realloc(a, 500);
    CHECK(a[99] == 2 && other[0] == 1 && other[49] == 1 && b[0] == 3);
    free(a);
    free(b);
    puts("malloc: ok");
    return 0;
}
