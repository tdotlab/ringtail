// Tasks, the scheduler, and the primitives everything else uses to
// wait: blocking on a channel, sleeping, joining, mutexes.
//
// Rules that keep this correct:
//  - schedule() runs with interrupts off, always, and with the kernel
//    lock (interrupt.c), as all kernel code does. Every switch
//    happens inside it, so every task is switched out with IF=0 and
//    restores its own IF on the way back out of whatever called it.
//  - With more than one CPU, a task can be switched out on one and
//    back in on another. The ready ones are in one list, and any CPU
//    takes from it; a running one is marked so, and no other CPU
//    picks it. Each CPU has an idle task of its own, which runs only
//    there, when nothing else is ready; the boot CPU's heads the list,
//    the others are in no list.
//  - A task only ever frees its own resources while it can still
//    run (fds, display); its stack and address space are freed by
//    the scheduler later, from another task, once it is dead.
//  - Kills are requests. The target acts on them at a safe point.
#include "kernel.h"
#include "arch.h"
#include "console.h"
#include "task.h"
#include "mm.h"
#include "tty.h"
#include "drivers.h"
#include "interrupt.h"
#include "signal.h"
#include "ringtail/abi.h"

static task_t* task_list_head;  // the boot CPU's idle task
static int next_id;
static fpu_state_t fpu_clean;  // the state after reset, for new tasks

#define STACK_CANARY 0x5AFEC0DEu

extern void switch_to(uintptr_t* save_sp, uintptr_t new_sp);
extern void enter_user(uintptr_t ip, uintptr_t sp);

const char* task_state_name(task_state_t s) {
    switch (s) {
        case TASK_READY: return "ready";
        case TASK_RUNNING: return "running";
        case TASK_SLEEPING: return "sleeping";
        case TASK_BLOCKED: return "blocked";
        case TASK_DEAD: return "dead";
        case TASK_STOPPED: return "stopped";
    }
    return "?";
}

// The kernel itself never touches the FPU (it is compiled with
// general registers only), but programs may. Each task gets its own
// floating-point state (arch/fpu.h), saved and restored on every
// switch. That costs a few hundred cycles and avoids the
// lazy-switching machinery.
void fpu_init(void) {
    fpu_enable();
    fpu_save(&fpu_clean);
}

void task_init(void) {
    // The boot context becomes the idle task. It runs only when
    // nothing else can, and never blocks.
    extern char stack_top[];
    task_t* idle = task_idle_create(0, (uintptr_t)stack_top);
    if (!idle) panic("no memory for the idle task");
    next_id++;
    idle->next = idle;
    task_list_head = idle;
    task_idle_enter(idle);
}

// Idle tasks all have id 0, which only the boot CPU's can be found by.
task_t* task_idle_create(int cpu, uintptr_t stack_top) {
    task_t* t = kzalloc(sizeof(task_t));
    if (!t) return 0;
    t->is_idle = 1;
    t->state = TASK_RUNNING;
    t->cr3 = kernel_pd();
    t->kstack_top = stack_top;
    if (cpu == 0) strlcpy(t->name, "idle", TASK_NAME_MAX);
    else snprintf(t->name, TASK_NAME_MAX, "idle%d", cpu);
    t->fpu = fpu_clean;
    return t;
}

void task_idle_enter(task_t* idle) {
    cpu_t* c = this_cpu();
    c->idle = idle;
    c->task = idle;
    fpu_restore(&idle->fpu);
}

task_t* task_find(int id) {
    task_t* t = task_list_head;
    do {
        if (t->id == id) return t;
        t = t->next;
    } while (t != task_list_head);
    return 0;
}

int task_current_id(void) { return current ? current->id : 0; }
int task_is_user(void) { return current && current->user; }

static void check_canary(task_t* t) {
    if (t->kstack && *(uint32_t*)t->kstack != STACK_CANARY)
        panic("kernel stack overflow in task %d (%s)", t->id, t->name);
}

