#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"

extern struct proc *initproc;

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  kexit(n);
  return 0;  // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_fork(void)
{
  return kfork();
}

// Patch 1A Stage 1: create a service process with explicit capability
// assembly and exclusive IRQ authority. Only initproc may call it; the
// child inherits exactly one receive-only server capability.
uint64
sys_service_fork(void)
{
  int cap, irq;

  argint(0, &cap);
  argint(1, &irq);

  struct proc *p = myproc();
  if(p != initproc)
    return -1;

  // This stage delegates only the UART0 line; kernel-reserved IRQs and
  // every other IRQ number are rejected.
  if(irq != UART0_IRQ)
    return -1;

  // Require exactly CAP_R: no send or capability-mint rights for a service.
  if(ipc_cap_check(p, cap, CAP_R) < 0)
    return -1;

  // Refuse to spawn over a leftover active route. sys_irq_bind() remains
  // the authoritative routing conflict check (EIPC_BUSY); this early check
  // keeps the spawn path from silently proceeding over stale state.
  if(irq_route_bound(irq))
    return -1;

  return kfork_service(cap, irq);
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return kwait(p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  addr = myproc()->sz;

  if(t == SBRK_EAGER || n < 0) {
    if(growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if(addr + n < addr || addr + n >= DEV_MMIO_BASE)
      return -1;
    myproc()->sz += n;
  }
  return addr;
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  if(n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while(ticks - ticks0 < n){
    if(killed(myproc())){
      release(&tickslock);
      return -1;
    }
    sleep(&ticks, &tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}

uint64
sys_procdump(void)
{
  struct proc *p = myproc();
  if(p != initproc && !irq_is_owner(UART0_IRQ, p))
    return (uint64)-1;
  procdump();
  return 0;
}
