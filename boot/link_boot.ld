/* Route I: IAP bootloader linker script (CH32V208).
 *
 * BOOT lives at 0x0000-0x5FFF (24K) and is never written at runtime.
 * Partition map must stay in sync with APP/include/ota.h:
 *   0x0000-0x5FFF  BOOT     24K
 *   0x6000-0x6FFF  META      4K  (append-only update log)
 *   0x7000-0x42FFF APP     240K  (linked from HAL/Link.ld at OTA_APP_BASE)
 *   0x43000-0x69FFF STAGING 156K (0x6A000.. are reserved config pages)
 *
 * 24K is what Ed25519 verification (Monocypher, RFC 8032) + the DEFLATE
 * decoder + CRC32/META + flash driver cost with -Os (measured ~19K).
 *
 * inflate_raw() keeps its 32K sliding window on the stack and Monocypher's
 * Ed25519 verification adds a few KB, so the boot stack is 48K.  That leaves
 * 16K of RAM for .data/.bss (the boot uses a few hundred bytes).
 */
ENTRY( _start )

__stack_size = 49152;
PROVIDE( _stack_size = __stack_size );

MEMORY
{
	BOOT (rx) : ORIGIN = 0x00000000, LENGTH = 24K
	RAM (xrw) : ORIGIN = 0x20000000, LENGTH = 64K
}

SECTIONS
{
	.init :
	{
		_sinit = .;
		. = ALIGN(4);
		KEEP(*(SORT_NONE(.init)))
		. = ALIGN(4);
		_einit = .;
	} >BOOT AT>BOOT

	.vector :
	{
		*(.vector);
		. = ALIGN(64);
		KEEP(*(SORT_NONE(.handle_reset)))
	} >BOOT AT>BOOT

	.text :
	{
		. = ALIGN(4);
		*(.text .text.*)
		*(.rodata .rodata.*)
		*(.srodata .srodata.*)
		*(.glue_7)
		*(.glue_7t)
		*(.gnu.linkonce.t.*)
		*(.gnu.linkonce.r.*)
		. = ALIGN(4);
	} >BOOT AT>BOOT

	PROVIDE( _etext = . );

	.dalign :
	{
		. = ALIGN(4);
		PROVIDE(_data_vma = .);
	} >RAM AT>BOOT

	.dlalign :
	{
		. = ALIGN(4);
		PROVIDE(_data_lma = .);
	} >BOOT AT>BOOT

	.data :
	{
		*(.data .data.*)
		. = ALIGN(8);
		PROVIDE( __global_pointer$ = . + 0x800 );
		*(.sdata .sdata.*)
		. = ALIGN(8);
		*(.srodata.cst16)
		*(.srodata.cst8)
		*(.srodata.cst4)
		*(.srodata.cst2)
		. = ALIGN(4);
		PROVIDE( _edata = . );
	} >RAM AT>BOOT

	.bss :
	{
		. = ALIGN(4);
		PROVIDE( _sbss = . );
		*(.sbss*)
		*(.gnu.linkonce.sb.*)
		*(.bss*)
		*(.gnu.linkonce.b.*)
		*(COMMON*)
		. = ALIGN(4);
		PROVIDE( _ebss = . );
		*(.noinit .noinit.*)
	} >RAM AT>BOOT

	PROVIDE( _end = _ebss );
	PROVIDE( end = . );

	.stack ORIGIN(RAM) + LENGTH(RAM) - __stack_size :
	{
		PROVIDE( _heap_end = . );
		. = ALIGN(4);
		PROVIDE( _susrstack = . );
		. = . + __stack_size;
		PROVIDE( _eusrstack = . );
	} >RAM

	/* The bootloader must fit in its 16K partition. */
	ASSERT( _etext - ORIGIN(BOOT) <= LENGTH(BOOT), "BOOT image overflows the 24K boot partition")
}
