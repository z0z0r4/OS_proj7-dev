#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "defs.h"

//
// the riscv Platform Level Interrupt Controller (PLIC).
//

static struct spinlock plic_lock;
static uint64 plic_enabled_mask;
static uint32 plic_booted_harts;

static void
plic_sync_hart_locked(int hart)
{
  volatile uint32 *senable = (volatile uint32 *)PLIC_SENABLE(hart);
  senable[0] = (uint32)(plic_enabled_mask & 0xffffffffULL);
  senable[1] = (uint32)(plic_enabled_mask >> 32);
}

void
plicinit(void)
{
  initlock(&plic_lock, "plic");
  plic_booted_harts = 0;
  // External IRQs (UART0_IRQ, VIRTIO0_IRQ) are enabled on demand by their
  // owning user-space drivers via irq_bind() + irq_enable().
  plic_enabled_mask = 0;
}

void
plicinithart(void)
{
  int hart = cpuid();

  acquire(&plic_lock);
  plic_booted_harts |= (1U << hart);
  plic_sync_hart_locked(hart);
  release(&plic_lock);

  // set this hart's S-mode priority threshold to 0.
  *(volatile uint32 *)PLIC_SPRIORITY(hart) = 0;
}

void
plic_enable_irq(int irq)
{
  if(irq <= 0 || irq >= 64)
    return;

  acquire(&plic_lock);
  *(volatile uint32 *)(PLIC + irq*4) = 1;
  plic_enabled_mask |= (1ULL << irq);
  for(int h = 0; h < NCPU; h++){
    if(plic_booted_harts & (1U << h))
      plic_sync_hart_locked(h);
  }
  release(&plic_lock);
}

void
plic_disable_irq(int irq)
{
  if(irq <= 0 || irq >= 64)
    return;

  acquire(&plic_lock);
  // Zero priority first so no hart can claim this IRQ while SENABLE is cleared.
  *(volatile uint32 *)(PLIC + irq*4) = 0;
  io_fence();
  plic_enabled_mask &= ~(1ULL << irq);
  for(int h = 0; h < NCPU; h++){
    if(plic_booted_harts & (1U << h))
      plic_sync_hart_locked(h);
  }
  release(&plic_lock);
}

// ask the PLIC what interrupt we should serve.
int
plic_claim(void)
{
  int hart = cpuid();
  int irq = *(volatile uint32 *)PLIC_SCLAIM(hart);
  return irq;
}

// tell the PLIC we've served this IRQ on the specific hart that claimed it.
void
plic_complete_on_hart(int hart, int irq)
{
  if(hart < 0 || hart >= NCPU || irq <= 0 || irq >= 64)
    return;

  acquire(&plic_lock);
  uint64 bit = 1ULL << irq;
  if((plic_enabled_mask & bit) == 0){
    // PLIC silently drops SCLAIM completions when SENABLE is 0. Keep priority
    // at 0 (never claimable at threshold 0) while briefly enabling SENABLE on
    // the claiming hart so the gateway releases cleanly.
    *(volatile uint32 *)(PLIC + irq * 4) = 0;
    io_fence();
    volatile uint32 *senable = (volatile uint32 *)PLIC_SENABLE(hart);
    uint64 tmp = plic_enabled_mask | bit;
    senable[0] = (uint32)(tmp & 0xffffffffULL);
    senable[1] = (uint32)(tmp >> 32);
    io_fence();
    *(volatile uint32 *)PLIC_SCLAIM(hart) = irq;
    io_fence();
    plic_sync_hart_locked(hart);
  } else {
    *(volatile uint32 *)PLIC_SCLAIM(hart) = irq;
  }
  release(&plic_lock);
}

// tell the PLIC we've served this IRQ on the current hart.
void
plic_complete(int irq)
{
  plic_complete_on_hart(cpuid(), irq);
}
