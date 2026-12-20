// nce-test: the RG52 kernel's 32-bit guest runs in a 64-bit thread (prctl PR_RG52_NCE_*).
//   nce-test            all checks, then the round trip timing
//   nce-test stress N S N threads for S seconds checking the thread registers across switches
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <linux/perf_event.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "guest.h"

#define PR_RG52_NCE_VERSION 0x52474e00
#define PR_RG52_NCE_RUN 0x52474e01
#define PR_RG52_NCE_KICK 0x52474e02
#define PR_RG52_NCE_RUN2 0x52474e03

struct rg52_nce_run {
    uint32_t r[16];
    uint32_t cpsr;
    uint32_t tpidrurw;
    uint32_t tpidruro;
    uint32_t exit_value;
    uint64_t esr;
    uint64_t far;
    uint64_t budget_ns;
    int32_t counter_fd;      /* interface 2 (PR_RG52_NCE_RUN2) */
    uint32_t bkpt_passed;
    uint64_t instructions;
};
static unsigned long run_option = PR_RG52_NCE_RUN;

enum { EXIT_SVC = 1, EXIT_FAULT, EXIT_OTHER, EXIT_SIGNAL, EXIT_BUDGET, EXIT_KICK };
static const char* exit_name(long e) {
    static const char* n[] = {"?", "SVC", "FAULT", "OTHER", "SIGNAL", "BUDGET", "KICK"};
    return e >= 1 && e <= 6 ? n[e] : "?";
}

long nce_enter(struct rg52_nce_run* run, uint64_t d[32], uint32_t* fpscr, unsigned long option);

#define CODE 0x10000u
#define DATA 0x20000u
#define HOLE 0x30000u
#define RO 0x40000u

static int failures;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            failures++;                                                                            \
            printf("FAIL %s:%d: ", __func__, __LINE__);                                            \
            printf(__VA_ARGS__);                                                                   \
            printf("\n");                                                                          \
        }                                                                                          \
    } while (0)

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}

static uint64_t host_tpidr(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
    return v;
}

struct guest {
    struct rg52_nce_run run;
    uint64_t d[32];
    uint32_t fpscr;
};

static long go(struct guest* g, uint32_t pc) {
    g->run.r[15] = pc;
    return nce_enter(&g->run, g->d, &g->fpscr, run_option);
}

static void dump(const char* what, long e, struct guest* g) {
    printf("  %s: exit %ld (%s) value %u esr %#llx far %#llx pc %#x cpsr %#x r0 %#x\n", what, e,
           exit_name(e), g->run.exit_value, (unsigned long long)g->run.esr,
           (unsigned long long)g->run.far, g->run.r[15], g->run.cpsr, g->run.r[0]);
}

static void test_svc(void) {
    struct guest g = {0};
    g.run.r[0] = 5;
    g.run.r[1] = 7;
    g.run.r[9] = 0x99;
    g.run.cpsr = 0x10;
    long e = go(&g, CODE + 0x000);
    dump("svc", e, &g);
    CHECK(e == EXIT_SVC, "exit %ld", e);
    CHECK(g.run.r[0] == 12, "r0 %u", g.run.r[0]);
    CHECK(g.run.r[9] == 0x99, "r9 %#x", g.run.r[9]);
    CHECK(g.run.r[15] == CODE + 8, "pc %#x", g.run.r[15]);
    CHECK(g.run.exit_value == 0x32, "svc immediate %#x (ESR may not carry it)", g.run.exit_value);
}

