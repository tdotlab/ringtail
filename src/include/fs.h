// FAT16 filesystem on the primary ATA disk (diskfs.c) and the
// per-task file descriptor layer on top of it (file.c).
#ifndef RINGTAIL_FS_H
#define RINGTAIL_FS_H

#include <stdint.h>
#include "ringtail/abi.h"  // MAX_FDS, PATH_MAX, dirent_t
#include "sync.h"          // mutex_t

#define DISKFS_ROOT 0   // the root directory's node, which always exists

// Files and directories in use are nodes. The calls that return one
// return it with a reference held, and diskfs_unref drops it; nothing
// with a reference can be deleted. Paths are resolved from directory
// node `at` (DISKFS_ROOT, or one from diskfs_opendir) unless they
// start with '/'. Names are long and case-insensitive (abi.h has the
// rules); "." and ".." work as usual.
// The platform supplies the clock: the date and time as FAT words
// (abi.h, dirent_t). Entries are stamped when they are made and when
// their contents change.
void fs_clock(uint16_t* date, uint16_t* time);
int diskfs_init(void);           // 0, or -errno when there is no usable disk
int diskfs_ready(void);
int diskfs_lookup(int at, const char* path);   // file node; -EISDIR for a directory
int diskfs_opendir(int at, const char* path);  // directory node; -ENOTDIR for a file
int diskfs_create(int at, const char* path);   // new file node, -EEXIST if the name is taken
int diskfs_unlink(int at, const char* path);   // 0, -EBUSY while open, -EISDIR
int diskfs_mkdir(int at, const char* path);
int diskfs_rmdir(int at, const char* path);    // 0, -ENOTEMPTY, -EBUSY while in use
// Move or rename a file or directory. -EEXIST if `to` is taken,
// -EINVAL for a directory into itself. An open file stays open.
int diskfs_rename(int at, const char* from, const char* to);
int diskfs_stat(int at, const char* path, dirent_t* d);  // d->name is the last name, "/" for the root
uint32_t diskfs_size(int node);
int diskfs_pread(int node, void* buf, uint32_t len, uint32_t off);
int diskfs_pwrite(int node, const void* buf, uint32_t len, uint32_t off);
// Writes at the end of the file, wherever that is once no one else is
// writing, and puts that place in *off.
int diskfs_append(int node, const void* buf, uint32_t len, uint32_t* off);
int diskfs_truncate(int node, uint32_t len);
// Replace a file's contents in one step, creating it if needed.
// The new data is written to fresh clusters before the directory
// entry is switched, so a failed write leaves the old file intact.
int diskfs_write_file(int at, const char* path, const void* buf, uint32_t len);
// The entries of directory node dir, without "." and "..". *cursor
// starts at 0. Returns 0 with d filled, or -ENOENT after the last.
int diskfs_readdir(int dir, int* cursor, dirent_t* d);
// Absolute path of directory node dir. Returns its length.
int diskfs_getcwd(int dir, char* buf, uint32_t size);
void diskfs_ref(int node);
void diskfs_unref(int node);
int diskfs_refs(int node);
void diskfs_stats(uint32_t* clusters, uint32_t* free_clusters, uint32_t* cluster_bytes);
// 1 if name is a valid file name, 0 if not. Does not touch the disk.
int diskfs_name_ok(const char* name);

// ---- File descriptors ----

typedef enum { FD_NONE = 0, FD_TTY, FD_PTY, FD_FILE, FD_PIPE_R, FD_PIPE_W, FD_SOCKET, FD_TCP,
               FD_CHAN, FD_CHAN_LISTEN } fd_kind_t;

struct pipe;
struct tty;
struct socket;
struct tcp;
struct chan;
struct chan_listener;
// An open file: what open, pipe, socket and accept make, and what a
// task's descriptors point at. Copies of a descriptor, by dup2 or
// handed to a child by spawn, point at the same one, so they share its
// offset and flags, as in POSIX; it goes away with the last of them.
// The console's two are static and never counted or freed.
typedef struct ofile {
    int refs;            // descriptors pointing here, in every task
    fd_kind_t kind;
    int flags;
    int node;            // FD_FILE
    uint32_t offset;     // FD_FILE
    mutex_t lock;        // FD_FILE: a read, write or seek moves the offset whole
    struct pipe* pipe;   // FD_PIPE_R, FD_PIPE_W
    struct socket* sock; // FD_SOCKET (UDP)
    struct tcp* tcp;     // FD_TCP
    struct chan* chan;   // FD_CHAN
    int side;            // FD_CHAN: 0 connected, 1 accepted
    struct chan_listener* listener;  // FD_CHAN_LISTEN
    struct tty* tty;     // FD_TTY: a terminal; FD_PTY: a pty's master side
} ofile_t;

