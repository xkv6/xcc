ENTRY(_start)
SECTIONS
{
	. = 0x400000 + SIZEOF_HEADERS;
	.text : { *(.text .text.*) }
	. = ALIGN(4096);
	.rodata : { *(.rodata .rodata.*) }
	. = ALIGN(4096);
	.data : { *(.data .data.*) *(.got .got.*) }
	.bss : { *(.bss .bss.*) *(COMMON) }
}