static void test_fault(void) {
    struct guest g = {0};
    g.run.r[3] = HOLE + 0x10;
    g.run.cpsr = 0x10;
    long e = go(&g, CODE + 0x040);
    dump("fault", e, &g);
    CHECK(e == EXIT_FAULT, "exit %ld", e);
    CHECK(g.run.exit_value == SIGSEGV, "signal %u", g.run.exit_value);
    CHECK(g.run.far == HOLE + 0x10, "far %#llx", (unsigned long long)g.run.far);
    CHECK(g.run.r[15] == CODE + 0x040, "pc %#x", g.run.r[15]);
    // the same with the page mapped: the guest goes on to the svc
    void* p = mmap((void*)HOLE, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(p == (void*)HOLE, "mmap hole");
    *(volatile uint32_t*)(uintptr_t)(HOLE + 0x10) = 0xfeed;
    e = go(&g, CODE + 0x040);
    CHECK(e == EXIT_SVC && g.run.r[2] == 0xfeed, "after map: exit %ld r2 %#x", e, g.run.r[2]);
    munmap((void*)HOLE, 0x1000);
    // a store to a read-only page
    g.run.r[3] = RO + 4;
    e = go(&g, CODE + 0x2c0);
    dump("store to read-only", e, &g);
    CHECK(e == EXIT_FAULT && g.run.far == RO + 4, "exit %ld far %#llx", e, (unsigned long long)g.run.far);
}

static void test_tls(void) {
    struct guest g = {0};
    uint64_t before = host_tpidr();
    g.run.cpsr = 0x10;
    g.run.tpidruro = 0x1234;
    g.run.tpidrurw = 0x5678;
    g.run.r[2] = 0x9abc;
    long e = go(&g, CODE + 0x080);
    dump("tls", e, &g);
    CHECK(e == EXIT_SVC, "exit %ld", e);
    CHECK(g.run.r[0] == 0x1234, "TPIDRURO read %#x", g.run.r[0]);
    CHECK(g.run.r[1] == 0x5678, "TPIDRURW read %#x", g.run.r[1]);
    CHECK(g.run.tpidrurw == 0x9abc, "TPIDRURW out %#x", g.run.tpidrurw);
    CHECK(host_tpidr() == before, "host TPIDR_EL0 %#llx, was %#llx", (unsigned long long)host_tpidr(),
          (unsigned long long)before);
    uint64_t ro;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(ro));
    printf("  host TPIDRRO_EL0 after the run: %#llx\n", (unsigned long long)ro);
}

static void test_budget(void) {
    struct guest g = {0};
    g.run.cpsr = 0x10;
    g.run.budget_ns = 2000000;
    uint64_t t0 = now_ns();
    long e = go(&g, CODE + 0x0c0);
    uint64_t t = now_ns() - t0;
    dump("budget 2 ms", e, &g);
    printf("  took %.3f ms, %u loop rounds\n", t / 1e6, g.run.r[0]);
    CHECK(e == EXIT_BUDGET, "exit %ld", e);
    CHECK(t >= 1900000 && t < 20000000, "took %llu ns", (unsigned long long)t);
}

static void test_vfp(void) {
    struct guest g = {0};
    double d1 = 1.5, d2 = 2.25, d30 = 10.0, d29 = 0.5;
    float s9 = 2.0f, s10 = 3.0f;
    g.run.cpsr = 0x10;
    memcpy(&g.d[1], &d1, 8);
    memcpy(&g.d[2], &d2, 8);
    memcpy(&g.d[30], &d30, 8);
    memcpy(&g.d[29], &d29, 8);
    // s9 = high half of d4, s10 = low half of d5
    memcpy((char*)&g.d[4] + 4, &s9, 4);
    memcpy((char*)&g.d[5], &s10, 4);
    g.fpscr = 0x03000000; // DN, FZ
    double keep = 42.0;
    volatile double* k = &keep;
    long e = go(&g, CODE + 0x100);
    dump("vfp", e, &g);
    double d0, d31;
    float s8;
    memcpy(&d0, &g.d[0], 8);
    memcpy(&d31, &g.d[31], 8);
    memcpy(&s8, &g.d[4], 4);
    CHECK(e == EXIT_SVC, "exit %ld", e);
    CHECK(d0 == 3.75, "d0 %f", d0);
    CHECK(d31 == 10.5, "d31 %f", d31);
    CHECK(s8 == 6.0f, "s8 %f", s8);
    CHECK((g.run.r[0] & 0x03000000) == 0x03000000, "fpscr read %#x", g.run.r[0]);
    CHECK(*k == 42.0, "host double");
}