// Exit statuses of recently reaped tasks, so a join that arrives
// after the task already exited and was reaped still gets its status.
// Ids are never reused, so an entry cannot be mistaken for another task.
#define EXITED_CACHE 64
// The job and parent are kept too, so a pipeline can still add to a
// job whose leader has already finished.
static struct { int id, status, job, parent; } exited[EXITED_CACHE];
static int exited_pos;

static void reap(task_t* t) {
    exited[exited_pos].id = t->id;
    exited[exited_pos].status = t->exit_status;
    exited[exited_pos].job = t->job;
    exited[exited_pos].parent = t->parent;
    exited_pos = (exited_pos + 1) % EXITED_CACHE;
    // Unlink. The list is circular and the idle task is never reaped,
    // so it always has a predecessor.
    task_t* p = task_list_head;
    while (p->next != t) p = p->next;
    p->next = t->next;
    if (t->cr3 != kernel_pd()) as_destroy(t->cr3);
    kfree(t->kstack);
    kfree(t);
}

void schedule(void) {
    cpu_t* cpu = this_cpu();
    task_t* prev = cpu->task;
    uint32_t now = timer_ticks();
    cpu->kicked = 0;

    // Wake sleepers whose time has come, and reap the dead that
    // nobody is waiting on. prev cannot be reaped: its stack is the
    // one we are standing on.
    task_t* t = task_list_head->next;
    while (t != task_list_head) {
        task_t* nx = t->next;
        if ((t->state == TASK_SLEEPING || (t->state == TASK_BLOCKED && t->timed))
            && (int32_t)(now - t->wake_tick) >= 0) {
            t->state = TASK_READY;
            smp_kick_idle();
        }
        if (t->state == TASK_DEAD && t != prev && t->joiners == 0) reap(t);
        t = nx;
    }

    if (prev->state == TASK_RUNNING) prev->state = TASK_READY;

    // Round robin, starting after prev, or at the head after an idle
    // task (which may be in no list); this CPU's idle task only if
    // nobody else is ready. A task running on another CPU is not
    // ready, so it is not taken from there.
    task_t* next = 0;
    task_t* from = prev->is_idle ? task_list_head : prev;
    t = from->next;
    for (;;) {
        if (!t->is_idle && t->state == TASK_READY) { next = t; break; }
        if (t == from) break;
        t = t->next;
    }
    if (!next) next = cpu->idle;
    next->state = TASK_RUNNING;
    if (next == prev) return;
    if (prev->state == TASK_READY && !prev->is_idle) smp_kick_idle();  // preempted

    check_canary(prev);
    tss_set_kstack(next->kstack_top);
    if (next->cr3 != prev->cr3) write_cr3(next->cr3);
    fpu_save(&prev->fpu);
    fpu_restore(&next->fpu);
    cpu->task = next;
    cpu->switches++;
    // Until switch_to has saved prev's registers, its stack is in use
    // here; no other CPU can take it, ready as it is, without the lock
    // this one holds.
    switch_to(&prev->ksp, next->ksp);
}

void task_yield(void) {
    uint32_t f = irq_save();
    schedule();
    irq_restore(f);
}

void task_block(void* chan) {
    current->state = TASK_BLOCKED;
    current->wait_chan = chan;
    schedule();
    current->wait_chan = 0;
}

void task_block_timeout(void* chan, uint32_t until) {
    current->state = TASK_BLOCKED;
    current->wait_chan = chan;
    current->wake_tick = until;
    current->timed = 1;
    schedule();
    current->timed = 0;
    current->wait_chan = 0;
}

void task_wakeup(void* chan) {
    // The console's mutex is let go of before there are any tasks: the
    // list is empty then, and nobody can be waiting.
    if (!task_list_head) return;
    uint32_t f = irq_save();
    task_t* t = task_list_head;
    do {
        if (t->state == TASK_BLOCKED && t->wait_chan == chan) {
            t->state = TASK_READY;
            need_resched = 1;
            smp_kick_idle();
        }
        t = t->next;
    } while (t != task_list_head);
    irq_restore(f);
}

