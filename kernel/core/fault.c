#include "core/fault.h"

#include <stddef.h>

#include "core/arch.h"
#include "core/kprintf.h"
#include "core/memmap.h"
#include "core/process.h"
#include "core/sched.h"

#define BACKTRACE_MAX 12

struct fault_frame {
    uint32_t r0, r1, r2, r3, r12, lr, pc, xpsr;
};

extern char __flash_binary_start, __etext, __data_start__, __data_end__, __StackBottom, __StackTop;

static const char *const fault_names[] = {
    [2] = "NMI", [3] = "HardFault", [4] = "MemManage", [5] = "BusFault", [6] = "UsageFault", [7] = "SecureFault",
};

// The bits of CFSR.
static const struct {
    uint32_t bit;
    const char *text;
} causes[] = {
    { 1u << 0, "instruction fetch from a protected address" },
    { 1u << 1, "access to a protected address" },
    { 1u << 3, "protected address while restoring registers from the stack" },
    { 1u << 4, "protected address while saving registers on the stack" },
    { 1u << 5, "protected address while saving floating-point registers" },
    { 1u << 8, "instruction fetch from an address with nothing there" },
    { 1u << 9, "access to an address with nothing there" },
    { 1u << 10, "bus error reported late" },
    { 1u << 11, "bus error while restoring registers from the stack" },
    { 1u << 12, "bus error while saving registers on the stack" },
    { 1u << 13, "bus error while saving floating-point registers" },
    { 1u << 16, "undefined instruction" },
    { 1u << 17, "branch to an address that is not Thumb code" },
    { 1u << 18, "bad return from an exception" },
    { 1u << 19, "coprocessor not enabled" },
    { 1u << 20, "stack overflow" },
    { 1u << 24, "unaligned access" },
    { 1u << 25, "division by zero" },
};

void fault_init(void)
{
    m33_hw->shcsr |= M33_SHCSR_MEMFAULTENA_BITS | M33_SHCSR_BUSFAULTENA_BITS | M33_SHCSR_USGFAULTENA_BITS |
                     M33_SHCSR_SECUREFAULTENA_BITS;
    m33_hw->ccr |= M33_CCR_DIV_0_TRP_BITS;
}

static int in_range(uint32_t addr, uint32_t len, uint32_t start, uint32_t end)
{
    return addr >= start && addr <= end && end - addr >= len;
}

// Whether the kernel can read len bytes at addr without faulting again.
static int readable(uint32_t addr, uint32_t len)
{
    return in_range(addr, len, XIP_BASE, XIP_BASE + PICO_FLASH_SIZE_BYTES) ||
           in_range(addr, len, PSRAM_BASE, PSRAM_BASE + psram_size) ||
           in_range(addr, len, SRAM_BASE, SRAM_END);
}

static int is_code(uint32_t addr)
{
    return in_range(addr, 2, (uint32_t)&__flash_binary_start + 4, (uint32_t)&__etext) ||
           in_range(addr, 2, (uint32_t)&__data_start__ + 4, (uint32_t)&__data_end__);
}

static int follows_call(uint32_t value)
{
    if (!(value & 1))
        return 0;
    uint32_t addr = value & ~1u;

    if (!is_code(addr))
        return 0;
    uint16_t first = *(const uint16_t *)(addr - 4), second = *(const uint16_t *)(addr - 2);

    // bl label, or blx register
    return ((first & 0xf800) == 0xf000 && (second & 0xd000) == 0xd000) || (second & 0xff87) == 0x4780;
}

void backtrace_print(uint32_t sp)
{
    const struct task *t = current_task;
    uint32_t top;

    sp = (sp + 3) & ~3u;
    if (t->stack && in_range(sp, 0, (uint32_t)t->stack, (uint32_t)t->stack + t->stack_size))
        top = (uint32_t)t->stack + t->stack_size;
    else if (in_range(sp, 0, (uint32_t)&__StackBottom, (uint32_t)&__StackTop))
        top = (uint32_t)&__StackTop;
    else
        return;

    kprintf(" backtrace:");
    for (unsigned found = 0; sp < top && found < BACKTRACE_MAX; sp += 4) {
        uint32_t value = *(const uint32_t *)sp;

        if (follows_call(value)) {
            kprintf(" %08lx", (unsigned long)(value & ~1u));
            found++;
        }
    }
    kprintf("\n");
}

void fault_print_cause(unsigned number, uint32_t cfsr)
{
    kprintf("%s", number < count_of(fault_names) && fault_names[number] ? fault_names[number] : "exception");
    for (unsigned i = 0; i < count_of(causes); i++)
        if (cfsr & causes[i].bit)
            kprintf(", %s", causes[i].text);
}

