// SYS_FORK: the child's own copy of memory and registers, the open
// files, shared memory and signal state it shares or inherits, its job
// by the spawn flags, and that hundreds of forks leave no frame behind.
#include "ulib.h"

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

static int global = 1;
static char bss_buf[8192];
static volatile int got[NSIG];
static void count(int sig) { got[sig]++; }

static int set(int sig, sighandler_t h) {
    sigaction_t a = { h, 0, 0, 0 };
    return sys_sigaction(sig, &a, 0);
}

// Fork with values in registers a C call would not keep (xmm7) and in
// ones it would (rbx, rbp, r12-r15): both sides must come back with
// them. Returns the fork's result; *same says whether all came back.
static long fork_regs(int* same) {
    // The results go through a pointer in a register the call keeps,
    // not through memory operands: those may be rbp- or rsp-relative,
    // and this code moves both.
    uint64_t in = 0x0123456789ABCDEFull, o[7];
    uint64_t* op = o;
    long r;
    __asm__ volatile(
        "push %%rbp\n\t"
        "movq %[in], %%xmm7\n\t"
        "mov %[in], %%rbx\n\t"
        "lea 1(%[in]), %%rbp\n\t"
        "lea 2(%[in]), %%r12\n\t"
        "lea 3(%[in]), %%r13\n\t"
        "lea 4(%[in]), %%r14\n\t"
        "lea 5(%[in]), %%r15\n\t"
        "xor %%edi, %%edi\n\t"
        "xor %%esi, %%esi\n\t"
        "mov %[nr], %%eax\n\t"
        "syscall\n\t"
        "movq %%xmm7, 0(%[op])\n\t"
        "mov %%rbx, 8(%[op])\n\t"
        "mov %%rbp, 16(%[op])\n\t"
        "mov %%r12, 24(%[op])\n\t"
        "mov %%r13, 32(%[op])\n\t"
        "mov %%r14, 40(%[op])\n\t"
        "mov %%r15, 48(%[op])\n\t"
        "pop %%rbp\n\t"
        : "=&a"(r)
        : [in] "r"(in), [op] "r"(op), [nr] "i"(SYS_FORK)
        : "rbx", "rcx", "rdx", "rdi", "rsi", "r11", "r12", "r13", "r14", "r15", "xmm7", "memory");
    *same = o[0] == in && o[1] == in && o[2] == in + 1 && o[3] == in + 2 && o[4] == in + 3 && o[5] == in + 4 &&
            o[6] == in + 5;
    return r;
}

