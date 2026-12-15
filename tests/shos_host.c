// shos.h over POSIX, so the shell's core runs on the host (test_sh). A
// child starts with fork and exec; the shell itself is /proc/self/exe.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "shos.h"

const int shos_fold_names = 0;

static int neg(int r) { return r < 0 ? -errno : r; }

int shos_open(const char* path, int how) {
    static const int flags[] = { O_RDONLY, O_WRONLY | O_CREAT | O_TRUNC, O_WRONLY | O_CREAT | O_APPEND, O_RDWR | O_CREAT };
    return neg(open(path, flags[how], 0666));
}

int shos_read(int fd, void* buf, size_t n) { return neg((int)read(fd, buf, n)); }
int shos_write(int fd, const void* buf, size_t n) { return neg((int)write(fd, buf, n)); }
int shos_close(int fd) { return neg(close(fd)); }
int shos_dup2(int from, int to) { return neg(dup2(from, to)); }
int shos_pipe(int fds[2]) { return neg(pipe(fds)); }
int shos_isatty(int fd) { return isatty(fd); }

const char* shos_strerror(const char* what, int e) {
    (void)what;
    switch (e) {  // dash's words, so the cases compare
    case ENOENT: return "No such file or directory";
    case EACCES: return "Permission denied";
    case EISDIR: return "Is a directory";
    }
    return strerror(e);
}

int shos_stat(const char* path, long* size) {
    struct stat st;
    if (stat(path, &st) < 0) return SHS_NONE;
    *size = (long)st.st_size;
    return S_ISDIR(st.st_mode) ? SHS_DIR : SHS_FILE;
}

int shos_readdir(const char* path, int* cursor, char* name, size_t size, int* isdir) {
    DIR* d = opendir(*path ? path : ".");
    if (!d) return -errno;
    struct dirent* e;
    int k = 0, r = 0;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (k++ < *cursor) continue;
        snprintf(name, size, "%s", e->d_name);
        *isdir = e->d_type == DT_DIR;
        if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK) {
            char full[4096];
            struct stat st;
            snprintf(full, sizeof full, "%s/%s", path, e->d_name);
            *isdir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        }
        *cursor = k;
        r = 1;
        break;
    }
    closedir(d);
    return r;
}

int shos_chdir(const char* path) { return neg(chdir(path)); }
int shos_getcwd(char* buf, size_t size) { return getcwd(buf, size) ? 0 : -errno; }
int shos_getpid(void) { return getpid(); }
int shos_kill(int id, int sig) { return neg(kill(id, sig)); }
void shos_exit(int status) { _exit(status); }

// ---- Signals ----

// As in shos.c: ign is what a child ignores (what was ignored at the
// start, and trap ''); saved, the signals whose handling before the
// first shos_trap is in before[]. SIGPIPE does not count as ignored at
// the start: sh_host ignores it for itself, as a front end would.
static unsigned start, ign, saved;
static struct sigaction before[32];

unsigned shos_ignored(void) {
    struct sigaction a;
    for (int s = 1; s < 32; s++)
        if (s != SIGPIPE && sigaction(s, 0, &a) == 0 && a.sa_handler == SIG_IGN) start |= 1u << s;
    ign = start;
    return start;
}

static void on_trap(int sig) {
    sh_trap_pending[sig] = 1;
    sh_trap_any = 1;
}

