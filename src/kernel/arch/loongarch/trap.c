#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "loongarch.h"
#include "spinlock.h"
#include "proc.h"
#include "irq.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern pagetable_t kernel_pagetable;

void kernelvec();
void uservec();
void handle_tlbr();
void handle_merr();
void usertrapret(struct proc *);
void userret(uint64, uint64, uint64);

extern int devintr();

#define LA_ECODE_PIL 0x1
#define LA_ECODE_PIS 0x2
#define LA_ECODE_PIF 0x3
#define LA_ECODE_PME 0x4
#define LA_ECODE_PPI 0x7
#define LA_ECODE_ADE 0x8
#define LA_ECODE_SYS 0xb

#define LA_TIMER_PERIOD_10MS 1000000UL
#define LA_TIMER_SUBTICKS    10

static uint timer_subticks[NCPU];

static int
la_page_fault(uint32 ecode, int *read)
{
  if(ecode == LA_ECODE_PIL){
    *read = 1;
    return 1;
  }
  if(ecode == LA_ECODE_PIS){
    *read = 0;
    return 1;
  }
  return 0;
}

static int
la_refresh_stale_tlb(struct proc *p, uint32 ecode, uint64 badv)
{
  if(p == 0 || badv >= DEV_MMIO_TOP)
    return 0;
  if(ecode != LA_ECODE_PIL && ecode != LA_ECODE_PIS &&
     ecode != LA_ECODE_PME && ecode != LA_ECODE_PIF)
    return 0;
  uint64 va0 = PGROUNDDOWN(badv);
  int ok = 0;
  acquire(&p->mm_lock);
  if(p->pagetable != 0){
    pte_t *pte = walk(p->pagetable, va0, 0);
    if(pte != 0 && (*pte & (PTE_V | PTE_P | PTE_U)) == (PTE_V | PTE_P | PTE_U)){
      if(ecode == LA_ECODE_PIL)
        ok = VM_PTE_IS_READABLE(*pte) != 0;
      else if(ecode == LA_ECODE_PIS || ecode == LA_ECODE_PME)
        ok = VM_PTE_IS_WRITABLE(*pte) != 0;
      else
        ok = VM_PTE_IS_EXEC(*pte) != 0;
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

void
trapinithart(void)
{
  uint32 ecfg = (0U << CSR_ECFG_VS_SHIFT) | HWI_VEC | TI_VEC | IPI_VEC;
  uint64 tcfg = LA_TIMER_PERIOD_10MS | CSR_TCFG_EN | CSR_TCFG_PER;
  uint32 stale_ipi = iocsr_readl(LOONGARCH_IOCSR_IPI_STATUS);
  if(stale_ipi)
    iocsr_writel(stale_ipi, LOONGARCH_IOCSR_IPI_CLEAR);
  iocsr_writel(0xffffffffU, LOONGARCH_IOCSR_IPI_EN);
  w_csr_ecfg(ecfg);
  w_csr_tcfg(tcfg);
  w_csr_eentry((uint64)kernelvec);
  w_csr_tlbrentry((uint64)handle_tlbr);
  w_csr_merrentry((uint64)handle_merr);
}

void
usertrap(void)
{
  int which_dev = 0;
  uint32 ecode;
  int read = 0;

  if((r_csr_prmd() & PRMD_PPLV) == 0)
    panic("usertrap: not from user mode");

  w_csr_eentry((uint64)kernelvec);

  // Hardware cleared CRMD.IE on trap entry, so mycpu() is safe here.
  // cache p to save ecall overhead from myproc
  struct proc *p = mycpu()->proc;
  
  p->trapframe->era = r_csr_era();
  ecode = (r_csr_estat() & CSR_ESTAT_ECODE) >> 16;
  
  if(ecode == LA_ECODE_SYS){
    if(killed(p))
      kexit(-1);

    p->trapframe->era += 4;

    intr_on();

    syscall(p);
  } else if((which_dev = devintr()) != 0){
  } else if(ecode == LA_ECODE_PME &&
            (cow_alloc_proc(p, r_csr_badv()) != 0 ||
             la_refresh_stale_tlb(p, ecode, r_csr_badv()))){
  } else if(la_page_fault(ecode, &read) &&
            ((read == 0 && cow_alloc_proc(p, r_csr_badv()) != 0) ||
             vmfault_proc(p, r_csr_badv(), read) != 0 ||
             la_refresh_stale_tlb(p, ecode, r_csr_badv()))){
  } else if(ecode == LA_ECODE_PIF &&
            la_refresh_stale_tlb(p, ecode, r_csr_badv())){
  } else {
    printf("usertrap(): unexpected trapcause %x pid=%d\n", r_csr_estat(), p->pid);
    printf("            era=0x%lx badv=0x%lx badi=0x%x sp=0x%lx crmd=0x%x prmd=0x%x\n",
           r_csr_era(), r_csr_badv(), r_csr_badi(), p->trapframe->sp,
           r_csr_crmd(), r_csr_prmd());
    setkilled(p);
  }

  if(killed(p))
    kexit(-1);

  if(which_dev == 2)
    yield();

  usertrapret(p);
}

void
trapframe_init_kernel(struct proc *p)
{
  p->trapframe->kernel_pgdl = (uint64)kernel_pagetable;
  p->trapframe->kernel_sp = p->kstack + PGSIZE;
  p->trapframe->kernel_trap = (uint64)usertrap;
}

void
usertrapret(struct proc *p)
{
  intr_off();

  w_csr_eentry((uint64)uservec);

  // kernel_pgdl/kernel_sp/kernel_trap are set in trapframe_init_kernel().
  p->trapframe->kernel_hartid = r_tp();         // hartid for cpuid()

  uint32 x = r_csr_prmd();
  x |= PRMD_PPLV; // set PPLV to 3 for user mode
  x |= PRMD_PIE; // enable interrupts in user mode
  w_csr_prmd(x);

  w_csr_era(p->trapframe->era);

  uint32 asid = uvm_prepare_user_asid(p);
  uint64 csr_asid = asid ? (uint64)CSR_ASID_MAKE(asid) : (uint64)CSR_ASID_KERNEL;
  volatile uint64 pgdl = (uint64)(p->pagetable);

  userret(TRAPFRAME, pgdl, csr_asid);
}

void 
kerneltrap()
{
  int which_dev = 0;
  uint64 era = r_csr_era();
  uint64 prmd = r_csr_prmd();
  
  if((prmd & PRMD_PPLV) != 0)
    panic("kerneltrap: not from privilege0");
  if(intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if((which_dev = devintr()) == 0){
    printf("estat %x\n", r_csr_estat());
    printf("era=0x%lx eentry=0x%lx badv=0x%lx crmd=0x%x prmd=0x%x\n",
           r_csr_era(), r_csr_eentry(), r_csr_badv(), r_csr_crmd(), r_csr_prmd());
    panic("kerneltrap");
  }

  if(which_dev == 2 && myproc() != 0)
    yield();

  w_csr_era(era);
  w_csr_prmd(prmd);
}

void 
machine_trap()
{
  panic("machine error");
}

void
clockintr()
{
  acquire(&tickslock);
  ticks++;
  wakeup(&ticks);
  release(&tickslock);
}

int
devintr()
{
  uint32 estat = r_csr_estat();
  uint32 ecfg = r_csr_ecfg();
  uint32 pending = estat & ecfg;
  int ret = 0;

  if(pending & HWI_VEC) {
    uint64 irq = hal_irq_claim();
    uint64 handled = 0;

    // Route any external IRQs bound to user-space drivers first.
    uint64 rem = irq;
    while(rem){
      int i = __builtin_ctzll(rem);
      rem &= rem - 1;
      if(i > 0 && irq_dispatch(i))
        handled |= (1UL << i);
    }

    if((irq & ~handled) & ((1UL << UART0_IRQ) | (1UL << VIRTIO0_IRQ))){
      uint64 drop = (irq & ~handled) & ((1UL << UART0_IRQ) | (1UL << VIRTIO0_IRQ));
      handled |= drop;
      hal_irq_complete(drop);
    }
    if(irq & ~handled){
      uint64 unknown = irq & ~handled;
      printf("unexpected interrupt irq=0x%lx\n", unknown);
      hal_irq_complete(unknown);
    }

    ret = 1;
  }

  if(pending & IPI_VEC){
    uint32 status = iocsr_readl(LOONGARCH_IOCSR_IPI_STATUS);
    if(status)
      iocsr_writel(status, LOONGARCH_IOCSR_IPI_CLEAR);
    if(ret == 0)
      ret = 1;
  }

  if(pending & TI_VEC){
    int cpu = cpuid();
    int tick = 0;

    if(++timer_subticks[cpu] >= LA_TIMER_SUBTICKS){
      timer_subticks[cpu] = 0;
      tick = 1;
      if(cpu == 0)
        clockintr();
    }

    w_csr_ticlr(CSR_TICLR_CLR);
    if(tick)
      ret = 2;
    else if(ret == 0)
      ret = 1;
  }

  // On LoongArch64 SMP, CSR.ESTAT.ECODE == 0 identifies an asynchronous
  // interrupt trap (synchronous exceptions always carry ECODE != 0), while
  // CSR.ESTAT.IS[9:2] (HWI_VEC) is live-wired to EXTIOI and can deassert if
  // another hart claims/masks the shared IRQ between trap entry and devintr().
  if(ret == 0 && ((estat & CSR_ESTAT_ECODE) >> 16) == 0)
    ret = 1;

  return ret;
}
