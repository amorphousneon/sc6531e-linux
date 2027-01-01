/* Self-contained SC6531E boot stub linker script for fpmenu (/fpbin/sc6531e-linux.bin) */
OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)

IMAGE_START = 0x04000000;
SRAM_STACK  = 0x40008ff0;

ENTRY(_start)
SECTIONS {
	. = IMAGE_START;
	.text : {
		__image_start = .;
		*(.text._start)
		*(.text .text.*)
		*(.rodata .rodata.*)
		. = ALIGN(4);
		__payload_start = .;
		*(.payload.zimage)
		. = ALIGN(16);
		__payload_zimage_end = .;
		*(.payload.dtb)
		. = ALIGN(16);
		__payload_dtb_end = .;
		*(.payload.romfs)
		. = ALIGN(16);
		__payload_romfs_end = .;
		__image_end = .;
	}
	.data : {
		*(.data .data.*)
	}
	.bss : ALIGN(4) {
		__bss_start = .;
		*(.bss .bss.*)
		*(COMMON)
		. = ALIGN(4);
		__bss_end = .;
	}
	ASSERT(__payload_start <= 0x04008000, "boot stub overlaps Linux Image destination 0x04008000")
	ASSERT(__bss_end <= 0x041f0000, "sc6531e-linux .bss overlaps LZMA_TMP_BUF 0x041f0000")
	/DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) *(.eh_frame*) }
}
