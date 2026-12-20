#ifndef PIMIX_CORE_ELF32_H
#define PIMIX_CORE_ELF32_H

#include <stdint.h>

typedef struct {
    unsigned char e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf32_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} Elf32_Phdr;

typedef struct {
    int32_t d_tag;
    uint32_t d_val;
} Elf32_Dyn;

typedef struct {
    uint32_t r_offset;
    uint32_t r_info;
} Elf32_Rel;

#define ELFCLASS32     1
#define ELFDATA2LSB    1
#define ET_DYN         3
#define EM_ARM         40

#define PT_LOAD        1
#define PT_DYNAMIC     2
#define PT_GNU_STACK   0x6474e551
#define PF_X           1
#define PF_W           2

#define DT_NULL        0
#define DT_REL         17
#define DT_RELSZ       18

#define ELF32_R_TYPE(info) ((info) & 0xff)
#define R_ARM_RELATIVE 23

#endif
