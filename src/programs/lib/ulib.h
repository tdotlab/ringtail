// Ringtail user library: system call wrappers and a few helpers.
// Wrappers return what the kernel returns: a result, or -errno.
#ifndef RINGTAIL_ULIB_H
#define RINGTAIL_ULIB_H

#include <stdint.h>
#include <stddef.h>
#include "ringtail/abi.h"
#include "lib.h"  // string functions, snprintf, strerror, parse_uint

// The syscall instruction, with the number in rax and the arguments in
// rdi, rsi and rdx, as for a C call; the result comes back in rax.
// Arguments and the result are register sized, so a pointer passes
// whole. The CPU itself uses rcx and r11 (the return address and the
// flags); the kernel keeps every other register. int 0x80 still works
// the same way, and keeps rcx and r11 too.
static inline long syscall3(long n, uintptr_t a, uintptr_t b, uintptr_t c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}
#define SC0(n) syscall3((n), 0, 0, 0)
#define SC1(n, a) syscall3((n), (uintptr_t)(a), 0, 0)
#define SC2(n, a, b) syscall3((n), (uintptr_t)(a), (uintptr_t)(b), 0)
#define SC3(n, a, b, c) syscall3((n), (uintptr_t)(a), (uintptr_t)(b), (uintptr_t)(c))

static inline int sys_print(const char* s, uint32_t len) { return SC2(SYS_PRINT, s, len); }
static inline __attribute__((noreturn)) void sys_exit(int status) {
    SC1(SYS_EXIT, status);
    for (;;) { }
}
static inline int sys_sleep(uint32_t seconds) { return SC1(SYS_SLEEP, seconds); }
static inline int sys_open(const char* path, int flags) { return SC2(SYS_OPEN, path, flags); }
static inline int sys_read(int fd, void* buf, uint32_t len) { return SC3(SYS_READ, fd, buf, len); }
static inline int sys_write(int fd, const void* buf, uint32_t len) { return SC3(SYS_WRITE, fd, buf, len); }
static inline int sys_close(int fd) { return SC1(SYS_CLOSE, fd); }
static inline int sys_delete(const char* path) { return SC1(SYS_DELETE, path); }
static inline int sys_mkdir(const char* path) { return SC1(SYS_MKDIR, path); }
static inline int sys_rmdir(const char* path) { return SC1(SYS_RMDIR, path); }
static inline int sys_chdir(const char* path) { return SC1(SYS_CHDIR, path); }
static inline int sys_getcwd(char* buf, uint32_t size) { return SC2(SYS_GETCWD, buf, size); }
static inline int sys_rename(const char* from, const char* to) { return SC2(SYS_RENAME, from, to); }
static inline int sys_stat(const char* path, dirent_t* d) { return SC2(SYS_STAT, path, d); }
static inline int sys_time(rtc_time_t* t) { return SC1(SYS_TIME, t); }
static inline int sys_settime(const rtc_time_t* t) { return SC1(SYS_SETTIME, t); }
static inline int sys_poll(uint32_t ticks) { return SC1(SYS_POLL, ticks); }
static inline int sys_ping(ping_t* p) { return SC1(SYS_PING, p); }
static inline int sys_socket(int type) { return SC1(SYS_SOCKET, type); }
static inline int sys_bind(int fd, int port) { return SC2(SYS_BIND, fd, port); }
static inline int sys_sendto(int fd, const udp_msg_t* m) { return SC2(SYS_SENDTO, fd, m); }
static inline int sys_recvfrom(int fd, udp_msg_t* m) { return SC2(SYS_RECVFROM, fd, m); }
static inline int sys_netconf(int op, netconf_t* c) { return SC2(SYS_NETCONF, op, c); }
static inline int sys_listen(int fd, int backlog) { return SC2(SYS_LISTEN, fd, backlog); }
static inline int sys_accept(int fd, sock_addr_t* a, int timeout_ms) { return SC3(SYS_ACCEPT, fd, a, timeout_ms); }
static inline int sys_connect(int fd, const sock_addr_t* a, int timeout_ms) { return SC3(SYS_CONNECT, fd, a, timeout_ms); }
static inline int sys_shutdown(int fd, int how) { return SC2(SYS_SHUTDOWN, fd, how); }
static inline int sys_sockaddr(int fd, int peer, sock_addr_t* a) { return SC3(SYS_SOCKADDR, fd, peer, a); }
static inline int sys_pollfd(pollfd_t* fds, int n, int timeout_ms) { return SC3(SYS_POLLFD, fds, n, timeout_ms); }
static inline int sys_fdtype(int fd) { return SC1(SYS_FDTYPE, fd); }
// Random bytes fit for keys, from the kernel's generator. At most
// RANDOM_MAX a call.
static inline int sys_random(void* buf, uint32_t len) { return SC2(SYS_RANDOM, buf, len); }
static inline int sys_seek(int fd, int32_t off, int whence) { return SC3(SYS_SEEK, fd, off, whence); }
static inline int sys_list(int index, char* buf, uint32_t size) { return SC3(SYS_LIST, index, buf, size); }
// The environment the program was started with (crt0 sets it):
// NAME=value strings, ending with NULL.
extern char** environ;
// argv[0] is conventionally the program name; the list ends with NULL.
// A child gets environ unless o->env says otherwise; an empty list,
// (const char* const[]){ 0 }, gives it none.
static inline int sys_spawn_opts(const char* name, const char* const* argv, const spawn_opts_t* o) {
    spawn_opts_t c = { 0, 0, { -1, -1, -1 }, -1, 0, 0 };
    if (o) c = *o;
    if (!c.env) c.env = (const char* const*)environ;
    return SC3(SYS_SPAWN, name, argv, &c);
}
static inline int sys_spawn(const char* name) { return sys_spawn_opts(name, 0, 0); }
static inline int sys_spawn_args(const char* name, const char* const* argv) { return sys_spawn_opts(name, argv, 0); }
static inline int sys_tty_fg(int job) { return SC1(SYS_TTY_FG, job); }
static inline int sys_wait_job(int job) { return SC1(SYS_WAIT_JOB, job); }
static inline int sys_kill(int id, int sig) { return SC2(SYS_KILL, id, sig); }
static inline int sys_readdir(const char* path, int* cursor, dirent_t* d) { return SC3(SYS_READDIR, path, cursor, d); }
static inline int sys_kinfo(int what, char* buf, uint32_t size) { return SC3(SYS_KINFO, what, buf, size); }
static inline int sys_set_color(int attr) { return SC1(SYS_SET_COLOR, attr); }
static inline int sys_power(int what) { return SC1(SYS_POWER, what); }
static inline int sys_pipe(int fds[2]) { return SC1(SYS_PIPE, fds); }
static inline int sys_dup2(int oldfd, int newfd) { return SC2(SYS_DUP2, oldfd, newfd); }
static inline int sys_tty_mode(int mode) { return SC1(SYS_TTY_MODE, mode); }
static inline int sys_save(const char* path, const void* buf, uint32_t len) { return SC3(SYS_SAVE, path, buf, len); }
static inline int sys_join(int id) { return SC1(SYS_JOIN, id); }
// Wait for a task, or a job (-job), to end, stop or continue (abi.h):
// a WAITED_*, 0 for WAIT_NOHANG with nothing yet, or -errno.
static inline int sys_waitpid(int id, int* status, int flags) { return SC3(SYS_WAITPID, id, status, flags); }
static inline int sys_fork(int flags, int job) { return SC2(SYS_FORK, flags, job); }
static inline int sys_exec_env(const char* name, const char* const* argv, const char* const* env) {
    return SC3(SYS_EXEC, name, argv, env);
}
static inline int sys_exec(const char* name, const char* const* argv) {
    return sys_exec_env(name, argv, (const char* const*)environ);
}
static inline int sys_fdflags(int fd, int flags) { return SC2(SYS_FDFLAGS, fd, flags); }
static inline int sys_getpid(void) { return SC0(SYS_GETPID); }
static inline uint32_t sys_ticks(void) { return (uint32_t)SC0(SYS_TICKS); }

