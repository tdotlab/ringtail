// SYS_EXEC and close-on-exec: the task keeps its id, descriptors, mask
// and pending signals, and gets a fresh image, heap, FPU and handlers;
// a failed exec leaves the old program running; marked descriptors
// close and the rest stay; hundreds of execs leave no frame behind.
// The program runs itself: with arguments it is the program exec'd
// into, and its exit status says what it found.
#include "ulib.h"

static int global = 1;
static int checks, failures;
static volatile int got;
static void count(int sig) { (void)sig; got++; }

static void ok(int good, const char* what) {
    checks++;
    if (!check(good, what)) failures++;
}

static int frames_free_kb(void) {
    char text[256];
    sys_kinfo(KINFO_MEM, text, sizeof text);
    const char* h = text;
    while (*h && strncmp(h, "Frames:", 7)) h++;
    if (!*h) return -1;
    h += 7;
    while (*h == ' ') h++;
    uint32_t v = 0;
    while (*h >= '0' && *h <= '9') v = v * 10 + (uint32_t)(*h++ - '0');
    return (int)v;
}

static int set(int sig, sighandler_t h) {
    sigaction_t a = { h, 0, 0, 0 };
    return sys_sigaction(sig, &a, 0);
}

static int num(const char* s) {
    int v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

static uint32_t mxcsr(void) {
    uint32_t v;
    __asm__ volatile("stmxcsr %0" : "=m"(v));
    return v;
}

// Fork a child that runs exectest with these arguments, after an exec
// that fails once the new image is half built; its status.
static int run_child(const char* const* argv) {
    int k = sys_fork(0, 0);
    if (k == 0) {
        const char* txt[] = { "exect.tmp", 0 };
        if (sys_exec("./exect.tmp", txt) != -ENOEXEC) sys_exit(97);
        sys_exec("exectest", argv);
        sys_exit(99);
    }
    return k > 0 ? sys_join(k) : -1;
}

// The program after the exec: what it finds, as its exit status.
static int second(int argc, char** argv) {
    const char* m = argv[1];
    if (!strcmp(m, "id")) return sys_getpid() == num(argv[2]) ? 42 : 1;
    if (!strcmp(m, "fresh")) {
        // The image as the file has it, a heap of its own (below the
        // old program's break), the arguments as given, the FPU as
        // after reset.
        if ((unsigned)(uintptr_t)sbrk(0) >= (unsigned)num(argv[3])) return 5;
        char* p = malloc(50000);
        if (!p) return 1;
        memset(p, 1, 50000);
        if (global != 1) return 2;
        if (mxcsr() != 0x1F80) return 3;
        return argc == 4 && !strcmp(argv[2], "two words") ? 0 : 4;
    }
    if (!strcmp(m, "fds")) {  // descriptors that must be closed, "-", ones that must be open
        int i = 2;
        for (; i < argc && strcmp(argv[i], "-"); i++)
            if (sys_fdtype(num(argv[i])) != -EBADF) return 1;
        for (i++; i < argc; i++)
            if (sys_fdtype(num(argv[i])) < 0) return 2;
        return 0;
    }
    if (!strcmp(m, "sigs")) {
        sigaction_t old;
        if (sys_sigaction(SIGUSR1, 0, &old) || old.handler != SIG_DFL) return 1;
        if (sys_sigaction(SIGUSR2, 0, &old) || old.handler != SIG_IGN) return 2;
        if (!((unsigned)sys_sigmask(SIG_BLOCK, 0) & SIGBIT(SIGTERM))) return 3;
        set(SIGTERM, count);  // pending since before the exec
        sys_sigmask(SIG_UNBLOCK, SIGBIT(SIGTERM));
        return got == 1 ? 0 : 4;
    }
    if (!strcmp(m, "shm")) {  // every slot free: the old program's mappings went
        shm_info_t info;
        for (int i = 0; i < SHM_PER_TASK; i++)
            if (sys_shm_new(4096, &info) < 0) return 1;
        return 0;
    }
    if (!strcmp(m, "dfl")) {  // for the shell's tests: what a program run by exec starts with
        sigaction_t old;
        for (int s = 1; s < NSIG; s++)
            if (SIG_EXISTS(s) && (sys_sigaction(s, 0, &old) || old.handler != SIG_DFL)) {
                printf("signal %d is not SIG_DFL\n", s);
                return 1;
            }
        printf(sys_sigmask(SIG_BLOCK, 0) ? "some signals blocked\n" : "all signals default\n");
        return 0;
    }
    if (!strcmp(m, "masked") && argc > 2) {  // run the rest with SIGTERM blocked, for the shell's tests
        sys_sigmask(SIG_BLOCK, SIGBIT(SIGTERM));
        sys_exec(argv[2], (const char* const*)argv + 2);
        return 99;
    }
    if (!strcmp(m, "nop")) return 0;
    if (!strcmp(m, "end")) {  // the test itself, after its last exec
        int n = num(argv[2]) + 1, bad = num(argv[3]);
        if (!check(sys_getpid() == num(argv[4]), "and its own last exec kept its id, as the shell's wait shows")) bad++;
        if (bad) printf("exectest: %d of %d checks FAILED\n", bad, n);
        else printf("exectest: all %d checks passed\n", n);
        return bad ? 1 : 0;
    }
    return 99;
}

int main(int argc, char** argv) {
    if (argc > 1) return second(argc, argv);
    int me = sys_getpid();
    char buf[3][16];

    // The id stays: the parent's join sees the second program end.
    int k = sys_fork(0, 0);
    if (k == 0) {
        snprintf(buf[0], sizeof buf[0], "%d", sys_getpid());
        const char* a[] = { "exectest", "id", buf[0], 0 };
        sys_exec("exectest", a);
        sys_exit(99);
    }
    ok(k > 0 && sys_join(k) == 42, "exec keeps the task's id: its parent joins the new program");

    global = 5;
    if (!malloc(1 << 20)) printf("no memory\n");  // the old program's break, well past the image
    snprintf(buf[1], sizeof buf[1], "%u", (unsigned)(uintptr_t)sbrk(0));
    k = sys_fork(0, 0);
    if (k == 0) {
        uint32_t m = 0x7F80;  // round toward zero: not the reset state
        __asm__ volatile("ldmxcsr %0" ::"m"(m));
        const char* a[] = { "exectest", "fresh", "two words", buf[1], 0 };
        sys_exec("exectest", a);
        sys_exit(99);
    }
    ok(k > 0 && sys_join(k) == 0, "the new program starts from its file, with its arguments, heap and a clean FPU");

    // Failures leave the caller running as it was.
    const char* none[] = { "nosuch", 0 };
    ok(sys_exec("nosuch", none) == -ENOENT, "a missing program is ENOENT");
    int fd = sys_open("exect.tmp", O_CREAT | O_TRUNC | O_WRONLY);
    ok(fd >= 0 && sys_write(fd, "echo hi\n", 8) == 8 && sys_close(fd) == 0, "a file that is not a program");
    const char* txt[] = { "exect.tmp", 0 };
    ok(sys_exec("./exect.tmp", txt) == -ENOEXEC, "is ENOEXEC");
    ok(sys_exec((const char*)8, none) == -EFAULT, "a bad path is EFAULT");
    ok(sys_exec("exectest", (const char* const*)8) == -EFAULT, "and so are bad arguments");
    static const char* many[70];
    for (int i = 0; i < 69; i++) many[i] = "x";
    ok(sys_exec("exectest", many) == -E2BIG, "more than 64 arguments is E2BIG");
    static char long_arg[3500];
    memset(long_arg, 'a', sizeof long_arg - 1);
    const char* big[] = { "exectest", long_arg, 0 };
    ok(sys_exec("exectest", big) == -E2BIG, "and so are more argument bytes than fit");
    ok(global == 5 && sys_getpid() == me && argc == 1, "and after all that the program is still itself");

    // Close-on-exec.
    int a = sys_open("exect.tmp", O_RDONLY | O_CLOEXEC);
    int b = sys_open("exect.tmp", O_RDONLY);
    int p[2];
    ok(a >= 0 && b >= 0 && sys_pipe(p) == 0, "descriptors to pass");
    ok(sys_fdflags(a, -1) == FD_CLOEXEC && sys_fdflags(b, -1) == 0, "O_CLOEXEC marks a descriptor, and only that one");
    ok(sys_fdflags(p[1], FD_CLOEXEC) == 0 && sys_fdflags(p[1], -1) == FD_CLOEXEC, "FDFLAGS sets the mark");
    ok(sys_dup2(b, 12) == 12 && sys_fdflags(12, FD_CLOEXEC) == 0 && sys_dup2(a, 12) == 12 && sys_fdflags(12, -1) == 0,
       "and dup2's copy does not have it, even over a marked descriptor");
    ok(sys_fdflags(13, -1) == -EBADF && sys_fdflags(b, 2) == -EINVAL, "a closed descriptor or an unknown flag is refused");
    for (int i = 0; i < 3; i++) snprintf(buf[i], sizeof buf[i], "%d", i == 0 ? a : i == 1 ? p[1] : b);
    char pr[16];
    snprintf(pr, sizeof pr, "%d", p[0]);
    k = sys_fork(0, 0);
    if (k == 0) {
        if (sys_fdflags(a, -1) != FD_CLOEXEC || sys_fdflags(p[1], -1) != FD_CLOEXEC) sys_exit(98);
        const char* args[] = { "exectest", "fds", buf[0], buf[1], "-", buf[2], pr, "12", 0 };
        sys_exec("exectest", args);
        sys_exit(99);
    }
    ok(k > 0 && sys_join(k) == 0, "fork keeps the marks, and exec closes those descriptors and only those");
    ok(sys_fdflags(a, -1) == FD_CLOEXEC && sys_fdtype(a) == FDTYPE_FILE, "the parent's are untouched");
    sys_close(a);
    int again = sys_open("exect.tmp", O_RDONLY);
    ok(again == a && sys_fdflags(again, -1) == 0, "a descriptor reused after close starts unmarked");
    sys_close(again);
    sys_close(b);
    sys_close(12);
    sys_close(p[0]);
    sys_close(p[1]);

    // Signals: handlers go, ignoring and the mask stay, and so does a
    // pending signal.
    set(SIGUSR1, count);
    set(SIGUSR2, SIG_IGN);
    sys_sigmask(SIG_BLOCK, SIGBIT(SIGTERM));
    k = sys_fork(0, 0);
    if (k == 0) {
        raise(SIGTERM);
        const char* args[] = { "exectest", "sigs", 0 };
        sys_exec("exectest", args);
        sys_exit(99);
    }
    ok(k > 0 && sys_join(k) == 0, "exec resets handlers, keeps ignored signals ignored, the mask, and what is pending");
    set(SIGUSR1, SIG_DFL);
    set(SIGUSR2, SIG_DFL);
    sys_sigmask(SIG_UNBLOCK, SIGBIT(SIGTERM));

    // Shared memory goes with the old image.
    k = sys_fork(0, 0);
    if (k == 0) {
        shm_info_t info;
        for (int i = 0; i < SHM_PER_TASK; i++) sys_shm_new(4096, &info);
        const char* args[] = { "exectest", "shm", 0 };
        sys_exec("exectest", args);
        sys_exit(99);
    }
    ok(k > 0 && sys_join(k) == 0, "exec lets go of shared memory");

    // Hundreds of execs give back every frame: the old memory and page
    // tables, and the new.
    int before = frames_free_kb(), good = 0;
    const char* nop[] = { "exectest", "nop", 0 };
    for (int i = 0; i < 200; i++) good += run_child(nop) == 0;
    int after = frames_free_kb();
    ok(good == 200, "200 forks that exec, after an exec that fails, each joined");
    ok(before > 0 && after == before, "and the frames free are what they were, failed execs' too");
    sys_delete("exect.tmp");

    // The test itself ends in an exec; the shell waits on, and gets the
    // status of, what it becomes.
    snprintf(buf[0], sizeof buf[0], "%d", checks);
    snprintf(buf[1], sizeof buf[1], "%d", failures);
    snprintf(buf[2], sizeof buf[2], "%d", me);
    const char* end[] = { "exectest", "end", buf[0], buf[1], buf[2], 0 };
    sys_exec("exectest", end);
    ok(0, "the last exec");
    return check_summary("exectest");
}
