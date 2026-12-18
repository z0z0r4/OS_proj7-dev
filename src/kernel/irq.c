#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "irq.h"
#include "defs.h"

//
// User-space interrupt routing subsystem.
//
// Orthogonal API & responsibilities:
//   - irq_bind / irq_unbind : Manage routing (irq -> endpoint + bit) only;
//                             irq_bind starts disabled and never touches PLIC.
//   - irq_enable / irq_disable : Explicitly enable or disable the interrupt
//                                line at the controller (plic_enable_irq /
//                                plic_disable_irq) while keeping the route.
//   - irq_ack : Pure EOI / completion for a delivered interrupt instance
//               (clears pending_ack state and calls plic_complete_on_hart).
//
// Lock ordering:
//   irq_lock -> irq_auth_lock (leaf, for delegated-IRQ authority checks)
//   irq_lock -> ep->lock (inside ipc_ep_*) / plic_lock (inside plic_*)
//

struct irq_route {
  int active;                       // 1 when bound to an endpoint
  int irq_enabled;                  // 1 when enabled via irq_enable()
  int pending_ack;                  // 1 while awaiting user irq_ack()
  int claimed_hart;                 // Hart ID that executed plic_claim(), or -1
  uint64 bit;                       // Notification bit to OR into endpoint
  struct ipc_endpoint *ep;
  uint64 ep_gen;                    // Endpoint generation (prevents ABA on auto-unbind)
};

static struct spinlock irq_lock;
static struct irq_route irq_routes[NIRQ];

// IRQ authority (Patch 1A Stage 1):
//   - A delegated IRQ (currently only UART0_IRQ) may be granted to at most
//     one service process at a time.
//   - The global owner table is the single source of truth; deliberately no
//     per-process bitmap duplicates the same relationship.
//   - irq_auth_pid is a generation tag so a stale owner pointer can never
//     authorize a different process that reuses the same proc slot.
//   - irq_auth_lock is a leaf lock: callers may hold p->lock (grant from
//     kfork_service, release from freeproc) or irq_lock (Stage 2 permission
//     gates), but nothing is acquired while holding it.
_Static_assert(UART0_IRQ < NIRQ, "UART0_IRQ must fit in the IRQ tables");
_Static_assert(VIRTIO0_IRQ < NIRQ, "VIRTIO0_IRQ must fit in the IRQ tables");
_Static_assert(UART0_IRQ != VIRTIO0_IRQ, "UART0_IRQ and VIRTIO0_IRQ must be distinct");

static struct spinlock irq_auth_lock;
static struct proc *irq_auth_owner[NIRQ];
static int irq_auth_pid[NIRQ];

static int
irq_delegatable(int irq)
{
  return irq == UART0_IRQ || irq == VIRTIO0_IRQ;
}

void
irqinit(void)
{
  initlock(&irq_lock, "irq_route");
  initlock(&irq_auth_lock, "irq_auth");
  for(int i = 0; i < NIRQ; i++){
    irq_routes[i].active = 0;
    irq_routes[i].irq_enabled = 0;
    irq_routes[i].pending_ack = 0;
    irq_routes[i].claimed_hart = -1;
    irq_routes[i].bit = 0;
    irq_routes[i].ep = 0;
    irq_routes[i].ep_gen = 0;
    irq_auth_owner[i] = 0;
    irq_auth_pid[i] = 0;
  }
}

// Return 1 if irq currently has an active user-space route.
// Advisory only: route registration itself stays authoritative in
// sys_irq_bind(), which rejects an already-active route with EIPC_BUSY.
int
irq_route_bound(int irq)
{
  if(irq < 0 || irq >= NIRQ)
    return 0;
  acquire(&irq_lock);
  int bound = irq_routes[irq].active;
  release(&irq_lock);
  return bound;
}

// Grant exclusive management authority for a delegatable IRQ to service p.
// The caller must hold p->lock (p->flags is protected by it) or otherwise
// guarantee p's role cannot change concurrently; do_fork() calls this with
// the not-yet-RUNNABLE child's lock held. Returns 0 on success, -1 if the
// IRQ is not delegatable, p is not a service process, or another process
// owns it.
int
irq_authority_grant(struct proc *p, int irq)
{
  if(p == 0 || irq < 0 || irq >= NIRQ)
    return -1;
  if((p->flags & PFLAG_SERVICE) == 0 || !irq_delegatable(irq))
    return -1;

  acquire(&irq_auth_lock);
  if(irq_auth_owner[irq] != 0){
    release(&irq_auth_lock);
    return -1;
  }
  irq_auth_owner[irq] = p;
  irq_auth_pid[irq] = __atomic_load_n(&p->pid, __ATOMIC_ACQUIRE);
  release(&irq_auth_lock);
  return 0;
}

