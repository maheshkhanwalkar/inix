/*
 * UEFI entry point for AArch64, and the image's PE/COFF header.
 *
 * The loader is linked as a position independent ELF shared object and
 * copied out as a flat binary (llvm-objcopy cannot write PE for arm64),
 * so the PE header is written here, at offset 0, with the section sizes
 * the link script works out.  In the file, every byte is at its RVA.
 *
 * The firmware may load the image anywhere, so before any C code that
 * touches absolute pointers runs, the loader applies its own ELF
 * R_AARCH64_RELATIVE relocations (efi_relocate).
 *
 * The firmware calls us with the ordinary AArch64 calling convention:
 * x0 = image handle, x1 = system table.
 */
#define IMAGE_SCN_CNT_CODE               0x00000020
#define IMAGE_SCN_CNT_INITIALIZED_DATA   0x00000040
#define IMAGE_SCN_MEM_DISCARDABLE        0x02000000
#define IMAGE_SCN_MEM_EXECUTE            0x20000000
#define IMAGE_SCN_MEM_READ               0x40000000
#define IMAGE_SCN_MEM_WRITE              0x80000000

	.section .text.head, "ax"
head:	/* DOS header: only the magic and where the PE header is matter. */
	.ascii	"MZ"
	.skip	0x3a
	.long	pe_header - head

pe_header:
	.ascii	"PE\0\0"
	.short	0xaa64                  /* Machine: ARM64 */
	.short	3                       /* NumberOfSections */
	.long	0                       /* TimeDateStamp */
	.long	0                       /* PointerToSymbolTable */
	.long	0                       /* NumberOfSymbols */
	.short	sections - optional_header
	.short	0x0206                  /* executable, no line numbers or symbols */

optional_header:
	.short	0x20b                   /* PE32+ */
	.byte	0, 0                    /* linker version */
	.long	__text_size             /* SizeOfCode */
	.long	__data_size             /* SizeOfInitializedData */
	.long	0                       /* SizeOfUninitializedData */
	.long	__entry_rva             /* AddressOfEntryPoint */
	.long	__text_rva              /* BaseOfCode */
	.quad	0                       /* ImageBase */
	.long	4096                    /* SectionAlignment */
	.long	4096                    /* FileAlignment */
	.short	0, 0, 0, 0, 0, 0        /* OS, image and subsystem versions */
	.long	0                       /* Win32VersionValue */
	.long	__image_size            /* SizeOfImage */
	.long	__text_rva              /* SizeOfHeaders */
	.long	0                       /* CheckSum */
	.short	10                      /* Subsystem: EFI application */
	.short	0                       /* DllCharacteristics */
	.quad	0, 0, 0, 0              /* stack and heap reserve and commit */
	.long	0                       /* LoaderFlags */
	.long	6                       /* NumberOfRvaAndSizes */
	.quad	0, 0, 0, 0, 0           /* export ... certificate tables: none */
	.long	__reloc_rva, 12         /* base relocations: the dummy block below */

sections:
	.ascii	".text\0\0\0"
	.long	__text_size, __text_rva /* VirtualSize, VirtualAddress */
	.long	__text_size, __text_rva /* SizeOfRawData, PointerToRawData */
	.long	0, 0                    /* relocations, line numbers */
	.short	0, 0
	.long	IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ

	.ascii	".reloc\0\0"
	.long	__reloc_size, __reloc_rva
	.long	__reloc_size, __reloc_rva
	.long	0, 0
	.short	0, 0
	.long	IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_DISCARDABLE | IMAGE_SCN_MEM_READ

	.ascii	".data\0\0\0"
	.long	__data_size, __data_rva
	.long	__data_size, __data_rva
	.long	0, 0
	.short	0, 0
	.long	IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE

	.text
	.globl	_start
_start:
	stp	x29, x30, [sp, #-32]!
	mov	x29, sp
	stp	x0, x1, [sp, #16]
	adrp	x0, ImageBase
	add	x0, x0, :lo12:ImageBase
	adrp	x1, _DYNAMIC
	add	x1, x1, :lo12:_DYNAMIC
	bl	efi_relocate
	ldp	x0, x1, [sp, #16]
	bl	efi_main
	ldp	x29, x30, [sp], #32
	ret

/*
 * A PE image without base relocations is treated as "relocations
 * stripped" and could only be loaded at its preferred base.  Provide a
 * dummy (no-op) block, as gnu-efi does.
 */
	.data
dummy:	.long	0

	.section .reloc, "a"
label1:
	.long	dummy - label1          /* page RVA */
	.long	12                      /* block size */
	.short	0                       /* IMAGE_REL_BASED_ABSOLUTE: no-op */
	.short	0

	.section .note.GNU-stack, "", %progbits
