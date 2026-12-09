/*
 * sweet boot shim entry: arm64 Linux Image header so Qualcomm ABL treats
 * us like a kernel. ABL enters at EL1, MMU/D-cache off, x0 = DTB pointer.
 */
	.section .text.head, "ax"
	.globl _head
_head:
	b	_start			/* code0 */
	.long	0			/* code1 */
	.quad	0			/* text_offset */
	.quad	_end			/* image_size (linked at 0) */
	.quad	0xa			/* flags: LE, 4K pages, place anywhere */
	.quad	0			/* res2 */
	.quad	0			/* res3 */
	.quad	0			/* res4 */
	.ascii	"ARM\x64"		/* magic */
	.long	0			/* res5 (PE offset) */

	.text
	.globl _start
_start:
	msr	daifset, #0xf
	mov	x19, x0			/* DTB pointer from LK/ATF */
	ic	iallu
	dsb	sy
	isb
	msr	spsel, #1
	adr	x1, _stack_top
	mov	sp, x1
	adr	x1, vectors
	mrs	x2, CurrentEL
	cmp	x2, #(2 << 2)
	b.ne	0f
	msr	vbar_el2, x1
0:	msr	vbar_el1, x1
	isb
	/* zero .bss */
	adr	x1, _bss_start
	adr	x2, _bss_end
1:	cmp	x1, x2
	b.hs	2f
	str	xzr, [x1], #8
	b	1b
2:	mov	x0, x19
	bl	shim_main
3:	wfe
	b	3b

/* PSCI CPU_ON target. x0 = context id = cpu index (1..7). */
	.globl secondary_entry
secondary_entry:
	msr	daifset, #0xf
	msr	spsel, #1
	adr	x1, _sec_stacks
	add	x1, x1, x0, lsl #12
	add	x1, x1, #0x1000
	mov	sp, x1
	adr	x1, vectors
	mrs	x2, CurrentEL
	cmp	x2, #(2 << 2)
	b.ne	0f
	msr	vbar_el2, x1
0:	msr	vbar_el1, x1
	isb
	bl	secondary_main
4:	wfe
	b	4b

/*
 * Jump to XNU physical entry point in AArch64 EL1h (MMU/caches off, DAIF masked).
 *   x0 = entry_pa
 *   x1 = boot_args_pa
 *
 * MediaTek MT6768 ATF hands off to LK's 64-bit kernel at EL2 (CurrentEL == 2),
 * whereas XNU's _start_first_cpu expects EL1h (configuring SCTLR_EL1/TTBR*_EL1).
 * If entered at EL2, configure clean EL2 pass-through (AArch64 EL1, 13 MHz timer,
 * VPIDR/VMPIDR, FP/SIMD, GICv3 ICC_SRE_EL2, SCTLR_EL1) and ERET to EL1h; if
 * already at EL1 (e.g. QEMU virt without virtualization=on), branch directly.
 */
	.globl drop_el2_to_el1_and_jump
drop_el2_to_el1_and_jump:
	msr	daifset, #0xf
	mrs	x2, CurrentEL
	cmp	x2, #(2 << 2)
	b.ne	.Ljump_el1

	/* EL1 execution state = AArch64, Stage-2 off, no EL2 traps */
	mov	x2, #(1 << 31)
	msr	hcr_el2, x2

	/* Permit EL1/EL0 access to 13 MHz physical counter & timer; zero virtual offset */
	mrs	x2, cnthctl_el2
	orr	x2, x2, #3		/* EL1PCEN | EL1PCTEN */
	msr	cnthctl_el2, x2
	msr	cntvoff_el2, xzr

	/* Mirror hardware MIDR_EL1 (0x411FD050) and MPIDR_EL1 (0x81000000) into EL1 reads */
	mrs	x2, midr_el1
	msr	vpidr_el2, x2
	mrs	x2, mpidr_el1
	msr	vmpidr_el2, x2

	/* Disable FP/SIMD, system-register, PMU/debug, and Stage-2 traps to EL2 */
	mov	x2, #0x33ff
	msr	cptr_el2, x2
	msr	hstr_el2, xzr
	msr	mdcr_el2, xzr
	msr	vttbr_el2, xzr

	/* Permit EL1 access to GICv3 CPU interface sysregs (ICC_SRE_EL1, etc.) when present */
	mrs	x2, id_aa64pfr0_el1
	ubfx	x2, x2, #24, #4
	cbz	x2, 1f
	mrs	x2, s3_4_c12_c9_5	/* ICC_SRE_EL2 */
	orr	x2, x2, #1		/* SRE (bit 0) */
	orr	x2, x2, #8		/* Enable (bit 3) */
	msr	s3_4_c12_c9_5, x2
	isb
1:
	/* Known Armv8 SCTLR_EL1 reset state: RES1 bits set, MMU/D-cache/I-cache off, LE */
	mov	x2, #0x0800
	movk	x2, #0x30d0, lsl #16	/* 0x30d00800 */
	msr	sctlr_el1, x2

	dsb	sy
	ic	iallu
	dsb	sy
	isb

	mov	x2, #0x3c5		/* EL1h (SP_EL1), DAIF masked */
	msr	spsr_el2, x2
	msr	elr_el2, x0
	mov	x0, x1
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	isb
	eret

.Ljump_el1:
	dsb	sy
	ic	iallu
	dsb	sy
	isb
	mov	x16, x0
	mov	x0, x1
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x16

/*
 * Exception vectors. Each slot stashes x29/x30, loads its slot number
 * and jumps to the common path, which saves x0-x28 and calls
 * exc_handler(slot, regs). IRQs return; everything else ends in the
 * on-screen panic.
 */
.macro vent slot
	.balign	0x80
	stp	x29, x30, [sp, #-16]!
	mov	x29, #\slot
	b	exc_common
.endm

	.balign	0x800
	.globl vectors
vectors:
	vent 0
	vent 1
	vent 2
	vent 3
	vent 4
	vent 5
	vent 6
	vent 7
	vent 8
	vent 9
	vent 10
	vent 11
	vent 12
	vent 13
	vent 14
	vent 15

exc_common:
	sub	sp, sp, #(30 * 8)
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	ldr	x0, [sp, #(30 * 8 + 8)]	/* saved x30 (LR) from vent macro */
	stp	x28, x0, [sp, #224]
	mov	x0, x29
	mov	x1, sp
	bl	exc_handler
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldr	x28, [sp, #224]
	add	sp, sp, #(30 * 8)
	ldp	x29, x30, [sp], #16
	eret
