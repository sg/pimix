// Trial A of PLAN.md: load programs built as position-independent code with r9 as the data
// base, and run their text both where it lies in flash and from a copy in PSRAM.

#include <string.h>

#include "core/memmap.h"
#include "core/elf.h"
#include "core/kprintf.h"
#include "drivers/uart.h"
#include "hardware/psram.h"
#include "hardware/sync.h"

#define PSRAM_BASE 0x11000000u
#define STACK_SIZE 0x4000u

int call_user(uintptr_t entry, uintptr_t stack_top, uintptr_t data_base);

extern const uint8_t program_O0_start[], program_O0_end[];
extern const uint8_t program_O2_start[], program_O2_end[];
extern const uint8_t program_Os_start[], program_Os_end[];
extern const uint8_t program_libc_O2_start[], program_libc_O2_end[];
extern const uint8_t program_libc_Os_start[], program_libc_Os_end[];
extern const uint8_t program_tcc_start[], program_tcc_end[];

static const struct {
    const char *name;
    const uint8_t *start, *end;
} programs[] = {
    { "-O0", program_O0_start, program_O0_end },
    { "-O2", program_O2_start, program_O2_end },
    { "-Os", program_Os_start, program_Os_end },
    { "picolibc -O2", program_libc_O2_start, program_libc_O2_end },
    { "picolibc -Os", program_libc_Os_start, program_libc_Os_end },
#ifdef TRIAL_TCC
    { "tcc -O1", program_tcc_start, program_tcc_end },
#endif
};

static uintptr_t psram_next = PSRAM_BASE;

static uint8_t *psram_take(size_t size)
{
    uint8_t *block = (uint8_t *)psram_next;

    psram_next += (size + 15) & ~(size_t)15;
    return block;
}

void svc_dispatch(uint32_t *frame)
{
    uint32_t number = frame[4];

    if (number == 1) {
        const char *text = (const char *)frame[1];

        // kprintf() cuts a message short at 255 characters
        for (uint32_t done = 0; done < frame[2]; done += 200)
            kprintf("%.*s", (int)(frame[2] - done < 200 ? frame[2] - done : 200), text + done);
        frame[0] = frame[2];
    } else {
        frame[0] = (uint32_t)-1;
    }
}

static int run(const uint8_t *file, size_t size, int copy_text)
{
    struct elf_layout l;
    int err = elf_inspect(file, size, &l);

    if (err) {
        kprintf("not loadable: check %d\n", err);
        return err;
    }

    uintptr_t text = (uintptr_t)file + l.text_offset;
    if (copy_text) {
        text = (uintptr_t)psram_take(l.text_size);
        memcpy((void *)text, file + l.text_offset, l.text_size);
    } else if ((text - l.text_vaddr) % l.text_align != 0) {
        kprintf("text is not aligned for running in place\n");
        return -20;
    }

    uint8_t *data = psram_take(l.data_memsz);
    err = elf_load_data(file, &l, text, data);
    if (err) {
        kprintf("relocation failed: check %d\n", err);
        return err;
    }

    uint8_t *stack = psram_take(STACK_SIZE);
    kprintf("text %p (%u bytes), data %p (%u bytes), %u relocations\n", (void *)text,
            (unsigned)l.text_size, (void *)data, (unsigned)l.data_memsz, (unsigned)l.rel_count);
    return call_user(text + (l.entry - l.text_vaddr), (uintptr_t)stack + STACK_SIZE, (uintptr_t)data);
}

int main(void)
{
    static const char *const modes[] = { "text in flash", "text in flash again", "text copied to PSRAM" };
    unsigned runs = 0, failures = 0;

    memmap_init();
    uart_console_init();
    // this firmware prints more at once than the log holds, so nothing may be left to send later
    kprintf_wait();
    kprintf("\ntrial: position-independent programs\n");
    if (!psram_is_available())
        kpanic("no PSRAM");

    for (unsigned p = 0; p < sizeof programs / sizeof programs[0]; p++) {
        for (unsigned m = 0; m < 3; m++) {
            kprintf("--- %s, %s\n", programs[p].name, modes[m]);
            int rc = run(programs[p].start, (size_t)(programs[p].end - programs[p].start), m == 2);
            kprintf("--- returned %d\n", rc);
            runs++;
            failures += rc != 0;
        }
    }
    kprintf("trial: %u runs, %u failed\n", runs, failures);

    for (;;)
        __wfi();
}
