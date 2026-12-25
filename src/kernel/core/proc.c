#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "irq.h"
#include "abi/proc_hook_abi.h"
#include "defs.h"

#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))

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

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

#define NPROC_HOOK NPROC_SVC

struct proc_hook_entry {
  struct ipc_endpoint *ep;
  uint64 ep_gen;
};

static struct {
  struct spinlock lock;
  struct proc_hook_entry slots[NPROC_HOOK];
} proc_hooks;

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
  initlock(&wait_lock, "wait_lock");
  initlock(&proc_hooks.lock, "proc_hooks");
  memset(proc_hooks.slots, 0, sizeof(proc_hooks.slots));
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
  p->name[0] = 0;
  p->chan = 0;
  __atomic_store_n(&p->killed, 0, __ATOMIC_RELEASE);
  p->xstate = 0;
  // Drop any delegated IRQ or device authority before the slot can be reused.
  // No-op for processes that never held one.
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

  // An empty page table.
  pagetable = uvmcreate();
  if(pagetable == 0)
    return 0;

#ifndef ARCH_LOONGARCH
  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if(mappages(pagetable, TRAMPOLINE, PGSIZE,
              (uint64)trampoline, PTE_R | PTE_X) < 0){
    uvmfree(pagetable, 0);
    return 0;
  }
#endif

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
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

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc(PFLAG_FORK_HOOKED);
  initproc = p;
  p->state = RUNNABLE;

  release(&p->lock);
}

// Shrink user memory by n bytes.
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

static void
proc_hook_reap_dead(struct ipc_endpoint *ep, uint64 ep_gen)
{
  if(ep == 0 || ep_gen == 0)
    return;
  acquire(&proc_hooks.lock);
  for(int i = 0; i < NPROC_HOOK; i++){
    if(proc_hooks.slots[i].ep == ep && proc_hooks.slots[i].ep_gen == ep_gen){
      memset(&proc_hooks.slots[i], 0, sizeof(proc_hooks.slots[i]));
      break;
    }
  }
  release(&proc_hooks.lock);
}

int
proc_hook_register(int cap)
{
  struct proc *p = myproc();
  if(cap < 0)
    return -1;
  if(!(p->flags & PFLAG_SERVICE) && p != initproc)
    return -1;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  if(ipc_cap_resolve(p, cap, CAP_R, &ep, &ep_gen, 0) != EIPC_OK)
    return -1;

  int free_idx = -1;
  int dup = 0;

  acquire(&proc_hooks.lock);
  for(int i = 0; i < NPROC_HOOK; i++){
    struct proc_hook_entry *s = &proc_hooks.slots[i];
    if(s->ep != 0 && !ipc_ep_epoch_alive(s->ep, s->ep_gen))
      memset(s, 0, sizeof(*s));
    if(s->ep != 0){
      if(s->ep == ep)
        dup = 1;
    } else if(free_idx < 0){
      free_idx = i;
    }
  }

  int ok = 0;
  if(!dup && free_idx >= 0 && ipc_ep_attach_ksource(ep, ep_gen) == EIPC_OK){
    proc_hooks.slots[free_idx].ep = ep;
    proc_hooks.slots[free_idx].ep_gen = ep_gen;
    ok = 1;
  }
  release(&proc_hooks.lock);

  return ok ? 0 : -1;
}

int
proc_hook_unregister(void)
{
  struct proc *p = myproc();
  if(!(p->flags & PFLAG_SERVICE) && p != initproc)
    return -1;

  struct proc_hook_entry rel[NPROC_HOOK];
  int nrel = 0;

  for(int c = 0; c < NOIPC; c++){
    struct ipc_endpoint *ep = 0;
    uint64 ep_gen = 0;
    if(ipc_cap_resolve(p, c, CAP_R, &ep, &ep_gen, 0) != EIPC_OK)
      continue;
    acquire(&proc_hooks.lock);
    for(int i = 0; i < NPROC_HOOK; i++){
      if(proc_hooks.slots[i].ep == ep && proc_hooks.slots[i].ep_gen == ep_gen){
        rel[nrel++] = proc_hooks.slots[i];
        memset(&proc_hooks.slots[i], 0, sizeof(proc_hooks.slots[i]));
        break;
      }
    }
    release(&proc_hooks.lock);
  }

  for(int i = 0; i < nrel; i++)
    ipc_ep_detach_ksource(rel[i].ep, rel[i].ep_gen);
  return (nrel > 0) ? 0 : -1;
}

