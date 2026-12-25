#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "syscall.h"
#include "defs.h"

// Fetch the uint64 at addr from the current process.
int
fetchaddr(uint64 addr, uint64 *ip)
{
  struct proc *p = myproc();
  if(addr >= p->sz || addr+sizeof(uint64) > p->sz) // both tests needed, in case of overflow
    return -1;
  if(copyin(p->pagetable, (char *)ip, addr, sizeof(*ip)) != 0)
    return -1;
  return 0;
}

// Fetch the nul-terminated string at addr from the current process.
// Returns length of string, not including nul, or -1 for error.
int
fetchstr(uint64 addr, char *buf, int max)
{
  struct proc *p = myproc();
  if(copyinstr(p->pagetable, buf, addr, max) < 0)
    return -1;
  return strlen(buf);
}

static uint64
argraw(int n)
{
  struct proc *p = myproc();
  switch (n) {
  case 0:
    return p->trapframe->a0;
  case 1:
    return p->trapframe->a1;
  case 2:
    return p->trapframe->a2;
  case 3:
    return p->trapframe->a3;
  case 4:
    return p->trapframe->a4;
  case 5:
    return p->trapframe->a5;
  }
  panic("argraw");
  return -1;
}

// Fetch the nth 32-bit system call argument.
void
argint(int n, int *ip)
{
  *ip = argraw(n);
}

// Retrieve an argument as a pointer.
// Doesn't check for legality, since
// copyin/copyout will do that.
void
argaddr(int n, uint64 *ip)
{
  *ip = argraw(n);
}

// Fetch the nth word-sized system call argument as a null-terminated string.
// Copies into buf, at most max.
// Returns string length if OK (including nul), -1 if error.
int
argstr(int n, char *buf, int max)
{
  uint64 addr;
  argaddr(n, &addr);
  return fetchstr(addr, buf, max);
}

// Prototypes for the functions that handle system calls.
extern uint64 sys_exit(void);
extern uint64 sys_getpid(void);
extern uint64 sys_sbrk(void);
extern uint64 sys_pause(void);
extern uint64 sys_uptime(void);
extern uint64 sys_ipc_ep_create(void);
extern uint64 sys_ipc_cap_mint(void);
extern uint64 sys_ipc_close(void);
extern uint64 sys_ipc_send(void);
extern uint64 sys_ipc_recv(void);
extern uint64 sys_ipc_call(void);
extern uint64 sys_ipc_reply(void);
extern uint64 sys_ipc_reply_recv(void);
extern uint64 sys_ipc_notify(void);
extern uint64 sys_ipc_call_grant(void);
extern uint64 sys_ipc_grant_copy(void);
extern uint64 sys_irq_bind(void);
extern uint64 sys_irq_unbind(void);
extern uint64 sys_irq_enable(void);
extern uint64 sys_irq_disable(void);
extern uint64 sys_irq_ack(void);
extern uint64 sys_dvmmap(void);
extern uint64 sys_dvmunmap(void);
extern uint64 sys_devinfo(void);
extern uint64 sys_procdump(void);
extern uint64 sys_fork_frozen(void);
extern uint64 sys_irq_grant(void);
extern uint64 sys_pm_grant(void);
extern uint64 sys_pm_bind(void);
extern uint64 sys_dev_grant(void);
extern uint64 sys_pmem_alloc(void);
extern uint64 sys_pmem_free(void);
extern uint64 sys_proc_reap(void);
extern uint64 sys_proc_kill(void);
extern uint64 sys_proc_free(void);
extern uint64 sys_proc_resume(void);
extern uint64 sys_proc_abort(void);
extern uint64 sys_ipc_cap_grant(void);
extern uint64 sys_proc_set_tier(void);
extern uint64 sys_proc_get_tier(void);
extern uint64 sys_proc_create(void);
extern uint64 sys_ipc_cap_set_name(void);
extern uint64 sys_ipc_cap_get_name(void);
extern uint64 sys_ipc_cap_find(void);
extern uint64 sys_ipc_acall(void);
extern uint64 sys_ipc_areap(void);
extern uint64 sys_proc_vm_reset(void);
extern uint64 sys_proc_vm_alloc(void);
extern uint64 sys_proc_vm_write(void);

