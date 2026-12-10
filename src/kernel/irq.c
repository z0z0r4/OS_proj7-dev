#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "irq.h"
#include "defs.h"

//
// Capability-based user-space interrupt routing subsystem.
//
// Orthogonal API & responsibilities:
//   - irq_cap_create : Mint an exclusive CAP_TYPE_IRQ capability for an IRQ
//                      line (initproc-only for delegatable hardware IRQs;
//                      open for virtual IRQ_TIMER when unclaimed). Closing the
//                      last reference to the IRQ capability automatically
//                      disables the interrupt line, tears down any bound route,
//                      and releases exclusive ownership of the IRQ.
//   - irq_bind / irq_unbind : Bind or unbind (irq_cap -> endpoint + bit);
//                             irq_bind starts disabled and never unmasks the
//                             hardware interrupt controller.
//   - irq_enable / irq_disable : Explicitly unmask or mask the interrupt line
//                                at the hardware controller while keeping the
//                                endpoint route intact.
//   - irq_ack : Complete a delivered interrupt instance (clears pending_ack
//               state and completes EOI on the claiming hart).
//
// Lock ordering:
//   irq_lock -> ep->lock (inside ipc_ep_*) / controller lock (inside hal_irq_*)
//

_Static_assert(NIRQ <= 256, "NIRQ must fit in ipc_cap.irq (uint8)");
_Static_assert(UART0_IRQ < NIRQ, "UART0_IRQ must fit in the IRQ tables");
_Static_assert(VIRTIO0_IRQ < NIRQ, "VIRTIO0_IRQ must fit in the IRQ tables");
_Static_assert(UART0_IRQ != VIRTIO0_IRQ, "UART0_IRQ and VIRTIO0_IRQ must be distinct");

struct irq_route {
  int cap_refs;                     // Live CAP_TYPE_IRQ capability references
  uint64 cap_gen;                   // Monotonic IRQ capability generation tag
  int active;                       // 1 when bound to an endpoint
  int irq_enabled;                  // 1 when enabled via irq_enable()
  int pending_ack;                  // 1 while awaiting user irq_ack()
  int claimed_hart;                 // Hart ID that claimed this IRQ, or -1
  uint64 bit;                       // Notification bit to OR into endpoint
  struct ipc_endpoint *ep;
  uint64 ep_gen;                    // Endpoint generation (prevents ABA on ep close)
};

static struct spinlock irq_lock;
static struct irq_route irq_routes[NIRQ];
extern struct proc *initproc;

static int
irq_delegatable(int irq)
{
  return irq == UART0_IRQ || irq == VIRTIO0_IRQ;
}

void
irqinit(void)
{
  initlock(&irq_lock, "irq_route");
  for(int i = 0; i < NIRQ; i++){
    irq_routes[i].cap_refs = 0;
    irq_routes[i].cap_gen = 0;
    irq_routes[i].active = 0;
    irq_routes[i].irq_enabled = 0;
    irq_routes[i].pending_ack = 0;
    irq_routes[i].claimed_hart = -1;
    irq_routes[i].bit = 0;
    irq_routes[i].ep = 0;
    irq_routes[i].ep_gen = 0;
  }
}

// Mask hardware controller delivery and clear in-flight ACK tracking.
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

  irq_disable_locked(irq);

  irq_routes[irq].active = 0;
  irq_routes[irq].bit = 0;
  irq_routes[irq].ep = 0;
  irq_routes[irq].ep_gen = 0;

  if(ep)
    ipc_ep_detach_source(ep);
}

// Increment reference count on an active IRQ capability across fork().
void
irq_cap_dup(int irq, uint64 gen)
{
  if(irq < 0 || irq >= NIRQ)
    panic("irq_cap_dup: bad irq");

  acquire(&irq_lock);
  if(irq_routes[irq].cap_refs <= 0 || irq_routes[irq].cap_gen != gen){
    release(&irq_lock);
    panic("irq_cap_dup: stale irq cap");
  }
  irq_routes[irq].cap_refs++;
  release(&irq_lock);
}

// Drop one IRQ capability reference on ipc_close() or process exit.
// When the last handle closes, any active route is disabled and detached,
// freeing the IRQ line for a restarted service even if init retains the EP.
void
irq_cap_release(int irq, uint64 gen)
{
  if(irq < 0 || irq >= NIRQ)
    return;

  acquire(&irq_lock);
  if(irq_routes[irq].cap_refs > 0 && irq_routes[irq].cap_gen == gen){
    irq_routes[irq].cap_refs--;
    if(irq_routes[irq].cap_refs == 0 && irq_routes[irq].active)
      irq_teardown_locked(irq);
  }
  release(&irq_lock);
}