static int
proc_notify_fork(int ppid, int cpid)
{
  struct proc_hook_entry active[NPROC_HOOK];
  int committed[NPROC_HOOK];
  int n = 0;

  acquire(&proc_hooks.lock);
  for(int i = 0; i < NPROC_HOOK; i++){
    struct proc_hook_entry *h = &proc_hooks.slots[i];
    if(h->ep != 0){
      active[n] = *h;
      committed[n] = 0;
      n++;
    }
  }
  release(&proc_hooks.lock);

  if(n == 0)
    return 0;

  int status = 0;
  for(int i = 0; i < n; i++){
    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.tag = PROC_HOOK_FORK;
    req.data[0] = (uint64)ppid;
    req.data[1] = (uint64)cpid;

    int rc = ipc_kcall(active[i].ep, active[i].ep_gen, 0, &req, &resp);
    if(rc == EIPC_BUSY)
      continue;
    if(rc == EIPC_DEAD){
      proc_hook_reap_dead(active[i].ep, active[i].ep_gen);
      continue;
    }
    if(rc != EIPC_OK || resp.status < 0){
      status = -1;
      for(int j = 0; j < i; j++){
        if(!committed[j])
          continue;
        memset(&req, 0, sizeof(req));
        memset(&resp, 0, sizeof(resp));
        req.tag = PROC_HOOK_EXIT;
        req.data[0] = (uint64)cpid;
        if(ipc_kcall(active[j].ep, active[j].ep_gen, 0, &req, &resp) == EIPC_DEAD)
          proc_hook_reap_dead(active[j].ep, active[j].ep_gen);
      }
      break;
    }
    committed[i] = 1;
  }

  return status;
}

static void
proc_notify_exit(int pid)
{
  struct proc_hook_entry active[NPROC_HOOK];
  int n = 0;

  acquire(&proc_hooks.lock);
  for(int i = 0; i < NPROC_HOOK; i++){
    struct proc_hook_entry *h = &proc_hooks.slots[i];
    if(h->ep != 0)
      active[n++] = *h;
  }
  release(&proc_hooks.lock);

  for(int i = 0; i < n; i++){
    struct ipc_request_msg req;
    struct ipc_reply_msg resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.tag = PROC_HOOK_EXIT;
    req.data[0] = (uint64)pid;

    if(ipc_kcall_teardown(active[i].ep, active[i].ep_gen, 0, &req, &resp) == EIPC_DEAD)
      proc_hook_reap_dead(active[i].ep, active[i].ep_gen);
  }
}

static int
do_fork(int proc_flags, int frozen, int copy_caps)
{
  int pid;
  struct proc *np;
  struct proc *p = myproc();

  if((np = allocproc(proc_flags)) == 0){
    return -1;
  }

  // Copy user memory from parent to child under parent mm_lock so concurrent
  // cross-process grant copies cannot race with COW PTE demotion.
  acquire(&p->mm_lock);
  if(uvmcopy(p->pagetable, np->pagetable, p->sz) < 0){
    release(&p->mm_lock);
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;
  release(&p->mm_lock);

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);
  trapframe_init_kernel(np);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  // Release np->lock while np is still USED (unschedulable) before copying IPC
  // caps (preserves ep->lock -> p->lock order) and invoking synchronous hooks.
  release(&np->lock);

  ipc_proc_fork(p, np, copy_caps);

  if(!frozen){
    if(proc_notify_fork(p->pid, pid) < 0){
      ipc_proc_close_caps(np);
      acquire(&np->lock);
      freeproc(np);
      release(&np->lock);
      return -1;
    }
  }

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  if(frozen){
    np->state = FROZEN;
    release(&np->lock);
  } else {
    np->flags |= PFLAG_FORK_HOOKED;
    np->state = RUNNABLE;
    release(&np->lock);
    wakeup_one_idle_cpu();
  }

  return pid;
}

// Create a new runnable process from the ordinary user pool (never service slots).
int
kfork(void)
{
  return do_fork(0, 0, 1);
}

// Create a child process parked in FROZEN state for pre-start configuration
// (topology tier, device/IRQ grants, and explicit capability assembly) prior
// to proc_resume(pid). FORK_SVC is restricted strictly to initproc (PID 1).
int
kfork_frozen(int flags)
{
  if((flags & ~(FORK_SVC | FORK_CLEAN_CAPS)) != 0)
    return -1;
  if((flags & FORK_SVC) != 0 && myproc() != initproc)
    return -1;

  int proc_flags = (flags & FORK_SVC) ? PFLAG_SERVICE : 0;
  int copy_caps = (flags & FORK_CLEAN_CAPS) ? 0 : 1;
  return do_fork(proc_flags, 1, copy_caps);
}

