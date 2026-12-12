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
//   - irq_bind / irq_unbind : init routes device IRQs to endpoint + bit.
//                             Binding starts disabled. IRQ_TIMER stays public.
//   - irq_enable / irq_disable : Explicitly enable or disable the interrupt
//                                line at the controller (plic_enable_irq /
//                                plic_disable_irq) while keeping the route.
//   - irq_ack : Pure EOI / completion for a delivered interrupt instance
//               (clears pending_ack state and calls plic_complete_on_hart).
//
// Lock ordering:
//   irq_lock -> ep->lock (inside ipc_ep_*) / controller lock (inside hal_irq_*)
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

extern struct proc *initproc;

_Static_assert(UART0_IRQ < NIRQ, "UART0_IRQ must fit in the IRQ tables");
_Static_assert(VIRTIO0_IRQ < NIRQ, "VIRTIO0_IRQ must fit in the IRQ tables");
_Static_assert(UART0_IRQ != VIRTIO0_IRQ, "UART0_IRQ and VIRTIO0_IRQ must be distinct");

static int
irq_is_hardware(int irq)
{
  return irq > IRQ_TIMER && irq < NIRQ;
}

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
    irq_routes[i].active = 0;
    irq_routes[i].irq_enabled = 0;
    irq_routes[i].pending_ack = 0;
    irq_routes[i].claimed_hart = -1;
    irq_routes[i].bit = 0;
    irq_routes[i].ep = 0;
    irq_routes[i].ep_gen = 0;
  }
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
    // A restarting driver may inherit a pending notification on the live EP.
    ipc_ep_clear_notify_bits(irq_routes[irq].ep, irq_routes[irq].bit);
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

// Check the requested rights and match the endpoint and its generation.
// On EIPC_OK returns with irq_lock held.
static int
irq_lookup_locked(int irq, int cap, uint32 rights)
{
  if(irq < 0 || irq >= NIRQ)
    return EIPC_INVAL;

  struct ipc_endpoint *ep = 0;
  uint64 ep_gen = 0;
  int rc = ipc_cap_resolve(myproc(), cap, rights, &ep, &ep_gen, 0);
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
  // Invalid slots fail first. A route conflict takes precedence over EIPC_PERM.
  uint32 rights = irq == IRQ_TIMER ? CAP_R : CAP_W;
  int rc = ipc_cap_resolve(p, cap, rights, &ep, &ep_gen, 0);
  if(rc == EIPC_INVAL)
    return rc;

  acquire(&irq_lock);
  if(irq_routes[irq].active){
    release(&irq_lock);
    return EIPC_BUSY;
  }

  if(rc < 0 || (irq != IRQ_TIMER && (p != initproc || !irq_delegatable(irq)))){
    release(&irq_lock);
    return EIPC_PERM;
  }

  rc = ipc_ep_attach_source(ep, ep_gen);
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

  if(irq_is_hardware(irq) && myproc() != initproc)
    return EIPC_PERM;
  int rc = irq_lookup_locked(irq, cap, irq == IRQ_TIMER ? CAP_R : CAP_W);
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

  if(irq_is_hardware(irq) && !(myproc()->flags & PFLAG_SERVICE))
    return EIPC_PERM;
  int rc = irq_lookup_locked(irq, cap, CAP_R);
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

  if(irq_is_hardware(irq) && !(myproc()->flags & PFLAG_SERVICE))
    return EIPC_PERM;
  int rc = irq_lookup_locked(irq, cap, CAP_R);
  if(rc < 0)
    return rc;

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

  if(irq_is_hardware(irq) && !(myproc()->flags & PFLAG_SERVICE))
    return EIPC_PERM;
  int rc = irq_lookup_locked(irq, cap, CAP_R);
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
