# Plan: job control, then fork and exec

A design for two items in `TODO.md` ("Job control" under "Keep for Opus
on high", and "fork/exec" at the end). Phases 1 to 7 are built, as
described below where they differ from the first draft; phase 8,
copy-on-write, was measured and left for later (see there).
It was written against `ed641ba` and checked against the code then; read
the files it names again before starting a phase, since line-level details
drift. "What there is now" describes the code before phase 1.

## Order, and why

The two are usually said in one breath, but they do not depend on each
other here. Jobs already exist: `task_t.job` is a process group in all but
name (`kill(-job)`, the tty's `fg_job`, `SPAWN_NEW_JOB`/`SPAWN_JOIN`), and
the shell already puts every pipeline in a job of its own. Stopping and
continuing a job, Ctrl+Z, `fg` and `bg` need a new scheduler state, signal
defaults that are not "exit", a wait that sees stops, and the terminal
changing hands on a stop. None of that needs `fork`.

So the plan does job control first (phases 1 to 4) and `fork`/`exec`
second (phases 5 to 7). Job control is what a user notices; `fork` mostly
pays off inside the shell, which already gets the same effect by
re-spawning itself (`spawn_shell` and the fd3 records in `shcore.c`).
Either half can be done alone, and nothing in the first half has to be
redone when the second lands: `fork` takes the same job flags `spawn`
does.

## What there is now

`spawn` (`SYS_SPAWN`, `loader_spawn`) builds a new address space from a
file and starts a task in it, with copies of the caller's descriptors 0 to
2 (and 3 with `SPAWN_FD3`), in the caller's job, a new one, or one the
caller owns, optionally handed the terminal. There is no `fork`, no
`exec`, and no environment.

Signals (`signal.c`) are delivered only on the way back to ring 3, in
`interrupt_dispatch`, where the task holds no locks. Every default action
is "end the task" (`EXIT_SIGNAL(sig)`). `NSIG` is 16. A blocked or
sleeping task is woken by any signal it does not block, and the call it
was in returns `-EINTR`; nothing is restarted.

Tasks are READY, RUNNING, SLEEPING, BLOCKED or DEAD. A dead task with no
joiners is reaped by `schedule()` at once, and its status goes into a ring
of 64 (`exited[]`); there are no zombies, and ids are never reused.
`SYS_JOIN` waits for one task to end, `SYS_WAIT_JOB` for a whole job.

The terminal (`tty.c`) has one foreground job. `SYS_TTY_FG` hands it to a
job the caller owns and takes it back once every job handed to since is
dead (`handover[]`, `-EBUSY` otherwise). Ctrl+C sends SIGINT and Ctrl+\
SIGQUIT to the foreground job. A background job that reads the terminal
just reads it: `getc_wait` does not look at the job.

## Locking

Everything below runs under the big kernel lock and needs no new lock.
Stopping happens in `signal_deliver`, which runs with the lock held on the
way back to ring 3; only the task itself enters the stopped state, and
only `task_signal` (SIGCONT or SIGKILL, under the lock) leaves it, so the
scheduler always sees a consistent state. `fork` copies the address
space inside the system call, under the lock, and the parent is
single-threaded and inside that call, so its memory cannot change under
the copy. `exec` swaps CR3 for the calling task only. Tasks are
single-threaded and `schedule()` writes CR3 whenever it switches to a
task with a different one, so no other CPU can hold TLB entries for an
address space whose task is not running there: no shootdowns are needed,
for `exec` or for a later copy-on-write.

The cost is latency: an eager copy holds the lock for as long as copying
the parent takes, about 1 ms for a shell and tens of ms for a program with
a big heap. That is acceptable for now, and it is the measurement that
would justify copy-on-write (phase 8), not finer locks.

## Phase 1: signal groundwork

Grow `NSIG` to 32 (the masks are already `uint32_t`) and add the job
control signals with Linux's numbers: SIGCHLD 17, SIGCONT 18, SIGSTOP 19,
SIGTSTP 20, SIGTTIN 21, SIGTTOU 22, SIGWINCH 28. `EXIT_SIGNUM` takes its
range from `NSIG` and needs no change; `kill -l` in saklas and the signal
name tables in `ulib.c` and `wterm.c` do.

Give each signal a default action instead of "end": end (HUP INT KILL
USR1 USR2 PIPE ALRM TERM QUIT ILL TRAP ABRT BUS FPE SEGV, as now), ignore
(CHLD WINCH), stop (STOP TSTP TTIN TTOU) or continue (CONT). SIGSTOP, like
SIGKILL, cannot be caught, blocked or ignored.

A signal whose action is ignore (SIG_IGN, or a default of ignore) is
dropped in `task_signal` when it is sent, so it never wakes a blocked task
or interrupts a call. Unlike Linux, it is dropped even when blocked (Linux
keeps a blocked one pending in case a handler is set before it is
unblocked); nothing here needs that, and the rule is simpler. Setting an
action of ignore clears that signal if it is pending.

The parent gets SIGCHLD when a child ends (and, after phase 2, stops or
continues). It is ignored by default, so nothing changes for programs
that do not ask for it.

Tests: extend `sigtest` for the new numbers, default-ignore (SIGCHLD and
SIGWINCH sent to a program blocked in a read must not interrupt it), and
SIGSTOP refused by `sigaction` and `sigmask`.

## Phase 2: stopped tasks

A new state, `TASK_STOPPED`, which `schedule()` skips as it skips BLOCKED.

When `signal_deliver` picks a signal whose action is stop, the task sets
itself STOPPED, records that the stop is not yet reported, sends SIGCHLD
to its parent, wakes anyone waiting on it or its job, and calls
`schedule()`. It is at the safe point already (no locks, nothing half
done), which is why stops happen there and nowhere else. When it runs
again it goes round `signal_deliver` once more, for whatever else is
pending.

SIGCONT makes a stopped task READY (in `task_signal`), whether or not it
is blocked or caught, and discards pending stop signals; sending a stop
signal discards a pending SIGCONT. SIGKILL also wakes a stopped task, which
then ends. Other signals stay pending until it continues.

A stop must not cost the program its system call. A program stopped in
`read` is woken by the stop signal, the read returns `-EINTR`, and the
task stops on the way out; without more, `cat` resumed with `fg` would
see EINTR and quit. So when a call was interrupted and no handler ran
(the signal stopped the task or was ignored), the call is restarted, as
Linux does whatever SA_RESTART says: `interrupt_dispatch` keeps the number
in a local (`rax` is overwritten by the result), `signal_deliver` says
whether a handler ran, and if none did and the call returned `-EINTR`,
`arch_syscall_restart` puts the number back in `rax` and moves `rip` back
2 bytes (`syscall` and `int 0x80` are both 2). A rewound frame no longer has
`rcx == rip`, so it leaves by `iretq`, which is correct. A restarted
`sleep` sleeps its whole time again; acceptable until it takes a
deadline. Full SA_RESTART later uses the same mechanism.

A wait that sees stops. A new call, `SYS_WAITPID(id, int* status,
flags)` (74; `SYS_WAITPID` was taken): `id > 0` is one task, `id < 0` a job;
flags `WAIT_NOHANG`, `WAIT_STOPPED` and `WAIT_CONTINUED`; the result is
`WAITED_EXITED`, `WAITED_STOPPED` or `WAITED_CONTINUED` (0 for nothing yet
with `WAIT_NOHANG`), with the exit status, the stop signal or SIGCONT in
`*status`. A kill is an exit whose status is `EXIT_SIGNAL(sig)`. A task's stop or continue is
reported once (a flag on the task, cleared by the report). A job counts
as stopped when every live member is stopped and at least one stop is
unreported; reporting it clears all of them. Ended tasks come from the
same `exited[]` ring `SYS_JOIN` uses. `SYS_JOIN` and `SYS_WAIT_JOB` stay
as they are. There is no "any child" (`waitpid(-1)`): the shell knows its
jobs, and adding it means keeping unreported exits per parent, which the
ring cannot promise.

Orphaned stopped jobs. If the shell ends while a job of its is stopped,
nothing would ever continue it. POSIX's rule, cut to what Ringtail has:
when a task ends, every job whose leader it started that has a stopped
member gets SIGHUP and then SIGCONT. A pty hangup does the same for the
jobs it signals. And as on Unix, a job whose starter has ended ignores
SIGTSTP, SIGTTIN and SIGTTOU at their default, since nobody would continue
it; SIGSTOP still stops it.

Tests: a QEMU program (`stoptest`) that stops and continues a child and
checks `SYS_WAITPID` sees each once; SIGKILL to a stopped task; a read on a
pipe stopped and continued finishes with the right data and no EINTR; a
parent that ends with a stopped child leaves no task behind (the memory
check at the end of the suite catches leaks).

## Phase 3: the terminal

Ctrl+Z sends SIGTSTP to the foreground job unless the mode has
`TTY_NOSIG`, next to Ctrl+C in `input()`.

A background job (not `fg_job`) that reads its controlling terminal gets
SIGTTIN, sent to its whole job, and the read returns `-EINTR`, so it
stops and the read restarts when it is continued in the foreground. If
the reader ignores or blocks SIGTTIN, the read fails with EIO instead.
Changing the mode from the background (`tty_set_mode`, which refuses
today) sends SIGTTOU the same way, and goes through if SIGTTOU is ignored
or blocked. Writes from the background stay allowed (Linux's TOSTOP is
off by default). `poll` does not signal; it reports not ready. This
changes behaviour: today a background job can take keystrokes meant for
the shell, and after this it stops instead.

Handing the terminal back on a stop. The kernel does not move the
terminal by itself; the shell, told by `SYS_WAITPID` that its foreground job
stopped, takes it back with `SYS_TTY_FG(0)`, as it does when a job ends
(`shos_job_done`). `handover_locked` then has to accept a stopped job
where it now insists on a dead one. It also remembers that job's mode (a
slot per handover entry, so at most `HANDOVER_MAX`), and a later handover
to the job restores it: otherwise `fg` brings a stopped full-screen
program back with echo and line editing on.

Tests: in `qemu_test.py`, on the console and on a pty (`ptytest`): Ctrl+Z
on a running program returns to the prompt; a background `cat` that reads
the terminal stops instead of taking input; the mode comes back after
`fg`.

As built: Ctrl+Z is not sent while a program owns the display (it reads
scancodes itself), only on the console otherwise and on any pty. A
cooked line half typed when Ctrl+Z comes is dropped. With SIGTTOU
ignored, blocked or the job orphaned, a mode change from the background
fails with EPERM rather than going through as on Linux: the old refusal
stays, since a background program flipping the foreground's terminal to
raw is the bug it was there for. The same cases make a background read
fail with EIO. `file.c`'s `terminal_read` used to fail every background
read with EIO before the tty saw it; that check is gone, and the tty
decides (`background()`). The kept modes live in `kept[]` beside the
handover entries, and `task_job_running` tells the handover that a job
with only stopped members counts as gone.

## Phase 4: job control in the shell

All in `shcore.c` (and `shos.c`), interactive shells only.

A job table: the existing `MAX_BG` slots become entries with the job id,
the command text, and Running, Stopped or Done. A foreground job that
stops goes in the table with `[n]+ Stopped  cmd`, and the shell takes the
terminal back. Before each prompt the shell asks `SYS_WAITPID` with
`WAIT_NOHANG | WAIT_STOPPED` about each job and prints what changed. No
SIGCHLD handler is needed for that.

Built-ins: `jobs [-l]`, `fg [%job]`, `bg [%job]`, `wait %job`, and
`kill [-SIG] %job` (saklas's `kill` takes an id only today, and the job
form is a TODO item already). Job ids: `%n`, `%%`/`%+`, `%-`, and
`%string` for a command prefix. `fg` hands the terminal over and sends
SIGCONT to the job; `bg` sends SIGCONT only. `exit` with stopped jobs
warns once, as bash does; a second `exit` goes, and the kernel's orphan
rule cleans up.

`trap` comes after this, under "The rest of the shell": with SIGCHLD and
the rest in place it can be built as handlers that set a flag and actions
run between commands, which is the safe point the TODO entry asks for.

Tests: `gen_sh_cases.py` cases where bash --posix with `set -m` agrees
(`sleep 1 & jobs; wait %1`, `kill %1`); interactive ones in `qemu_test.py`
(Ctrl+Z, `jobs`, `bg`, `fg`, a stopped job when the shell exits). Update
the README's shell paragraph and Limits.

As built: job control is for the interactive shell only, so there are no
`gen_sh_cases.py` cases (bash's `set -m` output is not what a script
sees here); the tests are the job-control block in `qemu_test.py`. The
table holds 32 jobs and forgets the oldest. Four gaps left at first were
closed later, as bash does them: a stop goes on with the rest of the
command line but leaves every loop (`fg_wait`); an ended job is said
(`Done`, `Done(3)`, `Terminated`) at the next prompt or by `jobs`; `wait`
passes over a stopped job, and `bg` sets `$!`; and the one pipeline stage
the shell ran itself, a builtin at the head, is forked into the job when
interactive, so it cannot block on a stopped reader. saklas ignores
SIGTSTP, SIGTTIN and SIGTTOU once it knows it is interactive, and every
program it starts gets them at the default again, since spawn does not
pass signal actions on.

## Phase 5: fork

`SYS_FORK(flags, job)`. The flags are `spawn`'s job flags: new job,
join a job, take the terminal. Doing that in the kernel, while the child
is held (as `spawn` holds a child until the handover is done), removes
the race POSIX shells handle by calling `setpgid` in both parent and
child. The parent gets the child's id, the child 0.

The child gets:

- a copy of the address space. `as_clone` in `paging.c` walks the user
  half and copies every present page into a new frame (frames come
  zeroed; copy through the direct map), except frames marked
  `PTE_SHARED`, which it maps to the same frame;
- the parent's shared memory slots (`shm[]`), each object's count raised;
- every descriptor, through `ofile_get`, so offsets stay shared as with
  `spawn` (every kind already closes on the last reference, in
  `ofile_put`); the current directory and the terminal, each with a
  reference;
- the signal actions and mask, and an empty pending set;
- the FPU state: `fpu_save(&current->fpu)` first, since the parent's live
  state is in the registers, not in `task_t`;
- `brk_start`, `brk`, the name; not the windows (`gfx` checks the owner's
  id, and the child's differs).

The return path. A new task today starts in `task_trampoline`, which
enters ring 3 with `enter_user(ip, sp)` and clean registers. A forked
child must come back with every register the parent had, except `rax`. So
`fork` copies the parent's `regs_t` (the syscall frame at the top of its
kernel stack) to the top of the child's, sets `rax` to 0, and builds the
`switch_to` frame to return into a small stub, `fork_return`, which
unlocks the kernel as the trampoline does and jumps to `isr_return` with
the stack at that frame. `isr_return` pops the registers and leaves by
`iretq` (the `swapgs` and the checks are already there).

Out of memory partway through: destroy the half-built child and return
`-ENOMEM`; nothing in the parent changed.

Tests: a QEMU `forktest`: memory written after the fork is not seen by
the other side; a descriptor's offset is shared; shared memory is shared;
the child's exit status reaches the parent; 500 forks in a loop leave the
frame count where it started; fork with each job flag.

As built: as above, with `SYS_FORK` 75. The child is held, like a
spawned one, until the job and terminal flags are done. `forktest` has
the checks listed, mutation-checked.

## Phase 6: exec and close-on-exec

`SYS_EXEC(path, argv)`: replace the calling task's program, keeping its
id, job, parent, descriptors, directory, terminal, mask and pending
signals. Keeping the id is what makes `exec` worth having over spawn and
exit: whoever waits for the task, and the terminal's handover, see the
same task.

The order matters. Copy the path and arguments into the kernel first
(they live in the memory about to go). Build the new address space with
the loader's `load_image` and `setup_stack` into a fresh page table, as
`loader_spawn` does. Only then, past the point of no return: write the
new CR3 (the old one is still loaded and the task is running on it),
destroy the old address space, drop shared memory (`shm_task_exit`) and
windows (`gfx_task_exit`), set caught signals back to SIG_DFL (ignored
ones stay ignored, per POSIX), reset the FPU to the clean state, and
rewrite the syscall frame: `rip` at the entry point, `rsp` at the new
stack, every other register zeroed so nothing leaks. If loading fails,
the old program carries on with the error. A file that is not an ELF
gives ENOEXEC, as with `spawn`, and the shell runs it as a script.

Close-on-exec. Once a child inherits every descriptor and not just 0 to
2, a stray copy of a pipe's write end keeps the reader from ever seeing
end of file: the classic hang of a forked pipeline. So: a close-on-exec
bit per descriptor (a `uint16_t`, since `MAX_FDS` is 16), an open flag to
set it, a call to set or clear it (`SYS_FDFLAGS`), `dup2` clearing it on
the copy, and `exec` closing those descriptors. The shell marks its own
descriptors (scripts it reads, saved copies for redirections) and closes
the pipe ends a stage does not use before it execs.

An environment for programs is not part of this. If it is wanted, this is
the time to add it, to `exec` and `spawn` together, in one ABI change.

Tests: an `exectest`: exec keeps the id (the parent's join sees the
second program's status); a failed exec leaves the program running;
close-on-exec descriptors are closed and the rest are not; a handler is
reset and an ignored signal stays ignored.

As built: `SYS_EXEC` 76, `SYS_FDFLAGS` 77, `O_CLOEXEC` 0x80000 and
`FD_CLOEXEC` 1. `loader_exec` builds the image and `task_exec` (in
`task.c`) does everything past the point of no return. The shell reads a
script whole before running it, so it holds no script descriptor to
mark; the descriptors it saves for redirections (10 to 15) are marked
when its `exec` builtin runs, and a forked stage closes 3 and up after
setting up 0 to 2. `exectest` also checks bad pointers, E2BIG, and that
a failed exec leaves nothing behind for the next one. No environment was
added then; it came after phase 8, to `spawn` and `exec` together
(`spawn_opts_t.env`, the third argument of `SYS_EXEC`), along with
`spawn_opts_t.sigign` for signals the child starts out ignoring.

## Phase 7: the shell on fork

`spawn_shell` and `spawn_records` (the fd3 records that rebuild the
shell's variables, functions, options and positional parameters in a
re-spawned `sh -S`) become a `fork`: subshells, `&` lists, and pipeline
stages that are not plain programs. Plain programs keep `spawn`, which is
cheaper than fork plus exec and already does what they need. `exec`
becomes the real thing. On the host, `shos_host.c` uses the host's own
`fork`, so host tests and QEMU run the same code. Once the suite passes,
the records path and `sh -S` go: one way, not two.

Tests: the existing `gen_sh_cases.py` cases are the guard here; they
must all pass unchanged. Add a stress case (`for i in $(seq 200); do
(true) & done; wait`): more forks mean more exits through the 64-slot
`exited[]` ring, and a wait for an id that has fallen out of it gets
ESRCH. If that case fails, the fix is a bigger ring or per-parent
retention, not a workaround in the shell.

As built: `fork_shell` in `shcore.c` forks through `shos_fork` (which
takes the same job flags `spawn_prog` does) and gives the child what a
fresh shell had: not interactive, no loops, no capture, no jobs, every
signal at the default with none blocked, and only descriptors 0 to 2.
Subshells, `$(...)` that is not a plain program, pipeline stages the
shell runs, `&` lists and the writer of a big here-document all use it.
`exec` is a builtin that replaces the shell (a script goes to a fresh
`saklas`); one that fails ends a script with 126 or 127 and leaves the
prompt standing, as bash does. The records and `sh -S` are gone. The
stress case passes with the 64-slot ring as it is.

## Phase 8, only if measured: copy-on-write

If eager copying shows up (the lock held too long, or memory doubled by a
big program that forks), copy-on-write replaces it. It needs a reference
count per frame (`frame.c` is a free list with nothing per frame today),
a software PTE bit, and a write-fault path in `user_exception` before
`user_fault_fixup`. The trap waiting there: CR0.WP is set
(`paging.c`), so the kernel's own writes into a copy-on-write page fault
in ring 0, and `page_ok` in `usermem.c` treats a read-only page as
unwritable and returns EFAULT. Both have to break the copy first, or
`read()` into a buffer after a fork fails for no reason anyone can see.

As measured (2026-12-14; QEMU without KVM, two CPUs, best of three runs
of 100): `(true)` took 39 ms a time when a subshell was a fresh `sh -S`
and 10.7 ms as a fork, against 5.4 ms to start a small program
(`exectest nop`); `x=$(:; echo hi)` went from 43 ms to 20 ms. A fork of
the shell costs about two small program starts, so copy-on-write would
save a few milliseconds a subshell. It waits for a big program that
forks, or a lock held too long, to show up. Unverified: the 10 ms that
`$( )` adds over `( )` matches one timer tick (100 Hz) spent waiting on
the pipe, not the copy.

## Phases and models

| Phase | Claude | Codex |
|---|---|---|
| 1. Signal groundwork | Opus medium | Sol medium |
| 2. Stopped tasks, restart, `SYS_WAITPID` | Opus high | Sol high |
| 3. The terminal | Opus high | Sol high |
| 4. Job control in the shell | Opus high (Sonnet high can, with this plan) | Sol high |
| 5. fork | Opus high | Sol high |
| 6. exec and close-on-exec | Opus high | Sol high |
| 7. The shell on fork | Opus high | Sol high |
| 8. Copy-on-write | Opus xhigh | Sol xhigh |

Haiku: none of it; every phase is kernel or shell semantics where a quiet
mistake costs days. Sonnet: phase 4 only, if the kernel calls exist and
this section is its spec; the rest touches the kernel. Luna: not for these.

## Risks, in order of how likely they are to bite

- Leaked descriptors after fork: pipelines that never end. Phase 6's
  close-on-exec and the shell closing unused pipe ends.
- The restart after a stop rewinding a call that was not interrupted by a
  signal, or one that cannot be repeated. Only `-EINTR` from a signal
  triggers it; check every place that returns `-EINTR` (about 20).
- Background jobs stop where they used to read. Any QEMU test that reads
  the terminal from a `&` job changes meaning.
- The `exited[]` ring under fork-heavy scripts (phase 7's stress case).
- `NSIG` growing: everything is rebuilt together, but any table sized by a
  literal 16 instead of `NSIG` breaks silently. Grep for it.
