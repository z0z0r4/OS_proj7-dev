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
  apicinit();
  extioiinit();
}

void
hal_intr_inithart(void)
{
}

uint64
hal_irq_claim(void)
{
  // EXTIOI reports pending interrupts as a bitmask.
  return extioi_claim();
}

void
hal_irq_complete(uint64 irq)
{
  // Clear latched interrupts at both the LS7A PCH-PIC (required for
  // edge-triggered UART0_IRQ as well as virtio-pci) and EXTIOI.
  apic_complete(irq);
  extioi_complete(irq);
}

void
hal_irq_enable(int irq)
{
  apic_enable_irq(irq);
  extioi_enable_irq(irq);
}

void
hal_irq_disable(int irq)
{
  extioi_disable_irq(irq);
  apic_disable_irq(irq);
}

void
hal_irq_mask_pending(int irq)
{
  if(irq <= 0 || irq >= 64)
    return;
  // Unlike RISC-V PLIC, EXTIOI claim does not mask level-triggered IRQs.
  // Mask at the controllers and clear the latched EXTIOI ISR bit until the
  // user-space driver completes the IRQ via irq_ack().
  extioi_disable_irq(irq);
  apic_disable_irq(irq);
  extioi_complete(1UL << irq);
}

void
hal_irq_complete_on_hart(int hart, int irq, int reenable)
{
  if(irq <= 0 || irq >= 64)
    return;
  uint64 bit = 1UL << irq;
  apic_complete(bit);
  // EXTIOI COREISR is per-core; hal_irq_mask_pending() already cleared the
  // claiming hart's COREISR in irq_dispatch(), so only clear local COREISR.
  if(hart == cpuid())
    extioi_complete(bit);
  if(reenable){
    apic_enable_irq(irq);
    extioi_enable_irq(irq);
  }
}

static int la_ncpus = 1;

void
hal_send_ipi(int cpu)
{
  if(cpu < 0 || cpu >= la_ncpus)
    return;
  io_fence();
  iocsr_writel((1U << 31) | ((uint32)cpu << 16) | 0U,
               LOONGARCH_IOCSR_IPI_SEND);
}

#define FW_CFG_DATA       ((volatile uchar *)(FW_CFG_BASE + 0x00))
#define FW_CFG_CTL        ((volatile ushort *)(FW_CFG_BASE + 0x08))
#define FW_CFG_SIGNATURE  0x0000U
#define FW_CFG_NB_CPUS    0x0005U

static inline ushort
bswap16(ushort v)
{
  return (ushort)((v << 8) | (v >> 8));
}

static int
la_detect_ncpus(void)
{
  uchar sig[4];

  // Probe QEMU virt fw_cfg MMIO device for the active -smp CPU count so we
  // never send IOCSR mailbox/IPI writes to non-existent CPUs (which crashes
  // QEMU 8.2's loongarch_ipi controller with a NULL vCPU dereference).
  *FW_CFG_CTL = bswap16(FW_CFG_SIGNATURE);
  io_fence();
  for(int i = 0; i < 4; i++)
    sig[i] = *FW_CFG_DATA;
  if(sig[0] != 'Q' || sig[1] != 'E' || sig[2] != 'M' || sig[3] != 'U')
    return 1;

  *FW_CFG_CTL = bswap16(FW_CFG_NB_CPUS);
  io_fence();
  int lo = *FW_CFG_DATA;
  int hi = *FW_CFG_DATA;
  int ncpus = lo | (hi << 8);
  if(ncpus < 1)
    ncpus = 1;
  if(ncpus > NCPU)
    ncpus = NCPU;
  return ncpus;
}