int
irq_grant_pid(int pid, int irq)
{
  if(pid <= 0 || irq < 0 || irq >= NIRQ)
    return -1;
  if(!irq_delegatable(irq) || irq_route_bound(irq))
    return -1;

  for(struct proc *p = proc; p < &proc[NPROC]; p++){
    acquire(&p->lock);
    if(p->state != UNUSED && p->state != ZOMBIE && p->pid == pid){
      int rc = irq_authority_grant(p, irq);
      release(&p->lock);
      return rc;
    }
    release(&p->lock);
  }
  return -1;
}

// Drop every IRQ authority held by p. Idempotent and safe for processes
// that never held one; only entries owned by p are cleared, so one service
// exiting can never revoke another service's authority.
void
irq_authority_release(struct proc *p)
{
  if(p == 0)
    return;
  acquire(&irq_auth_lock);
  for(int i = 0; i < NIRQ; i++){
    if(irq_auth_owner[i] == p){
      irq_auth_owner[i] = 0;
      irq_auth_pid[i] = 0;
    }
  }
  release(&irq_auth_lock);
}

// Return 1 if p may manage irq (and thus receive its notifications).
// Default-deny for all hardware IRQs (irq > 0): only a service explicitly
// granted exclusive authority via irq_grant() may bind/control a hardware IRQ.
// Virtual IRQ_TIMER (0) never touches hardware IRQ controllers and keeps
// CAP_R-only semantics for user-space timer notifications.
int
proc_irq_authorized(struct proc *p, int irq)
{
  if(p == 0 || irq < 0 || irq >= NIRQ)
    return 0;
  if(irq == IRQ_TIMER)
    return 1;
  if(!irq_delegatable(irq))
    return 0;

  acquire(&irq_auth_lock);
  int ok = (irq_auth_owner[irq] == p &&
            irq_auth_pid[irq] == __atomic_load_n(&p->pid, __ATOMIC_ACQUIRE));
  release(&irq_auth_lock);
  return ok;
}

// Disable hardware delivery on a bound route (completing any claimed IRQ
// first while enabled, as required by the RISC-V PLIC spec).
// Caller must hold irq_lock.
static void
irq_disable_locked(int irq)
{
  if(irq > 0){
    if(irq_routes[irq].pending_ack && irq_routes[irq].claimed_hart >= 0)
      hal_irq_complete_on_hart(irq_routes[irq].claimed_hart, irq, 0);
    if(irq_routes[irq].irq_enabled)
      hal_irq_disable(irq);
  }
  irq_routes[irq].irq_enabled = 0;
  irq_routes[irq].pending_ack = 0;
  irq_routes[irq].claimed_hart = -1;
}

// Tear down a bound route completely (disable hardware + detach endpoint).
// Caller must hold irq_lock.
static void
irq_teardown_locked(int irq)
{
  struct ipc_endpoint *ep = irq_routes[irq].ep;
  uint64 ep_gen = irq_routes[irq].ep_gen;

  irq_disable_locked(irq);

  irq_routes[irq].active = 0;
  irq_routes[irq].bit = 0;
  irq_routes[irq].ep = 0;
  irq_routes[irq].ep_gen = 0;

  if(ep)
    ipc_ep_detach_ksource(ep, ep_gen);
}

// Called from kexit() with no locks held. Revokes p's delegated IRQ authority
// and tears down any remaining active route for those IRQs as a safety net so
// a restarted service can cleanly re-bind.
void
irq_proc_exit(struct proc *p)
{
  if(p == 0)
    return;

  acquire(&irq_lock);
  acquire(&irq_auth_lock);
  uint64 owned_mask = 0;
  for(int i = 0; i < NIRQ; i++){
    if(irq_auth_owner[i] == p){
      irq_auth_owner[i] = 0;
      irq_auth_pid[i] = 0;
      owned_mask |= (1ULL << i);
    }
  }
  release(&irq_auth_lock);

  for(int i = 0; i < NIRQ; i++){
    if((owned_mask & (1ULL << i)) && irq_routes[i].active)
      irq_teardown_locked(i);
  }
  release(&irq_lock);
}

