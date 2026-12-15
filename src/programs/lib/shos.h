// What the shell's core (shcore.c) asks of the system it runs on. Ringtail
// has one set (shos.c, over the system calls) and the host test another
// (tests/shos_host.c, over POSIX), so the same interpreter runs in both.
//
// Errors come back as a negative errno; Ringtail's numbers are Linux's.
#ifndef RINGTAIL_SHOS_H
#define RINGTAIL_SHOS_H

#include <stddef.h>

// How a file is opened for a redirection.
enum {
    SHO_READ,    // <
    SHO_WRITE,   // > and >|: created, emptied
    SHO_APPEND,  // >>: created, written at the end
    SHO_RDWR,    // <>: created, read and written from the start
};
int shos_open(const char* path, int how);
int shos_read(int fd, void* buf, size_t n);        // -EINTR when a signal came first
int shos_write(int fd, const void* buf, size_t n);
int shos_close(int fd);
int shos_dup2(int from, int to);                   // -EBADF when from is not open
int shos_pipe(int fds[2]);
int shos_isatty(int fd);
// What a message says about error e (positive) for path, or another name:
// only the description, which callers put after "what: ".
const char* shos_strerror(const char* what, int e);

// Where the shell keeps a descriptor it has moved out of the way while
// a redirection is in force: SHOS_SAVE_FIRST up to SHOS_SAVE_END - 1.
#define SHOS_SAVE_FIRST 10
#define SHOS_SAVE_END   16

// Whether file names match in either case (Ringtail's FAT: 1), for
// wildcards and the order they list in.
extern const int shos_fold_names;

enum { SHS_NONE, SHS_FILE, SHS_DIR };
// SHS_NONE if path is not there; *size gets a file's size.
int shos_stat(const char* path, long* size);
// The next entry of directory path after *cursor (0 to start): 1 with
// its name, 0 at the end, or -errno.
int shos_readdir(const char* path, int* cursor, char* name, size_t size, int* isdir);
// Where the program name would be started from (path: the shell's
// PATH, or 0), into out: 1, or 0 if there is none.
int shos_which(const char* name, const char* path, char* out, size_t size);
int shos_chdir(const char* path);
int shos_getcwd(char* buf, size_t size);
int shos_getpid(void);
int shos_kill(int id, int sig);
__attribute__((noreturn)) void shos_exit(int status);

// Starting a program. fds[0..2] are the caller's descriptors that become
// the child's 0, 1 and 2; -1 asks for it closed where the system can do
// that (Ringtail cannot: the child gets the caller's own). fd3, unless it
// is -1, becomes the child's 3. path is
// the program, as typed (a bare name is looked up where programs are),
// or SHOS_SELF for the shell itself. env is its environment:
// "NAME=value" strings, ending with 0. It starts with the signals
// SHT_IGNORE ignored. how says which job it goes in:
enum {
    SHJ_SAME,    // the caller's own
    SHJ_NEW_FG,  // a new job, given the terminal
    SHJ_NEW_BG,  // a new job, in the background
    SHJ_JOIN,    // the job `lead` leads
};
#define SHOS_SELF ((const char*)0)
int shos_spawn(const char* path, char* const* argv, char* const* env, const int fds[3], int fd3, int how, int lead);
// A copy of the shell, for a subshell: how and lead as for shos_spawn.
// 0 in the copy, its task id in the caller, or -errno. The copy has
// fds[0..2] as its 0, 1 and 2 (-1: closed) and nothing else open, and
// signals as a program starts with them.
int shos_fork(const int fds[3], int how, int lead);
// Replaces the shell with a program (exec), path, argv and env as for
// shos_spawn, which keeps the shell's descriptors but the ones it saves
// redirections in, and starts with signals as a program does. Returns only
// if that failed: -errno, the shell as it was.
int shos_exec(const char* path, char* const* argv, char* const* env);
// The environment the shell started with, as env above.
char* const* shos_environ(void);
// Waits for task id to end: its exit status (0-255), with *sig set to
// the signal that ended it or 0. -EINTR if a signal came first.
int shos_wait(int id, int* sig);
// After a job started with SHJ_NEW_FG: waits for everything in it, and
// takes the terminal back.
void shos_job_done(int lead);
// For job control, at the prompt: what job `lead` (started with
// SHJ_NEW_FG or SHJ_NEW_BG) did since last asked. SHW_ENDED: none of its
// tasks is alive. SHW_STOPPED: all of them are stopped, *sig by this
// signal. SHW_CONTINUED: it was continued. With SHW_NOHANG, 0 if none
// of that; without, it waits. -EINTR if a signal came first, -ESRCH if
// the job is not known (any more).
enum { SHW_ENDED = 1, SHW_STOPPED, SHW_CONTINUED };
#define SHW_NOHANG 1
int shos_job_wait(int lead, int flags, int* sig);
// Gives the terminal to job `lead`, or takes it back (0).
int shos_tty_fg(int lead);

// Signals for `trap`, numbered as Linux numbers them (1 to 31).
// SHT_CATCH: when sig comes, sh_trap_pending[sig] and then sh_trap_any
// are set (and a call it cut short says -EINTR); the core runs the
// action later. SHT_IGNORE: sig is ignored, here and in every program
// and copy of the shell started after. SHT_DEFAULT: back to what it was
// before the first shos_trap for it (the front end's handling, if any).
// -EINVAL for a signal that cannot be caught or ignored, or is not one.
enum { SHT_DEFAULT, SHT_IGNORE, SHT_CATCH };
int shos_trap(int sig, int how);
// The signals that were ignored when the shell started (bit sig): a
// shell that is not interactive leaves them so, whatever trap says.
// Called once, before any shos_trap.
unsigned shos_ignored(void);
extern volatile char sh_trap_pending[32];  // in shcore.c
extern volatile int sh_trap_any;

#endif
