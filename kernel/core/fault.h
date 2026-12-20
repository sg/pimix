#ifndef PIMIX_CORE_FAULT_H
#define PIMIX_CORE_FAULT_H

#include <stdint.h>

// Gives each kind of fault its own exception and makes integer division by zero a fault.
void fault_init(void);

// Prints the kind of fault for an exception number and what the bits of CFSR say caused it.
void fault_print_cause(unsigned number, uint32_t cfsr);

// Prints the addresses on the stack above sp that follow a call instruction, a few of which may
// be left over from earlier calls.
void backtrace_print(uint32_t sp);

#endif