// Called by fault_entry with the two stack pointers as they were on entry, the EXC_RETURN
// value, and r4-r11 as the faulting code left them. It returns only for a fault in a program,
// which fault_entry then sends to user_fault_entry() to end the process.
void fault_report(uint32_t msp, uint32_t psp, uint32_t exc_return, const uint32_t *r4_r11)
{
    unsigned number = __get_current_exception();
    uint32_t cfsr = m33_hw->cfsr, hfsr = m33_hw->hfsr, control;
    uint32_t frame_addr = (exc_return & 4) ? psp : msp;
    const struct task *t = current_task;
    const char *where = (exc_return & 8) ? "" : ", in an interrupt handler";

    __asm volatile("mrs %0, control" : "=r"(control));
    // thread mode without privilege is a program, and the kernel was not in the middle of
    // anything, so only the process has to go
    if ((exc_return & 8) && (control & 1) && t->proc && number != 2) {
        struct fault_note *note = &t->proc->fault;

        note->exception = (uint8_t)number;
        note->cfsr = cfsr;
        note->has_address = (cfsr & ((1u << 7) | (1u << 15))) != 0;
        note->address = (cfsr & (1u << 7)) ? m33_hw->mmfar : m33_hw->bfar;
        note->pc = readable(psp, sizeof(struct fault_frame)) ? ((const struct fault_frame *)psp)->pc : 0;
        // these bits stay set until written with 1, and would be taken for the next fault's
        m33_hw->cfsr = cfsr;
        m33_hw->hfsr = hfsr;
        // a system call whose registers could not be saved on the program's stack is still
        // waiting to be taken, and would be as soon as this handler returned to the kernel
        m33_hw->shcsr &= ~M33_SHCSR_SVCALLPENDED_BITS;
        return;
    }

    kprintf_wait();
    kprintf("\nfault: ");
    fault_print_cause(number, cfsr);
    kprintf("\n task %d (%s)%s\n", t->id, t->name, where);

    // when the stack is full the processor has nowhere to save the registers, and what is
    // read from the stack further down is older
    if (cfsr & (1u << 20))
        kprintf(" the registers shown may not be those at the fault\n");
    if (cfsr & (1u << 7))
        kprintf(" address %08lx\n", (unsigned long)m33_hw->mmfar);
    if (cfsr & (1u << 15))
        kprintf(" address %08lx\n", (unsigned long)m33_hw->bfar);

    if (readable(frame_addr, sizeof(struct fault_frame))) {
        const struct fault_frame *f = (const struct fault_frame *)frame_addr;
        // what sp was before the exception: above the saved registers, the floating-point
        // registers if they were saved too, and the word the processor adds to align the stack
        uint32_t sp = frame_addr + sizeof *f + ((exc_return & 0x10) ? 0 : 0x48) + ((f->xpsr & (1u << 9)) ? 4 : 0);

        kprintf(" pc  %08lx lr  %08lx sp  %08lx xpsr %08lx\n", (unsigned long)f->pc, (unsigned long)f->lr,
                (unsigned long)sp, (unsigned long)f->xpsr);
        kprintf(" r0  %08lx r1  %08lx r2  %08lx r3  %08lx\n", (unsigned long)f->r0, (unsigned long)f->r1,
                (unsigned long)f->r2, (unsigned long)f->r3);
        kprintf(" r4  %08lx r5  %08lx r6  %08lx r7  %08lx\n", (unsigned long)r4_r11[0], (unsigned long)r4_r11[1],
                (unsigned long)r4_r11[2], (unsigned long)r4_r11[3]);
        kprintf(" r8  %08lx r9  %08lx r10 %08lx r11 %08lx\n", (unsigned long)r4_r11[4], (unsigned long)r4_r11[5],
                (unsigned long)r4_r11[6], (unsigned long)r4_r11[7]);
        kprintf(" r12 %08lx\n", (unsigned long)f->r12);
        kprintf(" cfsr %08lx hfsr %08lx exc_return %08lx\n", (unsigned long)cfsr, (unsigned long)hfsr,
                (unsigned long)exc_return);
        backtrace_print(sp);
    } else {
        kprintf(" the registers were not saved: the stack pointer was %08lx\n", (unsigned long)frame_addr);
        kprintf(" cfsr %08lx hfsr %08lx exc_return %08lx\n", (unsigned long)cfsr, (unsigned long)hfsr,
                (unsigned long)exc_return);
    }
    kpanic("fault in the kernel");
}
