/* SPDX-License-Identifier: GPL-2.0 */
/*
 * RG52 Mini: 32-bit ARM code (an emulated console's) run by a thread of a 64-bit process
 * (see arch/arm64/kernel/rg52_nce.c).
 *
 * The interface, through prctl(2):
 *   prctl(PR_RG52_NCE_VERSION, 0, 0, 0, 0)  -> RG52_NCE_VERSION (-EINVAL: not this kernel)
 *   prctl(PR_RG52_NCE_RUN, &run, 0, 0, 0)    -> RG52_NCE_EXIT_* once the guest stops
 *   prctl(PR_RG52_NCE_RUN2, &run, 0, 0, 0)   -> the same with the whole run block (version 2:
 *                                               the instruction counter, passed breakpoints)
 *   prctl(PR_RG52_NCE_KICK, tid, 0, 0, 0)    -> 0: the thread tid of this process stops its
 *                                               guest (or its next run returns at once)
 *   prctl(PR_RG52_NCE_WATCH, op, ...)        -> the write watch (below); -EINVAL: a kernel
 *                                               without it
 *
 * The same calls without prctl's way: system call RG52_NCE_SYSCALL_NR of a 64-bit thread, the
 * option in x0 and its arguments in x1-x4. With nothing watching the thread's system calls
 * (ptrace, seccomp, audit, syscall tracepoints) it goes from the system call entry straight to
 * the call (do_el0_svc); with something watching it takes the usual way, seen by all of them. A
 * kernel without it answers -ENOSYS. RG52_NCE_VERSION stays 2: an emulator that knows only 1 and
 * 2 still runs its guest here; what came later is asked for by trying it.
 */
#ifndef __ASM_RG52_NCE_H
#define __ASM_RG52_NCE_H

#include <linux/types.h>

#define PR_RG52_NCE_VERSION	0x52474e00
#define PR_RG52_NCE_RUN		0x52474e01
#define PR_RG52_NCE_KICK	0x52474e02
#define PR_RG52_NCE_RUN2	0x52474e03
#define PR_RG52_NCE_WATCH	0x52474e04

#define RG52_NCE_VERSION	2

/* ('RG': outside the kernel's system call numbers) */
#define RG52_NCE_SYSCALL_NR	0x5247

/*
 * The write watch: which of some pages of the process were written since they were last armed,
 * found without a stop of the guest and without a signal. One process at a time; it ends with
 * the process's address space (exit, exec).
 *   (PR_RG52_NCE_WATCH, RG52_NCE_WATCH_START, bitmap)  a page of the process (page aligned) is
 *       the bitmap the kernel sets the pages' bits in; the process reads and clears them
 *   (PR_RG52_NCE_WATCH, RG52_NCE_WATCH_SET, list, n)   struct rg52_nce_watch_page[n]
 *       (n <= RG52_NCE_WATCH_MAX): pages armed (again) or let go; -> the number of page table
 *       entries made read-only
 *   (PR_RG52_NCE_WATCH, RG52_NCE_WATCH_STOP)           the end of it
 * Arming a page takes the write permission out of its page table entries in this process (the
 * mapping keeps it); its next write faults, the fault sets the page's bit and is then resolved as
 * any write fault of the mapping (the entry is writable again). So does anything else that may
 * let the page be written without such a fault: an entry put in (a fault, a fault-around, the
 * page's return from swap or migration) or made writable (mprotect). A bit means: written, or
 * writable unseen, at least once since the page was last armed (a read may set it too); a clear
 * bit means not written since. Only shared mappings (MAP_SHARED) are armed. Several addresses
 * (mappings of the same memory) may share a bit. Writes not made through this process's page
 * tables (another process's, a device's) are not seen.
 */
#define RG52_NCE_WATCH_START	1
#define RG52_NCE_WATCH_SET	2
#define RG52_NCE_WATCH_STOP	3
#define RG52_NCE_WATCH_MAX	4096

struct rg52_nce_watch_page {
	__u64 addr;	/* an address in the page */
	__u32 bit;	/* its bit in the bitmap (< 32768: one page of bits) */
	__u32 on;	/* 1: armed (again); 0: no longer watched (its entry stays as it is) */
};