int task_sleep_ticks(uint32_t ticks) {
    uint32_t f = irq_save();
    uint32_t until = timer_ticks() + ticks;
    int r = 0;
    while ((int32_t)(timer_ticks() - until) < 0) {
        if (task_signalled(current)) { r = -EINTR; break; }
        current->wake_tick = until;
        current->state = TASK_SLEEPING;
        schedule();
    }
    irq_restore(f);
    return r;
}

// First code a new task runs, entered from switch_to's ret with
// interrupts still off and the kernel lock held. A kernel task keeps
// it; a user task lets go of it for ring 3.
static void task_trampoline(void) {
    task_t* t = current;
    if (t->user) {
        kernel_unlock();
        enter_user(t->user_ip, t->user_sp);  // does not return
    }
    sti();
    t->entry(t->arg);
    task_exit(0);
}

static task_t* task_alloc(const char* name) {
    task_t* t = kzalloc(sizeof(task_t));
    if (!t) return 0;
    t->kstack = kmalloc(KSTACK_SIZE);
    if (!t->kstack) { kfree(t); return 0; }
    *(uint32_t*)t->kstack = STACK_CANARY;
    t->kstack_top = (uintptr_t)t->kstack + KSTACK_SIZE;
    // A frame for switch_to to pop, returning into the trampoline.
    t->ksp = arch_task_stack(t->kstack_top, task_trampoline);
    t->cr3 = kernel_pd();
    t->parent = task_current_id();
    strlcpy(t->name, name, TASK_NAME_MAX);
    t->fpu = fpu_clean;
    return t;
}

static int held_chan;  // where held tasks wait for task_release

static int task_start(task_t* t, int held) {
    uint32_t f = irq_save();
    t->id = next_id++;
    if (!t->job) t->job = t->id;
    t->state = held ? TASK_BLOCKED : TASK_READY;
    t->wait_chan = held ? &held_chan : 0;
    t->next = task_list_head->next;
    task_list_head->next = t;
    if (!held) smp_kick_idle();
    irq_restore(f);
    return t->id;
}

int task_create_kernel(const char* name, void (*entry)(void*), void* arg) {
    task_t* t = task_alloc(name);
    if (!t) return -ENOMEM;
    t->entry = entry;
    t->arg = arg;
    return task_start(t, 0);  // a kernel task is its own job
}

int task_create_user(const char* name, uintptr_t pd, uintptr_t ip, uintptr_t sp,
                     uintptr_t brk, int job, const int std[SPAWN_FDS], int held, unsigned sigign) {
    task_t* t = task_alloc(name);
    if (!t) { as_destroy(pd); return -ENOMEM; }
    t->user = 1;
    t->cr3 = pd;
    t->user_ip = ip;
    t->user_sp = sp;
    t->brk_start = t->brk = brk;
    t->job = job;
    for (int sig = 1; sig < NSIG; sig++)
        if (sigign & SIGBIT(sig) & ~SIG_UNCATCHABLE) t->sig_action[sig].handler = SIG_IGN;
    files_init_std(t);
    if (std) files_inherit(t, current, std);
    return task_start(t, held);
}

int task_fork(const struct regs* r, int job, int held) {
    task_t* p = current;
    task_t* t = task_alloc(p->name);
    if (!t) return -ENOMEM;
    t->cr3 = as_clone(p->cr3);
    if (!t->cr3) {
        kfree(t->kstack);
        kfree(t);
        return -ENOMEM;
    }
    t->ksp = arch_fork_stack(t->kstack_top, r);
    t->user = 1;
    t->job = job;
    t->brk_start = p->brk_start;
    t->brk = p->brk;
    t->sig_blocked = p->sig_blocked;
    memcpy(t->sig_action, p->sig_action, sizeof t->sig_action);
    fpu_save(&t->fpu);  // the registers as they are now, not at the last switch
    shm_task_fork(t, p);
    files_fork(t, p);
    return task_start(t, held);
}