static inline int sys_gfx_begin(void) { return SC1(SYS_GFX_BEGIN, GFX_CLASSIC); }
static inline int sys_gfx_begin_native(void) { return SC1(SYS_GFX_BEGIN, GFX_NATIVE); }
static inline int sys_gfx_info(gfx_info_t* i) { return SC1(SYS_GFX_INFO, i); }
static inline int sys_gfx_put(const gfx_put_t* p) { return SC1(SYS_GFX_PUT, p); }
static inline int sys_tty_size(int fd, tty_size_t* s) { return SC2(SYS_TTY_SIZE, fd, s); }
static inline int sys_gfx_end(void) { return SC0(SYS_GFX_END); }
static inline int sys_gfx_pixel(int x, int y, int color) { return SC3(SYS_GFX_PIXEL, x, y, color); }
static inline int sys_gfx_clear(int color) { return SC1(SYS_GFX_CLEAR, color); }
static inline int sys_gfx_rect(const gfx_rect_t* r) { return SC1(SYS_GFX_RECT, r); }
static inline int sys_gfx_line(const gfx_line_t* l) { return SC1(SYS_GFX_LINE, l); }
static inline int sys_gfx_text(const gfx_text_t* t) { return SC1(SYS_GFX_TEXT, t); }
static inline int sys_gfx_blit(const uint8_t* pixels) { return SC1(SYS_GFX_BLIT, pixels); }
static inline int sys_gfx_font(uint8_t* buf) { return SC1(SYS_GFX_FONT, buf); }
static inline int sys_mouse_state(mouse_state_t* m) { return SC1(SYS_MOUSE_STATE, m); }
static inline int sys_key_get(void) { return SC0(SYS_KEY_GET); }
static inline int sys_shm_new(uint32_t size, shm_info_t* i) { return SC2(SYS_SHM_NEW, size, i); }
static inline int sys_shm_map(uint32_t id, shm_info_t* i) { return SC2(SYS_SHM_MAP, id, i); }
static inline int sys_shm_unmap(uintptr_t addr) { return SC1(SYS_SHM_UNMAP, addr); }
static inline int sys_chan_listen(const char* name) { return SC1(SYS_CHAN_LISTEN, name); }
static inline int sys_chan_connect(const char* name) { return SC1(SYS_CHAN_CONNECT, name); }
static inline int sys_pty_open(int fds[2], const tty_size_t* size) { return SC2(SYS_PTY_OPEN, fds, size); }
static inline int sys_wait(int x, int y, int buttons) { return SC3(SYS_WAIT, x, y, buttons); }

