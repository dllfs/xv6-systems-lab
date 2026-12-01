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


struct spinlock tickslock;
uint ticks;
extern int qslice[3];
extern int rr_cursor[3];
extern struct proc proc[NPROC];
#define BOOST_INTERVAL 100

extern char trampoline[], uservec[];

// in kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// set up to take exceptions and traps while in the kernel.
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

//
// handle an interrupt, exception, or system call from user space.
// called from, and returns to, trampoline.S
// return value is user satp for trampoline.S to switch to.
//
uint64
usertrap(void)
{
  int which_dev = 0;

  if((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  // send interrupts and exceptions to kerneltrap(),
  // since we're now in the kernel.
  w_stvec((uint64)kernelvec);  //DOC: kernelvec

  struct proc *p = myproc();
  
  // save user program counter.
  p->trapframe->epc = r_sepc();
  
  if(r_scause() == 8){
    // system call

    if(killed(p))
      kexit(-1);

    // sepc points to the ecall instruction,
    // but we want to return to the next instruction.
    p->trapframe->epc += 4;

    // an interrupt will change sepc, scause, and sstatus,
    // so enable only now that we're done with those registers.
    intr_on();

    syscall();
  } else if((which_dev = devintr()) != 0){
    // ok
  } else if((r_scause() == 15 || r_scause() == 13) &&
            vmfault(p->pagetable, r_stval(), (r_scause() == 13)? 1 : 0) != 0) {
    // page fault on lazily-allocated page
  } else {
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if(killed(p))
    kexit(-1);

  // give up the CPU if this is a timer interrupt.
  extern volatile int need_resched;

  if (which_dev == 2) { // Timer interrupt
    struct proc *p2 = myproc();
    if (p2 && p2->state == RUNNING) {
      acquire(&p2->lock);
      extern volatile int scheduler_paused;
      if (!scheduler_paused) { // GUI Pause flag blocks preemption

        if (p2->time_slice_left > 0)
          p2->time_slice_left--;

        if (p2->time_slice_left == 0 || need_resched) {
          //int old_q = p2->qlev;
          // ================================
                    // [MLFQ CHANGE] One-level demotion
                    // Only demote if expiration caused it AND process is a worker
                    // ================================
          if (p2->time_slice_left == 0 && p2->pid > 2 && p2->qlev < QLEVELS - 1) {
            p2->qlev++;
            LOG("[EXPIRE] pid=%d demoted to Q%d at tick=%d\n", p2->pid, p2->qlev, ticks);
          }

          p2->time_slice_left = qslice[p2->qlev];

          need_resched = 0;   
          release(&p2->lock);
           // ================================
                    // [MLFQ CHANGE] Yield CPU to scheduler
                    // ================================
          yield();
        } else {
          release(&p2->lock);
        }
      } else {
        release(&p2->lock);
      }
    }
  }
  // ================================
    // [MLFQ CHANGE] Handle forced rescheduling requests
    // (e.g., wakeup of higher-priority process)
    // ================================
  if (need_resched) {
    struct proc *cur = myproc();
    if (cur && cur->state == RUNNING) {
      acquire(&cur->lock);
      need_resched = 0;     
      release(&cur->lock);
      yield();
    }
  }

  prepare_return();

  // the user page table to switch to, for trampoline.S
  uint64 satp = MAKE_SATP(p->pagetable);

  // return to trampoline.S; satp value in a0.
  return satp;
}

//
// set up trapframe and control registers for a return to user space
//
void
prepare_return(void)
{
  struct proc *p = myproc();

  // we're about to switch the destination of traps from
  // kerneltrap() to usertrap(). because a trap from kernel
  // code to usertrap would be a disaster, turn off interrupts.
  intr_off();

  // send syscalls, interrupts, and exceptions to uservec in trampoline.S
  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  // set up trapframe values that uservec will need when
  // the process next traps into the kernel.
  p->trapframe->kernel_satp = r_satp();         // kernel page table
  p->trapframe->kernel_sp = p->kstack + PGSIZE; // process's kernel stack
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp();         // hartid for cpuid()

  // set up the registers that trampoline.S's sret will use
  // to get to user space.
  
  // set S Previous Privilege mode to User.
  unsigned long x = r_sstatus();
  x &= ~SSTATUS_SPP; // clear SPP to 0 for user mode
  x |= SSTATUS_SPIE; // enable interrupts in user mode
  w_sstatus(x);

  // set S Exception Program Counter to the saved user pc.
  w_sepc(p->trapframe->epc);
}

// interrupts and exceptions from kernel code go here via kernelvec,
// on whatever the current kernel stack is.
void 
kerneltrap()
{
  int which_dev = 0;
  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();
  
  if((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");
  if(intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if((which_dev = devintr()) == 0){
    // interrupt or trap from an unknown source
    printf("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(), r_stval());
    panic("kerneltrap");
  }

  // give up the CPU if this is a timer interrupt.
  if (which_dev == 2) {
    struct proc *kp = myproc();
    if (kp && kp->state == RUNNING) {
      extern volatile int scheduler_paused;
      if (!scheduler_paused) {
        yield();
      }
    }
  }



  // the yield() may have caused some traps to occur,
  // so restore trap registers for use by kernelvec.S's sepc instruction.
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr()
{
  if(cpuid() == 0){      //Run boost only on CPU 0
    acquire(&tickslock);
    ticks++;
    uint now = ticks;
    wakeup(&ticks);
    release(&tickslock);

    if (now % BOOST_INTERVAL == 0) {
      int has_user_proc = 0;
      for (struct proc *p = proc; p < &proc[NPROC]; p++) {
        acquire(&p->lock);
        if (p->pid > 2 && (p->state == RUNNABLE || p->state == RUNNING)) {
          has_user_proc = 1;
          if (p->qlev > 0) {
            p->qlev = 0;
            p->time_slice_left = qslice[0];
          } else if (p->qlev == 0 && p->time_slice_left > qslice[0]) {
            p->time_slice_left = qslice[0];
          }
          p->last_boost_tick = now;
        }
        release(&p->lock);
      }

      if (has_user_proc)
        LOG("[BOOST] tick=%d all Q1/Q2→Q0\n", now);

      rr_cursor[0] = rr_cursor[1] = rr_cursor[2] = 0;
    }
  }

  // ask for the next timer interrupt. this also clears
  // the interrupt request. 1000000 is about a tenth
  // of a second.
  w_stimecmp(r_time() + 1000000);
}


// check if it's an external interrupt or software interrupt,
// and handle it.
// returns 2 if timer interrupt,
// 1 if other device,
// 0 if not recognized.
int
devintr()
{
  uint64 scause = r_scause();

  if(scause == 0x8000000000000009L){
    // this is a supervisor external interrupt, via PLIC.

    // irq indicates which device interrupted.
    int irq = plic_claim();

    if(irq == UART0_IRQ){
      uartintr();
    } else if(irq == VIRTIO0_IRQ){
      virtio_disk_intr();
    } else if(irq){
      printf("unexpected interrupt irq=%d\n", irq);
    }

    // the PLIC allows each device to raise at most one
    // interrupt at a time; tell the PLIC the device is
    // now allowed to interrupt again.
    if(irq)
      plic_complete(irq);

    return 1;
  } else if(scause == 0x8000000000000005L){
    // timer interrupt.
    clockintr();
    return 2;
  } else {
    return 0;
  }
}

