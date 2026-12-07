#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "loongarch.h"
#include "spinlock.h"
#include "defs.h"

static struct spinlock apic_lock;
static uint64 apic_enabled_mask;

void
apicinit(void)
{
  initlock(&apic_lock, "apic");
  // External IRQs (UART0_IRQ, VIRTIO0_IRQ) are enabled on demand by their
  // owning user-space drivers via irq_bind() + irq_enable().
  apic_enabled_mask = 0;

  *(volatile uint64*)(LS7A_INT_MASK_REG) = ~apic_enabled_mask;

  *(volatile uint64*)(LS7A_INT_EDGE_REG) = (0x1UL << UART0_IRQ);

  *(volatile uint8*)(LS7A_INT_HTMSI_VEC_REG + UART0_IRQ) = UART0_IRQ;
  *(volatile uint8*)(LS7A_INT_HTMSI_VEC_REG + VIRTIO0_IRQ) = VIRTIO0_IRQ;

  *(volatile uint64*)(LS7A_INT_POL_REG) = 0x0UL;
}

void
apic_enable_irq(int irq)
{
  if(irq <= 0 || irq >= 64)
    return;

  acquire(&apic_lock);
  *(volatile uint8*)(LS7A_INT_HTMSI_VEC_REG + irq) = (uint8)irq;
  apic_enabled_mask |= (1UL << irq);
  *(volatile uint64*)(LS7A_INT_MASK_REG) = ~apic_enabled_mask;
  release(&apic_lock);
}

void
apic_disable_irq(int irq)
{
  if(irq <= 0 || irq >= 64)
    return;

  acquire(&apic_lock);
  apic_enabled_mask &= ~(1UL << irq);
  *(volatile uint64*)(LS7A_INT_MASK_REG) = ~apic_enabled_mask;
  release(&apic_lock);
}

void
apic_complete(uint64 irq)
{
  *(volatile uint64*)(LS7A_INT_CLEAR_REG) = (irq);
}
