// malloc and the functions that go with it, in place of picolibc's, which looks through all the
// free blocks in turn. Here free blocks are on lists by size and are merged with their
// neighbours at once, so that a call takes about as long however many blocks there are.

#include <errno.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// A block begins with a word that has its size and flags, and the memory given out follows. A
// free one has its places on a list there, and its size again in its last word, where the block
// after it finds it.
struct block {
    size_t head;
    struct block *next, *prev;
};

#define WORD sizeof(size_t)
#define ALIGN (2 * WORD)
#define LEAST (2 * WORD)
// A free block smaller than this has no room for its places on a list, so it is on none, and is of
// use again once a neighbour is free. Most words that a shell handles take one.
#define LISTED (4 * WORD)
#define USED ((size_t)1)
#define USED_BEFORE ((size_t)2) // the block before this one is in use
#define FLAGS (USED | USED_BEFORE)

// The first lists are for one size each, and the rest for two to each doubling of it.
#define LISTS 32
#define EXACT 6
// how many blocks are tried of the list for a size, when there are larger ones to cut
#define TRIES 4

// This is at the start of the heap, as in the data of every program it would come to a page more
// for some of those that a board with little memory has the most of.
static struct {
    struct block *lists[LISTS];
    uint32_t filled; // which lists have blocks
    // a head with no block, after the last one, which is always in use
    struct block *last;
    size_t size;
} *heap;

static size_t size_of(const struct block *b)
{
    return b->head & ~FLAGS;
}

static struct block *at(struct block *b, size_t offset)
{
    return (struct block *)((char *)b + offset);
}

static struct block *after(struct block *b)
{
    return at(b, size_of(b));
}

static void *memory(struct block *b)
{
    return (char *)b + WORD;
}

static struct block *free_before(struct block *b)
{
    return (struct block *)((char *)b - ((size_t *)b)[-1]);
}

static int list_for(size_t size)
{
    uint32_t units = (uint32_t)(size / ALIGN);
    int doubling, list;

    if (units < EXACT + 2)
        return (int)units - 2;
    doubling = 31 - __builtin_clz(units);
    list = EXACT + 2 * (doubling - 3) + (int)(units >> (doubling - 1) & 1);
    return list < LISTS ? list : LISTS - 1;
}

static void put_on_list(struct block *b, size_t size)
{
    int list;

    b->head = size | USED_BEFORE;
    ((size_t *)at(b, size))[-1] = size;
    at(b, size)->head &= ~USED_BEFORE;
    if (size < LISTED)
        return;
    list = list_for(size);
    b->prev = NULL;
    b->next = heap->lists[list];
    if (b->next)
        b->next->prev = b;
    heap->lists[list] = b;
    heap->filled |= (uint32_t)1 << list;
}

static void take_off_list(struct block *b)
{
    int list;

    if (size_of(b) < LISTED)
        return;
    list = list_for(size_of(b));
    if (b->next)
        b->next->prev = b->prev;
    if (b->prev)
        b->prev->next = b->next;
    else if (!(heap->lists[list] = b->next))
        heap->filled &= ~((uint32_t)1 << list);
}

// Frees a block that is on no list, and returns the one it is part of from then on.
static struct block *release(struct block *b)
{
    size_t size = size_of(b);
    struct block *next = at(b, size);

    // seen if it is freed again, even when it is no longer a block
    b->head &= ~USED;
    if (!(next->head & USED)) {
        take_off_list(next);
        size += size_of(next);
    }
    if (!(b->head & USED_BEFORE)) {
        b = free_before(b);
        take_off_list(b);
        size += size_of(b);
    }
    put_on_list(b, size);
    return b;
}

// Puts a block that is on no list, and has total bytes, to use for size of them.
static void use(struct block *b, size_t total, size_t size)
{
    size_t before = b->head & USED_BEFORE;

    if (total - size >= LEAST) {
        b->head = size | USED | before;
        put_on_list(at(b, size), total - size);
    } else {
        b->head = total | USED | before;
        at(b, total)->head |= USED_BEFORE;
    }
}

// Has the heap end by bytes later, and returns the free block at its end, which may still be
// smaller than that if something else took memory with sbrk since.
static struct block *extend(size_t by)
{
    // a large heap grows by more at a time, as each needs a call to the kernel
    size_t more = heap->size / 64 & ~(ALIGN - 1);
    char *got;

    if (more < by)
        more = by;
    got = sbrk((ptrdiff_t)more);
    if (got == (void *)-1 && more > by)
        got = sbrk((ptrdiff_t)(more = by));
    if (got == (void *)-1)
        return NULL;
    if (!heap->last || got != memory(heap->last)) {
        size_t skip = -((uintptr_t)got + WORD) & (ALIGN - 1);

        if (sbrk((ptrdiff_t)(skip + WORD)) == (void *)-1) {
            sbrk(-(ptrdiff_t)more);
            return NULL;
        }
        heap->last = (struct block *)(got + skip);
        heap->last->head = USED_BEFORE;
    }
    heap->size += more;

    struct block *b = heap->last;

    b->head = more | USED | (b->head & USED_BEFORE);
    heap->last = at(b, more);
    heap->last->head = USED | USED_BEFORE;
    return release(b);
}

// A free block that is large enough. Of those looked at it is the one lowest in memory, so that
// small blocks fill the gaps at the bottom, and do not break up those that a block that grows leaves.
static struct block *find(size_t size)
{
    int list = list_for(size < LISTED ? LISTED : size);
    uint32_t larger = list < LISTS - 1 ? heap->filled & ~(((uint32_t)2 << list) - 1) : 0;
    struct block *b = heap->lists[list], *low = NULL, *end;
    int tries = larger ? TRIES : -1;

