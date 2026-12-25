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
  if(t != SBRK_EAGER && t != SBRK_LAZY)
    return -1;
  struct proc *p = myproc();
  if(t == SBRK_EAGER || n < 0) {
    addr = p->sz;
    if(growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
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
  if((p->flags & PFLAG_SERVICE) == 0 && p != initproc)
    return (uint64)-1;
  procdump();
  return 0;
}

uint64
sys_fork_frozen(void)
{
  int flags;
  argint(0, &flags);
  return (uint64)kfork_frozen(flags);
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
sys_proc_hook_register(void)
{
  int cap;
  argint(0, &cap);
  return (uint64)proc_hook_register(cap);
}

uint64
sys_proc_hook_unregister(void)
{
  return (uint64)proc_hook_unregister();
}

uint64
sys_exec_bind(void)
{
  int cap;
  argint(0, &cap);
  return (uint64)exec_bind(cap);
}

uint64
sys_findpid(void)
{
  char name[16];
  if(argstr(0, name, sizeof(name)) < 0)
    return (uint64)-1;
  return (uint64)kfindpid(name);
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

#define STRVEC_MAX_PAGES (2 * USERSTACK)

struct strvec_arena {
  char *pages[STRVEC_MAX_PAGES];
  int   npages;
  int   off;
};

static void
arena_free(struct strvec_arena *ar)
{
  for(int i = 0; i < ar->npages; i++)
    kfree(ar->pages[i]);
  ar->npages = 0;
  ar->off = 0;
}

static int
fetch_strvec(uint64 uvec, char **vec, int cap, struct strvec_arena *ar)
{
  uint64 ustr;

  memset(vec, 0, sizeof(char *) * cap);
  for(int i = 0; ; i++){
    if(i >= cap)
      return -1;
    uint64 addr = uvec + sizeof(uint64) * i;
    if(addr < uvec)
      return -1;
    if(fetchaddr(addr, &ustr) < 0)
      return -1;
    if(ustr == 0){
      vec[i] = 0;
      return 0;
    }

    if(ar->npages > 0 && ar->off < PGSIZE){
      char *cur = ar->pages[ar->npages - 1];
      int rem = PGSIZE - ar->off;
      int slen = fetchstr(ustr, cur + ar->off, rem);
      if(slen >= 0){
        vec[i] = cur + ar->off;
        ar->off += slen + 1;
        continue;
      }
      if(rem == PGSIZE)
        return -1;
    }

    if(ar->npages >= STRVEC_MAX_PAGES)
      return -1;
    char *np = (char *)kalloc();
    if(np == 0)
      return -1;
    ar->pages[ar->npages++] = np;
    ar->off = 0;

    int slen = fetchstr(ustr, np, PGSIZE);
    if(slen < 0)
      return -1;
    vec[i] = np;
    ar->off = slen + 1;
  }
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG + 1];
  struct strvec_arena ar = { {0}, 0, 0 };
  uint64 uargv;

  argaddr(1, &uargv);
  if(uargv == 0 || argstr(0, path, MAXPATH) < 0)
    return -1;
  if(fetch_strvec(uargv, argv, NELEM(argv), &ar) < 0){
    arena_free(&ar);
    return -1;
  }

  int ret = kexec(path, argv, 0);
  arena_free(&ar);
  return ret;
}

uint64
sys_execve(void)
{
  char path[MAXPATH], *argv[MAXARG + 1], *envp[MAXENV + 1];
  struct strvec_arena ar = { {0}, 0, 0 };
  uint64 uargv, uenvp;

  argaddr(1, &uargv);
  argaddr(2, &uenvp);
  if(uargv == 0 || argstr(0, path, MAXPATH) < 0)
    return -1;
  memset(envp, 0, sizeof(envp));
  if(fetch_strvec(uargv, argv, NELEM(argv), &ar) < 0){
    arena_free(&ar);
    return -1;
  }
  if(uenvp != 0 && fetch_strvec(uenvp, envp, NELEM(envp), &ar) < 0){
    arena_free(&ar);
    return -1;
  }

  int ret = kexec(path, argv, uenvp != 0 ? envp : 0);
  arena_free(&ar);
  return ret;
}
