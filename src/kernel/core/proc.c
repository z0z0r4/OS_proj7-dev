#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "vm.h"
#include "elf.h"
#include "spinlock.h"
#include "proc.h"
#include "irq.h"
#include "abi/pm_abi.h"
#include "defs.h"

#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))

_Static_assert(PM_CAP_NAME_MAX == NCAPNAME, "PM_CAP_NAME_MAX must match NCAPNAME");
_Static_assert(PM_PROC_NAME_MAX == NPROCNAME, "PM_PROC_NAME_MAX must match NPROCNAME");

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

#ifndef ARCH_LOONGARCH
extern char trampoline[]; // trampoline.S
#endif

// Orthogonal Process Manager (procd) authority & allocation-free dead_queue.
// Lock ordering: pm_lock -> p->lock (pm_lock is never acquired while holding p->lock).
static struct spinlock pm_lock;
static struct proc *pm_owner;
static int pm_owner_pid;
static struct ipc_endpoint *pm_ep;
static uint64 pm_ep_gen;
static uint64 pm_notify_bit;
static struct proc *dead_head;
static struct proc *dead_tail;

static void
lock_proc_pair(struct proc *a, struct proc *b)
{
  if(a == b)
    panic("lock_proc_pair: same proc");
  if(a < b){
    acquire(&a->lock);
    acquire(&b->lock);
  } else {
    acquire(&b->lock);
    acquire(&a->lock);
  }
}

static void
unlock_proc_pair(struct proc *a, struct proc *b)
{
  if(a < b){
    release(&b->lock);
    release(&a->lock);
  } else {
    release(&a->lock);
    release(&b->lock);
  }
}

int
is_pm_owner(struct proc *p)
{
  if(p == 0)
    return 0;
  return __atomic_load_n(&pm_owner, __ATOMIC_ACQUIRE) == p &&
         __atomic_load_n(&pm_owner_pid, __ATOMIC_ACQUIRE) ==
           __atomic_load_n(&p->pid, __ATOMIC_ACQUIRE);
}

int
pm_authorized(struct proc *p)
{
  return p != 0 && (p == initproc || is_pm_owner(p));
}

int
pm_grant_pid(int pid)
{
  if(myproc() != initproc || pid <= 0)
    return -1;

  acquire(&pm_lock);
  if(pm_owner != 0){
    release(&pm_lock);
    return -1;
  }
  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->state == FROZEN && p->pid == pid &&
       p->frozen_owner == initproc &&
       (p->flags & PFLAG_SERVICE) != 0 && !p->killed){
      __atomic_store_n(&pm_owner_pid, pid, __ATOMIC_RELEASE);
      __atomic_store_n(&pm_owner, p, __ATOMIC_RELEASE);
      release(&p->lock);
      release(&pm_lock);
      return 0;
    }
    release(&p->lock);
  }
  release(&pm_lock);
  return -1;
}

int
pm_bind_ep(int cap, uint64 bit)
{
  struct proc *p = myproc();
  if(!is_pm_owner(p) || cap < 0 || bit == 0)
    return EIPC_PERM;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  int rc = ipc_cap_resolve(p, cap, CAP_R, &ep, &ep_gen, 0);
  if(rc < 0)
    return rc;

  rc = ipc_ep_attach_ksource(ep, ep_gen);
  if(rc < 0)
    return rc;

  int has_dead = 0;
  acquire(&pm_lock);
  if(pm_ep != 0 && ipc_ep_epoch_alive(pm_ep, pm_ep_gen)){
    release(&pm_lock);
    ipc_ep_detach_ksource(ep, ep_gen);
    return EIPC_BUSY;
  }
  pm_ep = ep;
  pm_ep_gen = ep_gen;
  pm_notify_bit = bit;
  has_dead = (dead_head != 0);
  release(&pm_lock);

  if(has_dead)
    ipc_ep_notify(ep, ep_gen, bit);
  return EIPC_OK;
}

