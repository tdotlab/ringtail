// Stopping and continuing: SIGSTOP and the other stop signals,
// SIGCONT, SIGCHLD, waitpid's reports, a call cut short by a stop that
// starts again, and a stopped job whose starter ends. Children are this
// program again, with a role.
#include "ulib.h"

static void nap(int ms) { sys_pollfd(0, 0, ms); }

static int spawn_role(const char* role, int in, int out) {
    const char* argv[] = { "stoptest", role, 0 };
    spawn_opts_t o = { 0, 0, { in, out, -1 }, -1, 0, 0 };
    return sys_spawn_opts("stoptest", argv, &o);
}

static int spawn_job(const char* role, int out) {
    const char* argv[] = { "stoptest", role, 0 };
    spawn_opts_t o = { SPAWN_NEW_JOB, 0, { -1, out, -1 }, -1, 0, 0 };
    return sys_spawn_opts("stoptest", argv, &o);
}

// A number a child wrote on fd `fd`, ended by a newline.
static int read_number(int fd) {
    char buf[16] = { 0 };
    int n = 0;
    for (int r; n < (int)sizeof buf - 1 && (r = sys_read(fd, buf + n, 1)) > 0 && buf[n] != '\n';) n++;
    buf[n] = 0;
    int neg = buf[0] == '-';
    uint32_t v = 0;
    if (n == 0 || parse_uint(buf + neg, &v)) return -9999;
    return neg ? -(int)v : (int)v;
}

static void say_number(int v) {
    char msg[16];
    int n = snprintf(msg, sizeof msg, "%d\n", v);
    sys_write(STDOUT_FILENO, msg, (uint32_t)n);
}

static volatile int got[NSIG];
static void count(int sig) { got[sig]++; }

static int set(int sig, sighandler_t h) {
    sigaction_t a = { h, 0, 0, 0 };
    return sys_sigaction(sig, &a, 0);
}

static int wait_for(int id, int flags) {
    int st = -1;
    int r = sys_waitpid(id, &st, flags);
    return r > 0 ? r * 1000 + st : r;   // what and status in one number, for a check
}

// ---- Roles ----

// Says it is ready, reads fd 0 once and reports what the read returned.
static int reader(void) {
    say_number(0);
    char buf[8];
    int r = sys_read(STDIN_FILENO, buf, sizeof buf);
    say_number(r);
    return 0;
}

// Stops itself with SIGTSTP at its default; 7 once continued.
static int tstp(void) {
    raise(SIGTSTP);
    return 7;
}

// Catches SIGCONT, then stops: 9 if the handler ran on the way back.
static int conthandler(void) {
    set(SIGCONT, count);
    raise(SIGSTOP);
    return got[SIGCONT] == 1 ? 9 : 1;
}

// Starts `spin` as a job of its own and says its id. With `stop` it
// stops it first, so it is left stopped when this ends.
static int orphaner(int stop) {
    int gc = spawn_job("spin", -1);
    if (gc > 0 && stop) {
        sys_kill(gc, SIGSTOP);
        int st;
        sys_waitpid(gc, &st, WAIT_STOPPED);
    }
    say_number(gc);
    return 0;
}

