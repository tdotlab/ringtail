// shos.h over Ringtail's system calls: what the shell's core (shcore.c)
// runs on here. The host test has its own (tests/shos_host.c).
#include "ulib.h"
#include "sh.h"
#include "shos.h"

const int shos_fold_names = 1;  // FAT: README and readme are one file

int shos_open(const char* path, int how) {
    static const int flags[] = { O_RDONLY, O_WRONLY | O_CREAT | O_TRUNC, O_WRONLY | O_CREAT | O_APPEND, O_RDWR | O_CREAT };
    return sys_open(path, flags[how]);
}

int shos_read(int fd, void* buf, size_t n) { return sys_read(fd, buf, (uint32_t)n); }
int shos_write(int fd, const void* buf, size_t n) { return sys_write(fd, buf, (uint32_t)n); }
int shos_close(int fd) { return sys_close(fd); }

int shos_dup2(int from, int to) {
    int r = sys_dup2(from, to);
    return r < 0 ? r : 0;
}

int shos_pipe(int fds[2]) { return sys_pipe(fds); }
int shos_isatty(int fd) { return sys_fdtype(fd) == FDTYPE_TTY; }

const char* shos_strerror(const char* what, int e) {
    if (e == EINVAL && what && *what && !name_ok(what)) return "not a valid file name";
    return strerror(-e);
}

int shos_stat(const char* path, long* size) {
    dirent_t d;
    if (sys_stat(path, &d) < 0) return SHS_NONE;
    *size = (long)d.size;
    return d.flags & DIRENT_DIR ? SHS_DIR : SHS_FILE;
}

// A bare name is a program in the root (the kernel looks nowhere else);
// any other is taken as it is. There is no PATH.
int shos_which(const char* name, const char* path, char* out, size_t size) {
    (void)path;
    long n;
    if (!*name) return 0;
    snprintf(out, size, "%s%s", strchr(name, '/') ? "" : "/", name);
    return shos_stat(out, &n) == SHS_FILE;
}

int shos_readdir(const char* path, int* cursor, char* name, size_t size, int* isdir) {
    dirent_t d;
    for (;;) {
        int r = sys_readdir(*path ? path : ".", cursor, &d);
        if (r <= 0) return r;
        if (!strcmp(d.name, ".") || !strcmp(d.name, "..")) continue;
        snprintf(name, size, "%s", d.name);
        *isdir = (d.flags & DIRENT_DIR) != 0;
        return 1;
    }
}

int shos_chdir(const char* path) { return sys_chdir(path); }

int shos_getcwd(char* buf, size_t size) {
    int r = sys_getcwd(buf, (uint32_t)size);
    return r < 0 ? r : 0;
}

int shos_getpid(void) { return sys_getpid(); }
int shos_kill(int id, int sig) { return sys_kill(id, sig); }
void shos_exit(int status) { sys_exit(status); }

// ---- Signals ----

// ign: what a program or copy of the shell started from here ignores:
// what was ignored at the start (start), and trap ''. Not what the front
// end ignores for itself. saved: the signals whose handling before the
// first shos_trap is in before[].
static unsigned start, ign, saved;
static sigaction_t before[NSIG];

unsigned shos_ignored(void) {
    sigaction_t a;
    for (int s = 1; s < NSIG; s++)
        if (SIG_EXISTS(s) && sys_sigaction(s, 0, &a) == 0 && a.handler == SIG_IGN) start |= 1u << s;
    ign = start;
    return start;
}

static void on_trap(int sig) {
    sh_trap_pending[sig] = 1;
    sh_trap_any = 1;
}

