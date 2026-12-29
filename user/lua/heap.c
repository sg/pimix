// Has Lua's heap end some way short of the stack, so that when memory runs out a script gets the
// error for that and has the stack to act on it, where a stack that met the heap would end Lua.

#include <errno.h>
#include <stddef.h>
#include <unistd.h>

#include "pimix.h"

#define MOST (256 * 1024)
// the most stack that a call from Lua to C and back takes, which is one made by string.gsub
#define CALL 1300

unsigned lua_most_c_calls = 200;

void *__real_sbrk(ptrdiff_t by);

void *__wrap_sbrk(ptrdiff_t by)
{
    static size_t kept;
    char here, *end = __real_sbrk(0);
    size_t left = (size_t)(&here - end);

    if (!kept) {
        // a quarter of what there is at the start
        kept = left / 4 < MOST ? left / 4 : MOST;
        if (left / CALL < lua_most_c_calls)
            lua_most_c_calls = (unsigned)(left / CALL);
    }
    if (by > 0 && ((size_t)by > left || left - (size_t)by < kept)) {
        errno = ENOMEM;
        return (void *)-1;
    }
    return __real_sbrk(by);
}