static void test_thumb(void) {
    struct guest g = {0};
    g.run.cpsr = 0x30;
    g.run.r[0] = 10;
    long e = go(&g, CODE + 0x140);
    dump("thumb", e, &g);
    CHECK(e == EXIT_SVC && g.run.r[0] == 15, "exit %ld r0 %u", e, g.run.r[0]);
    CHECK(g.run.r[15] == CODE + 0x144 && (g.run.cpsr & 0x20), "pc %#x cpsr %#x", g.run.r[15], g.run.cpsr);
    CHECK(g.run.exit_value == 3, "svc immediate %u", g.run.exit_value);
}

static void test_undef(void) {
    struct guest g = {0};
    g.run.cpsr = 0x10;
    long e = go(&g, CODE + 0x180);
    dump("undef", e, &g);
    CHECK(e == EXIT_OTHER && g.run.exit_value == SIGILL && g.run.r[15] == CODE + 0x180, "exit %ld", e);
    e = go(&g, CODE + 0x240);
    dump("bkpt", e, &g);
    CHECK(e == EXIT_OTHER && g.run.exit_value == SIGTRAP && g.run.r[15] == CODE + 0x240, "exit %ld", e);
}

static volatile int alarms;
static void on_alarm(int sig) {
    (void)sig;
    alarms++;
}

static void test_signal(void) {
    struct guest g = {0};
    signal(SIGALRM, on_alarm);
    struct itimerval it = {{0, 0}, {0, 3000}};
    setitimer(ITIMER_REAL, &it, NULL);
    g.run.cpsr = 0x10;
    long e = go(&g, CODE + 0x0c0);
    dump("signal", e, &g);
    CHECK(e == EXIT_SIGNAL, "exit %ld", e);
    CHECK(alarms == 1, "handler ran %d times", alarms);
    // the guest goes on from where it was
    uint32_t r0 = g.run.r[0];
    g.run.budget_ns = 1000000;
    e = go(&g, g.run.r[15]);
    CHECK(e == EXIT_BUDGET && g.run.r[0] > r0, "go on: exit %ld r0 %u -> %u", e, r0, g.run.r[0]);
}

static pid_t kick_target;
static void* kicker(void* arg) {
    (void)arg;
    usleep(3000);
    long r = prctl(PR_RG52_NCE_KICK, kick_target, 0, 0, 0);
    if (r != 0) printf("  kick: %ld errno %d\n", r, errno);
    return NULL;
}

static void test_kick(void) {
    struct guest g = {0};
    pthread_t t;
    kick_target = gettid();
    pthread_create(&t, NULL, kicker, NULL);
    g.run.cpsr = 0x10;
    uint64_t t0 = now_ns();
    long e = go(&g, CODE + 0x0c0);
    dump("kick", e, &g);
    printf("  took %.3f ms\n", (now_ns() - t0) / 1e6);
    CHECK(e == EXIT_KICK, "exit %ld", e);
    pthread_join(t, NULL);
    // a kick between runs: the next run comes back at once
    prctl(PR_RG52_NCE_KICK, gettid(), 0, 0, 0);
    e = go(&g, CODE + 0x0c0);
    CHECK(e == EXIT_KICK, "pending kick: exit %ld", e);
    g.run.budget_ns = 1000000;
    e = go(&g, CODE + 0x0c0);
    CHECK(e == EXIT_BUDGET, "after the kick: exit %ld", e);
}

static void* one_run(void* arg) {
    struct guest g = {0};
    g.run.cpsr = 0x10;
    g.run.r[0] = 1;
    g.run.r[1] = 2;
    *(long*)arg = go(&g, CODE);
    return NULL;
}

