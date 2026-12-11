/* Placed at 0x80212c08 (bl31 file offset 0x12c08, zero padding at the end of .text).
 * Called instead of the CI-700/NI-700 QoS init (0x80203d8c) from
 * sky1_bl31_common_platform_setup (0x80210bb4) and the resume path (0x8021142c).
 * Sets por_rnsam_secure_register_groups_override.mem_range (RN-SAM +0x980 bit 0)
 * on every RN-SAM, so non-secure firmware/OS can program non-hashed regions
 * (needed for a >16 GB x8 PCIe window at 0x20_00000000). Then tail-calls the QoS init.
 * Clobbers x0-x2 only (caller-saved); LR untouched. */
	.text
	.globl cave
cave:
	adr	x2, rnsams
1:	ldr	w0, [x2], #4
	cbz	w0, 2f
	ldr	x1, [x0, #0x980]
	orr	x1, x1, #1
	str	x1, [x0, #0x980]
	b	1b
2:	dsb	sy
	b	cave + (0x80203d8c - 0x80212c08)
	.balign 4
rnsams:
	.word 0x100b0000, 0x104b0000, 0x110b0000, 0x114b0000, 0x12090000
	.word 0x12490000, 0x124a0000, 0x13210000, 0x13290000, 0x13690000, 0x13620000
	.word 0