int shos_trap(int sig, int how) {
    if (!SIG_EXISTS(sig) || sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
    unsigned bit = 1u << sig;
    if (!(saved & bit) && sys_sigaction(sig, 0, &before[sig]) == 0) saved |= bit;
    if (how == SHT_DEFAULT) {
        if (saved & bit) sys_sigaction(sig, &before[sig], 0);
        ign = (ign & ~bit) | (start & bit);
        return 0;
    }
    ign = how == SHT_IGNORE ? ign | bit : ign & ~bit;
    return signal(sig, how == SHT_IGNORE ? SIG_IGN : on_trap) == SIG_ERR ? -EINVAL : 0;
}

int shos_spawn(const char* path, char* const* argv, char* const* env, const int fds[3], int fd3, int how, int lead) {
    static const int flags[] = { 0, SPAWN_NEW_JOB | SPAWN_FOREGROUND, SPAWN_NEW_JOB, SPAWN_JOIN };
    spawn_opts_t o = { flags[how] | (fd3 >= 0 ? SPAWN_FD3 : 0), how == SHJ_JOIN ? lead : 0, { fds[0], fds[1], fds[2] }, fd3,
                       (const char* const*)env, ign };
    return sys_spawn_opts(path == SHOS_SELF ? "/SAKLAS" : path, (const char* const*)argv, &o);
}

int shos_fork(const int fds[3], int how, int lead) {
    static const int flags[] = { 0, SPAWN_NEW_JOB | SPAWN_FOREGROUND, SPAWN_NEW_JOB, SPAWN_JOIN };
    int id = sys_fork(flags[how], how == SHJ_JOIN ? lead : 0);
    if (id) return id;
    // Each of fds goes up out of the way first, so no dup2 clobbers
    // another's source; then into place, and everything else shuts.
    int up[3], t = MAX_FDS;
    for (int i = 0; i < 3; i++) {
        up[i] = -1;
        if (fds[i] < 0) continue;
        do t--;
        while (t == fds[0] || t == fds[1] || t == fds[2]);
        if (sys_dup2(fds[i], t) == t) up[i] = t;
    }
    for (int i = 0; i < 3; i++) {
        if (up[i] >= 0) sys_dup2(up[i], i);
        else sys_close(i);
    }
    for (int fd = 3; fd < MAX_FDS; fd++) sys_close(fd);
    for (int s = 1; s < NSIG; s++)
        if (SIG_EXISTS(s)) signal(s, ign >> s & 1 ? SIG_IGN : SIG_DFL);
    sys_sigmask(SIG_SETMASK, 0);
    sh_interrupted = 0;
    saved = 0;
    return 0;
}

int shos_exec(const char* path, char* const* argv, char* const* env) {
    sigaction_t old[NSIG];
    for (int s = 1; s < NSIG; s++) {
        if (!SIG_EXISTS(s) || sys_sigaction(s, 0, &old[s]) < 0) continue;
        sighandler_t want = ign >> s & 1 ? SIG_IGN : SIG_DFL;
        if (old[s].handler != want) signal(s, want);
    }
    for (int fd = SHOS_SAVE_FIRST; fd < SHOS_SAVE_END; fd++) sys_fdflags(fd, FD_CLOEXEC);
    int e = sys_exec_env(path == SHOS_SELF ? "/SAKLAS" : path, (const char* const*)argv, (const char* const*)env);
    for (int s = 1; s < NSIG; s++)
        if (SIG_EXISTS(s)) sys_sigaction(s, &old[s], 0);
    return e;
}

char* const* shos_environ(void) { return environ; }

int shos_wait(int id, int* sig) {
    int st = 0, r = sys_waitpid(id, &st, 0);
    *sig = 0;
    if (r < 0) return r;  // -EINTR, whatever signal came; -ESRCH
    *sig = EXIT_SIGNUM(st);
    return *sig ? 128 + *sig : st & 255;
}

void shos_job_done(int lead) {
    sys_wait_job(lead);
    sys_tty_fg(0);
}

int shos_job_wait(int lead, int flags, int* sig) {
    int st = 0;
    int r = sys_waitpid(-lead, &st, WAIT_STOPPED | WAIT_CONTINUED | ((flags & SHW_NOHANG) ? WAIT_NOHANG : 0));
    *sig = r == WAITED_STOPPED ? st : 0;
    switch (r) {
    case WAITED_EXITED: return SHW_ENDED;
    case WAITED_STOPPED: return SHW_STOPPED;
    case WAITED_CONTINUED: return SHW_CONTINUED;
    default: return r;
    }
}

int shos_tty_fg(int lead) { return sys_tty_fg(lead); }
