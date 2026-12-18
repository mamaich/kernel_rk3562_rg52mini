// long nce_enter(struct rg52_nce_run *run, uint64_t d[32], uint32_t *fpscr, uint64_t option)
// Loads the guest's D0-D31 (V0-V15) and FPSCR, runs it (prctl PR_RG52_NCE_RUN), stores them
// back. The kernel gives every general register back as it was at the call except x0.
	.text
	.global nce_enter
	.type nce_enter, %function
nce_enter:
	stp	d8, d9, [sp, #-64]!
	stp	d10, d11, [sp, #16]
	stp	d12, d13, [sp, #32]
	stp	d14, d15, [sp, #48]
	mov	x9, x1
	mov	x10, x2
	ldp	q0, q1, [x9, #0]
	ldp	q2, q3, [x9, #32]
	ldp	q4, q5, [x9, #64]
	ldp	q6, q7, [x9, #96]
	ldp	q8, q9, [x9, #128]
	ldp	q10, q11, [x9, #160]
	ldp	q12, q13, [x9, #192]
	ldp	q14, q15, [x9, #224]
	ldr	w11, [x10]
	mov	w12, #0x009f
	movk	w12, #0xf800, lsl #16
	and	w12, w11, w12
	msr	fpsr, x12
	mov	w12, #0x9f00
	movk	w12, #0x07f7, lsl #16
	and	w12, w11, w12
	msr	fpcr, x12
	mov	x1, x0
	mov	x0, x3
	mov	x2, xzr
	mov	x3, xzr
	mov	x4, xzr
	mov	x8, #167
	svc	#0
	stp	q0, q1, [x9, #0]
	stp	q2, q3, [x9, #32]
	stp	q4, q5, [x9, #64]
	stp	q6, q7, [x9, #96]
	stp	q8, q9, [x9, #128]
	stp	q10, q11, [x9, #160]
	stp	q12, q13, [x9, #192]
	stp	q14, q15, [x9, #224]
	mrs	x11, fpsr
	mrs	x12, fpcr
	orr	w11, w11, w12
	str	w11, [x10]
	ldp	d10, d11, [sp, #16]
	ldp	d12, d13, [sp, #32]
	ldp	d14, d15, [sp, #48]
	ldp	d8, d9, [sp], #64
	ret
	.size nce_enter, .-nce_enter