void task_exec(const char* name, uintptr_t pd, uintptr_t ip, uintptr_t sp, uintptr_t brk, struct regs* r) {
    task_t* t = current;
    // What lives in the old address space goes while it is still the
    // one loaded: shared memory unmaps itself from it.
    gfx_task_exit(t->id);
    shm_task_exit(t);
    uintptr_t old = t->cr3;
    uint32_t f = irq_save();
    t->cr3 = pd;
    write_cr3(pd);
    irq_restore(f);
    as_destroy(old);  // no CPU has it loaded: only this task used it
    files_exec(t);
    t->brk_start = t->brk = brk;
    strlcpy(t->name, name, TASK_NAME_MAX);
    // Handlers were addresses in the old image. Ignoring needs none.
    for (int i = 0; i < NSIG; i++) {
        sighandler_t h = t->sig_action[i].handler == SIG_IGN ? SIG_IGN : SIG_DFL;
        t->sig_action[i] = (sigaction_t){ h, 0, 0, 0 };
    }
    t->fpu = fpu_clean;
    fpu_restore(&fpu_clean);
    arch_exec_frame(r, ip, sp);
}

void task_release(int id) {
    uint32_t f = irq_save();
    task_t* t = task_find(id);
    if (t && t->state == TASK_BLOCKED && t->wait_chan == &held_chan) {
        t->wait_chan = 0;
        t->state = TASK_READY;
        smp_kick_idle();
    }
    irq_restore(f);
}

static void orphan_jobs(int id);

void task_exit(int status) {
    task_t* t = current;
    if (t->is_idle) panic("idle task exited");
    // Release what only this task can release cleanly, while it can
    // still block: open files (which take the filesystem lock) and
    // the display.
    files_close_all(t);
    gfx_task_exit(t->id);
    shm_task_exit(t);
    cli();
    t->exit_status = status;
    t->state = TASK_DEAD;
    task_wakeup(t);           // joiners
    task_wakeup(&next_id);    // job waiters
    task_signal(t->parent, SIGCHLD);
    orphan_jobs(t->id);
    schedule();
    panic("dead task %d was scheduled", t->id);
}

// The task that started a job (its leader's parent), or -1 if that is
// no longer known.
static int job_parent(int job) {
    task_t* l = task_find(job);
    if (l) return l->job == job ? l->parent : -1;
    for (int i = 0; i < EXITED_CACHE; i++)
        if (exited[i].id == job) return exited[i].job == job ? exited[i].parent : -1;
    return -1;
}

// Nobody is left who would continue the job: the task that started it
// has ended.
static int job_orphaned(int job) {
    int p = job_parent(job);
    if (p < 0) return 0;
    task_t* t = task_find(p);
    return !t || t->state == TASK_DEAD;
}

// What a stopped task's parent hears, and what its waiters see.
static void stop_changed(task_t* t, int report) {
    t->stop_report = report;
    t->job_stop_report = report;
    task_wakeup(t);
    task_wakeup(&next_id);
    task_signal(t->parent, SIGCHLD);
}

void task_stop(int sig) {
    task_t* t = current;
    if (t->sig_pending & SIGBIT(SIGKILL)) return;  // on its way out
    t->stop_sig = sig;
    t->state = TASK_STOPPED;
    stop_changed(t, WAITED_STOPPED);
    schedule();  // back when continued or killed
}