// A job leader with one more task in its job; says that one's id.
static int leader(void) {
    int child = spawn_role("spin", -1, -1);
    say_number(child);
    for (;;) nap(1000);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2) {
        if (!strcmp(argv[1], "spin")) for (;;) nap(1000);
        if (!strcmp(argv[1], "reader")) return reader();
        if (!strcmp(argv[1], "tstp")) return tstp();
        if (!strcmp(argv[1], "conthandler")) return conthandler();
        if (!strcmp(argv[1], "orphan")) return orphaner(1);
        if (!strcmp(argv[1], "orphanrun")) return orphaner(0);
        if (!strcmp(argv[1], "leader")) return leader();
        return 2;
    }

    // ---- waitpid's checks ----
    int st = 0;
    check(sys_waitpid(1, &st, 8) == -EINVAL, "waitpid refuses flags nobody knows");
    check(sys_waitpid(0, &st, 0) == -EINVAL, "and id 0");
    check(sys_waitpid(sys_getpid(), &st, 0) == -ESRCH, "a program cannot wait for itself");
    check(sys_waitpid(30000, &st, 0) == -ESRCH, "nor for a task that never was");
    check(sys_waitpid((int)0x80000000u, &st, 0) == -ESRCH && sys_waitpid(-999999, &st, 0) == -ESRCH,
          "nor for a job that never was");

    // ---- Stopped, continued, each reported once ----
    int s = spawn_role("spin", -1, -1);
    check(s > 0, "a child to stop");
    check(sys_waitpid(s, (int*)0xFFFF800000000000ull, WAIT_NOHANG) == -EFAULT, "a status pointer into the kernel is refused");
    check(wait_for(s, WAIT_NOHANG | WAIT_STOPPED | WAIT_CONTINUED) == 0, "with WAIT_NOHANG a running child has nothing to report");
    check(sys_kill(s, SIGSTOP) == 0 && wait_for(s, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP,
          "SIGSTOP stops it, and waitpid says so and by what");
    check(wait_for(s, WAIT_STOPPED | WAIT_NOHANG) == 0, "once");
    check(wait_for(s, WAIT_NOHANG) == 0, "and without WAIT_STOPPED a stop is not reported at all");
    check(sys_kill(s, SIGCONT) == 0 && wait_for(s, WAIT_CONTINUED) == WAITED_CONTINUED * 1000 + SIGCONT,
          "SIGCONT continues it, and waitpid says so");
    check(wait_for(s, WAIT_CONTINUED | WAIT_NOHANG) == 0, "once");
    check(sys_kill(s, SIGSTOP) == 0 && wait_for(s, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP, "stopped again");
    check(sys_kill(s, SIGTERM) == 0, "a signal to a stopped task is taken");
    nap(50);
    check(sys_kill(s, 0) == 0 && wait_for(s, WAIT_NOHANG) == 0, "but waits for SIGCONT");
    check(sys_kill(s, SIGCONT) == 0 && wait_for(s, 0) == WAITED_EXITED * 1000 + EXIT_SIGNAL(SIGTERM),
          "then ends the task");
    check(wait_for(s, WAIT_NOHANG) == WAITED_EXITED * 1000 + EXIT_SIGNAL(SIGTERM), "and it can be asked again");

    s = spawn_role("spin", -1, -1);
    check(sys_kill(s, SIGSTOP) == 0 && wait_for(s, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP &&
          sys_kill(s, SIGKILL) == 0 && sys_join(s) == EXIT_SIGNAL(SIGKILL),
          "SIGKILL ends a stopped task without a SIGCONT");

    // ---- The other stop signals; SIGSTOP cannot be caught ----
    s = spawn_role("tstp", -1, -1);
    check(wait_for(s, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGTSTP, "SIGTSTP at its default stops a program");
    check(sys_kill(s, SIGCONT) == 0 && sys_join(s) == 7, "and it carries on where it was");
    s = spawn_role("conthandler", -1, -1);
    check(wait_for(s, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP && sys_kill(s, SIGCONT) == 0 && sys_join(s) == 9,
          "a handler for SIGCONT runs once the program is continued");
    check(set(SIGTSTP, count) == 0 && raise(SIGTSTP) == 0 && got[SIGTSTP] == 1, "a caught SIGTSTP only runs its handler");
    check(set(SIGTTIN, SIG_IGN) == 0 && raise(SIGTTIN) == 0, "an ignored SIGTTIN does nothing");
    check(set(SIGSTOP, count) == -EINVAL && set(SIGSTOP, SIG_IGN) == -EINVAL, "SIGSTOP can be neither caught nor ignored");
    check(sys_sigmask(SIG_BLOCK, SIGBIT(SIGSTOP)) == 0 && sys_sigmask(SIG_BLOCK, 0) == 0, "nor blocked");
    check(raise(SIGCONT) == 0 && raise(SIGWINCH) == 0, "SIGCONT and SIGWINCH at their default do nothing");

    // ---- SIGCHLD ----
    // At its default it is thrown away when sent, even while blocked,
    // so a handler set later does not see an old one.
    sys_sigmask(SIG_BLOCK, SIGBIT(SIGCHLD));
    s = spawn_role("tstp", -1, -1);
    wait_for(s, WAIT_STOPPED);
    sys_kill(s, SIGCONT);
    sys_join(s);
    check(set(SIGCHLD, count) == 0 && sys_sigmask(SIG_UNBLOCK, SIGBIT(SIGCHLD)) == (int)SIGBIT(SIGCHLD) && got[SIGCHLD] == 0,
          "SIGCHLD at its default is not kept, even blocked");
    // A child that does nothing else in between, so each comes alone.
    s = spawn_role("spin", -1, -1);
    check(sys_kill(s, SIGSTOP) == 0 && wait_for(s, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP && got[SIGCHLD] == 1,
          "a caught SIGCHLD comes when a child stops");
    check(sys_kill(s, SIGCONT) == 0 && got[SIGCHLD] == 2, "when it is continued");
    check(sys_kill(s, SIGTERM) == 0 && sys_join(s) == EXIT_SIGNAL(SIGTERM) && got[SIGCHLD] == 3, "and when it ends");
    set(SIGCHLD, SIG_DFL);

    // ---- A call a stop cut short starts again ----
    int in[2], out[2];
    check(sys_pipe(in) == 0 && sys_pipe(out) == 0, "pipes for a reader");
    s = spawn_role("reader", in[0], out[1]);
    sys_close(in[0]);
    sys_close(out[1]);
    check(read_number(out[0]) == 0, "a reader about to read");
    nap(50);   // into its read
    check(sys_kill(s, SIGSTOP) == 0 && wait_for(s, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP, "a reader stopped in its read");
    check(sys_kill(s, SIGCONT) == 0 && wait_for(s, WAIT_CONTINUED) == WAITED_CONTINUED * 1000 + SIGCONT, "and continued");
    nap(50);   // back into its read
    set(SIGPIPE, SIG_IGN);  // a reader that gave up would end this
    sys_write(in[1], "hi", 2);
    check(read_number(out[0]) == 2 && sys_join(s) == 0, "reads what comes next, with no EINTR");
    sys_close(in[1]);
    sys_close(out[0]);

    // ---- A job as a whole ----
    check(sys_pipe(out) == 0, "a pipe for a job leader");
    int job = spawn_job("leader", out[1]);
    sys_close(out[1]);
    int member = read_number(out[0]);
    sys_close(out[0]);
    check(job > 0 && member > 0, "a job of two");
    check(wait_for(-job, WAIT_NOHANG | WAIT_STOPPED) == 0, "a running job has nothing to report");
    check(sys_kill(member, SIGSTOP) == 0 && (nap(50), wait_for(-job, WAIT_NOHANG | WAIT_STOPPED)) == 0,
          "nor does one with only some of it stopped");
    check(wait_for(member, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP, "though that task is");
    check(sys_kill(job, SIGTSTP) == 0 && wait_for(-job, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGTSTP,
          "it is stopped when all of it is");
    check(sys_kill(-job, SIGCONT) == 0 && wait_for(-job, WAIT_CONTINUED) == WAITED_CONTINUED * 1000 + SIGCONT &&
          wait_for(-job, WAIT_NOHANG | WAIT_CONTINUED) == 0, "and continued, once");
    check(sys_kill(-job, SIGTERM) == 0 && wait_for(-job, 0) == WAITED_EXITED * 1000 + EXIT_SIGNAL(SIGTERM),
          "and ended, with its leader's status");
    check(sys_join(member) == EXIT_SIGNAL(SIGTERM), "every task of it");

    // ---- A stopped job whose starter ends ----
    check(sys_pipe(out) == 0, "a pipe for a starter");
    s = spawn_role("orphan", -1, out[1]);
    sys_close(out[1]);
    int gc = read_number(out[0]);
    sys_close(out[0]);
    check(gc > 0 && sys_join(s) == 0, "a program starts a job, stops it and ends");
    check(sys_join(gc) == EXIT_SIGNAL(SIGHUP), "the job gets SIGHUP and SIGCONT, so it ends");

    check(sys_pipe(out) == 0, "a pipe for another");
    s = spawn_role("orphanrun", -1, out[1]);
    sys_close(out[1]);
    gc = read_number(out[0]);
    sys_close(out[0]);
    check(gc > 0 && sys_join(s) == 0, "a job left running when its starter ends");
    check(wait_for(-gc, WAIT_NOHANG) == -ESRCH, "is not the caller's to wait for");
    check(sys_kill(gc, SIGTSTP) == 0, "SIGTSTP to it is taken");
    nap(50);
    check(wait_for(gc, WAIT_NOHANG | WAIT_STOPPED) == 0, "but does not stop it: nobody is left to continue it");
    check(sys_kill(gc, SIGSTOP) == 0 && wait_for(gc, WAIT_STOPPED) == WAITED_STOPPED * 1000 + SIGSTOP, "SIGSTOP still does");
    check(sys_kill(gc, SIGKILL) == 0 && sys_join(gc) == EXIT_SIGNAL(SIGKILL), "and SIGKILL ends it");

    return check_summary("stoptest");
}
