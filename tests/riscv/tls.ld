ENTRY(_start)
SECTIONS
{
	. = 0x10000 + SIZEOF_HEADERS;
	.text : { *(.text .text.*) }
	.rodata : { *(.rodata .rodata.*) }
	. = ALIGN(4096);
	.tdata : {
		tls_start = .;
		*(.tdata .tdata.*)
		tls_data_end = .;
	}
	.tbss : { *(.tbss .tbss.*) }
	.data : { *(.data .data.*) }
	.bss : { *(.bss .bss.*) *(COMMON) }
}
