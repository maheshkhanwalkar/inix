/* Self-relocation of the loader (see start.S). */
#include <sys/exec_elf.h>
#include <stand/efiboot/efi.h>

#define R_AARCH64_RELATIVE 1027

EFI_STATUS EFIAPI efi_relocate(uint64_t base, const Elf64_Dyn *dyn)
{
	uint64_t rela = 0, relasz = 0, relaent = sizeof(Elf64_Rela);

	for (; dyn->d_tag != DT_NULL; dyn++) {
		if (dyn->d_tag == DT_RELA)
			rela = dyn->d_val;
		else if (dyn->d_tag == DT_RELASZ)
			relasz = dyn->d_val;
		else if (dyn->d_tag == DT_RELAENT)
			relaent = dyn->d_val;
	}
	for (uint64_t off = 0; off < relasz; off += relaent) {
		const Elf64_Rela *r = (const Elf64_Rela *)(base + rela + off);
		if (ELF64_R_TYPE(r->r_info) == R_AARCH64_RELATIVE)
			*(uint64_t *)(base + r->r_offset) = base + r->r_addend;
	}
	return EFI_SUCCESS;
}