void
hal_boot_secondary(void)
{
  extern void _entry(void);
  uint64 entry_pa = (uint64)_entry & ~DMWIN_MASK;
  la_ncpus = la_detect_ncpus();

  // QEMU LoongArch virt direct-kernel boot parks secondary CPUs in
  // slave_boot_code waiting for mailbox 0 + IPI action 0.
  for(int cpu = 1; cpu < la_ncpus; cpu++){
    uint64 hi = (1ULL << 31) | (1ULL << 2) | ((uint64)cpu << 16) |
                (entry_pa & 0xffffffff00000000ULL);
    uint64 lo = (1ULL << 31) | (0ULL << 2) | ((uint64)cpu << 16) |
                ((entry_pa & 0xffffffffULL) << 32);
    iocsr_writeq(hi, LOONGARCH_IOCSR_MAIL_SEND);
    iocsr_writeq(lo, LOONGARCH_IOCSR_MAIL_SEND);
    hal_send_ipi(cpu);
  }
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
  // Require pure physical addresses (no DMWIN high bits).
  if(pa & (DMWIN_MASK | DMWIN_UC_MASK))
    return 0;

  uint64 uart_base = PGROUNDDOWN(UART0 & ~DMWIN_UC_MASK);
  uint64 pci_ecam_base = PCI_ECAM & ~DMWIN_UC_MASK;
  uint64 pci_mmio_base = PCI_MMIO_BASE & ~DMWIN_UC_MASK;

  // Whitelist UART0 page, PCI ECAM bus 0 (1 MiB), and PCI MMIO BAR window;
  // explicitly exclude RAM, kernel text, LS7A APIC, and fw_cfg.
  if(range_within(pa, size, uart_base, uart_base + PGSIZE))
    return 1;
  if(range_within(pa, size, pci_ecam_base, pci_ecam_base + 0x100000UL))
    return 1;
  if(range_within(pa, size, pci_mmio_base, pci_mmio_base + PCI_MMIO_SIZE))
    return 1;
  return 0;
}

uint64
hal_early_uart_base(void)
{
  // Accessed through DMWIN1 (DMWIN_UC_MASK, MAT=0 SUC), enabled in entry.S.
  return UART0;
}

int
hal_dev_info(int dev_id, struct dev_info *out)
{
  if(out == 0)
    return -1;
  memset(out, 0, sizeof(*out));
  if(dev_id == DEV_ID_UART0){
    out->pa = UART0 & ~DMWIN_UC_MASK;
    out->size = 8;
    out->irq = UART0_IRQ;
    out->bus_type = DEV_BUS_MMIO;
    out->instance = 0;
    return 0;
  }
  if(dev_id == DEV_ID_BLK0){
    out->pa = PCI_ECAM & ~DMWIN_UC_MASK;
    out->size = 0x100000UL;
    out->mmio_pa = PCI_MMIO_BASE & ~DMWIN_UC_MASK;
    out->mmio_size = 0x01000000UL;
    out->irq = VIRTIO0_IRQ;
    out->bus_type = DEV_BUS_PCI;
    out->instance = 0;
    return 0;
  }
  return -1;
}

uint64
hal_kva_to_bus_pa(void *kva)
{
  return ((uint64)kva) & ~DMWIN_MASK;
}

// Deterministically halt DMA on PCI bus-master storage devices via static
// ECAM config space before returning pinned physical pages to kalloc().
// Returns 0 if PCI_COMMAND_MASTER is confirmed cleared, or -1 to quarantine.
int
hal_dev_quiesce_dma(void)
{
  // Stay strictly in static PCI ECAM config space (never dereference
  // user-programmed BAR MMIO) to avoid machine errors on crashed drivers.
  for(uint dev = 0; dev < 32; dev++){
    uint64 cfg0 = PCI_ECAM + ((uint64)dev << 15);
    uint16 v0 = *(volatile uint16 *)(cfg0 + 0x00);
    if(v0 == 0xffffU)
      continue;
    uchar htype = *(volatile uchar *)(cfg0 + 0x0e);
    uint nfuncs = (htype & 0x80U) ? 8U : 1U;
    for(uint fn = 0; fn < nfuncs; fn++){
      uint64 cfg = cfg0 + ((uint64)fn << 12);
      uint16 vendor = *(volatile uint16 *)(cfg + 0x00);
      if(vendor != 0x1af4U)
        continue;
      volatile uint16 *cmd = (volatile uint16 *)(cfg + 0x04);
      *cmd = (uint16)(*cmd & ~0x0004U);
      io_fence();
      if((*cmd & 0x0004U) != 0)
        return -1;
    }
  }
  return 0;
}
