// tcc calls this helper for a 64-bit remainder; libgcc has no function of that name.
unsigned long long __aeabi_ulmod(unsigned long long a, unsigned long long b)
{
    return a % b;
}