void
pm_unbind_ep(struct ipc_endpoint *ep, uint64 ep_gen)
{
  if(ep == 0 || ep_gen == 0)
    return;
  acquire(&pm_lock);
  if(pm_ep == ep && pm_ep_gen == ep_gen){
    pm_ep = 0;
    pm_ep_gen = 0;
    pm_notify_bit = 0;
  }
  release(&pm_lock);
}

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
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W | PTE_NX);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&pm_lock, "pm_lock");
  pm_owner = 0;
  pm_owner_pid = 0;
  pm_ep = 0;
  pm_ep_gen = 0;
  pm_notify_bit = 0;
  dead_head = 0;
  dead_tail = 0;
  for(p = proc; p < &proc[NPROC]; p++) {
      initlock(&p->lock, "proc");
      initlock(&p->mm_lock, "proc_mm");
      p->state = UNUSED;
      p->slot = (int)(p - proc);
      p->kstack = KSTACK(p->slot);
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

static int
pid_in_use(int pid)
{
  struct proc *q;

  for(q = proc; q < &proc[NPROC]; q++){
    if(__atomic_load_n(&q->pid, __ATOMIC_ACQUIRE) == pid)
      return 1;
  }
  return 0;
}

static void
allocpid(struct proc *p)
{
  int pid;

  acquire(&pid_lock);
  for(;;){
    pid = nextpid;
    nextpid = (nextpid >= 0x7fffffff) ? 1 : (nextpid + 1);
    if(!pid_in_use(pid))
      break;
  }
  __atomic_store_n(&p->pid, pid, __ATOMIC_RELEASE);
  release(&pid_lock);
}

// Look in the process table for an UNUSED proc within the pool for `flags`:
// - PFLAG_SERVICE uses reserved slots [0, NPROC_SVC) so ordinary user
//   programs can never starve microkernel service respawns.
// - Ordinary user processes use slots [NPROC_SVC, NPROC) (capped at NPROC_USER).
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc*
allocproc(int flags)
{
  struct proc *p;
  struct proc *begin = (flags & PFLAG_SERVICE) ? &proc[0] : &proc[NPROC_SVC];
  struct proc *end = (flags & PFLAG_SERVICE) ? &proc[NPROC_SVC] : &proc[NPROC];

  for(p = begin; p < end; p++) {
    if(READ_ONCE(p->state) != UNUSED)
      continue;
    acquire(&p->lock);
    if(p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  allocpid(p);
  p->state = USED;
  p->flags = flags;
  p->frozen_owner = 0;
  p->need_commit = 0;
  p->dead_next = 0;
  p->exit_queued = 0;
  p->reaped_by_pm = 0;
  p->exec_wip = 0;
  p->exec_committed = 0;
  __atomic_store_n(&p->killed, 0, __ATOMIC_RELEASE);
  p->xstate = 0;
  p->chan = 0;

  // Allocate a trapframe page.
  if((p->trapframe = (struct trapframe *)kalloc()) == 0){
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  trapframe_init_kernel(p);

  // An empty user page table with a fresh monotonic address-space generation.
  p->mm_gen = uvm_alloc_mm_gen();
  uvm_invalidate_proc_slot(p);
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
  ipc_proc_init(p);
  devmap_init(p);
  pmem_init(p);

  return p;
}

static void
releaseproc_mem(struct trapframe *tf, pagetable_t pt, uint64 sz)
{
  if(pt)
    proc_freepagetable(pt, sz);
  if(tf)
    kfree((void*)tf);
}

// free a proc structure and any remaining data hanging from it.
// For ZOMBIEs, kexit() has already released trapframe/pagetable,
// so this only resets the proc slot in O(1).
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  struct trapframe *tf = p->trapframe;
  pagetable_t pt = p->pagetable;
  uint64 sz = p->sz;

  pmem_cleanup(p, pt);
  devmap_cleanup(p, pt);
  uvm_invalidate_proc_slot(p);
  p->trapframe = 0;
  p->pagetable = 0;
  p->sz = 0;
  p->mm_gen = 0;
  __atomic_store_n(&p->pid, 0, __ATOMIC_RELEASE);
  p->flags = 0;
  p->frozen_owner = 0;
  p->need_commit = 0;
  p->dead_next = 0;
  p->exit_queued = 0;
  p->reaped_by_pm = 0;
  p->exec_wip = 0;
  p->exec_committed = 0;
  p->name[0] = 0;
  p->chan = 0;
  __atomic_store_n(&p->killed, 0, __ATOMIC_RELEASE);
  p->xstate = 0;
  irq_authority_release(p);
  devmap_exit_cleanup(p);
  ipc_proc_init(p);
  p->state = UNUSED;

  releaseproc_mem(tf, pt, sz);
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  pagetable = uvmcreate();
  if(pagetable == 0)
    return 0;

#ifndef ARCH_LOONGARCH
  if(mappages(pagetable, TRAMPOLINE, PGSIZE,
              (uint64)trampoline, PTE_R | PTE_X) < 0){
    uvmfree(pagetable, 0);
    return 0;
  }
#endif

#ifdef ARCH_LOONGARCH
  if(mappages(pagetable, TRAPFRAME, PGSIZE,
              (uint64)(p->trapframe), PTE_P | PTE_W | PTE_MAT | PTE_D | PTE_NX) < 0){
#else
  if(mappages(pagetable, TRAPFRAME, PGSIZE,
              (uint64)(p->trapframe), PTE_R | PTE_W) < 0){
#endif
#ifndef ARCH_LOONGARCH
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
#endif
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
#ifndef ARCH_LOONGARCH
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
#endif
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

extern const uchar _init_elf_start[];
extern const uchar _init_elf_end[];

// Load the single embedded root supervisor ELF (PID 1 / init) directly into
// initproc's user page table at kernel boot. All other core services and user
// programs are loaded entirely in user space by init and procd.
static void
load_root_init(struct proc *p)
{
  uint64 img_sz = (uint64)(_init_elf_end - _init_elf_start);
  struct elfhdr elf;
  if(img_sz < sizeof(elf))
    panic("userinit: short init image");
  memmove(&elf, _init_elf_start, sizeof(elf));
  if(elf.magic != ELF_MAGIC || elf.phentsize != sizeof(struct proghdr) || elf.phnum == 0)
    panic("userinit: bad init ELF");

  int has_load = 0, entry_ok = 0;
  uint64 sz = 0;
  for(int i = 0; i < elf.phnum; i++){
    uint64 poff = elf.phoff + (uint64)i * sizeof(struct proghdr);
    if(poff > img_sz || sizeof(struct proghdr) > img_sz - poff)
      panic("userinit: truncated phdr");
    struct proghdr ph;
    memmove(&ph, _init_elf_start + poff, sizeof(ph));
    if(ph.type != ELF_PROG_LOAD)
      continue;
    if(ph.memsz < ph.filesz || (ph.vaddr % PGSIZE) != 0 || ph.vaddr < PGROUNDUP(sz))
      panic("userinit: bad segment layout");
    if(ph.vaddr + ph.memsz < ph.vaddr || ph.vaddr + ph.memsz > DEV_DMA_BASE)
      panic("userinit: segment overflow");
    if(ph.off > img_sz || ph.filesz > img_sz - ph.off)
      panic("userinit: segment truncated");

    if(ph.memsz > 0){
      uint64 perm = (ph.flags & ELF_PROG_FLAG_EXEC) ? PTE_X : PTE_NX;
      if(ph.flags & ELF_PROG_FLAG_WRITE)
        perm |= PTE_W;
      if(uvmalloc(p->pagetable, ph.vaddr, ph.vaddr + ph.memsz, perm) == 0)
        panic("userinit: uvmalloc");
      for(uint64 off = 0; off < ph.filesz; ){
        uint64 va = ph.vaddr + off;
        uint64 pa = walkaddr(p->pagetable, va);
        if(pa == 0)
          panic("userinit: walkaddr");
        uint64 n = PGSIZE - (va & (PGSIZE - 1));
        if(n > ph.filesz - off)
          n = ph.filesz - off;
        memmove((void *)VM_PA2KVA(pa + (va & (PGSIZE - 1))),
                _init_elf_start + ph.off + off, n);
        off += n;
      }
      sz = ph.vaddr + ph.memsz;
    }
    has_load = 1;
    if((ph.flags & ELF_PROG_FLAG_EXEC) &&
       elf.entry >= ph.vaddr && elf.entry < ph.vaddr + ph.memsz)
      entry_ok = 1;
  }
  if(!has_load || !entry_ok)
    panic("userinit: invalid entry");

  uint64 stack_va = PGROUNDUP(sz);
  uint64 stack_bytes = (uint64)(USERSTACK + 1) * PGSIZE;
  if(stack_va + stack_bytes > DEV_DMA_BASE ||
     uvmalloc(p->pagetable, stack_va, stack_va + stack_bytes, PTE_W | PTE_NX) == 0)
    panic("userinit: stack alloc");
  uvmclear(p->pagetable, stack_va);
  p->sz = stack_va + stack_bytes;

  uint64 sp = p->sz;
  sp -= 5;
  uint64 arg0_va = sp;
  if(copyout(p->pagetable, sp, "init", 5) < 0)
    panic("userinit: arg0");

  uint64 uenv[1] = { 0 };
  sp -= sizeof(uenv);
  sp &= ~15ULL;
  uint64 envp_sp = sp;
  if(copyout(p->pagetable, sp, (char *)uenv, sizeof(uenv)) < 0)
    panic("userinit: envp");

  uint64 ustack[2] = { arg0_va, 0 };
  sp -= sizeof(ustack);
  sp &= ~15ULL;
  uint64 argv_sp = sp;
  if(copyout(p->pagetable, sp, (char *)ustack, sizeof(ustack)) < 0)
    panic("userinit: argv");

#ifdef ARCH_LOONGARCH
  p->trapframe->era = elf.entry;
#else
  p->trapframe->epc = elf.entry;
#endif
  p->trapframe->sp = sp;
  p->trapframe->a0 = 1;
  p->trapframe->a1 = argv_sp;
  p->trapframe->a2 = envp_sp;
  safestrcpy(p->name, "init", sizeof(p->name));
}

// Set up first user process (root supervisor PID 1).
void
userinit(void)
{
  struct proc *p = allocproc(0);
  if(p == 0)
    panic("userinit: allocproc");
  release(&p->lock);

  load_root_init(p);

  acquire(&p->lock);
  initproc = p;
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

  acquire(&p->mm_lock);
  sz = p->sz;
  if(n > 0){
    uint64 inc = (uint64)n;
    if(sz + inc < sz || sz + inc > DEV_DMA_BASE){
      release(&p->mm_lock);
      return -1;
    }
    if((sz = uvmalloc(p->pagetable, sz, sz + inc, PTE_W | PTE_NX)) == 0) {
      release(&p->mm_lock);
      return -1;
    }
  } else if(n < 0){
    uint64 dec = (uint64)(-(long)n);
    if(dec <= sz)
      sz = uvmdealloc(p->pagetable, sz, sz - dec);
  }
  p->sz = sz;
  release(&p->mm_lock);
  return 0;
}

// Clone either self (when rcvid == 0, e.g., init spawning core services) or
// the synchronous BLOCKED_REPLY caller identified by rcvid (procd handling
// PM_OP_FORK) into a new FROZEN task owned by self.
int
kfork_frozen(uint64 rcvid, int flags)
{
  struct proc *self = myproc();
  if(!pm_authorized(self))
    return -1;
  if((flags & ~(FORK_SVC | FORK_CLEAN_CAPS)) != 0)
    return -1;
  if((flags & FORK_SVC) != 0 && (self != initproc || rcvid != 0))
    return -1;

  struct proc *src = self;
  uint64 gen = 0;
  if(rcvid != 0){
    if(ipc_resolve_sync_caller(self, rcvid, &src, &gen) != EIPC_OK)
      return -1;
  }

  int proc_flags = (flags & FORK_SVC) ? PFLAG_SERVICE : 0;
  int copy_caps = (flags & FORK_CLEAN_CAPS) ? 0 : 1;

  struct proc *np = allocproc(proc_flags);
  if(np == 0)
    return -1;

  // Release np->lock while np is still USED (unschedulable) before locking
  // src / copying IPC capabilities.
  release(&np->lock);

  int pinned_src = 0;
  if(rcvid != 0){
    lock_proc_pair(self, src);
    if(src->state != BLOCKED_REPLY || src->ipc_replier != self ||
       src->ipc_caller_gen != gen || src->exec_wip || src->killed){
      unlock_proc_pair(self, src);
      acquire(&np->lock);
      freeproc(np);
      release(&np->lock);
      return -1;
    }
    *(np->trapframe) = *(src->trapframe);
    safestrcpy(np->name, src->name, sizeof(np->name));
    src->ipc_grant_in_use++;
    pinned_src = 1;
    unlock_proc_pair(self, src);
  } else {
    *(np->trapframe) = *(self->trapframe);
    safestrcpy(np->name, self->name, sizeof(np->name));
  }

  trapframe_init_kernel(np);
  np->trapframe->a0 = (rcvid != 0) ? PM_FORK_CHILD_RET : 0;

  acquire(&src->mm_lock);
  if(uvmcopy(src->pagetable, np->pagetable, src->sz) < 0){
    release(&src->mm_lock);
    if(pinned_src){
      int need_wake = 0;
      acquire(&src->lock);
      src->ipc_grant_in_use--;
      if(src->ipc_grant_in_use == 0 &&
         src->state == SLEEPING &&
         src->chan == &src->ipc_grant_in_use){
        src->state = RUNNABLE;
        need_wake = 1;
      }
      release(&src->lock);
      if(need_wake)
        wakeup_one_idle_cpu();
    }
    acquire(&np->lock);
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = src->sz;
  release(&src->mm_lock);

  ipc_proc_fork(src, np, copy_caps);

  if(pinned_src){
    int need_wake = 0;
    acquire(&src->lock);
    src->ipc_grant_in_use--;
    if(src->ipc_grant_in_use == 0 &&
       src->state == SLEEPING &&
       src->chan == &src->ipc_grant_in_use){
      src->state = RUNNABLE;
      need_wake = 1;
    }
    release(&src->lock);
    if(need_wake)
      wakeup_one_idle_cpu();
  }

  acquire(&np->lock);
  int pid = np->pid;
  np->frozen_owner = self;
  np->state = FROZEN;
  release(&np->lock);

  return pid;
}

// Locate a FROZEN task owned by `owner` matching `pid`.
struct proc*
proc_find_frozen_owned(struct proc *owner, int pid)
{
  if(owner == 0 || pid <= 0)
    return 0;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(READ_ONCE(p->state) != FROZEN)
      continue;
    acquire(&p->lock);
    if(p->state == FROZEN && p->pid == pid &&
       p->frozen_owner == owner && !p->killed){
      release(&p->lock);
      return p;
    }
    release(&p->lock);
  }
  return 0;
}

// Create an empty cold FROZEN task owned by self (initproc or procd) with
// sz == 0 and an empty capability table. Must be populated via proc_vm_alloc /
// proc_vm_write and started via proc_resume(pid, &commit).
int
kproc_create(int flags)
{
  struct proc *self = myproc();
  if(!pm_authorized(self))
    return -1;
  if((flags & ~FORK_SVC) != 0)
    return -1;
  if((flags & FORK_SVC) != 0 && self != initproc)
    return -1;

  int proc_flags = (flags & FORK_SVC) ? PFLAG_SERVICE : 0;
  struct proc *np = allocproc(proc_flags);
  if(np == 0)
    return -1;

  int pid = np->pid;
  np->need_commit = 1;
  np->frozen_owner = self;
  np->state = FROZEN;
  release(&np->lock);
  return pid;
}

// Transition an exclusively owned task (`FROZEN` task owned by self, or
// `exec_wip` `BLOCKED_REPLY` task served by self) to RUNNABLE, optionally
// committing initial ELF entry registers from `ucommit` (required for `exec_wip`
// and cold `proc_create` tasks).
int
kproc_resume(int pid, uint64 ucommit)
{
  struct proc *self = myproc();
  if(!pm_authorized(self) || pid <= 0)
    return -1;

  struct proc_exec_commit cm;
  if(ucommit != 0){
    if(copyin(self->pagetable, (char *)&cm, ucommit, sizeof(cm)) < 0)
      return -1;
    if(cm.entry >= DEV_DMA_BASE || cm.sp > DEV_DMA_BASE || (cm.sp % 16) != 0)
      return -1;
    cm.name[PM_PROC_NAME_MAX - 1] = '\0';
  }

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(p == self)
      continue;
    enum procstate st = READ_ONCE(p->state);
    if(st != FROZEN && st != BLOCKED_REPLY)
      continue;

    lock_proc_pair(self, p);
    if(p->pid != pid){
      unlock_proc_pair(self, p);
      continue;
    }
    if(p->state == FROZEN && p->frozen_owner == self){
      if(p->killed || (p->need_commit && ucommit == 0)){
        unlock_proc_pair(self, p);
        return -1;
      }
      if(ucommit != 0){
#ifdef ARCH_LOONGARCH
        p->trapframe->era = cm.entry;
#else
        p->trapframe->epc = cm.entry;
#endif
        p->trapframe->sp = cm.sp;
        p->trapframe->a0 = cm.argc;
        p->trapframe->a1 = cm.argv_sp;
        p->trapframe->a2 = cm.envp_sp;
        safestrcpy(p->name, cm.name, sizeof(p->name));
      }
      p->need_commit = 0;
      p->frozen_owner = 0;
      p->state = RUNNABLE;
      unlock_proc_pair(self, p);
      wakeup_one_idle_cpu();
      return 0;
    }
    if(p->state == BLOCKED_REPLY && p->ipc_replier == self && p->exec_wip){
      if(ucommit == 0 || p->killed){
        unlock_proc_pair(self, p);
        return -1;
      }
#ifdef ARCH_LOONGARCH
      p->trapframe->era = cm.entry;
#else
      p->trapframe->epc = cm.entry;
#endif
      p->trapframe->sp = cm.sp;
      p->trapframe->a0 = cm.argc;
      p->trapframe->a1 = cm.argv_sp;
      p->trapframe->a2 = cm.envp_sp;
      safestrcpy(p->name, cm.name, sizeof(p->name));
      p->exec_wip = 0;
      p->exec_committed = 1;
      p->ipc_replier = 0;
      p->ipc_caller_gen = 0;
      p->ipc_ret = EIPC_OK;
      p->state = RUNNABLE;
      unlock_proc_pair(self, p);
      wakeup_one_idle_cpu();
      return 0;
    }
    unlock_proc_pair(self, p);
  }
  return -1;
}

// Write-once process dependency topology tier assignment:
// - A process may transition from PROC_TIER_FREE (0) to a non-zero tier AT MOST ONCE.
// - Non-init processes (including procd acting on behalf of user callers) are
//   restricted strictly to [1, PROC_TIER_USER_MAX] (1..99); system service tiers
//   [PROC_TIER_SVC_MIN, PROC_TIER_MAX] (100..255) are reserved exclusively for
//   initproc (PID 1).
// - pid == 0 or pid == self->pid: self-assignment (rejected for initproc itself).
// - pid > 0: pm_authorized caller (initproc or procd) assigning a FROZEN task
//   that it owns prior to proc_resume().
int
kproc_set_tier(int pid, int tier)
{
  if(tier <= PROC_TIER_FREE || tier > PROC_TIER_MAX)
    return -1;

  struct proc *self = myproc();
  if(self != initproc && tier > PROC_TIER_USER_MAX)
    return -1;

  if(pid == 0 || pid == self->pid){
    if(self == initproc)
      return -1;
    acquire(&self->lock);
    int cur = __atomic_load_n(&self->topo_tier, __ATOMIC_RELAXED);
    if(cur != PROC_TIER_FREE){
      release(&self->lock);
      return -1;
    }
    __atomic_store_n(&self->topo_tier, tier, __ATOMIC_RELEASE);
    release(&self->lock);
    return 0;
  }

  if(pid < 0 || !pm_authorized(self))
    return -1;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(READ_ONCE(p->state) != FROZEN)
      continue;
    acquire(&p->lock);
    if(p->state == FROZEN && p->pid == pid &&
       p->frozen_owner == self && !p->killed){
      int cur = __atomic_load_n(&p->topo_tier, __ATOMIC_RELAXED);
      if(cur != PROC_TIER_FREE){
        release(&p->lock);
        return -1;
      }
      __atomic_store_n(&p->topo_tier, tier, __ATOMIC_RELEASE);
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

int
kproc_get_tier(int pid)
{
  struct proc *self = myproc();
  if(pid == 0 || pid == self->pid)
    return __atomic_load_n(&self->topo_tier, __ATOMIC_RELAXED);

  if(pid < 0 || !pm_authorized(self))
    return -1;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->state != UNUSED && p->pid == pid){
      int tier = __atomic_load_n(&p->topo_tier, __ATOMIC_ACQUIRE);
      release(&p->lock);
      return tier;
    }
    release(&p->lock);
  }
  return -1;
}

// Non-blocking batch reap of exited tasks from dead_queue for procd.
int
kproc_reap(uint64 uout, int max_n)
{
  struct proc *self = myproc();
  if(!is_pm_owner(self) || uout == 0 || max_n <= 0)
    return -1;

  int reaped = 0;
  while(reaped < max_n){
    struct proc *d = 0;
    struct proc_exit_event ev;

    acquire(&pm_lock);
    d = dead_head;
    if(d == 0){
      release(&pm_lock);
      break;
    }
    ev.pid = __atomic_load_n(&d->pid, __ATOMIC_ACQUIRE);
    ev.xstate = d->xstate;
    release(&pm_lock);

    if(copyout(self->pagetable, uout + (uint64)reaped * sizeof(ev),
               (char *)&ev, sizeof(ev)) < 0){
      if(reaped == 0)
        return -1;
      break;
    }

    acquire(&pm_lock);
    if(dead_head == d){
      dead_head = d->dead_next;
      if(dead_head == 0)
        dead_tail = 0;
      d->dead_next = 0;
      acquire(&d->lock);
      d->exit_queued = 0;
      d->reaped_by_pm = 1;
      release(&d->lock);
    }
    release(&pm_lock);
    reaped++;
  }

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  uint64 bit = 0;
  acquire(&pm_lock);
  if(dead_head != 0 && pm_ep != 0){
    ep = pm_ep;
    ep_gen = pm_ep_gen;
    bit = pm_notify_bit;
  }
  release(&pm_lock);
  if(ep != 0)
    ipc_ep_notify(ep, ep_gen, bit);

  return reaped;
}

// Abort an exclusively owned in-progress task assembly/load:
// - FROZEN task owned by self: silent pre-birth rollback to UNUSED (no ZOMBIE).
// - exec_wip BLOCKED_REPLY task served by self: fatal post-point_of_no_return
//   termination (marks killed and wakes task to unwind into kexit(-1)).
int
kproc_abort(int pid)
{
  struct proc *self = myproc();
  if(!pm_authorized(self) || pid <= 0)
    return -1;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(p == self)
      continue;
    enum procstate st = READ_ONCE(p->state);
    if(st != FROZEN && st != BLOCKED_REPLY)
      continue;

    lock_proc_pair(self, p);
    if(p->pid != pid){
      unlock_proc_pair(self, p);
      continue;
    }
    if(p->state == FROZEN && p->frozen_owner == self){
      p->state = USED;
      p->frozen_owner = 0;
      unlock_proc_pair(self, p);

      ipc_proc_close_caps(p);
      irq_proc_exit(p);
      devmap_exit_cleanup(p);

      acquire(&p->lock);
      freeproc(p);
      release(&p->lock);
      return 0;
    }
    if(p->state == BLOCKED_REPLY && p->ipc_replier == self && p->exec_wip){
      __atomic_store_n(&p->killed, 1, __ATOMIC_RELEASE);
      p->exec_wip = 0;
      p->ipc_replier = 0;
      p->ipc_caller_gen = 0;
      p->ipc_ret = EIPC_INTR;
      p->state = RUNNABLE;
      unlock_proc_pair(self, p);
      wakeup_one_idle_cpu();
      return 0;
    }
    unlock_proc_pair(self, p);
  }
  return -1;
}

int
kproc_kill(int pid)
{
  struct proc *self = myproc();
  if(!pm_authorized(self) || pid <= 0)
    return -1;
  return kkill(pid);
}

// Release a reaped 0-page ZOMBIE slot back to UNUSED once procd finishes VFS teardown.
int
kproc_free(int pid)
{
  struct proc *self = myproc();
  if(!is_pm_owner(self) || pid <= 0)
    return -1;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(__atomic_load_n(&p->pid, __ATOMIC_ACQUIRE) != pid)
      continue;
    for(;;){
      acquire(&p->lock);
      if(p->pid != pid || !p->reaped_by_pm){
        release(&p->lock);
        break;
      }
      if(p->state == ZOMBIE){
        p->reaped_by_pm = 0;
        freeproc(p);
        release(&p->lock);
        return 0;
      }
      release(&p->lock);
    }
  }
  return -1;
}

static int
resolve_owned_load_target(struct proc *self, int pid, struct proc **target_out)
{
  if(!pm_authorized(self) || pid <= 0)
    return -1;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(p == self)
      continue;
    enum procstate st = READ_ONCE(p->state);
    if(st != FROZEN && st != BLOCKED_REPLY)
      continue;

    lock_proc_pair(self, p);
    int ok = (p->pid == pid && !p->killed &&
              ((p->state == FROZEN && p->frozen_owner == self) ||
               (p->state == BLOCKED_REPLY && p->ipc_replier == self && p->exec_wip)));
    unlock_proc_pair(self, p);
    if(ok){
      *target_out = p;
      return 0;
    }
  }
  return -1;
}

int
kproc_vm_reset(uint64 rcvid)
{
  struct proc *self = myproc();
  if(!pm_authorized(self))
    return -1;

  struct proc *target = 0;
  uint64 gen = 0;
  if(ipc_resolve_sync_caller(self, rcvid, &target, &gen) != EIPC_OK)
    return -1;

  lock_proc_pair(self, target);
  int ok = (target->state == BLOCKED_REPLY &&
            target->ipc_replier == self &&
            target->ipc_caller_gen == gen &&
            !target->exec_wip &&
            !target->killed &&
            target->ipc_grant_in_use == 0);
  if(ok){
    target->ipc_ngrants = 0;
    memset(target->ipc_grants, 0, sizeof(target->ipc_grants));
    target->exec_wip = 1;
  }
  unlock_proc_pair(self, target);
  if(!ok)
    return -1;

  ipc_proc_clear_image(target);
  uvm_reset_user(target);
  return 0;
}

int
kproc_vm_alloc(int pid, uint64 va, uint64 memsz, uint32 vm_flags)
{
  struct proc *self = myproc();
  struct proc *target = 0;
  if((vm_flags & ~PROC_VM_VALID_FLAGS) != 0)
    return -1;
  if((va % PGSIZE) != 0 || memsz == 0 ||
     va + memsz < va || va + memsz > DEV_DMA_BASE)
    return -1;
  if((vm_flags & PROC_VM_MAP_GUARD) != 0 && memsz < 2 * PGSIZE)
    return -1;

  if(resolve_owned_load_target(self, pid, &target) < 0)
    return -1;
  if(READ_ONCE(target->killed))
    return -1;

  uint64 xperm = 0;
  if(vm_flags & PROC_VM_PROT_EXEC)
    xperm |= PTE_X;
  else
    xperm |= PTE_NX;
  if(vm_flags & PROC_VM_PROT_WRITE)
    xperm |= PTE_W;

  acquire(&target->mm_lock);
  if(target->pagetable == 0 || va < PGROUNDUP(target->sz)){
    release(&target->mm_lock);
    return -1;
  }
  uint64 end_va = va + memsz;
  if(uvmalloc(target->pagetable, va, end_va, xperm) == 0){
    release(&target->mm_lock);
    return -1;
  }
  if(vm_flags & PROC_VM_MAP_GUARD){
    uvmclear(target->pagetable, va);
    target->sz = PGROUNDUP(end_va);
  } else {
    target->sz = end_va;
  }
  release(&target->mm_lock);
  return 0;
}

int
kproc_vm_write(int pid, uint64 dst_va, uint64 src_va, uint64 len)
{
  struct proc *self = myproc();
  struct proc *target = 0;
  if(resolve_owned_load_target(self, pid, &target) < 0)
    return -1;
  if(READ_ONCE(target->killed))
    return -1;
  return uvm_write_exec(target, dst_va, self, src_va, len);
}

// Exit the current process. Does not return.
// Releases all capabilities, device/IRQ/DMA authorities, and user memory
// pages immediately, then enqueues the 0-page ZOMBIE slot onto dead_queue
// and notifies procd non-blockingly.
void
kexit(int status)
{
  struct proc *p = myproc();

  if(p == initproc)
    panic("init exiting");
  if(is_pm_owner(p))
    panic("procd exiting");

  ipc_proc_clear_image(p);
  ipc_proc_close_caps(p);

  irq_proc_exit(p);
  pmem_cleanup(p, p->pagetable);
  devmap_cleanup(p, p->pagetable);
  devmap_exit_cleanup(p);

  acquire(&p->mm_lock);
  struct trapframe *tf = p->trapframe;
  pagetable_t pt = p->pagetable;
  uint64 sz = p->sz;
  uvm_invalidate_proc_slot(p);
  p->trapframe = 0;
  p->pagetable = 0;
  p->sz = 0;
  p->mm_gen = 0;
  release(&p->mm_lock);
  releaseproc_mem(tf, pt, sz);

  // Keep interrupts disabled across dead_queue insertion, non-blocking
  // ipc_ep_notify(), and transition to ZOMBIE so no timer preemption can occur
  // before sched() switches off p->kstack.
  push_off();
  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  uint64 bit = 0;

  acquire(&pm_lock);
  acquire(&p->lock);
  p->xstate = status;
  p->dead_next = 0;
  p->exit_queued = 1;
  if(dead_tail != 0)
    dead_tail->dead_next = p;
  else
    dead_head = p;
  dead_tail = p;
  ep = pm_ep;
  ep_gen = pm_ep_gen;
  bit = pm_notify_bit;
  release(&p->lock);
  release(&pm_lock);

  if(ep != 0)
    ipc_ep_notify(ep, ep_gen, bit);

  acquire(&p->lock);
  pop_off();
  p->state = ZOMBIE;

  sched();
  panic("zombie exit");
}

#define SCHED_HANDOFF_MAX 8

// Stash a direct local-hart RPC handoff target immediately before sched().
// Caller must hold its own p->lock (interrupts disabled).
void
sched_set_next(struct proc *target)
{
  if(intr_get())
    panic("sched_set_next interruptible");
  struct cpu *c = mycpu();
  if(c->next_proc != 0 && c->next_proc != target)
    wakeup_one_idle_cpu();
  c->next_proc = target;
}

// Per-CPU process scheduler.
void
scheduler(void)
{
  struct cpu *c = mycpu();
  int streak = 0;

  c->proc = 0;
  c->next_proc = 0;
  c->last_idx = 0;
  for(;;){
    intr_on();
    intr_off();

    struct proc *hp = c->next_proc;
    c->next_proc = 0;
    int init_idx = (initproc != 0) ? (int)(initproc - proc) : -1;
    int init_just_ran = (init_idx >= 0 &&
                         c->last_idx == ((init_idx + 1 < NPROC) ? (init_idx + 1) : 0));
    int sup_ready = (initproc != 0 && hp != initproc && !init_just_ran &&
                     READ_ONCE(initproc->state) == RUNNABLE);
    if(!sup_ready && hp != 0 && streak < SCHED_HANDOFF_MAX){
      if(READ_ONCE(hp->state) == RUNNABLE){
        acquire(&hp->lock);
        if(hp->state == RUNNABLE){
          hp->state = RUNNING;
          c->proc = hp;
          streak++;
          swtch(&c->context, &hp->context);
          c->intena = 0;
          c->proc = 0;
          release(&hp->lock);
          continue;
        }
        release(&hp->lock);
      }
      hp = 0;
    }

    streak = 0;
    int found = 0;
    int start = c->last_idx;
    if(sup_ready){
      start = init_idx;
    } else if(hp != 0){
      int hidx = (int)(hp - proc);
      start = (hidx + 1 < NPROC) ? (hidx + 1) : 0;
    }
    for(int off = 0; off < NPROC; off++){
      int idx = start + off;
      if(idx >= NPROC)
        idx -= NPROC;
      struct proc *p = &proc[idx];
      if(READ_ONCE(p->state) != RUNNABLE)
        continue;
      acquire(&p->lock);
      if(p->state == RUNNABLE) {
        c->last_idx = (idx + 1 < NPROC) ? (idx + 1) : 0;
        if(hp != 0 && p != hp && READ_ONCE(hp->state) == RUNNABLE)
          wakeup_one_idle_cpu();
        hp = 0;
        p->state = RUNNING;
        c->proc = p;
        swtch(&c->context, &p->context);

        c->intena = 0;
        c->proc = 0;
        found = 1;
        release(&p->lock);
        break;
      }
      release(&p->lock);
    }
    if(hp != 0 && READ_ONCE(hp->state) == RUNNABLE)
      wakeup_one_idle_cpu();

    if(found == 0) {
      __atomic_store_n(&c->idle, 1, __ATOMIC_RELAXED);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      int any_runnable = 0;
      for(int i = 0; i < NPROC; i++){
        if(READ_ONCE(proc[i].state) == RUNNABLE){
          any_runnable = 1;
          break;
        }
      }
      if(!any_runnable)
        cpu_idle();
      __atomic_store_n(&c->idle, 0, __ATOMIC_RELEASE);
    }
  }
}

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

void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

void
forkret(void)
{
#ifndef ARCH_LOONGARCH
  extern char userret[];
#else
  extern void usertrapret(struct proc *);
#endif
  struct proc *p = myproc();

  release(&p->lock);

  if(killed(p))
    kexit(-1);

#ifdef ARCH_LOONGARCH
  usertrapret(p);
#else
  uint32 asid = prepare_return(p);
  uint64 satp = asid ? MAKE_SATP_ASID(p->pagetable, asid)
                     : MAKE_SATP_K(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
#endif
}

void
sleep(void *chan, struct spinlock *lk)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  p->chan = chan;
  p->state = SLEEPING;
  release(lk);

  sched();

  p->chan = 0;

  release(&p->lock);
  acquire(lk);
}

void
wakeup_n_idle_cpus(int n)
{
  if(n <= 0)
    return;

  push_off();
  int me = cpuid();
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for(int off = 1; off < NCPU && n > 0; off++){
    int i = me + off;
    if(i >= NCPU)
      i -= NCPU;
    if(__atomic_load_n(&cpus[i].idle, __ATOMIC_RELAXED) != 0 &&
       __atomic_exchange_n(&cpus[i].idle, 0, __ATOMIC_ACQ_REL) != 0){
      hal_send_ipi(i);
      n--;
    }
  }
  pop_off();
}

void
wakeup_one_idle_cpu(void)
{
  wakeup_n_idle_cpus(1);
}

void
wakeup_idle_cpus(void)
{
  wakeup_n_idle_cpus(NCPU);
}

void
wakeup(void *chan)
{
  struct proc *p;
  struct proc *me = myproc();
  int woke = 0;

  for(p = proc; p < &proc[NPROC]; p++) {
    if(p == me)
      continue;
    if(READ_ONCE(p->state) != SLEEPING || READ_ONCE(p->chan) != chan)
      continue;
    acquire(&p->lock);
    if(p->state == SLEEPING && p->chan == chan) {
      p->state = RUNNABLE;
      woke++;
    }
    release(&p->lock);
  }
  if(woke > 0)
    wakeup_n_idle_cpus(woke);
}

// Mark target process killed and wake any interruptible sleep or IPC wait.
// Protects PID 1 (init) and procd (non-killable user-space TCB), as well as
// unresumed FROZEN tasks (which must be rolled back via proc_abort).
int
kkill(int pid)
{
  struct proc *p;

  if(pid <= 0)
    return -1;

  for(p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->state != UNUSED && p->state != USED &&
       p->state != FROZEN && p->pid == pid){
      if(p == initproc || is_pm_owner(p)){
        release(&p->lock);
        return -1;
      }
      __atomic_store_n(&p->killed, 1, __ATOMIC_RELEASE);
      int ipc_blocked = (p->state == BLOCKED_SEND ||
                         p->state == BLOCKED_RECV ||
                         p->state == BLOCKED_REPLY);
      int woke_sleep = 0;
      if(p->state == SLEEPING){
        p->state = RUNNABLE;
        woke_sleep = 1;
      }
      release(&p->lock);
      if(woke_sleep)
        wakeup_one_idle_cpu();
      if(ipc_blocked)
        ipc_proc_kill(p, pid);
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
  __atomic_store_n(&p->killed, 1, __ATOMIC_RELEASE);
  release(&p->lock);
}

int
killed(struct proc *p)
{
  return __atomic_load_n(&p->killed, __ATOMIC_ACQUIRE);
}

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

// Print a process listing to console. For debugging (^P).
void
procdump(void)
{
  static char *states[] = {
  [UNUSED]        "unused",
  [USED]          "used",
  [FROZEN]        "frozen",
  [SLEEPING]      "sleep ",
  [RUNNABLE]      "runble",
  [RUNNING]       "run   ",
  [ZOMBIE]        "zombie",
  [BLOCKED_SEND]  "bsend ",
  [BLOCKED_RECV]  "brecv ",
  [BLOCKED_REPLY] "breply"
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