// Validate irq range, caller CAP_R on cap, route ownership, and (for a
// delegated IRQ such as UART0) IRQ authority under irq_lock.
// On EIPC_OK, returns with irq_lock HELD!
static int
irq_lookup_owned_locked(int irq, int cap)
{
  if(irq < 0 || irq >= NIRQ)
    return EIPC_INVAL;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  int rc = ipc_cap_resolve(myproc(), cap, CAP_R, &ep, &ep_gen, 0);
  if(rc < 0)
    return rc;

  acquire(&irq_lock);
  if(!irq_routes[irq].active){
    release(&irq_lock);
    return EIPC_INVAL;
  }
  if(irq_routes[irq].ep != ep || irq_routes[irq].ep_gen != ep_gen){
    release(&irq_lock);
    return EIPC_PERM;
  }
  // Delegated IRQs additionally require the service-pool authority; holding
  // an inherited CAP_R on the route endpoint is not sufficient. Non-delegated
  // IRQs keep the pre-existing CAP_R-only semantics.
  if(!proc_irq_authorized(myproc(), irq)){
    release(&irq_lock);
    return EIPC_PERM;
  }
  return EIPC_OK;
}

// Called when an IPC endpoint loses its last CAP_R receiver.
void
irq_unbind_ep(struct ipc_endpoint *ep, uint64 ep_gen)
{
  acquire(&irq_lock);
  for(int irq = 0; irq < NIRQ; irq++){
    if(irq_routes[irq].active &&
       irq_routes[irq].ep == ep &&
       irq_routes[irq].ep_gen == ep_gen){
      irq_teardown_locked(irq);
    }
  }
  release(&irq_lock);
}

// Called from trap.c (clockintr / devintr) in interrupt context.
// Returns 1 if the IRQ is owned by a user-space route, 0 otherwise.
int
irq_dispatch(int irq)
{
  if(irq < 0 || irq >= NIRQ)
    return 0;

  acquire(&irq_lock);
  if(!irq_routes[irq].active || irq_routes[irq].ep == 0){
    release(&irq_lock);
    return 0;
  }

  if(irq == IRQ_TIMER){
    if(!irq_routes[irq].irq_enabled || irq_routes[irq].pending_ack){
      release(&irq_lock);
      return 1;
    }
    irq_routes[irq].pending_ack = 1;
    irq_routes[irq].claimed_hart = -1;
    ipc_ep_notify(irq_routes[irq].ep, irq_routes[irq].bit);
    release(&irq_lock);
    return 1;
  }

  // External hardware IRQ: devintr() has already claimed it on cpuid().
  if(!irq_routes[irq].irq_enabled){
    // Spurious delivery while disabled: complete immediately and do not notify.
    hal_irq_complete_on_hart(cpuid(), irq, 0);
    release(&irq_lock);
    return 1;
  }

  hal_irq_mask_pending(irq);
  irq_routes[irq].pending_ack = 1;
  irq_routes[irq].claimed_hart = cpuid();
  ipc_ep_notify(irq_routes[irq].ep, irq_routes[irq].bit);
  release(&irq_lock);
  return 1;
}

