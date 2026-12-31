ENTRY( _start )

__stack_size = 2048;

PROVIDE( _stack_size = __stack_size );


MEMORY
{  
/* CH32V20x_D6 - CH32V203F6-CH32V203G6-CH32V203C6 */
/*
	FLASH (rx) : ORIGIN = 0x00000000, LENGTH = 32K
	RAM (xrw) : ORIGIN = 0x20000000, LENGTH = 10K
*/ 

/* CH32V20x_D6 - CH32V203K8-CH32V203C8-CH32V203G8-CH32V203F8 */
/*
	FLASH (rx) : ORIGIN = 0x00000000, LENGTH = 64K
	RAM (xrw) : ORIGIN = 0x20000000, LENGTH = 20K
*/ 
  
/* CH32V20x_D8 - CH32V203RB
   CH32V20x_D8W - CH32V208x
   FLASH + RAM supports the following configuration
   FLASH-128K + RAM-64K
   FLASH-144K + RAM-48K
   FLASH-160K + RAM-32K
*/
	/* Route I partition map (see APP/include/ota.h): the application is linked
	   at OTA_APP_BASE = 0x7000.  BOOT (24K) and META (4K) sit below it. */
	FLASH (rx) : ORIGIN = 0x00007000, LENGTH = 240K
	BLENAMECFG (rx) : ORIGIN = 0x0006D000, LENGTH = 4K
	DEFTCFG (rx) : ORIGIN = 0x0006E000, LENGTH = 4K
	USBMODECFG (rx) : ORIGIN = 0x0006F000, LENGTH = 4K
	/* Runtime-profile overlay script: RAM is split so the linker itself
	   rejects a data+overlay+bss layout that would reach the reserved
	   2 KB stack (ASSERT is not available in the MRS GCC 8.2 linker). */
	RAM (xrw) : ORIGIN = 0x20000000, LENGTH = 62K
	STACK (rw) : ORIGIN = 0x2000F800, LENGTH = 2K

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
	} >FLASH AT>FLASH

  .vector :
  {
      *(.vector);
	  . = ALIGN(64);
		KEEP(*(SORT_NONE(.handle_reset)))
  } >FLASH AT>FLASH
  
     .highcode : 
    {
        . = ALIGN(4);
        *(.highcode);
        *(.highcode.*);
		. = ALIGN(4); 
    } >FLASH AT>FLASH
    
	.text :
	{
		. = ALIGN(4);

        EXCLUDE_FILE (*wchble.a) *(.text .text*)
       
		*(.text)
		*(.text.*)
        KEEP(*(.text.ble_ll_fixup)) /* post-link LL workaround trampoline; kept for tools/patch_ll_*.py */
		*(.rodata)
		*(.rodata*)
  		*(.sdata2.*)
		*(.glue_7)
		*(.glue_7t)
		*(.gnu.linkonce.t.*)
		. = ALIGN(4);
	} >FLASH AT>FLASH 

	.fini :
	{
		KEEP(*(SORT_NONE(.fini)))
		. = ALIGN(4);
	} >FLASH AT>FLASH

	PROVIDE( _etext = . );
	PROVIDE( _eitcm = . );	

	.preinit_array  :
	{
	  PROVIDE_HIDDEN (__preinit_array_start = .);
	  KEEP (*(.preinit_array))
	  PROVIDE_HIDDEN (__preinit_array_end = .);
	} >FLASH AT>FLASH 
	
	.init_array     :
	{
	  PROVIDE_HIDDEN (__init_array_start = .);
	  KEEP (*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
	  KEEP (*(.init_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o ) .ctors))
	  PROVIDE_HIDDEN (__init_array_end = .);
	} >FLASH AT>FLASH 
	
	.fini_array     :
	{
	  PROVIDE_HIDDEN (__fini_array_start = .);
	  KEEP (*(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))
	  KEEP (*(.fini_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o ) .dtors))
	  PROVIDE_HIDDEN (__fini_array_end = .);
	} >FLASH AT>FLASH 
	
	.ctors          :
	{
	  /* gcc uses crtbegin.o to find the start of
	     the constructors, so we make sure it is
	     first.  Because this is a wildcard, it
	     doesn't matter if the user does not
	     actually link against crtbegin.o; the
	     linker won't look for a file to match a
	     wildcard.  The wildcard also means that it
	     doesn't matter which directory crtbegin.o
	     is in.  */
	  KEEP (*crtbegin.o(.ctors))
	  KEEP (*crtbegin?.o(.ctors))
	  /* We don't want to include the .ctor section from
	     the crtend.o file until after the sorted ctors.
	     The .ctor section from the crtend file contains the
	     end of ctors marker and it must be last */
	  KEEP (*(EXCLUDE_FILE (*crtend.o *crtend?.o ) .ctors))
	  KEEP (*(SORT(.ctors.*)))
	  KEEP (*(.ctors))
	} >FLASH AT>FLASH 
	
	.dtors          :
	{
	  KEEP (*crtbegin.o(.dtors))
	  KEEP (*crtbegin?.o(.dtors))
	  KEEP (*(EXCLUDE_FILE (*crtend.o *crtend?.o ) .dtors))
	  KEEP (*(SORT(.dtors.*)))
	  KEEP (*(.dtors))
	} >FLASH AT>FLASH 

	.dalign :
	{
		. = ALIGN(4);
		PROVIDE(_data_vma = .);
	} >RAM AT>FLASH	

	.dlalign :
	{
		. = ALIGN(4); 
		PROVIDE(_data_lma = .);
	} >FLASH AT>FLASH

	.data :
	{
    	*(.gnu.linkonce.r.*)
    	*(.data .data.*)
    	*(.gnu.linkonce.d.*)
		. = ALIGN(8);
    	PROVIDE( __global_pointer$ = . + 0x800 );
    	*(.sdata .sdata.*)
    	*(.gnu.linkonce.s.*)
    	. = ALIGN(8);
    	*(.srodata.cst16)
    	*(.srodata.cst8)
    	*(.srodata.cst4)
    	*(.srodata.cst2)
    	*(.srodata .srodata.*)
    	. = ALIGN(4);
		PROVIDE( _edata = .);
	} >RAM AT>FLASH

	/* ------------------------------------------------------------------
	 * Shared overlay for mode-exclusive buffers.  Only used by runtime
	 * profile images (USB_WORK_MODE_RUNTIME_PROFILES=1, selected from
	 * build/makefile); the buffers are tagged with RAM_LANE_* in
	 * APP/include/ram_lanes.h.  Every lane is NOBITS and starts at the
	 * same base right after .data, so the link reserves only the largest
	 * lane instead of the sum of all modes:
	 *
	 *   base                       .ram_lane_ecm
	 *   base + SIZEOF(ecm)         .ram_lane_acm   \ never active together
	 *   base + SIZEOF(ecm)         .ram_lane_uac   /
	 *   base                       .ram_lane_ncm
	 *
	 * ECM runs together with ACM bridge (mode 7) and UAC (mode 5), hence
	 * the offset; NCM (mode 8) runs alone, hence the shared base.
	 * _sbss.._ebss spans the lanes plus .bss so the startup zero loop
	 * clears the whole overlay (and the regular .bss) in one pass.
	 * ------------------------------------------------------------------ */
	__ram_lane_base = ALIGN(ADDR(.data) + SIZEOF(.data), 8);
	PROVIDE( _sbss = __ram_lane_base );

	.ram_lane_ecm __ram_lane_base (NOLOAD) :
	{
		*(.ram_lane_ecm) *(.ram_lane_ecm.*)
	} >RAM

	.ram_lane_ncm __ram_lane_base (NOLOAD) :
	{
		*(.ram_lane_ncm) *(.ram_lane_ncm.*)
	} >RAM

	.ram_lane_acm __ram_lane_base + SIZEOF(.ram_lane_ecm) (NOLOAD) :
	{
		*(.ram_lane_acm) *(.ram_lane_acm.*)
	} >RAM

	.ram_lane_uac __ram_lane_base + SIZEOF(.ram_lane_ecm) (NOLOAD) :
	{
		*(.ram_lane_uac) *(.ram_lane_uac.*)
	} >RAM

	__ram_lane_aux_max = MAX(SIZEOF(.ram_lane_acm), SIZEOF(.ram_lane_uac));
	__ram_lane_a_end = __ram_lane_base + SIZEOF(.ram_lane_ecm) + __ram_lane_aux_max;
	__ram_lane_ncm_end = __ram_lane_base + SIZEOF(.ram_lane_ncm);
	__ram_bss_start = MAX(__ram_lane_a_end, __ram_lane_ncm_end);

	.bss __ram_bss_start :
	{
		. = ALIGN(4);
		*(.sbss*)
        *(.gnu.linkonce.sb.*)
		*(.bss*)
     	*(.gnu.linkonce.b.*)		
		*(COMMON*)
		. = ALIGN(4);
		PROVIDE( _ebss = .);
	} >RAM AT>FLASH

	PROVIDE( _end = _ebss);
	PROVIDE( end = . );
    .stack ORIGIN(STACK) :
    {
        PROVIDE( _heap_end = . );   
        . = ALIGN(4);
        PROVIDE(_susrstack = . );
        . = . + __stack_size;
        PROVIDE( _eusrstack = .);
    } >STACK

	/*.stack ORIGIN(RAM)+LENGTH(RAM) :
	{
        PROVIDE( _heap_end = . );   
		. = ALIGN(4);
		PROVIDE(_eusrstack = . );
	} >RAM  */
}
