@ 32-bit guest code for nce-test: each piece at a fixed offset (see GUEST_* in nce-test.c).
	.syntax unified
	.arm
	.fpu vfpv3
	.text
base:
@ 0x000: r0 += r1, then a system call
	.org 0x000
	add	r0, r0, r1
	svc	#0x32
@ 0x040: a load from r3 (unmapped)
	.org 0x040
	ldr	r2, [r3]
	svc	#0x40
@ 0x080: the thread registers
	.org 0x080
	mrc	p15, 0, r0, c13, c0, 3
	mrc	p15, 0, r1, c13, c0, 2
	mcr	p15, 0, r2, c13, c0, 2
	svc	#1
@ 0x0c0: forever
	.org 0x0c0
1:	add	r0, r0, #1
	b	1b
@ 0x100: floating point
	.org 0x100
	vadd.f64 d0, d1, d2
	vmul.f32 s8, s9, s10
	vadd.f64 d31, d30, d29
	vmrs	r0, fpscr
	svc	#2
@ 0x140: Thumb
	.org 0x140
	.thumb
	adds	r0, #5
	svc	#3
	.arm
@ 0x180: an undefined instruction
	.org 0x180
	.word	0xe7f000f0
@ 0x1c0: forever, checking the thread registers against r4 (read-only) and r6, counting in r5
	.org 0x1c0
2:	mrc	p15, 0, r0, c13, c0, 3
	cmp	r0, r4
	bne	3f
	mrc	p15, 0, r0, c13, c0, 2
	cmp	r0, r6
	bne	3f
	vmov	r0, s0
	cmp	r0, r4
	bne	3f
	add	r5, r5, #1
	b	2b
3:	svc	#9
@ 0x240: a breakpoint
	.org 0x240
	bkpt	#0
@ 0x280: a system call, over and over
	.org 0x280
4:	svc	#0
	b	4b
@ 0x2c0: a store to read-only memory at r3
	.org 0x2c0
	str	r0, [r3]
	svc	#0x41
@ 0x300: two breakpoints whose condition (NE) does not hold, passed over by the kernel
@ (interface 2); r1 counts the instructions after them
	.org 0x300
	mov	r1, #0
	movs	r0, #0
	.word	0x11200071
	add	r1, r1, #1
	.word	0x11200071
	add	r1, r1, #1
	svc	#5
@ 0x340: a breakpoint whose condition (EQ) holds: a stop
	.org 0x340
	movs	r0, #0
	.word	0x01200072
	svc	#6
	.org 0x380