// An array mapping syscall numbers from syscall.h
// to the function that handles the system call.
static uint64 (*syscalls[])(void) = {
[SYS_exit]               sys_exit,
[SYS_getpid]             sys_getpid,
[SYS_sbrk]               sys_sbrk,
[SYS_pause]              sys_pause,
[SYS_uptime]             sys_uptime,
[SYS_ipc_ep_create]      sys_ipc_ep_create,
[SYS_ipc_cap_mint]       sys_ipc_cap_mint,
[SYS_ipc_close]          sys_ipc_close,
[SYS_ipc_send]           sys_ipc_send,
[SYS_ipc_recv]           sys_ipc_recv,
[SYS_ipc_call]           sys_ipc_call,
[SYS_ipc_reply]          sys_ipc_reply,
[SYS_ipc_reply_recv]     sys_ipc_reply_recv,
[SYS_ipc_notify]         sys_ipc_notify,
[SYS_irq_bind]           sys_irq_bind,
[SYS_irq_unbind]         sys_irq_unbind,
[SYS_irq_enable]         sys_irq_enable,
[SYS_irq_disable]        sys_irq_disable,
[SYS_irq_ack]            sys_irq_ack,
[SYS_ipc_call_grant]     sys_ipc_call_grant,
[SYS_ipc_grant_copy]     sys_ipc_grant_copy,
[SYS_dvmmap]             sys_dvmmap,
[SYS_dvmunmap]           sys_dvmunmap,
[SYS_devinfo]            sys_devinfo,
[SYS_procdump]           sys_procdump,
[SYS_fork_frozen]        sys_fork_frozen,
[SYS_irq_grant]          sys_irq_grant,
[SYS_pm_grant]           sys_pm_grant,
[SYS_pm_bind]            sys_pm_bind,
[SYS_dev_grant]          sys_dev_grant,
[SYS_pmem_alloc]         sys_pmem_alloc,
[SYS_pmem_free]          sys_pmem_free,
[SYS_proc_reap]          sys_proc_reap,
[SYS_proc_kill]          sys_proc_kill,
[SYS_proc_free]          sys_proc_free,
[SYS_proc_resume]        sys_proc_resume,
[SYS_proc_abort]         sys_proc_abort,
[SYS_ipc_cap_grant]      sys_ipc_cap_grant,
[SYS_proc_set_tier]      sys_proc_set_tier,
[SYS_proc_get_tier]      sys_proc_get_tier,
[SYS_proc_create]        sys_proc_create,
[SYS_ipc_cap_set_name]   sys_ipc_cap_set_name,
[SYS_ipc_cap_get_name]   sys_ipc_cap_get_name,
[SYS_ipc_cap_find]       sys_ipc_cap_find,
[SYS_ipc_acall]          sys_ipc_acall,
[SYS_ipc_areap]          sys_ipc_areap,
[SYS_proc_vm_reset]      sys_proc_vm_reset,
[SYS_proc_vm_alloc]      sys_proc_vm_alloc,
[SYS_proc_vm_write]      sys_proc_vm_write,
};

void
syscall(struct proc *p)
{
  uint64 num;

  num = p->trapframe->a7;
  if(num > 0 && num < NELEM(syscalls) && syscalls[num]) {
    // Use num to lookup the system call function for num, call it,
    // and store its return value in p->trapframe->a0
    p->trapframe->a0 = syscalls[num]();
  } else {
    printf("%d %s: unknown sys call %ld\n",
            p->pid, p->name, num);
    p->trapframe->a0 = -1;
  }
}
