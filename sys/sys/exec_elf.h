/* Minimal ELF64 definitions used by the loader and the kernel. */
#ifndef _SYS_EXEC_ELF_H_
#define _SYS_EXEC_ELF_H_

#include <stdint.h>

#define ELF_MAGIC   0x464c457fu   /* "\x7fELF" little endian */
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define ET_EXEC     2
#define ET_DYN      3
#define EM_X86_64   62
#define EM_AARCH64  183
#define PT_LOAD     1
#define PF_X        1
#define PF_W        2
#define PF_R        4

typedef struct {
	uint32_t e_magic;
	uint8_t  e_class, e_data, e_version, e_osabi;
	uint8_t  e_pad[8];
	uint16_t e_type;
	uint16_t e_machine;
	uint32_t e_version2;
	uint64_t e_entry;
	uint64_t e_phoff;
	uint64_t e_shoff;
	uint32_t e_flags;
	uint16_t e_ehsize;
	uint16_t e_phentsize;
	uint16_t e_phnum;
	uint16_t e_shentsize;
	uint16_t e_shnum;
	uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
	uint32_t p_type;
	uint32_t p_flags;
	uint64_t p_offset;
	uint64_t p_vaddr;
	uint64_t p_paddr;
	uint64_t p_filesz;
	uint64_t p_memsz;
	uint64_t p_align;
} Elf64_Phdr;

typedef struct {
	int64_t  d_tag;
	uint64_t d_val;
} Elf64_Dyn;

typedef struct {
	uint64_t r_offset;
	uint64_t r_info;
	int64_t  r_addend;
} Elf64_Rela;

#define DT_NULL       0
#define DT_RELA       7
#define DT_RELASZ     8
#define DT_RELAENT    9
#define ELF64_R_TYPE(i) ((uint32_t)(i))

#if defined(__x86_64__)
#define ELF_MACHINE_NATIVE EM_X86_64
#elif defined(__aarch64__)
#define ELF_MACHINE_NATIVE EM_AARCH64
#endif

#endif
