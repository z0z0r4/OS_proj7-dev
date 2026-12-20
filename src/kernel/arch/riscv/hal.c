// SPDX-License-Identifier: BSD-2-Clause
#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "defs.h"
#include "devdrv.h"

void
hal_intr_init(void)
{
  plicinit();
}

void
hal_intr_inithart(void)
{
  plicinithart();
}

uint64
hal_irq_claim(void)
{
  return (uint64)plic_claim();
}

void
hal_irq_complete(uint64 irq)
{
  plic_complete((int)irq);
}

void
hal_irq_enable(int irq)
{
  plic_enable_irq(irq);
}

void
hal_irq_disable(int irq)
{
  plic_disable_irq(irq);
}

void
hal_irq_mask_pending(int irq)
{
  // RISC-V PLIC claim() already suppresses further delivery of this IRQ
  // until plic_complete_on_hart() is called.
  (void)irq;
}

void
hal_irq_complete_on_hart(int hart, int irq, int reenable)
{
  (void)reenable;
  plic_complete_on_hart(hart, irq);
}

void
hal_send_ipi(int cpu)
{
  if(cpu < 0 || cpu >= NCPU)
    return;
  __sync_synchronize();
  *(volatile uint32*)CLINT_MSIP(cpu) = 1;
}

void
hal_boot_secondary(void)
{
  // QEMU RISC-V virt boots all harts directly into _entry.
}

static int
range_within(uint64 pa, uint64 size, uint64 base, uint64 limit)
{
  return pa >= base && pa <= limit && size <= limit - pa;
}

int
hal_dev_mmio_allowed(uint64 pa, uint64 size)
{
  if(size == 0 || pa + size < pa)
    return 0;
  // Whitelist user-mappable MMIO devices on RISC-V QEMU virt:
  // UART0 and VIRTIO0 only; explicitly exclude RAM, CLINT, and PLIC.
  if(range_within(pa, size, UART0, UART0 + PGSIZE))
    return 1;
  if(range_within(pa, size, VIRTIO0, VIRTIO0 + PGSIZE))
    return 1;
  return 0;
}

uint64
hal_early_uart_base(void)
{
  return UART0;
}

int
hal_dev_info(int dev_id, struct dev_info *out)
{
  if(out == 0)
    return -1;
  memset(out, 0, sizeof(*out));
  if(dev_id == DEV_ID_UART0){
    out->pa = UART0;
    out->size = 8;
    out->irq = UART0_IRQ;
    out->bus_type = DEV_BUS_MMIO;
    out->instance = 0;
    return 0;
  }
  if(dev_id == DEV_ID_BLK0){
    out->pa = VIRTIO0;
    out->size = PGSIZE;
    out->irq = VIRTIO0_IRQ;
    out->bus_type = DEV_BUS_MMIO;
    out->instance = 0;
    return 0;
  }
  return -1;
}

uint64
hal_kva_to_bus_pa(void *kva)
{
  return (uint64)kva;
}

// Deterministically halt DMA on platform DMA-capable devices before returning
// pinned physical pages to kalloc(). Returns 0 if hardware DMA is confirmed
// quiesced, or -1 if quiescence cannot be verified (caller must quarantine).
int
hal_dev_quiesce_dma(void)
{
  volatile uint32 *magic = (volatile uint32 *)(VIRTIO0 + 0x000);
  volatile uint32 *status = (volatile uint32 *)(VIRTIO0 + 0x070);
  if(*magic != 0x74726976U)
    return 0;
  *status = 0;
  __sync_synchronize();
  return (*status == 0) ? 0 : -1;
}
