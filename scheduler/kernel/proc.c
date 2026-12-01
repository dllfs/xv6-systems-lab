#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

#define DEBUG_MLFQ 1  

#if DEBUG_MLFQ
#define LOG(fmt, ...) printf(fmt, ##__VA_ARGS__)
#else
#define LOG(fmt, ...)
#endif

static inline int is_worker_proc(struct proc *x) {
  if (!x || x->pid <= 2) return 0;
  struct proc *par = x->parent;
  if (!par) return 0;

  if (strncmp(par->name, "Q3_test", 16) == 0) return 1;
  if (strncmp(par->name, "q3_test", 16) == 0) return 1;
  return 0;
}

struct cpu cpus[NCPU];

struct proc proc[NPROC];
volatile int scheduler_paused = 0;
volatile int debug_exit_pid = 0;
int debug_fork_pending = 0;
volatile int need_resched = 0;  
uint benchmark_start = 0;
uint benchmark_end = 0;
int finished_procs = 0;
int  active_user_procs = 0;

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

int qslice[QLEVELS] = {3, 6, 12}; // time slices for each queue level
int rr_cursor[QLEVELS] = {0, 0, 0}; // round-robin cursor for each queue level

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;
  
  for(p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if(pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int) (p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;
  
  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
  for(p = proc; p < &proc[NPROC]; p++) {
      initlock(&p->lock, "proc");
      p->state = UNUSED;
      p->kstack = KSTACK((int) (p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu*
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc*
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;
  
  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc*
allocproc(void)
{
  struct proc *p;

  for(p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if(p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
  acquire(&tickslock);
  p->start_time = ticks;
  release(&tickslock);
  p->has_run = 0;
  if (p->pid > 2 && benchmark_start == 0) {
    benchmark_start = p->start_time; 
  }

  // Allocate a trapframe page.
  if((p->trapframe = (struct trapframe *)kalloc()) == 0){
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if(p->pagetable == 0){
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  p->qlev = 0;  
  if (p->pid > 2){
    LOG("[NEW] pid=%d started in Q0\n", p->pid);  
  }                
  p->time_slice_left = qslice[0];   
  p->last_boost_tick = 0;    
  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if(p->trapframe)
    kfree((void*)p->trapframe);
  p->trapframe = 0;
  if(p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->parent = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if(pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if(mappages(pagetable, TRAMPOLINE, PGSIZE,
              (uint64)trampoline, PTE_R | PTE_X) < 0){
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if(mappages(pagetable, TRAPFRAME, PGSIZE,
              (uint64)(p->trapframe), PTE_R | PTE_W) < 0){
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;
  
  p->cwd = namei("/");

  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if(n > 0){
    if(sz + n > TRAPFRAME) {
      return -1;
    }
    if((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if(n < 0){
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if((np = allocproc()) == 0){
    return -1;
  }

  // Copy user memory from parent to child.
  if(uvmcopy(p->pagetable, np->pagetable, p->sz) < 0){
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for(i = 0; i < NOFILE; i++)
    if(p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;
// ===================== [MLFQ CHANGE: Child process inherits fresh Q0 state ] =====================
  np->qlev = 0;
  np->time_slice_left = qslice[0];
  np->last_boost_tick = 0;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  np->state = RUNNABLE;
  release(&np->lock);
  // ===================== [BONUS CHANGE: Count new worker processes ] =====================
  if (is_worker_proc(np)) {
    active_user_procs++; 

    acquire(&tickslock);
    np->start_time = ticks;
    release(&tickslock);

    if (benchmark_start == 0) {
      benchmark_start = np->start_time;
    }
  }

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for(pp = proc; pp < &proc[NPROC]; pp++){
    if(pp->parent == p){
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if(p == initproc)
    panic("init exiting");

  // Close all open files.
  for(int fd = 0; fd < NOFILE; fd++){
    if(p->ofile[fd]){
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);
  
  acquire(&p->lock);
  // ===================== [BONUS CHANGE: Capture per-worker metrics + throughput ] =====================
  if (is_worker_proc(p)) {
    LOG("[FINISH] pid=%d qlev=%d exited\n", p->pid, p->qlev);

    acquire(&tickslock);
    p->end_time = ticks;
    release(&tickslock);

    uint turnaround = p->end_time - p->start_time;
    uint response   = p->first_run_time - p->start_time;

    LOG("[STATS] pid=%d start=%d first=%d end=%d response=%d turnaround=%d\n",
        p->pid, p->start_time, p->first_run_time, p->end_time,
        response, turnaround);

    finished_procs++;
    benchmark_end = p->end_time;

    active_user_procs--;

    if (active_user_procs == 0) {
      uint elapsed_ticks = (benchmark_end > benchmark_start)
                            ? (benchmark_end - benchmark_start) : 0;

      if (elapsed_ticks > 0) {
        int total_x100   = (finished_procs * 1000) / elapsed_ticks; 
        int ncpu = 3; 
        int per_x100     = total_x100 / ncpu;

        int ti = total_x100 / 100, tf = total_x100 % 100;
        int pi = per_x100   / 100, pf = per_x100   % 100;

        printf("[TPUT] finished=%d elapsed_ticks=%d → total≈%d.", finished_procs, elapsed_ticks, ti);
        if (tf < 10) printf("0");
        printf("%d procs/s (per CPU≈%d.", tf, pi);
        if (pf < 10) printf("0");
        printf("%d)\n", pf);
      }
    }
  }



  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for(;;){
    // Scan through table looking for exited children.
    havekids = 0;
    for(pp = proc; pp < &proc[NPROC]; pp++){
      if(pp->parent == p){
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if(pp->state == ZOMBIE){
          // Found one.
          pid = pp->pid;
          if(addr != 0 && copyout(p->pagetable, addr, (char *)&pp->xstate,
                                  sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          };
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if(!havekids || killed(p)){
      release(&wait_lock);
      return -1;
    }
    
    // Wait for a child to exit.
    sleep(p, &wait_lock);  //DOC: wait-sleep
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();
  c->proc = 0;
  for(;;){
    // Enable interrupts on this CPU to avoid deadlocks
    intr_on();
// ===================== [BONUS CHANGE: Pause scheduling loop for GUI interaction ] =====================
    while (scheduler_paused) {
      intr_on();
      asm volatile("wfi");  
    }
    extern int debug_fork_pending;
    if (debug_fork_pending) {
      debug_fork_pending = 0;

      struct proc *parent = 0;
      for (struct proc *pp = proc; pp < &proc[NPROC]; pp++) {
        if (pp->pid > 2 && pp->state == RUNNING) { parent = pp; break; }
      }
      if (!parent) {
        for (struct proc *pp = proc; pp < &proc[NPROC]; pp++) {
          if (pp->pid > 2 && pp->state == RUNNABLE) { parent = pp; break; }
        }
      }
      if (!parent) parent = initproc;

      intr_off();
      struct cpu *c2 = mycpu();
      struct proc *saved = c2->proc;
      c2->proc = parent;
      int newpid = kfork();
      c2->proc = saved;
      intr_on();

      (void)newpid; 
    }
    if (debug_exit_pid > 0) {
      int tgt = debug_exit_pid;
      debug_exit_pid = 0;

      if (tgt > 2) {
        for (struct proc *pp = proc; pp < &proc[NPROC]; pp++) {
          acquire(&pp->lock);
          if (pp->pid == tgt && pp->state != UNUSED) {
            pp->killed = 1;
            if (pp->state == SLEEPING)
              pp->state = RUNNABLE;
            release(&pp->lock);
            break;
          }
          release(&pp->lock);
        }
      }
    }



    

    // === MLFQ modification ===
    // Scan all three queues in order of priority: Q0 -> Q1 -> Q2
    int total_found = 0;
    for (int q = 0; q < QLEVELS; q++) {
      int found = 0;
      int start = rr_cursor[q];   // round-robin cursor for this queue

      // Search all processes starting from rr_cursor[q]
      for (int i = 0; i < NPROC; i++) {
        int idx = (start + i) % NPROC;
        p = &proc[idx];
        acquire(&p->lock);

        // Select only RUNNABLE processes that belong to the current queue
        if (p->state == RUNNABLE && p->qlev == q) {
          found = 1;
          total_found = 1;

          if (p->pid > 2){
            LOG("[Q%d] RUN → pid=%d (tick=%d)\n", p->qlev, p->pid, ticks);
          }
          

          // Switch to the selected process
          p->state = RUNNING;
          c->proc = p;
          if (p->has_run == 0) {
            acquire(&tickslock);
            p->first_run_time = ticks;
            release(&tickslock);
            p->has_run = 1;
          }


          // Ensure the process has a valid time slice
          if (p->time_slice_left <= 0 || p->time_slice_left > qslice[p->qlev])
            p->time_slice_left = qslice[p->qlev];

          // Perform context switch

          swtch(&c->context, &p->context);

          // When process returns here, it has either yielded or been preempted
          c->proc = 0;

          // Move the RR cursor forward for this queue
          rr_cursor[q] = (idx + 1) % NPROC;

          release(&p->lock);
          break;  // Only one process per scheduling round
        }

        release(&p->lock);
      }

      // If a process was found in a higher-priority queue, skip lower queues
      if (found)
        break;
    }

    // If no process was found at all, put the CPU in low-power wait state
    if (total_found == 0)
      asm volatile("wfi");
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if(!holding(&p->lock))
    panic("sched p->lock");
  if(mycpu()->noff != 1)
    panic("sched locks");
  if(p->state == RUNNING)
    panic("sched RUNNING");
  if(intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    first = 0;
    // ensure other cores see first=0.
    __sync_synchronize();

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){ "/init", 0 });
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Sleep on channel chan, releasing condition lock lk.
// Re-acquires lk when awakened.
void
sleep(void *chan, struct spinlock *lk)
{
  struct proc *p = myproc();
  
  // Must acquire p->lock in order to
  // change p->state and then call sched.
  // Once we hold p->lock, we can be
  // guaranteed that we won't miss any wakeup
  // (wakeup locks p->lock),
  // so it's okay to release lk.

  acquire(&p->lock);  //DOC: sleeplock1
  release(lk);

  // Go to sleep.
  p->chan = chan;
  p->state = SLEEPING;
  if (p->pid > 2){
    LOG("[SLEEP] pid=%d in Q%d\n", p->pid, p->qlev);
  }
  sched();

  // Tidy up.
  p->chan = 0;

  // Reacquire original lock.
  release(&p->lock);
  acquire(lk);
}

// Wake up all processes sleeping on channel chan.
// Caller should hold the condition lock.
void wakeup(void *chan) {
  struct proc *p;
  int preempt = 0;
  struct proc *cur = myproc();

  for (p = proc; p < &proc[NPROC]; p++) {
    if (p != cur) {
      acquire(&p->lock);
      if (p->state == SLEEPING && p->chan == chan) {
        p->state = RUNNABLE;
// ===================== [MLFQ CHANGE: Boost woken I/O tasks back to Q0 ] =====================
// (Optional design variant: Treat wake-up as interactive behavior.)
        if (p->pid > 2) {
          p->qlev = 0;
          p->time_slice_left = qslice[0];

          extern int rr_cursor[QLEVELS];
          rr_cursor[0] = (int)(p - proc);
        }
        // ===================== [MLFQ CHANGE: Request rescheduling if wakee outranks current runner ] =====================
        if (cur && cur->state == RUNNING && cur->qlev > p->qlev)
          preempt = 1;
      }
      release(&p->lock);
    }
  }

  if (preempt) {
    extern volatile int need_resched;
    need_resched = 1;
  }
}



// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  for(p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->pid == pid){
      p->killed = 1;
      if(p->state == SLEEPING){
        // Wake process from sleep().
        p->state = RUNNABLE;
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;
  
  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if(user_dst){
    return copyout(p->pagetable, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if(user_src){
    return copyin(p->pagetable, dst, src, len);
  } else {
    memmove(dst, (char*)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
  [UNUSED]    "unused",
  [USED]      "used",
  [SLEEPING]  "sleep ",
  [RUNNABLE]  "runble",
  [RUNNING]   "run   ",
  [ZOMBIE]    "zombie"
  };
  struct proc *p;
  char *state;

  printf("\n");
  for(p = proc; p < &proc[NPROC]; p++){
    if(p->state == UNUSED)
      continue;
    if(p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printf("%d %s %s", p->pid, state, p->name);
    printf("\n");
  }
}
// ===================== [BONUS CHANGE: GUI Pause/Resume hook ] =====================
void
debug_pause(void)
{
  scheduler_paused = 1;
}

void
debug_resume(void)
{
  scheduler_paused = 0;
}
// ===================== [BONUS CHANGE: GUI Fork hook ] =====================
void
debug_fork(void)
{
  debug_fork_pending = 1;   
}

// ===================== [BONUS CHANGE: GUI Exit hook ] =====================
void
debug_exit(int pid)
{
  struct proc *p;
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
      }
      release(&p->lock);
      return;
    }
    release(&p->lock);
  }
}

