#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "core/heap.h"

#define REGION 65536
#define SLOTS  200

static _Alignas(16) unsigned char region[REGION];

struct slot {
    unsigned char *p;
    size_t size;
    unsigned char fill;
};

static int intact(const struct slot *s)
{
    for (size_t i = 0; i < s->size; i++)
        if (s->p[i] != s->fill)
            return 0;
    return 1;
}

int main(void)
{
    struct heap h;
    struct slot slots[SLOTS] = { 0 };

    // a region that starts and ends off the alignment loses the odd bytes
    heap_init(&h, region + 3, REGION - 7);
    CHECK(heap_check(&h) == 0);
    CHECK(h.size <= REGION - 7 && h.size >= REGION - 7 - 32);
    size_t all = h.free_bytes;

    CHECK(heap_alloc(&h, 0) == NULL);
    CHECK(heap_alloc(&h, REGION) == NULL);
    CHECK(heap_free(&h, NULL) == 0);

    // blocks of many sizes allocated and freed in no order, each checked for damage
    srand(1);
    for (int round = 0; round < 200000; round++) {
        struct slot *s = &slots[rand() % SLOTS];

        if (s->p) {
            CHECK(intact(s));
            CHECK(heap_free(&h, s->p) == 0);
            s->p = NULL;
        } else {
            s->size = 1 + (size_t)rand() % (rand() % 8 ? 200 : 6000);
            s->fill = (unsigned char)rand();
            s->p = heap_alloc(&h, s->size);
            if (s->p) {
                CHECK(((uintptr_t)s->p & (2 * sizeof(void *) - 1)) == 0);
                CHECK(s->p >= region && s->p + s->size <= region + REGION);
                memset(s->p, s->fill, s->size);
            }
        }
        if (round % 1000 == 0)
            CHECK(heap_check(&h) == 0);
    }
    for (int i = 0; i < SLOTS; i++) {
        if (slots[i].p) {
            CHECK(intact(&slots[i]));
            CHECK(heap_free(&h, slots[i].p) == 0);
        }
    }

    // with everything freed the pieces must have joined into one block again
    CHECK(heap_check(&h) == 0);
    CHECK(h.free_bytes == all);
    void *whole = heap_alloc(&h, all - 2 * sizeof(void *));
    CHECK(whole != NULL);
    CHECK(h.free_bytes == 0);
    CHECK(heap_alloc(&h, 1) == NULL);
    CHECK(heap_free(&h, whole) == 0);

    // a block freed twice, and a pointer into the middle of a block, are refused
    void *a = heap_alloc(&h, 100), *b = heap_alloc(&h, 100);
    CHECK(a && b);
    CHECK(heap_free(&h, a) == 0);
    CHECK(heap_free(&h, a) == -1);
    CHECK(heap_free(&h, (char *)b + 16) == -1);
    CHECK(heap_free(&h, b) == 0);
    CHECK(h.free_bytes == all && heap_check(&h) == 0);

    return check_result("heap");
}
