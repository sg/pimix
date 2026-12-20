// Signals, as far as Pimix has them: one can be ignored or left to end the program, which the
// kernel is told. A function given to signal() is run only by raise().

#include <signal.h>

#include "sys.h"

int sigaction(int sig, const struct sigaction *restrict act, struct sigaction *restrict old)
{
    return (int)__result(__sys_sigaction(sig, act, old));
}

_sig_func_ptr signal(int sig, _sig_func_ptr handler)
{
    if (handler == SIG_DFL || handler == SIG_IGN) {
        struct sigaction act = { .sa_handler = handler };

        if (sigaction(sig, &act, NULL) < 0)
            return SIG_ERR;
    }
    // picolibc's own list of handlers, which raise() goes by and which knows the last one set
    return __fallback_signal(sig, handler);
}
