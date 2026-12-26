#ifndef _KERNEL_DEVDRV_H_
#define _KERNEL_DEVDRV_H_

// Logical device identifiers for devinfo() / proc_priv::dev_mask.
#define DEV_ID_UART0   1
#define DEV_ID_BLK0    2
#define NDEV_ID        3

// Bus / transport type reported in dev_info.bus_type.
#define DEV_BUS_MMIO   0
#define DEV_BUS_PCI    1

// Architecture-neutral hardware resource descriptor returned by devinfo().
struct dev_info {
  uint64 pa;        // Primary MMIO base PA (device regs for MMIO, ECAM base for PCI)
  uint64 size;      // Primary MMIO window size in bytes
  uint64 mmio_pa;   // Secondary MMIO window base PA (PCI BAR alloc window; 0 if unused)
  uint64 mmio_size; // Secondary MMIO window size in bytes (0 if unused)
  int    irq;       // Hardware IRQ number for irq_bind()
  uint32 bus_type;  // DEV_BUS_MMIO or DEV_BUS_PCI
  uint32 instance;  // Zero-based matching device index on bus
  uint32 reserved;
};

_Static_assert(sizeof(struct dev_info) == 48, "dev_info must be 48 bytes");

#endif // _KERNEL_DEVDRV_H_