int shos_trap(int sig, int how) {
    if (sig < 1 || sig > 31 || sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
    unsigned bit = 1u << sig;
    if (!(saved & bit) && sigaction(sig, 0, &before[sig]) == 0) saved |= bit;
    if (how == SHT_DEFAULT) {
        if (saved & bit) sigaction(sig, &before[sig], 0);
        ign = (ign & ~bit) | (start & bit);
        return 0;
    }
    ign = how == SHT_IGNORE ? ign | bit : ign & ~bit;
    struct sigaction a;
    memset(&a, 0, sizeof a);  // no SA_RESTART: a wait is cut short, as on Ringtail
    a.sa_handler = how == SHT_IGNORE ? SIG_IGN : on_trap;
    return sigaction(sig, &a, 0) < 0 ? -EINVAL : 0;
}

// What a child starts with: ign ignored, the rest as the system sets them.
static void child_signals(void) {
    for (int s = 1; s < 32; s++)
        if (s != SIGKILL && s != SIGSTOP) signal(s, ign >> s & 1 ? SIG_IGN : SIG_DFL);
}

static int runnable(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

int shos_which(const char* name, const char* path, char* out, size_t size) {
    if (!*name) return 0;
    if (strchr(name, '/')) {
        snprintf(out, size, "%s", name);
        return runnable(out);
    }
    if (!path) path = "/usr/bin:/bin";
    while (*path) {
        const char* c = strchr(path, ':');
        size_t n = c ? (size_t)(c - path) : strlen(path);
        snprintf(out, size, "%.*s%s%s", (int)n, path, n ? "/" : "", name);
        if (runnable(out)) return 1;
        path += n + (c != 0);
    }
    return 0;
}

// Like execvpe, without its habit of handing a file that is not a program
// to /bin/sh: ENOEXEC comes back, and the core runs it. The PATH looked
// in is env's.
static int exec_path(const char* name, char* const* argv, char* const* env) {
    if (strchr(name, '/')) {
        execve(name, argv, env);
        return errno;
    }
    const char* path = "/usr/bin:/bin";
    for (char* const* e = env; *e; e++)
        if (!strncmp(*e, "PATH=", 5)) path = *e + 5;
    int err = ENOENT;
    char full[4096];
    while (*path) {
        const char* c = strchr(path, ':');
        size_t n = c ? (size_t)(c - path) : strlen(path);
        snprintf(full, sizeof full, "%.*s%s%s", (int)n, path, n ? "/" : "", name);
        execve(full, argv, env);
        if (errno != ENOENT && errno != ENOTDIR) err = errno;
        if (errno == ENOEXEC) return err;
        path += n + (c != 0);
    }
    return err;
}

int shos_spawn(const char* path, char* const* argv, char* const* env, const int fds[3], int fd3, int how, int lead) {
    (void)how;
    (void)lead;  // no job control on the host
    int rep[2];
    if (pipe2(rep, O_CLOEXEC) < 0) return -errno;
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(rep[0]);
        close(rep[1]);
        return -e;
    }
    if (pid == 0) {
        // Move what becomes 0-3 above everything first, so no dup2 clobbers
        // another's source.
        int want[4] = { fds[0], fds[1], fds[2], fd3 }, moved[4];
        for (int i = 0; i < 4; i++) moved[i] = want[i] >= 0 ? fcntl(want[i], F_DUPFD, 64) : -1;
        for (int i = 0; i < 4; i++) {
            if (moved[i] >= 0) dup2(moved[i], i);
            else close(i);  // fds[i] -1: closed
        }
        int keep = rep[1];
        for (int fd = 4; fd < 1024; fd++)
            if (fd != keep) close(fd);
        child_signals();
        int e;
        if (path == SHOS_SELF) {
            execve("/proc/self/exe", argv, env);
            e = errno;
        } else {
            e = exec_path(path, argv, env);
        }
        (void)!write(keep, &e, sizeof e);
        _exit(127);
    }
    close(rep[1]);
    int e = 0;
    ssize_t r;
    while ((r = read(rep[0], &e, sizeof e)) < 0 && errno == EINTR) {}
    close(rep[0]);
    if (r == (ssize_t)sizeof e) {
        waitpid(pid, 0, 0);
        return -e;
    }
    return pid;
}

int shos_fork(const int fds[3], int how, int lead) {
    (void)how;
    (void)lead;
    pid_t pid = fork();
    if (pid) return pid < 0 ? -errno : pid;
    int moved[3];
    for (int i = 0; i < 3; i++) moved[i] = fds[i] >= 0 ? fcntl(fds[i], F_DUPFD, 64) : -1;
    for (int i = 0; i < 3; i++) {
        if (moved[i] >= 0) dup2(moved[i], i);
        else close(i);
    }
    for (int fd = 3; fd < 1024; fd++) close(fd);
    child_signals();
    saved = 0;
    return 0;
}

int shos_exec(const char* path, char* const* argv, char* const* env) {
    struct sigaction old[32];
    for (int s = 1; s < 32; s++) sigaction(s, 0, &old[s]);
    child_signals();
    for (int fd = SHOS_SAVE_FIRST; fd < SHOS_SAVE_END; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);
    int e;
    if (path == SHOS_SELF) {
        execve("/proc/self/exe", argv, env);
        e = errno;
    } else {
        e = exec_path(path, argv, env);
    }
    for (int s = 1; s < 32; s++)
        if (s != SIGKILL && s != SIGSTOP) sigaction(s, &old[s], 0);
    return -e;
}

char* const* shos_environ(void) { return environ; }

// Ringtail keeps an ended task's status for whoever asks again, as its
// shell expects (a job's end is noticed, then wait $! asks); so does this.
static struct { int id, st; } reaped[64];
static int reaped_pos;

int shos_wait(int id, int* sig) {
    int st = -1;
    for (int i = 0; i < 64; i++)
        if (reaped[i].id == id && id > 0) st = reaped[i].st;
    if (st < 0) {
        if (waitpid(id, &st, 0) < 0) return -errno;
        reaped[reaped_pos].id = id;
        reaped[reaped_pos].st = st;
        reaped_pos = (reaped_pos + 1) % 64;
    }
    *sig = 0;
    if (WIFSIGNALED(st)) {
        *sig = WTERMSIG(st);
        return 128 + *sig;
    }
    return WEXITSTATUS(st);
}

void shos_job_done(int lead) { (void)lead; }
// The host test has no job control: a job never stops, and has ended
// once its leader has (looked at without taking its status).
int shos_job_wait(int lead, int flags, int* sig) {
    *sig = 0;
    for (int i = 0; i < 64; i++)
        if (reaped[i].id == lead && lead > 0) return SHW_ENDED;
    siginfo_t si;
    si.si_pid = 0;
    if (waitid(P_PID, (id_t)lead, &si, WEXITED | WNOWAIT | ((flags & SHW_NOHANG) ? WNOHANG : 0)) < 0)
        return errno == EINTR ? -EINTR : -ESRCH;
    return si.si_pid ? SHW_ENDED : 0;
}
int shos_tty_fg(int lead) { (void)lead; return 0; }
