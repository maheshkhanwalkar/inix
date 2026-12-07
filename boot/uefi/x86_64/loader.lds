/*
 * Link the loader as a relocatable ELF shared object whose sections map
 * 1:1 onto PE sections after objcopy.  ImageBase is 0, so link addresses
 * are RVAs.  .bss is folded into .data because the PE conversion would
 * otherwise drop it.
 */
OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

SECTIONS
{
	. = 0;
	ImageBase = .;
	.hash : { *(.hash) }
	.gnu.hash : { *(.gnu.hash) }

	. = ALIGN(4096);
	.text : {
		*(.text .text.*)
	}

	. = ALIGN(4096);
	.reloc : { *(.reloc) }

	. = ALIGN(4096);
	.data : {
		*(.rodata .rodata.*)
		*(.got .got.plt)
		*(.data .data.*)
		*(.bss .bss.*)
		*(COMMON)
	}

	. = ALIGN(4096);
	.dynamic : { *(.dynamic) }

	. = ALIGN(4096);
	.rela : { *(.rela.dyn) *(.rela.data*) *(.rela.got) }

	. = ALIGN(4096);
	.dynsym : { *(.dynsym) }
	. = ALIGN(4096);
	.dynstr : { *(.dynstr) }

	/DISCARD/ : { *(.eh_frame) *(.note*) *(.comment) *(.interp) }
}