// Locate a direct FROZEN child of `parent` matching `pid` under wait_lock.
struct proc*
proc_find_frozen_child(struct proc *parent, int pid)
{
  if(parent == 0 || pid <= 0)
    return 0;

  struct proc *found = 0;
  acquire(&wait_lock);
  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(p->parent != parent)
      continue;
    acquire(&p->lock);
    if(p->state == FROZEN && p->pid == pid && !p->killed)
      found = p;
    release(&p->lock);
    if(found != 0)
      break;
  }
  release(&wait_lock);
  return found;
}

// Transition a FROZEN direct child to RUNNABLE after notifying subscribed
// user-space lifecycle hooks.
int
kproc_resume(int pid)
{
  if(pid <= 0)
    return -1;

  struct proc *self = myproc();
  struct proc *target = 0;

  acquire(&wait_lock);
  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(p->parent != self)
      continue;
    acquire(&p->lock);
    if(p->state == FROZEN && p->pid == pid){
      if(p->killed){
        release(&p->lock);
        release(&wait_lock);
        return -1;
      }
      // Temporarily park in USED so no concurrent resume/grant/tier mutation
      // can race while locks are dropped across proc_notify_fork().
      p->state = USED;
      target = p;
      release(&p->lock);
      break;
    }
    release(&p->lock);
  }
  release(&wait_lock);

  if(target == 0)
    return -1;

  int rc = proc_notify_fork(self->pid, pid);

  acquire(&target->lock);
  if(rc < 0){
    if(target->killed){
      target->state = RUNNABLE;
      release(&target->lock);
      wakeup_one_idle_cpu();
    } else {
      target->state = FROZEN;
      release(&target->lock);
    }
    return -1;
  }

  target->flags |= PFLAG_FORK_HOOKED;
  target->state = RUNNABLE;
  release(&target->lock);
  wakeup_one_idle_cpu();
  return 0;
}

// Write-once process dependency topology tier assignment:
// - A process may transition from PROC_TIER_FREE (0) to a non-zero tier AT MOST ONCE
//   in its lifetime (inherited non-zero tiers across fork/fork_frozen are immutable).
// - Non-init processes are restricted strictly to [1, PROC_TIER_USER_MAX] (1..99);
//   system service tiers [PROC_TIER_SVC_MIN, PROC_TIER_MAX] (100..255) are reserved
//   exclusively for initproc (PID 1), guaranteeing no system service can ever block
//   on an ordinary user process.
// - pid == 0 or pid == self->pid: self-assignment (rejected for initproc itself).
// - pid > 0 (direct child): parent may assign child's tier ONLY while child is
//   in FROZEN pre-start state (zero incoming or outgoing IPC wait edges).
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

  if(pid < 0)
    return -1;

  acquire(&wait_lock);
  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    if(p->parent != self)
      continue;
    acquire(&p->lock);
    if(p->state == FROZEN && p->pid == pid && !p->killed){
      int cur = __atomic_load_n(&p->topo_tier, __ATOMIC_RELAXED);
      if(cur != PROC_TIER_FREE){
        release(&p->lock);
        release(&wait_lock);
        return -1;
      }
      __atomic_store_n(&p->topo_tier, tier, __ATOMIC_RELEASE);
      release(&p->lock);
      release(&wait_lock);
      return 0;
    }
    release(&p->lock);
  }
  release(&wait_lock);
  return -1;
}

int
kproc_get_tier(void)
{
  return __atomic_load_n(&myproc()->topo_tier, __ATOMIC_RELAXED);
}