// Pipes (pipe.c). pipe_new returns a pipe with one reader and one
// writer counted. The read and write calls take kernel buffers and
// may block; a write returns only when all of it is in, or with the
// count so far once readers are gone (EPIPE if none went in).
struct pipe* pipe_new(void);
void pipe_ref(struct pipe* p, int writer);
void pipe_unref(struct pipe* p, int writer);  // frees it with the last end
int pipe_read(struct pipe* p, uint8_t* kbuf, uint32_t len);
int pipe_write(struct pipe* p, const uint8_t* kbuf, uint32_t len);
int pipe_events(struct pipe* p, int writer);  // POLL*

// Channels (chan.c). The read and write calls take kernel buffers and
// may block; chan_accept waits as SYS_ACCEPT says.
int chan_name_ok(const char* name);
int chan_listen(const char* name, struct chan_listener** out);
void chan_unlisten(struct chan_listener* l);  // closes the connections still waiting
int chan_connect(const char* name, struct chan** out);
int chan_accept(struct chan_listener* l, struct chan** out, int timeout_ms);
void chan_close(struct chan* c, int side);  // frees it with the second side
int chan_read(struct chan* c, int side, uint8_t* kbuf, uint32_t len);
int chan_write(struct chan* c, int side, const uint8_t* kbuf, uint32_t len);
int chan_events(struct chan* c, int side);
int chan_listener_events(struct chan_listener* l);

// SYS_POLLFD sleeps until something it may be waiting for changes:
// whatever makes a descriptor readable or writable calls poll_notify
// afterwards (safe from interrupt handlers).
void poll_notify(void);

struct task;
void files_init_std(struct task* t);
void files_close_all(struct task* t);
// Give child copies of parent's descriptors std[0..2] as its 0-2, and
// std[3] as its 3 unless that is -1: the same open files, so a child
// and its parent share the offset.
void files_inherit(struct task* child, struct task* parent, const int std[SPAWN_FDS]);
// A forked child: every descriptor a copy of parent's (the same open
// files, the same close-on-exec marks), and its directory and terminal.
void files_fork(struct task* child, struct task* parent);
// At exec: close the descriptors marked close-on-exec.
void files_exec(struct task* t);
int file_fd_ok(int fd);  // fd is open in the current task
// These operate on the current task and take user pointers.
int file_open(const char* uname, int flags);
int file_close(int fd);
int file_read(int fd, void* ubuf, uint32_t len);
int file_write(int fd, const void* ubuf, uint32_t len);
int file_seek(int fd, int32_t off, int whence);
int file_pipe(int* ufds);            // ufds[0] reads, ufds[1] writes
int file_pty(int* ufds, const tty_size_t* usize);  // SYS_PTY_OPEN
struct tty* file_tty_of(int fd);     // the terminal fd is, or 0
int file_tty_size(int fd, int* cols, int* rows);
int file_dup2(int oldfd, int newfd); // newfd becomes a copy of oldfd, unmarked
int file_fdflags(int fd, int flags); // SYS_FDFLAGS: the FD_* flags before; -1 only asks
int file_socket(int type);           // a new socket's descriptor, TCP or UDP
// The socket behind fd: 0 with *s set, -EBADF, -ENOTSOCK, or
// -EOPNOTSUPP for a socket of the other kind.
int file_get_socket(int fd, struct socket** s);
int file_get_tcp(int fd, struct tcp** c);
int file_accept(int fd, sock_addr_t* uaddr, int timeout_ms);  // the new connection's fd
int file_chan_listen(const char* uname);
int file_chan_connect(const char* uname);
int file_pollfd(pollfd_t* ufds, uint32_t n, int timeout_ms);
int file_fdtype(int fd);             // FDTYPE_*
// Path calls for the current task, relative to its directory. These
// take kernel strings; the syscalls copy them in first.
int file_chdir(const char* path);
int file_cwd(void);  // the current task's directory node

#endif
