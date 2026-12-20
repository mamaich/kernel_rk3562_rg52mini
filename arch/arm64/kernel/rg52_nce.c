// SPDX-License-Identifier: GPL-2.0
/*
 * RG52 Mini: 32-bit ARM code (an emulated console's) run by a thread of a 64-bit process.
 *
 * The thread calls prctl(PR_RG52_NCE_RUN, &run): the kernel keeps the thread's own registers,
 * puts the guest's in their place (r0-r14, pc, cpsr, the two thread registers) and returns to
 * user mode in AArch32 state at the guest's pc. The guest runs on the CPU like any 32-bit
 * program until something it cannot do by itself:
 *  - an SVC instruction (its system call);
 *  - what would have ended in a signal for a 32-bit program: an access no mapping allows, an
 *    undefined instruction, a breakpoint;
 *  - a signal for the thread (the process's own, a debugger's, a kill);
 *  - the end of the time budget given with the run, or PR_RG52_NCE_KICK from another thread.
 * A breakpoint (BKPT, ARM state) whose condition does not hold is no stop: the console's CPU
 * passes over it, so the kernel does the same and the guest runs on.
 * Then the guest's registers go back to the run block, the thread's own come back, and prctl
 * returns why. Interrupts, preemption, migration and the page faults the mm resolves (the
 * guest's memory is the process's own mappings) happen behind the guest's back as for any
 * program; no exit is made for them.
 *
 * Not touched: the floating point and SIMD registers. The caller loads the guest's before the
 * call (D0-D31 are V0-V15, FPSCR is FPSR and FPCR) and stores them after it; the kernel keeps
 * them across a context switch as it keeps every task's.
 *
 * While the guest runs (TIF_NCE):
 *  - TPIDRRO_EL0 holds the guest's TPIDRURO (kept in thread.uw.tp2_value, which a 64-bit task
 *    does not use; tls_thread_switch puts it back), TPIDR_EL0 its TPIDRURW (saved by
 *    tls_thread_switch into tp_value as for any task); the thread's own TPIDR_EL0 is kept in
 *    the slot and put back at the exit.
 *  - pt_regs hold the guest's registers: the thread's are in the slot.
 *
 * The slot (thread.rg52_nce) is the thread's own, made at its first run and freed at its exec
 * (flush_thread) or end (release_thread); a new thread starts without one and without TIF_NCE
 * (copy_thread). Kicks and the budget's end are bits of thread.rg52_nce_flags, so a kick to a
 * thread that has not run a guest yet is kept for its first run.
 */

#include <linux/compat.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/perf_event.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/signal.h>
#include <linux/slab.h>
#include <linux/tracehook.h>
#include <linux/uaccess.h>

#include <asm/cpufeature.h>
#include <asm/ptrace.h>
#include <asm/rg52_nce.h>
#include <asm/sysreg.h>

/* bits of thread.rg52_nce_flags: a kick needs no slot (one before the first run is kept) */
#define NCE_BUDGET_OVER	0
#define NCE_KICKED	1

/* What the CPU state of a guest may hold: N Z C V Q, IT[1:0], GE, IT[7:2], T */
#define NCE_CPSR_KEPT	0xfe0ffc20u

/* What a thread keeps for its guest (thread.rg52_nce), from its first run to its exec or end */
struct rg52_nce_slot {
	struct task_struct *task;
	struct rg52_nce_run __user *run;
	/* the thread's own registers while its guest runs */
	struct user_pt_regs host;
	u64 host_tpidr;
	struct hrtimer timer;
	/* an exit a signal of the guest's asked for, made on the way back to user mode */
	u32 pending;
	u32 pending_value;
	u64 pending_esr;
	u64 pending_far;
	/* PR_RG52_NCE_RUN2: the whole run block goes back */
	bool v2;
	u32 bkpt_passed;
	/* the thread's instruction counter (counter_fd of the run block) and its count at the
	 * start of the run */
	int counter_fd;
	struct file *counter_file;
	struct perf_event *counter;
	u64 count_from;
};

/* A bit for the thread's guest: it stops on the way back to user mode (rg52_nce_resume) */
static void nce_notify(struct task_struct *task, int bit)
{
	set_bit(bit, &task->thread.rg52_nce_flags);
	/* (seen by rg52_nce_recheck once it sees TIF_NOTIFY_RESUME cleared) */
	smp_mb__after_atomic();
	set_notify_resume(task);
}

static enum hrtimer_restart nce_budget_over(struct hrtimer *timer)
{
	struct rg52_nce_slot *s = container_of(timer, struct rg52_nce_slot, timer);

	/* (the timer is cancelled before the slot goes: the task is there) */
	nce_notify(s->task, NCE_BUDGET_OVER);
	return HRTIMER_NORESTART;
}

