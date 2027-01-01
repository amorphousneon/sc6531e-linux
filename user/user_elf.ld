ENTRY(_start)
SECTIONS {
	. = 0x00010000;
	.text : ALIGN(4096) {
		*(.text.start)
		*(.text .text.*)
		KEEP(*(.rodata.applets))
		*(.rodata .rodata.*)
	}
	.data : ALIGN(4096) {
		*(.data .data.*)
	}
	.bss : ALIGN(16) {
		*(.bss .bss.*)
		*(COMMON)
	}
	/DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) *(.eh_frame*) }
}