// Pass p's abandoned children to init. Any unresumed FROZEN children cannot
// be resumed after their creator exits, so mark them killed and runnable to
// unwind cleanly through forkret() -> kexit(-1) into init's wait() loop.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;
  int woke_frozen = 0;

  for(pp = proc; pp < &proc[NPROC]; pp++){
    if(pp->parent == p){
      acquire(&pp->lock);
      if(pp->state == FROZEN){
        __atomic_store_n(&pp->killed, 1, __ATOMIC_RELEASE);
        pp->state = RUNNABLE;
        woke_frozen++;
      }
      release(&pp->lock);
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
  if(woke_frozen > 0)
    wakeup_n_idle_cpus(woke_frozen);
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

  // Clear image-bound pending RPCs/epochs and close held capabilities first so
  // a dying service has zero incoming wait edges before proc_notify_exit().
  ipc_proc_clear_image(p);
  ipc_proc_close_caps(p);

  // Revoke delegated IRQ/device authority, quiesce bus-master DMA, and unmap
  // MMIO windows immediately before blocking on user-space proc_notify_exit().
  // freeproc() repeats authority release as an idempotent safety net.
  irq_proc_exit(p);
  pmem_cleanup(p, p->pagetable);
  devmap_cleanup(p, p->pagetable);
  devmap_exit_cleanup(p);

  // Notify subscribed user-space services before waking waiting parent.
  if(p->flags & PFLAG_FORK_HOOKED)
    proc_notify_exit(p->pid);

  // Free the exiting process's own user address space and trapframe in
  // parallel here (with no locks held) rather than serializing all zombie
  // page-table teardown onto init/parent inside kwait().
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

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);
  
  acquire(&p->lock);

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
    int ptier = __atomic_load_n(&p->topo_tier, __ATOMIC_RELAXED);
    int upward_live = 0;
    havekids = 0;
    for(pp = proc; pp < &proc[NPROC]; pp++){
      if(pp->parent == p){
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if(pp->state == ZOMBIE){
          // Found one. Release locks before copyout() (may trigger lazy vmfault).
          // User pagetable and trapframe were already released in kexit(),
          // so freeproc(pp) only resets the proc slot in O(1).
          int xstate = pp->xstate;
          pid = pp->pid;

          if(addr != 0){
            release(&pp->lock);
            release(&wait_lock);
            if(copyout(p->pagetable, addr, (char *)&xstate,
                       sizeof(xstate)) < 0)
              return -1;
            acquire(&wait_lock);
            acquire(&pp->lock);
            if(pp->parent != p || pp->state != ZOMBIE || pp->pid != pid){
              release(&pp->lock);
              continue;
            }
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        if(ptier > PROC_TIER_FREE &&
           __atomic_load_n(&pp->topo_tier, __ATOMIC_ACQUIRE) < ptier)
          upward_live = 1;
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children or elevated our tier
    // downstream of a live child.
    if(!havekids || upward_live || killed(p)){
      release(&wait_lock);
      return -1;
    }
    
    // Wait for a child to exit.
    sleep(p, &wait_lock);  //DOC: wait-sleep
  }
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
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - check direct local-hart RPC handoff target (c->next_proc) first.
//  - otherwise scan proc[] from c->last_idx using lockless state pre-filter.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct cpu *c = mycpu();
  int streak = 0;

  c->proc = 0;
  c->next_proc = 0;
  c->last_idx = 0;
  for(;;){
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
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
          // Don't re-enable interrupts on release.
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
        // Switch to chosen process.  It is the process's job
        // to release its lock and then reacquire it
        // before jumping back to us.
        c->last_idx = (idx + 1 < NPROC) ? (idx + 1) : 0;
        if(hp != 0 && p != hp && READ_ONCE(hp->state) == RUNNABLE)
          wakeup_one_idle_cpu();
        hp = 0;
        p->state = RUNNING;
        c->proc = p;
        swtch(&c->context, &p->context);

        // Don't re-enable interrupts on release.
        c->intena = 0;

        // Process is done running for now.
        // It should have changed its p->state before coming back.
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
      // nothing to run; stop running on this core until an interrupt.
      // Store-Load Dekker barrier pairs with wakeup_n_idle_cpus().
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
#ifndef ARCH_LOONGARCH
  extern char userret[];
#else
  extern void usertrapret(struct proc *);
#endif
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (__atomic_load_n(&first, __ATOMIC_ACQUIRE)) {
    // ensure other cores see first=0.
    __atomic_store_n(&first, 0, __ATOMIC_RELEASE);

    // Bootstrap PID 1 directly from the in-memory initramfs archive.
    p->trapframe->a0 = kexec("/boot/init", (char *[]){ "/init", 0 }, 0);
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  if(killed(p))
    kexit(-1);

  // return to user space, mimicing usertrap()'s return.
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
  p->chan = chan;
  p->state = SLEEPING;
  release(lk);

  sched();

  // Tidy up.
  p->chan = 0;

  // Reacquire original lock.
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

// Wake up all processes sleeping on channel chan.
// Caller should hold the condition lock.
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

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if(pid <= 0)
    return -1;

  for(p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->state != UNUSED && p->pid == pid){
      // init is the system supervisor; letting a user kill it would
      // reach kexit() and panic("init exiting").
      if(p == initproc){
        release(&p->lock);
        return -1;
      }
      __atomic_store_n(&p->killed, 1, __ATOMIC_RELEASE);
      int ipc_blocked = (p->state == BLOCKED_SEND ||
                         p->state == BLOCKED_RECV ||
                         p->state == BLOCKED_REPLY);
      int woke_sleep = 0;
      if(p->state == SLEEPING || p->state == FROZEN){
        // Wake process from sleep() or abort FROZEN pre-start child via forkret().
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

// Return the PID of a live process whose name matches `name`, or -1 if none.
int
kfindpid(const char *name)
{
  struct proc *p;

  for(p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->state != UNUSED && p->state != USED && p->state != FROZEN &&
       p->state != ZOMBIE &&
       strncmp(p->name, name, sizeof(p->name)) == 0){
      int pid = p->pid;
      release(&p->lock);
      return pid;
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