/* The slot of the current thread, made at its first run */
static struct rg52_nce_slot *nce_slot_get(void)
{
	struct rg52_nce_slot *s = current->thread.rg52_nce;

	if (s)
		return s;
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return NULL;
	s->task = current;
	s->counter_fd = -1;
	hrtimer_init(&s->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	s->timer.function = nce_budget_over;
	current->thread.rg52_nce = s;
	return s;
}

static void nce_counter_drop(struct rg52_nce_slot *s)
{
	if (s->counter_file)
		fput(s->counter_file);
	s->counter_file = NULL;
	s->counter = NULL;
	s->counter_fd = -1;
}

/* The counter the run block names, kept from one run to the next while it is the same fd */
static void nce_counter_take(struct rg52_nce_slot *s, int fd)
{
	struct file *file;

	if (fd < 0) {
		nce_counter_drop(s);
		return;
	}
	if (s->counter_file && fd == s->counter_fd) {
		bool same;

		/* (the same number names another file once the process closed it and opened
		 * another) */
		rcu_read_lock();
		same = fcheck(fd) == s->counter_file;
		rcu_read_unlock();
		if (same)
			return;
	}
	nce_counter_drop(s);
	file = perf_event_get(fd);
	if (IS_ERR(file))
		return;
	s->counter_file = file;
	s->counter = (struct perf_event *)perf_get_event(file);
	s->counter_fd = fd;
}

/* The counter's value (0 without one; one that cannot be read here is given up) */
static u64 nce_counter_read(struct rg52_nce_slot *s)
{
	u64 value = 0;

	if (s->counter && perf_event_read_local(s->counter, &value, NULL, NULL)) {
		s->counter = NULL;
		value = 0;
	}
	return value;
}

/* Whether ARM condition `cond` (0-13) holds for the flags in `pstate` */
static bool nce_cond_holds(u32 cond, u64 pstate)
{
	const bool n = pstate & PSR_AA32_N_BIT, z = pstate & PSR_AA32_Z_BIT;
	const bool c = pstate & PSR_AA32_C_BIT, v = pstate & PSR_AA32_V_BIT;
	bool r;

	switch (cond >> 1) {
	case 0: r = z; break;
	case 1: r = c; break;
	case 2: r = n; break;
	case 3: r = v; break;
	case 4: r = c && !z; break;
	case 5: r = n == v; break;
	case 6: r = !z && n == v; break;
	default: return true;
	}
	return (cond & 1) ? !r : r;
}

/* The thread is gone (release_thread), or execs (rg52_nce_exec): its slot goes. */
void rg52_nce_release(struct task_struct *task)
{
	struct rg52_nce_slot *s = task->thread.rg52_nce;

	if (!s)
		return;
	task->thread.rg52_nce = NULL;
	hrtimer_cancel(&s->timer);
	nce_counter_drop(s);
	kfree(s);
}

/* copy_thread: the new thread's copy of thread_struct is the parent's */
void rg52_nce_fork(struct task_struct *p)
{
	clear_tsk_thread_flag(p, TIF_NCE);
	p->thread.rg52_nce = NULL;
	p->thread.rg52_nce_flags = 0;
}

/*
 * flush_thread, at an exec: no guest and no slot go into the new program (a thread back in
 * 64-bit state with TIF_NCE set, by a debugger, could otherwise have its old registers loaded
 * into it by the next exit). tls_thread_flush puts the thread registers right after this.
 */
void rg52_nce_exec(void)
{
	if (test_thread_flag(TIF_NCE)) {
		/* (the guest's read-only thread register: tls_thread_flush leaves it for a 64-bit task) */
		preempt_disable();
		clear_thread_flag(TIF_NCE);
		current->thread.uw.tp2_value = 0;
		write_sysreg(0, tpidrro_el0);
		preempt_enable();
	}
	current->thread.rg52_nce_flags = 0;
	rg52_nce_release(current);
}

/*
 * TIF_NCE set in a thread that is in 64-bit state (a debugger wrote its registers while it
 * was stopped in the guest): no guest any more. The registers stay the debugger's; the thread
 * gets its own TPIDR_EL0 back. Process context, interrupts on.
 */
static void nce_drop(struct rg52_nce_slot *s)
{
	hrtimer_try_to_cancel(&s->timer);
	s->pending = 0;
	preempt_disable();
	write_sysreg(s->host_tpidr, tpidr_el0);
	current->thread.uw.tp_value = s->host_tpidr;
	write_sysreg(0, tpidrro_el0);
	clear_thread_flag(TIF_NCE);
	preempt_enable();
}

/*
 * Back to the thread: the guest's registers to the run block, the thread's own to pt_regs,
 * prctl's result `reason`. Process context, interrupts on.
 */
static void nce_leave(struct pt_regs *regs, struct rg52_nce_slot *s, u32 reason, u32 value,
		      u64 esr, u64 far)
{
	struct rg52_nce_run out;
	int i;

	if (s->v2) {
		out.instructions = s->counter ? nce_counter_read(s) - s->count_from : 0;
		out.bkpt_passed = s->bkpt_passed;
	}
	hrtimer_try_to_cancel(&s->timer);
	for (i = 0; i < 15; i++)
		out.r[i] = lower_32_bits(regs->regs[i]);
	out.r[15] = lower_32_bits(regs->pc);
	out.cpsr = lower_32_bits(regs->pstate);
	out.exit_value = value;
	out.esr = esr;
	out.far = far;

	preempt_disable();
	out.tpidrurw = lower_32_bits(read_sysreg(tpidr_el0));
	write_sysreg(s->host_tpidr, tpidr_el0);
	current->thread.uw.tp_value = s->host_tpidr;
	write_sysreg(0, tpidrro_el0);
	clear_thread_flag(TIF_NCE);
	preempt_enable();

	memcpy(regs->regs, s->host.regs, sizeof(regs->regs));
	regs->sp = s->host.sp;
	regs->pc = s->host.pc;
	regs->pstate = s->host.pstate;
	regs->syscallno = NO_SYSCALL;
	regs->regs[0] = reason;

	/* (r, cpsr, tpidrurw: the first 18 words; tpidruro stays; then exit_value, esr, far) */
	if (copy_to_user(s->run, &out, offsetof(struct rg52_nce_run, tpidruro)) ||
	    copy_to_user(&s->run->exit_value, &out.exit_value,
			 offsetof(struct rg52_nce_run, budget_ns) -
				 offsetof(struct rg52_nce_run, exit_value)) ||
	    (s->v2 && copy_to_user(&s->run->bkpt_passed, &out.bkpt_passed,
				   sizeof(out) - offsetof(struct rg52_nce_run, bkpt_passed))))
		force_sig(SIGSEGV);
}

static long nce_run(struct rg52_nce_run __user *run, bool v2)
{
	struct pt_regs *regs = current_pt_regs();
	struct rg52_nce_run in;
	struct rg52_nce_slot *s;
	unsigned long *flags = &current->thread.rg52_nce_flags;
	u32 pc;
	int i;

	if (is_compat_task() || !system_supports_32bit_el0())
		return -EINVAL;
	BUILD_BUG_ON(offsetof(struct rg52_nce_run, counter_fd) != RG52_NCE_RUN_SIZE_V1);
	in.counter_fd = -1;
	if (copy_from_user(&in, run, v2 ? sizeof(in) : RG52_NCE_RUN_SIZE_V1))
		return -EFAULT;
	s = nce_slot_get();
	if (!s)
		return -ENOMEM;
	/* (the last run's timer, if it was still on its way) */
	hrtimer_cancel(&s->timer);
	clear_bit(NCE_BUDGET_OVER, flags);
	if (test_and_clear_bit(NCE_KICKED, flags))
		return RG52_NCE_EXIT_KICK;

	memcpy(s->host.regs, regs->regs, sizeof(s->host.regs));
	s->host.sp = regs->sp;
	s->host.pc = regs->pc;
	s->host.pstate = regs->pstate;
	s->run = run;
	s->pending = 0;
	s->v2 = v2;
	s->bkpt_passed = 0;
	if (v2 || s->counter_file)
		nce_counter_take(s, in.counter_fd);

	for (i = 0; i < 15; i++)
		regs->regs[i] = in.r[i];
	regs->pstate = (in.cpsr & NCE_CPSR_KEPT) | PSR_AA32_MODE_USR;
	pc = in.r[15];
	pc &= (regs->pstate & PSR_AA32_T_BIT) ? ~1u : ~3u;
	regs->pc = pc;
	regs->syscallno = NO_SYSCALL;

	preempt_disable();
	s->host_tpidr = read_sysreg(tpidr_el0);
	current->thread.uw.tp2_value = in.tpidruro;
	write_sysreg((u64)in.tpidruro, tpidrro_el0);
	current->thread.uw.tp_value = in.tpidrurw;
	write_sysreg((u64)in.tpidrurw, tpidr_el0);
	set_thread_flag(TIF_NCE);
	preempt_enable();

	if (in.budget_ns)
		hrtimer_start(&s->timer, ns_to_ktime(in.budget_ns), HRTIMER_MODE_REL);
	/* (last, so that as little as can be is the guest's count) */
	s->count_from = nce_counter_read(s);
	/* (the system call's result goes to x0, which is the guest's r0 now) */
	return in.r[0];
}

/* Kept for the thread whether its guest runs or not: a run that starts after it ends at once */
static long nce_kick(pid_t tid)
{
	struct task_struct *task;
	long ret = -ESRCH;

	rcu_read_lock();
	task = find_task_by_vpid(tid);
	if (task && same_thread_group(task, current)) {
		ret = 0;
		nce_notify(task, NCE_KICKED);
	}
	rcu_read_unlock();
	return ret;
}

long rg52_nce_prctl(int option, unsigned long arg2, unsigned long arg3,
		    unsigned long arg4, unsigned long arg5)
{
	switch (option) {
	case PR_RG52_NCE_VERSION:
		return system_supports_32bit_el0() ? RG52_NCE_VERSION : -EINVAL;
	case PR_RG52_NCE_RUN:
		return nce_run((struct rg52_nce_run __user *)arg2, false);
	case PR_RG52_NCE_RUN2:
		return nce_run((struct rg52_nce_run __user *)arg2, true);
	case PR_RG52_NCE_KICK:
		return nce_kick((pid_t)arg2);
	}
	return -EINVAL;
}

/* An SVC of the guest's (el0_sync_compat_handler, interrupts on) */
void rg52_nce_svc(struct pt_regs *regs, unsigned long esr)
{
	struct rg52_nce_slot *s = current->thread.rg52_nce;

	if (WARN_ON_ONCE(!s)) {
		clear_thread_flag(TIF_NCE);
		force_sig(SIGKILL);
		return;
	}
	nce_leave(regs, s, RG52_NCE_EXIT_SVC, esr & 0xffff, esr, 0);
}

/*
 * arm64_force_sig_fault for a thread whose guest runs: no signal, an exit instead. It is made
 * on the way back to user mode (rg52_nce_resume): some callers have interrupts off.
 */
bool rg52_nce_signal(int signo, unsigned long far)
{
	struct pt_regs *regs = current_pt_regs();
	struct rg52_nce_slot *s = current->thread.rg52_nce;

	if (signo == SIGKILL || !s || !compat_user_mode(regs))
		return false;
	s->pending = (signo == SIGSEGV || signo == SIGBUS) ? RG52_NCE_EXIT_FAULT :
							     RG52_NCE_EXIT_OTHER;
	s->pending_value = signo;
	/* (a breakpoint's too: do_debug_exception sets it for a thread whose guest runs) */
	s->pending_esr = current->thread.fault_code;
	s->pending_far = far;
	set_thread_flag(TIF_NOTIFY_RESUME);
	return true;
}

/* do_notify_resume, interrupts on: whether the guest is to stop before it runs on */
void rg52_nce_resume(struct pt_regs *regs)
{
	struct rg52_nce_slot *s = current->thread.rg52_nce;
	unsigned long *flags = &current->thread.rg52_nce_flags;
	u32 reason = 0;

	if (WARN_ON_ONCE(!s)) {
		clear_thread_flag(TIF_NCE);
		force_sig(SIGKILL);
		return;
	}
	if (!compat_user_mode(regs)) {
		nce_drop(s);
		return;
	}
	if (s->pending == RG52_NCE_EXIT_OTHER && s->pending_value == SIGTRAP &&
	    !(regs->pstate & PSR_AA32_T_BIT)) {
		u32 word;

		/* (BKPT with a condition: cond 0001 0010 imm12 0111 imm4) */
		if (!get_user(word, (u32 __user *)regs->pc) && (word & 0x0ff000f0) == 0x01200070 &&
		    (word >> 28) < 0xe && !nce_cond_holds(word >> 28, regs->pstate)) {
			regs->pc += 4;
			s->pending = 0;
			s->bkpt_passed++;
		}
	}
	if (s->pending) {
		reason = s->pending;
		s->pending = 0;
		nce_leave(regs, s, reason, s->pending_value, s->pending_esr, s->pending_far);
		return;
	}
	if (test_thread_flag(TIF_SIGPENDING) || test_thread_flag(TIF_NOTIFY_SIGNAL))
		reason = RG52_NCE_EXIT_SIGNAL;
	else if (test_and_clear_bit(NCE_KICKED, flags))
		reason = RG52_NCE_EXIT_KICK;
	else if (test_and_clear_bit(NCE_BUDGET_OVER, flags))
		reason = RG52_NCE_EXIT_BUDGET;
	if (reason)
		nce_leave(regs, s, reason, 0, 0, 0);
}

/*
 * do_notify_resume, after tracehook_notify_resume cleared TIF_NOTIFY_RESUME: a kick or the
 * budget's end that came between rg52_nce_resume's look and that clear would be lost (the
 * timer does not restart), so TIF_NOTIFY_RESUME goes back on and the loop comes round again.
 */
void rg52_nce_recheck(void)
{
	unsigned long *flags = &current->thread.rg52_nce_flags;

	if (test_bit(NCE_KICKED, flags) || test_bit(NCE_BUDGET_OVER, flags))
		set_thread_flag(TIF_NOTIFY_RESUME);
}