// printf("addr " IPV4_FMT "\n", IPV4_ARGS(ip)) for an address in host order.
#define IPV4_FMT "%u.%u.%u.%u"
#define IPV4_ARGS(ip) (unsigned)(ip) >> 24, ((unsigned)(ip) >> 16) & 255, ((unsigned)(ip) >> 8) & 255, (unsigned)(ip) & 255
static inline int mask_bits(unsigned m) {
    int bits = 0;
    for (; m & 0x80000000u; m <<= 1) bits++;
    return bits;
}

// Memory. sbrk returns the old break, or NULL when memory runs out.
void* sbrk(int incr);
void* malloc(size_t size);
void* calloc(size_t count, size_t size);
void* realloc(void* p, size_t size);
void free(void* p);

// Output to stdout.
int print(const char* s);
int puts(const char* s);  // adds a newline
int printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int dprintf(int fd, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

// For mv and cp: where src goes when dst is given. If dst is an
// existing directory, that is dst/NAME with src's last name; else dst
// itself. 0, or -ENAMETOOLONG if it does not fit out.
int dest_path(const char* src, const char* dst, char* out, size_t size);

// Whether the last name in path follows the disk's rules (abi.h):
// printable, none of \" * : < > ? \\ |, no space first or space or dot
// last. "." and ".." count as fine.
int name_ok(const char* path);

// "PROG: WHAT: why" on standard error, for a failed call on a path. An
// -EINVAL on a name the disk would not take says so, rather than the
// bare "invalid argument".
void fs_error(const char* prog, const char* what, int e);

// Splits single-letter flags from operands. `known` lists the letters
// the program takes. Arguments such as -rf, anywhere before a "--", are
// flags (a lone "-" is an operand); the letters seen go into got (at
// least 32 bytes, a string), and "--" itself is dropped. On return argv
// holds the program name and then only the operands, *argc counting
// them. Returns 0, or the first letter not in `known`.
int getflags(int* argc, char** argv, const char* known, char* got);
static inline int has_flag(const char* got, char c) { return strchr(got, c) != 0; }

// The value of NAME in environ, or 0 if it has none.
const char* getenv(const char* name);

// Every entry of a directory, read before the caller touches any (so
// it may delete or create while it walks). Returns a malloc'd array of
// *count entries in the disk's order, to be free()d, or 0 with *err set
// to a negative errno. "." and ".." are left out.
dirent_t* read_dir(const char* path, uint32_t* count, int* err);

// Puts entries from read_dir in order by name, upper and lower case alike
// (the disk's own order is the order they were made in).
void sort_dirents(dirent_t* list, uint32_t count);

// dir + "/" + name into out (no doubled slash). 0, or -ENAMETOOLONG.
int join_path(char* out, size_t size, const char* dir, const char* name);

// Whether `dir` is the directory with id `id`, or lies inside it.
// Walks up through ".." from dir's parent; used to stop `cp -r a a/b`.
// A dir that does not exist yet is judged by its parent.
int path_inside(const char* dir_path, uint32_t id);

// Signals (ringtail/abi.h). sys_sigaction fills in act's restorer with
// ulib's own, which makes the SYS_SIGRETURN. signal() sets a plain
// handler (no mask, no flags) and returns the one before, or SIG_ERR.
#define SIG_ERR ((sighandler_t)-1)
int sys_sigaction(int sig, const sigaction_t* act, sigaction_t* old);
sighandler_t signal(int sig, sighandler_t handler);
// The mask before, or -errno.
static inline int sys_sigmask(int how, unsigned mask) { return SC2(SYS_SIGMASK, how, mask); }
static inline int raise(int sig) { return sys_kill(sys_getpid(), sig); }
// A signal's name without the SIG ("INT"), or 0 for none.
const char* signame(int sig);
// What it means, as a shell reports a program it ended ("Terminated").
const char* sigdescr(int sig);
// A signal from its name (INT or SIGINT, any case) or number; -1 for
// neither.
int signum(const char* s);

// Self-checking programs: check() prints one result line, and
// check_summary() prints the total and returns an exit status.
int check(int ok, const char* what);
int check_summary(const char* program);

#endif
