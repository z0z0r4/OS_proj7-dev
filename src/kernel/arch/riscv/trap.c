#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "irq.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern pagetable_t kernel_pagetable;
extern char trampoline[], uservec[];

// in kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

static int
rv_refresh_stale_tlb(struct proc *p, uint64 scause, uint64 stval)
{
  if(p == 0 || stval >= DEV_MMIO_TOP)
    return 0;
  if(scause != 12 && scause != 13 && scause != 15)
    return 0;
  uint64 va0 = PGROUNDDOWN(stval);
  int ok = 0;
  acquire(&p->mm_lock);
  if(p->pagetable != 0){
    pte_t *pte = walk(p->pagetable, va0, 0);
    if(pte != 0 && (*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U)){
      if(scause == 12)
        ok = VM_PTE_IS_EXEC(*pte) != 0;
      else if(scause == 13)
        ok = VM_PTE_IS_READABLE(*pte) != 0;
      else
        ok = VM_PTE_IS_WRITABLE(*pte) != 0;
    }
  }
  release(&p->mm_lock);
  if(!ok)
    return 0;
  uvm_tlb_flush_local_proc(p, va0);
  return 1;
}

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

  // Hardware cleared sstatus.SIE on trap entry, so mycpu() is safe here.
  // cache p to save ecall overhead from myproc
  struct proc *p = mycpu()->proc;
  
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

    syscall(p);
  } else if((which_dev = devintr()) != 0){
    // ok
  } else if(r_scause() == 12 &&
            rv_refresh_stale_tlb(p, 12, r_stval())) {
    // stale TLB miss on newly mapped executable page
  } else if(r_scause() == 13 &&
            (vmfault_proc(p, r_stval(), 1) != 0 ||
             rv_refresh_stale_tlb(p, 13, r_stval()))) {
    // load page fault on lazily-allocated page or stale TLB entry
  } else if(r_scause() == 15 &&
            (cow_alloc_proc(p, r_stval()) != 0 ||
             vmfault_proc(p, r_stval(), 0) != 0 ||
             rv_refresh_stale_tlb(p, 15, r_stval()))) {
    // store page fault on COW, lazily-allocated page, or stale TLB entry
  } else {
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if(killed(p))
    kexit(-1);

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2)
    yield();

  uint32 asid = prepare_return(p);

  // the user page table to switch to, for trampoline.S
  uint64 satp = asid ? MAKE_SATP_ASID(p->pagetable, asid)
                     : MAKE_SATP_K(p->pagetable);

  // return to trampoline.S; satp value in a0.
  return satp;
}

//
// initialize invariant kernel fields in p->trapframe for uservec.
//
void
trapframe_init_kernel(struct proc *p)
{
  p->trapframe->kernel_satp = MAKE_SATP_K(kernel_pagetable);
  p->trapframe->kernel_sp = p->kstack + PGSIZE;
  p->trapframe->kernel_trap = (uint64)usertrap;
}

//
// set up trapframe and control registers for a return to user space
//
uint32
prepare_return(struct proc *p)
{
  // we're about to switch the destination of traps from
  // kerneltrap() to usertrap(). Disable interrupts in S-mode
  // and configure SPP=User, SPIE=1 in one sstatus RMW.
  unsigned long x = r_sstatus();
  x &= ~(SSTATUS_SIE | SSTATUS_SPP);
  x |= SSTATUS_SPIE;
  w_sstatus(x);

  // send syscalls, interrupts, and exceptions to uservec in trampoline.S
  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  // kernel_satp/kernel_sp/kernel_trap are set in trapframe_init_kernel().
  p->trapframe->kernel_hartid = r_tp();         // hartid for cpuid()

  // set S Exception Program Counter to the saved user pc.
  w_sepc(p->trapframe->epc);

  return uvm_prepare_user_asid(p);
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
  if(which_dev == 2 && myproc() != 0)
    yield();

  // the yield() may have caused some traps to occur,
  // so restore trap registers for use by kernelvec.S's sepc instruction.
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr()
{
  if(cpuid() == 0){
    acquire(&tickslock);
    ticks++;
    wakeup(&ticks);
    release(&tickslock);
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
    uint64 irq = hal_irq_claim();

    if(irq && irq_dispatch(irq)){
      // Routed to user-space driver via IRQ subsystem.
      // User-space driver will complete the IRQ via irq_ack(irq, cap).
      return 1;
    }

    if(irq && irq != UART0_IRQ && irq != VIRTIO0_IRQ){
      printf("unexpected interrupt irq=%ld\n", irq);
    }

    // the PLIC allows each device to raise at most one
    // interrupt at a time; tell the PLIC the device is
    // now allowed to interrupt again.
    if(irq)
      hal_irq_complete(irq);

    return 1;
  } else if(scause == 0x8000000000000001L){
    // supervisor software interrupt (inter-hart wakeup IPI).
    w_sip(r_sip() & ~2);
    return 1;
  } else if(scause == 0x8000000000000005L){
    // timer interrupt.
    clockintr();
    return 2;
  } else {
    return 0;
  }
}