static void test_slots(void) {
    // more threads than the kernel has slots, one after another: each gives its slot back
    for (int i = 0; i < 40; i++) {
        pthread_t t;
        long e = 0;
        pthread_create(&t, NULL, one_run, &e);
        pthread_join(t, NULL);
        if (e != EXIT_SVC) {
            CHECK(0, "thread %d: exit %ld", i, e);
            break;
        }
    }
}

// a thread that kicks itself before it ever ran a guest: its first run ends at once
static void* first_kick(void* arg) {
    struct guest g = {0};
    prctl(PR_RG52_NCE_KICK, gettid(), 0, 0, 0);
    g.run.cpsr = 0x10;
    g.run.budget_ns = 1000000;
    *(long*)arg = go(&g, CODE + 0x0c0);
    return NULL;
}

static void test_first_kick(void) {
    pthread_t t;
    long e = 0;
    pthread_create(&t, NULL, first_kick, &e);
    pthread_join(t, NULL);
    CHECK(e == EXIT_KICK, "kick before the first run: exit %ld (%s)", e, exit_name(e));
}

// more threads than the old table's 16 slots, all with a guest running at the same time
#define MANY 24
static pthread_barrier_t many_barrier;
static void* many_run(void* arg) {
    struct guest g = {0};
    g.run.cpsr = 0x10;
    g.run.budget_ns = 20000000;
    pthread_barrier_wait(&many_barrier);
    *(long*)arg = go(&g, CODE + 0x0c0);
    return NULL;
}

static void test_many(void) {
    pthread_t t[MANY];
    long e[MANY];
    int bad = 0;
    pthread_barrier_init(&many_barrier, NULL, MANY);
    for (int i = 0; i < MANY; i++) pthread_create(&t[i], NULL, many_run, &e[i]);
    for (int i = 0; i < MANY; i++) {
        pthread_join(t[i], NULL);
        if (e[i] != EXIT_BUDGET) {
            if (!bad++) printf("  thread %d: exit %ld errno %d\n", i, e[i], errno);
        }
    }
    pthread_barrier_destroy(&many_barrier);
    CHECK(!bad, "%d of %d threads at once did not run (exit not BUDGET)", bad, MANY);
}

