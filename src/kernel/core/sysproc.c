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
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  if(t != SBRK_EAGER && t != SBRK_LAZY)
    return -1;
  struct proc *p = myproc();
  if(t == SBRK_EAGER || n < 0) {
    addr = p->sz;
    if(growproc(n) < 0) {
      return -1;
    }
  } else {
    acquire(&p->mm_lock);
    addr = p->sz;
    if(addr + n < addr || addr + n > DEV_DMA_BASE){
      release(&p->mm_lock);
      return -1;
    }
    p->sz = addr + n;
    release(&p->mm_lock);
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
  if((p->flags & PFLAG_SERVICE) == 0 && p != initproc)
    return (uint64)-1;
  procdump();
  return 0;
}

uint64
sys_fork_frozen(void)
{
  uint64 rcvid;
  int flags;
  argaddr(0, &rcvid);
  argint(1, &flags);
  return (uint64)kfork_frozen(rcvid, flags);
}

uint64
sys_proc_resume(void)
{
  int pid;
  argint(0, &pid);
  return (uint64)kproc_resume(pid);
}

uint64
sys_irq_grant(void)
{
  int pid, irq;
  argint(0, &pid);
  argint(1, &irq);
  if(myproc() != initproc)
    return (uint64)-1;
  return (uint64)irq_grant_pid(pid, irq);
}

uint64
sys_pm_grant(void)
{
  int pid;
  argint(0, &pid);
  return (uint64)pm_grant_pid(pid);
}

uint64
sys_pm_bind(void)
{
  int cap;
  uint64 bit;
  argint(0, &cap);
  argaddr(1, &bit);
  return (uint64)pm_bind_ep(cap, bit);
}

uint64
sys_proc_reap(void)
{
  uint64 uout;
  int max_n;
  argaddr(0, &uout);
  argint(1, &max_n);
  return (uint64)kproc_reap(uout, max_n);
}

uint64
sys_proc_ctl(void)
{
  int pid, op;
  argint(0, &pid);
  argint(1, &op);
  return (uint64)kproc_ctl(pid, op);
}

uint64
sys_proc_set_tier(void)
{
  int pid, tier;
  argint(0, &pid);
  argint(1, &tier);
  return (uint64)kproc_set_tier(pid, tier);
}

uint64
sys_proc_get_tier(void)
{
  return (uint64)kproc_get_tier();
}

uint64
sys_proc_vm_reset(void)
{
  uint64 rcvid;
  argaddr(0, &rcvid);
  return (uint64)kproc_vm_reset(rcvid);
}

uint64
sys_proc_vm_alloc(void)
{
  uint64 rcvid, va, memsz;
  int flags;
  argaddr(0, &rcvid);
  argaddr(1, &va);
  argaddr(2, &memsz);
  argint(3, &flags);
  return (uint64)kproc_vm_alloc(rcvid, va, memsz, (uint32)flags);
}

uint64
sys_proc_vm_write(void)
{
  uint64 rcvid, dst_va, src_va, len;
  argaddr(0, &rcvid);
  argaddr(1, &dst_va);
  argaddr(2, &src_va);
  argaddr(3, &len);
  return (uint64)kproc_vm_write(rcvid, dst_va, src_va, len);
}

uint64
sys_proc_exec_finish(void)
{
  uint64 rcvid, ucommit;
  argaddr(0, &rcvid);
  argaddr(1, &ucommit);
  return (uint64)kproc_exec_finish(rcvid, ucommit);
}

uint64
sys_proc_exec_abort(void)
{
  uint64 rcvid;
  argaddr(0, &rcvid);
  return (uint64)kproc_exec_abort(rcvid);
}

#define BOOT_ARGBUF_SZ 256

uint64
sys_exec_boot(void)
{
  struct proc *p = myproc();
  if(p != initproc && (p->flags & PFLAG_SERVICE) == 0)
    return (uint64)-1;

  char path[MAXPATH], *argv[MAXARG + 1], argbuf[BOOT_ARGBUF_SZ];
  uint64 uargv, ustr;
  int off = 0;

  argaddr(1, &uargv);
  if(uargv == 0 || argstr(0, path, MAXPATH) < 0)
    return (uint64)-1;

  for(int i = 0; ; i++){
    if(i > MAXARG)
      return (uint64)-1;
    uint64 addr = uargv + sizeof(uint64) * (uint64)i;
    if(addr < uargv || fetchaddr(addr, &ustr) < 0)
      return (uint64)-1;
    if(ustr == 0){
      argv[i] = 0;
      break;
    }
    if(i == MAXARG)
      return (uint64)-1;
    int rem = BOOT_ARGBUF_SZ - off;
    if(rem <= 0)
      return (uint64)-1;
    int slen = fetchstr(ustr, argbuf + off, rem);
    if(slen < 0)
      return (uint64)-1;
    argv[i] = argbuf + off;
    off += slen + 1;
  }

  return (uint64)kexec_boot(path, argv);
}
