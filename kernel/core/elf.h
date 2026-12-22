#ifndef PIMIX_CORE_ELF_H
#define PIMIX_CORE_ELF_H

#include <stddef.h>
#include <stdint.h>

// Where the parts of an executable are in its file and at which addresses it was linked.
struct elf_layout {
    uint32_t entry;
    uint32_t text_vaddr, text_offset, text_size, text_align;
    uint32_t data_vaddr, data_offset, data_filesz, data_memsz;
    uint32_t rel_offset, rel_count;
    // the memory the program asks for beyond its data, for its heap and stack; 0 if it does
    // not say
    uint32_t allowance;
    // the least of it that the program can do with, if that is less; 0 if it does not say
    uint32_t least;
};

// Both return 0 or a negative number that identifies the check that failed.
int elf_inspect(const uint8_t *file, size_t size, struct elf_layout *layout);
// Fills data, which must have room for data_memsz bytes, for a program whose text is at
// text_base.
int elf_load_data(const uint8_t *file, const struct elf_layout *layout,
                  uintptr_t text_base, uint8_t *data);

#endif