// With interrupts off. The stop signals and SIGCONT cancel each other
// out, and SIGCONT acts on a stopped task even if it ignores the
// signal itself.
static void send(task_t* t, int sig) {
    uint32_t bit = SIGBIT(sig);
    // A kernel task neither stops nor continues.
    if (!t->user && (bit & (SIG_STOPS | SIGBIT(SIGCONT)))) return;
    if (bit & SIG_STOPS) {
        __atomic_fetch_and(&t->sig_pending, ~SIGBIT(SIGCONT), __ATOMIC_SEQ_CST);
    } else if (sig == SIGCONT) {
        __atomic_fetch_and(&t->sig_pending, ~SIG_STOPS, __ATOMIC_SEQ_CST);
        if (t->state == TASK_STOPPED) {
            t->state = TASK_READY;
            stop_changed(t, WAITED_CONTINUED);
            smp_kick_idle();
        }
    }
    sighandler_t h = bit & SIG_UNCATCHABLE ? SIG_DFL : t->sig_action[sig].handler;
    if (h == SIG_IGN || (h == SIG_DFL && (bit & SIG_DFL_IGNORED))) return;
    // A job nobody can continue is not stopped from the terminal, as
    // on Unix; SIGSTOP still stops it.
    if (h == SIG_DFL && (bit & SIG_STOPS) && sig != SIGSTOP && job_orphaned(t->job)) return;
    // The target may be running on another CPU: the bit goes in
    // atomically, and it looks at its mask only on its own way out.
    __atomic_fetch_or(&t->sig_pending, bit, __ATOMIC_SEQ_CST);
    if (t->state == TASK_STOPPED) {
        // The rest wait for SIGCONT.
        if (sig == SIGKILL) {
            t->state = TASK_READY;
            smp_kick_idle();
        }
        return;
    }
    if (!(t->sig_blocked & bit)) {
        if (t->state == TASK_BLOCKED || t->state == TASK_SLEEPING) {
            t->state = TASK_READY;
            smp_kick_idle();
        }
        need_resched = 1;
    }
}

int task_signal(int id, int sig) {
    if (sig && !SIG_EXISTS(sig)) return -EINVAL;
    uint32_t f = irq_save();
    task_t* t = task_find(id);
    int r = 0;
    if (!t || t->state == TASK_DEAD) r = -ESRCH;
    else if (t->is_idle) r = -EPERM;
    else if (sig) send(t, sig);
    irq_restore(f);
    return r;
}

// A task that ends leaves every job it started that has a stopped task
// with nobody to continue it: each gets SIGHUP, then SIGCONT, so its
// tasks end unless they catch or ignore the hangup.
static void orphan_jobs(int id) {
    task_t* t = task_list_head;
    do {
        if (t->state == TASK_STOPPED && job_parent(t->job) == id) {
            int job = t->job;
            task_signal_job(job, SIGHUP);
            task_signal_job(job, SIGCONT);  // so no task of it is stopped any more
        }
        t = t->next;
    } while (t != task_list_head);
}

int task_signal_user(int id, int sig) {
    uint32_t f = irq_save();
    task_t* t = task_find(id);
    int r = !t || t->state == TASK_DEAD ? -ESRCH : !t->user ? -EPERM : task_signal(id, sig);
    irq_restore(f);
    return r;
}

int task_job_mine(int job) {
    if (job <= 0) return 0;
    if (job == current->job) return 1;
    uint32_t f = irq_save();
    task_t* leader = task_find(job);
    int ok = leader && leader->job == job && leader->parent == current->id;
    for (int i = 0; !leader && i < EXITED_CACHE; i++)
        if (exited[i].id == job)
            ok = exited[i].job == job && exited[i].parent == current->id;
    irq_restore(f);
    return ok;
}

// SYS_KILL with a negative id: every live user task of job `job`, as
// kill(-pgid) does on Unix. -ESRCH if none is alive. A job is the
// tasks a leader started without SPAWN_NEW_JOB, so this reaches a
// command's children, which killing the leader alone would leave
// running.
int task_signal_job_user(int job, int sig) {
    if (sig && !SIG_EXISTS(sig)) return -EINVAL;
    if (job <= 0) return -ESRCH;
    uint32_t f = irq_save();
    int found = 0;
    task_t* t = task_list_head;
    do {
        if (t->job == job && t->state != TASK_DEAD && !t->is_idle && t->user) {
            found = 1;
            if (sig) task_signal(t->id, sig);
        }
        t = t->next;
    } while (t != task_list_head);
    irq_restore(f);
    return found ? 0 : -ESRCH;
}

