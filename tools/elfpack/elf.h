// The parts of <elf.h> that elfpack needs; macOS does not ship one.
#ifndef MINI_ELF_H
#define MINI_ELF_H
#include <stdint.h>
#define ELFMAG "\177ELF"
enum { ELFCLASS64 = 2, EM_AARCH64 = 183, ET_DYN = 3, PT_LOAD = 1, PT_NOTE = 4, PF_X = 1,
       SHT_PROGBITS = 1, SHT_NOBITS = 8, SHT_DYNSYM = 11, SHF_EXECINSTR = 4, STT_FUNC = 2, NT_GNU_BUILD_ID = 3 };
typedef struct { unsigned char e_ident[16]; uint16_t e_type, e_machine; uint32_t e_version; uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags; uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx; } Elf64_Ehdr;
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; } Elf64_Phdr;
typedef struct { uint32_t sh_name, sh_type; uint64_t sh_flags, sh_addr, sh_offset, sh_size; uint32_t sh_link, sh_info; uint64_t sh_addralign, sh_entsize; } Elf64_Shdr;
typedef struct { uint32_t st_name; unsigned char st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; } Elf64_Sym;
typedef struct { uint32_t n_namesz, n_descsz, n_type; } Elf64_Nhdr;
#endif
