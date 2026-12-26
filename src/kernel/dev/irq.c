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

// IRQ authority:
//   - Delegatable hardware IRQs (UART0_IRQ, VIRTIO0_IRQ) are assigned
//     exclusively pre-start to at most one driver process via
//     SYS_proc_set_priv (p->priv.irq_mask, guarded by proc.c::claimed_irqs).
_Static_assert(UART0_IRQ < NIRQ, "UART0_IRQ must fit in the IRQ tables");
_Static_assert(VIRTIO0_IRQ < NIRQ, "VIRTIO0_IRQ must fit in the IRQ tables");
_Static_assert(UART0_IRQ != VIRTIO0_IRQ, "UART0_IRQ and VIRTIO0_IRQ must be distinct");

int
irq_delegatable(int irq)
{
  return irq > 0 && irq < NIRQ && (irq == UART0_IRQ || irq == VIRTIO0_IRQ);
}

void
irqinit(void)
{
  initlock(&irq_lock, "irq_route");
  for(int i = 0; i < NIRQ; i++){
    irq_routes[i].active = 0;
    irq_routes[i].irq_enabled = 0;
    irq_routes[i].pending_ack = 0;
    irq_routes[i].claimed_hart = -1;
    irq_routes[i].bit = 0;
    irq_routes[i].ep = 0;
    irq_routes[i].ep_gen = 0;
  }
}

// Return 1 if irq currently has an active user-space route.
// Advisory only: route registration itself stays authoritative in
// sys_irq_bind(), which rejects an already-active route with EIPC_BUSY.
int
irq_route_bound(int irq)
{
  if(irq <= 0 || irq >= NIRQ)
    return 0;
  acquire(&irq_lock);
  int bound = irq_routes[irq].active;
  release(&irq_lock);
  return bound;
}

// Return 1 if p may manage irq (and thus receive its notifications).
// Default-deny for all external hardware IRQs (1..NIRQ-1): only a driver
// explicitly granted exclusive authority in p->priv.irq_mask may bind/control
// a hardware IRQ.
int
proc_irq_authorized(struct proc *p, int irq)
{
  return p != 0 && irq > 0 && irq < NIRQ && irq_delegatable(irq) &&
         ((p->priv.irq_mask & (1ULL << irq)) != 0);
}

// Disable hardware delivery on a bound route before completing any claimed
// instance so no other hart can immediately re-claim a level-triggered IRQ.
// Caller must hold irq_lock.
static void
irq_disable_locked(int irq)
{
  if(irq_routes[irq].irq_enabled)
    hal_irq_disable(irq);
  if(irq_routes[irq].pending_ack && irq_routes[irq].claimed_hart >= 0)
    hal_irq_complete_on_hart(irq_routes[irq].claimed_hart, irq, 0);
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

// Called from kexit() / kproc_abort() with no locks held before priv_release.
// Tears down any remaining active route for p's delegated IRQs so a restarted
// driver can cleanly re-bind.
void
irq_proc_exit(struct proc *p)
{
  if(p == 0 || p->priv.irq_mask == 0)
    return;

  uint64 owned_mask = p->priv.irq_mask;
  acquire(&irq_lock);
  for(int i = 1; i < NIRQ; i++){
    if((owned_mask & (1ULL << i)) && irq_routes[i].active)
      irq_teardown_locked(i);
  }
  release(&irq_lock);
}

// Validate irq range, caller CAP_R on cap, route ownership, and exclusive
// delegated IRQ authority under irq_lock.
// On EIPC_OK, returns with irq_lock HELD!
static int
irq_lookup_owned_locked(int irq, int cap)
{
  if(irq <= 0 || irq >= NIRQ)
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
  // External IRQs require exclusive authority in p->priv.irq_mask;
  // holding CAP_R on the route endpoint alone is never sufficient.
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
  for(int irq = 1; irq < NIRQ; irq++){
    if(irq_routes[irq].active &&
       irq_routes[irq].ep == ep &&
       irq_routes[irq].ep_gen == ep_gen){
      irq_teardown_locked(irq);
    }
  }
  release(&irq_lock);
}

// Called from trap.c (devintr) in external interrupt context.
// Returns 1 if the IRQ is owned by a user-space route, 0 otherwise.
int
irq_dispatch(int irq)
{
  if(irq <= 0 || irq >= NIRQ)
    return 0;

  acquire(&irq_lock);
  if(!irq_routes[irq].active || irq_routes[irq].ep == 0){
    release(&irq_lock);
    return 0;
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
  ipc_ep_notify(irq_routes[irq].ep, irq_routes[irq].ep_gen, irq_routes[irq].bit);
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

  if(irq <= 0 || irq >= NIRQ || bit == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  if(!proc_irq_authorized(p, irq))
    return EIPC_PERM;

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
    if(irq_routes[irq].claimed_hart >= 0)
      hal_irq_complete_on_hart(irq_routes[irq].claimed_hart, irq, 1);
    irq_routes[irq].pending_ack = 0;
    irq_routes[irq].claimed_hart = -1;
  }

  release(&irq_lock);
  return EIPC_OK;
}