int main(void) {
    // Two returns, the child's 0 and its id, and the child is a task
    // of its own whose exit status the parent gets.
    int me = sys_getpid();
    int k = sys_fork(0, 0);
    if (k == 0) sys_exit(sys_getpid() != me ? 42 : 1);
    check(k > 0 && k != me, "fork gives the parent the child's id");
    check(sys_join(k) == 42, "and the child, with 0 and an id of its own, exits with its status");
    k = sys_fork(0, 0);
    if (k == 0) sys_exit(3);
    int st = -1;
    check(k > 0 && sys_waitpid(k, &st, 0) == WAITED_EXITED && st == 3, "waitpid sees a forked child end");

    int same = 0;
    long r = fork_regs(&same);
    if (r == 0) sys_exit(same ? 0 : 1);
    check(r > 0 && same, "the parent's registers, xmm7 among them, survive the call");
    check(sys_join((int)r) == 0, "and the child starts with the same ones");

    // Memory: a copy, each side writes its own.
    int local = 10;
    char* heap = malloc(100000);
    memset(heap, 'h', 100000);
    bss_buf[8191] = 'b';
    k = sys_fork(0, 0);
    if (k == 0) {
        int ok = global == 1 && local == 10 && heap[99999] == 'h' && bss_buf[8191] == 'b';
        global = 2;
        local = 20;
        heap[99999] = 'c';
        bss_buf[8191] = 'c';
        sys_exit(ok ? 0 : 1);
    }
    check(k > 0 && sys_join(k) == 0, "the child sees the parent's data, stack, heap and bss");
    check(global == 1 && local == 10 && heap[99999] == 'h' && bss_buf[8191] == 'b',
          "and what it writes there stays its own");
    k = sys_fork(0, 0);
    if (k == 0) {
        char* more = malloc(200000);  // the break moves in the child only
        sys_exit(more && heap[0] == 'h' ? 0 : 1);
    }
    check(k > 0 && sys_join(k) == 0, "the child's heap grows on its own");

    // Open files: the same ones, offset and all.
    int fd = sys_open("forkt.tmp", O_CREAT | O_TRUNC | O_RDWR);
    check(fd >= 0 && sys_write(fd, "ab", 2) == 2, "a file to share");
    k = sys_fork(0, 0);
    if (k == 0) sys_exit(sys_write(fd, "cd", 2) == 2 ? 0 : 1);
    check(k > 0 && sys_join(k) == 0 && sys_write(fd, "ef", 2) == 2, "the child writes to the same descriptor");
    char buf[16] = { 0 };
    check(sys_seek(fd, 0, SEEK_SET) == 0 && sys_read(fd, buf, sizeof buf) == 6 && !memcmp(buf, "abcdef", 6),
          "and the offset is shared: each write lands after the other's");
    sys_close(fd);
    sys_delete("forkt.tmp");
    int p[2];
    check(sys_pipe(p) == 0, "a pipe");
    k = sys_fork(0, 0);
    if (k == 0) {
        sys_close(p[0]);
        sys_write(p[1], "pipe", 4);
        sys_exit(0);
    }
    sys_close(p[1]);
    memset(buf, 0, sizeof buf);
    int n = 0;
    for (int got_n; (got_n = sys_read(p[0], buf + n, sizeof buf - 1 - (uint32_t)n)) > 0;) n += got_n;
    check(n == 4 && !strcmp(buf, "pipe"), "a pipe between parent and child, ended when both close the write end");
    sys_close(p[0]);
    sys_join(k);

    // Shared memory stays shared, and outlives the child.
    shm_info_t s;
    int id = sys_shm_new(4096, &s);
    volatile char* sh = s.addr;
    sh[0] = 'p';
    k = sys_fork(0, 0);
    if (k == 0) {
        int ok = sh[0] == 'p';
        sh[0] = 'k';
        sys_exit(ok ? 0 : 1);
    }
    check(id > 0 && k > 0 && sys_join(k) == 0 && sh[0] == 'k', "shared memory is the same memory in both");
    check(sys_shm_unmap((uintptr_t)s.addr) == 0 && sys_shm_map((unsigned)id, &s) == -ENOENT,
          "and the child's exit took only its own reference");

    // Signals: actions and mask are inherited, pending ones are not.
    check(set(SIGUSR1, count) == 0 && sys_sigmask(SIG_BLOCK, SIGBIT(SIGUSR1)) == 0 && raise(SIGUSR1) == 0 &&
          got[SIGUSR1] == 0, "a blocked SIGUSR1, pending");
    k = sys_fork(0, 0);
    if (k == 0) {
        int blocked = sys_sigmask(SIG_UNBLOCK, SIGBIT(SIGUSR1)) & SIGBIT(SIGUSR1);
        int none = got[SIGUSR1] == 0;
        raise(SIGUSR1);
        sys_exit(blocked && none && got[SIGUSR1] == 1 ? 0 : 1);
    }
    check(k > 0 && sys_join(k) == 0, "the child has the mask and the handler, but not the pending signal");
    sys_sigmask(SIG_UNBLOCK, SIGBIT(SIGUSR1));
    check(got[SIGUSR1] == 1, "which the parent still gets");

    // Jobs, by spawn's flags.
    k = sys_fork(SPAWN_NEW_JOB, 0);
    if (k == 0) {
        sys_pollfd(0, 0, 5000);
        sys_exit(0);
    }
    int j = sys_fork(SPAWN_JOIN, k);
    if (j == 0) {
        sys_pollfd(0, 0, 5000);
        sys_exit(0);
    }
    check(k > 0 && j > 0 && sys_kill(-k, SIGTERM) == 0, "a child leads a new job, a second joins it");
    check(sys_join(k) == EXIT_SIGNAL(SIGTERM) && sys_join(j) == EXIT_SIGNAL(SIGTERM),
          "and a signal to the job reaches both");
    k = sys_fork(0, 0);
    if (k == 0) sys_exit(0);
    check(k > 0 && sys_kill(-k, 0) == -ESRCH && sys_join(k) == 0, "without flags the child is in the caller's job");
    check(sys_fork(SPAWN_FD3, 0) == -EINVAL && sys_fork(16, 0) == -EINVAL &&
          sys_fork(SPAWN_NEW_JOB | SPAWN_JOIN, 0) == -EINVAL, "spawn's other flags are refused");
    check(sys_fork(SPAWN_JOIN, 1) == -EPERM, "and so is joining a job not the caller's");
    int good = 0;
    for (int i = 0; i < 5; i++) {
        k = sys_fork(SPAWN_NEW_JOB | SPAWN_FOREGROUND, 0);
        if (k == 0) sys_exit(sys_tty_mode(0) >= 0 ? 0 : 1);  // foreground only
        if (k < 0) break;
        int status = sys_join(k);
        sys_wait_job(k);
        if (status == 0 && sys_tty_fg(0) == 0) good++;
    }
    check(good == 5, "SPAWN_FOREGROUND gives the child the terminal before it runs");

    // Hundreds of forks give back every frame: memory, page tables,
    // kernel stack.
    int before = frames_free_kb();
    int ok = 0;
    for (int i = 0; i < 500; i++) {
        k = sys_fork(0, 0);
        if (k == 0) {
            heap[i] = 'x';  // touch the copy
            sys_exit(i & 0x7F);
        }
        if (k > 0 && sys_join(k) == (i & 0x7F)) ok++;
    }
    int after = frames_free_kb();
    check(ok == 500, "500 forks, each joined with its status");
    check(before > 0 && after == before, "and the frames free are what they were");
    return check_summary("forktest");
}