// Called when an IPC endpoint loses its last CAP_R receiver while an IRQ
// capability is still open and bound to that endpoint.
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

// Validate caller's CAP_TYPE_IRQ handle and active route state under irq_lock.
// On EIPC_OK, returns with irq_lock HELD.
static int
irq_lookup_cap_locked(int irq_cap, int *irq_out)
{
  int irq = -1;
  uint64 gen = 0;
  int rc = ipc_cap_resolve_irq(myproc(), irq_cap, &irq, &gen);
  if(rc < 0)
    return rc;
  if(irq < 0 || irq >= NIRQ)
    return EIPC_INVAL;

  acquire(&irq_lock);
  if(irq_routes[irq].cap_refs <= 0 || irq_routes[irq].cap_gen != gen){
    release(&irq_lock);
    return EIPC_DEAD;
  }
  if(!irq_routes[irq].active){
    release(&irq_lock);
    return EIPC_INVAL;
  }
  *irq_out = irq;
  return EIPC_OK;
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
      return 0;
    }
    irq_routes[irq].pending_ack = 1;
    irq_routes[irq].claimed_hart = -1;
    ipc_ep_notify(irq_routes[irq].ep, irq_routes[irq].bit);
    release(&irq_lock);
    return 1;
  }

  // External device IRQ already claimed on this hart.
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
sys_irq_cap_create(void)
{
  int irq;
  argint(0, &irq);

  if(irq < 0 || irq >= NIRQ)
    return EIPC_INVAL;

  struct proc *p = myproc();
  // Default-deny for all hardware IRQs (irq > 0): only initproc may mint
  // capabilities for delegatable device IRQs. Virtual IRQ_TIMER (0) never
  // touches hardware interrupt controllers and may be claimed when free.
  if(irq != IRQ_TIMER){
    if(p != initproc || !irq_delegatable(irq))
      return EIPC_PERM;
  }

  acquire(&irq_lock);
  if(irq_routes[irq].cap_refs > 0 || irq_routes[irq].active){
    release(&irq_lock);
    return EIPC_BUSY;
  }
  uint64 gen = ++irq_routes[irq].cap_gen;
  if(gen == 0)
    gen = ++irq_routes[irq].cap_gen;
  irq_routes[irq].cap_refs = 1;
  release(&irq_lock);

  int slot = ipc_cap_install_irq(p, irq, gen);
  if(slot < 0){
    irq_cap_release(irq, gen);
    return slot;
  }
  return slot;
}

uint64
sys_irq_bind(void)
{
  int irq_cap, ep_cap;
  uint64 bit;
  argint(0, &irq_cap);
  argint(1, &ep_cap);
  argaddr(2, &bit);

  if(bit == 0)
    return EIPC_INVAL;

  struct proc *p = myproc();
  int irq = -1;
  uint64 irq_gen = 0;
  int rc = ipc_cap_resolve_irq(p, irq_cap, &irq, &irq_gen);
  if(rc < 0)
    return rc;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  rc = ipc_cap_resolve(p, ep_cap, CAP_R, &ep, &ep_gen, 0);
  if(rc < 0)
    return rc;

  acquire(&irq_lock);
  if(irq_routes[irq].cap_refs <= 0 || irq_routes[irq].cap_gen != irq_gen){
    release(&irq_lock);
    return EIPC_DEAD;
  }
  if(irq_routes[irq].active){
    release(&irq_lock);
    return EIPC_BUSY;
  }

  rc = ipc_ep_attach_source(ep, ep_gen);
  if(rc < 0){
    release(&irq_lock);
    return rc;
  }

  // Pure routing registration: starts disabled and does not unmask hardware.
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
  int irq_cap;
  argint(0, &irq_cap);

  int irq = -1;
  int rc = irq_lookup_cap_locked(irq_cap, &irq);
  if(rc < 0)
    return rc;

  irq_teardown_locked(irq);
  release(&irq_lock);
  return EIPC_OK;
}

uint64
sys_irq_enable(void)
{
  int irq_cap;
  argint(0, &irq_cap);

  int irq = -1;
  int rc = irq_lookup_cap_locked(irq_cap, &irq);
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
  int irq_cap;
  argint(0, &irq_cap);

  int irq = -1;
  int rc = irq_lookup_cap_locked(irq_cap, &irq);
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
  int irq_cap;
  argint(0, &irq_cap);

  int irq = -1;
  int rc = irq_lookup_cap_locked(irq_cap, &irq);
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
