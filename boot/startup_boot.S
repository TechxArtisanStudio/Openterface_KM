;/********************************** (C) COPYRIGHT *******************************
;* File Name          : startup_boot.S
;* Description        : Minimal startup for the Route I IAP bootloader.
;*
;* Same core bring-up as SRC/Startup/startup_ch32v20x_D8W.S, but with a tiny
;* vector table (every entry traps) because the bootloader never enables an
;* interrupt source.  It runs the application's SystemInit() so the boot code
;* executes at the same 96 MHz HSE clock as the app, then calls main().
;*******************************************************************************/

	.section	.init,"ax",@progbits
	.global	_start
	.align	1
_start:
	j	handle_reset

	.section	.vector,"ax",@progbits
	.align	1
_vector_base:
	.option norvc;
	.word   _start
	.rept   63
	.word   boot_fault
	.endr
	.option rvc;

	.section	.text.boot_fault,"ax",@progbits
	.weak	boot_fault
	.align	1
boot_fault:
	j	boot_fault

	.section	.text.handle_reset,"ax",@progbits
	.weak	handle_reset
	.align	1
handle_reset:
.option push
.option	norelax

	la gp, __global_pointer$
.option	pop
1:
	la sp, _eusrstack
2:
/* Load data section from flash to RAM */
	la a0, _data_lma
	la a1, _data_vma
	la a2, _edata
	bgeu a1, a2, 2f
1:
	lw t0, (a0)
	sw t0, (a1)
	addi a0, a0, 4
	addi a1, a1, 4
	bltu a1, a2, 1b
2:
/* Clear bss section */
	la a0, _sbss
	la a1, _ebss
	bgeu a0, a1, 2f
1:
	sw zero, (a0)
	addi a0, a0, 4
	bltu a0, a1, 1b
2:
/* Configure pipelining and instruction prediction */
	li t0, 0x1f
	csrw 0xbc0, t0
/* Enable interrupt nesting and hardware stack (same core config as the app) */
	li t0, 0x3
	csrw 0x804, t0
/* Vectored trap table */
	la t0, _vector_base
	ori t0, t0, 3
	csrw mtvec, t0

/* Do not use mret here: main() must run with interrupts disabled (reset
 * state), since the bootloader never clears PFIC pending bits or enables
 * any IRQ and the application expects a fresh core. */
	jal  SystemInit
	la t0, main
	jalr ra, t0, 0
3:
	j 3b
