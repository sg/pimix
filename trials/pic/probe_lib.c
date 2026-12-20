#include "probe.h"

int shared_counter = 100;
const char *const shared_names[3] = { "zero", "one", "two" };

int shared_bump(void)
{
    return ++shared_counter;
}

void print(const char *s)
{
    unsigned n = 0;

    while (s[n])
        n++;
    sys_write(1, s, n);
}

void print_hex(unsigned v)
{
    static const char digits[] = "0123456789abcdef";
    char buf[10] = "0x";

    for (int i = 0; i < 8; i++)
        buf[2 + i] = digits[(v >> (28 - 4 * i)) & 15];
    sys_write(1, buf, sizeof buf);
}

void print_dec(long long v)
{
    char buf[24];
    int i = sizeof buf;
    unsigned long long u = v < 0 ? -(unsigned long long)v : (unsigned long long)v;

    do {
        buf[--i] = '0' + (int)(u % 10);
        u /= 10;
    } while (u);
    if (v < 0)
        buf[--i] = '-';
    sys_write(1, buf + i, sizeof buf - i);
}