struct rg52_nce_run {
	/* in and out: r0-r14, and the pc in r[15] */
	__u32 r[16];
	/* in and out: N Z C V Q, IT, GE and T are taken; the mode is always user */
	__u32 cpsr;
	/* in and out: TPIDRURW (CP15 c13, c0, 2), the thread register the guest may write */
	__u32 tpidrurw;
	/* in: TPIDRURO (CP15 c13, c0, 3), the read-only one */
	__u32 tpidruro;
	/* out: SVC: the immediate the exception syndrome gives; FAULT, OTHER: the signal */
	__u32 exit_value;
	/* out: the exception syndrome (0 for SIGNAL, BUDGET, KICK) */
	__u64 esr;
	/* out: FAULT: the address */
	__u64 far;
	/* in: the guest is stopped after this much time (0: no limit) */
	__u64 budget_ns;
	/* PR_RG52_NCE_RUN2 only (PR_RG52_NCE_RUN takes the block up to here): */
	/* in: a perf event of the calling thread (perf_event_open, pid 0, cpu -1, not inherited)
	 * that counts its user mode instructions, read by the kernel as the guest starts and
	 * stops; -1: none */
	__s32 counter_fd;
	/* out: breakpoints (BKPT, ARM state) whose condition did not hold: the kernel passed over
	 * them as the console's CPU does, and the guest ran on */
	__u32 bkpt_passed;
	/* out: what the counter counted while the guest ran (0 without one) */
	__u64 instructions;
};

#define RG52_NCE_RUN_SIZE_V1	104

/* What stopped the guest. Its registers are in the run block; the pc is the instruction
 * that faulted, or the one after an SVC. */
#define RG52_NCE_EXIT_SVC	1	/* an SVC instruction */
#define RG52_NCE_EXIT_FAULT	2	/* an access no mapping allows (SIGSEGV, SIGBUS) */
#define RG52_NCE_EXIT_OTHER	3	/* any other signal the guest would have got (SIGILL, SIGTRAP...) */
#define RG52_NCE_EXIT_SIGNAL	4	/* a signal came for the thread: it is delivered as prctl returns */
#define RG52_NCE_EXIT_BUDGET	5	/* the time budget is over */
#define RG52_NCE_EXIT_KICK	6	/* PR_RG52_NCE_KICK */

#ifdef __KERNEL__
#include <linux/compiler.h>

struct pt_regs;
struct task_struct;
struct mm_struct;

#ifdef CONFIG_COMPAT
long rg52_nce_prctl(int option, unsigned long arg2, unsigned long arg3,
		    unsigned long arg4, unsigned long arg5);
void rg52_nce_svc(struct pt_regs *regs, unsigned long esr);
bool rg52_nce_signal(int signo, unsigned long far);
void rg52_nce_resume(struct pt_regs *regs);
void rg52_nce_recheck(void);
void rg52_nce_release(struct task_struct *task);
void rg52_nce_fork(struct task_struct *p);
void rg52_nce_exec(void);
/* the write watch: the address space it is on (NULL: none) */
extern struct mm_struct *rg52_nce_watch_mm;
void rg52_nce_watch_fault(struct mm_struct *mm, unsigned long addr);
void rg52_nce_watch_mm_gone(struct mm_struct *mm);
/*
 * The page at addr in mm may be written from now on without a fault: its entry is put in (it
 * may be writable), made writable, or written by a write fault. An armed page's bit is set.
 */
static inline void rg52_nce_watch_pte(struct mm_struct *mm, unsigned long addr)
{
	if (unlikely(READ_ONCE(rg52_nce_watch_mm) == mm))
		rg52_nce_watch_fault(mm, addr);
}
#else
static inline long rg52_nce_prctl(int option, unsigned long arg2, unsigned long arg3,
				  unsigned long arg4, unsigned long arg5)
{
	return -EINVAL;
}
static inline void rg52_nce_release(struct task_struct *task) { }
static inline void rg52_nce_fork(struct task_struct *p) { }
static inline void rg52_nce_exec(void) { }
static inline void rg52_nce_watch_mm_gone(struct mm_struct *mm) { }
static inline void rg52_nce_watch_pte(struct mm_struct *mm, unsigned long addr) { }
#endif
#endif /* __KERNEL__ */

#endif /* __ASM_RG52_NCE_H */