void task_signal_job(int job, int sig) {
    if (job <= 0) return;
    uint32_t f = irq_save();
    task_t* t = task_list_head;
    do {
        if (t->job == job && t->state != TASK_DEAD && !t->is_idle) task_signal(t->id, sig);
        t = t->next;
    } while (t != task_list_head);
    irq_restore(f);
}

void task_signal_tty(struct tty* tty, int sig) {
    uint32_t f = irq_save();
    task_t* t = task_list_head;
    do {
        if (t->tty == tty && t->state != TASK_DEAD && !t->is_idle) task_signal(t->id, sig);
        t = t->next;
    } while (t != task_list_head);
    irq_restore(f);
}

int task_join(int id) {
    uint32_t f = irq_save();
    task_t* t = task_find(id);
    int status = -ESRCH;
    if (!t) {
        for (int i = 0; i < EXITED_CACHE; i++)
            if (id > 0 && exited[i].id == id) status = exited[i].status;
    } else if (t != current && !t->is_idle) {
        t->joiners++;
        while (t->state != TASK_DEAD && !task_signalled(current)) task_block(t);
        status = t->state == TASK_DEAD ? t->exit_status : -EINTR;
        t->joiners--;
    }
    irq_restore(f);
    return status;
}

int task_job_alive(int job) {
    uint32_t f = irq_save();
    int alive = 0;
    task_t* t = task_list_head;
    do {
        if (t->job == job && t->state != TASK_DEAD && !t->is_idle) alive = 1;
        t = t->next;
    } while (t != task_list_head);
    irq_restore(f);
    return alive;
}

int task_job_running(int job) {
    uint32_t f = irq_save();
    int running = 0;
    task_t* t = task_list_head;
    do {
        if (t->job == job && t->state != TASK_DEAD && t->state != TASK_STOPPED && !t->is_idle) running = 1;
        t = t->next;
    } while (t != task_list_head);
    irq_restore(f);
    return running;
}

int task_tty_stop(int sig) {
    task_t* t = current;
    sighandler_t h = t->sig_action[sig].handler;
    if ((t->sig_blocked & SIGBIT(sig)) || h == SIG_IGN || (h == SIG_DFL && job_orphaned(t->job)))
        return -EIO;
    task_signal_job(t->job, sig);
    return -EINTR;
}

void task_wait_job(int job) {
    uint32_t f = irq_save();
    while (task_job_alive(job) && !task_signalled(current)) task_block(&next_id);
    irq_restore(f);
}

// What there is to report about one task, for task_wait: a WAITED_*,
// or 0. A report of a stop or a continue is taken.
static int task_report(task_t* t, int flags, int* status) {
    if (t->state == TASK_DEAD) {
        *status = t->exit_status;
        return WAITED_EXITED;
    }
    if (t->stop_report == WAITED_STOPPED && t->state == TASK_STOPPED && (flags & WAIT_STOPPED)) {
        t->stop_report = 0;
        *status = t->stop_sig;
        return WAITED_STOPPED;
    }
    if (t->stop_report == WAITED_CONTINUED && (flags & WAIT_CONTINUED)) {
        t->stop_report = 0;
        *status = SIGCONT;
        return WAITED_CONTINUED;
    }
    return 0;
}

