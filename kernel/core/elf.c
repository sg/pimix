#include "core/elf.h"

#include <string.h>

#include "core/elf32.h"

static int in_file(size_t size, uint32_t offset, uint32_t length)
{
    return offset <= size && length <= size - offset;
}

int elf_inspect(const uint8_t *file, size_t size, struct elf_layout *l)
{
    const Elf32_Ehdr *eh = (const Elf32_Ehdr *)file;
    const Elf32_Phdr *text = NULL, *data = NULL, *dynamic = NULL, *stack = NULL;

    if (size < sizeof *eh || memcmp(eh->e_ident, "\177ELF", 4) != 0)
        return -1;
    if (eh->e_ident[4] != ELFCLASS32 || eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_type != ET_DYN || eh->e_machine != EM_ARM)
        return -2;
    if (eh->e_phentsize != sizeof(Elf32_Phdr) ||
        !in_file(size, eh->e_phoff, (uint32_t)eh->e_phnum * sizeof(Elf32_Phdr)))
        return -3;

    const Elf32_Phdr *ph = (const Elf32_Phdr *)(file + eh->e_phoff);
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_DYNAMIC) {
            dynamic = &ph[i];
        } else if (ph[i].p_type == PT_GNU_STACK) {
            stack = &ph[i];
        } else if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_W)) {
            if (data)
                return -4;
            data = &ph[i];
        } else if (ph[i].p_type == PT_LOAD) {
            if (text)
                return -4;
            text = &ph[i];
        }
    }
    if (!text || !data || !dynamic)
        return -5;
    if (!in_file(size, text->p_offset, text->p_filesz) || text->p_filesz != text->p_memsz ||
        !in_file(size, data->p_offset, data->p_filesz) || data->p_filesz > data->p_memsz)
        return -6;
    if (eh->e_entry - text->p_vaddr >= text->p_filesz)
        return -7;
    // a segment that wrapped round the address space would defeat the range checks below
    if (text->p_vaddr + text->p_filesz < text->p_vaddr || data->p_vaddr + data->p_memsz < data->p_vaddr)
        return -13;

    memset(l, 0, sizeof *l);
    l->entry = eh->e_entry;
    l->text_vaddr = text->p_vaddr;
    l->text_offset = text->p_offset;
    l->text_size = text->p_filesz;
    l->text_align = text->p_align;
    l->data_vaddr = data->p_vaddr;
    l->data_offset = data->p_offset;
    l->data_filesz = data->p_filesz;
    l->data_memsz = data->p_memsz;
    l->allowance = stack ? stack->p_memsz : 0;
    // an address means nothing for this header, so tools/chmem puts the least in its place
    l->least = stack ? stack->p_paddr : 0;

    // the dynamic section and the relocation table are linked into the text segment
    uint32_t dyn_at = dynamic->p_vaddr - text->p_vaddr;
    if (dyn_at > text->p_filesz || dynamic->p_filesz > text->p_filesz - dyn_at)
        return -8;
    const Elf32_Dyn *dyn = (const Elf32_Dyn *)(file + text->p_offset + dyn_at);
    uint32_t rel_vaddr = 0, rel_size = 0;
    for (unsigned i = 0; i < dynamic->p_filesz / sizeof *dyn && dyn[i].d_tag != DT_NULL; i++) {
        if (dyn[i].d_tag == DT_REL)
            rel_vaddr = dyn[i].d_val;
        else if (dyn[i].d_tag == DT_RELSZ)
            rel_size = dyn[i].d_val;
    }
    if (rel_size) {
        uint32_t rel_at = rel_vaddr - text->p_vaddr;
        if (rel_at > text->p_filesz || rel_size > text->p_filesz - rel_at)
            return -9;
        l->rel_offset = text->p_offset + rel_at;
        l->rel_count = rel_size / sizeof(Elf32_Rel);
    }
    return 0;
}

int elf_load_data(const uint8_t *file, const struct elf_layout *l, uintptr_t text_base, uint8_t *data)
{
    memcpy(data, file + l->data_offset, l->data_filesz);
    memset(data + l->data_filesz, 0, l->data_memsz - l->data_filesz);

    const Elf32_Rel *rel = (const Elf32_Rel *)(file + l->rel_offset);
    for (unsigned i = 0; i < l->rel_count; i++) {
        if (ELF32_R_TYPE(rel[i].r_info) != R_ARM_RELATIVE)
            return -10;
        uint32_t at = rel[i].r_offset - l->data_vaddr;
        if (l->data_memsz < 4 || at > l->data_memsz - 4)
            return -11;

        // Each relocated word holds a link-time address. Which segment that address is in
        // decides whether it moves with the text or with this process's data. The end of a
        // segment counts as inside it, because a pointer may point one past the last object.
        uint32_t value;
        memcpy(&value, data + at, 4);
        if (value - l->text_vaddr <= l->text_size)
            value = value - l->text_vaddr + text_base;
        else if (value - l->data_vaddr <= l->data_memsz)
            value = value - l->data_vaddr + (uintptr_t)data;
        else
            return -12;
        memcpy(data + at, &value, 4);
    }
    return 0;
}
