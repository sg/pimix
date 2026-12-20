// Exercises what a position-independent program with a fixed data register can get wrong:
// pointers stored in initialised data, function addresses, and anything the compiler might
// address relative to the code.

#include "probe.h"

static int passed, failed;

static void check(const char *name, int ok)
{
    print(ok ? "ok   " : "FAIL ");
    print(name);
    print("\n");
    if (ok)
        passed++;
    else
        failed++;
}

static int add(int a, int b) { return a + b; }
static int mul(int a, int b) { return a * b; }
static int sub(int a, int b) { return a - b; }

// These have external linkage so that the compiler must read them at run time; as statics
// it replaces them with their initial values and the stored pointers are never used.
int initialised = 1234;
int zeroed;
int target = 42;
int *data_pointer = &target;
const char *string_pointer = "hello";
int (*function_pointer)(int, int) = add;
int (*assigned_later)(int, int);
volatile unsigned pick = 1;

static const struct op {
    const char *name;
    int (*fn)(int, int);
} ops[] = {
    { "add", add },
    { "mul", mul },
    { "sub", sub },
};

static const int primes[] = { 2, 3, 5, 7, 11, 13, 17, 19 };

extern void never_defined(void) __attribute__((weak));

__attribute__((noinline)) static const char *describe(int n)
{
    switch (n) {
    case 0: return "none";
    case 1: return "one";
    case 2: return "a couple";
    case 3: return "a few";
    case 4: return "several";
    case 5: return "many";
    case 6: return "lots";
    default: return "too many";
    }
}

__attribute__((noinline)) static int depth(int n)
{
    volatile char pad[256];

    pad[0] = (char)n;
    return n == 0 ? pad[0] : 1 + depth(n - 1);
}

__attribute__((noinline)) static unsigned long long divide(unsigned long long a, unsigned long long b)
{
    return a / b + a % b;
}

__attribute__((noinline)) static double scale(double x, float y)
{
    return x * 1.5 + (double)(y * 2.0f);
}

int main(void)
{
    static int runs;

    check("initialised data", initialised == 1234);
    check("zeroed data", zeroed == 0 && runs == 0);
    runs++;
    initialised++;

    check("pointer to data in data", data_pointer == &target && *data_pointer == 42);
    check("pointer to string in data", string_pointer[0] == 'h' && string_pointer[4] == 'o');
    check("pointer to function in data", function_pointer == add && function_pointer(2, 3) == 5);

    assigned_later = sub;
    check("function address taken in code", assigned_later(9, 4) == 5);

    const struct op *op = &ops[pick];
    int table_ok = ops[pick - 1].fn == add && op->fn(6, 7) == 42 && ops[pick + 1].fn(6, 7) == -1;
    check("constant table of names and functions", table_ok && op->name[0] == 'm');

    int sum = 0;
    for (unsigned i = 0; i < sizeof primes / sizeof primes[0]; i++)
        sum += primes[i] * (int)pick;
    check("constant array", sum == 77);

    check("switch", describe(4)[0] == 's' && describe(9)[0] == 't');
    check("weak undefined symbol", never_defined == 0);
    check("data in another file", shared_counter == 100 && shared_bump() == 101);
    check("constant pointer table in another file", shared_names[2][1] == 'w');
    check("recursion on the stack", depth(20) == 20);
    check("64-bit division", divide(1000000000007ULL, 1000003ULL) == 999997 + 16);
    check("floating point", scale(3.0, 0.25f) == 5.0);

    print("text ");
    print_hex((unsigned)main);
    print(" data ");
    print_hex((unsigned)&initialised);
    print(" stack ");
    print_hex((unsigned)&sum);
    print("\n");

    print("passed ");
    print_dec(passed);
    print(" failed ");
    print_dec(failed);
    print("\n");
    return failed;
}