// The same for a job: ended when no task of it is alive (the status is
// its leader's, or 0 if that is no longer known), stopped when every
// live one is stopped and one of them has not been reported yet.
static int job_report(int job, int flags, int* status) {
    int alive = 0, running = 0, stopped_new = 0, continued_new = 0, sig = 0;
    task_t* t = task_list_head;
    do {
        if (t->job == job && t->state != TASK_DEAD && !t->is_idle) {
            alive = 1;
            if (t->state != TASK_STOPPED) running = 1;
            else if (t->job_stop_report == WAITED_STOPPED) { stopped_new = 1; sig = t->stop_sig; }
            if (t->job_stop_report == WAITED_CONTINUED) continued_new = 1;
        }
        t = t->next;
    } while (t != task_list_head);
    int what = 0;
    if (!alive) {
        what = WAITED_EXITED;
        *status = 0;
        task_t* l = task_find(job);
        if (l && l->job == job) *status = l->exit_status;
        for (int i = 0; !l && i < EXITED_CACHE; i++)
            if (exited[i].id == job) *status = exited[i].status;
        return what;
    }
    if (!running && stopped_new && (flags & WAIT_STOPPED)) {
        what = WAITED_STOPPED;
        *status = sig;
    } else if (continued_new && (flags & WAIT_CONTINUED)) {
        what = WAITED_CONTINUED;
        *status = SIGCONT;
    } else {
        return 0;
    }
    // Taken: those reports are not given again.
    t = task_list_head;
    do {
        if (t->job == job && t->job_stop_report == what) t->job_stop_report = 0;
        t = t->next;
    } while (t != task_list_head);
    return what;
}

int task_wait(int id, int flags, int* status) {
    if (flags & ~(WAIT_NOHANG | WAIT_STOPPED | WAIT_CONTINUED)) return -EINVAL;
    if (id == 0) return -EINVAL;
    uint32_t f = irq_save();
    int r = -ESRCH;
    task_t* t = 0;
    if (id > 0) {
        t = task_find(id);
        for (int i = 0; !t && i < EXITED_CACHE; i++)
            if (exited[i].id == id) {
                *status = exited[i].status;
                r = WAITED_EXITED;
            }
        if (!t || t == current || t->is_idle) {
            irq_restore(f);
            return r;
        }
        t->joiners++;  // keeps it from being reaped while this waits
    } else if (id == (int)0x80000000u || !task_job_mine(-id)) {
        irq_restore(f);
        return r;
    }
    for (;;) {
        r = t ? task_report(t, flags, status) : job_report(-id, flags, status);
        if (r || (flags & WAIT_NOHANG)) break;
        if (task_signalled(current)) { r = -EINTR; break; }
        task_block(t ? (void*)t : (void*)&next_id);
    }
    if (t) t->joiners--;
    irq_restore(f);
    return r;
}

void task_format(sbuf_t* sb) {
    // Snapshot under cli, format afterwards.
    struct { int id, job, user; task_state_t state; uint32_t pages; char name[TASK_NAME_MAX]; } snap[32];
    int n = 0;
    uint32_t f = irq_save();
    task_t* t = task_list_head;
    do {
        if (n < 32) {
            snap[n].id = t->id;
            snap[n].job = t->job;
            snap[n].user = t->user;
            snap[n].state = t->state;
            snap[n].pages = t->user ? as_pages(t->cr3) : 0;
            strlcpy(snap[n].name, t->name, TASK_NAME_MAX);
            n++;
        }
        t = t->next;
    } while (t != task_list_head);
    irq_restore(f);
    sbprintf(sb, "  ID  JOB  KIND    STATE     MEM   NAME\n");
    for (int i = 0; i < n; i++) {
        char mem[12] = "-";
        if (snap[i].user) snprintf(mem, sizeof(mem), "%uK", snap[i].pages * 4);
        sbprintf(sb, "%4d %4d  %-6s  %-8s %5s   %s\n", snap[i].id, snap[i].job,
                 snap[i].user ? "user" : "kernel", task_state_name(snap[i].state), mem, snap[i].name);
    }
}

// ---- Mutexes ----

void mutex_lock(mutex_t* m) {
    uint32_t f = irq_save();
    if (m->locked && m->owner == current) {
        m->depth++;
    } else {
        while (m->locked) task_block(m);
        m->locked = 1;
        m->owner = current;
        m->depth = 1;
    }
    irq_restore(f);
}

void mutex_unlock(mutex_t* m) {
    uint32_t f = irq_save();
    if (m->owner != current) panic("mutex unlocked by a task that does not own it");
    if (--m->depth == 0) {
        m->locked = 0;
        m->owner = 0;
        task_wakeup(m);
    }
    irq_restore(f);
}