// fork and exec from a thread that has run a guest: the child starts with nothing of it
static void test_fork_exec(const char* self) {
    struct guest g = {0};
    g.run.cpsr = 0x10;
    g.run.r[0] = 1;
    g.run.r[1] = 2;
    long e = go(&g, CODE);
    CHECK(e == EXIT_SVC, "before the fork: exit %ld", e);
    pid_t c = fork();
    if (c == 0) {
        // a guest of its own in the child, then the parent's runs on in the parent
        struct guest h = {0};
        h.run.cpsr = 0x10;
        h.run.r[0] = 3;
        h.run.r[1] = 4;
        long f = go(&h, CODE);
        _exit(f == EXIT_SVC && h.run.r[0] == 7 ? 0 : 3);
    }
    int st = 0;
    waitpid(c, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork child: status %#x", st);
    g.run.r[0] = 5;
    g.run.r[1] = 6;
    e = go(&g, CODE);
    CHECK(e == EXIT_SVC && g.run.r[0] == 11, "after the fork: exit %ld r0 %u", e, g.run.r[0]);
    c = fork();
    if (c == 0) {
        struct guest h = {0};
        h.run.cpsr = 0x10;
        h.run.r[0] = 1;
        h.run.r[1] = 1;
        go(&h, CODE);
        execl(self, self, "exec-child", (char*)NULL);
        _exit(4);
    }
    waitpid(c, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "exec child: status %#x", st);
}

struct stress {
    int id;
    int seconds;
    long runs, bad, budget, other;
    uint64_t rounds;
};

static void* stress_thread(void* arg) {
    struct stress* s = arg;
    struct guest g = {0};
    g.run.cpsr = 0x10;
    g.run.tpidruro = 0x1000 + s->id;
    g.run.tpidrurw = 0x2000 + s->id;
    g.run.r[4] = 0x1000 + s->id;
    g.run.r[6] = 0x2000 + s->id;
    float f;
    uint32_t bits = 0x1000 + s->id;
    memcpy(&f, &bits, 4);
    memcpy(&g.d[0], &f, 4);
    g.run.budget_ns = 5000000;
    const uint64_t end = now_ns() + (uint64_t)s->seconds * 1000000000ull;
    uint32_t pc = CODE + 0x1c0;
    uint64_t tp = host_tpidr();
    while (now_ns() < end) {
        long e = go(&g, pc);
        s->runs++;
        if (e == EXIT_BUDGET) {
            s->budget++;
            pc = g.run.r[15];
        } else if (e == EXIT_SVC && g.run.exit_value == 9) {
            s->bad++;
            printf("  thread %d: mismatch r0 %#x r4 %#x r6 %#x\n", s->id, g.run.r[0], g.run.r[4], g.run.r[6]);
            pc = CODE + 0x1c0;
        } else {
            s->other++;
            pc = g.run.r[15];
        }
        if (host_tpidr() != tp) {
            s->bad++;
            printf("  thread %d: host TPIDR_EL0 changed\n", s->id);
        }
        errno = 0; // (through bionic's thread register)
    }
    s->rounds = g.run.r[5];
    return NULL;
}

static void stress(int n, int seconds) {
    pthread_t t[64];
    struct stress s[64];
    memset(s, 0, sizeof(s));
    for (int i = 0; i < n; i++) {
        s[i].id = i;
        s[i].seconds = seconds;
        pthread_create(&t[i], NULL, stress_thread, &s[i]);
    }
    long bad = 0;
    for (int i = 0; i < n; i++) {
        pthread_join(t[i], NULL);
        printf("  thread %d: %ld runs (%ld budget, %ld other), %llu rounds, %ld bad\n", i, s[i].runs,
               s[i].budget, s[i].other, (unsigned long long)s[i].rounds, s[i].bad);
        bad += s[i].bad;
    }
    CHECK(bad == 0, "%ld mismatches", bad);
}

static void timing(void) {
    struct guest g = {0};
    g.run.cpsr = 0x10;
    const int n = 200000;
    uint32_t pc = CODE + 0x280;
    uint64_t t0 = now_ns();
    for (int i = 0; i < n; i++) {
        long e = go(&g, pc);
        if (e != EXIT_SVC) {
            CHECK(0, "round %d: exit %ld", i, e);
            break;
        }
        pc = g.run.r[15];
    }
    uint64_t t = now_ns() - t0;
    t0 = now_ns();
    for (int i = 0; i < n; i++) syscall(SYS_getppid);
    uint64_t s = now_ns() - t0;
    printf("round trip host -> guest -> svc -> host: %.3f us; a getppid system call: %.3f us\n",
           t / 1e3 / n, s / 1e3 / n);
}

// Interface 2: breakpoints whose condition does not hold are passed over by the kernel, and
// the kernel reads the instruction counter
static void test_v2(void) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof(a));
    a.type = PERF_TYPE_HARDWARE;
    a.size = sizeof(a);
    a.config = PERF_COUNT_HW_INSTRUCTIONS;
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    int fd = (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
    printf("  instruction counter: fd %d\n", fd);
    struct guest g = {0};
    run_option = PR_RG52_NCE_RUN2;
    g.run.cpsr = 0x10;
    g.run.counter_fd = fd;
    long e = go(&g, CODE + 0x300);
    dump("bkpt ne (run2)", e, &g);
    printf("    passed %u, instructions %llu, r1 %u\n", g.run.bkpt_passed,
           (unsigned long long)g.run.instructions, g.run.r[1]);
    CHECK(e == EXIT_SVC, "exit %ld", e);
    CHECK(g.run.r[1] == 2, "r1 %u", g.run.r[1]);
    CHECK(g.run.bkpt_passed == 2, "passed %u", g.run.bkpt_passed);
    if (fd >= 0) CHECK(g.run.instructions >= 4 && g.run.instructions < 1000, "instructions %llu",
                       (unsigned long long)g.run.instructions);
    e = go(&g, CODE + 0x340);
    dump("bkpt eq (run2)", e, &g);
    CHECK(e == EXIT_OTHER && g.run.exit_value == 5, "exit %ld value %u", e, g.run.exit_value);
    CHECK(g.run.r[15] == CODE + 0x344, "pc %#x", g.run.r[15]);
    // (bits 63-32: arm64_notify_die() takes the ESR as an int, so a BKPT's comes sign-extended)
    CHECK(((g.run.esr >> 26) & 0x3f) == 0x38, "breakpoint's ESR %#llx, EC %#llx (BKPT32 is 0x38)",
          (unsigned long long)g.run.esr, (unsigned long long)((g.run.esr >> 26) & 0x3f));
    CHECK(g.run.bkpt_passed == 0, "passed %u", g.run.bkpt_passed);
    memset(&g, 0, sizeof(g));
    g.run.cpsr = 0x10;
    g.run.counter_fd = fd;
    g.run.budget_ns = 2000000;
    e = go(&g, CODE + 0x0c0);
    printf("    loop 2 ms: exit %ld, r0 %u rounds, instructions %llu\n", e, g.run.r[0],
           (unsigned long long)g.run.instructions);
    CHECK(e == EXIT_BUDGET, "exit %ld", e);
    if (fd >= 0) CHECK(g.run.instructions + 4 >= 2ull * g.run.r[0] &&
                       g.run.instructions <= 2ull * g.run.r[0] + 100000, "instructions %llu for %u rounds",
                       (unsigned long long)g.run.instructions, g.run.r[0]);
    run_option = PR_RG52_NCE_RUN;
    memset(&g, 0, sizeof(g));
    g.run.cpsr = 0x10;
    e = go(&g, CODE + 0x300);
    dump("bkpt ne (run)", e, &g);
    CHECK(e == EXIT_SVC && g.run.r[1] == 2, "exit %ld r1 %u", e, g.run.r[1]);
    if (fd >= 0) close(fd);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    long v = prctl(PR_RG52_NCE_VERSION, 0, 0, 0, 0);
    printf("PR_RG52_NCE_VERSION: %ld (errno %d)\n", v, v < 0 ? errno : 0);
    if (v < 1) return 1;
    void* code = mmap((void*)CODE, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    void* data = mmap((void*)DATA, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    void* ro = mmap((void*)RO, 0x1000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (code != (void*)CODE || data != (void*)DATA || ro != (void*)RO) {
        printf("mmap at %#x: %p %p %p errno %d\n", CODE, code, data, ro, errno);
        return 1;
    }
    memcpy(code, guest_bin, guest_bin_len);
    __builtin___clear_cache((char*)code, (char*)code + guest_bin_len);
    if (argc > 1 && !strcmp(argv[1], "exec-child")) {
        // (run by test_fork_exec: a guest in the program an exec started)
        test_svc();
        return failures ? 5 : 0;
    }
    if (argc > 1 && !strcmp(argv[1], "stress")) {
        stress(argc > 2 ? atoi(argv[2]) : 8, argc > 3 ? atoi(argv[3]) : 5);
    } else {
        test_svc();
        test_fault();
        test_tls();
        test_budget();
        test_vfp();
        test_thumb();
        test_undef();
        test_signal();
        test_kick();
        test_first_kick();
        test_slots();
        test_many();
        test_fork_exec("/proc/self/exe");
        if (v >= 2) test_v2();
        printf("stress, 8 threads for 3 s:\n");
        stress(8, 3);
        timing();
    }
    printf("%s: %d failures\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 2 : 0;
}