uint64
sys_irq_bind(void)
{
  int irq, cap;
  uint64 bit;
  argint(0, &irq);
  argint(1, &cap);
  argaddr(2, &bit);

  if(irq < 0 || irq >= NIRQ || bit == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  int rc = ipc_cap_resolve(p, cap, CAP_R, &ep, &ep_gen, 0);
  if(rc < 0)
    return rc;

  acquire(&irq_lock);
  if(irq_routes[irq].active){
    if(ipc_ep_epoch_alive(irq_routes[irq].ep, irq_routes[irq].ep_gen)){
      release(&irq_lock);
      return EIPC_BUSY;
    }
    // Reap zombie route whose receiver already closed CAP_R / exited before
    // its delayed irq_unbind_ep() acquired irq_lock.
    irq_teardown_locked(irq);
  }

  // Authority gate for delegated IRQs (currently UART0_IRQ). Existing route
  // conflicts deliberately win with EIPC_BUSY above; only an unbound IRQ can
  // reach this check and fail with EIPC_PERM. Non-delegated IRQs (IRQ_TIMER,
  // generic test IRQs) keep the pre-existing CAP_R-only behavior.
  if(!proc_irq_authorized(p, irq)){
    release(&irq_lock);
    return EIPC_PERM;
  }

  rc = ipc_ep_attach_ksource(ep, ep_gen);
  if(rc < 0){
    release(&irq_lock);
    return rc;
  }

  // Pure routing registration: starts disabled and does not touch PLIC.
  irq_routes[irq].active = 1;
  irq_routes[irq].irq_enabled = 0;
  irq_routes[irq].pending_ack = 0;
  irq_routes[irq].claimed_hart = -1;
  irq_routes[irq].bit = bit;
  irq_routes[irq].ep = ep;
  irq_routes[irq].ep_gen = ep_gen;

  release(&irq_lock);
  return EIPC_OK;
}

uint64
sys_irq_unbind(void)
{
  int irq, cap;
  argint(0, &irq);
  argint(1, &cap);

  int rc = irq_lookup_owned_locked(irq, cap);
  if(rc < 0)
    return rc;

  irq_teardown_locked(irq);
  release(&irq_lock);
  return EIPC_OK;
}

uint64
sys_irq_enable(void)
{
  int irq, cap;
  argint(0, &irq);
  argint(1, &cap);

  int rc = irq_lookup_owned_locked(irq, cap);
  if(rc < 0)
    return rc;

  if(!irq_routes[irq].irq_enabled){
    irq_routes[irq].irq_enabled = 1;
    irq_routes[irq].pending_ack = 0;
    irq_routes[irq].claimed_hart = -1;
    if(irq > 0)
      hal_irq_enable(irq);
  }

  release(&irq_lock);
  return EIPC_OK;
}

uint64
sys_irq_disable(void)
{
  int irq, cap;
  argint(0, &irq);
  argint(1, &cap);

  int rc = irq_lookup_owned_locked(irq, cap);
  if(rc < 0)
    return rc;

  if(irq_routes[irq].irq_enabled)
    irq_disable_locked(irq);

  release(&irq_lock);
  return EIPC_OK;
}

uint64
sys_irq_ack(void)
{
  int irq, cap;
  argint(0, &irq);
  argint(1, &cap);

  int rc = irq_lookup_owned_locked(irq, cap);
  if(rc < 0)
    return rc;

  if(!irq_routes[irq].irq_enabled){
    release(&irq_lock);
    return EIPC_INVAL;
  }

  if(irq_routes[irq].pending_ack){
    if(irq > 0 && irq_routes[irq].claimed_hart >= 0)
      hal_irq_complete_on_hart(irq_routes[irq].claimed_hart, irq, 1);
    irq_routes[irq].pending_ack = 0;
    irq_routes[irq].claimed_hart = -1;
  }

  release(&irq_lock);
  return EIPC_OK;
}

// Return 1 if process p holds CAP_R on the endpoint currently bound to irq
// and, for a delegated IRQ, also holds its exclusive authority. An ordinary
// fork child that merely inherited a CAP_R is therefore not the UART owner.
// Non-delegated IRQs keep the pre-existing CAP_R-only rule.
int
irq_is_owner(int irq, struct proc *p)
{
  if(p == 0 || irq < 0 || irq >= NIRQ)
    return 0;

  if(!proc_irq_authorized(p, irq))
    return 0;

  acquire(&irq_lock);
  if(!irq_routes[irq].active || irq_routes[irq].ep == 0){
    release(&irq_lock);
    return 0;
  }
  struct ipc_endpoint *ep = irq_routes[irq].ep;
  uint64 ep_gen = irq_routes[irq].ep_gen;
  release(&irq_lock);

  for(int i = 0; i < NOIPC; i++){
    struct ipc_endpoint *cap_ep = 0;
    uint64 cap_gen = 0;
    if(ipc_cap_resolve(p, i, CAP_R, &cap_ep, &cap_gen, 0) == EIPC_OK &&
       cap_ep == ep && cap_gen == ep_gen)
      return 1;
  }
  return 0;
}
