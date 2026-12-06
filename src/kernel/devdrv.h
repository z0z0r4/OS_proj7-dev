#ifndef _KERNEL_DEVDRV_H_
#define _KERNEL_DEVDRV_H_

// Logical device identifiers for devinfo().
#define DEV_ID_UART0   1
#define DEV_ID_BLK0    2

// Architecture-neutral hardware resource descriptor returned by devinfo().
struct dev_info {
  uint64 pa;     // Pure physical MMIO base address (no direct-map bits)
  uint64 size;   // MMIO register window size in bytes
  int    irq;    // Hardware IRQ number for irq_bind()
};

_Static_assert(sizeof(struct dev_info) == 24, "dev_info must be 24 bytes");

#endif // _KERNEL_DEVDRV_H_
