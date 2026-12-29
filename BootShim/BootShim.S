_Head:
	/* Set _Entry address (offset 0x00, 4 bytes) */
	adr		x1, _Payload

	/* Jump to the real code (offset 0x04, 4 bytes) */
	b		_Start

	/* Fake Linux ARM64 kernel header (offset 0x08..0x3F) */

_StackBase:
	/* Text Offset (0x08) */
	.quad UEFI_BASE

_StackSize:
	/* Image Size (0x10) */
	.quad UEFI_SIZE

	/* Flags (0x18) */
	.quad 0

	/* Reserved (0x20) */
	.quad 0

	/* Reserved (0x28) */
	.quad 0

	/* Reserved (0x30) */
	.quad 0

	/* ARM64 Magic (0x38) */
	.ascii "ARM\x64"

	/* Reserved (0x3C) */
	.long 0

_Start:
	/* Save StockABL FDT handoff address (x0) to UEFI RESV + 0x10080 (0xA7EE9080)
	 * so unmodified upstream EDK2 ArmPlatformPkg/PeilessSec needs zero FDT hooks. */
	mov		x7, #0x9080
	movk		x7, #0xA7EE, lsl #16
	mov		w8, #0x4648
	movk		w8, #0x5444, lsl #16	/* 'HFDT' */
	str		w8, [x7, #0]
	str		wzr, [x7, #4]
	str		x0, [x7, #8]
	dsb		sy

	mov		x4, x1
	ldr		x5, _StackBase
	cmp		x4, x5
	beq		_Entry
	ldr		x6, _StackSize

_CopyLoop:
	ldp		x2, x3, [x4], #16
	stp		x2, x3, [x5], #16
	subs		x6, x6, #16
	b.ne		_CopyLoop
	ldr		x5, _StackBase

_Entry:
	mov		x0, xzr
	mov		x1, xzr
	mov		x2, xzr
	mov		x3, xzr
	br		x5

_Dead:
	/* We should never get here */
	b		_Dead

.text
.align 4

_Payload:
	/* Your code will get ran right after this binary */