    for (; b && tries && !(low && tries < 0); b = b->next, tries--)
        if (size_of(b) >= size && (!low || b < low))
            low = b;
    for (; larger; larger &= larger - 1) {
        b = heap->lists[__builtin_ctz(larger)];
        if (!low || b < low)
            low = b;
    }
    if (low)
        return low;

    end = heap->last && !(heap->last->head & USED_BEFORE) ? free_before(heap->last) : NULL;
    if (!end)
        end = extend(size);
    while (end && size_of(end) < size)
        end = extend(size - size_of(end));
    return end;
}

static size_t block_size(size_t bytes)
{
    size_t size = (bytes + WORD + ALIGN - 1) & ~(ALIGN - 1);

    return size < LEAST ? LEAST : size;
}

static bool start(void)
{
    size_t skip = -(uintptr_t)sbrk(0) & (WORD - 1);
    char *got = sbrk((ptrdiff_t)(skip + sizeof *heap));

    if (got == (void *)-1)
        return false;
    heap = (void *)(got + skip);
    memset(heap, 0, sizeof *heap);
    return true;
}

static void *allocate(size_t bytes)
{
    size_t size = block_size(bytes);
    struct block *b = NULL;

    if (bytes <= PTRDIFF_MAX - LEAST && (heap || start()))
        b = find(size);
    if (!b) {
        errno = ENOMEM;
        return NULL;
    }
    take_off_list(b);
    use(b, size_of(b), size);
    return memory(b);
}

static struct block *block_of(void *p)
{
    struct block *b = (struct block *)((char *)p - WORD);

    if ((uintptr_t)p % ALIGN || !(b->head & USED) || !(after(b)->head & USED_BEFORE)) {
        static const char text[] = "free or realloc of memory that is not in use\n";

        write(2, text, sizeof text - 1);
        abort();
    }
    return b;
}

void *malloc(size_t bytes)
{
    return allocate(bytes);
}

void free(void *p)
{
    if (p)
        release(block_of(p));
}

void cfree(void *p)
{
    free(p);
}

void *calloc(size_t n, size_t each)
{
    size_t bytes;
    void *p = NULL;

    if (__builtin_mul_overflow(n, each, &bytes))
        errno = ENOMEM;
    else
        p = allocate(bytes);
    if (p)
        memset(p, 0, bytes);
    return p;
}

void *realloc(void *p, size_t bytes)
{
    struct block *b;
    size_t size = block_size(bytes), old, total;

    if (!p)
        return allocate(bytes);
    b = block_of(p);
    if (!bytes) {
        release(b);
        return NULL;
    }
    if (bytes > PTRDIFF_MAX - LEAST) {
        errno = ENOMEM;
        return NULL;
    }

    old = total = size_of(b);
    if (size > old) {
        struct block *next = after(b);

        if (!(next->head & USED))
            total += size_of(next);
        // down into the free block before it, so that a small heap need not hold both copies
        if (total < size && !(b->head & USED_BEFORE)) {
            struct block *before = free_before(b);
            size_t all = size_of(before) + total;

            if (all >= size) {
                if (total > old)
                    take_off_list(after(b));
                take_off_list(before);
                memmove(memory(before), p, old - WORD);
                use(before, all, size);
                return memory(before);
            }
        }
        if (total < size && at(b, total) == heap->last && extend(size - total))
            total = old + (after(b)->head & USED ? 0 : size_of(after(b)));
        if (total < size) {
            void *moved = allocate(bytes);

            if (moved) {
                memcpy(moved, p, old - WORD);
                release(b);
            }
            return moved;
        }
        take_off_list(after(b));
        use(b, total, size);
    } else if (old - size >= LEAST) {
        struct block *rest = at(b, size);

        b->head -= old - size;
        rest->head = (old - size) | USED | USED_BEFORE;
        release(rest);
    }
    return p;
}

void *memalign(size_t align, size_t bytes)
{
    char *p, *aligned;

    if (align & (align - 1)) {
        errno = EINVAL;
        return NULL;
    }
    if (align <= ALIGN)
        return allocate(bytes);
    if (bytes > PTRDIFF_MAX - LEAST - align) {
        errno = ENOMEM;
        return NULL;
    }
    // with room for a free block of the least size before the place that is aligned
    p = allocate(block_size(bytes) + align + LEAST);
    if (!p)
        return NULL;
    aligned = (char *)(((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1));
    if (aligned != p) {
        struct block *b = block_of(p), *part;
        size_t skip, size = size_of(b);

        while ((size_t)(aligned - p) < LEAST)
            aligned += align;
        skip = (size_t)(aligned - p);
        part = at(b, skip);
        part->head = (size - skip) | USED | USED_BEFORE;
        b->head -= size - skip;
        release(b);
    }
    return realloc(aligned, bytes ? bytes : 1);
}

void *aligned_alloc(size_t align, size_t bytes)
{
    return memalign(align, bytes);
}

int posix_memalign(void **p, size_t align, size_t bytes)
{
    int old = errno, err = 0;
    void *made = align % sizeof(void *) ? (errno = EINVAL, NULL) : memalign(align, bytes);

    if (made)
        *p = made;
    else
        err = errno;
    errno = old;
    return err;
}

size_t malloc_usable_size(void *p)
{
    return p ? size_of(block_of(p)) - WORD : 0;
}
