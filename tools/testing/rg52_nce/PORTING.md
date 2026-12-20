# RG52 NCE: porting the kernel side to another kernel

RG52 NCE lets a thread of a 64-bit process run 32-bit ARM code, such as the emulated 3DS
CPU's, directly on the CPU in AArch32 user mode. The thread enters the guest with a
`prctl` call and gets control back when the guest stops.

It exists for azahar-nano, the 3DS emulator of GammaOS Next. The emulator calls this its
"native CPU (NCE) in process" mode.

Measured on the RG52 Mini (RK3562, Cortex-A53, 18.12.2026), Super Mario 3D Land uncapped:

| Mode | Speed |
|---|---|
| Recompiler | about 400 % |
| 32-bit helper process (works on any kernel) | 436 % |
| This kernel call, interface 1 | 505 % |
| This kernel call, interface 2 | 534 % |

Without the kernel call the emulator still works: it falls back to the helper process, or to
the recompiler.

This file is written so that a person or an AI agent can carry the change to another
kernel tree.

## For an agent: the steps

1. Check that the target can use it at all (see [Requirements](#requirements)).
2. Take these commits from https://github.com/mamaich/kernel_rk3562_rg52mini (branch `master`).
   On a 5.10 arm64 tree, `git cherry-pick -x` applies them as they are.

   | Commit | What it does |
   |---|---|
   | `41ba25207` | `arm64: RG52 NCE: 32-bit guest code in a 64-bit thread (prctl)`, the whole feature |
   | `11f89008f` | `arm64: RG52 NCE: the counter fd is looked up again when it names another file`, a fix |
   | the commit that added this file | documentation only |
   | `arm64: RG52 NCE: the guest's state is the thread's own, and goes at fork and exec` | the fixes of the review of 2026-12-20: per-thread state instead of 16 shared slots, fork and exec, a lost kick or budget end, a kick before the first run, the ESR of a breakpoint (in mamaich/kernel_rk3562) |

3. On another kernel version, copy the new files unchanged and redo the hooks by hand. See
   [What to port](#what-to-port) and [Other kernel versions](#other-kernel-versions). Each hook
   is a few lines; find the function named in the table and put the hook at the same place.
4. Keep the user interface exactly as it is (see [The contract](#the-contract-do-not-change)).
   The emulator is shipped prebuilt and checks for it.
5. Build the kernel and check that the module symbol CRCs did not change, if prebuilt vendor
   modules have to keep loading (see [Modules](#modules-and-symbol-crcs)).
6. Run `tools/testing/rg52_nce/nce-test` on the device. It must print `PASSED: 0 failures`.
   Then check the emulator's log (see [Checking it](#checking-it)).

## Requirements

- **arm64 kernel with `CONFIG_COMPAT=y`.** The code is built with `obj-$(CONFIG_COMPAT)`.
- **A CPU that can run AArch32 code at EL0.**
  - Cortex-A53, A55, A72, A73, A75, A76, A77, A78 and A710 can.
  - Many newer cores cannot: Cortex-X2 and later X cores, A715, A720, and A510 in some
    configurations.
  - `prctl(PR_RG52_NCE_VERSION)` answers `-EINVAL` when `system_supports_32bit_el0()` is false.
  - Systems where only some cores have AArch32 (the "mismatched 32-bit EL0" support of newer
    kernels) are not handled: the guest could be moved to a core that cannot run it. Leave the
    call off there.
- **The emulator needs the low 4 GiB of its address space to itself.** The guest's addresses
  are the process's own. The emulator checks `/proc/self/maps` and falls back if anything is
  mapped there; this is not a kernel requirement.
- **SELinux.** The emulator maps the guest memory executable. It has only been run with
  SELinux permissive.

## What to port

### New files: copy them unchanged

| File | What it is |
|---|---|
| `arch/arm64/kernel/rg52_nce.c` | Everything: the per-thread state, entering and leaving the guest, the exits, the instruction counter, the conditional BKPT pass-over |
| `arch/arm64/include/asm/rg52_nce.h` | The interface (prctl numbers, `struct rg52_nce_run`, exit reasons) and the hook prototypes |
| `tools/testing/rg52_nce/` | `nce-test` with its guest code, and this file |

### Hooks in existing files

Line numbers are for 5.10.226. Search by function name in other trees.

| # | File, function | The hook | Why it must be there |
|---|---|---|---|
| 1 | `arch/arm64/kernel/Makefile` | `obj-$(CONFIG_COMPAT) += rg52_nce.o` | — |
| 2 | `arch/arm64/include/asm/thread_info.h` | `#define TIF_NCE 13` and `_TIF_NCE` | A thread flag "a guest is running". Any free bit works (13 is free in 5.10). Do not add it to `_TIF_WORK_MASK` or the syscall work masks. |
| 3 | `arch/arm64/kernel/entry-common.c`, `el0_sync_compat_handler()` | At the top: if `TIF_NCE` is set and the exception class is `ESR_ELx_EC_SVC32`, call `el0_svc_nce(regs, esr)` and return. `el0_svc_nce` is a copy of the tree's own `el0_svc_compat()` with `do_el0_svc_compat(regs)` replaced by `rg52_nce_svc(regs, esr)`, and with interrupts enabled before the call (`local_daif_restore(DAIF_PROCCTX)`). | The guest's SVC is the guest's system call, not a Linux one. It must never reach the syscall table, seccomp or syscall tracing. |
| 4 | `arch/arm64/kernel/traps.c`, `arm64_force_sig_fault()` | At the top: if `TIF_NCE` is set and `rg52_nce_signal(signo, far)` returns true, return without a signal. | Every user fault, undefined instruction and BKPT/BRK of the guest ends up here. It becomes an exit instead of a signal. |
| 5 | `arch/arm64/kernel/signal.c`, `do_notify_resume()` | (a) In the branch that runs with interrupts on (after `local_daif_restore(DAIF_PROCCTX)`), before uprobes and before `do_signal()`: if `TIF_NCE` is set, call `rg52_nce_resume(regs)`. (b) In the same branch, after the `_TIF_NOTIFY_RESUME` block (`tracehook_notify_resume()`): if `TIF_NCE` is set, call `rg52_nce_recheck()`. | (a) This is where the exits happen: a fault from hook 4, a budget end, a kick, a pending signal. **It must come before `do_signal()`**: the guest's registers are swapped back to the thread's first, so a signal is delivered in the thread's own 64-bit context. (b) A kick or budget end that comes between (a) and the clearing of `TIF_NOTIFY_RESUME` would be lost (the budget timer does not restart, so the guest would run on); (b) sets the flag again. |
| 6 | `arch/arm64/kernel/process.c` | (a) `tls_thread_switch()`: a branch between the compat branch and the `write_sysreg(0, tpidrro_el0)` one: if the next task has `TIF_NCE`, write `next->thread.uw.tp2_value` to `tpidrro_el0`. (b) `release_thread()`: call `rg52_nce_release(dead_task)`. (c) `copy_thread()`, after the child's `cpu_context` is set, for user and kernel threads alike: `rg52_nce_fork(p)`. (d) `flush_thread()`, first: `rg52_nce_exec()`. | (a) The guest's read-only thread register (TPIDRURO) survives context switches. A 64-bit task never uses `tp2_value`, so it holds the guest's TPIDRURO; TPIDRURW is `TPIDR_EL0`, switched as for any task. (b) A dead thread frees its state. (c) The child's `thread_struct` and thread flags are copies of the parent's: without this it shared the parent's state pointer (freed twice) and could inherit `TIF_NCE`. (d) Nothing of a guest goes into the program an exec starts (`TIF_NCE`, the state, TPIDRRO_EL0), a setuid one included. |
| 7 | `kernel/sys.c`, `prctl` | `case PR_RG52_NCE_VERSION / RUN / KICK / RUN2:` → `rg52_nce_prctl()`, under `#ifdef CONFIG_ARM64` with `#include <asm/rg52_nce.h>` | The entry point. |
| 8 | `arch/arm64/include/asm/processor.h`, `struct thread_struct` | Two fields at the very end, under `#if defined(CONFIG_COMPAT) && !defined(__GENKSYMS__)`: `struct rg52_nce_slot *rg52_nce;` and `unsigned long rg52_nce_flags;` (and `struct rg52_nce_slot;` declared before the struct). | The thread's state (made by its first run, so there is no limit on threads) and its kick and budget-end bits (kept without the state, so a kick before the first run is not lost). They must be last: `thread` is the last member of `task_struct`, so no other field moves. `__GENKSYMS__` keeps them out of the symbol CRCs (see [Modules](#modules-and-symbol-crcs)). |
| 9 | `arch/arm64/mm/fault.c`, `do_debug_exception()` | Before `inf->fn(...)`: if `TIF_NCE` is set and `user_mode(regs)`, `current->thread.fault_code = esr;` | The exit of a hardware breakpoint, single step or watchpoint in the guest reports this ESR. `send_user_sigtrap()` does not set `fault_code`, so the exit carried the ESR of the thread's last fault. |
| 10 | `arch/arm64/kernel/traps.c`, `do_undefinstr()` | First: if `TIF_NCE` is set, `current->thread.fault_code = 0;` | The same for the undefined-instruction breakpoints `aarch32_break_handler()` takes (ESR 0 is EC "unknown", as for any undefined instruction, and what the SIGILL exit reports). |

The floating point and SIMD registers are not touched by the kernel. The caller loads and
stores the guest's VFP state itself (D0–D31 are V0–V15, FPSCR is FPSR plus FPCR), and the
kernel keeps it across context switches like any task's.

## Other kernel versions

Only 5.10.226 (Rockchip BSP, Android) has been built and tested. For other versions, these
are the places known to differ. Check each one against the target tree.

| Place | 5.10 | What to do elsewhere |
|---|---|---|
| Compat sync handler | `el0_sync_compat_handler()` in `entry-common.c`; the return to user is in assembly | 5.15 and later: `el0t_32_sync_handler()`, and each `el0_*` helper ends with `exit_to_user_mode(regs)`. Copy the target's `el0_svc_compat()` as it is (`enter_from_user_mode(regs)`, any erratum handler, `local_daif_restore`, `exit_to_user_mode(regs)`) and swap only the `do_el0_svc_compat(regs)` call. 5.4 and older: the compat SVC goes through assembly to `el0_svc_compat_handler()` in `syscall.c`. Hook there and read `ESR_EL1` before interrupts are enabled. |
| `fcheck(fd)` in `nce_counter_take()` (commit `11f89008f`) | exists | Removed in 5.11 (`lookup_fd_rcu()` there, then renamed again). A version-proof replacement outside RCU: `f = fget_raw(fd); same = f == s->counter_file; if (f) fput(f);` |
| `#include <linux/tracehook.h>` for `set_notify_resume()` | exists | Removed in 5.18: include `<linux/resume_user_mode.h>` instead. |
| `release_thread()` | called from `release_task()` | Gone in newer kernels (an empty arch hook). Call `rg52_nce_release(tsk)` from `arch_release_task_struct()` instead. The state keeps a bare `task_struct` pointer for its timer, so it must be freed before the task struct is. |
| `copy_thread(clone_flags, stack_start, stk_sz, p, tls)` | five arguments | 5.19 and later: `copy_thread(struct task_struct *p, const struct kernel_clone_args *args)`. The hook is the same line. |
| `tracehook_notify_resume()` in `do_notify_resume()` | exists | 5.18 and later: `resume_user_mode_work()`. Hook 5 (b) goes after it. |
| `struct thread_struct` last in `task_struct` | yes | Check it in `include/linux/sched.h`; with `CONFIG_RANDSTRUCT` the order is not kept and hook 8's fields change other offsets. |
| `hrtimer_init()` and `.function =` | exist | 6.13 and later: `hrtimer_setup(&timer, nce_budget_over, CLOCK_MONOTONIC, HRTIMER_MODE_REL)`. |
| `TIF_NOTIFY_SIGNAL` in `rg52_nce_resume()` | exists (backport) | Kernels before 5.11 without it: drop that half of the test. |
| `force_sig(sig)` | one argument | Before 5.3: `force_sig(sig, current)`. |
| `perf_event_get()`, `perf_event_read_local(event, &value, NULL, NULL)` | exist | Same through 6.x; check the signature. |
| `do_notify_resume(regs, thread_flags)` loop in `signal.c` | C loop with `local_daif_restore(DAIF_PROCCTX)` | 6.x still has it, called from `exit_to_user_mode_prepare()`. Same placement rule: interrupts on, before uprobes and signals. |
| `thread.uw.tp2_value` | exists | Exists through 6.x. If a tree lacks it, add an `unsigned long` to `thread_struct` (this changes the struct layout; see [Modules](#modules-and-symbol-crcs)). |

## The contract: do not change

The emulator is shipped as a prebuilt binary and talks to this interface directly.

- **prctl numbers:**
  - `PR_RG52_NCE_VERSION 0x52474e00`
  - `PR_RG52_NCE_RUN 0x52474e01`
  - `PR_RG52_NCE_KICK 0x52474e02`
  - `PR_RG52_NCE_RUN2 0x52474e03`
- **`PR_RG52_NCE_VERSION` answers 2.** azahar-nano accepts only 1 or 2. Any other answer
  makes it fall back to the helper process. Do not raise the number for a fork's own changes.
- **`struct rg52_nce_run`** (all little-endian, no padding):
  - interface 1 reads and writes the first 104 bytes: `r[16]`, `cpsr`, `tpidrurw`,
    `tpidruro`, `exit_value`, `esr`, `far`, `budget_ns`;
  - interface 2 is 120 bytes: plus `counter_fd`, `bkpt_passed`, `instructions`.
- **Exit reasons 1–6** (`RG52_NCE_EXIT_*`) and their meaning as in `rg52_nce.h`.
- **On an exit, prctl returns the reason.** The guest's registers are in the run block; the pc
  points at the faulting instruction, or at the one after an SVC.
- **A conditional ARM-state BKPT whose condition fails is passed over in the kernel** and
  counted in `bkpt_passed`. 3DS games have them in hot code, and the console's CPU does not
  take them.

## Modules and symbol CRCs

On the RG52 Mini (5.10.226, `CONFIG_MODVERSIONS`) all 13021 exported symbol CRCs were the
same with and without these commits. The prebuilt `aic8800_bsp`, `aic8800_fdrv` and `rk915`
modules load unchanged. The change adds no exported symbols. The two fields at the end of
`thread_struct` (hook 8) are hidden from genksyms with `__GENKSYMS__`, so the CRCs of symbols
that take a `task_struct` do not change, and no field a module could use moves.

To check another tree, build it with and without the commits and compare `Module.symvers`
(or `nm vmlinux | grep ' __crc_'`). They must be identical if vendor modules are not rebuilt.

Android GKI devices run a signed generic kernel. They need a kernel built from source with
these commits; whether the vendor modules still load depends on the same CRC check.

## Checking it

1. **`nce-test`.** Build it with `tools/testing/rg52_nce/build.sh`; it uses the Android NDK
   (r27c), so adjust the path. For a non-Android userland, build `guest.S` for
   `armv7a-linux-gnueabihf` and the test for `aarch64-linux-gnu`.

   On the device, `./nce-test` checks:
   - every exit;
   - the thread's own registers and TLS after each run;
   - VFP and Thumb;
   - 8 threads at once, and 24 (more than the 16 slots of the first version);
   - a kick before a thread's first run;
   - a fork and an exec from a thread that has run a guest (the child runs its own);
   - the ESR of a breakpoint's exit;
   - interface 2.

   It ends with the round trip time (1.1 µs on the RG52 Mini) and `PASSED: 0 failures`.
   `./nce-test stress 8 60` runs 8 threads for 60 s across context switches.
2. **The emulator.** Turn on «Performance» → «Native CPU (NCE)» in azahar-nano's menu
   (property `persist.gammaos.azahar_nano.nce=1`). Start a game and look in logcat for:

   ```
   native: in-process, the guest runs on the emulation thread (kernel interface 2, used 2; ...)
   ```

   On a kernel without the call, the log shows instead:

   ```
   native: no in-process mode in this kernel (...), the helper runs the guest
   ```

## Not tested

- **KPTI** (`arm64_kernel_unmapped_at_el0()`, needed on Cortex-A75). The 64-bit entry
  trampoline uses `TPIDRRO_EL0` as scratch. The guest enters through the AArch32 vectors,
  which leave it alone, so it should work, but it has never been run.
- **Pseudo-NMI** (`CONFIG_ARM64_PSEUDO_NMI` with GIC priority masking). Hook 3 must then
  mirror the PMR handling of the tree's `el0_svc_compat()`.
- **SVE/SME** cores: the guest only uses V0–V15, and SME streaming mode must be off when
  entering.
- **Any kernel other than 5.10.226**, and SELinux in enforcing mode.
